"""tools/smt/fairness.py on statistics documents in the real layout.

The documents in data/smt_fairness are trimmed from three runs of one binary
at --trace-version 2 -w 1000000 -i 3000000: co.toml ran 708.sqlite_r and
710.omnetpp_r as two contexts of one core, sqlite.toml and omnetpp.toml ran
each alone. Trimming kept the printer's own lines for [meta] (without
command_line and config_files), the [config.ooo_cpu.cpu0] and [config.vmem]
tables, the phase's trace tables (paths cut to file names) and each roi.core
table's name, instructions, cycles and ipc.
"""

import contextlib
import copy
import importlib.util
import io
from pathlib import Path
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
DATA = Path(__file__).resolve().parent / "data" / "smt_fairness"
SCRIPT = ROOT / "tools" / "smt" / "fairness.py"

_spec = importlib.util.spec_from_file_location("smt_fairness", SCRIPT)
fairness = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(fairness)

# Hand computation from the fixtures' numbers: speedup = IPC co-run / IPC alone.
SQLITE = (3000002 / 5406112) / (3000000 / 4492752)
OMNETPP = (3000001 / 6495947) / (3000003 / 3208916)


def load(name):
    return fairness.load(str(DATA / name))


class FairnessTests(unittest.TestCase):
    def setUp(self):
        self.co = load("co.toml")
        self.sqlite = load("sqlite.toml")
        self.omnetpp = load("omnetpp.toml")

    def standalones(self, *docs):
        return [(f"alone{i}", doc) for i, doc in enumerate(docs)]

    def refused(self, co, standalones):
        with self.assertRaises(fairness.Refused) as caught:
            fairness.check(co, standalones)
        return "\n".join(caught.exception.args[0])

    def test_metrics_match_a_hand_computation(self):
        result = fairness.compute(self.co, self.standalones(self.sqlite, self.omnetpp))
        self.assertEqual([r["context"] for r in result["rows"]], ["ctx0", "ctx1"])
        self.assertAlmostEqual(result["rows"][0]["speedup"], SQLITE, places=12)
        self.assertAlmostEqual(result["rows"][1]["speedup"], OMNETPP, places=12)
        self.assertAlmostEqual(result["ws"], SQLITE + OMNETPP, places=12)
        self.assertAlmostEqual(result["antt"], (1 / SQLITE + 1 / OMNETPP) / 2, places=12)
        self.assertAlmostEqual(result["hsu"], 2 / (1 / SQLITE + 1 / OMNETPP), places=12)

    def test_command_line_prints_the_metrics_and_the_window_caveat(self):
        result = subprocess.run([sys.executable, str(SCRIPT), "--co", str(DATA / "co.toml"), "--standalone", str(DATA / "sqlite.toml"),
                                 str(DATA / "omnetpp.toml")], text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, 0, result.stderr)
        lines = result.stdout.splitlines()
        self.assertIn("WS = 1.3250", lines)
        self.assertIn("ANTT = 1.6138", lines)
        self.assertIn("HSU = 0.6196", lines)
        self.assertTrue(lines[1].startswith("ctx0") and lines[1].endswith("708.sqlite_r.sp0.champsim2.zst"), lines[1])
        self.assertIn("region of interest begins at the common end of the warmup", result.stdout)

    def test_command_line_refuses_with_exit_status_2(self):
        result = subprocess.run([sys.executable, str(SCRIPT), "--co", str(DATA / "co.toml"), "--standalone", str(DATA / "omnetpp.toml"),
                                 str(DATA / "sqlite.toml")], text=True, capture_output=True, timeout=60)
        self.assertEqual(result.returncode, 2)
        self.assertEqual(result.stdout, "")
        self.assertIn("ERROR: ", result.stderr)
        self.assertIn("refusing to compute", result.stderr)

    def test_standalones_in_the_wrong_order_are_refused(self):
        text = self.refused(self.co, self.standalones(self.omnetpp, self.sqlite))
        self.assertIn("alone0: runs '710.omnetpp_r.sp0.champsim2.zst', but phase.simulation.roi.core.cpu0.ctx0 runs '708.sqlite_r.sp0.champsim2.zst'", text)
        self.assertIn("alone1: runs '708.sqlite_r.sp0.champsim2.zst', but phase.simulation.roi.core.cpu0.ctx1 runs '710.omnetpp_r.sp0.champsim2.zst'", text)

    def test_one_standalone_twice_is_refused(self):
        text = self.refused(self.co, self.standalones(self.sqlite, self.sqlite))
        self.assertIn("alone1: runs '708.sqlite_r.sp0.champsim2.zst', but phase.simulation.roi.core.cpu0.ctx1", text)

    def test_a_standalone_count_other_than_the_context_count_is_refused(self):
        for docs in ([self.sqlite], [self.sqlite, self.omnetpp, self.omnetpp]):
            with self.subTest(count=len(docs)):
                text = self.refused(self.co, self.standalones(*docs))
                self.assertIn(f"{len(docs)} standalone document(s) for 2 co-run context(s)", text)

    def test_a_two_context_document_is_refused_as_a_standalone(self):
        text = self.refused(self.co, self.standalones(self.co, self.omnetpp))
        self.assertIn("alone0: 2 context(s) on 1 core(s); a standalone runs one context on one core", text)

    def test_a_different_machine_is_refused(self):
        other = copy.deepcopy(self.omnetpp)
        other["config"]["ooo_cpu"]["cpu0"]["rob_size"] = 256
        text = self.refused(self.co, self.standalones(self.sqlite, other))
        self.assertIn("alone1: [config] differs from the co-run's in ooo_cpu.cpu0.rob_size", text)

    def test_a_different_region_or_trace_version_is_refused(self):
        for key, value in (("warmup_instructions", 500000), ("simulation_instructions", 2000000), ("trace_version", 1)):
            with self.subTest(key=key):
                other = copy.deepcopy(self.sqlite)
                other["meta"][key] = value
                text = self.refused(self.co, self.standalones(other, self.omnetpp))
                self.assertIn(f"alone0: [meta].{key} = {value}, the co-run's is {self.co['meta'][key]}", text)

    def test_a_run_without_simulation_instructions_is_refused(self):
        docs = [copy.deepcopy(d) for d in (self.co, self.sqlite, self.omnetpp)]
        for doc in docs:
            doc["meta"]["simulation_instructions"] = 9223372036854775807
        text = self.refused(docs[0], self.standalones(docs[1], docs[2]))
        self.assertIn("co-run: no -i", text)

    def test_a_region_without_cycles_is_refused(self):
        co = copy.deepcopy(self.co)
        co["phase"]["simulation"]["roi"]["core"]["cpu0"]["ctx1"]["cycles"] = 0
        text = self.refused(co, self.standalones(self.sqlite, self.omnetpp))
        self.assertIn("co-run phase.simulation.roi.core.cpu0.ctx1: instructions = 3000001, cycles = 0; both must be positive", text)
        alone = copy.deepcopy(self.omnetpp)
        alone["phase"]["simulation"]["roi"]["core"]["cpu0"]["cycles"] = 0
        text = self.refused(self.co, self.standalones(self.sqlite, alone))
        self.assertIn("alone1 phase.simulation.roi.core.cpu0: instructions = 3000003, cycles = 0; both must be positive", text)

    def test_a_region_that_ran_past_its_own_simulation_instructions_is_refused(self):
        # A binary that ends every context's region of interest with its core:
        # context 0's numbers from the parent commit on the same runs.
        co = copy.deepcopy(self.co)
        co["phase"]["simulation"]["roi"]["core"]["cpu0"]["ctx0"].update(instructions=3610325, cycles=6495947)
        text = self.refused(co, self.standalones(self.sqlite, self.omnetpp))
        self.assertIn("co-run phase.simulation.roi.core.cpu0.ctx0: 3610325 instructions in its region of interest against -i 3000000", text)

        # A context's own region ends within one retire width (5 here) past -i.
        for instructions, accepted in ((2999999, False), (3000000, True), (3000004, True), (3000005, False)):
            with self.subTest(instructions=instructions):
                co["phase"]["simulation"]["roi"]["core"]["cpu0"]["ctx0"].update(instructions=instructions, cycles=5406112)
                if accepted:
                    fairness.check(co, self.standalones(self.sqlite, self.omnetpp))
                else:
                    self.assertIn(f"ctx0: {instructions} instructions in its region of interest", self.refused(co, self.standalones(self.sqlite, self.omnetpp)))

    def test_a_co_run_must_be_one_core_with_several_contexts(self):
        text = self.refused(self.sqlite, self.standalones(self.sqlite))
        self.assertIn("co-run: roi.core.cpu0 has one context; a co-run needs at least two", text)

        # Contexts written as flat per-core tables, as before they nested.
        flat = copy.deepcopy(self.co)
        phase = flat["phase"]["simulation"]
        phase["roi"]["core"] = {f"cpu{c}": table for c, table in enumerate(phase["roi"]["core"]["cpu0"].values())}
        phase["trace"] = {f"cpu{c}": trace for c, trace in enumerate(phase["trace"]["cpu0"].values())}
        text = self.refused(flat, self.standalones(self.sqlite, self.omnetpp))
        self.assertIn("co-run: [meta].num_cpus = 1 and roi.core has 2 core table(s)", text)

        two_cores = copy.deepcopy(self.co)
        two_cores["meta"]["num_cpus"] = 2
        text = self.refused(two_cores, self.standalones(self.sqlite, self.omnetpp))
        self.assertIn("co-run: [meta].num_cpus = 2 and roi.core has 1 core table(s)", text)

    def test_a_phase_must_be_named_when_there_are_several(self):
        co = copy.deepcopy(self.co)
        co["phase"]["second"] = copy.deepcopy(co["phase"]["simulation"])
        text = self.refused(co, self.standalones(self.sqlite, self.omnetpp))
        self.assertIn("the document has 2 phases (second, simulation); name one with --phase", text)
        fairness.check(co, self.standalones(self.sqlite, self.omnetpp), phase="simulation")

    def test_refusals_print_every_reason(self):
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            status = fairness.main(["--co", str(DATA / "co.toml"), "--standalone", str(DATA / "omnetpp.toml")])
        self.assertEqual(status, 2)
        self.assertIn("ERROR: 1 standalone document(s) for 2 co-run context(s)", stderr.getvalue())
        self.assertIn(f"ERROR: {DATA / 'omnetpp.toml'}: runs '710.omnetpp_r.sp0.champsim2.zst', but phase.simulation.roi.core.cpu0.ctx0", stderr.getvalue())


if __name__ == "__main__":
    unittest.main()
