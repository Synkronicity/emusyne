"""Validate WHP frame-scoped mapping/service accounting against the runtime smoke payload."""
import argparse
import csv
import json
import os
from pathlib import Path
import subprocess

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--exe', type=Path, default=root / 'cmake-build-windows-whp-release/emusyne-host/whp-runtime-smoke.exe')
parser.add_argument('--output', type=Path, default=root / 'cmake-build-whp-benchmark/whp-profile-stats')
args = parser.parse_args()
args.output.mkdir(parents=True, exist_ok=True)
env = {k: v for k, v in os.environ.items() if not k.startswith('WHP_PROFILE_')}
env['PATH'] = 'C:/llvm-mingw/bin;C:/llvm-mingw/x86_64-w64-mingw32/bin;' + env['PATH']
results = []
for name, first, last, sample in [('stats', 0, 2, False), ('scoped', 1, 2, False), ('combined', 0, 3, True)]:
    frames_path = (args.output / (name + '.frames.csv')).resolve()
    samples_path = (args.output / (name + '.samples.csv')).resolve()
    child = dict(env, WHP_PROFILE_STATS_CSV=str(frames_path),
                 WHP_PROFILE_FIRST_FRAME=str(first), WHP_PROFILE_LAST_FRAME=str(last))
    if sample:
        child['WHP_PROFILE_CSV'] = str(samples_path)
    row = {'case': name, 'status': 'FAIL'}
    try:
        run = subprocess.run([str(args.exe.resolve())], cwd=root, env=child,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                             timeout=90, creationflags=subprocess.CREATE_NO_WINDOW)
        (args.output / (name + '.log')).write_bytes(run.stdout)
        row['exit'] = run.returncode
        assert run.returncode == 0, 'runtime payload failed'
        with frames_path.open(newline='') as source:
            frames = list(csv.DictReader(source))
        with Path(str(frames_path) + '.services.csv').open(newline='') as source:
            services = list(csv.DictReader(source))
        assert [int(r['frame']) for r in frames] == list(range(first, last)), 'frame window mismatch'
        for frame in frames:
            index = int(frame['frame'])
            assert int(frame['completed']) == 1 and int(frame['result']) == 0, 'incomplete payload'
            assert int(frame['vp_loop_wall_ns']) > 0, 'missing wall duration'
            assert int(frame['resident_faults']) == (2 if index == 0 else 0), 'fault delta mismatch'
            assert int(frame['mapped_pages']) == (4 if index == 0 else 0), 'mapping delta mismatch'
            assert int(frame['host_services']) == (1 if index == 0 else 0), 'service delta mismatch'
        assert len(services) == (1 if first == 0 else 0), 'unexpected per-service rows'
        if services:
            service = services[0]
            assert int(service['frame']) == 0 and int(service['service_id']) == 0
            assert int(service['count']) == 1 and int(service['host_ns']) > 0
            assert service['host_ns'] == service['max_host_ns']
            assert int(service['host_ns']) <= int(frames[0]['vp_loop_wall_ns'])
        if sample:
            assert len(samples_path.read_text().splitlines()) > 2, 'no cancellation samples'
        row.update(status='PASS', frames=len(frames), service_rows=len(services))
    except (OSError, AssertionError, ValueError, KeyError, subprocess.TimeoutExpired) as error:
        row['error'] = str(error)
    results.append(row)
    print(json.dumps(row), flush=True)
(args.output / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
raise SystemExit(any(r['status'] != 'PASS' for r in results))
