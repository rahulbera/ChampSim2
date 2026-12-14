#include <catch.hpp>
#include <limits>
#include <stdexcept>
#include <vector>

#include "environment.h"
#include "ooo_cpu.h"
#include "phase_info.h"
#include "tracereader.h"

namespace champsim
{
phase_stats do_phase(const phase_info&, environment&, std::vector<tracereader>&, chrono::clock&, const simulation_knobs&);
}

// With several contexts on a core, each context's region of interest ends when
// that context has retired the phase's length, while the context itself keeps
// running until its core completes. Its roi_stats are then a copy of its
// sim_stats at that tick; its sim_stats run to the phase end. With one context
// the core's completion ends its region of interest, as on master.
namespace
{
auto roi_core(uint32_t index, std::size_t contexts)
{
  return champsim::core_builder{}
      .index(index)
      .num_contexts(contexts)
      .ifetch_buffer_size(2)
      .decode_buffer_size(2)
      .dib_hit_buffer_size(2)
      .dispatch_buffer_size(2)
      .rob_size(2)
      .lq_size(2)
      .sq_size(2);
}

// Two cores driven by one fake operable that ticks every picosecond. On tick t,
// context c of core k retires one instruction when t is a multiple of
// every[k][c], and charges one DIB hit for it, so a context's dib_hits count
// the instructions it retired in the window its statistics cover. The cores'
// clocks follow the operable's, one core cycle per tick.
struct roi_environment : champsim::environment {
  O3_CPU first, second;
  std::vector<std::vector<long long>> every;

  struct driver : champsim::operable {
    roi_environment& env;
    explicit driver(roi_environment& e) : operable(champsim::chrono::picoseconds{1}), env(e) {}
    void begin_phase() override
    {
      env.first.begin_phase();
      env.second.begin_phase();
    }
    void end_phase(unsigned cpu) override
    {
      env.first.end_phase(cpu);
      env.second.end_phase(cpu);
    }
    long operate() override
    {
      const auto tick = current_time.time_since_epoch().count();
      if (tick > 1000)
        throw std::runtime_error{"the phase did not end by tick 1000"};
      for (O3_CPU* cpu : {&env.first, &env.second}) {
        for (std::size_t c = 0; c < std::size(cpu->contexts); ++c) {
          if (tick % env.every.at(cpu->cpu).at(c) == 0) {
            ++cpu->contexts[c].num_retired;
            ++cpu->contexts[c].sim_stats.dib_hits;
          }
        }
        cpu->current_time = champsim::chrono::clock::time_point{tick * cpu->clock_period};
      }
      return 1;
    }
  } op{*this};

  struct memory : champsim::memory_backend {
    champsim::operable& clocked;
    explicit memory(champsim::operable& o) : clocked(o) {}
    champsim::operable& clocked_component() override { return clocked; }
    champsim::data::bytes size() const override { return champsim::data::bytes{64}; }
    champsim::memory_statistics statistics() const override { return {}; }
    std::string_view name() const override { return "legacy"; }
  } mem{op};

  roi_environment(std::size_t second_contexts, std::vector<std::vector<long long>> periods)
      : first{roi_core(0, 2)}, second{roi_core(1, second_contexts)}, every(std::move(periods))
  {
  }

  std::vector<std::reference_wrapper<O3_CPU>> cpu_view() override { return {first, second}; }
  std::vector<std::reference_wrapper<CACHE>> cache_view() override { return {}; }
  std::vector<std::reference_wrapper<PageTableWalker>> ptw_view() override { return {}; }
  champsim::memory_backend& memory_view() override { return mem; }
  std::vector<std::reference_wrapper<champsim::operable>> operable_view() override { return {op}; }
};

std::vector<champsim::tracereader> endless_traces(std::size_t count)
{
  std::vector<champsim::tracereader> traces;
  for (std::size_t i = 0; i < count; ++i)
    traces.emplace_back([] { return ooo_model_instr{0, input_instr{}}; });
  return traces;
}

struct window {
  long long instructions;
  long long cycles;
  uint64_t dib_hits;
};

window of(const cpu_stats& stats) { return {stats.instrs(), stats.cycles(), stats.dib_hits}; }

bool operator==(const window& lhs, const window& rhs)
{
  return lhs.instructions == rhs.instructions && lhs.cycles == rhs.cycles && lhs.dib_hits == rhs.dib_hits;
}
} // namespace

namespace Catch
{
template <>
struct StringMaker<window> {
  static std::string convert(const window& w)
  {
    return "{" + std::to_string(w.instructions) + " instructions, " + std::to_string(w.cycles) + " cycles, " + std::to_string(w.dib_hits) + " dib_hits}";
  }
};
} // namespace Catch

TEST_CASE("A context's region of interest ends when it retires the phase length, not when its core completes")
{
  // cpu0: context 0 retires every tick, context 1 every second tick. cpu1 has
  // one context, retiring every tick.
  roi_environment env{1, {{1, 2}, {1}}};
  auto traces = endless_traces(3);
  champsim::chrono::clock clock;
  champsim::phase_info phase{"Simulation", false, 10, {{0, 1}, {2}}, {"a", "b", "c"}};

  const auto stats = champsim::do_phase(phase, env, traces, clock, {});

  // cpu0 ctx0 reaches 10 at tick 10 and keeps retiring until cpu0 completes at
  // tick 20, when ctx1 reaches 10; cpu1 completes at tick 10 and runs on too.
  REQUIRE(std::size(stats.roi_cpu_stats) == 3);
  CHECK(of(stats.roi_cpu_stats.at(0)) == window{10, 10, 10});
  CHECK(of(stats.roi_cpu_stats.at(1)) == window{10, 20, 10});
  CHECK(of(stats.roi_cpu_stats.at(2)) == window{10, 10, 10});
  CHECK(of(stats.sim_cpu_stats.at(0)) == window{20, 20, 20});
  CHECK(of(stats.sim_cpu_stats.at(1)) == window{10, 20, 10});
  CHECK(of(stats.sim_cpu_stats.at(2)) == window{20, 20, 20});
  CHECK(stats.roi_cpu_stats.at(0).name == "CPU 0 ctx 0");
  CHECK(stats.roi_cpu_stats.at(1).name == "CPU 0 ctx 1");
}

TEST_CASE("A later core's completion leaves an earlier core's per-context regions of interest alone")
{
  // Two cores at two contexts. cpu0 completes at tick 20 (ctx0 at 10, ctx1 at
  // 20); in cpu1 context 1 is the fast one (tick 10) and context 0 completes
  // the core at tick 30.
  roi_environment env{2, {{1, 2}, {3, 1}}};
  auto traces = endless_traces(4);
  champsim::chrono::clock clock;
  champsim::phase_info phase{"Simulation", false, 10, {{0, 1}, {2, 3}}, {"a", "b", "c", "d"}};

  const auto stats = champsim::do_phase(phase, env, traces, clock, {});

  REQUIRE(std::size(stats.roi_cpu_stats) == 4);
  CHECK(of(stats.roi_cpu_stats.at(0)) == window{10, 10, 10});
  CHECK(of(stats.roi_cpu_stats.at(1)) == window{10, 20, 10});
  CHECK(of(stats.roi_cpu_stats.at(2)) == window{10, 30, 10});
  CHECK(of(stats.roi_cpu_stats.at(3)) == window{10, 10, 10});
  CHECK(of(stats.sim_cpu_stats.at(0)) == window{30, 30, 30});
  CHECK(of(stats.sim_cpu_stats.at(1)) == window{15, 30, 15});
  CHECK(of(stats.sim_cpu_stats.at(2)) == window{10, 30, 10});
  CHECK(of(stats.sim_cpu_stats.at(3)) == window{30, 30, 30});
}

TEST_CASE("Each phase ends every context's region of interest afresh")
{
  roi_environment env{1, {{1, 2}, {1}}};
  auto traces = endless_traces(3);
  champsim::chrono::clock clock;
  champsim::phase_info warmup{"Warmup", true, 4, {{0, 1}, {2}}, {"a", "b", "c"}};
  champsim::phase_info simulation{"Simulation", false, 10, {{0, 1}, {2}}, {"a", "b", "c"}};

  // The warmup ends at tick 8, when cpu0 ctx1 has retired 4; the simulation
  // begins there, and ctx0 reaches 10 more at tick 18, ctx1 at tick 28.
  champsim::do_phase(warmup, env, traces, clock, {});
  const auto stats = champsim::do_phase(simulation, env, traces, clock, {});

  CHECK(of(stats.roi_cpu_stats.at(0)) == window{10, 10, 10});
  CHECK(of(stats.roi_cpu_stats.at(1)) == window{10, 20, 10});
  CHECK(of(stats.roi_cpu_stats.at(2)) == window{10, 10, 10});
  CHECK(stats.roi_cpu_stats.at(0).begin_instrs == 8);
  CHECK(stats.roi_cpu_stats.at(1).begin_instrs == 4);
}

TEST_CASE("A phase that ends at trace EOF ends every context's region of interest with its core")
{
  // No length is reached (no -i): cpu0's traces report EOF from tick 6 and 12,
  // so cpu0 is out of input at tick 12 and every core completes there.
  struct timed_reader {
    const O3_CPU* cpu;
    long long end;
    ooo_model_instr operator()() { return ooo_model_instr{0, input_instr{}}; }
    bool eof() const { return cpu->current_time.time_since_epoch() / cpu->clock_period >= end; }
  };
  roi_environment env{1, {{1, 2}, {1}}};
  std::vector<champsim::tracereader> traces;
  traces.emplace_back(timed_reader{&env.first, 6});
  traces.emplace_back(timed_reader{&env.first, 12});
  traces.emplace_back([] { return ooo_model_instr{0, input_instr{}}; });
  champsim::chrono::clock clock;
  champsim::phase_info phase{"Simulation", false, std::numeric_limits<long long>::max(), {{0, 1}, {2}}, {"a", "b", "c"}};

  const auto stats = champsim::do_phase(phase, env, traces, clock, {});

  CHECK(of(stats.roi_cpu_stats.at(0)) == window{12, 12, 12});
  CHECK(of(stats.roi_cpu_stats.at(1)) == window{6, 12, 6});
  CHECK(of(stats.roi_cpu_stats.at(2)) == window{12, 12, 12});
}

TEST_CASE("With one context, record_context_roi leaves the region of interest to end_phase")
{
  O3_CPU uut{roi_core(0, 1)};
  uut.begin_phase();
  uut.ctx().num_retired = 10;
  uut.current_time = champsim::chrono::clock::time_point{10 * uut.clock_period};

  uut.record_context_roi(0, 10);
  CHECK_FALSE(uut.ctx().roi_recorded);
  CHECK(uut.ctx().roi_stats.instrs() == 0);

  uut.end_phase(0);
  CHECK(uut.ctx().roi_stats.instrs() == 10);
  CHECK(uut.ctx().roi_stats.cycles() == 10);
}
