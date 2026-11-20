"""Check supervisor raw-memory faults and permission-view isolation through WHP."""
import argparse
import json
import os
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--exe', type=Path, default=root / 'cmake-build-windows-whp-release/emusyne-headless/whp-pc-span-smoke.exe')
parser.add_argument('--output', type=Path, default=root / 'cmake-build-whp-benchmark/supervisor-memory')
parser.add_argument('--tier', action='append', choices=['ci', 'mir', 'native'])
parser.add_argument('--quick', action='store_true')
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
env = dict(os.environ)
env['PATH'] = 'C:/llvm-mingw/bin;C:/llvm-mingw/x86_64-w64-mingw32/bin;' + env['PATH']
for key in list(env):
    if key.startswith(('PC_CI_', 'PC_NATIVE_', 'PC_SPAN_', 'WHP_PROFILE_')):
        del env[key]

operations = ['read-x87', 'write', 'rmw', 'mmxload-x87', 'mmxstore-x87', 'xmmload-x87', 'xmmstore-x87']
faults = ['repair', 'absent', 'readonly', 'wrap', 'wrap-unmapped', 'wrap-absent', 'wrap-readonly',
          'top-inpage', 'top-inpage-absent', 'top-inpage-readonly', 'a16-repair', 'a16-absent', 'a16-readonly']
if args.quick:
    operations = ['read-x87', 'write']
    faults = ['repair', 'absent', 'readonly']
cases = []
for wp in (0, 1):
    for op in operations:
        for fault in faults:
            cases.append((f'super-wp{wp}-{op}-{fault}', op, fault,
                          dict(PC_SPAN_SUPERVISOR='1', PC_SPAN_SUPERVISOR_PAGE='1', PC_SPAN_WP=str(wp))))
        if not args.quick and op in ('write', 'rmw', 'mmxstore-x87', 'xmmstore-x87'):
            for fault in ('code-prefix', 'code-suffix', 'code-both'):
                cases.append((f'super-wp{wp}-{op}-{fault}', op, fault,
                              dict(PC_SPAN_SUPERVISOR='1', PC_SPAN_SUPERVISOR_PAGE='1', PC_SPAN_WP=str(wp))))
# A supervisor alias must not make a supervisor-only page readable/writable at CPL3.
for op in operations:
    cases.append((f'user-after-super-{op}', op, 'repair',
                  dict(PC_SPAN_SUPERVISOR_PAGE='1', PC_SPAN_PREMAP_SUPERVISOR='1')))
for op in ('write', 'rmw', 'mmxstore-x87', 'xmmstore-x87'):
    cases.append((f'wp-after-noprotect-{op}', op, 'top-inpage-readonly',
                  dict(PC_SPAN_SUPERVISOR='1', PC_SPAN_SUPERVISOR_PAGE='1',
                       PC_SPAN_WP='1', PC_SPAN_PREMAP_SUPERVISOR='1')))

results = []
for tier in args.tier or ('ci', 'mir', 'native'):
    for name, op, fault, settings in cases:
        label = f'{tier}-{name}'
        child = dict(env, **settings, PC_CI_PARA='1' if tier == 'native' else '0')
        try:
            run = subprocess.run([str(args.exe.resolve()), op, fault, 'ci' if tier == 'ci' else 'native'],
                                 cwd=root, env=child, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                 timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
            log = run.stdout.decode('utf-8', errors='replace')
            passed = run.returncode == 0 and ' PASS' in log and ' FAIL' not in log
            row = dict(case=label, status='PASS' if passed else 'FAIL', exit=run.returncode)
        except subprocess.TimeoutExpired as error:
            log = (error.stdout or b'').decode('utf-8', errors='replace')
            row = dict(case=label, status='TIMEOUT')
        (args.output / (label + '.log')).write_text(log, encoding='utf-8')
        results.append(row)
        print(json.dumps(row), flush=True)
        (args.output / 'results.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
print(f"{sum(r['status'] == 'PASS' for r in results)}/{len(results)} PASS", flush=True)
raise SystemExit(any(r['status'] != 'PASS' for r in results))
