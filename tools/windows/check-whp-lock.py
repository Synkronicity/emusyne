"""Check LOCK RMW page faults, commit, code protection and fault clocks in WHP."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--exe', type=Path, default=root / 'cmake-build-windows-whp-release/emusyne-headless/whp-pc-span-smoke.exe')
parser.add_argument('--output', type=Path, default=root / 'cmake-build-whp-benchmark/native-lock/whp')
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
env = dict(os.environ)
env['PATH'] = 'C:/llvm-mingw/bin;C:/llvm-mingw/x86_64-w64-mingw32/bin;' + env['PATH']
for key in list(env):
    if key.startswith(('PC_CI_', 'PC_NATIVE_', 'PC_SPAN_', 'WHP_PROFILE_')):
        del env[key]
results = []
for fault in ('repair', 'absent', 'readonly', 'code-prefix', 'code-suffix', 'code-both'):
    oracle = None
    for tier in ('ci', 'mir', 'native'):
        name = f'{tier}-lock-rmw-{fault}'
        child = dict(env, PC_CI_PARA='1' if tier == 'native' else '0')
        run = subprocess.run([str(args.exe.resolve()), 'lock-rmw', fault, 'ci' if tier == 'ci' else 'native'],
                             cwd=root, env=child, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
        log = run.stdout.decode('utf-8', errors='replace')
        match = re.search(r'lock-clock=(\d+) saved-flags=([0-9a-f]+)', log)
        state = (int(match[1]), int(match[2], 16)) if match else None
        if tier == 'ci':
            oracle = state
        passed = (run.returncode == 0 and ' PASS' in log and ' FAIL' not in log and state == oracle
                  and (fault not in ('absent', 'readonly') or state is not None))
        row = dict(case=name, status='PASS' if passed else 'FAIL', exit=run.returncode,
                   fault_state=state, ci_fault_state=oracle)
        (args.output / (name + '.log')).write_text(log, encoding='utf-8')
        results.append(row)
        print(json.dumps(row), flush=True)
        (args.output / 'results.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
print(f"{sum(row['status'] == 'PASS' for row in results)}/{len(results)} PASS", flush=True)
raise SystemExit(any(row['status'] != 'PASS' for row in results))
