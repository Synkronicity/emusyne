#!/usr/bin/env python3
"""Capture a canonical fixed-clock replay, owning/cleaning its extraction.

No changes to source ZIP or global Xcode selection. Refuse existing output paths. A trace is
diagnostic, not a speed result. Full power is default; matched overhead A/Bs may request LPM.
Use the paired profile/ledger tools on the resulting timeline.
"""
import argparse
from contextlib import ExitStack
import hashlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import time

if __package__:
    from .replay_power_guard import PowerMonitor, run_with_power_log
else:
    from replay_power_guard import PowerMonitor, run_with_power_log


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def stop_child(child, sig):
    if child is None or child.poll() is not None:
        return
    child.send_signal(sig)
    try:
        child.wait(timeout=10)
    except subprocess.TimeoutExpired:
        child.kill()
        child.wait(timeout=10)


def capture_attached(command, target, env, template, *, monitor_power=False, timeout=1800):
    # Instruments --launch stalls in dyld's file-open path on this host. A normal launch keeps
    # the benchmark's working directory/environment and lets the already-tested attach route
    # collect PCs without changing global developer/security settings.
    with ExitStack() as scope, (target/"console.log").open("w") as console, \
            (target/"capture.log").open("w") as log:
        power = scope.enter_context(PowerMonitor(target / "power-source.log")) if monitor_power else None
        deadline = time.monotonic() + timeout
        app = subprocess.Popen(command, cwd=target, env=env, stdout=console,
                               stderr=subprocess.STDOUT)
        sampler = None
        try:
            trace_command = ["xcrun", "xctrace", "record", "--no-prompt", "--template", template,
                             "--output", str(target/"run.trace"), "--attach", str(app.pid)]
            sampler = subprocess.Popen(trace_command, cwd=target, env=env, stdout=log,
                                       stderr=subprocess.STDOUT)
            while app.poll() is None:
                if power:
                    power.check()
                if time.monotonic() >= deadline:
                    raise subprocess.TimeoutExpired(command, timeout)
                if sampler.poll() is not None and app.poll() is None:
                    raise RuntimeError("Sampler stopped before the replay; inspect capture.log")
                try:
                    app.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    pass
            if app.returncode:
                raise subprocess.CalledProcessError(app.returncode, command)
            if power:
                power.check()
            sampler.wait(timeout=30)
            if sampler.returncode:
                raise subprocess.CalledProcessError(sampler.returncode, trace_command)
        finally:
            try:
                stop_child(app, signal.SIGTERM)
            finally:
                stop_child(sampler, signal.SIGINT)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--legacy", action="store_true",
                        help="explicitly enable this process-only profiler; EL1 uses el1_pc_profile.py")
    parser.add_argument("--binary", type=Path, required=True)
    parser.add_argument("--fixture", type=Path, required=True, help="directory with the two GUI ini files")
    parser.add_argument("--zip", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--template", default="Time Profiler")
    parser.add_argument("--builtin-hz", type=int, default=0,
                        help="targeted interrupted-PC sampler (1..100000); requires --no-trace")
    parser.add_argument("--sample-frames", default="4027:9942",
                        help="built-in sampler frame range START:END, exclusive end")
    parser.add_argument("--frames", type=int, default=9942)
    parser.add_argument("--block-instructions", type=int,
                        help="explicit shared CI/JIT decoder budget (1..4096); default policy if omitted")
    parser.add_argument("--block-duration-divisor", type=int, choices=(1100, 2200),
                        help="fixed guest-clock duration budget, floor(guest Hz / divisor); "
                             "defaults to an explicit 4096-instruction resource ceiling")
    parser.add_argument("--cfg", type=int, choices=(0, 1),
                        help="explicit shared linear/CFG choice; requires a duration budget")
    parser.add_argument("--timeout", type=float, default=1800,
                        help="external replay watchdog seconds")
    parser.add_argument("--pipeline", choices=("sync", "async", "ci"), default="sync",
                        help="async uses production hotness defaults; sync requests threshold zero")
    parser.add_argument("--record-frame-schedule", action="store_true",
                        help="record ungated async frame budgets for correctness replay, not timing")
    parser.add_argument("--slow-census", action="store_true",
                        help="diagnostic build only; incompatible with sampled performance")
    parser.add_argument("--aperture-timeline", action="store_true",
                        help="record cold HOT/SLOW base changes for CPU-sample correlation")
    parser.add_argument("--kernel-hot", action="store_true",
                        help="opt in to the exact-key kernel HOT-view experiment")
    parser.add_argument("--no-trace", action="store_true", help="map-only overhead/code-shape control")
    parser.add_argument("--no-map", action="store_true",
                        help="omit generated-code map; valid for no-trace controls or CI-only traces")
    parser.add_argument("--power-policy", choices=("full", "full-boot-lpm-steady"),
                        default="full", help="use LPM only for a matched overhead A/B")
    args = parser.parse_args()
    if not args.legacy:
        parser.error("This is a legacy process profiler. Use EL1_PC_PROFILE and el1_pc_profile.py, "
                     "or explicitly pass --legacy to select process execution.")
    if args.block_instructions is not None and not 1 <= args.block_instructions <= 4096:
        parser.error("--block-instructions must be in [1,4096]")
    if args.cfg is not None and args.block_duration_divisor is None:
        parser.error("--cfg requires --block-duration-divisor")
    if args.record_frame_schedule and (args.pipeline != "async" or not args.no_trace or
                                       not args.no_map or args.power_policy != "full"):
        parser.error("--record-frame-schedule requires async --no-trace --no-map and full power")
    if args.builtin_hz:
        if not args.no_trace or args.no_map or not 1 <= args.builtin_hz <= 100000:
            parser.error("--builtin-hz requires --no-trace, a map, and rate 1..100000")
        try:
            sample_start, sample_end = map(int, args.sample_frames.split(":"))
        except ValueError:
            parser.error("--sample-frames requires START:END")
        if not 1 <= sample_start < sample_end <= args.frames:
            parser.error("sample frames require 1 <= START < END <= replay frames")
    if args.no_map and not args.no_trace and args.pipeline != "ci":
        parser.error("--no-map requires --no-trace or CI-only: sampled JIT attribution needs its map")
    if args.slow_census and (not args.no_trace or not args.no_map):
        parser.error("--slow-census requires --no-trace --no-map")
    target = args.output.resolve()
    binary, bundle = args.binary.resolve(), args.zip.resolve()
    if shutil.disk_usage(target.parent).free < 7 * 1024**3:
        raise SystemExit("Need 7 GiB free for fresh media, trace and map; no automatic broad cleanup")
    target.mkdir()
    tmp = target / "tmp"
    tmp.mkdir()
    # Results are written beside the ZIP. A local hard link keeps those in this run directory
    # without duplicating or modifying the canonical bundle.
    local_bundle = target / "benchmark.zip"
    os.link(bundle, local_bundle)
    for name in ("emusyne-emu.ini", "imgui.ini"):
        shutil.copy2(args.fixture / name, target / name)
    env = {"PATH": "/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin",
           "HOME": str(Path.home()), "USER": os.environ.get("USER", "user"),
           "LOGNAME": os.environ.get("LOGNAME", "user"), "LANG": "C", "LC_ALL": "C",
           "DEVELOPER_DIR": "/Applications/Xcode.app/Contents/Developer",
           "TMPDIR": str(tmp), "MallocNanoZone": "0",
           "EMUSYNE_BENCH_POWER_POLICY": args.power_policy,
           "EMUSYNE_BENCH_POWER_STEADY_SEGMENT": "game_intro",
           "PC_BENCH_CPU": "pentium_2", "PC_BENCH_MAX_FRAMES": str(args.frames),
           "PC_BENCH_FRAME_TIMELINE": str(target / "frames.csv"),
           "PC_GUI_MT": "1"}
    if args.builtin_hz:
        env.update(PC_BENCH_NATIVE_SAMPLE=str(target / "native-pc.bin"),
                   PC_BENCH_NATIVE_SAMPLE_HZ=str(args.builtin_hz),
                   PC_BENCH_NATIVE_SAMPLE_START=str(sample_start),
                   PC_BENCH_NATIVE_SAMPLE_END=str(sample_end))
    (target / "runtime-env.json").write_text(json.dumps(env, indent=2)+"\n")
    (target / "manifest.json").write_text(json.dumps({"binary": str(binary),
        "binary_sha256": digest(binary), "bundle": str(bundle), "bundle_sha256": digest(bundle),
        "trace_template": args.template, "trace": not args.no_trace,
        "builtin_requested_hz": args.builtin_hz,
        "builtin_frames": args.sample_frames if args.builtin_hz else None,
        "map": not args.no_map,
        "pipeline": args.pipeline, "slow_census": args.slow_census,
        "block_instructions": args.block_instructions,
        "block_duration_divisor": args.block_duration_divisor,
        "cfg": args.cfg,
        "record_frame_schedule": args.record_frame_schedule,
        "power_source_guard": args.power_policy == "full-boot-lpm-steady",
        "aperture_timeline": args.aperture_timeline,
        "kernel_hot": args.kernel_hot,
        "launch_mode": "normal" if args.no_trace else "normal-then-attach"}, indent=2)+"\n")
    command = [str(binary), "--legacy", "--benchmark", str(local_bundle)]
    command += ["--pc-profile", "compile-time"]
    if not args.no_map:
        command += ["--pc-native-map", str(target / "jit.tsv")]
    if args.record_frame_schedule:
        command += ["--pc-compile-schedule-record", str(target / "compile-frame-schedule.txt")]
    command += ["--pc-kernel-hot", "1" if args.kernel_hot else "0"]
    command += ["--pc-execution", "ci" if args.pipeline == "ci" else "jit-" + args.pipeline]
    if args.pipeline == "sync":
        command += ["--pc-jit-threshold", "0"]
    for flag, value in (("--pc-block-instructions", args.block_instructions),
                        ("--pc-block-duration-divisor", args.block_duration_divisor),
                        ("--pc-cfg", args.cfg)):
        if value is not None:
            command += [flag, str(value)]
    if args.slow_census:
        command += ["--pc-slow-profile", str(target / "slow.csv")]
    if args.aperture_timeline:
        command += ["--pc-aperture-profile", str(target / "aperture.csv")]
    try:
        if args.no_trace:
            with (target/"console.log").open("w") as log:
                if args.power_policy == "full-boot-lpm-steady":
                    run_with_power_log(command, cwd=target, env=env, stdout=log,
                              stderr=subprocess.STDOUT, check=True, timeout=args.timeout,
                              power_log=target / "power-source.log")
                else:
                    subprocess.run(command, cwd=target, env=env, stdout=log,
                                   stderr=subprocess.STDOUT, check=True, timeout=args.timeout)
        else:
            capture_attached(command, target, env, args.template,
                             monitor_power=args.power_policy == "full-boot-lpm-steady",
                             timeout=args.timeout)
    finally:
        # The only recursive deletion is the fresh extraction created by this invocation.
        try:
            shutil.rmtree(tmp)
        finally:
            if args.power_policy == "full-boot-lpm-steady":
                subprocess.run(["/usr/bin/sudo", "-n", "/usr/bin/pmset", "-a",
                                "lowpowermode", "0"], check=True)
    reports = list(target.glob("benchmark-result-*.txt"))
    if len(reports) != 1 or (not args.no_map and not (target/"jit.tsv").exists()):
        raise SystemExit("Capture incomplete: need one benchmark result and requested JIT map")
    if args.aperture_timeline and not (target/"aperture.csv").exists():
        raise SystemExit("Capture incomplete: requested aperture timeline is missing")
    if args.record_frame_schedule:
        schedule = target / "compile-frame-schedule.txt"
        if not schedule.is_file():
            raise SystemExit("Capture incomplete: requested async frame schedule is missing")
        rows = [row.split() for row in schedule.read_text().splitlines()
                if row and not row.startswith("#")]
        if len(rows) != args.frames or any(len(row) != 7 or int(row[0]) != n or int(row[1]) <= 0
                                          for n, row in enumerate(rows)):
            raise SystemExit("Capture incomplete: malformed or truncated async frame schedule")
    if args.builtin_hz:
        metadata = json.loads((target / "native-pc.bin.json").read_text())
        if not metadata["output_ok"] or metadata["buffer_full"] or metadata["send_errors"]:
            raise SystemExit("Built-in sampler failed/truncated; inspect native-pc.bin.json")
    print(f"Capture finished; verify workload before interpreting timings: {reports[0]}", flush=True)


if __name__ == "__main__":
    def terminate(signum, frame):
        raise KeyboardInterrupt
    signal.signal(signal.SIGTERM, terminate)
    main()
