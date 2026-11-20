#!/usr/bin/env python3
"""Summarize observed pressure against reference TLB misses, without cycle feedback."""
import argparse
import collections
import csv
import json
from pathlib import Path
import statistics
import sys

REPO = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO / 'tools'))
from x86_memory_timing_report import read_profile


def correlation(x, y):
    if len(x) < 3 or len(set(x)) < 2 or len(set(y)) < 2:
        return None
    return statistics.correlation(x, y)


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('profile', type=Path)
    p.add_argument('frames', type=Path)
    p.add_argument('windows', help='name:start:end,...; omit warmup frames from each interval')
    p.add_argument('--output', type=Path, required=True)
    args = p.parse_args()
    config, coverage, _ = read_profile(args.profile)
    rows = [json.loads(x) for x in args.profile.read_text().splitlines()]
    with args.frames.open() as f:
        ledger = {int(r['frame']) + 1: r for r in csv.DictReader(f)}
    reference = {r['frame']: r for r in rows if r['type'] == 'frame' and r['model'] == 'p3-coppermine'}
    pressure = collections.defaultdict(list)
    for row in rows:
        if row['type'] == 'pressure':
            pressure[row['frame']].append(row)
    ends = {f: next(r for r in rs if not r['after_cr3']) for f, rs in pressure.items()}
    windows = []
    data = []
    for item in args.windows.split(','):
        name, start, end = item.split(':')
        start, end = int(start), int(end)
        counts = collections.Counter()
        samples = []
        timings = collections.Counter()
        reason_timings = {False: collections.Counter(), True: collections.Counter()}
        cycles = 0
        for frame in range(start + 1, end + 1):
            if frame not in reference or frame - 1 not in ends:
                raise ValueError('Window must have a captured warmup frame before its start')
            r = reference[frame]['counts']
            counts.update(r)
            current, previous = ends[frame], ends[frame - 1]
            host, old = current['projection'], previous['projection']
            if not host['available'] or not old['available']:
                raise ValueError('Missing host projection')
            delta = {k: host[k] - old[k] for k in ('read_maps', 'write_maps', 'new_live_map_events')}
            if min(delta.values()) < 0:
                raise ValueError('Mapping counters reset inside the selected window')
            guest_cycles = int(ledger[frame]['master_cycles']) - int(ledger[frame-1]['master_cycles'])
            cycles += guest_cycles
            for entry in pressure[frame]:
                t = entry['tables']
                if t['unsupported'] or t['unreadable_tables']:
                    raise ValueError('Unsupported passive page-table snapshot')
                timings.update(directory_ns=t['directory_ns'], tables_ns=t['tables_ns'],
                               projection_ns=entry['projection']['inspect_ns'], scanned_bytes=t['scanned_bytes'])
                reason_timings[entry['after_cr3']].update(
                    snapshots=1, directory_ns=t['directory_ns'], tables_ns=t['tables_ns'],
                    projection_ns=entry['projection']['inspect_ns'])
            cr3_live = sum(entry['projection']['live_pages'] for entry in pressure[frame] if entry['after_cr3'])
            sample = dict(window=name, frame=frame, misses=r['itlb_misses']+r['dtlb_misses'],
                          cr3=r['cr3_reloads'], new_maps=delta['new_live_map_events'],
                          read_maps=delta['read_maps'], write_maps=delta['write_maps'],
                          live_pages=host['live_pages'], cr3_live_pages=cr3_live,
                          present_pages=current['tables']['present_pages'],
                          accessed_pages=current['tables']['accessed_pages'], guest_cycles=guest_cycles)
            samples.append(sample)
            data.append(sample)
        misses = counts['itlb_misses'] + counts['dtlb_misses']
        mapped = sum(s['new_maps'] for s in samples)
        cr3 = counts['cr3_reloads']
        scan_ns = timings['directory_ns']+timings['tables_ns']+timings['projection_ns']
        hybrid_ns = timings['directory_ns']+timings['projection_ns']+reason_timings[False]['tables_ns']
        windows.append(dict(name=name, start=start, end=end, frames=end-start,
                            guest_cycles=cycles, guest_seconds_at_500mhz=cycles/500e6,
                            counts=counts, new_live_maps=mapped,
                            misses_per_new_map=misses/mapped if mapped else None,
                            misses_per_cr3=misses/cr3 if cr3 else None,
                            live_pages_min=min(s['live_pages'] for s in samples),
                            live_pages_max=max(s['live_pages'] for s in samples),
                            scan_cost=dict(timings), scan_ms=scan_ns/1e6,
                            scan_cost_by_reason={'frame':dict(reason_timings[False]),
                                                 'after_cr3':dict(reason_timings[True])},
                            scan_ms_per_guest_second=scan_ns/1e6/(cycles/500e6),
                            calculated_frame_leaf_plus_all_cheap_scans_ms=hybrid_ns/1e6,
                            calculated_frame_leaf_plus_all_cheap_scans_ms_per_guest_second=hybrid_ns/1e6/(cycles/500e6),
                            average_walk_charge_for_5pct_less_existing_work=cycles/(19*misses) if misses else None,
                            frame_correlations={key:correlation([s[key] for s in samples], [s['misses'] for s in samples])
                                for key in ('new_maps','cr3','live_pages','cr3_live_pages','present_pages','accessed_pages')}))
    # A single nonnegative scale, trained on other windows, exposes whether
    # the proxy generalizes even across phases of this same replay. This is
    # descriptive model comparison, not validation on independent games.
    held_out = {}
    for key in ('new_maps','cr3','cr3_live_pages'):
        phases = []
        for window in windows:
            train = [s for s in data if s['window'] != window['name']]
            test = [s for s in data if s['window'] == window['name']]
            denominator = sum(s[key]**2 for s in train)
            scale = sum(s[key]*s['misses'] for s in train)/denominator if denominator else 0
            actual = sum(s['misses'] for s in test)
            predicted = sum(scale*s[key] for s in test)
            phases.append(dict(window=window['name'], scale=scale, actual=actual, predicted=predicted,
                               aggregate_error_percent=100*(predicted-actual)/actual if actual else None))
        held_out[key] = phases
    result = dict(diagnostic_only=True, timing_feedback=False, coverage=coverage,
                  configuration=config, windows=windows, per_frame=data,
                  leave_one_window_out=held_out,
                  caveats=['Shadow misses are not measured hardware stalls.',
                           'Scan time excludes snapshot formatting and all detailed model overhead.',
                           'The hybrid scan budget is calculated from components; it is not a measured estimator implementation.',
                           'The 5% charge is reverse arithmetic, not a chosen or calibrated latency.',
                           'Phase holdouts within one recording do not establish cross-game accuracy.'])
    args.output.write_text(json.dumps(result, indent=2)+'\n')
    for w in windows:
        print(w['name'], 'misses',w['counts']['page_walks'], 'new maps',w['new_live_maps'],
              'CR3',w['counts']['cr3_reloads'], 'scan ms',round(w['scan_ms'],3),
              '5% threshold',w['average_walk_charge_for_5pct_less_existing_work'])


if __name__ == '__main__':
    main()
