"""Run PSE, cached-fetch permissions and MTRR/PAT contracts on the real PC/WHP backend."""
import argparse
import json
import os
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--exe', type=Path, default=root / 'cmake-build-windows-whp-release/emusyne-headless/whp-pc-mmu-tests.exe')
parser.add_argument('--output', type=Path, default=root / 'cmake-build-whp-benchmark/mmu-correctness')
parser.add_argument('--suite', action='append', choices=['pse', 'mtrr'])
parser.add_argument('--tier', action='append', choices=['ci', 'mir', 'native'])
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
env = dict(os.environ)
env['PATH'] = 'C:/llvm-mingw/bin;C:/llvm-mingw/x86_64-w64-mingw32/bin;' + env['PATH']
for key in list(env):
    if key.startswith(('PC_CI_', 'PC_NATIVE_', 'PC_SPAN_', 'WHP_PROFILE_')):
        del env[key]
results = []
for suite in args.suite or ['pse', 'mtrr']:
    for tier in args.tier or ['ci', 'mir', 'native']:
        name = f'{suite}-{tier}'
        child = dict(env, PC_CI_PARA='1' if tier == 'native' else '0')
        try:
            run = subprocess.run([str(args.exe.resolve()), suite, 'ci' if tier == 'ci' else 'native'],
                                 cwd=root, env=child, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                 timeout=120, creationflags=subprocess.CREATE_NO_WINDOW)
            log = run.stdout.decode('utf-8', errors='replace')
            passed = run.returncode == 0 and ' PASS' in log and ' FAIL' not in log
            row = dict(case=name, status='PASS' if passed else 'FAIL', exit=run.returncode)
        except subprocess.TimeoutExpired as error:
            log = (error.stdout or b'').decode('utf-8', errors='replace')
            row = dict(case=name, status='TIMEOUT')
        (args.output / f'{name}.log').write_text(log, encoding='utf-8')
        results.append(row)
        (args.output / 'results.json').write_text(json.dumps(results, indent=2), encoding='utf-8')
        print(json.dumps(row), flush=True)
print(f"{sum(row['status'] == 'PASS' for row in results)}/{len(results)} PASS", flush=True)
raise SystemExit(any(row['status'] != 'PASS' for row in results))
