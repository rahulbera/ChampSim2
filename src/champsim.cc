/*
 *    Copyright 2023 The ChampSim Contributors
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "champsim.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <iostream>
#include <numeric>
#include <vector>
#include <fmt/chrono.h>
#include <fmt/core.h>

#include "environment.h"
#include "event_listeners.h"
#include "ooo_cpu.h"
#include "operable.h"
#include "phase_info.h"
#include "tracereader.h"

const auto start_time = std::chrono::steady_clock::now();

std::chrono::seconds elapsed_time() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - start_time); }

namespace champsim
{
std::vector<std::vector<std::size_t>> context_trace_index(const std::vector<std::reference_wrapper<O3_CPU>>& cpus)
{
  // One trace per (core, context) pair, keyed [core][context] in the same
  // row-major order the positional arguments were read (core-major,
  // context-minor): trace 0 -> (core0, ctx0), trace 1 -> (core0, ctx1), ...
  // The tracereader stamped each trace's instructions with asid {position,
  // position}, so this table is the whole of the asid landing point.
  std::vector<std::vector<std::size_t>> trace_index;
  trace_index.reserve(std::size(cpus));
  std::size_t next_trace = 0;
  for (const O3_CPU& cpu : cpus) {
    std::vector<std::size_t> core_row;
    core_row.reserve(std::size(cpu.contexts));
    for (std::size_t c = 0; c < std::size(cpu.contexts); ++c) {
      core_row.push_back(next_trace++);
    }
    trace_index.push_back(std::move(core_row));
  }
  return trace_index;
}

// do_phase calls this just before it gives up on a run, which a run that can
// still finish never reaches. With several contexts on a core the scheduler
// cannot tell a context waiting for a sibling to free a register from one that
// can never rename again (O3_CPU::can_never_rename), so it throws its
// register_file_size error only with one context. A context that can never
// rename again and has neither retired the phase's length nor reached its
// trace's EOF can never finish the phase: this throws the named error for the
// first such context, in core then context order, and otherwise returns. Cores
// with one context are skipped, so their abort is unchanged.
void throw_if_register_file_too_small(const std::vector<std::reference_wrapper<O3_CPU>>& cpus, const phase_info& phase, const std::vector<tracereader>& traces)
{
  for (const O3_CPU& cpu : cpus) {
    if (std::size(cpu.contexts) < 2) {
      continue;
    }
    for (std::size_t c = 0; c < std::size(cpu.contexts); ++c) {
      const auto trace = phase.trace_index.at(cpu.cpu).at(c);
      const bool finished = cpu.sim_instr(c) >= phase.length || traces.at(trace).eof();
      if (!finished && cpu.can_never_rename(c)) {
        cpu.throw_register_file_too_small(c, phase.trace_names.at(trace));
      }
    }
  }
}

long do_cycle(std::vector<std::reference_wrapper<operable>>& operables, const std::vector<std::reference_wrapper<O3_CPU>>& cpus,
              std::vector<tracereader>& traces, const std::vector<std::vector<std::size_t>>& trace_index, champsim::chrono::clock& global_clock)
{
  std::sort(std::begin(operables), std::end(operables),
            [](const champsim::operable& lhs, const champsim::operable& rhs) { return lhs.current_time < rhs.current_time; });

  // Operate
  long progress{0};
  for (champsim::operable& op : operables) {
    progress += op.operate_on(global_clock);
  }

  // Read from trace: one trace per (core, context) pair. trace_index is keyed
  // [core][context] and names the positional (command-line) index of the trace
  // feeding that slot; the tracereader already stamped that trace's instructions
  // with asid {position, position} (the global trace slot), so this slot's
  // asid is {trace_index[cpu.cpu][c], trace_index[cpu.cpu][c]} by construction.
  // do_cycle assigns nothing -- the asid lives in the trace. num_contexts == 1
  // collapses this to the old single-context read.
  for (O3_CPU& cpu : cpus) {
    for (std::size_t c = 0; c < std::size(cpu.contexts); ++c) {
      auto& ctx = cpu.contexts[c];
      auto& trace = traces.at(trace_index.at(cpu.cpu).at(c));
      for (auto pkt_count = cpu.IN_QUEUE_SIZE - static_cast<long>(std::size(ctx.input_queue)); !trace.eof() && pkt_count > 0; --pkt_count) {
        ctx.input_queue.push_back(trace());
      }
    }
  }

  return progress;
}

// Advances one context's run of ticks without a retirement and says whether the
// context is starved: it has retired nothing for `period` ticks while its core
// retired, so another of the core's contexts did. The core-wide livelock check
// sums the contexts, so a running sibling hides a context that will never
// retire again, and with -i the traces repeat, so no EOF ends such a run. A
// done context is never starved: one whose trace is at EOF stops retiring once
// it has drained, and one that has retired its own share of the phase has ended
// its region of interest and keeps running only so that its siblings are
// measured under contention. With one context the core's retirement is that
// context's, so it is never starved.
bool context_starved(context_stall& stall, long long retired, long long core_retired, bool done, uint64_t period)
{
  if (retired != stall.retired || done) {
    stall = context_stall{retired, core_retired, 0};
    return false;
  }
  ++stall.ticks;
  return stall.ticks >= period && core_retired > stall.core_retired;
}

phase_stats do_phase(const phase_info& phase, environment& env, std::vector<tracereader>& traces, champsim::chrono::clock& global_clock,
                     const simulation_knobs& knobs)
{
  auto operables = env.operable_view();
  auto [phase_name, is_warmup, length, trace_index, trace_names] = phase;

  // Initialize phase
  for (champsim::operable& op : operables) {
    op.warmup = is_warmup;
    op.begin_phase();
  }

  // The environment owns a fixed component set throughout a phase.
  const auto cpus = env.cpu_view();
  auto cycle_operables = operables;

  const auto time_quantum = std::accumulate(std::cbegin(operables), std::cend(operables), champsim::chrono::clock::duration::max(),
                                            [](const auto acc, const operable& y) { return std::min(acc, y.clock_period); });

  bool livelock_trigger{false};
  const uint64_t livelock_period{knobs.livelock_period};
  uint64_t livelock_timer{0};
  //                                   die | critical | warning
  std::vector<double> livelock_threshold{0.01, 0.02, 0.05};
  std::vector<uint64_t> livelock_instr(std::size(cpus), 0);

  // Core-wide retirement progress for the livelock check. This is the SUM over
  // the core's hardware contexts: it advances whenever ANY context retires, so
  // two threads legitimately alternating "one stalled, one running" still counts
  // as progress and is not misflagged as livelock. With one context this is
  // exactly the old single-context cpu.sim_instr().
  const auto core_total_instr = [](const O3_CPU& cpu) {
    long long total = 0;
    for (std::size_t c = 0; c < std::size(cpu.contexts); ++c)
      total += cpu.sim_instr(c);
    return total;
  };

  // Every context's current run without a retirement. Only cores with several
  // contexts are checked; with one context the core-wide check is the same.
  std::vector<std::vector<context_stall>> context_stalls(std::size(cpus));
  bool several_contexts = false;
  for (const O3_CPU& cpu : cpus) {
    context_stalls[cpu.cpu].resize(std::size(cpu.contexts));
    several_contexts = several_contexts || std::size(cpu.contexts) > 1;
  }

  // Perform phase
  int stalled_cycle{0};
  std::vector<bool> phase_complete(std::size(cpus), false);
  auto next_phase_complete = phase_complete;
  while (!std::accumulate(std::begin(phase_complete), std::end(phase_complete), true, std::logical_and{})) {
    next_phase_complete = phase_complete;
    global_clock.tick(time_quantum);

    // Restore canonical order before sorting: retaining last cycle's sorted
    // order changes how equal-time operables are visited.
    std::copy(std::begin(operables), std::end(operables), std::begin(cycle_operables));
    auto progress = do_cycle(cycle_operables, cpus, traces, trace_index, global_clock);

    if (progress == 0) {
      ++stalled_cycle;
    } else {
      stalled_cycle = 0;
    }

    // Livelock detect, every livelock_period cycles, check progress and alert the user
    livelock_timer++;
    if (livelock_timer >= livelock_period) {
      // for each cpu
      for (O3_CPU& cpu : cpus) {
        // for each threshold
        for (auto thres = std::begin(livelock_threshold); thres != std::end(livelock_threshold); thres++) {
          double livelock_ipc = std::ceil(core_total_instr(cpu) - livelock_instr[cpu.cpu]) / std::ceil(livelock_period);
          if (livelock_ipc <= *thres) {
            if (std::distance(std::begin(livelock_threshold), thres) == 0) {
              livelock_trigger = true;
              fmt::print("{} CPU {} panic: IPC {:.5g} < {:.5g}\n", phase_name, cpu.cpu, livelock_ipc, *thres);
            } else if (std::distance(std::begin(livelock_threshold), thres) == 1)
              fmt::print("{} CPU {} critical: IPC {:.5g} < {:.5g}\n", phase_name, cpu.cpu, livelock_ipc, *thres);
            else
              fmt::print("{} CPU {} warning: IPC {:.5g} < {:.5g}\n", phase_name, cpu.cpu, livelock_ipc, *thres);

            break;
          }
        }
        livelock_instr[cpu.cpu] = core_total_instr(cpu);
      }
      livelock_timer = 0;
    }

    // Per-context starvation, every tick, on the cores with several contexts.
    if (several_contexts) {
      for (O3_CPU& cpu : cpus) {
        if (std::size(cpu.contexts) == 1)
          continue;
        const auto core_retired = core_total_instr(cpu);
        for (std::size_t c = 0; c < std::size(cpu.contexts); ++c) {
          auto& stall = context_stalls[cpu.cpu][c];
          const auto trace = trace_index.at(cpu.cpu).at(c);
          // Done as in the phase-finish rule below, in warmup and simulation alike.
          const bool done = traces.at(trace).eof() || cpu.sim_instr(c) >= length;
          if (context_starved(stall, cpu.sim_instr(c), core_retired, done, livelock_period)) {
            livelock_trigger = true;
            fmt::print("{} {} panic: retired no instruction in sim.livelock_period = {} cycles, while its core retired {} (trace {})\n", phase_name,
                       champsim::context_slot{cpu.cpu, c, std::size(cpu.contexts)}.label(), livelock_period, core_retired - stall.core_retired,
                       trace_names.at(trace));
          }
        }
      }
    }

    if (stalled_cycle >= knobs.deadlock_cycle || livelock_trigger) {
      throw_if_register_file_too_small(cpus, phase, traces);
      print_deadlock_diagnostics(operables);
      // abort() flushes nothing. With stdout a pipe or a file, as in a batch
      // job, the buffered tail of these diagnostics -- the memory backend's,
      // printed last -- would otherwise be lost.
      std::cout.flush();
      std::fflush(stdout);
      abort();
    }

    // Check for phase finish. A context is done when it has retired its share of
    // the phase or reached its trace's EOF; a core is complete when every one of
    // its contexts is done. Separately, once every context of a core is at EOF,
    // every core's phase ends that tick, so a short trace ends the phase only
    // when its core has no other input. With one context per core the two rules
    // together are master's rule: any trace's EOF ends every core, and a core
    // also completes at its length.
    bool core_out_of_input = false;
    for (O3_CPU& cpu : cpus) {
      bool core_complete = true;
      bool all_eof = true;
      for (std::size_t c = 0; c < std::size(cpu.contexts); ++c) {
        cpu.record_context_roi(c, length);
        const bool retired = cpu.sim_instr(c) >= length;
        const bool eof = traces.at(trace_index.at(cpu.cpu).at(c)).eof();
        core_complete = core_complete && (retired || eof);
        all_eof = all_eof && eof;
      }
      next_phase_complete[cpu.cpu] = next_phase_complete[cpu.cpu] || core_complete;
      core_out_of_input = core_out_of_input || all_eof;
    }
    if (core_out_of_input) {
      std::fill(std::begin(next_phase_complete), std::end(next_phase_complete), true);
    }

    for (O3_CPU& cpu : cpus) {
      if (next_phase_complete[cpu.cpu] != phase_complete[cpu.cpu]) {
        for (champsim::operable& op : operables) {
          op.end_phase(cpu.cpu);
        }

        for (std::size_t c = 0; c < std::size(cpu.contexts); ++c) {
          fmt::print("{} finished {} instructions: {} cycles: {} cumulative IPC: {:.4g} (Simulation time: {:%H hr %M min %S sec})\n", phase_name,
                     champsim::context_slot{cpu.cpu, c, std::size(cpu.contexts)}.label(), cpu.sim_instr(c), cpu.sim_cycle(c),
                     std::ceil(cpu.sim_instr(c)) / std::ceil(cpu.sim_cycle(c)), elapsed_time());
        }
      }
    }

    phase_complete = next_phase_complete;
  }

  for (O3_CPU& cpu : cpus) {
    for (std::size_t c = 0; c < std::size(cpu.contexts); ++c) {
      fmt::print("{} complete {} instructions: {} cycles: {} cumulative IPC: {:.4g} (Simulation time: {:%H hr %M min %S sec})\n", phase_name,
                 champsim::context_slot{cpu.cpu, c, std::size(cpu.contexts)}.label(), cpu.sim_instr(c), cpu.sim_cycle(c),
                 std::ceil(cpu.sim_instr(c)) / std::ceil(cpu.sim_cycle(c)), elapsed_time());
    }
  }

  phase_stats stats;
  stats.name = phase.name;

  // One row per (core, context): its naming slot, its trace, and that context's
  // statistics, all pushed in the same order. One context collapses this to one
  // row per core, byte-identical to the previous ctx()-only transform.
  for (const O3_CPU& cpu : cpus) {
    for (std::size_t c = 0; c < std::size(cpu.contexts); ++c) {
      stats.slots.push_back(champsim::context_slot{cpu.cpu, c, std::size(cpu.contexts)});
      stats.trace_names.push_back(trace_names.at(trace_index.at(cpu.cpu).at(c)));
      stats.sim_cpu_stats.push_back(cpu.contexts[c].sim_stats);
      stats.roi_cpu_stats.push_back(cpu.contexts[c].roi_stats);
    }
  }

  auto caches = env.cache_view();
  std::transform(std::begin(caches), std::end(caches), std::back_inserter(stats.sim_cache_stats), [](const CACHE& cache) { return cache.sim_stats; });
  std::transform(std::begin(caches), std::end(caches), std::back_inserter(stats.roi_cache_stats), [](const CACHE& cache) { return cache.roi_stats; });

  auto memory_stats = env.memory_view().statistics();
  stats.sim_dram_stats = std::move(memory_stats.sim_dram);
  stats.roi_dram_stats = std::move(memory_stats.roi_dram);
  stats.sim_ramulator2 = std::move(memory_stats.sim_ramulator2);
  stats.roi_ramulator2 = std::move(memory_stats.roi_ramulator2);

  return stats;
}

// simulation entry point
std::vector<phase_stats> main(environment& env, std::vector<phase_info>& phases, std::vector<tracereader>& traces, const simulation_knobs& knobs)
{
  for (champsim::operable& op : env.operable_view()) {
    op.initialize();
  }

  champsim::chrono::clock global_clock;
  std::vector<phase_stats> results;
  for (auto phase : phases) {
    // call event listeners
    handle_event<Event::BEGIN_PHASE>(phase.is_warmup);
    // handle_begin_phase(0, phase.is_warmup);

    auto stats = do_phase(phase, env, traces, global_clock, knobs);
    if (!phase.is_warmup) {
      results.push_back(stats);
    }
  }

  env.memory_view().finalize();
  return results;
}
} // namespace champsim
