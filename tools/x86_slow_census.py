"""Summarize diagnostic SLOW starts, not HOT fallbacks or resolver attempt counts."""
import argparse
import collections
import csv
import hashlib
import json
import math
from pathlib import Path
import re

REASONS = ("physical-cache-disabled", "nonflat-CS", "RF", "raw-window-unavailable",
           "context-unavailable", "no-pinned-key", "key-mismatch", "mode-mismatch", "unclassified")
LANES = ("native", "ci", "resume", "resolver")


def load(path):
    frames, rows = [], []
    with Path(path).open() as stream:
        for row in csv.DictReader(stream):
            f, r, m, family, count = (int(row[k]) for k in
                                      ("frame", "reason", "mode", "family", "count"))
            lane = row["lane"]
            if lane == "frame":
                if f != len(frames) or r != -1 or count != 0:
                    raise ValueError("noncontiguous/duplicate frame marker")
                frames.append(collections.Counter())
                continue
            if not frames or f != len(frames)-1 or lane not in LANES:
                raise ValueError("row outside its frame")
            if not (0 <= r < 9 and 0 <= m < 256 and 0 <= family < 16 and count > 0):
                raise ValueError("invalid census bin")
            frames[f][lane] += count
            rows.append((f, r, m, lane, family, count))
    return frames, rows


def distribution(values):
    ordered = sorted(values)
    def percentile(p):
        return ordered[max(0, math.ceil(len(ordered)*p)-1)] if ordered else 0
    return dict(total=sum(values), mean=sum(values)/len(values) if values else 0,
                p95=percentile(.95), p99=percentile(.99), worst=max(values, default=0))


def load_hot(path, expected_frames):
    frames=[]
    with Path(path).open() as stream:
        for row in csv.DictReader(stream):
            if int(row['frame']) != len(frames):
                raise ValueError('noncontiguous HOT frame census')
            counts={lane:int(row[lane]) for lane in LANES}
            if min(counts.values())<0:raise ValueError('negative HOT census count')
            frames.append(counts)
    if len(frames)!=expected_frames:raise ValueError('incomplete HOT frame census')
    return frames


def workload(path):
    path = Path(path)
    text = path.read_text()
    patterns = dict(frames=r"^frames\s*:\s*(\d+)", cycles=r"^guest cycles:\s*(\d+)",
                    swaps=r"^guest Glide\s*:\s*(\d+) swaps",
                    triangles=r"^guest Glide.*?; (\d+) triangles")
    result = {key: int(re.search(pattern, text, re.M)[1]) for key, pattern in patterns.items()}
    for kind, image in (("vga", path.with_suffix(".png")),
                        ("glide", path.with_name(path.stem+"-glide.png"))):
        result[kind] = hashlib.sha256(image.read_bytes()).hexdigest()
    return result


def summarize(frames, rows, segments, hot=None):
    result = {}
    for name, start, end in segments:
        if not (0 <= start < end <= len(frames)):
            raise ValueError("segment outside complete frame census")
        totals = {lane: distribution([frame[lane] for frame in frames[start:end]]) for lane in LANES}
        totals["new_blocks"] = distribution([f["native"]+f["ci"] for f in frames[start:end]])
        kinds = collections.Counter()
        for f, r, m, lane, family, count in rows:
            if start <= f < end:
                kinds[r, m, lane, family] += count
        result[name] = dict(start=start, end=end, frames=end-start, counts=totals,
            kinds=[dict(reason=REASONS[r], mode=m, cs32=bool(m&1), protected=bool(m&2),
                        vm86=bool(m&4), cpl=(m>>3)&3, iopl=(m>>5)&3, lane=lane,
                        family_bits=family, count=count, per_frame=count/(end-start))
                   for (r, m, lane, family), count in kinds.most_common()])
        if hot is not None:
            all_counts={lane:distribution([frames[f][lane]+hot[f][lane] for f in range(start,end)])
                        for lane in LANES}
            all_counts['new_blocks']=distribution([
                frames[f]['native']+frames[f]['ci']+hot[f]['native']+hot[f]['ci']
                for f in range(start,end)])
            result[name]['all_counts']=all_counts
            result[name]['slow_share']={lane:totals[lane]['total']/all_counts[lane]['total']
                if all_counts[lane]['total'] else None for lane in (*LANES,'new_blocks')}
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("csv", type=Path)
    parser.add_argument("--report", type=Path, required=True)
    parser.add_argument("--reference", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    actual = workload(args.report)
    if actual != workload(args.reference):
        raise SystemExit("Census workload/verify-shot mismatch; do not accept counts")
    frames, rows = load(args.csv)
    if len(frames) != actual["frames"]:
        raise SystemExit("Census frame count differs from completed replay")
    segments = [(n, int(a), int(b)) for n, a, b in re.findall(
        r"^\s+(\S+)\s+frames \[(\d+),(\d+)\)", args.report.read_text(), re.M)]
    if not segments:
        raise SystemExit("Missing replay segmentation")
    hot_path=Path(str(args.csv)+'.hot.csv')
    hot=load_hot(hot_path,len(frames)) if hot_path.exists() else None
    result = dict(workload=actual, segments=summarize(frames, rows, segments, hot))
    args.output.write_text(json.dumps(result, indent=2)+"\n")
    for name, segment in result["segments"].items():
        print(name, json.dumps(segment["counts"]))


if __name__ == "__main__":
    main()
