"""waveform_completion C++ 二进制集成单元测试 (未构建时自动跳过)"""

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

PROJECT_ROOT = Path(__file__).resolve().parent.parent
BINARY = PROJECT_ROOT / "build" / "waveform_completion"

sys.path.insert(0, str(PROJECT_ROOT))
from orchestrator.verify import VCDParser  # noqa: E402


@unittest.skipUnless(BINARY.is_file(), "waveform_completion binary not built")
class TestWaveformCompletionBinary(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.tmp = Path(self._tmp.name)

    def tearDown(self):
        self._tmp.cleanup()

    def test_completes_combinational_and_inverted_signals(self):
        # AIG:
        #   var 1 (lit 2): PI a
        #   var 2 (lit 4): PI b
        #   var 3 (lit 6): Latch q (next = lit 8)
        #   var 4 (lit 8):  AND(a, b) = lit 2 & lit 4
        #   var 5 (lit 10): AND(~a, ~b) = lit 3 & lit 5  -> ~var 5 is (a | b)
        #   var 6 (lit 12): AND(var 4, q) = lit 8 & lit 6
        aag_content = "\n".join([
            "aag 6 2 1 1 3",
            "2",
            "4",
            "6 8",
            "12",
            "8 2 4",
            "10 3 5",
            "12 8 6",
            "i0 a",
            "i1 b",
            "l0 q",
            "o0 out",
        ]) + "\n"

        mapping = {
            "aig_info": {
                "num_inputs": 2,
                "num_latches": 1,
                "num_outputs": 1,
                "num_ands": 3,
                "max_var": 6,
            },
            "signals": {
                "a": {
                    "width": 1,
                    "type": "input",
                    "is_sampled": True,
                    "bits": [{"bit": 0, "aig_node": 1, "inverted": False, "node_type": "input"}],
                },
                "b": {
                    "width": 1,
                    "type": "input",
                    "is_sampled": True,
                    "bits": [{"bit": 0, "aig_node": 2, "inverted": False, "node_type": "input"}],
                },
                "q": {
                    "width": 1,
                    "type": "latch",
                    "is_sampled": True,
                    "bits": [{"bit": 0, "aig_node": 3, "inverted": False, "node_type": "latch"}],
                },
                "and_ab": {
                    "width": 1,
                    "type": "and",
                    "is_sampled": False,
                    "bits": [{"bit": 0, "aig_node": 4, "inverted": False, "node_type": "and"}],
                },
                "or_ab": {
                    "width": 1,
                    "type": "and",
                    "is_sampled": False,
                    "bits": [{"bit": 0, "aig_node": 5, "inverted": True, "node_type": "and"}],
                },
                "bus_out": {
                    "width": 3,
                    "type": "and",
                    "is_sampled": False,
                    "bits": [
                        {"bit": 0, "aig_node": 6, "inverted": False, "node_type": "and"},
                        {"bit": 1, "aig_node": 0, "inverted": True, "node_type": "constant"},
                        {"bit": 2, "aig_node": -1, "inverted": False, "node_type": "optimized"},
                    ],
                },
            },
        }

        trace_content = "\n".join([
            "$signals 3",
            "tb.dut.a 1",
            "tb.dut.b 1",
            "tb.dut.q 1",
            "$end",
            "#0",
            "tb.dut.a x",
            "tb.dut.b 0",
            "tb.dut.q 0",
            "#10",
            "tb.dut.a 1",
            "tb.dut.b 0",
            "tb.dut.q 1",
            "#20",
            "tb.dut.a 1",
            "tb.dut.b 1",
            "tb.dut.q 1",
        ]) + "\n"

        aag_path = self.tmp / "toy.aag"
        map_path = self.tmp / "toy_mapping.json"
        trace_path = self.tmp / "toy.trace"
        vcd_path = self.tmp / "toy_completed.vcd"

        aag_path.write_text(aag_content)
        map_path.write_text(json.dumps(mapping))
        trace_path.write_text(trace_content)

        res = subprocess.run(
            [
                str(BINARY),
                "--aig", str(aag_path),
                "--mapping", str(map_path),
                "--trace", str(trace_path),
                "--output", str(vcd_path),
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(res.returncode, 0, msg=res.stderr)
        self.assertTrue(vcd_path.is_file())

        parser = VCDParser(vcd_path)
        self.assertTrue(parser.parse())

        # t=0: a=0(from x), b=0, q=0 -> and_ab=0, or_ab=0, bus_out=010
        self.assertEqual(parser.get_signal_value("and_ab", 0), "0")
        self.assertEqual(parser.get_signal_value("or_ab", 0), "0")
        self.assertEqual(parser.get_signal_value("bus_out", 0), "010")

        # t=10: a=1, b=0, q=1 -> and_ab=0, or_ab=1, bus_out=010
        self.assertEqual(parser.get_signal_value("and_ab", 10), "0")
        self.assertEqual(parser.get_signal_value("or_ab", 10), "1")
        self.assertEqual(parser.get_signal_value("bus_out", 10), "010")

        # t=20: a=1, b=1, q=1 -> and_ab=1, or_ab=1, bus_out=011
        self.assertEqual(parser.get_signal_value("and_ab", 20), "1")
        self.assertEqual(parser.get_signal_value("or_ab", 20), "1")
        self.assertEqual(parser.get_signal_value("bus_out", 20), "011")

        # Verify on-demand --signals filter outputs only requested signals
        ondemand_vcd = self.tmp / "toy_ondemand.vcd"
        res2 = subprocess.run(
            [
                str(BINARY),
                "--aig", str(aag_path),
                "--mapping", str(map_path),
                "--trace", str(trace_path),
                "--signals", "or_ab,bus_out",
                "--output", str(ondemand_vcd),
            ],
            capture_output=True,
            text=True,
        )
        self.assertEqual(res2.returncode, 0, msg=res2.stderr)
        p2 = VCDParser(ondemand_vcd)
        self.assertTrue(p2.parse())
        self.assertEqual(set(p2.signal_names.values()), {"or_ab", "bus_out"})
        self.assertEqual(p2.get_signal_value("or_ab", 10), "1")
        self.assertEqual(p2.get_signal_value("bus_out", 20), "011")

    def test_missing_arguments_returns_nonzero(self):
        res = subprocess.run([str(BINARY)], capture_output=True, text=True)
        self.assertNotEqual(res.returncode, 0)


if __name__ == "__main__":
    unittest.main()
