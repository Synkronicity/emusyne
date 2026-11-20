"""Attribute WHP resident wall-time samples using the matching LLVM linker map."""
import argparse
from bisect import bisect_right
from collections import Counter
import csv
import json
from pathlib import Path
import re


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("samples", type=Path)
    parser.add_argument("--map", required=True, type=Path)
    parser.add_argument("--first", type=int, default=0)
    parser.add_argument("--last", type=int, default=2**64-1)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    symbols = {}
    text_end = 0
    for line in args.map.read_text(encoding="utf-8").splitlines():
        m = re.match(r"^([0-9a-f]+) ([0-9a-f]+)\s+\d+ ( +)(.*)$", line)
        if m and len(m[3]) >= 12:
            symbols[int(m[1], 16)] = m[4]
        m = re.match(r"^([0-9a-f]+) ([0-9a-f]+)\s+\d+ \.text$", line)
        if m:
            text_end = int(m[1], 16) + int(m[2], 16)
    addresses = sorted(symbols)
    counts, locations = Counter(), Counter()
    faults = 0
    frames = []
    with args.samples.open(encoding="utf-8") as source:
        header = source.readline()
        base = int(re.search(r"image_base=(0x[0-9a-f]+)", header)[1], 16)
        for row in csv.DictReader(source):
            # Permit inspection while the producer still has a buffered tail.
            if any(value is None or value == "" for value in row.values()):
                continue
            frame = int(row["frame"])
            if not args.first <= frame < args.last:
                continue
            rva = int(row["rip"], 16) - base
            index = bisect_right(addresses, rva) - 1
            name = symbols[addresses[index]] if index >= 0 and 0x1000 <= rva < text_end else "[outside executable text]"
            counts[name] += 1
            locations[(name, rva)] += 1
            faults += int(row["in_fault"])
            frames.append(frame)
    total = sum(counts.values())
    report = {"kind": "resident wall-time cancellation samples; not on-core samples or dynamic instruction counts",
              "samples": total, "frames": [min(frames), max(frames)] if frames else [],
              "inside_fault_callback": faults,
              "functions": [{"samples": count, "percent": round(100*count/total, 3), "symbol": name}
                            for name, count in counts.most_common()],
              "locations": [{"samples": count, "rva": hex(rva), "symbol": name}
                            for (name, rva), count in locations.most_common(100)]}
    if args.output:
        args.output.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(f"samples={total}, frames={report['frames']}, inside fault callback={faults}")
    for row in report["functions"][:30]:
        print(f"{row['percent']:6.2f}% {row['samples']:6} {row['symbol'][:220]}")


if __name__ == "__main__":
    main()
