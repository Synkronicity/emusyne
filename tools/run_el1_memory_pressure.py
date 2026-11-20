#!/usr/bin/env python3
"""Sequential, diagnostic-only EL1 P3/500 replay. No performance claims."""
import argparse
import json
import os
from pathlib import Path
import select
import shutil
import signal
import subprocess
import sys
import time

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / 'tools'))
import run_el1_gui_benchmark as bench
from replay_power_guard import PowerMonitor, stop_owned


def execute(command, env, output, timeout):
    fifo = output / 'frame-ready.fifo'
    os.mkfifo(fifo)
    fd = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
    env['PC_FRAME_GATE_READY'] = str(fifo)
    env['PC_FRAME_GATE_RAM_HASH'] = '1'
    child = None
    frames = 0
    pending = b''
    try:
        with PowerMonitor(output / 'power-source.log') as power, (output / 'console.log').open('w') as log:
            started = time.monotonic()
            child = subprocess.Popen(command, cwd=bench.LAB, env=env, stdout=log,
                                     stderr=subprocess.STDOUT, stdin=subprocess.DEVNULL)
            while True:
                power.check()
                ready, _, _ = select.select([fd], [], [], 0.2)
                if ready:
                    pending += os.read(fd, 65536)
                    while b'\n' in pending:
                        line, pending = pending.split(b'\n', 1)
                        fields = dict(item.split('=') for item in line.decode().split())
                        frames += 1
                        if int(fields['frame']) != frames:
                            raise ValueError(f'Unexpected frame gate: {line!r}, wanted {frames}')
                        os.kill(child.pid, signal.SIGUSR1)
                        if frames % 500 == 0:
                            print(f'{output.name}: completed {frames} frames', flush=True)
                pid, status, usage = os.wait4(child.pid, os.WNOHANG)
                if pid:
                    child.returncode = os.waitstatus_to_exitcode(status)
                    power.check()
                    if child.returncode:
                        raise subprocess.CalledProcessError(child.returncode, command)
                    return {'gated_frames': frames, 'user_seconds': usage.ru_utime,
                            'system_seconds': usage.ru_stime,
                            'wall_seconds': time.monotonic() - started,
                            'max_rss_bytes': usage.ru_maxrss}
                if time.monotonic() - started > timeout:
                    raise TimeoutError('Diagnostic replay exceeded timeout')
    finally:
        stop_owned(child)
        os.close(fd)
        fifo.unlink()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('output', type=Path)
    p.add_argument('--binary', type=Path, required=True)
    p.add_argument('--frames', type=int, default=9942)
    p.add_argument('--intervals', help='Enable the memory observer in these half-open frame ranges')
    p.add_argument('--reference', type=Path)
    p.add_argument('--timeout', type=float, default=14400)
    args = p.parse_args()
    out = args.output.resolve()
    if out.exists():
        p.error('Output must be new')
    fixture = dict(bench.FIXTURES['intro'], frames=args.frames)
    bundle = bench.WORK / 'deus-ex-benchmarks' / fixture['zip']
    if bench.sha256(bundle) != fixture['sha256']:
        p.error('Fixture hash mismatch')
    if not 0 < args.frames <= 9942:
        p.error('Invalid replay length')
    if args.intervals:
        spans = [tuple(map(int, item.split(':'))) for item in args.intervals.split(',')]
        end = 0
        for a, b in spans:
            if not end <= a < b <= args.frames:
                p.error('Invalid intervals')
            end = b
    before = subprocess.check_output(['/usr/bin/pmset', '-g', 'custom'], text=True)
    if bench.settings_power(before) != 'full':
        p.error('Diagnostic replay requires full power')
    out.mkdir(parents=True)
    env = bench.environment('el1', fixture, out, 'ci')
    env.update(PC_BENCH_CPU='pentium_3', PC_BENCH_CPU_MHZ='500', PC_BENCH_RAM_MB='128',
               PC_BENCH_FRAME_HASH='1',
               PC_BENCH_FRAME_CAPTURE_DIR=str(out / 'captures'),
               PC_BENCH_FRAME_CAPTURE_START='0',
               PC_BENCH_FRAME_CAPTURE_END=str(args.frames - 1),
               PC_BENCH_FRAME_CAPTURE_EVERY='500')
    command = [str(args.binary.resolve()), '--el1', '--benchmark', str(bundle),
               '--pc-execution', 'ci', '--pc-cfg', '1', '--pc-block-duration-divisor', '2200',
               '--pc-trace', str(out / 'cpu-ram.trace'), '--pc-trace-every', str(2**64-1)]
    if args.intervals:
        command += ['--pc-memory-timing', str(out / 'memory.jsonl'),
                    '--pc-memory-intervals', args.intervals]
    manifest = {'diagnostic_only': True, 'timing_feedback': False,
                'cpu': 'pentium_3', 'cpu_mhz': 500, 'ram_mb': 128,
                'frames': args.frames, 'intervals': args.intervals,
                'binary_sha256': bench.sha256(args.binary), 'bundle_sha256': fixture['sha256'],
                'command': command, 'environment': env, 'cwd': str(bench.LAB),
                'reference': str(args.reference.resolve()) if args.reference else None}
    (out / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    (out / 'power-before.txt').write_text(before)
    usage = execute(command, env, out, args.timeout)
    (out / 'process-usage.json').write_text(json.dumps(usage, indent=2) + '\n')
    after = subprocess.check_output(['/usr/bin/pmset', '-g', 'custom'], text=True)
    (out / 'power-after.txt').write_text(after)
    if bench.settings_power(after) != 'full':
        raise ValueError('Power mode changed')
    if usage['gated_frames'] != args.frames:
        raise ValueError('Incomplete frame gates')
    console = (out / 'console.log').read_text()
    bench.check_el1_console(console)
    bench.check_ci_console(console)
    for kind, name in [('report', 'report.txt'), ('vga', 'verify-vga.png'), ('glide', 'verify-glide.png')]:
        if kind == 'glide' and '[benchmark] Glide verify-shot:' not in console:
            if args.frames >= 4207:
                raise ValueError('Cinematic replay did not render Glide')
            continue
        shutil.copy2(bench.report_path(console, kind), out / name)
    bench.check_report((out / 'report.txt').read_text(), 'ci', args.frames,
                       'pentium_3', 500, 128, True, 2200)
    rows = bench.read_frames(out / 'frames.csv')
    if len(rows) != args.frames:
        raise ValueError('Incomplete frame ledger')
    trace = [line for line in (out / 'cpu-ram.trace').read_text().splitlines() if line.startswith('@frame ')]
    if len(trace) != args.frames or any(not line.startswith('@frame ') or ' ram=' not in line for line in trace):
        raise ValueError('Incomplete CPU/RAM trace')
    proof = {'complete': True, 'frames': args.frames, 'process_usage': usage,
             'final_work': {key: rows[-1][key] for key in bench.WORK_FIELDS},
             'observational_parity': False, 'not_a_speed_benchmark': True}
    if args.reference:
        ref = args.reference.resolve()
        rm = json.loads((ref / 'manifest.json').read_text())
        for key in ('cpu', 'cpu_mhz', 'ram_mb', 'binary_sha256', 'bundle_sha256'):
            if manifest[key] != rm[key]:
                raise ValueError(f'Reference configuration differs: {key}')
        rt = [line for line in (ref / 'cpu-ram.trace').read_text().splitlines() if line.startswith('@frame ')][:args.frames]
        if trace != rt:
            first = next((i for i, (a,b) in enumerate(zip(trace,rt)) if a != b), min(len(trace),len(rt)))
            raise ValueError(f'CPU/RAM trace differs at frame {first + 1}')
        rr = bench.read_frames(ref / 'frames.csv')[:args.frames]
        bench.compare_work(rr, rows, tuple(int(rr[-1][key]) for key in bench.WORK_FIELDS[1:]))
        for i, (a,b) in enumerate(zip(rr, rows)):
            for key in ('vga_hash', 'glide_hash'):
                if key in a and a[key] != b[key]:
                    raise ValueError(f'Rendered hash differs frame {i}: {key}')
        if args.frames == rm['frames']:
            for name in ('verify-vga.png', 'verify-glide.png'):
                if name == 'verify-glide.png' and not (out / name).exists() and not (ref / name).exists():
                    continue
                if bench.sha256(out / name) != bench.sha256(ref / name):
                    raise ValueError(f'Final image differs: {name}')
        proof['observational_parity'] = True
    (out / 'proof.json').write_text(json.dumps(proof, indent=2) + '\n')
    print(json.dumps(proof, indent=2), flush=True)


if __name__ == '__main__':
    main()
