"""Run Windows reuse-contract gates; failures and zero-check skips remain explicit."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(__file__).resolve().parents[2]
build = root / "cmake-build-windows-whp-release"
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--output', type=Path, default=root / 'cmake-build-whp-benchmark/jit-machinery')
parser.add_argument('--scenario', action='append', help='Run only these named contracts')
parser.add_argument('--para', action='store_true', help='Enable para in contracts that do not select their own backend')
parser.add_argument('--timeout', type=float, default=600, help='Maximum seconds per contract (REP exhaustively compiles 5,824 cases)')
parser.add_argument('--para-gate', action='store_true', help='Run only the para-* contracts')
# whp-x86-native-tests runs the suite as the emulator runs: resident, para's views and faults real.
# x86-native-tests is an ordinary process: it has the Windows-handler contracts, but is no gate for para.
parser.add_argument('--exe', type=Path, default=build / 'emusyne-headless/whp-x86-native-tests.exe')
args = parser.parse_args()
out = args.output
out.mkdir(parents=True, exist_ok=True)
env = os.environ.copy()
env["PATH"] = "C:/llvm-mingw/bin;C:/llvm-mingw/x86_64-w64-mingw32/bin;" + env["PATH"]
for key in list(env):
    if key.startswith(("PC_CI_", "PC_NATIVE_", "WHP_PROFILE_")):
        del env[key]
scenarios = ["direct-body-prefix", "profile-marker-codegen", "async-lifecycle", "para-first-execution", "para-optional-stats", "para-runtime-flags", "para-host-simd", "para-host-simd-special", "para-estimates", "mmx-emms-top",
    "ci-callable-binding", "cached-code-hash", "cached-block-page-tail",
    "crosspage-fetch-fault", "native-crosspage-ci-entry", "native-crosspage-landing",
    "native-slice-entry-interrupt", "reflected-rf-resume",
    "single-chain-entry", "slow-indexed-ci", "para-integer", "para-mmx", "para-mmx-checked", "para-mmx-segments", "para-fp", "para-fp-checked", "para-fp-segments", "para-host-x87", "para-memory", "para-control", "para-popf", "para-iret", "para-narrow-services", "para-stack", "para-stack-checked", "para-stack-segments", "para-checked", "para-segments", "para-segment-fault", "halted-deadline", "single-chain-rare-entry",
    "para-loop", "para-rdtsc", "para-imul", "para-mul", "para-div", "imul-flag-policy", "divide-bounds", "para-shift-flags", "slow-mode-ci", "para-stack-fault", "shared-instruction-budget", "shared-duration-budget", "shared-budget-shadow",
    "partial-block-abort-clock", "rep-partial-ci-clock", "rep-cold-native-entry",
    "p2-rep-prefix-clock", "rep-mixed-prefix", "p2-timestamp-prefix", "cached-terminal", "interrupt-shadow",
    "entry-fetch-write-origin", "stack-slow-self-write", "deferred-reset",
    "checked-selfmod-suffix", "checked-rep-selfmod-suffix",
    "checked-crossblock-selfmod-chain", "code-page-offspan",
    "direct-system", "lahf-deferred-parity", "direct-segment", "direct-far", "direct-string", "direct-x87", "direct-simd",
    "x64-host-x87", "x64-mmx-carriers", "x64-mmx-shift-counts", "p2-mmx-bank", "native-cfg-mmx",
    "production-cfg", "native-cfg-precision-attachment", "native-cfg-integer",
    "native-cfg-repeated-compare", "native-cfg-x87-wide", "source-aperture", "raw-fault-anchor", "reconstruction-marker-spill",
    "host-mmu-demand-resume-cycle", "hot-slow-state-base", "multiple-jret-frame", "result-bitcast",
    "para-atomic-scan", "para-bit", "para-cmpxchg8b", "para-device-call", "para-dshift", "para-fs-volatile",
    "para-group2", "para-helper-self-loop", "para-host-x87-control", "para-lazy-fpu", "para-lock",
    "para-lock-checked", "para-maskmovq", "para-real-far", "para-real-flags", "para-real-mode", "para-real-seg",
    "para-scalar-call", "para-self-loop", "para-state-terminal", "para-string", "para-string-compare",
    "para-wait-loop-idle"]
# Windows' own exception handlers, memory calls and sleeps: the ordinary process runs these.
process_only = {"production-cfg", "raw-fault-anchor", "x64-mmx-carriers", "x64-mmx-shift-counts"}
if args.exe.stem == 'whp-x86-native-tests':
    scenarios = [name for name in scenarios if name not in process_only]
if args.para_gate:
    scenarios = [name for name in scenarios if name.startswith('para-')]
if args.scenario:
    scenarios = args.scenario
results = []
for name in scenarios:
    child_env = dict(env, PC_NATIVE_SCENARIO=name)
    if args.para:
        child_env['PC_CI_PARA'] = '1'
    try:
        result = subprocess.run([str(args.exe.resolve())],
            env=child_env, cwd=root, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
            timeout=args.timeout, creationflags=subprocess.CREATE_NO_WINDOW)
        log = result.stdout.decode("utf-8", errors="replace")
        match = re.search(r"equivalence: (\d+) checks, (\d+) failed \((\d+) configuration skips\)", log)
        counts = dict(zip(("checks", "failed", "skipped"), map(int, match.groups()))) if match else {}
        status = "FAIL" if result.returncode or not match or counts["failed"] else "SKIP" if not counts["checks"] else "PASS"
        row = {"scenario": name, "status": status, "exit": result.returncode, **counts}
    except subprocess.TimeoutExpired as error:
        log = (error.stdout or b"").decode("utf-8", errors="replace")
        row = {"scenario": name, "status": "TIMEOUT"}
    (out / (name + ".log")).write_text(log, encoding="utf-8")
    results.append(row)
    print(json.dumps(row), flush=True)
(out / "results.json").write_text(json.dumps(results, indent=2), encoding="utf-8")
raise SystemExit(any(row["status"] != "PASS" for row in results))
