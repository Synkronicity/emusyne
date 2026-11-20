"""Check real-WHP MOVS/STOS/LODS/CMPS/SCAS partial faults against the same CI and MIR boundaries."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--exe', type=Path, default=root / 'cmake-build-windows-whp-release/emusyne-headless/whp-pc-span-smoke.exe')
parser.add_argument('--output', type=Path, default=root / 'cmake-build-whp-benchmark/native-string/whp')
operations = ('movs', 'stos', 'lods', 'rep-movs', 'rep-stos', 'rep-read', 'rep-lods',
              'cmps', 'scas', 'rep-cmps', 'rep-cmps-read', 'rep-scas')
parser.add_argument('--operation', action='append', choices=operations)
parser.add_argument("--repne", action="store_true", help="Use REPNE for comparison strings")
parser.add_argument("--seed-carry", action="store_true", help="Distinguish incoming flags from completed comparisons (Ryzen host policy)")
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
env = dict(os.environ)
env['PATH'] = 'C:/llvm-mingw/bin;C:/llvm-mingw/x86_64-w64-mingw32/bin;' + env['PATH']
for key in list(env):
    if key.startswith(('PC_CI_', 'PC_NATIVE_', 'PC_SPAN_', 'WHP_PROFILE_')):
        del env[key]
if args.repne:
    env["PC_SPAN_COMPARE_REPNE"] = "1"
if args.seed_carry:
    env["PC_SPAN_COMPARE_FAULT_FLAGS"] = "1"
results = []
for operation in args.operation or operations:
    comparison = 'cmps' in operation or 'scas' in operation
    faults = ['repair', 'absent', 'readonly']
    if operation.startswith('rep-') and not comparison:
        faults.append('underflow')
    if not comparison and operation not in ('rep-read', 'lods', 'rep-lods'):
        faults += ['code-prefix', 'code-suffix', 'code-both']
    for fault in faults:
        oracle = None
        for tier in ('ci', 'mir', 'native'):
            name = f'{tier}-{operation}-{fault}'
            child = dict(env, PC_CI_PARA='1' if tier == 'native' else '0')
            run = subprocess.run([str(args.exe.resolve()), operation, fault, 'ci' if tier == 'ci' else 'native'],
                                 cwd=root, env=child, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                 timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
            log = run.stdout.decode('utf-8', errors='replace')
            clock = re.search(r'rep-clock=(\d+)', log)
            clock = int(clock[1]) if clock else None
            if tier == 'ci':
                oracle = clock
            passed = run.returncode == 0 and ' PASS' in log and ' FAIL' not in log and clock == oracle
            row = dict(case=name, status='PASS' if passed else 'FAIL', exit=run.returncode, clock=clock, ci_clock=oracle)
            (args.output / (name + '.log')).write_text(log, encoding='utf-8')
            results.append(row)
            print(json.dumps(row), flush=True)
            (args.output / 'results.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
print(f"{sum(row['status'] == 'PASS' for row in results)}/{len(results)} PASS", flush=True)
raise SystemExit(any(row['status'] != 'PASS' for row in results))
