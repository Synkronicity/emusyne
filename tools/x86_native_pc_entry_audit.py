#!/usr/bin/env python3
"""Independent exact-address entry audit: no range lookup, markers or recovery map.

Count raw PCs equal to published block starts (or a specific literal word offset).
Lifetime-reused addresses with inconsistent first words are reported separately.
This cross-check is not a replacement for the lifetime-aware full profiler.
"""
import argparse
import collections
import json
import mmap
import struct
from pathlib import Path

try:
    from tools import x86_jit_profile as profile, x86_jit_ledger as ledger
except ModuleNotFoundError:
    import x86_jit_profile as profile
    import x86_jit_ledger as ledger


def audit(directory):
    records = {r.sequence: r for r in profile.load_manifest(directory / "jit.tsv")}
    words = collections.defaultdict(set)
    identities = collections.defaultdict(set)
    for seq, base, code in ledger.code_records(directory / "jit.tsv.code"):
        if records[seq].record_type != "block" or not code:
            continue
        identities[base].add((records[seq].guest_eip, records[seq].icount))
        for off in (0, 4, 8, 12, 16):
            if len(code) >= off + 4:
                words[off, base + off].add(struct.unpack_from("<I", code, off)[0])
    addresses = {off: {pc: next(iter(values)) for (offset, pc), values in words.items()
                      if offset == off and len(values) == 1} for off in (0, 4, 8, 12, 16)}
    count, landings, total = collections.Counter(), collections.Counter(), 0
    with (directory / "native-pc.bin").open("rb") as source:
        with mmap.mmap(source.fileno(), 0, access=mmap.ACCESS_READ) as data:
            assert data[:16] == b"NATIVEPCSAMPLE1\0"
            size, expected = struct.unpack_from("<QQ", data, 16)
            assert size == 32 and len(data) == 112 + expected * 32
            for offset in range(112, len(data), 32):
                ticks, pc, frame, sent = struct.unpack_from("<QQQQ", data, offset)
                if not 4027 <= frame < 9942:
                    continue
                total += 1
                if pc in addresses[0]:
                    landings[pc] += 1
                for off, entries in addresses.items():
                    if pc in entries:
                        count[f"+{off:02x}:word={entries[pc]:08x}"] += 1
    return dict(total=total,
        landing_samples=sum(landings.values()),
        landing_addresses=len(landings),
        top_landings=[dict(pc=f"{pc:x}", samples=n,
            guest_identities=[dict(eip=f"{eip:08x}", cells=cells)
                              for eip, cells in sorted(identities[pc])])
                      for pc, n in landings.most_common(50)],
        landing_top_share={str(n): sum(v for _, v in landings.most_common(n)) /
                          max(1, sum(landings.values())) for n in (1, 10, 50)},
        conflicting_word_addresses=sum(len(values) != 1 for values in words.values()),
        exact_pc_word_counts=dict(count.most_common()),
        exact_pc_word_percent={key: 100*value/total for key, value in count.most_common()},
        method="raw PC equality only; no range, profile marker or fault-recovery lookup")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("directory", type=Path)
    p.add_argument("--output", type=Path, required=True)
    args = p.parse_args()
    result = audit(args.directory)
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    print(result["method"])
    print("samples", result["total"], "ambiguous", result["conflicting_word_addresses"])
    for key, value in list(result["exact_pc_word_percent"].items())[:12]:
        print(key, f"{value:.6f}%")


if __name__ == "__main__":
    main()
