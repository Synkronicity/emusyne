"""Explain exact HOT/current key differences, weighted by SLOW execution starts.

Keys are rejection masks: a bit set only in the current key means a lost capability.
Mode equality is an independent requirement even when the stable key is identical.
"""
import argparse
import collections
import csv
import json
from pathlib import Path
import re

if __package__:
    from . import x86_slow_census as census
else:
    import x86_slow_census as census


def differences(hot, current, labels):
    changed = hot ^ current
    known = 0
    lost, gained = [], []
    for mask, name in labels.items():
        known |= mask
        if changed & mask:
            (lost if current & mask else gained).append(name)
    if changed & ~known:
        raise ValueError(f'Unlabelled changed key bits: {changed & ~known:016x}')
    return dict(xor=f'{changed:016x}', lost=lost, gained=gained)


def summarize(key_rows, base_rows, segments, labels):
    actual = collections.Counter()
    for row in key_rows:
        frame, reason, mode, hm, hk, ck, lane, family, count = row
        actual[frame, reason, mode, lane, family] += count
    expected = collections.Counter()
    for frame, reason, mode, lane, family, count in base_rows:
        expected[frame, reason, mode, lane, family] += count
    if actual != expected:
        raise ValueError('Key census does not conserve every per-frame SLOW bin')
    result = {}
    for name, start, end in segments:
        groups = collections.Counter()
        for frame, reason, mode, hm, hk, ck, lane, family, count in key_rows:
            if start <= frame < end:
                groups[reason, mode, hm, hk, ck, lane] += count
        rows = []
        for (reason, mode, hm, hk, ck, lane), count in groups.most_common():
            delta = differences(hk, ck, labels) if hm != 255 else None
            rows.append(dict(reason=census.REASONS[reason], mode=mode, hot_mode=hm,
                             mode_xor=mode ^ hm if hm != 255 else None,
                             hot_key=f'{hk:016x}', current_key=f'{ck:016x}',
                             changes=delta, lane=lane, count=count, per_frame=count/(end-start)))
        result[name] = dict(start=start, end=end, frames=end-start, groups=rows)
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('csv', type=Path, help='base slow.csv; sidecars are .keys.csv and .bits.csv')
    parser.add_argument('--report', type=Path, required=True)
    parser.add_argument('--reference', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if census.workload(args.report) != census.workload(args.reference):
        raise SystemExit('Full workload/verify-shot mismatch')
    frames, base_rows = census.load(args.csv)
    if len(frames) != census.workload(args.report)['frames']:
        raise SystemExit('Incomplete census')
    with Path(str(args.csv)+'.bits.csv').open() as stream:
        labels = {int(r['mask'], 16): r['name'] for r in csv.DictReader(stream)}
    with Path(str(args.csv)+'.keys.csv').open() as stream:
        rows = [(int(r['frame']), int(r['reason']), int(r['mode']), int(r['hot_mode']),
                 int(r['hot_key'], 16), int(r['current_key'], 16), r['lane'],
                 int(r['family']), int(r['count'])) for r in csv.DictReader(stream)]
    segments = [(n, int(a), int(b)) for n, a, b in re.findall(
        r'^\s+(\S+)\s+frames \[(\d+),(\d+)\)', args.report.read_text(), re.M)]
    if not segments:
        raise SystemExit('No replay segments')
    result = summarize(rows, base_rows, segments, labels)
    args.output.write_text(json.dumps(result, indent=2)+'\n')
    for name, data in result.items():
        print(name)
        for row in [r for r in data['groups'] if r['lane'] in ('native', 'ci')][:12]:
            print(json.dumps(row))


if __name__ == '__main__':
    main()
