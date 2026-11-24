#include <csignal>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>
#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>
#include <catch2/matchers/catch_matchers_string.hpp>
#include <fmt/core.h>
#include <sys/resource.h>
#include <sys/wait.h>

#include "environment.h"
#include "phase_info.h"
#include "tracereader.h"

namespace champsim
{
phase_stats do_phase(const phase_info&, environment&, std::vector<tracereader>&, chrono::clock&, const simulation_knobs&);
bool context_starved(context_stall& stall, long long retired, long long core_retired, bool done, uint64_t period);
} // namespace champsim

namespace
{
// Core 0 has two contexts and core 1 one. Each tick, `retires(core, context,
// tick)` says whether that context retires one instruction. One operable runs
// the cores' phase hooks and stands in for their diagnostics.
struct starvation_environment : champsim::environment {
  O3_CPU first{champsim::core_builder{}
                   .index(0)
                   .num_contexts(2)
                   .ifetch_buffer_size(2)
                   .decode_buffer_size(2)
                   .dib_hit_buffer_size(2)
                   .dispatch_buffer_size(2)
                   .rob_size(2)
                   .lq_size(2)
                   .sq_size(2)};
  O3_CPU second{champsim::core_builder{}.index(1)};
  std::function<bool(std::size_t, std::size_t, long long)> retires;

  struct component : champsim::operable {
    starvation_environment& env;
    explicit component(starvation_environment& e) : operable(champsim::chrono::picoseconds{1}), env(e) {}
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
      for (std::size_t c = 0; c < std::size(env.first.contexts); ++c)
        env.first.contexts[c].num_retired += env.retires(0, c, tick);
      env.second.ctx().num_retired += env.retires(1, 0, tick);
      env.first.current_time = env.second.current_time = current_time;
      return 1;
    }
    void print_deadlock() override { fmt::print("core diagnostics\n"); }
  } op{*this};

  struct memory : champsim::memory_backend {
    champsim::operable& op;
    explicit memory(champsim::operable& o) : op(o) {}
    champsim::operable& clocked_component() override { return op; }
    champsim::data::bytes size() const override { return champsim::data::bytes{64}; }
    champsim::memory_statistics statistics() const override { return {}; }
    std::string_view name() const override { return "legacy"; }
  } mem{op};

  std::vector<std::reference_wrapper<O3_CPU>> cpu_view() override { return {first, second}; }
  std::vector<std::reference_wrapper<CACHE>> cache_view() override { return {}; }
  std::vector<std::reference_wrapper<PageTableWalker>> ptw_view() override { return {}; }
  champsim::memory_backend& memory_view() override { return mem; }
  std::vector<std::reference_wrapper<champsim::operable>> operable_view() override { return {op}; }
};

struct finite_reader {
  unsigned remaining = 1;
  ooo_model_instr operator()()
  {
    --remaining;
    return ooo_model_instr{0, input_instr{}};
  }
  bool eof() const { return remaining == 0; }
};

struct child_result {
  bool aborted = false;
  int exit_code = -1;
  std::string output;
};

// do_phase ends a starved run with abort(), so each run happens in a child
// process: its stdout goes to a temporary file, it cannot leave a core file,
// and it is killed after 60 seconds.
child_result run_phase(starvation_environment& env, std::vector<champsim::tracereader>& traces, const champsim::phase_info& phase, uint64_t period)
{
  std::FILE* out = std::tmpfile();
  REQUIRE(out != nullptr);
  std::fflush(nullptr);
  const pid_t pid = fork();
  REQUIRE(pid >= 0);
  if (pid == 0) {
    std::signal(SIGABRT, SIG_DFL);
    const rlimit no_core{0, 0};
    setrlimit(RLIMIT_CORE, &no_core);
    alarm(60);
    dup2(fileno(out), STDOUT_FILENO);
    try {
      champsim::chrono::clock clock;
      champsim::simulation_knobs knobs;
      knobs.livelock_period = period;
      champsim::do_phase(phase, env, traces, clock, knobs);
    } catch (const std::exception& err) {
      fmt::print("exception: {}\n", err.what());
      std::fflush(stdout);
      _exit(3);
    }
    std::fflush(stdout);
    _exit(0);
  }

  int status = 0;
  REQUIRE(waitpid(pid, &status, 0) == pid);
  child_result result;
  result.aborted = WIFSIGNALED(status) && WTERMSIG(status) == SIGABRT;
  if (WIFEXITED(status))
    result.exit_code = WEXITSTATUS(status);
  std::rewind(out);
  char buffer[4096];
  for (std::size_t n; (n = std::fread(buffer, 1, sizeof buffer, out)) > 0;)
    result.output.append(buffer, n);
  std::fclose(out);
  return result;
}

std::size_t occurrences(const std::string& haystack, const std::string& needle)
{
  std::size_t n = 0;
  for (std::size_t pos = 0; (pos = haystack.find(needle, pos)) != std::string::npos; pos += needle.size())
    ++n;
  return n;
}
} // namespace

TEST_CASE("context_starved flags a context that retired nothing for a whole period while its core retired")
{
  // Each call is one tick: the context's retired count, then its core's.
  SECTION("A sibling retires throughout: flagged on the period-th tick, not before")
  {
    champsim::context_stall stall{10, 30, 0};
    for (long long tick = 1; tick < 4; ++tick)
      CHECK_FALSE(champsim::context_starved(stall, 10, 30 + tick, false, 4));
    CHECK(champsim::context_starved(stall, 10, 34, false, 4));
    CHECK(stall.ticks == 4);
  }

  SECTION("A retirement starts a new run")
  {
    champsim::context_stall stall{10, 30, 0};
    for (long long tick = 1; tick < 4; ++tick)
      CHECK_FALSE(champsim::context_starved(stall, 10, 30 + tick, false, 4));
    CHECK_FALSE(champsim::context_starved(stall, 11, 35, false, 4));
    CHECK(stall.retired == 11);
    CHECK(stall.core_retired == 35);
    CHECK(stall.ticks == 0);
    for (long long tick = 1; tick < 4; ++tick)
      CHECK_FALSE(champsim::context_starved(stall, 11, 35 + tick, false, 4));
    CHECK(champsim::context_starved(stall, 11, 39, false, 4));
  }

  SECTION("A done context, at EOF or past its share of the phase, is never starved")
  {
    champsim::context_stall stall{10, 30, 0};
    for (long long tick = 1; tick < 10; ++tick)
      CHECK_FALSE(champsim::context_starved(stall, 10, 30 + tick, true, 4));
    CHECK(stall.ticks == 0);
  }

  SECTION("The whole core is idle: the core-wide check reports that, not this one")
  {
    champsim::context_stall stall{10, 30, 0};
    for (long long tick = 1; tick < 10; ++tick)
      CHECK_FALSE(champsim::context_starved(stall, 10, 30, false, 4));
    // Then a sibling retires while the context still has not.
    CHECK(champsim::context_starved(stall, 10, 31, false, 4));
  }

  SECTION("One context: its retirement is the core's")
  {
    champsim::context_stall stall{10, 10, 0};
    for (long long tick = 1; tick < 10; ++tick)
      CHECK_FALSE(champsim::context_starved(stall, 10, 10, false, 4));
  }
}

TEST_CASE("do_phase aborts with diagnostics when a context stops retiring while its sibling retires")
{
  // The stalled context never retires; every other context retires on every
  // tick. The check fires on tick 50, after the sibling's 50 retirements.
  const std::size_t stalled = GENERATE(std::size_t{0}, std::size_t{1});
  starvation_environment env;
  env.retires = [stalled](std::size_t core, std::size_t context, long long) {
    return core != 0 || context != stalled;
  };
  std::vector<champsim::tracereader> traces;
  for (int i = 0; i < 3; ++i)
    traces.emplace_back([] { return ooo_model_instr{0, input_instr{}}; });
  std::vector<std::string> names{"running", "running", "other"};
  names.at(stalled) = "stalled";
  champsim::phase_info phase{"Simulation", false, 500, {{0, 1}, {2}}, names};

  const auto result = run_phase(env, traces, phase, 50);
  INFO(result.output);
  CHECK(result.aborted);
  CHECK(result.output
        == fmt::format("Simulation CPU 0 ctx {} panic: retired no instruction in sim.livelock_period = 50 cycles, while its core retired 50 (trace stalled)\n"
                       "core diagnostics\n",
                       stalled));
}

TEST_CASE("do_phase does not flag a context after it has retired its share of the phase")
{
  // Context 0 retires its 10 by tick 10 and then stops; context 1 retires on
  // every tenth tick, so it reaches its 10 at tick 100, when the phase ends.
  // From tick 11 context 0 goes 90 ticks without retiring, more than three
  // periods, while context 1 retires 9 times. The rule is the same in warmup.
  const bool is_warmup = GENERATE(false, true);
  const std::string name = is_warmup ? "Warmup" : "Simulation";
  starvation_environment env;
  env.retires = [](std::size_t core, std::size_t context, long long tick) {
    if (core == 0 && context == 0)
      return tick <= 10;
    if (core == 0)
      return tick % 10 == 0;
    return true;
  };
  std::vector<champsim::tracereader> traces;
  for (int i = 0; i < 3; ++i)
    traces.emplace_back([] { return ooo_model_instr{0, input_instr{}}; });
  champsim::phase_info phase{name, is_warmup, 10, {{0, 1}, {2}}, {"finished", "running", "other"}};

  const auto result = run_phase(env, traces, phase, 25);
  INFO(result.output);
  CHECK_FALSE(result.aborted);
  CHECK(result.exit_code == 0);
  CHECK(occurrences(result.output, "panic") == 0);
  // Core 1 retires on every tick, so its count says the phase ran to tick 100.
  CHECK_THAT(result.output, Catch::Matchers::ContainsSubstring(name + " complete CPU 0 ctx 0 instructions: 10 cycles:"));
  CHECK_THAT(result.output, Catch::Matchers::ContainsSubstring(name + " complete CPU 0 ctx 1 instructions: 10 cycles:"));
  CHECK_THAT(result.output, Catch::Matchers::ContainsSubstring(name + " complete CPU 1 instructions: 100 cycles:"));
}

TEST_CASE("do_phase does not flag a context at EOF or one that retires slowly")
{
  starvation_environment env;
  SECTION("A context whose trace is at EOF")
  {
    env.retires = [](std::size_t core, std::size_t context, long long) {
      return core != 0 || context != 0;
    };
    std::vector<champsim::tracereader> traces;
    traces.emplace_back(finite_reader{});
    traces.emplace_back([] { return ooo_model_instr{0, input_instr{}}; });
    traces.emplace_back([] { return ooo_model_instr{0, input_instr{}}; });
    champsim::phase_info phase{"Simulation", false, 200, {{0, 1}, {2}}, {"finite", "running", "other"}};

    const auto result = run_phase(env, traces, phase, 50);
    INFO(result.output);
    CHECK_FALSE(result.aborted);
    CHECK(result.exit_code == 0);
    CHECK(occurrences(result.output, "panic") == 0);
    // The phase ran to its end at tick 200, four periods without a retirement.
    CHECK_THAT(result.output, Catch::Matchers::ContainsSubstring("Simulation complete CPU 0 ctx 0 instructions: 0 cycles:"));
    CHECK_THAT(result.output, Catch::Matchers::ContainsSubstring("Simulation complete CPU 0 ctx 1 instructions: 200 cycles:"));
  }

  SECTION("A context that retires on every 50th tick")
  {
    // Context 0's runs without a retirement are 49 ticks long, one short of
    // the period; core 1's trace ends at tick 200 and with it the phase.
    struct timed_reader {
      const O3_CPU* cpu;
      ooo_model_instr operator()() { return ooo_model_instr{0, input_instr{}}; }
      bool eof() const { return cpu->current_time.time_since_epoch().count() >= 200; }
    };
    env.retires = [](std::size_t core, std::size_t context, long long tick) {
      return core != 0 || context != 0 || tick % 50 == 0;
    };
    std::vector<champsim::tracereader> traces;
    traces.emplace_back([] { return ooo_model_instr{0, input_instr{}}; });
    traces.emplace_back([] { return ooo_model_instr{0, input_instr{}}; });
    traces.emplace_back(timed_reader{&env.second});
    champsim::phase_info phase{"Simulation", false, 500, {{0, 1}, {2}}, {"slow", "running", "timed"}};

    const auto result = run_phase(env, traces, phase, 50);
    INFO(result.output);
    CHECK_FALSE(result.aborted);
    CHECK(result.exit_code == 0);
    CHECK(occurrences(result.output, "panic") == 0);
    CHECK_THAT(result.output, Catch::Matchers::ContainsSubstring("Simulation complete CPU 0 ctx 0 instructions: 4 cycles:"));
    CHECK_THAT(result.output, Catch::Matchers::ContainsSubstring("Simulation complete CPU 0 ctx 1 instructions: 200 cycles:"));
  }
}
