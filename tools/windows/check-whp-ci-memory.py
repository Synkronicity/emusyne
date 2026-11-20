"""Exercise production CI memory faults through WHP, one machine per process."""
import argparse
import json
import os
import re
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[2]
exe = root / 'cmake-build-windows-clang-mingw-release/emusyne-headless/whp-pc-span-smoke.exe'
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--exe', type=Path, default=exe)
parser.add_argument('--tier', choices=['ci', 'native'], default='ci')
parser.add_argument('--native-backend', choices=['mir', 'hybrid'], default='mir')
parser.add_argument('--case', action='append', help='Only these operation-fault cases')
parser.add_argument('--output', type=Path, default=root / 'cmake-build-whp-benchmark/raw-ci-span')
args = parser.parse_args()
exe = args.exe.resolve()
out = args.output
out.mkdir(parents=True, exist_ok=True)
env = os.environ.copy()
env['PATH'] = 'C:/llvm-mingw/bin;C:/llvm-mingw/x86_64-w64-mingw32/bin;' + env['PATH']
for key in list(env):
    if key.startswith(('PC_CI_', 'PC_NATIVE_', 'WHP_PROFILE_')):
        del env[key]
env['PC_CI_PARA'] = '1' if args.native_backend == 'hybrid' and args.tier == 'native' else '0'
operations = ['read', 'read-x87', 'imul', 'mul', 'imul-one', 'div', 'idiv', 'div-x87', 'idiv-x87', 'write', 'writeimm', 'push', 'repzero', 'rmw', 'fload64', 'fload80', 'fstore', 'fstore64',
              'fstore80', 'fload64-x87', 'fload80-x87', 'fadd64-x87', 'fstore-x87', 'fstore64-x87', 'fstore80-x87',
              'mmxload', 'mmxstore', 'mmxload-x87', 'mmxstore-x87', 'mmxntstore-x87',
              'xmmload-x87', 'xmmstore-x87', 'mmxunpackb-x87', 'mmxunpackw-x87', 'mmxunpackd-x87',
              'lods', 'stos', 'movs']
faults = ['repair', 'absent', 'readonly', 'wrap', 'wrap-unmapped', 'wrap-absent',
          'wrap-readonly', 'top-inpage', 'top-inpage-absent', 'top-inpage-readonly',
          'a16-repair', 'a16-absent', 'a16-readonly']
cases = [(op, fault) for op in operations for fault in faults]
cases += [('mmxntstore-x87', 'alignment-check')]
cases += [(op, fault) for op in ('div', 'idiv', 'div-reg', 'idiv-reg', 'div-x87', 'idiv-x87')
          for fault in ('divide-zero', 'divide-overflow')]
cases += [(op, 'repair') for op in ('div-reg', 'idiv-reg')]
cases += [(op, fault) for op in ('div8', 'idiv8', 'div16', 'idiv16',
                                'div8-reg', 'idiv8-reg', 'div16-reg', 'idiv16-reg',
                                'div-high', 'idiv-high', 'div8-high', 'idiv8-high', 'div16-high', 'idiv16-high')
          for fault in ('divide-zero', 'divide-overflow')]
cases += [(op, 'repair') for op in ('div8', 'idiv8', 'div16', 'idiv16', 'div8-reg', 'idiv8-reg', 'div16-reg', 'idiv16-reg')]
cases += [(op, 'repair') for op in ('read-loop', 'read-loop-x87', 'read-counted-loop', 'read-counted-loop-x87')]
cases += [(op, fault) for op in ['write', 'writeimm', 'push', 'rmw', 'fstore', 'fstore64', 'fstore80',
                               'fstore-x87', 'fstore64-x87', 'fstore80-x87', 'mmxstore', 'mmxstore-x87', 'mmxntstore-x87',
                               'xmmstore-x87', 'stos', 'movs']
          for fault in ['code-prefix', 'code-suffix', 'code-both']]
if args.case:
    selected = set(args.case)
    cases = [(op, fault) for op, fault in cases if f'{op}-{fault}' in selected]
    if len(cases) != len(selected):
        parser.error('Unknown or duplicate case selection')
results = []
for op, fault in cases:
    name = f'{op}-{fault}'
    try:
        run = subprocess.run([str(exe), op, fault, args.tier], cwd=root, env=env,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
        log = run.stdout.decode('utf-8', errors='replace')
        passed = run.returncode == 0 and ' PASS' in log and ' FAIL' not in log
        clock_label='loop-clock' if op in ('read-loop', 'read-loop-x87', 'read-counted-loop', 'read-counted-loop-x87') else \
                    'divide-clock' if op.startswith(('div','idiv')) and 'divide-clock=' in log else \
                    'mmx-clock' if op.startswith('mmxntstore') and 'mmx-clock=' in log else None
        if clock_label and passed:
            oracle = subprocess.run([str(exe), op, fault, 'ci'], cwd=root, env=env,
                                    stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                    timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
            oracle_log = oracle.stdout.decode('utf-8', errors='replace')
            actual_clock = re.search(clock_label+r'=(\d+)', log)
            expected_clock = re.search(clock_label+r'=(\d+)', oracle_log)
            passed = (oracle.returncode == 0 and ' PASS' in oracle_log and
                      actual_clock is not None and expected_clock is not None and
                      actual_clock.group(1) == expected_clock.group(1))
            log += '\nCI clock oracle:\n' + oracle_log
        row = dict(operation=op, fault=fault, status='PASS' if passed else 'FAIL', exit=run.returncode)
    except subprocess.TimeoutExpired as error:
        log = (error.stdout or b'').decode('utf-8', errors='replace')
        row = dict(operation=op, fault=fault, status='TIMEOUT')
    (out / (name + '.log')).write_text(log, encoding='utf-8')
    results.append(row)
    print(json.dumps(row), flush=True)
(out / 'results.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
print(f"{sum(r['status'] == 'PASS' for r in results)}/{len(results)} PASS", flush=True)
raise SystemExit(any(r['status'] != 'PASS' for r in results))
