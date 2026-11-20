"""Compare hardware x87 control-word faults and SMC against CI and MIR under WHP."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--exe', type=Path, default=root / 'cmake-build-windows-whp-release/emusyne-headless/whp-pc-span-smoke.exe')
parser.add_argument('--output', type=Path, default=root / 'cmake-build-whp-benchmark/x87-control/whp')
parser.add_argument('--operation', action='append', choices=('fldcw', 'fnstcw', 'fnstsw'))
parser.add_argument('--fault', action='append')
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
env = dict(os.environ)
env['PATH'] = 'C:/llvm-mingw/bin;C:/llvm-mingw/x86_64-w64-mingw32/bin;' + env['PATH']
for key in list(env):
    if key.startswith(('PC_CI_', 'PC_NATIVE_', 'PC_SPAN_', 'WHP_PROFILE_')):
        del env[key]
env['PC_X87_NATIVE_PRECISION'] = 'mixed'
results, clocks = [], {}
for operation in args.operation or ('fldcw', 'fnstcw', 'fnstsw'):
    faults = ['repair', 'absent', 'readonly', 'a16-repair', 'a16-absent']
    if operation != 'fldcw':
        faults += ['code-prefix', 'code-suffix', 'code-both']
    if args.fault:
        faults = [fault for fault in faults if fault in args.fault]
    for fault in faults:
        for tier in ('ci', 'mir', 'native'):
            label = f'{tier}-{operation}-{fault}'
            child = dict(env, PC_CI_PARA='1' if tier == 'native' else '0')
            run = subprocess.run([str(args.exe.resolve()), operation + '-x87', fault,
                                  'ci' if tier == 'ci' else 'native'],
                                 cwd=root, env=child, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                 timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
            log = run.stdout.decode('utf-8', errors='replace')
            clock = re.search(r'control-clock=(\d+)', log)
            clock = int(clock[1]) if clock else None
            key = (operation, fault)
            if tier == 'ci':
                clocks[key] = clock
            passed = run.returncode == 0 and ' PASS' in log and ' FAIL' not in log and clock == clocks[key]
            row = dict(case=label, status='PASS' if passed else 'FAIL', exit=run.returncode,
                       clock=clock, ci_clock=clocks[key])
            (args.output / (label + '.log')).write_text(log, encoding='utf-8')
            results.append(row)
            print(json.dumps(row), flush=True)
            (args.output / 'results.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
print(f"{sum(r['status'] == 'PASS' for r in results)}/{len(results)} PASS", flush=True)
raise SystemExit(any(r['status'] != 'PASS' for r in results))
