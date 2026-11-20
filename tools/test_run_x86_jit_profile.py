import contextlib
import json
import io
import os
from pathlib import Path
import subprocess
import signal
import tempfile
import unittest
from unittest import mock

from tools import run_x86_jit_profile as runner


class FakeChild:
    def __init__(self, pid, exit_code=0):
        self.pid, self.exit_code = pid, exit_code
        self.returncode = None
        self.signals = []

    def poll(self):
        return self.returncode

    def wait(self, timeout):
        if self.returncode is None:
            self.returncode = self.exit_code
        return self.returncode

    def send_signal(self, sig):
        self.signals.append(sig)
        self.returncode = -sig


class AttachTests(unittest.TestCase):
    def test_ac_loss_stops_both_owned_processes(self):
        app, sampler = FakeChild(123), FakeChild(456)
        power = mock.MagicMock()
        power.__enter__.return_value.check.side_effect = RuntimeError("AC lost")
        with tempfile.TemporaryDirectory() as tmp, \
             mock.patch.object(runner, "PowerMonitor", return_value=power), \
             mock.patch.object(runner.subprocess, "Popen", side_effect=[app, sampler]):
            with self.assertRaisesRegex(RuntimeError, "AC lost"):
                runner.capture_attached(["binary"], Path(tmp), {}, "Time Profiler", monitor_power=True)
        self.assertEqual(app.signals, [signal.SIGTERM])
        self.assertEqual(sampler.signals, [signal.SIGINT])
        power.__exit__.assert_called_once()

    def test_attach_watchdog_stops_both_owned_processes(self):
        app, sampler = FakeChild(123), FakeChild(456)
        with tempfile.TemporaryDirectory() as tmp, \
             mock.patch.object(runner.time, "monotonic", side_effect=[10, 12]), \
             mock.patch.object(runner.subprocess, "Popen", side_effect=[app, sampler]):
            with self.assertRaises(subprocess.TimeoutExpired):
                runner.capture_attached(["binary"], Path(tmp), {}, "Time Profiler", timeout=1)
        self.assertEqual(app.signals, [signal.SIGTERM])
        self.assertEqual(sampler.signals, [signal.SIGINT])

    def test_normal_launch_then_attach_uses_target_pid(self):
        app, sampler = FakeChild(123), FakeChild(456)
        with tempfile.TemporaryDirectory() as tmp, \
             mock.patch.object(runner.subprocess, "Popen", side_effect=[app, sampler]) as launch:
            runner.capture_attached(["binary", "--benchmark", "bundle"], Path(tmp), {}, "Time Profiler")
        self.assertEqual(launch.call_args_list[0].args[0][0], "binary")
        trace = launch.call_args_list[1].args[0]
        self.assertEqual(trace[-2:], ["--attach", "123"])
        self.assertNotIn("--launch", trace)
        self.assertEqual(app.signals + sampler.signals, [])

    def test_early_sampler_exit_stops_owned_app(self):
        app, sampler = FakeChild(123), FakeChild(456)
        sampler.returncode = 1
        with tempfile.TemporaryDirectory() as tmp, \
             mock.patch.object(runner.subprocess, "Popen", side_effect=[app, sampler]):
            with self.assertRaisesRegex(RuntimeError, "Sampler stopped"):
                runner.capture_attached(["binary"], Path(tmp), {}, "Time Profiler")
        self.assertEqual(app.signals, [signal.SIGTERM])

    def test_failed_app_stops_owned_sampler(self):
        app, sampler = FakeChild(123, 2), FakeChild(456)
        with tempfile.TemporaryDirectory() as tmp, \
             mock.patch.object(runner.subprocess, "Popen", side_effect=[app, sampler]):
            with self.assertRaises(subprocess.CalledProcessError):
                runner.capture_attached(["binary"], Path(tmp), {}, "Time Profiler")
        self.assertEqual(sampler.signals, [signal.SIGINT])


class CaptureRunnerTests(unittest.TestCase):
    def test_process_profiler_requires_legacy_override_before_io(self):
        argv = ["runner", "--binary", "/missing", "--fixture", "/missing",
                "--zip", "/missing", "--output", "/missing"]
        error = io.StringIO()
        with mock.patch("sys.argv", argv), contextlib.redirect_stderr(error), \
                self.assertRaises(SystemExit):
            runner.main()
        self.assertIn("legacy process profiler", error.getvalue())

    def capture(self, no_map=False, fail=False, power="full", pipeline="sync", census=False,
                aperture=False, kernel=False, builtin=0, schedule=False, block_instructions=None,
                block_duration_divisor=None, cfg=None, trace=False):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            binary, bundle = root/"binary", root/"bundle.zip"
            binary.write_bytes(b"test executable")
            bundle.write_bytes(b"immutable fixture")
            for name in ("emusyne-emu.ini", "imgui.ini"):
                (root/name).write_text("test config")
            output = root/"capture"
            argv = ["runner", "--legacy", "--binary", str(binary), "--fixture", str(root),
                    "--zip", str(bundle), "--output", str(output), "--no-trace",
                    "--power-policy", power, "--pipeline", pipeline,
                    "--timeout", "1200"]
            if census:
                argv.append("--slow-census")
            if trace:
                argv.remove("--no-trace")
            if block_instructions is not None:
                argv += ["--block-instructions", str(block_instructions)]
            if block_duration_divisor is not None:
                argv += ["--block-duration-divisor", str(block_duration_divisor)]
            if cfg is not None:
                argv += ["--cfg", str(cfg)]
            if schedule:
                argv.append("--record-frame-schedule")
            if aperture:
                argv.append("--aperture-timeline")
            if kernel:
                argv.append("--kernel-hot")
            if no_map:
                argv.append("--no-map")
            if builtin:
                argv += ["--builtin-hz", str(builtin), "--sample-frames", "4027:9942"]
            observed = {}

            def launch(command, **kwargs):
                if command[0] == "/usr/bin/sudo":
                    self.assertEqual(command[-2:], ["lowpowermode", "0"])
                    observed["power_restored"] = True
                    return
                cwd, env = kwargs["cwd"], kwargs["env"]
                self.assertEqual(kwargs["timeout"], 1200)
                observed.update(env)
                observed["command_options"] = dict(zip(command[4::2], command[5::2]))
                (Path(env["TMPDIR"])/"owned extraction").write_bytes(b"temporary")
                if fail == "timeout":
                    raise subprocess.TimeoutExpired(command, 1200)
                if fail:
                    raise subprocess.CalledProcessError(1, command)
                (cwd/"benchmark-result-test.txt").write_text("result")
                if "--pc-native-map" in observed["command_options"]:
                    Path(observed["command_options"]["--pc-native-map"]).write_text("map")
                if "--pc-aperture-profile" in observed["command_options"]:
                    Path(observed["command_options"]["--pc-aperture-profile"]).write_text("timeline")
                if "--pc-compile-schedule-record" in observed["command_options"]:
                    Path(observed["command_options"]["--pc-compile-schedule-record"]).write_text(
                        "".join(f"{n} 100 0 0 0 0 0\n" for n in range(9942)))
                if "PC_BENCH_NATIVE_SAMPLE" in env:
                    Path(env["PC_BENCH_NATIVE_SAMPLE"] + ".json").write_text(json.dumps(
                        dict(output_ok=True, buffer_full=False, send_errors=0)))

            def launch_trace(command, target, env, template, **options):
                self.assertEqual(options["monitor_power"], power != "full")
                launch(command, cwd=target, env=env, timeout=options["timeout"])

            with mock.patch("sys.argv", argv), \
                 mock.patch.object(runner.shutil, "disk_usage", return_value=mock.Mock(free=20*1024**3)), \
                 mock.patch.object(runner.subprocess, "run", side_effect=launch), \
                 mock.patch.object(runner, "run_with_power_log", side_effect=launch), \
                 mock.patch.object(runner, "capture_attached", side_effect=launch_trace), \
                 mock.patch.dict(os.environ, {"PC_CI_NATIVE_PROFILE_MAP": "inherited-bad-map"}), \
                 contextlib.redirect_stdout(io.StringIO()):
                if fail:
                    with self.assertRaises(subprocess.TimeoutExpired if fail == "timeout"
                                           else subprocess.CalledProcessError):
                        runner.main()
                else:
                    runner.main()
            self.assertFalse((output/"tmp").exists())
            self.assertEqual(bundle.read_bytes(), b"immutable fixture")
            self.assertNotIn("PC_CI_NATIVE_PROFILE_MAP", observed)
            for name in ("PC_CI_NATIVE_COMPILE_TIME", "PC_CI_NATIVE_COMPILE_REPORT", "PC_CI_NATIVE_STATS"):
                self.assertNotIn(name, observed)
            self.assertEqual(observed["command_options"]["--pc-profile"], "compile-time")
            self.assertEqual("--pc-native-map" in observed["command_options"], not no_map)
            self.assertEqual(observed["command_options"].get("--pc-block-instructions"),
                             str(block_instructions) if block_instructions is not None else None)
            self.assertEqual(json.loads((output/"manifest.json").read_text())["block_instructions"],
                             block_instructions)
            self.assertEqual(observed["command_options"].get("--pc-block-duration-divisor"),
                             str(block_duration_divisor) if block_duration_divisor is not None else None)
            self.assertEqual(json.loads((output/"manifest.json").read_text())["block_duration_divisor"],
                             block_duration_divisor)
            self.assertEqual(observed["command_options"].get("--pc-cfg"), None if cfg is None else str(cfg))
            self.assertEqual(json.loads((output/"manifest.json").read_text())["cfg"], cfg)
            self.assertEqual(json.loads((output/"manifest.json").read_text())["trace"], trace)
            self.assertEqual(observed["command_options"]["--pc-execution"],
                             "ci" if pipeline == "ci" else "jit-" + pipeline)
            self.assertEqual(observed["command_options"].get("--pc-jit-threshold"),
                             "0" if pipeline == "sync" else None)
            self.assertEqual("--pc-slow-profile" in observed["command_options"], census)
            self.assertEqual("--pc-compile-schedule-record" in observed["command_options"], schedule)
            self.assertNotIn("PC_CI_NATIVE_FRAME_SCHEDULE_RECORD", observed)
            self.assertEqual("--pc-aperture-profile" in observed["command_options"], aperture)
            self.assertEqual(observed["command_options"]["--pc-kernel-hot"], "1" if kernel else "0")
            self.assertNotIn("PC_CI_NATIVE_KERNEL_HOT", observed)
            self.assertNotIn("PC_CI_NATIVE_BURST_SCRATCH", observed)
            self.assertNotIn("PC_CI_NATIVE", observed)
            self.assertEqual(observed["EMUSYNE_BENCH_POWER_POLICY"], power)
            self.assertEqual(observed["EMUSYNE_BENCH_POWER_STEADY_SEGMENT"], "game_intro")
            self.assertEqual(observed.get("power_restored", False), power != "full")
            self.assertEqual("PC_BENCH_NATIVE_SAMPLE" in observed, bool(builtin))
            if builtin:
                self.assertEqual(observed["PC_BENCH_NATIVE_SAMPLE_HZ"], str(builtin))
                self.assertEqual(observed["PC_BENCH_NATIVE_SAMPLE_START"], "4027")
                self.assertEqual(observed["PC_BENCH_NATIVE_SAMPLE_END"], "9942")

    def test_ci_stack_profile_keeps_lpm_guard_and_cleanup(self):
        self.capture(pipeline="ci", power="full-boot-lpm-steady", trace=True, no_map=True)
        self.capture(pipeline="ci", power="full-boot-lpm-steady", trace=True, no_map=True, fail=True)

    def test_builtin_high_rate_keeps_jit_map_and_async_policy(self):
        self.capture(pipeline="async", builtin=100000)

    def test_async_schedule_is_explicit_and_keeps_production_policy(self):
        self.capture(pipeline="async", no_map=True, schedule=True)

    def test_async_schedule_rejects_timing_and_non_async_modes(self):
        for flags in (["--pipeline", "sync", "--no-trace", "--no-map"],
                      ["--pipeline", "async", "--no-trace"],
                      ["--pipeline", "async", "--no-trace", "--no-map",
                       "--power-policy", "full-boot-lpm-steady"]):
            argv = ["runner", "--legacy", "--binary", "absent", "--fixture", "absent", "--zip", "absent",
                    "--output", "absent", "--record-frame-schedule"] + flags
            with mock.patch("sys.argv", argv), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    runner.main()
                self.assertEqual(error.exception.code, 2)

    def test_shared_instruction_budget_is_explicit_for_all_tiers(self):
        for pipeline in ("ci", "sync", "async"):
            for budget in (64, 96, 128, 256, 512, 1024, 2048):
                self.capture(pipeline=pipeline, block_instructions=budget)

    def test_invalid_instruction_budget_rejected_before_launch(self):
        for value in ("0", "-1", "4097", "96x"):
            argv = ["runner", "--legacy", "--binary", "absent", "--fixture", "absent", "--zip", "absent",
                    "--output", "absent", "--block-instructions", value]
            with mock.patch("sys.argv", argv), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    runner.main()
                self.assertEqual(error.exception.code, 2)

    def test_shared_duration_budget_is_explicit_for_all_tiers(self):
        for pipeline in ("ci", "sync", "async"):
            for divisor in (1100, 2200):
                self.capture(pipeline=pipeline, block_duration_divisor=divisor)
                self.capture(pipeline=pipeline, block_duration_divisor=divisor, block_instructions=2048)

    def test_same_duration_linear_cfg_choice_for_all_tiers(self):
        for pipeline in ("ci", "sync", "async"):
            for cfg in (0, 1):
                self.capture(pipeline=pipeline, block_duration_divisor=2200, cfg=cfg)

    def test_cfg_requires_duration_and_boolean_choice(self):
        for flags in (["--cfg", "0"], ["--cfg", "1"],
                      ["--block-duration-divisor", "2200", "--cfg", "2"]):
            argv = ["runner", "--legacy", "--binary", "absent", "--fixture", "absent", "--zip", "absent",
                    "--output", "absent"] + flags
            with mock.patch("sys.argv", argv), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    runner.main()
                self.assertEqual(error.exception.code, 2)

    def test_invalid_duration_budget_rejected_before_launch(self):
        for value in ("0", "-1", "550", "1100x"):
            argv = ["runner", "--legacy", "--binary", "absent", "--fixture", "absent", "--zip", "absent",
                    "--output", "absent", "--block-duration-divisor", value]
            with mock.patch("sys.argv", argv), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    runner.main()
                self.assertEqual(error.exception.code, 2)

    def test_timeout_cleans_media_and_restores_power(self):
        self.capture(no_map=True, fail="timeout", power="full-boot-lpm-steady")

    def test_builtin_bad_rate_and_combination_rejected_before_launch(self):
        for flags in (["--builtin-hz", "100001", "--no-trace"],
                      ["--builtin-hz", "100000"],
                      ["--builtin-hz", "100000", "--no-trace", "--no-map"],
                      ["--builtin-hz", "100000", "--no-trace", "--sample-frames", "9942:4027"]):
            argv = ["runner", "--legacy", "--binary", "absent", "--fixture", "absent",
                    "--zip", "absent", "--output", "absent"] + flags
            with mock.patch("sys.argv", argv), contextlib.redirect_stderr(io.StringIO()):
                with self.assertRaises(SystemExit) as error:
                    runner.main()
                self.assertEqual(error.exception.code, 2)

    def test_plain_control_does_not_inherit_map(self):
        self.capture(no_map=True)

    def test_aperture_timeline_is_explicit(self):
        self.capture(aperture=True)

    def test_map_only_control(self):
        self.capture()

    def test_kernel_hot_is_explicit(self):
        self.capture(no_map=True, kernel=True)

    def test_ci_oracle_disables_native(self):
        self.capture(no_map=True, pipeline="ci", kernel=True)

    def test_async_uses_production_threshold_not_sync_override(self):
        self.capture(pipeline="async")

    def test_census_is_separate_from_sampling(self):
        self.capture(no_map=True, census=True)

    def test_failed_run_cleans_only_owned_extraction(self):
        self.capture(fail=True)

    def test_overhead_comparison_has_explicit_lpm_policy(self):
        self.capture(no_map=True, power="full-boot-lpm-steady")

    def test_failed_overhead_run_restores_full_power(self):
        self.capture(fail=True, power="full-boot-lpm-steady")


if __name__ == "__main__":
    unittest.main()
