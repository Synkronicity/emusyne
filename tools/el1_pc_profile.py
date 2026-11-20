#!/usr/bin/env python3
"""Attribute an EL1 VTimer capture using its frozen image and native-code map.

Usage: python3 tools/el1_pc_profile.py CAPTURE_DIRECTORY
Requires el1-pc.csv, its JSON/symbol sidecars, and jit.tsv in that directory.
Counts interrupted EL1 PCs; elapsed intervals are not OS on-CPU measurements.
"""
import argparse
import collections
import csv
import json
from pathlib import Path
import re
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parent))
import x86_jit_profile as jit


def load_symbols(path):
    symbols = {}
    images = collections.defaultdict(list)
    for line in path.read_text().splitlines():
        pc, base, address, image, name = line.split("\t", 4)
        pc = int(pc, 16)
        symbols[pc] = name
        images[(image, int(base, 16))].append(pc)
    # Resolve hidden/local static symbols only after sampling has ended.
    for (image, base), pcs in images.items():
        # atos can mistake dyld shared-cache addresses for unrelated symbols in the
        # on-disk system image. Keep the names captured by dladdr for those images.
        if image.startswith(("/usr/lib/", "/System/Library/")):
            continue
        if not Path(image).exists():
            continue
        for first in range(0, len(pcs), 200):
            batch = pcs[first:first + 200]
            result = subprocess.run(
                ["/usr/bin/atos", "-o", image, "-l", hex(base),
                 *[hex(pc) for pc in batch]],
                capture_output=True, text=True,
            )
            names = result.stdout.splitlines()
            if result.returncode == 0 and len(names) == len(batch):
                for pc, name in zip(batch, names):
                    if not name.startswith("0x"):
                        symbols[pc] = name
    return {pc: re.sub(r" \+ \d+$", "", name) for pc, name in symbols.items()}


def analyze(root):
    meta = json.loads((root / "el1-pc.csv.json").read_text())
    with (root / "el1-pc.csv").open() as stream:
        rows = list(csv.DictReader(stream))
    if not rows or len(rows) != meta["samples"] or meta["errors"] or meta["full"]:
        raise ValueError("Empty, incomplete or failed EL1 capture")
    records = jit.load_manifest(root / "jit.tsv")
    ranges = jit.RangeMap(records)
    symbols = load_symbols(root / "el1-pc.csv.symbols.tsv")
    categories = collections.Counter()
    resident = collections.Counter()
    regions = collections.Counter()
    opcodes = collections.Counter()
    blocks = collections.Counter()
    offsets = collections.Counter()
    resident_lr = collections.Counter()
    inclusive = collections.Counter()
    chain_depths = collections.Counter()
    cost_groups = {
        "resident page tables": ("stage1_tables", "map_resident_memory",
                                 "protect_resident_memory", "unmap_resident_memory"),
        "fault continuation": ("fault_continuation", "handle_resident_fault"),
        "helper return lookup": ("native_helper_return_lookup",),
        "fault site lookup": ("native_fault_site_lookup", "native_fault_site_may_contain"),
    }
    group_leaf, group_inclusive = collections.Counter(), collections.Counter()
    late = []
    for row in rows:
        pc = int(row["pc"], 16)
        when = int(row["unix_ns"])
        late.append(int(row["late_ns"]))
        callers = [int(value, 16) for value in row.get("callers", "").split(";") if value]
        chain_depths[len(callers)] += 1
        # One vote per symbol per interrupted sample, including recursive frames.
        # LR is a caller hint; FP records are bounded to the owned resident stack.
        chain = [pc, int(row["lr"], 16), *callers]
        chain_names = {symbols[address] for address in chain if address in symbols}
        inclusive.update(chain_names)
        for group, needles in cost_groups.items():
            if any(needle in symbols.get(pc, "") for needle in needles):
                group_leaf[group] += 1
            if any(needle in name for name in chain_names for needle in needles):
                group_inclusive[group] += 1
        record = ranges.lookup(pc, when)
        if record is None:
            name = symbols.get(pc, "<unattributed>")
            category = "static-code-at-EL1" if name != "<unattributed>" else "unattributed"
            categories[category] += 1
            resident[name] += 1
            lr = int(row["lr"], 16)
            resident_lr[(name, symbols.get(lr, hex(lr)))] += 1
            continue
        categories["generated-" + record.record_type] += 1
        marker = jit.marker_for(record, pc)
        regions[jit.marker_label(marker, record.record_type)] += 1
        if record.record_type == "block":
            blocks[(record.sequence, record.guest_eip, record.icount)] += 1
        offsets[(record.sequence, pc - record.start, record.guest_eip)] += 1
        if marker and marker.kind == 3 and marker.index in record.cells:
            cell = record.cells[marker.index]
            opcodes[(cell.opcode, cell.opcode2 if cell.opcode == 0x0F else 0)] += 1

    def counts(counter, limit=35):
        return [
            {"key": list(key) if isinstance(key, tuple) else key,
             "samples": value, "percent": value * 100 / len(rows)}
            for key, value in counter.most_common(limit)
        ]

    host_ns = sum(item["host_ns"] for item in meta["exits"])
    late.sort()
    mapping = None
    mapping_path = root / "el1-pc.csv.mapping.json"
    if mapping_path.exists():
        mapping = json.loads(mapping_path.read_text())
        total = sum(op["ns"] for op in mapping["operations"])
        mapping["timing_valid"] = 0 <= total <= meta["frame_ns"] and all(
            op["ns"] >= 0 and (not op["calls"] or op["ns"] > 0)
            for op in mapping["operations"])
        mapping["frame_percent"] = (
            total * 100 / meta["frame_ns"] if mapping["timing_valid"] else None)
        if not mapping["timing_valid"]:
            mapping["timing_error"] = "Mapping timers do not fit the sampled frame interval"
    return {
        "basis": "Counts of EL1 interrupted PCs; not OS on-CPU time. "
                 "Inclusive symbols use LR and bounded resident-stack FP records; "
                 "omitted frames and masked exception entry limit coverage.",
        "samples": len(rows),
        "categories": counts(categories),
        "resident_symbols": counts(resident),
        "generated_regions": counts(regions),
        "guest_opcodes": counts(opcodes),
        "blocks": counts(blocks),
        "generated_offsets": counts(offsets),
        "resident_lr": counts(resident_lr, 20),
        "resident_inclusive": counts(inclusive, 80),
        "cost_group_leaf": counts(group_leaf),
        "cost_group_inclusive": counts(group_inclusive),
        "frame_chain_depths": dict(sorted(chain_depths.items())),
        "late_ns": {"p50": late[len(late) // 2],
                    "p99": late[int(len(late) * .99)], "max": max(late)},
        "elapsed_seconds": {
            "frames": meta["frame_ns"] / 1e9,
            "hv_run": meta["hv_run_ns"] / 1e9,
            "host_exits": host_ns / 1e9,
            "frame_entry_and_other": (meta["frame_ns"] - meta["hv_run_ns"] - host_ns) / 1e9,
        },
        "exit_costs": meta["exits"],
        "resident_mapping": mapping,
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", type=Path)
    args = parser.parse_args()
    result = analyze(args.root)
    (args.root / "analysis.json").write_text(json.dumps(result, indent=2) + "\n")
    omitted = {"resident_lr", "generated_offsets", "blocks"}
    print(json.dumps({key: value for key, value in result.items() if key not in omitted}, indent=2))


if __name__ == "__main__":
    main()
