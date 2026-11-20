"""Run FX image/cold-store regressions under WHP; default to follows-host FP."""
import argparse
import json
import os
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--exe', type=Path, default=root / 'cmake-build-windows-whp-release/emusyne-headless/whp-p3-fxstate-tests.exe')
parser.add_argument('--output', type=Path, default=root / 'cmake-build-whp-benchmark/whp-fxstate')
parser.add_argument('--scenario', action='append', choices=(
    'slow-save-host', 'slow-save-host-checked', 'slow-save-host-empty',
    'fp32', 'fp64', 'mixed', 'soft', 'nosse', 'rare', 'save-fault', 'restore-fault',
    'mxcsr', 'align', 'timing', 'class-change', 'slow-save', 'slow-save-checked', 'slow-save-empty'))
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
env = {k: v for k, v in os.environ.items() if not k.startswith(
    ('PC_CI_', 'PC_NATIVE_', 'WHP_PROFILE_', 'PC_X87_', 'PC_REP_'))}
env['PATH'] = 'C:/llvm-mingw/bin;C:/llvm-mingw/x86_64-w64-mingw32/bin;' + env['PATH']
rows = []
for tier in ('ci', 'native'):
    for case in args.scenario or ('slow-save-host', 'slow-save-host-checked', 'slow-save-host-empty'):
        for rc in range(4):
            row = dict(tier=tier, case=case, rounding=rc, status='FAIL')
            try:
                run = subprocess.run([str(args.exe.resolve()), tier, case, str(rc)], cwd=root,
                    env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=90,
                    creationflags=subprocess.CREATE_NO_WINDOW)
                (args.output / f'{tier}-{case}-{rc}.log').write_bytes(run.stdout)
                row['exit'] = run.returncode
                if run.returncode == 0 and b' PASS' in run.stdout:
                    row['status'] = 'PASS'
            except (OSError, subprocess.TimeoutExpired) as error:
                row['error'] = str(error)
            rows.append(row)
            print(json.dumps(row), flush=True)
(args.output / 'results.json').write_text(json.dumps(rows, indent=2) + '\n')
raise SystemExit(any(row['status'] != 'PASS' for row in rows))
