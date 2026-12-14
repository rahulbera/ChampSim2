#!/usr/bin/env python3
"""SMT fairness metrics from ChampSim statistics documents.

Usage:
    tools/smt/fairness.py --co CO.toml --standalone ALONE0.toml ALONE1.toml ...

CO.toml is the --toml document of a co-run: one core whose hardware contexts
each run one trace. ALONEc.toml is the document of a standalone run of context
c's trace: the same binary, configuration, trace and -w/-i, one context on one
core. Give one standalone per context, in context order.

For thread c, with IPC = instructions / cycles over its region of interest:

    speedup_c  = IPC_co_c / IPC_alone_c
    WS   (weighted speedup)            = sum of speedup_c
    ANTT (average normalized turnaround) = mean of 1 / speedup_c
    HSU  (harmonic speedup)            = 1 / ANTT

A co-run context's region of interest is its own `roi.core.cpuK.ctxC` table,
which ends when that context has retired -i instructions; the context keeps
running, competing with its siblings, until every context of its core has. A
core with one context keeps the flat `roi.core.cpuK` table.

The script refuses (exit 2, every reason on stderr) a document set that
cannot give a meaningful number: a co-run with one context or more than one
core, a standalone that is not one context on one core, a standalone count
that is not the co-run's context count, a standalone whose trace is not the
trace of its context, a different machine ([config] differs in anything but
ooo_cpu.cpu0.num_contexts), different -w, -i or trace version, a run without
-i, a region of interest with no cycles, or a co-run context whose region of
interest is not its own -i (a binary that ends every context's region of
interest with its core).

Window caveat. Every context's region of interest begins when the warmup
ends, and the warmup ends when the last context has retired -w. A faster
context has by then retired more than -w, so its region of interest starts
later in its trace than the standalone run's does (the co-run's plain-text
report gives each context's warmup count on its "Warmup complete CPU K ctx C
instructions: N" line; N - w is that offset). Shared cache, TLB and DRAM
statistics are kept per core over the whole phase and are not split by
context, so this script reads only the core statistics.
"""

from __future__ import annotations

import argparse
import sys
import tomllib
from typing import Any, Dict, List, Sequence, Tuple

NO_SIMULATION_LENGTH = 9223372036854775807  # [meta].simulation_instructions without -i
VARYING_KEYS = ("ooo_cpu.cpu0.num_contexts",)


class Refused(Exception):
    """The documents cannot give a meaningful result; args[0] lists every reason."""


def load(path: str) -> Dict[str, Any]:
    with open(path, "rb") as stream:
        return tomllib.load(stream)


def _flatten(table: Dict[str, Any], prefix: str = "") -> Dict[str, Any]:
    flat: Dict[str, Any] = {}
    for key, value in table.items():
        dotted = f"{prefix}.{key}" if prefix else key
        if isinstance(value, dict):
            flat.update(_flatten(value, dotted))
        else:
            flat[dotted] = value
    return flat


def phase_of(doc: Dict[str, Any], phase: str | None) -> Tuple[str, Dict[str, Any]]:
    phases = doc.get("phase", {})
    if phase is None:
        if len(phases) != 1:
            raise Refused([f"the document has {len(phases)} phases ({', '.join(sorted(phases)) or 'none'}); name one with --phase"])
        phase = next(iter(phases))
    if phase not in phases:
        raise Refused([f"the document has no phase '{phase}'"])
    return phase, phases[phase]


def slots(doc: Dict[str, Any], phase: str | None) -> List[Dict[str, Any]]:
    """One row per (core, context) in core-major order: its core, table path, trace and ROI core statistics.

    A core with several contexts nests them (roi.core.cpuK.ctxC, trace.cpuK.ctxC);
    a core with one context keeps the flat roi.core.cpuK and trace.cpuK.
    """
    name, table = phase_of(doc, phase)
    cores = table.get("roi", {}).get("core", {})
    traces = table.get("trace", {})
    rows = []
    for core in sorted(cores, key=lambda k: int(k[3:])):
        contexts = sorted((k for k, v in cores[core].items() if k.startswith("ctx") and isinstance(v, dict)), key=lambda k: int(k[3:]))
        if contexts:
            trace = traces.get(core, {})
            for ctx in contexts:
                rows.append({"core": core, "path": f"phase.{name}.roi.core.{core}.{ctx}", "context": ctx,
                             "trace": trace.get(ctx) if isinstance(trace, dict) else None, "stats": cores[core][ctx]})
        else:
            rows.append({"core": core, "path": f"phase.{name}.roi.core.{core}", "context": "ctx0", "trace": traces.get(core), "stats": cores[core]})
    return rows


def machine(doc: Dict[str, Any]) -> Dict[str, Any]:
    flat = _flatten(doc.get("config", {}))
    for key in VARYING_KEYS:
        flat.pop(key, None)
    return flat


def _positive(where: str, stats: Dict[str, Any], errors: List[str]) -> bool:
    instructions, cycles = stats.get("instructions"), stats.get("cycles")
    if isinstance(instructions, int) and isinstance(cycles, int) and instructions > 0 and cycles > 0:
        return True
    errors.append(f"{where}: instructions = {instructions!r}, cycles = {cycles!r}; both must be positive")
    return False


def check(co: Dict[str, Any], standalones: Sequence[Tuple[str, Dict[str, Any]]], phase: str | None = None) -> None:
    """Raise Refused listing every reason the documents cannot be compared."""
    errors: List[str] = []
    meta = co.get("meta", {})
    co_slots = slots(co, phase)
    length = meta.get("simulation_instructions")
    width = co.get("config", {}).get("ooo_cpu", {}).get("cpu0", {}).get("retire_width")

    cores = {row["core"] for row in co_slots}
    if meta.get("num_cpus") != 1 or len(cores) != 1:
        errors.append(f"co-run: [meta].num_cpus = {meta.get('num_cpus')!r} and roi.core has {len(cores)} core table(s); "
                      f"a co-run is one core whose contexts nest as roi.core.cpu0.ctxC")
    elif len(co_slots) < 2:
        errors.append("co-run: roi.core.cpu0 has one context; a co-run needs at least two")
    if length is None or length == NO_SIMULATION_LENGTH:
        errors.append("co-run: no -i; without it every context's region of interest ends at the phase end, not at its own -i")
        length = None
    if len(standalones) != len(co_slots):
        errors.append(f"{len(standalones)} standalone document(s) for {len(co_slots)} co-run context(s); give one per context, in context order")

    for row in co_slots:
        if _positive(f"co-run {row['path']}", row["stats"], errors) and length is not None:
            instructions = row["stats"]["instructions"]
            if instructions < length or (isinstance(width, int) and instructions >= length + width):
                errors.append(f"co-run {row['path']}: {instructions} instructions in its region of interest against -i {length}; "
                              f"a context's own region ends within one retire width ({width}) past -i, so this binary ends "
                              f"every context's region with its core")

    for (name, alone), row in zip(standalones, co_slots):
        alone_meta = alone.get("meta", {})
        try:
            alone_slots = slots(alone, phase)
        except Refused as refused:
            errors.extend(f"{name}: {reason}" for reason in refused.args[0])
            continue
        if alone_meta.get("num_cpus") != 1 or len(alone_slots) != 1:
            errors.append(f"{name}: {len(alone_slots)} context(s) on {alone_meta.get('num_cpus')!r} core(s); a standalone runs one context on one core")
            continue
        alone_row = alone_slots[0]
        if alone_row["trace"] != row["trace"]:
            errors.append(f"{name}: runs {alone_row['trace']!r}, but {row['path']} runs {row['trace']!r}")
        mine, theirs = machine(alone), machine(co)
        differ = sorted(k for k in set(mine) | set(theirs) if mine.get(k) != theirs.get(k))
        if differ:
            errors.append(f"{name}: [config] differs from the co-run's in {', '.join(differ[:5])}{' ...' if len(differ) > 5 else ''}; "
                          f"only {', '.join(VARYING_KEYS)} may differ")
        for key in ("warmup_instructions", "simulation_instructions", "trace_version"):
            if alone_meta.get(key) != meta.get(key):
                errors.append(f"{name}: [meta].{key} = {alone_meta.get(key)!r}, the co-run's is {meta.get(key)!r}")
        _positive(f"{name} {alone_row['path']}", alone_row["stats"], errors)

    if errors:
        raise Refused(errors)


def compute(co: Dict[str, Any], standalones: Sequence[Tuple[str, Dict[str, Any]]], phase: str | None = None) -> Dict[str, Any]:
    """check(), then each thread's speedup and the three aggregates."""
    check(co, standalones, phase)
    rows = []
    for (name, alone), row in zip(standalones, slots(co, phase)):
        alone_stats = slots(alone, phase)[0]["stats"]
        ipc_co = row["stats"]["instructions"] / row["stats"]["cycles"]
        ipc_alone = alone_stats["instructions"] / alone_stats["cycles"]
        rows.append({"context": row["context"], "standalone": name, "trace": row["trace"], "ipc_co": ipc_co, "ipc_alone": ipc_alone,
                     "speedup": ipc_co / ipc_alone})
    ws = sum(r["speedup"] for r in rows)
    antt = sum(1 / r["speedup"] for r in rows) / len(rows)
    return {"rows": rows, "ws": ws, "antt": antt, "hsu": 1 / antt}


def render(result: Dict[str, Any]) -> str:
    lines = [f"{'context':<8}{'IPC co-run':>12}{'IPC alone':>12}{'speedup':>10}  trace"]
    for r in result["rows"]:
        lines.append(f"{r['context']:<8}{r['ipc_co']:>12.4f}{r['ipc_alone']:>12.4f}{r['speedup']:>10.4f}  {r['trace']}")
    lines.append(f"WS = {result['ws']:.4f}")
    lines.append(f"ANTT = {result['antt']:.4f}")
    lines.append(f"HSU = {result['hsu']:.4f}")
    lines.append("Note: each context's region of interest begins at the common end of the warmup, later in its trace than -w for")
    lines.append("a context that finished warmup early; see the co-run's 'Warmup complete' lines. Shared cache, TLB and DRAM")
    lines.append("statistics are per core over the whole phase.")
    return "\n".join(lines)


def main(argv: Sequence[str]) -> int:
    parser = argparse.ArgumentParser(description="SMT fairness metrics (WS, ANTT, HSU) from ChampSim --toml documents")
    parser.add_argument("--co", required=True, help="statistics document of the co-run (one core, several contexts)")
    parser.add_argument("--standalone", required=True, nargs="+", help="statistics documents of the standalone runs, one per context, in context order")
    parser.add_argument("--phase", help="phase table to read (default: the document's only phase)")
    args = parser.parse_args(argv)

    try:
        co = load(args.co)
        standalones = [(path, load(path)) for path in args.standalone]
        result = compute(co, standalones, args.phase)
    except Refused as refused:
        for reason in refused.args[0]:
            print(f"ERROR: {reason}", file=sys.stderr)
        print("fairness.py: refusing to compute; fix the inputs above", file=sys.stderr)
        return 2
    except (OSError, tomllib.TOMLDecodeError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2

    print(render(result))
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
