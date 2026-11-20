"""Compare registered native device callbacks and fault state in real WHP."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--x87-mode', type=int, choices=(3,), default=3)
parser.add_argument('--scalar', action='store_true')
args = parser.parse_args()

root = Path(__file__).resolve().parents[2]
exe = root / 'cmake-build-windows-whp-release/emusyne-headless/whp-pc-span-smoke.exe'
output = root / 'cmake-build-whp-benchmark/device-call/whp'
if args.x87_mode == 3:
    output = root / 'cmake-build-whp-benchmark/direct-hardware/whp'
if args.scalar:
    output = root / 'cmake-build-whp-benchmark/scalar-call/whp'
output.mkdir(parents=True, exist_ok=True)
env = dict(os.environ)
env['PATH'] = 'C:/llvm-mingw/bin;C:/llvm-mingw/x86_64-w64-mingw32/bin;' + env['PATH']
for key in list(env):
    if key.startswith(('PC_CI_', 'PC_NATIVE_', 'PC_SPAN_', 'WHP_PROFILE_', 'PC_X87_')):
        del env[key]
env['PC_X87_MODE'] = str(args.x87_mode)
results = []
operations = ('scalar-read', 'scalar-read-x87') if args.scalar else ('device-read', 'device-read-x87')
for operation in operations:
    for fault in ('repair', 'absent', 'readonly'):
        oracle = None
        for tier in ('ci', 'mir', 'native'):
            name = f'{tier}-{operation}-{fault}'
            child = dict(env, PC_CI_PARA='1' if tier == 'native' else '0')
            run = subprocess.run([str(exe), operation, fault, 'ci' if tier == 'ci' else 'native'],
                                 cwd=root, env=child, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                 timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
            log = run.stdout.decode('utf-8', errors='replace')
            match = re.search(r'device-clock=(\d+) saved-flags=([0-9a-f]+)', log)
            state = (int(match[1]), int(match[2], 16)) if match else None
            if args.scalar:
                calls = re.search(r'scalar-calls=(\d+)', log)
                state = (state, int(calls[1]) if calls else None)
            if tier == 'ci':
                oracle = state
            passed = (run.returncode == 0 and ' PASS' in log and ' FAIL' not in log
                      and state == oracle and (fault != 'absent' or state is not None))
            row = dict(case=name, status='PASS' if passed else 'FAIL', exit=run.returncode,
                       fault_state=state, ci_fault_state=oracle)
            (output / (name + '.log')).write_text(log, encoding='utf-8')
            results.append(row)
            print(json.dumps(row), flush=True)
            (output / 'results.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
print(f"{sum(row['status'] == 'PASS' for row in results)}/{len(results)} PASS", flush=True)
raise SystemExit(any(row['status'] != 'PASS' for row in results))
