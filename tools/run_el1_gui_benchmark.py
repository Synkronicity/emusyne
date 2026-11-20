#!/usr/bin/env python3
"""Matched, unprofiled GUI replay runner for the current 4 KiB EL1 backend.

Default is a dry plan: --execute must be explicitly supplied AFTER the user has
approved a performance window. This script never changes the host power mode.
The clean environment excludes mapping journals, periodic frame logs and guest
debug-port output. Benchmark ledgers are buffered until replay completion.
"""
import argparse
import csv
import hashlib
import json
import math
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import time

try:
    from .replay_power_guard import PowerMonitor, stop_owned
except ImportError:
    from replay_power_guard import PowerMonitor, stop_owned

WORK = Path.home() / "Documents/Codex/2026-07-29/gl/work"
LAB = WORK / "el1-resume-20260911-eJF5Bm"
BINARY = Path(__file__).resolve().parents[1] / "build/emusyne-gui/emusyne-gui"
FIXTURES = {
    "intro": {
        "zip": "deus-ex-intro.zip", "frames": 9942,
        "sha256": "13d10ce961708447f7c65d9539aca2e97d59dafd99954e2f8455c822131ddda2",
        "reference": "gui-process-full9942",
        "final": (49210635773, 5396, 6192111),
        "segments": [("firmware", 0, 120), ("windows_boot", 120, 840),
                     ("deus_startup", 840, 2820), ("deus_menu", 2820, 3540),
                     ("deus_load", 3540, 4027), ("game_intro", 4027, 9942)],
    },
    "gameplay": {
        "zip": "deus-ex-gameplay.zip", "frames": 10950,
        "sha256": "c5f607caebce5cd915b28aae955ebd5cf4a6ca47fb3400942d2a14024d6e8220",
        "reference": "gui-process-gameplay10950",
        "final": (53046117440, 4453, 3586402),
        "segments": [("firmware", 0, 1200), ("windows_boot", 1200, 4000),
                     ("deus_load", 4000, 6149), ("late_load_transition", 6149, 7300),
                     ("steady_gameplay", 7300, 10950)],
    },
}
WORK_FIELDS = ("frame", "master_cycles", "glide_swaps", "glide_triangles")


def sha256(path):
    with Path(path).open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def settings_power(text):
    settings = re.findall(r"^\s*lowpowermode\s+([01])\s*$", text, re.M)
    if not settings or len(set(settings)) != 1:
        raise ValueError("Missing or inconsistent low-power settings across power sources")
    return "lpm" if settings[0] == "1" else "full"


def environment(mode, fixture, output, pipeline):
    # Allowlist, not a growing blacklist: no inherited profile, fault-injection,
    # frame-gate, dynamic-MHz, worker-schedule or code-generation experiments.
    env = {key: os.environ[key] for key in
           ("HOME", "USER", "LOGNAME", "TMPDIR", "__CF_USER_TEXT_ENCODING")
           if key in os.environ}
    env.update(PATH="/opt/homebrew/bin:/usr/bin:/bin:/usr/sbin:/sbin",
               LANG="C", LC_ALL="C", EMUSYNE_BENCH_POWER_POLICY="full",
               PC_BENCH_MAX_FRAMES=str(fixture["frames"]),
               PC_BENCH_FRAME_CSV=str(output / "frames.csv"))
    # "full" means leave power untouched in the current GUI implementation.
    # The external power check below enforces the caller's actual requested state.
    return env


def read_frames(path):
    with Path(path).open(newline="") as stream:
        rows = list(csv.DictReader(stream))
    for index, row in enumerate(rows):
        if int(row["frame"]) != index:
            raise ValueError(f"Missing/repeated frame {index}: {path}")
    return rows


def compare_work(reference, measured, expected_final):
    if len(reference) != len(measured):
        raise ValueError(f"Frame count differs: {len(reference)} vs {len(measured)}")
    for index, (a, b) in enumerate(zip(reference, measured)):
        for key in WORK_FIELDS:
            if a[key] != b[key]:
                raise ValueError(f"Work mismatch frame {index}, {key}: {a[key]} vs {b[key]}")
    actual = tuple(int(measured[-1][key]) for key in WORK_FIELDS[1:])
    if actual != tuple(expected_final):
        raise ValueError(f"Unexpected terminal work: {actual}")


def check_el1_console(console):
    terminal = [line for line in console.splitlines()
                if line.startswith("[el1] VM destroyed on owner;")]
    if len(terminal) != 1:
        raise ValueError("EL1 did not finish exactly one owner-thread VM teardown")
    counts = dict(re.findall(r"([a-z-]+)=([0-9]+)", terminal[0]))
    for key in ("demand-maps", "linear-fills", "linear-reflects"):
        if key not in counts:
            raise ValueError("Missing EL1 translation-fill counters")
    # Older frozen binaries have no deferred spans and must still report zero
    # demand maps. New binaries identify only verified, read-only startup spans;
    # any additional host demand fill or legacy linear fallback is a failure.
    if (int(counts["demand-maps"]) != int(counts.get("deferred-identity-fills", "0")) or
            int(counts["linear-fills"]) or int(counts["linear-reflects"])):
        raise ValueError("Unexpected host translation-fill fallback")


def compile_times(normalization):
    match = re.match(r"^synchronous JIT normalization \(([^)]+)\): compile "
                     r"([0-9]+(?:\.[0-9]+)?) ms total /", normalization or "")
    if not match:
        raise ValueError("Invalid synchronous compile-subtracted measurement")
    return {match[1]: float(match[2])}


def segments(rows, ranges, *, compile_ms=None):
    compile_ms = {} if compile_ms is None else compile_ms
    if set(compile_ms) - {name for name, _, _ in ranges}:
        raise ValueError("Compilation time belongs to an unknown segment")
    result = []
    for name, start, end in ranges:
        if not 0 <= start < end <= len(rows):
            raise ValueError(f"Incomplete segment {name}")
        cycles = int(rows[end - 1]["master_cycles"]) - (
            int(rows[start - 1]["master_cycles"]) if start else 0)
        rendered = {
            key: int(rows[end - 1][key]) - (int(rows[start - 1][key]) if start else 0)
            for key in ("glide_swaps", "glide_triangles")
        }
        milliseconds = sum(float(row["emu_ms"]) for row in rows[start:end])
        if not math.isfinite(milliseconds) or milliseconds <= 0:
            raise ValueError(f"Invalid CPU time for {name}")
        # emu_ms is elapsed time around advance_time/EL1 enter, including
        # preemption and host blocking. Keep this raw rate explicitly labeled.
        segment = {"name": name, "frames": end - start, "guest_cycles": cycles,
                   "worker_elapsed_ms_including_compile": milliseconds,
                   "worker_eq_mhz_including_compile": cycles / milliseconds / 1000,
                   **rendered,
                   "swaps_per_worker_second_including_compile":
                       rendered["glide_swaps"] * 1000 / milliseconds,
                   "triangles_per_worker_second_including_compile":
                       rendered["glide_triangles"] * 1000 / milliseconds}
        if name in compile_ms:
            compilation = compile_ms[name]
            if not math.isfinite(compilation) or not 0 <= compilation < milliseconds:
                raise ValueError(f"Invalid compilation time for {name}")
            runtime = milliseconds - compilation
            # Eq-MHz excludes synchronous compilation. Use that same denominator
            # for rendered throughput; async compilation cannot be subtracted.
            segment.update(
                jit_compile_ms=compilation,
                worker_elapsed_ms_excluding_compile=runtime,
                eq_mhz_excluding_compile=cycles / runtime / 1000,
                swaps_per_worker_second_excluding_compile=rendered["glide_swaps"] * 1000 / runtime,
                triangles_per_worker_second_excluding_compile=rendered["glide_triangles"] * 1000 / runtime)
        result.append(segment)
    return result


def report_path(console, kind):
    marker = {"report": "wrote", "vga": "verify-shot:", "glide": "Glide verify-shot:"}[kind]
    paths = re.findall(r"^\[benchmark\] " + re.escape(marker) + r" (.+)$", console, re.M)
    if len(paths) != 1:
        raise ValueError(f"Expected exactly one {kind} artifact; got {len(paths)}")
    return Path(paths[0].strip())


def check_report(report, pipeline, frame_count,
                 cpu="pentium_2", cpu_mhz=300, ram_mb=64, cfg=False, duration_divisor=0):
    pipeline_label = "synchronous" if pipeline == "sync" else "async"
    memory_path = "raw contiguous 4 KiB read/write apertures"
    generation = {"pentium_2": "p2/mmx", "pentium_3": "p3/sse"}[cpu]
    required_policy = [f"guest clock : fixed {cpu_mhz} MHz", f"cpu generation = {generation}",
                     ("shared CFG = on; up to 64 basic blocks; forward direct edges; backedge/cycle-budget checkpoints"
                      if cfg else "shared CFG = off; shared linear owners"),
                     f"ram                = {ram_mb}_mb",
                     "x87_mode           = 2", "x87_note_publication = 0"]
    if duration_divisor:
        required_policy.append(f"shared block duration = target-hz={cpu_mhz * 1000000}, "
            f"divisor={duration_divisor}, modeled-cycle-limit={cpu_mhz * 1000000 // duration_divisor},")
    if pipeline == "ci":
        required_policy.append("native tier = disabled")
        if re.search(r"^\s*(?:compile pipeline\s*=|JIT compile\s*:)", report, re.M):
            raise ValueError("Pure CI report contains native compilation")
    else:
        required_policy += [f"memory path = {memory_path}",
                            f"compile pipeline = {pipeline_label}, threshold=1"]
    # Older frozen references used guest-hz for the same configured clock.
    report = report.replace("shared block duration = guest-hz=",
                            "shared block duration = target-hz=")
    for required in required_policy:
        if required not in report:
            raise ValueError(f"Unexpected run policy: missing {required!r}")
    # Production builds compile these observers out; diagnostic builds report them.
    for line in report.splitlines():
        if re.match(r"\s*(?:diagnostics|compile report|native code map) =", line) and re.search(r"(?:=|\b)on\b", line):
            raise ValueError("Runtime profiling was enabled during the benchmark")
    frames = re.search(r"^frames\s+: (\d+)\s*$", report, re.M)
    if not frames or int(frames[1]) != frame_count:
        raise ValueError("Incomplete benchmark report")
    normalization = re.findall(r"^synchronous JIT normalization .*", report, re.M)
    if pipeline == "sync" and len(normalization) != 1:
        raise ValueError("Missing synchronous compile-subtracted measurement")
    if pipeline != "sync" and normalization:
        raise ValueError("Only synchronous native compilation can be subtracted")
    return normalization[0] if normalization else None


def check_ci_console(console):
    if "contiguous 4 KiB pages" not in console:
        raise ValueError("Pure CI run did not confirm contiguous 4 KiB memory")
    if "[x86-native] enabled" in console:
        raise ValueError("Native tier was enabled during a pure CI run")
    # HOT/SLOW publishes CI landings in the same bank counted as "jit".
    # These are publication counters, not native execution/compilation counts.
    # Tier isolation is established by --pc-execution ci and check_report instead.


def run_owned(command, env, output, cwd, timeout):
    """Capture this GUI's wait4 resource usage, not a wrapper's or a sampler's."""
    child = None
    def cancelled(signum, frame):
        raise KeyboardInterrupt("Replay cancelled")

    previous_term = signal.signal(signal.SIGTERM, cancelled)
    try:
        with PowerMonitor(output / "power-source.log") as power, \
                (output / "console.log").open("w") as log:
            started = time.monotonic()
            try:
                child = subprocess.Popen(command, env=env, cwd=cwd, stdout=log,
                                         stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
                while True:
                    power.check()
                    pid, status, usage = os.wait4(child.pid, os.WNOHANG)
                    if pid:
                        child.returncode = os.waitstatus_to_exitcode(status)
                        # Validate the final interval too, after reaping and before accepting timings.
                        power.check()
                        if child.returncode:
                            raise subprocess.CalledProcessError(child.returncode, command)
                        return {"process_user_seconds": usage.ru_utime,
                                "process_system_seconds": usage.ru_stime,
                                "process_max_rss_bytes_macos": usage.ru_maxrss,
                                "process_minor_faults": usage.ru_minflt,
                                "process_major_faults": usage.ru_majflt,
                                "process_voluntary_context_switches": usage.ru_nvcsw,
                                "process_involuntary_context_switches": usage.ru_nivcsw,
                                "whole_process_wall_seconds_including_startup_and_teardown":
                                    time.monotonic() - started}
                    if time.monotonic() - started > timeout:
                        raise TimeoutError(f"Owned GUI exceeded {timeout}s; timing invalid")
                    time.sleep(0.5)
            finally:
                stop_owned(child)
    finally:
        signal.signal(signal.SIGTERM, previous_term)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("el1", "legacy"),
                        help="EL1 normally; legacy explicitly selects process execution")
    parser.add_argument("workload", choices=FIXTURES)
    parser.add_argument("output", type=Path)
    parser.add_argument("--binary", type=Path, default=BINARY)
    parser.add_argument("--cwd", type=Path, default=LAB,
                        help="Replay working directory; may contain an isolated portable profile")
    parser.add_argument("--binary-sha256", help="Require this binary checksum; every executed run records its actual checksum")
    parser.add_argument("--pipeline", choices=("sync", "async", "ci"), default="sync",
                        help="ci disables native compilation and execution")
    parser.add_argument("--power", choices=("lpm", "full"), default="full")
    parser.add_argument("--cpu", choices=("pentium_2", "pentium_3"), default="pentium_2")
    parser.add_argument("--cpu-mhz", type=int, default=300)
    parser.add_argument("--ram-mb", type=int, default=64)
    parser.add_argument("--cfg", action="store_true", help="Use shared CFG owners within an explicit duration budget")
    parser.add_argument("--duration-divisor", type=int, choices=(0, 1100, 2200), default=0)
    refs = parser.add_mutually_exclusive_group()
    refs.add_argument("--reference", type=Path, help="Completed CI reference for this configuration")
    refs.add_argument("--record-reference", action="store_true",
                      help="Create a fresh CI reference; visual workload validation remains required")
    parser.add_argument("--reference-captures", action="store_true",
                        help="Add diagnostic images to --record-reference; excludes it from performance results")
    parser.add_argument("--execute", action="store_true", help="Requires prior user approval")
    parser.add_argument("--timeout", type=float, default=7200)
    args = parser.parse_args()
    if args.record_reference and args.pipeline != "ci":
        parser.error("A new correctness reference must use pure CI")
    if args.reference_captures and not args.record_reference:
        parser.error("Diagnostic reference captures require --record-reference")
    if args.cfg and not args.duration_divisor:
        parser.error("Shared CFG requires an explicit duration divisor")
    configuration = {"cpu": args.cpu, "cpu_mhz": args.cpu_mhz, "ram_mb": args.ram_mb}
    if args.duration_divisor:
        configuration.update(cfg=args.cfg, duration_divisor=args.duration_divisor)
    if configuration != {"cpu": "pentium_2", "cpu_mhz": 300, "ram_mb": 64} and not (
            args.reference or args.record_reference):
        parser.error("Changed machine or graph policy requires a matching reference or --record-reference")
    fixture = FIXTURES[args.workload]
    output = args.output.resolve()
    bundle = WORK / "deus-ex-benchmarks" / fixture["zip"]
    command = [str(args.binary.resolve()), "--el1" if args.mode == "el1" else "--legacy"]
    command += ["--benchmark", str(bundle)]
    env = environment(args.mode, fixture, output, args.pipeline)
    if configuration != {"cpu": "pentium_2", "cpu_mhz": 300, "ram_mb": 64}:
        env.update(PC_BENCH_CPU=args.cpu, PC_BENCH_CPU_MHZ=str(args.cpu_mhz),
                   PC_BENCH_RAM_MB=str(args.ram_mb))
    command += ["--pc-execution", "ci" if args.pipeline == "ci" else "jit-" + args.pipeline,
                "--pc-cfg", str(int(args.cfg)), "--pc-jit-threshold", "0"]
    if args.duration_divisor:
        command += ["--pc-block-duration-divisor", str(args.duration_divisor)]
    if args.reference_captures:
        # Correctness reference only. Sparse captures prove that retimed inputs still
        # reach the cinematic; no timings from this instrumented run are performance results.
        env.update(PC_BENCH_FRAME_CAPTURE_DIR=str(output / "captures"),
                   PC_BENCH_FRAME_CAPTURE_START="3500", PC_BENCH_FRAME_CAPTURE_END=str(fixture["frames"] - 1),
                   PC_BENCH_FRAME_CAPTURE_EVERY="500")
    plan = {"mode": args.mode, "workload": args.workload, "pipeline": args.pipeline,
            "configuration": configuration,
            "record_reference": args.record_reference,
            "reference_captures": args.reference_captures,
            "reference": str(args.reference.resolve()) if args.reference else None,
            "power_required": args.power, "binary_sha256_required": args.binary_sha256,
            "memory_layout": "contiguous",
            "bundle_sha256_required": fixture["sha256"], "command": command,
            "environment": env, "cwd": str(args.cwd.resolve()), "output": str(output),
            "durable_mapping_journal_included_in_el1_cost": False,
            "worker_timing": "SDL elapsed time, not OS CPU time; includes blocking/preemption",
            "process_cpu_timing": "wait4 user+system, all GUI/worker/compiler threads",
            "correctness_scope": "per-frame cycles/swaps/triangles and final shots; not full RAM"}
    if not args.execute:
        print(json.dumps(plan, indent=2))
        return
    if sys.platform != "darwin":
        parser.error("This EL1 benchmark runner requires macOS")
    if output.exists():
        parser.error("Output must be new; never overwrite a completed or live run")
    binary_sha256 = sha256(args.binary)
    if (args.binary_sha256 and binary_sha256 != args.binary_sha256) or sha256(bundle) != fixture["sha256"]:
        parser.error("Required binary or canonical bundle checksum differs")
    plan["binary_sha256"] = binary_sha256
    if shutil.disk_usage(output.parent).free < 7 * 1024**3:
        parser.error("Need at least 7 GiB free; no automatic disk deletion")
    if args.reference:
        reference_manifest = json.loads((args.reference / "manifest.json").read_text())
        for field in ("configuration", "workload", "bundle_sha256_required", "mode"):
            if reference_manifest.get(field) != plan[field]:
                parser.error(f"Reference has a different {field}")
        reference_summary = json.loads((args.reference / "summary.json").read_text())
        if reference_manifest.get("pipeline") != "ci" or not reference_summary.get("reference_created"):
            parser.error("Reference is not a completed pure CI reference")
    before = subprocess.check_output(["/usr/bin/pmset", "-g", "custom"], text=True)
    if settings_power(before) != args.power:
        parser.error("Set the approved power mode before running; harness will not change it")
    output.mkdir()
    (output / "manifest.json").write_text(json.dumps(plan, indent=2) + "\n")
    (output / "power-before.txt").write_text(before)
    usage = run_owned(command, env, output, args.cwd.resolve(), args.timeout)
    after = subprocess.check_output(["/usr/bin/pmset", "-g", "custom"], text=True)
    (output / "power-after.txt").write_text(after)
    (output / "process-usage.json").write_text(json.dumps(usage, indent=2) + "\n")
    if settings_power(after) != args.power:
        raise ValueError("Power mode changed; timing invalid")
    console = (output / "console.log").read_text()
    if "ERROR GETTING FILE" in console:
        raise ValueError("Required firmware is missing; replay did not boot")
    reference_dir = args.reference or (LAB / fixture["reference"])
    reference_console = None if args.record_reference else (reference_dir / "console.log").read_text()
    rows = read_frames(output / "frames.csv")
    if len(rows) != fixture["frames"]:
        raise ValueError("Incomplete replay")
    if not args.record_reference:
        reference_rows = read_frames(reference_dir / ("frames.csv" if args.reference else "video-frames.csv"))
        expected_final = tuple(int(reference_rows[-1][key]) for key in WORK_FIELDS[1:]) if args.reference else fixture["final"]
        compare_work(reference_rows, rows, expected_final)
    for kind, filename in (("report", "report.txt"), ("vga", "verify-vga.png"),
                           ("glide", "verify-glide.png")):
        source = report_path(console, kind)
        if kind != "report" and reference_console is not None and sha256(source) != sha256(report_path(reference_console, kind)):
            raise ValueError(f"Final {kind} shot differs from full correctness reference")
        shutil.copy2(source, output / filename)
    normalization = check_report((output / "report.txt").read_text(), args.pipeline, len(rows),
                                 **configuration)
    if args.pipeline == "ci":
        check_ci_console(console)
    if args.mode == "el1":
        check_el1_console(console)
    # Pure CI has no native compile time. Only the reported synchronous segment
    # has a separable compile total; do not invent one for other/async segments.
    compilation = ({name: 0.0 for name, _, _ in fixture["segments"]} if args.pipeline == "ci"
                   else compile_times(normalization) if args.pipeline == "sync" else {})
    summary = {"matched_work": not args.record_reference, "reference_created": args.record_reference,
               "workload_visual_validation_required": args.record_reference,
               "normalization": normalization,
               "segments": segments(rows, fixture["segments"], compile_ms=compilation), "process_usage": usage,
               "el1_terminal_metrics": [line for line in console.splitlines()
                   if line.startswith(("[el1] VM destroyed", "[el1-pc] resident"))]}
    (output / "summary.json").write_text(json.dumps(summary, indent=2) + "\n")
    print(json.dumps(summary, indent=2))


if __name__ == "__main__":
    main()
