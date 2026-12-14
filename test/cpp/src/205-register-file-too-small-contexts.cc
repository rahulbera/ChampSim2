#include <catch.hpp>
#include <cstdint>
#include <functional>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "environment.h"
#include "instr.h"
#include "ooo_cpu.h"
#include "operable.h"
#include "phase_info.h"
#include "tracereader.h"

// With several contexts the scheduler's register shortage stops one context's
// walk and the core keeps going, so it cannot throw as it does with one: the
// sibling may retire a write and free a register. A context can still be dead
// for good. Every architectural register any context has used holds one
// committed physical register, and that count never falls, because a register
// is freed only when a newer write of the same architectural register retires
// and takes its place. So once a context's oldest, unrenamed instruction needs
// more than the file minus the committed registers, it can never rename. These
// cases pin that judgement (O3_CPU::can_never_rename), the error naming the
// context and its trace, and do_phase asking it before giving up on a run.
// Registers leave the free list in index order, which the exact counts rely on.

namespace champsim
{
phase_stats do_phase(const phase_info&, environment&, std::vector<tracereader>&, chrono::clock&, const simulation_knobs&);
void throw_if_register_file_too_small(const std::vector<std::reference_wrapper<O3_CPU>>&, const phase_info&, const std::vector<tracereader>&);
} // namespace champsim

namespace
{
ooo_model_instr instruction(uint64_t id, std::initializer_list<int16_t> sources, std::initializer_list<int16_t> destinations)
{
  auto instr = champsim::test::instruction_with_ip(id);
  instr.instr_id = id;
  instr.source_registers.assign(sources);
  instr.destination_registers.assign(destinations);
  instr.ready_time = champsim::chrono::clock::time_point{};
  return instr;
}

// Each partitioned capacity is even, as a core with two contexts requires. A
// width of 128 lets one call reach every instruction in these ROBs.
auto two_context_core(std::size_t register_file_size, uint32_t cpu = 0)
{
  return champsim::core_builder{}
      .index(cpu)
      .num_contexts(2)
      .ifetch_buffer_size(2)
      .decode_buffer_size(2)
      .dib_hit_buffer_size(2)
      .dispatch_buffer_size(2)
      .rob_size(32)
      .lq_size(2)
      .sq_size(2)
      .register_file_size(register_file_size)
      .schedule_width(champsim::bandwidth::maximum_type{128})
      .retire_width(champsim::bandwidth::maximum_type{8});
}

auto free_registers(const O3_CPU& cpu) { return cpu.contexts.front().reg_allocator->count_free_registers(); }

// Two registers, each context holding one committed; the oldest instruction of
// the context given needs one more, so it can never rename.
void make_dead(O3_CPU& cpu, std::size_t c)
{
  cpu.contexts[0].rename_src_register(10);
  cpu.contexts[1].rename_src_register(20);
  cpu.contexts[c].ROB.push_back(instruction(7, {}, {11}));
}

champsim::tracereader endless_trace()
{
  return champsim::tracereader{[] {
    return ooo_model_instr{0, input_instr{}};
  }};
}

struct ended_reader {
  ooo_model_instr operator()() { return ooo_model_instr{0, input_instr{}}; }
  bool eof() const { return true; }
};

// do_phase over one core that never operates and an operable that never makes
// progress, so the deadlock check is the only way the phase can end.
struct stalled_environment : champsim::environment {
  O3_CPU core{two_context_core(2)};

  struct stall : champsim::operable {
    O3_CPU& core;
    explicit stall(O3_CPU& c) : operable(champsim::chrono::picoseconds{1}), core(c) {}
    void begin_phase() override { core.begin_phase(); }
    void end_phase(unsigned cpu) override { core.end_phase(cpu); }
    long operate() override { return 0; }
  } op{core};

  struct memory : champsim::memory_backend {
    champsim::operable& op;
    explicit memory(champsim::operable& o) : op(o) {}
    champsim::operable& clocked_component() override { return op; }
    champsim::data::bytes size() const override { return champsim::data::bytes{64}; }
    champsim::memory_statistics statistics() const override { return {}; }
    std::string_view name() const override { return "legacy"; }
  } mem{op};

  std::vector<std::reference_wrapper<O3_CPU>> cpu_view() override { return {core}; }
  std::vector<std::reference_wrapper<CACHE>> cache_view() override { return {}; }
  std::vector<std::reference_wrapper<PageTableWalker>> ptw_view() override { return {}; }
  champsim::memory_backend& memory_view() override { return mem; }
  std::vector<std::reference_wrapper<champsim::operable>> operable_view() override { return {op}; }
};
} // namespace

SCENARIO("A context that can never rename again is named, with its trace and every context's committed registers")
{
  GIVEN("Six registers, context 0 holding 2 committed and context 1 holding 1")
  {
    O3_CPU uut{two_context_core(6, 1)};
    uut.contexts[0].rename_src_register(10);
    uut.contexts[0].rename_src_register(11);
    uut.contexts[1].rename_src_register(20);
    REQUIRE(free_registers(uut) == 3);

    WHEN("Context 0's oldest instruction needs 4 registers and context 1's needs 2")
    {
      uut.contexts[0].ROB.push_back(instruction(42, {}, {1, 2, 3, 4}));
      uut.contexts[1].ROB.push_back(instruction(43, {}, {5, 6}));
      REQUIRE_NOTHROW(uut.schedule_instruction());

      THEN("Context 1 renames, and context 0 can never rename: 3 committed registers leave at most 3 free")
      {
        REQUIRE(uut.contexts[1].ROB.front().scheduled);
        REQUIRE_FALSE(uut.contexts[0].ROB.front().scheduled);
        REQUIRE(free_registers(uut) == 1);
        REQUIRE(uut.can_never_rename(0));
        REQUIRE_FALSE(uut.can_never_rename(1));
      }

      THEN("The error names the key, the context, its trace, its need and each context's committed registers")
      {
        REQUIRE_THROWS_WITH(
            uut.throw_register_file_too_small(0, "a.champsimtrace"),
            Catch::Matchers::Equals(
                "runtime config: ooo_cpu.cpu1.register_file_size = 6 is too small for these traces: CPU 1 ctx 0 (trace a.champsimtrace) can never rename "
                "its oldest instruction (instr_id 42), which needs 4 registers. 3 of the 6 hold architectural registers the core's 2 contexts have already "
                "used (ctx 0: 2, ctx 1: 1). A physical register is freed only when a newer write of the same architectural register retires, so that count "
                "never falls and at most 3 can ever be free again (1 free now). The register file must hold every architectural register the traces of all "
                "2 contexts use, plus the registers one instruction renames."));
      }
    }
  }
}

SCENARIO("Registers that executed but unretired writers hold come back, so the sibling only waits")
{
  GIVEN("Six registers, context 1 holding 3 committed and 3 writers of them that execute but do not retire")
  {
    O3_CPU uut{two_context_core(6)};
    REQUIRE_FALSE(uut.can_never_rename(0)); // an empty ROB is not judged
    uut.contexts[1].rename_src_register(20);
    uut.contexts[1].rename_src_register(21);
    uut.contexts[1].rename_src_register(22);
    uut.contexts[1].ROB.push_back(instruction(1, {}, {20}));
    uut.contexts[1].ROB.push_back(instruction(2, {}, {21}));
    uut.contexts[1].ROB.push_back(instruction(3, {}, {22}));
    uut.schedule_instruction();
    for (auto& writer : uut.contexts[1].ROB) {
      writer.executed = true;
    }
    uut.recount_scheduler_occupancy();
    REQUIRE(free_registers(uut) == 0);
    REQUIRE(uut.scheduler_occupancy == 0);

    WHEN("Context 0's oldest instruction needs 3 registers, as many as can be free once they retire")
    {
      uut.contexts[0].ROB.push_back(instruction(10, {}, {1, 2, 3}));
      REQUIRE_NOTHROW(uut.schedule_instruction());

      THEN("Context 0 waits and is not judged dead")
      {
        REQUIRE_FALSE(uut.contexts[0].ROB.front().scheduled);
        REQUIRE_FALSE(uut.can_never_rename(0));
      }

      AND_WHEN("The writers complete and retire")
      {
        for (auto& writer : uut.contexts[1].ROB) {
          writer.completed = true;
        }
        uut.retire_rob();
        REQUIRE(std::empty(uut.contexts[1].ROB));

        THEN("The 3 registers they replaced are free, and context 0 renames")
        {
          REQUIRE(free_registers(uut) == 3);
          uut.schedule_instruction();
          REQUIRE(uut.contexts[0].ROB.front().scheduled);
        }
      }
    }
  }
}

SCENARIO("An instruction in flight that writes nothing frees nothing, and a renamed instruction is never judged")
{
  GIVEN("Four registers, context 0 holding 1 committed")
  {
    O3_CPU uut{two_context_core(4)};
    uut.contexts[0].rename_src_register(10);

    WHEN("Context 1 renames an instruction reading 3 unmapped registers and writing none, then context 0's oldest needs 1")
    {
      uut.contexts[1].ROB.push_back(instruction(20, {30, 31, 32}, {}));
      uut.schedule_instruction();
      uut.contexts[0].ROB.push_back(instruction(21, {}, {11}));
      REQUIRE_NOTHROW(uut.schedule_instruction());

      THEN("All 4 registers are committed, so context 0 can never rename, and context 1's renamed instruction is not judged")
      {
        REQUIRE(free_registers(uut) == 0);
        REQUIRE(uut.contexts[1].ROB.front().scheduled);
        REQUIRE_FALSE(uut.contexts[0].ROB.front().scheduled);
        REQUIRE(uut.can_never_rename(0));
        REQUIRE_FALSE(uut.can_never_rename(1));
      }
    }
  }
}

TEST_CASE("Only a context that can never rename and has not finished its phase is named")
{
  O3_CPU first{two_context_core(2, 0)};
  std::vector<champsim::tracereader> traces;
  traces.push_back(endless_trace());
  traces.push_back(endless_trace());
  const champsim::phase_info phase{"Simulation", false, 10, {{0, 1}}, {"a", "b"}};

  SECTION("A context short of its phase's length on a trace with input left is named")
  {
    make_dead(first, 0);
    REQUIRE_THROWS_WITH(champsim::throw_if_register_file_too_small({first}, phase, traces),
                        Catch::Matchers::StartsWith("runtime config: ooo_cpu.cpu0.register_file_size = 2 is too small for these traces: CPU 0 ctx 0 (trace a) "
                                                    "can never rename its oldest instruction (instr_id 7), which needs 1 register. 2 of the 2 hold"));
  }

  SECTION("A context that has retired its phase's length is not")
  {
    make_dead(first, 0);
    const champsim::phase_info finished{"Simulation", false, 0, {{0, 1}}, {"a", "b"}};
    REQUIRE_NOTHROW(champsim::throw_if_register_file_too_small({first}, finished, traces));
  }

  SECTION("A context whose trace is at its end is not")
  {
    make_dead(first, 0);
    traces.at(0) = champsim::tracereader{ended_reader{}};
    REQUIRE_NOTHROW(champsim::throw_if_register_file_too_small({first}, phase, traces));
  }

  SECTION("The trace named is the context's own, keyed by core and context")
  {
    O3_CPU second{two_context_core(2, 1)};
    make_dead(second, 1);
    traces.push_back(endless_trace());
    traces.push_back(endless_trace());
    const champsim::phase_info two_cores{"Simulation", false, 10, {{0, 1}, {2, 3}}, {"a", "b", "c", "d"}};
    REQUIRE_THROWS_WITH(champsim::throw_if_register_file_too_small({first, second}, two_cores, traces),
                        Catch::Matchers::ContainsSubstring("CPU 1 ctx 1 (trace d) can never rename"));
  }

  SECTION("A core with one context is left to the scheduler's own error")
  {
    O3_CPU single{champsim::core_builder{}.register_file_size(1)};
    single.ctx().rename_src_register(10);
    single.ctx().ROB.push_back(instruction(7, {}, {11}));
    const champsim::phase_info one{"Simulation", false, 10, {{0}}, {"a"}};
    REQUIRE(single.can_never_rename(0));
    REQUIRE_NOTHROW(champsim::throw_if_register_file_too_small({single}, one, traces));
    REQUIRE_THROWS_WITH(single.schedule_instruction(), Catch::Matchers::ContainsSubstring("is too small for this trace: the oldest instruction (instr_id 7)"));
  }
}

TEST_CASE("A deadlock with a context that can never rename ends in the named error, not the deadlock abort")
{
  stalled_environment env;
  make_dead(env.core, 0);
  std::vector<champsim::tracereader> traces;
  traces.push_back(endless_trace());
  traces.push_back(endless_trace());
  champsim::chrono::clock clock;
  champsim::simulation_knobs knobs;
  knobs.deadlock_cycle = 5;
  const champsim::phase_info phase{"Simulation", false, 10, {{0, 1}}, {"a", "b"}};

  REQUIRE_THROWS_WITH(champsim::do_phase(phase, env, traces, clock, knobs),
                      Catch::Matchers::ContainsSubstring("ooo_cpu.cpu0.register_file_size = 2 is too small for these traces: CPU 0 ctx 0 (trace a)"));
}
