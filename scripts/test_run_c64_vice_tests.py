"""ROM-free tests for result classification: python3 -B scripts/test_run_c64_vice_tests.py."""
import importlib.util
import sys
import unittest
from pathlib import Path

spec = importlib.util.spec_from_file_location("vice_runner", Path(__file__).with_name("run-c64-vice-tests.py"))
runner = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = runner
spec.loader.exec_module(runner)


class Classification(unittest.TestCase):
    def test_emusyne(self):
        self.assertEqual(runner.classify(0, "TESTBENCH PASS code=00 cycles=100", False, False), "PASS")
        self.assertEqual(runner.classify(1, "TESTBENCH FAIL code=FF cycles=100", False, False), "FAIL")
        self.assertEqual(runner.classify(2, "TESTBENCH TIMEOUT cycles=100", False, False), "TIMEOUT")

    def test_vice(self):
        self.assertEqual(runner.classify(0, "DBGCART: exit(0) cycles elapsed: 100", False, True), "PASS")
        self.assertEqual(runner.classify(255, "DBGCART: exit(255) cycles elapsed: 100", True, True), "XFAIL")
        self.assertEqual(runner.classify(0, "DBGCART: exit(0)", True, True), "XPASS")
        self.assertEqual(runner.classify(1, "Main CPU: cycle limit reached.", False, True), "TIMEOUT")

    def test_crash_is_not_a_test_failure(self):
        for vice in (False, True):
            self.assertEqual(runner.classify(-11, "", True, vice), "ERROR")
            self.assertEqual(runner.classify(1, "BIOS not found", True, vice), "ERROR")
            self.assertEqual(runner.classify(0, "", False, vice), "ERROR")
        self.assertEqual(runner.classify(-11, "DBGCART: exit(0)", False, True), "ERROR")

    def test_selection_still_rejects_unsupported_hardware(self):
        test = runner.Test("../VICII/", "test.prg", 100, ("vicii-pal",))
        self.assertIsNone(runner.unsupported_reason(test, "c64.pal"))
        self.assertEqual(runner.unsupported_reason(test, "c64.ntsc"), "PAL-only")
        test = runner.Test("../REU/", "test.prg", 100, ("reu256k",))
        self.assertIsNotNone(runner.unsupported_reason(test, "c64.pal"))

    def test_reference_pass_filter(self):
        report = {"mode": "c64.pal", "results": [
            {"name": outcome, "outcome": outcome, "command": ["x64sc", "-debugcart"]}
            for outcome in ("PASS", "FAIL", "TIMEOUT", "XFAIL", "XPASS", "ERROR")
        ]}
        self.assertEqual(runner.reference_passes(report, "c64.pal"), {"PASS"})
        with self.assertRaises(ValueError):
            runner.reference_passes(report, "c64.ntsc")
        report["results"].append({"name": "PASS", "outcome": "FAIL", "command": ["-debugcart"]})
        self.assertEqual(runner.reference_passes(report, "c64.pal"), set())
        report["backend"] = "emusyne"
        with self.assertRaises(ValueError):
            runner.reference_passes(report, "c64.pal")
        del report["backend"]
        report["results"][0]["command"] = ["emusyne-headless", "--testbench"]
        with self.assertRaises(ValueError):
            runner.reference_passes(report, "c64.pal")


if __name__ == "__main__":
    unittest.main()
