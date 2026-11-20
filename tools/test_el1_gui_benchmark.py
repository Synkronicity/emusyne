import contextlib
import io
import json
import os
from pathlib import Path
import unittest
import tempfile
from unittest.mock import Mock, patch

from tools import run_el1_gui_benchmark as bench


class BenchmarkTests(unittest.TestCase):
    def test_final_power_failure_rejects_successful_owned_exit(self):
        child = Mock(pid=123)
        with tempfile.TemporaryDirectory() as output, \
                patch.object(bench, "PowerMonitor") as monitor, \
                patch.object(bench.subprocess, "Popen", return_value=child), \
                patch.object(bench.os, "wait4", return_value=(123, 0, Mock())), \
                patch.object(bench, "stop_owned") as stop:
            power = monitor.return_value.__enter__.return_value
            power.check.side_effect = [None, RuntimeError("timing invalid")]
            with self.assertRaisesRegex(RuntimeError, "timing invalid"):
                bench.run_owned(["unused"], {}, Path(output), None, 10)
            self.assertEqual(child.returncode, 0)
            self.assertEqual(power.check.call_count, 2)
            stop.assert_called_once_with(child)
            monitor.return_value.__exit__.assert_called_once()

    def test_default_is_nonexecuting_plan(self):
        with patch.object(bench.sys, "argv", ["runner", "el1", "intro", "/tmp/not-created"]), \
                patch.object(bench, "run_owned") as launch, \
                patch.object(bench.subprocess, "check_output") as query, \
                patch.object(bench, "sha256") as checksum, \
                patch.object(Path, "mkdir") as mkdir, \
                contextlib.redirect_stdout(io.StringIO()):
            bench.main()
        for mutation in (launch, query, checksum, mkdir):
            mutation.assert_not_called()

    def test_custom_binary_plan_preserves_required_identity(self):
        output = io.StringIO()
        with patch.object(bench.sys, "argv", ["runner", "el1", "intro", "/tmp/not-created",
                "--binary", "/tmp/frozen-contiguous", "--binary-sha256", "a" * 64]), contextlib.redirect_stdout(output):
            bench.main()
        plan = json.loads(output.getvalue())
        self.assertEqual(plan["command"][0], str(Path("/tmp/frozen-contiguous").resolve()))
        self.assertEqual(plan["binary_sha256_required"], "a" * 64)
        self.assertEqual(plan["memory_layout"], "contiguous")

    def test_isolated_profile_directory_is_recorded(self):
        output = io.StringIO()
        with patch.object(bench.sys, "argv", ["runner", "el1", "intro", "/tmp/new",
                "--cwd", "/tmp/replay-profile"]), contextlib.redirect_stdout(output):
            bench.main()
        self.assertEqual(json.loads(output.getvalue())["cwd"], str(Path("/tmp/replay-profile").resolve()))

    def test_execution_modes_and_power_defaults(self):
        for mode in ("el1", "legacy"):
            output = io.StringIO()
            with patch.object(bench.sys, "argv", ["runner", mode, "intro", "/tmp/not-created"]), \
                    contextlib.redirect_stdout(output):
                bench.main()
            plan = json.loads(output.getvalue())
            self.assertEqual(plan["command"][1], "--" + mode)
            self.assertEqual(plan["pipeline"], "sync")
            self.assertEqual(plan["power_required"], "full")
            self.assertEqual(plan["memory_layout"], "contiguous")

    def test_old_process_mode_requires_explicit_legacy_name(self):
        with patch.object(bench.sys, "argv", ["runner", "process", "intro", "/tmp/not-created"]), \
                contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
            bench.main()

    def test_report_requires_contiguous_ram(self):
        report = "\n".join(("guest clock : fixed 300 MHz", "cpu generation = p2/mmx",
            "shared CFG = off; shared linear owners", "ram                = 64_mb",
            "x87_mode           = 2", "x87_note_publication = 0",
            "memory path = raw contiguous 4 KiB read/write apertures",
            "diagnostics = stats=off, profile-map=off, compile-report=off",
            "compile pipeline = synchronous, threshold=1", "frames : 1",
            "synchronous JIT normalization (game_intro): compile 0 ms"))
        self.assertIsNotNone(bench.check_report(report, "sync", 1))
        without_profiles = report.replace("diagnostics = stats=off, profile-map=off, compile-report=off", "")
        self.assertIsNotNone(bench.check_report(without_profiles, "sync", 1))
        for enabled in ("diagnostics = stats=on", "compile report = on", "native code map = on"):
            with self.assertRaisesRegex(ValueError, "profiling"):
                bench.check_report(without_profiles + "\n" + enabled, "sync", 1)
        with self.assertRaisesRegex(ValueError, "memory path"):
            bench.check_report(report.replace("contiguous 4 KiB", "spread"), "sync", 1)

    def test_changed_machine_requires_new_reference(self):
        for extra in (["--cpu", "pentium_3"], ["--cpu-mhz", "400"], ["--ram-mb", "128"]):
            with patch.object(bench.sys, "argv", ["runner", "el1", "intro", "/tmp/new"] + extra), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                bench.main()

    def test_p3_reference_pins_machine_and_ci(self):
        output = io.StringIO()
        with patch.object(bench.sys, "argv", ["runner", "el1", "intro", "/tmp/new",
                "--cpu", "pentium_3", "--cpu-mhz", "400", "--ram-mb", "128",
                "--pipeline", "ci", "--record-reference"]), contextlib.redirect_stdout(output):
            bench.main()
        plan = json.loads(output.getvalue())
        self.assertTrue(plan["record_reference"])
        self.assertEqual(plan["environment"]["PC_BENCH_CPU"], "pentium_3")
        self.assertEqual(plan["environment"]["PC_BENCH_CPU_MHZ"], "400")
        self.assertEqual(plan["environment"]["PC_BENCH_RAM_MB"], "128")
        self.assertEqual(plan["command"][plan["command"].index("--pc-execution") + 1], "ci")
        self.assertNotIn("PC_BENCH_FRAME_CAPTURE_DIR", plan["environment"])
        self.assertFalse(plan["reference_captures"])

    def test_p3_report_rejects_old_cpu_clock_or_ram(self):
        report = "\n".join(("guest clock : fixed 400 MHz", "cpu generation = p3/sse",
            "shared CFG = off; shared linear owners", "ram                = 128_mb",
            "x87_mode           = 2", "x87_note_publication = 0", "native tier = disabled",
            "frames : 1"))
        bench.check_report(report, "ci", 1, "pentium_3", 400, 128)
        for before, after in (("400 MHz", "300 MHz"), ("p3/sse", "p2/mmx"), ("128_mb", "64_mb")):
            with self.assertRaises(ValueError):
                bench.check_report(report.replace(before, after), "ci", 1, "pentium_3", 400, 128)

    def test_cfg_requires_explicit_budget_and_own_reference(self):
        for extra in (["--cfg"], ["--cfg", "--duration-divisor", "2200"]):
            with patch.object(bench.sys, "argv", ["runner", "el1", "intro", "/tmp/new"] + extra), \
                    contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                bench.main()

    def test_cfg_reference_records_shared_policy(self):
        output = io.StringIO()
        with patch.object(bench.sys, "argv", ["runner", "el1", "intro", "/tmp/new",
                "--cfg", "--duration-divisor", "2200", "--pipeline", "ci", "--record-reference"]), \
                contextlib.redirect_stdout(output):
            bench.main()
        plan = json.loads(output.getvalue())
        self.assertTrue(plan["configuration"]["cfg"])
        self.assertEqual(plan["configuration"]["duration_divisor"], 2200)
        self.assertEqual(plan["command"][plan["command"].index("--pc-cfg") + 1], "1")
        self.assertEqual(plan["command"][plan["command"].index("--pc-block-duration-divisor") + 1], "2200")

    def test_cfg_report_rejects_other_owner_policy(self):
        report = "\n".join(("guest clock : fixed 400 MHz", "cpu generation = p3/sse",
            "shared CFG = on; up to 64 basic blocks; forward direct edges; backedge/cycle-budget checkpoints",
            "shared block duration = guest-hz=400000000, divisor=2200, modeled-cycle-limit=181818, rounding=floor",
            "ram                = 128_mb", "x87_mode           = 2", "x87_note_publication = 0",
            "native tier = disabled", "frames : 1"))
        bench.check_report(report, "ci", 1, "pentium_3", 400, 128, True, 2200)
        for cfg, divisor in ((False, 2200), (True, 1100)):
            with self.assertRaises(ValueError):
                bench.check_report(report, "ci", 1, "pentium_3", 400, 128, cfg, divisor)

    def test_clean_environment(self):
        with patch.dict(os.environ, {"PC_CI_TRACE_HASH": "bad", "EL1_TRACE_SVC": "-47",
                         "PC_DYNAMIC_MHZ": "1", "PC_CI_NATIVE_FRAME_SCHEDULE_REPLAY": "bad",
                         "EL1_MAPPING_JOURNAL": "bad", "EMUSYNE_FRAME_TIMING_LOG": "bad",
                         "PC_GUEST_DEBUG_LOG": "1"}):
            env = bench.environment("el1", bench.FIXTURES["intro"], Path("/tmp/example"), "sync")
        for key in ("PC_CI_TRACE_HASH", "EL1_TRACE_SVC", "PC_DYNAMIC_MHZ",
                    "PC_CI_NATIVE_FRAME_SCHEDULE_REPLAY", "PC_BENCH_FRAME_HASH",
                    "EL1_MAPPING_JOURNAL", "EMUSYNE_FRAME_TIMING_LOG", "PC_GUEST_DEBUG_LOG"):
            self.assertNotIn(key, env)
        self.assertNotIn("PC_CI_NATIVE_ASYNC", env)
        self.assertNotIn("PC_CI_NATIVE_THRESHOLD", env)
        self.assertNotIn("EL1_STAGE1_VA_BITS", env)

    def test_el1_console_allows_only_accounted_deferred_fills(self):
        prefix = "[el1] VM destroyed on owner; "
        old = "demand-maps=0 linear-fills=0 linear-reflects=0"
        new = "demand-maps=483 linear-fills=0 linear-reflects=0 deferred-identity-fills=483"
        bench.check_el1_console(prefix + old)
        bench.check_el1_console(prefix + new)
        for bad in ("", old, prefix + old + "\n" + prefix + old,
                    prefix + "linear-fills=0 linear-reflects=0",
                    prefix + old.replace("demand-maps=0", "demand-maps=1"),
                    prefix + new.replace("fills=483", "fills=482"),
                    prefix + new.replace("fills=483", "fills=484"),
                    prefix + new.replace("linear-fills=0", "linear-fills=1"),
                    prefix + new.replace("linear-reflects=0", "linear-reflects=1")):
            with self.subTest(console=bad), self.assertRaises(ValueError):
                bench.check_el1_console(bad)

    def test_power_checks(self):
        self.assertEqual(bench.settings_power("AC Power:\n lowpowermode 1\n"), "lpm")
        for text in ("", "lowpowermode 0\nlowpowermode 1\n"):
            with self.assertRaises(ValueError):
                bench.settings_power(text)

    def test_ci_environment_does_not_inherit_tier_selection(self):
        with patch.dict(os.environ, {"PC_CI_NATIVE": "1", "PC_CI_NATIVE_PROFILE_MAP": "bad"}):
            env = bench.environment("el1", bench.FIXTURES["intro"], Path("/tmp/example"), "ci")
        self.assertNotIn("PC_CI_NATIVE", env)
        self.assertNotIn("PC_CI_NATIVE_ASYNC", env)
        self.assertNotIn("PC_CI_NATIVE_THRESHOLD", env)
        self.assertNotIn("PC_CI_NATIVE_PROFILE_MAP", env)

    def test_ci_report_rejects_native_execution_and_compile_subtraction(self):
        report = "\n".join(("guest clock : fixed 300 MHz", "cpu generation = p2/mmx",
            "shared CFG = off; shared linear owners", "ram                = 64_mb",
            "x87_mode           = 2", "x87_note_publication = 0", "native tier = disabled",
            "frames : 1"))
        self.assertIsNone(bench.check_report(report, "ci", 1))
        for bad in (report.replace("tier = disabled", "tier = enabled"),
                    report + "\nJIT compile : synchronous pipeline; total 1 ms / 1 artifacts",
                    report + "\nsynchronous JIT normalization (game_intro): compile 0 ms"):
            with self.assertRaises(ValueError):
                bench.check_report(bad, "ci", 1)

    def test_ci_console_accepts_shared_hot_ci_publications(self):
        console = ("[pc-hostmmu] read/write windows up: contiguous 4 KiB pages\n"
                   "[pc-host-dispatch] requests(jit/ci)=11157745/0 "
                   "completions(jit/ci)=11157745/0\n")
        bench.check_ci_console(console)
        for bad in (console + "[x86-native] enabled by option\n", ""):
            with self.assertRaises(ValueError):
                bench.check_ci_console(bad)

    def test_work_checks_all_frames_not_only_terminal(self):
        row = dict(frame="0", master_cycles="5", glide_swaps="2", glide_triangles="8", emu_ms="1")
        reference = [row, dict(row, frame="1", master_cycles="10")]
        bench.compare_work(reference, reference, (10, 2, 8))
        changed = [dict(row, glide_triangles="7"), reference[1]]
        with self.assertRaisesRegex(ValueError, "frame 0"):
            bench.compare_work(reference, changed, (10, 2, 8))

    def test_segment_work_deltas_and_rendered_throughput(self):
        rows = [dict(master_cycles=str(n), emu_ms=str(ms),
                     glide_swaps=str(swaps), glide_triangles=str(triangles))
                for n, ms, swaps, triangles in ((5, 2, 0, 0), (12, 1, 2, 8), (21, 3, 3, 20))]
        ranges = [("start", 0, 1), ("game", 1, 3)]
        result = bench.segments(rows, ranges)
        self.assertEqual(result[0]["guest_cycles"], 5)
        self.assertEqual(result[1]["guest_cycles"], 16)
        self.assertEqual(result[1]["worker_elapsed_ms_including_compile"], 4)
        self.assertEqual(result[0]["swaps_per_worker_second_including_compile"], 0)
        self.assertEqual(result[1]["glide_swaps"], 3)
        self.assertEqual(result[1]["glide_triangles"], 20)
        self.assertEqual(result[1]["swaps_per_worker_second_including_compile"], 750)
        self.assertEqual(result[1]["triangles_per_worker_second_including_compile"], 5000)
        self.assertNotIn("eq_mhz_excluding_compile", result[1])
        tail = bench.segments(rows, [("tail", 2, 3)])[0]
        self.assertEqual(tail["glide_swaps"], 1)
        self.assertEqual(tail["glide_triangles"], 12)
        self.assertAlmostEqual(tail["swaps_per_worker_second_including_compile"], 1000 / 3)
        self.assertEqual(tail["triangles_per_worker_second_including_compile"], 4000)
        normalized = bench.segments(rows, ranges, compile_ms={"game": 1})
        self.assertNotIn("eq_mhz_excluding_compile", normalized[0])
        self.assertEqual(normalized[1]["jit_compile_ms"], 1)
        self.assertEqual(normalized[1]["worker_elapsed_ms_excluding_compile"], 3)
        self.assertAlmostEqual(normalized[1]["eq_mhz_excluding_compile"], 16 / 3000)
        self.assertEqual(normalized[1]["swaps_per_worker_second_excluding_compile"], 1000)
        self.assertAlmostEqual(normalized[1]["triangles_per_worker_second_excluding_compile"], 20000 / 3)
        ci = bench.segments(rows, ranges, compile_ms={"start": 0, "game": 0})
        self.assertEqual(ci[0]["triangles_per_worker_second_excluding_compile"], 0)
        self.assertEqual(ci[1]["eq_mhz_excluding_compile"], 0.004)
        for invalid in (-1, 4, 5, float("nan"), float("inf")):
            with self.assertRaisesRegex(ValueError, "Invalid compilation"):
                bench.segments(rows, ranges, compile_ms={"game": invalid})
        with self.assertRaisesRegex(ValueError, "unknown segment"):
            bench.segments(rows, ranges, compile_ms={"wrong": 0})

    def test_reported_compile_time_keeps_segment_identity(self):
        for name in ("game_intro", "steady_gameplay"):
            normalization = (f"synchronous JIT normalization ({name}): compile 125.250 ms total / "
                             "1.252500 ms per frame; CPU 5.000000 -> 3.747500 ms; eq-MHz 200.000")
            self.assertEqual(bench.compile_times(normalization), {name: 125.25})
        for invalid in (None, "", "async compilation", "synchronous JIT normalization (game): compile nan ms total /"):
            with self.assertRaisesRegex(ValueError, "Invalid synchronous"):
                bench.compile_times(invalid)

    def test_report_paths_are_unambiguous(self):
        console = "[benchmark] wrote /tmp/a.txt\n[benchmark] verify-shot: /tmp/a.png\n"
        self.assertEqual(bench.report_path(console, "report"), Path("/tmp/a.txt"))
        with self.assertRaises(ValueError):
            bench.report_path(console + console, "report")

    def test_existing_complete_correctness_reports_and_ledgers(self):
        # Optional local evidence integration check: does not execute an emulator.
        if not bench.LAB.is_dir():
            self.skipTest("Frozen local evidence unavailable")
        for fixture in bench.FIXTURES.values():
            reference = bench.LAB / fixture["reference"]
            rows = bench.read_frames(reference / "video-frames.csv")
            self.assertEqual(len(rows), fixture["frames"])
            bench.compare_work(rows, rows, fixture["final"])
            bench.segments(rows, fixture["segments"])
            path = bench.report_path((reference / "console.log").read_text(), "report")
            # Historical work ledgers remain usable; their retired memory policy
            # is deliberately not accepted as a current execution report.
            self.assertTrue(path.is_file())


if __name__ == "__main__":
    unittest.main()
