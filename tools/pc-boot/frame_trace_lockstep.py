#!/usr/bin/env python3
"""Run two PC benchmarks one frame at a time and stream-diff their CPU traces.

Each emulator writes its explicitly configured CPU state trace to a FIFO and stops in PC::core::finish_frame
until this controller sends SIGUSR1.  The controller reads one line from each FIFO at
a time, so pipe backpressure bounds memory even when one binary is much faster.  It
releases the next frame only after both trace delimiters and ready records agree.
"""

from __future__ import annotations

import argparse
from collections import deque
import hashlib
import json
import os
from pathlib import Path
import re
import select
import shutil
import signal
import subprocess
import sys
import time


TRACE_MAX = "18446744073709551615"
NATIVE_PREV = re.compile(r" native_prev=[0-9a-fA-F]+")
NATIVE_EXIT = re.compile(r" nexit=\d+ neip=[0-9a-fA-F]+")
TRACE_INDEX = re.compile(r"^b=\d+ ")
TRACE_HASH = re.compile(r" h=[0-9a-fA-F]+")
NATIVE_STATE = re.compile(
    r" native_prev=[^ ]+ nexit=[^ ]+ neip=[^ ]+ nta=[^ ]+ nx=[^ ]+"
    r" xready=[^ ]+ xdepth=[^ ]+")
NATIVE_ARTIFACT = re.compile(
    r" nart=[^ ]+(?: nphys=[^ ]+ nic=[^ ]+ ncells=[^ ]+)?")
CI_ARTIFACT = re.compile(r" ciart=[^ ]+ ciic=[^ ]+ cicells=[^ ]+")
FRAME_STATE = re.compile(
    r"^@frame frame=(\d+) .*? s=([0-9a-fA-F]+) mcyc=(\d+)(?: ram=([0-9a-fA-F]+))?$")


def parse_env(path: Path) -> dict[str, str]:
    result: dict[str, str] = {}
    for number, raw in enumerate(path.read_text().splitlines(), 1):
        line = raw.strip()
        if not line or line.startswith("#"):
            continue
        if "=" not in line:
            raise ValueError(f"{path}:{number}: expected KEY=VALUE")
        key, value = line.split("=", 1)
        if not key.replace("_", "a").isalnum() or key[0].isdigit():
            raise ValueError(f"{path}:{number}: invalid environment key {key!r}")
        if key in result:
            raise ValueError(f"{path}:{number}: duplicate environment key {key}")
        result[key] = value
    return result


def apply_assignments(target: dict[str, str], assignments: list[str]) -> None:
    for assignment in assignments:
        if "=" not in assignment:
            raise ValueError(f"expected KEY=VALUE, got {assignment!r}")
        key, value = assignment.split("=", 1)
        if not key.replace("_", "a").isalnum() or key[0].isdigit():
            raise ValueError(f"invalid environment key {key!r}")
        target[key] = value


def canonical(line: str, frame_state_only: bool) -> str:
    # Native provenance is intentionally diagnostic and has no CI counterpart. Everything else,
    # including the architectural hash and next-event deadline, is part of the comparison.
    stripped = line.rstrip("\n")
    if frame_state_only and stripped.startswith("@frame "):
        match = FRAME_STATE.match(stripped)
        if not match:
            raise ValueError(f"malformed frame-state row: {stripped}")
        return "@frame " + " ".join(value or "-" for value in match.groups())
    if frame_state_only and stripped.startswith("b="):
        # A CI and JIT frame can enter the same sequence of architectural virtual blocks after
        # having accumulated a different absolute entry count/hash during earlier, deliberately
        # untraced boot topology.  Artifact descriptions are diagnostics too.  Retain the complete
        # guest register/cycle/x87 payload (including xwide/xv), deadlines, and current EIP.
        stripped = TRACE_INDEX.sub("b=<tier> ", stripped)
        stripped = TRACE_HASH.sub(" h=<tier>", stripped)
        stripped = NATIVE_STATE.sub(" native=<tier>", stripped)
        stripped = NATIVE_ARTIFACT.sub(" nart=<tier>", stripped)
        stripped = CI_ARTIFACT.sub(" ciart=<tier>", stripped)
        return stripped
    stripped = NATIVE_PREV.sub(" native_prev=<tier>", stripped)
    return NATIVE_EXIT.sub(" nexit=<tier> neip=<tier>", stripped)


def copy_fixture(source: Path, destination: Path) -> None:
    destination.mkdir(parents=True)
    for name in ("benchmark.zip", "emusyne-emu.ini", "imgui.ini"):
        item = source / name
        if not item.is_file():
            raise FileNotFoundError(item)
        target = destination / name
        if name == "benchmark.zip":
            # Benchmark archives are immutable during a run and commonly contain multi-gigabyte
            # staged media. Keep paired frame comparisons O(1) in disk space when source and
            # output share a volume; cross-device callers retain the portable copy fallback.
            try:
                os.link(item, target)
                continue
            except OSError:
                pass
        shutil.copy2(item, target)


def minimal_environment(runtime: dict[str, str]) -> dict[str, str]:
    keep = ("PATH", "HOME", "USER", "LOGNAME", "TMPDIR")
    env = {key: os.environ[key] for key in keep if key in os.environ}
    env.update({"LANG": "C", "LC_ALL": "C"})
    env.update(runtime)
    return env


class LineStream:
    def __init__(self, path: Path):
        self.fd = os.open(path, os.O_RDWR)
        self.buffer = bytearray()

    def close(self) -> None:
        os.close(self.fd)


def read_line(stream: LineStream,
              processes: tuple[subprocess.Popen, subprocess.Popen], label: str) -> str:
    deadline = time.monotonic() + 180
    while True:
        newline = stream.buffer.find(b"\n")
        if newline >= 0:
            line = bytes(stream.buffer[:newline + 1])
            del stream.buffer[:newline + 1]
            return line.decode("ascii", errors="replace")
        ready, _, _ = select.select([stream.fd], [], [], 1.0)
        if ready:
            chunk = os.read(stream.fd, 65536)
            if chunk:
                stream.buffer.extend(chunk)
        failed = [(name, proc.returncode) for name, proc in zip(("left", "right"), processes)
                  if proc.poll() is not None and proc.returncode != 0]
        if failed:
            raise RuntimeError(f"process exited while waiting for {label}: {failed}")
        if time.monotonic() >= deadline:
            raise TimeoutError(f"no complete line for 180s from {label}; possible scheduler starvation")


def stop_process(proc: subprocess.Popen) -> None:
    if proc.poll() is not None:
        return
    try:
        os.killpg(proc.pid, signal.SIGTERM)
        proc.wait(timeout=5)
    except (ProcessLookupError, subprocess.TimeoutExpired):
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except ProcessLookupError:
            pass


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--left-binary", type=Path, required=True)
    parser.add_argument("--right-binary", type=Path, required=True)
    parser.add_argument("--left-env", type=Path, required=True)
    parser.add_argument("--right-env", type=Path, required=True)
    parser.add_argument("--left-frame-schedule", type=Path,
                        help="ungated async schedule to replay on the left process")
    parser.add_argument("--right-frame-schedule", type=Path,
                        help="ungated async schedule to replay on the right process")
    parser.add_argument("--left-set", action="append", default=[], metavar="KEY=VALUE",
                        help="override/add one left-process environment variable")
    parser.add_argument("--right-set", action="append", default=[], metavar="KEY=VALUE",
                        help="override/add one right-process environment variable")
    parser.add_argument("--left-arg", action="append", default=[],
                        help="explicit left-process argument; use --left-arg=--option for flags")
    parser.add_argument("--right-arg", action="append", default=[],
                        help="explicit right-process argument; use --right-arg=--option for flags")
    parser.add_argument("--fixture", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--max-frames", type=int, required=True)
    parser.add_argument("--context-lines", type=int, default=32)
    parser.add_argument("--trace-from", default=TRACE_MAX,
                        help="first virtual-block index to print in full (default: none)")
    parser.add_argument("--trace-to", default=TRACE_MAX,
                        help="one-past-last virtual-block index to print in full")
    parser.add_argument("--trace-every", default=TRACE_MAX,
                        help="checkpoint interval outside the full-detail window")
    parser.add_argument("--frame-state-only", action="store_true",
                        help="at frame rows compare final CPU/RAM state, not cumulative trace shape")
    parser.add_argument("--frame-batch", action="store_true",
                        help="compare only frame delimiters and save both complete traces on mismatch")
    parser.add_argument("--save-final-frame", action="store_true",
                        help="with --frame-batch, save both complete final-frame traces on success")
    parser.add_argument("--no-ram-hash", action="store_true",
                        help="do not hash guest RAM at each gated frame")
    args = parser.parse_args()
    # Children run from their own fixture directories. Resolve every path before changing cwd,
    # including FIFO/output paths embedded in their environment.
    for name in ("left_binary", "right_binary", "left_env", "right_env", "fixture", "output",
                 "left_frame_schedule", "right_frame_schedule"):
        value = getattr(args, name)
        if value is not None:
            setattr(args, name, value.resolve())

    if args.max_frames <= 0:
        parser.error("--max-frames must be positive")
    if args.save_final_frame and not args.frame_batch:
        parser.error("--save-final-frame requires --frame-batch")
    for binary in (args.left_binary, args.right_binary):
        if not binary.is_file() or not os.access(binary, os.X_OK):
            parser.error(f"binary is not executable: {binary}")
    if args.output.exists():
        parser.error(f"output already exists: {args.output}")

    left_dir = args.output / "left"
    right_dir = args.output / "right"
    control = args.output / "control"
    control.mkdir(parents=True)
    copy_fixture(args.fixture, left_dir)
    copy_fixture(args.fixture, right_dir)
    def digest(path: Path) -> str:
        with path.open("rb") as source:
            return hashlib.file_digest(source, "sha256").hexdigest()

    # Bind the evidence to the binaries actually launched, not to paths which a later rebuild
    # can replace. Performance controllers must not accept a historical proof for new code.
    proof = {
        "schema": 2, "status": "running", "max_frames": args.max_frames,
        "matched_frames": 0, "ram_hash": not args.no_ram_hash,
        "comparison": {"frame_state_only": args.frame_state_only,
                       "frame_batch": args.frame_batch,
                       "trace_from": args.trace_from, "trace_to": args.trace_to,
                       "trace_every": args.trace_every},
        "binary_sha256": {"left": digest(args.left_binary), "right": digest(args.right_binary)},
        "binaries": {"left": str(args.left_binary.resolve()),
                     "right": str(args.right_binary.resolve())},
        "fixture_sha256": digest(left_dir / "benchmark.zip"),
    }
    proof_path = args.output / "proof.json"
    proof_path.write_text(json.dumps(proof, indent=2) + "\n")

    paths = {
        name: control / name
        for name in ("left.trace", "right.trace", "left.ready", "right.ready")
    }
    for path in paths.values():
        os.mkfifo(path, 0o600)

    # O_RDWR keeps the FIFO readable before the child opens its writer and prevents a transient
    # EOF between startup and the first frame. The controller never writes these descriptors.
    streams = {name: LineStream(path) for name, path in paths.items()}

    left_runtime = parse_env(args.left_env)
    right_runtime = parse_env(args.right_env)
    common = {
        "PC_BENCH_MAX_FRAMES": str(args.max_frames),
    }
    left_runtime.update(common)
    right_runtime.update(common)
    # Per-side environment assignments override shared controls which have not yet migrated.
    # CPU trace selection now uses explicit arguments; reject old keys rather than ignoring them.
    apply_assignments(left_runtime, args.left_set)
    apply_assignments(right_runtime, args.right_set)
    for runtime in (left_runtime, right_runtime):
        retired = [key for key in runtime if key.startswith("PC_CI_TRACE_") or
                   key in ("PC_CI_FAULT_LOG", "PC_CI_INT_LOG", "PC_FRAME_GATE_READY",
                           "PC_FRAME_GATE_RAM_HASH", "PC_CI_NATIVE_FRAME_SCHEDULE_RECORD",
                           "PC_CI_NATIVE_FRAME_SCHEDULE_REPLAY")]
        if retired:
            raise ValueError("CPU trace environment controls were removed: " + ", ".join(retired) +
                             "; use --trace-from/to/every or --left-arg/--right-arg")
    left_runtime.update({
        "PC_BENCH_FRAME_CSV": str(left_dir / "frames.csv"),
    })
    right_runtime.update({
        "PC_BENCH_FRAME_CSV": str(right_dir / "frames.csv"),
    })
    (left_dir / "runtime-env.txt").write_text(
        "".join(f"{key}={value}\n" for key, value in sorted(left_runtime.items())))
    (right_dir / "runtime-env.txt").write_text(
        "".join(f"{key}={value}\n" for key, value in sorted(right_runtime.items())))
    proof["runtime_env_sha256"] = {
        "left": digest(left_dir / "runtime-env.txt"),
        "right": digest(right_dir / "runtime-env.txt"),
    }
    proof["frame_schedule_sha256"] = {
        side: digest(path)
        for side, path in (("left", args.left_frame_schedule), ("right", args.right_frame_schedule))
        if path is not None
    }
    proof_path.write_text(json.dumps(proof, indent=2) + "\n")

    # benchmark_load_zip derives its extraction directory from TMPDIR and the zip stem. Without
    # separate roots, two benchmark.zip processes erase and overwrite one another's 4-GiB media.
    left_tmp = left_dir / "tmp"
    right_tmp = right_dir / "tmp"
    left_tmp.mkdir()
    right_tmp.mkdir()
    left_process_env = minimal_environment(left_runtime)
    right_process_env = minimal_environment(right_runtime)
    left_process_env["TMPDIR"] = str(left_tmp)
    right_process_env["TMPDIR"] = str(right_tmp)

    trace_args = ["--pc-trace-blocks", f"{args.trace_from}:{args.trace_to}",
                  "--pc-trace-every", args.trace_every]
    left_command = [str(args.left_binary), "--benchmark", "benchmark.zip", *trace_args,
                    *args.left_arg, "--pc-trace", str(paths["left.trace"])]
    right_command = [str(args.right_binary), "--benchmark", "benchmark.zip", *trace_args,
                     *args.right_arg, "--pc-trace", str(paths["right.trace"])]
    for side, command, schedule in (("left", left_command, args.left_frame_schedule),
                                    ("right", right_command, args.right_frame_schedule)):
        command += ["--pc-frame-gate", str(paths[f"{side}.ready"])]
        if not args.no_ram_hash:
            command += ["--pc-frame-gate-ram-hash"]
        if schedule is not None:
            command += ["--pc-compile-schedule-replay", str(schedule)]
    for directory, command in ((left_dir, left_command), (right_dir, right_command)):
        (directory / "command.json").write_text(json.dumps(command, indent=2) + "\n")
    proof["command_sha256"] = {"left": digest(left_dir / "command.json"),
                               "right": digest(right_dir / "command.json")}

    left_console = (left_dir / "console.log").open("w")
    right_console = (right_dir / "console.log").open("w")
    left = subprocess.Popen(
        left_command, cwd=left_dir,
        env=left_process_env, stdout=left_console, stderr=subprocess.STDOUT,
        start_new_session=True, text=True)
    right = subprocess.Popen(
        right_command, cwd=right_dir,
        env=right_process_env, stdout=right_console, stderr=subprocess.STDOUT,
        start_new_session=True, text=True)
    processes = (left, right)
    history: deque[tuple[str, str]] = deque(maxlen=max(args.context_lines, 1))
    mismatch: tuple[int, int, str, str] | None = None

    try:
        for frame_index in range(args.max_frames):
            line_index = 0
            if args.frame_batch:
                left_frame: list[str] = []
                right_frame: list[str] = []
                left_end = right_end = False
                while not (left_end and right_end):
                    if not left_end:
                        left_line = read_line(streams["left.trace"], processes, "left trace")
                        left_frame.append(left_line)
                        left_end = left_line.startswith("@frame ")
                    if not right_end:
                        right_line = read_line(streams["right.trace"], processes, "right trace")
                        right_frame.append(right_line)
                        right_end = right_line.startswith("@frame ")
                left_canon = canonical(left_frame[-1], args.frame_state_only)
                right_canon = canonical(right_frame[-1], args.frame_state_only)
                if left_canon != right_canon:
                    mismatch = (frame_index, 0, left_frame[-1], right_frame[-1])
                    (args.output / "left-mismatch-frame.trace").write_text(
                        "".join(left_frame))
                    (args.output / "right-mismatch-frame.trace").write_text(
                        "".join(right_frame))
                    break
                if args.save_final_frame and frame_index + 1 == args.max_frames:
                    (args.output / "left-final-frame.trace").write_text("".join(left_frame))
                    (args.output / "right-final-frame.trace").write_text("".join(right_frame))
                history.append((left_frame[-1], right_frame[-1]))
            else:
                line_index = 0
                while True:
                    left_line = read_line(streams["left.trace"], processes, "left trace")
                    right_line = read_line(streams["right.trace"], processes, "right trace")
                    left_canon = canonical(left_line, args.frame_state_only)
                    right_canon = canonical(right_line, args.frame_state_only)
                    if left_canon != right_canon:
                        mismatch = (frame_index, line_index, left_line, right_line)
                        break
                    history.append((left_line, right_line))
                    left_end = left_line.startswith("@frame ")
                    right_end = right_line.startswith("@frame ")
                    if left_end or right_end:
                        if not (left_end and right_end):
                            mismatch = (frame_index, line_index, left_line, right_line)
                        break
                    line_index += 1
                if mismatch:
                    break

            left_ready = read_line(streams["left.ready"], processes, "left frame-ready")
            right_ready = read_line(streams["right.ready"], processes, "right frame-ready")
            if left_ready != right_ready:
                mismatch = (frame_index, line_index, left_ready, right_ready)
                break
            proof["matched_frames"] = frame_index + 1
            if frame_index == 0 or (frame_index + 1) % 100 == 0:
                print(f"frame {frame_index + 1}/{args.max_frames}: exact", flush=True)
            os.kill(left.pid, signal.SIGUSR1)
            os.kill(right.pid, signal.SIGUSR1)

        if mismatch:
            frame, line, left_bad, right_bad = mismatch
            report = args.output / "mismatch.txt"
            with report.open("w") as out:
                out.write(f"frame={frame} line={line}\n")
                out.write("left:  " + left_bad)
                out.write("right: " + right_bad)
                out.write("\nprevious matched lines:\n")
                for left_old, right_old in history:
                    out.write("left:  " + left_old)
                    out.write("right: " + right_old)
            print(f"mismatch at frame {frame}, line {line}: {report}", file=sys.stderr)
            proof.update(status="mismatch", matched_frames=frame)
            proof_path.write_text(json.dumps(proof, indent=2) + "\n")
            return 1

        for proc in processes:
            try:
                proc.wait(timeout=120)
            except subprocess.TimeoutExpired:
                stop_process(proc)
                raise RuntimeError("emulator did not exit after final released frame")
        codes = (left.returncode, right.returncode)
        if codes != (0, 0):
            raise RuntimeError(f"emulator exit codes: {codes}")
        print(f"all {args.max_frames} frames exact")
        proof.update(status="passed", matched_frames=args.max_frames)
        proof_path.write_text(json.dumps(proof, indent=2) + "\n")
        return 0
    except BaseException as error:
        proof.update(status="failed", error=f"{type(error).__name__}: {error}")
        proof_path.write_text(json.dumps(proof, indent=2) + "\n")
        raise
    finally:
        stop_process(left)
        stop_process(right)
        left_console.close()
        right_console.close()
        for stream in streams.values():
            stream.close()
        for path in paths.values():
            try:
                path.unlink()
            except FileNotFoundError:
                pass
        # benchmark_load_zip expands each bundle's multi-gigabyte disk image below its private
        # TMPDIR.  These are disposable process-local staging trees: keeping them after either a
        # successful comparison, a mismatch, or an early launch failure made repeated frame gates
        # consume roughly 8 GiB apiece.  The immutable benchmark.zip and all comparison artifacts
        # remain in left_dir/right_dir.
        shutil.rmtree(left_tmp, ignore_errors=True)
        shutil.rmtree(right_tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
