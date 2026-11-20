"""Summarize frame-scoped WHP faults, mappings and host-side service wall time."""
import argparse
from collections import defaultdict
import csv
import json
from pathlib import Path

# Registration IDs in emusyne-host/whp; unknown/custom IDs remain explicit.
SERVICE_NAMES = {11: 'CRT lifetime', 12: 'time', 13: 'code publication',
                 14: 'stdio', 15: 'address reservation', 16: 'synchronization', 17: 'unwind'}


def analyze(stats_path, first, last):
    with stats_path.open(newline='') as source:
        frames = [r for r in csv.DictReader(source) if first <= int(r['frame']) < last]
    if first >= last or [int(r['frame']) for r in frames] != list(range(first, last)):
        raise ValueError('requested frame interval is missing, duplicated or out of order')
    for row in frames:
        if int(row['completed']) != 1 or int(row['result']) != 0:
            raise ValueError(f"frame {row['frame']} did not complete successfully")
        if any(int(row[key]) < 0 for key in ('resident_faults', 'mapped_pages', 'host_services',
                                            'table_bytes_added', 'vp_loop_wall_ns')):
            raise ValueError('negative frame counter')
    counts, times = defaultdict(int), defaultdict(int)
    services = defaultdict(lambda: dict(count=0, host_ns=0, max_host_ns=0))
    with Path(str(stats_path) + '.services.csv').open(newline='') as source:
        for row in csv.DictReader(source):
            frame = int(row['frame'])
            if not first <= frame < last:
                continue
            identity, count, elapsed, maximum = (int(row[k]) for k in
                ('service_id', 'count', 'host_ns', 'max_host_ns'))
            if count <= 0 or not 0 <= maximum <= elapsed:
                raise ValueError('invalid service count/duration')
            counts[frame] += count
            times[frame] += elapsed
            item = services[identity]
            item['count'] += count
            item['host_ns'] += elapsed
            item['max_host_ns'] = max(item['max_host_ns'], maximum)
    for row in frames:
        frame = int(row['frame'])
        if counts[frame] != int(row['host_services']):
            raise ValueError(f'per-service counts do not reconcile at frame {frame}')
        if times[frame] > int(row['vp_loop_wall_ns']):
            raise ValueError(f'host-service time exceeds VP-loop wall time at frame {frame}')
    totals = {key: sum(int(r[key]) for r in frames) for key in
              ('resident_faults', 'mapped_pages', 'host_services', 'table_bytes_added', 'vp_loop_wall_ns')}
    total_time = totals['vp_loop_wall_ns']
    rows = []
    for identity, value in services.items():
        rows.append(dict(service_id=identity, name=SERVICE_NAMES.get(identity, 'custom/unknown'),
                         **value, mean_host_ns=value['host_ns'] / value['count'],
                         vp_loop_wall_percent=100 * value['host_ns'] / total_time if total_time else 0))
    rows.sort(key=lambda r: r['host_ns'], reverse=True)
    return dict(first_frame=first, last_frame_exclusive=last, frames=len(frames), totals=totals,
                services=rows, notes=[
                    'Host service time includes request/result register APIs and the handler; it is wall time, not CPU time.',
                    'VP-loop wall time excludes rendering, setup and timer teardown outside that loop.',
                    'Mapped pages count mapping operations, including remaps, not distinct guest pages.',
                    'Resident faults include all resident fault kinds; mapping/fault-handler duration is not separately measured.'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--stats', type=Path, required=True)
    parser.add_argument('--first', type=int, default=7300)
    parser.add_argument('--last', type=int, default=10950)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    try:
        result = analyze(args.stats, args.first, args.last)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(2, f'Invalid profile evidence: {error}\n')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps(result, indent=2))


if __name__ == '__main__':
    main()
