#!/usr/bin/env python3
"""Run the machine-readable VICE C64 tests against emusyne-headless.

The VICE corpus stays external. This script reads its c64-testlist.in, selects
tests Emusyne can currently launch as standalone PRGs, and honors the per-test
emulated-cycle timeout.
"""

from __future__ import annotations

import argparse
import csv
import json
import re
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path


@dataclass(frozen=True)
class Test:
    relative_path: str
    program: str
    cycles: int
    options: tuple[str, ...]

    @property
    def name(self) -> str:
        return f"{self.relative_path}{self.program}"


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser()
    parser.add_argument("--testprogs", type=Path, required=True,
                        help="VICE-testprogs checkout")
    backend = parser.add_mutually_exclusive_group(required=True)
    backend.add_argument("--headless", type=Path,
                        help="emusyne-headless executable")
    backend.add_argument("--vice", type=Path, help="reference x64sc executable")
    parser.add_argument("--vice-data", type=Path, help="uninstalled VICE source data directory")
    parser.add_argument("--vice-seed", type=int, default=0, help="reference emulator random seed")
    parser.add_argument("--bios", type=Path,
                        help="directory containing the three cataloged C64 ROMs")
    parser.add_argument("--json", type=Path, help="save results, commands and full emulator output")
    parser.add_argument("--reference-results", type=Path,
                        help="only run tests with PASS results in this same-mode VICE JSON report")
    parser.add_argument("--host-timeout", type=float, default=120,
                        help="wall-clock timeout per process, including startup (seconds)")
    parser.add_argument("--mode", choices=("c64.ntsc", "c64.pal"), default="c64.ntsc")
    parser.add_argument("--filter", default="", help="substring matched against the test path")
    parser.add_argument("--limit", type=int, default=0, help="maximum runnable tests; zero means all")
    parser.add_argument("--max-cycles", type=int, default=0,
                        help="skip tests with a larger emulated-cycle timeout; zero means no cap")
    parser.add_argument("--list", action="store_true", help="list the selection without running it")
    parser.add_argument("--verbose", action="store_true", help="show emulator output for passing tests")
    args = parser.parse_args()
    if args.headless and not args.bios:
        parser.error("--bios is required with --headless")
    if args.host_timeout <= 0:
        parser.error("--host-timeout must be positive")
    if args.vice and args.reference_results:
        parser.error("--reference-results filters Emusyne runs, not reference runs")
    return args


def reference_passes(report: dict, mode: str) -> set[str]:
    if report.get("mode") != mode:
        raise ValueError("reference report mode does not match --mode")
    if report.get("backend", "vice") != "vice":
        raise ValueError("reference report must be produced by VICE")
    # Older reports have no backend field; their recorded invocation still
    # needs to be a VICE debug-cartridge run, not an Emusyne result.
    outcomes: dict[str, list[str]] = {}
    for result in report["results"]:
        if "-debugcart" not in result.get("command", []):
            raise ValueError("reference result is not a VICE debug-cartridge run")
        outcomes.setdefault(result["name"], []).append(result["outcome"])
    return {name for name, values in outcomes.items() if all(v == "PASS" for v in values)}


def classify(returncode: int, output: str, expected_failure: bool, vice: bool) -> str:
    """A crash or startup error is never evidence of an expected test failure."""
    pattern = r"DBGCART: exit\((\d+)\)" if vice else r"TESTBENCH (?:PASS|FAIL) code=([0-9A-Fa-f]{2})"
    match = re.search(pattern, output)
    if match:
        value = int(match[1], 10 if vice else 16)
        if returncode != (value if vice else int(value != 0)):
            return "ERROR"
        return ("XPASS" if value == 0 else "XFAIL") if expected_failure else ("PASS" if value == 0 else "FAIL")
    if "TESTBENCH TIMEOUT" in output or (vice and "cycle limit reached" in output):
        return "TIMEOUT"
    if not vice and returncode == 3 and "testbench mode is unsupported" in output:
        return "UNSUPPORTED"
    return "ERROR"


def load_tests(testprogs: Path) -> list[Test]:
    testlist = testprogs / "testbench" / "c64-testlist.in"
    result: list[Test] = []
    with testlist.open(newline="", encoding="utf-8", errors="replace") as source:
        for raw in source:
            if not raw.strip() or raw.lstrip().startswith("#"):
                continue
            row = next(csv.reader([raw]))
            if len(row) < 4 or row[2].strip() != "exitcode" or not row[1].strip():
                continue
            try:
                cycles = int(row[3])
            except ValueError:
                continue
            result.append(Test(row[0].strip(), row[1].strip(), cycles,
                               tuple(item.strip() for item in row[4:] if item.strip())))
    return result


def unsupported_reason(test: Test, mode: str) -> str | None:
    for option in test.options:
        if option.startswith("comment:") or option.startswith("warn:") or option == "expect:error":
            continue
        if option == "vicii-pal":
            if mode == "c64.pal":
                continue
            return "PAL-only"
        if option == "vicii-ntsc":
            if mode == "c64.ntsc":
                continue
            return "NTSC-only"
        if option == "expect:timeout":
            return "expected timeout"
        if option == "cia-new":
            continue
        if option == "cia-old":
            return "old 6526 CIA model"
        return f"unsupported option {option}"
    if test.cycles <= 0:
        return "no automated timeout"
    return None


def main() -> int:
    args = parse_args()
    testprogs = args.testprogs.resolve()
    executable = (args.vice or args.headless).resolve()
    testbench_dir = testprogs / "testbench"

    if not executable.is_file():
        print(f"emulator executable not found: {executable}", file=sys.stderr)
        return 2
    if not (testbench_dir / "c64-testlist.in").is_file():
        print(f"VICE C64 test list not found under: {testprogs}", file=sys.stderr)
        return 2

    selected: list[tuple[Test, Path]] = []
    skipped = 0
    reference_skipped = 0
    allowed = None
    if args.reference_results:
        try:
            allowed = reference_passes(json.loads(args.reference_results.read_text()), args.mode)
        except (OSError, ValueError, KeyError, TypeError) as error:
            print(f"invalid reference report: {error}", file=sys.stderr)
            return 2
    for test in load_tests(testprogs):
        if args.filter and args.filter not in test.name:
            continue
        if args.max_cycles and test.cycles > args.max_cycles:
            skipped += 1
            continue
        reason = unsupported_reason(test, args.mode)
        program = (testbench_dir / test.relative_path / test.program).resolve()
        if reason or not program.is_file():
            skipped += 1
            continue
        if allowed is not None and test.name not in allowed:
            reference_skipped += 1
            continue
        selected.append((test, program))
        if args.limit and len(selected) >= args.limit:
            break

    if args.list:
        for test, _ in selected:
            print(f"{test.cycles:>9}  {test.name}")
        print(f"selected={len(selected)} skipped={skipped} reference_skipped={reference_skipped}")
        return 0

    counts = {"PASS": 0, "FAIL": 0, "XFAIL": 0, "XPASS": 0, "TIMEOUT": 0,
              "UNSUPPORTED": 0, "ERROR": 0}
    results = []
    for index, (test, program) in enumerate(selected, 1):
        if args.vice:
            command = [str(executable), "-default", "-console", "-seed", str(args.vice_seed),
                       "+logtofile", "-warp", "+sound",
                       "-model", "c64c" if args.mode == "c64.pal" else "ntsc",
                       "-debugcart", "-jamaction", "1", "-autostartprgmode", "1",
                       "-limitcycles", str(test.cycles)]
            if args.vice_data:
                command += ["-directory", str(args.vice_data.resolve())]
            command += [str(program)]
        else:
            command = [str(executable), args.mode, str(program), "--bios", str(args.bios.resolve()),
                       "--testbench", "--test-cycles", str(test.cycles)]
        expected_failure = "expect:error" in test.options
        try:
            completed = subprocess.run(command, stdout=subprocess.PIPE,
                                       stderr=subprocess.STDOUT, text=True, errors="replace",
                                       timeout=args.host_timeout, check=False)
            output = completed.stdout
            returncode = completed.returncode
            outcome = classify(returncode, output, expected_failure, bool(args.vice))
        except (subprocess.TimeoutExpired, OSError) as error:
            output = str(error)
            returncode = None
            outcome = "ERROR"
        results.append(dict(name=test.name, outcome=outcome, command=command,
                            returncode=returncode, output=output))
        counts[outcome] += 1
        print(f"[{index:>4}/{len(selected)}] {outcome:<7} {test.name}")
        if args.verbose or outcome in {"FAIL", "XPASS", "TIMEOUT", "UNSUPPORTED", "ERROR"}:
            for line in output.rstrip().splitlines()[-12:]:
                print(f"             {line}")

    print("summary " + " ".join(f"{key.lower()}={value}" for key, value in counts.items())
          + f" skipped={skipped} reference_skipped={reference_skipped} selected={len(selected)}")
    if args.json:
        args.json.write_text(json.dumps(dict(mode=args.mode, backend="vice" if args.vice else "emusyne",
                                            counts=counts, results=results, skipped=skipped,
                                            reference_skipped=reference_skipped,
                                            reference_results=str(args.reference_results) if args.reference_results else None),
                                       indent=2) + "\n")
    return 1 if any(counts[key] for key in ("FAIL", "XPASS", "TIMEOUT", "ERROR")) else 0


if __name__ == "__main__":
    raise SystemExit(main())
