"""A register file too small for a trace's architectural footprint is a named error.

Each architectural register a trace uses keeps a committed physical register for
the rest of the run, so a file that cannot hold them all plus one instruction's
renames stops the core for good. The run must say so, not spin until the generic
deadlock guard aborts it.
"""
import os
import re
import struct
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
BINARY = Path(os.environ.get('CHAMPSIM_BINARY', ROOT / 'bin' / 'champsim'))
V1_RECORD = struct.Struct('<QBB2B4B2Q4Q')  # inc/trace_instruction.h: input_instr, 64 bytes
FIRST_REGISTER = 32  # clear of the stack pointer (6), flags (25) and instruction pointer (26), which the core treats specially


def straight_line_trace(path, architectural_registers, length):
    """ALU instructions writing `architectural_registers` distinct registers in turn."""
    with open(path, 'wb') as trace:
        for i in range(length):
            register = FIRST_REGISTER + i % architectural_registers
            trace.write(V1_RECORD.pack(0x400000 + 4 * i, 0, 0, register, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0))


@unittest.skipUnless(BINARY.is_file(), 'build bin/champsim or set CHAMPSIM_BINARY to exercise the core')
class RegisterFileFootprintTests(unittest.TestCase):
    def run_with_register_file(self, size):
        with tempfile.TemporaryDirectory() as scratch:
            trace = Path(scratch) / 'footprint.champsimtrace'
            straight_line_trace(trace, architectural_registers=20, length=4000)
            return subprocess.run([str(BINARY), '--set', f'ooo_cpu.cpu0.register_file_size={size}', '-w', '0', '-i', '2000', '--', str(trace)],
                                  capture_output=True, text=True, timeout=120)

    def test_too_small_for_the_footprint_is_a_named_error(self):
        result = self.run_with_register_file(16)
        self.assertEqual(result.returncode, 1, result.stderr[-2000:])
        self.assertIn('ERROR: runtime config: ooo_cpu.cpu0.register_file_size = 16 is too small for this trace', result.stderr)
        self.assertNotIn('DEADLOCK', result.stdout)

    def test_room_for_the_footprint_completes(self):
        result = self.run_with_register_file(24)
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])
        retired = re.search(r'Simulation complete CPU 0 instructions: (\d+)', result.stdout)
        self.assertIsNotNone(retired, result.stdout[-2000:])
        self.assertGreaterEqual(int(retired.group(1)), 2000)


@unittest.skipUnless(BINARY.is_file(), 'build bin/champsim or set CHAMPSIM_BINARY to exercise the core')
class MultiContextRegisterFileTests(unittest.TestCase):
    """Two contexts on cpu0 share its register file, so their footprints add up.

    Each context runs the 20-register trace, so 40 registers hold both
    footprints with none left to rename and 41 complete. Every other core runs
    one context of the same trace with its default register file. A short
    livelock period ends a multi-core run, whose other cores keep retiring, as
    soon as cpu0 has stopped, instead of after the default 10 million cycles.
    """

    ONE_CONTEXT_ERROR = (
        'ERROR: runtime config: ooo_cpu.cpu0.register_file_size = 16 is too small for this trace: the oldest instruction (instr_id {}) needs 1 '
        'register to rename, with 0 free; the other 16 hold architectural registers the trace has already used. A physical register is freed only '
        'when a newer write of the same architectural register retires, and no older instruction is in flight, so the core cannot proceed. The '
        'register file must hold every architectural register the trace uses, plus the registers one instruction renames.')

    @classmethod
    def setUpClass(cls):
        result = subprocess.run([str(BINARY), '--knobs'], text=True, capture_output=True, check=True, timeout=30)
        cls.cores = len(re.findall(r'^ooo_cpu\.cpu[0-9]+\.frequency\s*=', result.stdout, re.MULTILINE))
        if not cls.cores:
            raise AssertionError('--knobs did not identify any configured cores')

    def run_cpu0(self, size, contexts):
        with tempfile.TemporaryDirectory() as scratch:
            trace = Path(scratch) / 'footprint.champsimtrace'
            straight_line_trace(trace, architectural_registers=20, length=8000)
            settings = ['--set', f'ooo_cpu.cpu0.num_contexts={contexts}', '--set', f'ooo_cpu.cpu0.register_file_size={size}',
                        '--set', 'sim.livelock_period=100000']
            result = subprocess.run([str(BINARY), *settings, '-w', '0', '-i', '2000', '--', *[str(trace)] * (self.cores - 1 + contexts)],
                                    capture_output=True, text=True, timeout=120)
            return result, str(trace)

    def test_two_contexts_too_small_for_both_footprints_is_a_named_error(self):
        result, trace = self.run_cpu0(40, contexts=2)
        self.assertEqual(result.returncode, 1, result.stderr[-2000:])
        self.assertIn(f'ERROR: runtime config: ooo_cpu.cpu0.register_file_size = 40 is too small for these traces: CPU 0 ctx 0 (trace {trace}) '
                      'can never rename its oldest instruction', result.stderr)
        self.assertIn("40 of the 40 hold architectural registers the core's 2 contexts have already used (ctx 0: 20, ctx 1: 20)", result.stderr)
        self.assertNotIn('DEADLOCK', result.stdout)

    def test_two_contexts_with_room_for_both_footprints_complete(self):
        result, _ = self.run_cpu0(41, contexts=2)
        self.assertEqual(result.returncode, 0, result.stderr[-2000:])
        for context in (0, 1):
            retired = re.search(rf'Simulation complete CPU 0 ctx {context} instructions: (\d+)', result.stdout)
            self.assertIsNotNone(retired, result.stdout[-2000:])
            self.assertGreaterEqual(int(retired.group(1)), 2000)

    def test_one_context_error_is_unchanged(self):
        result, _ = self.run_cpu0(16, contexts=1)
        self.assertEqual(result.returncode, 1, result.stderr[-2000:])
        error = [line for line in result.stderr.splitlines() if line.startswith('ERROR:')]
        self.assertEqual(len(error), 1, result.stderr[-2000:])
        instr_id = re.search(r'\(instr_id (\d+)\)', error[0])
        self.assertIsNotNone(instr_id, error[0])
        self.assertEqual(error[0], self.ONE_CONTEXT_ERROR.format(instr_id.group(1)))
        if self.cores == 1:
            self.assertEqual(instr_id.group(1), '16')


if __name__ == '__main__':
    unittest.main()
