#!/usr/bin/env python3
"""Analyze built-in interrupted PCs using lifetime-safe JIT maps.

All weights are COUNTS of delivered signals, not measured CPU nanoseconds.
Delayed kernel delivery and the timer thread can bias these samples. Compare
rates and entry layouts before interpreting a concentration as instruction cost.
"""
import argparse
import collections
import json
import pathlib
import re
import struct

try:
    from tools import x86_jit_profile as profile, x86_jit_ledger as ledger
except ModuleNotFoundError:
    import x86_jit_profile as profile
    import x86_jit_ledger as ledger

HEADER = struct.Struct("<12Q")
RECORD = struct.Struct("<4Q")
MAGIC = b"NATIVEPCSAMPLE1\0"


def read_header(source):
    if source.read(16) != MAGIC:
        raise ValueError("unsupported native PC sample magic")
    data = source.read(HEADER.size)
    if len(data) != HEADER.size:
        raise ValueError("truncated native PC header")
    values = HEADER.unpack(data)
    result = dict(zip(("record_bytes", "count", "requested_hz", "numer", "denom",
        "start_ticks", "end_ticks", "start_unix_ns", "sent", "skipped_deadlines",
        "pending_deadlines", "send_errors"), values))
    if (result["record_bytes"] != RECORD.size or not 1 <= result["requested_hz"] <= 100000
            or not result["numer"] or not result["denom"]
            or result["end_ticks"] < result["start_ticks"]):
        raise ValueError("invalid native PC header")
    return result


def read_records(source, header):
    previous = header["start_ticks"]
    for remaining in range(0, header["count"], 4096):
        n = min(4096, header["count"] - remaining)
        data = source.read(n * RECORD.size)
        if len(data) != n * RECORD.size:
            raise ValueError("truncated native PC records")
        for ticks, pc, frame, sent in RECORD.iter_unpack(data):
            if pc % 4 or not previous <= ticks <= header["end_ticks"] or sent > ticks:
                raise ValueError("unaligned PC or invalid timestamp")
            previous = ticks
            yield ticks, pc, frame, sent
    if source.read(1):
        raise ValueError("trailing native PC sample bytes")


def quantiles(histogram):
    n = sum(histogram.values())
    result = {}
    for label, fraction in (("p50", .5), ("p95", .95), ("p99", .99)):
        acc = 0
        for value, count in sorted(histogram.items()):
            acc += count
            if acc >= max(1, n * fraction):
                result[label] = value
                break
    return result


def count_units(value):
    """Reuse the ledger's weighting machinery, but NEVER label signal counts ns."""
    if isinstance(value, dict):
        return {(key[:-3] + "_samples" if key.endswith("_ns") else key): count_units(item)
                for key, item in value.items()}
    if isinstance(value, list):
        return [count_units(item) for item in value]
    return value


def analyze(samples, manifest, first=0, last=2**64, top=50):
    records = profile.load_manifest(manifest)
    ranges = profile.RangeMap(records)
    by_seq = {r.sequence: r for r in records}
    weights, unknown, host, intervals, latency, frames = (collections.Counter() for _ in range(6))
    symbols = {}
    sym_path = pathlib.Path(str(samples) + ".symbols.tsv")
    if sym_path.exists():
        for line in sym_path.read_text().splitlines():
            pc, base, image, name = line.split("\t", 3)
            symbols[int(pc, 16)] = name if name != "<unknown>" else image
    total = 0
    previous = None
    with samples.open("rb") as source:
        header = read_header(source)
        for ticks, pc, frame, sent in read_records(source, header):
            if not first <= frame < last:
                continue
            total += 1
            frames[frame] += 1
            if previous is not None:
                intervals[(ticks - previous) * header["numer"] // header["denom"] // 1000] += 1
            previous = ticks
            latency[(ticks - sent) * header["numer"] // header["denom"] // 1000] += 1
            unix_ns = header["start_unix_ns"] + ((ticks - header["start_ticks"]) *
                                                  header["numer"] // header["denom"])
            rec, reason = ranges.resolve(pc, unix_ns)
            if rec:
                weights[rec.sequence, pc - rec.start] += 1
            else:
                unknown[reason] += 1
                host[symbols.get(pc, f"0x{pc:x}")] += 1
    layout = {}
    with manifest.open() as source:
        for line in source:
            if line.startswith("# cpu-layout "):
                layout = {k: int(v) for k, v in re.findall(r"(\w+)=(-?\d+)", line)}
                break
    code_path = pathlib.Path(str(manifest) + ".code")
    result = count_units(ledger.make_ledger(records, code_path, weights, total, top, layout))
    entry = collections.Counter()
    offsets = collections.Counter()
    prefix_entries = collections.Counter()
    decode = ledger.decoder()
    for sequence, base, code in ledger.code_records(code_path):
        if by_seq[sequence].record_type != "block" or not code:
            continue
        for instruction in decode.disasm(code[:64], base):
            off = instruction.address - base
            count = weights[sequence, off]
            if count:
                offsets[off] += count
                entry[f"+{off:02x} {instruction.mnemonic} {instruction.op_str}"] += count
                if off == 0:
                    prefix_entries[f"entry_mod64={base % 64}"] += count
    result.update(basis="delivered signal samples, NOT on-CPU nanoseconds",
        header=header, selected_samples=total, selected_frames=[first, last],
        frame_samples=dict(sorted(frames.items())), host_leaf_samples=dict(host.most_common()),
        unmapped_reason_samples=dict(unknown), entry_offset_samples=dict(sorted(offsets.items())),
        entry_instruction_samples=dict(entry.most_common()), entry_alignment_samples=dict(prefix_entries),
        delivery_interval_us=quantiles(intervals), signal_latency_us=quantiles(latency))
    return result


def write_hot(directory, result, top):
    directory.mkdir()
    total = max(1, result["selected_samples"])
    index = ["# Delivered-PC hot blocks", "", result["basis"], "",
             "Ranked by delivered sample count, not execution count. Kernel delivery can bias PCs.", "",
             "| Rank | Guest EIP | Samples | Share | Cells | Bytes |", "|---:|---|---:|---:|---:|---:|"]
    # The ledger chooses tied hot records in sample encounter order; its sorted
    # block table can order equal counts differently. Use exactly its captured set.
    hot = [b for b in result["blocks"] if b["record_type"] == "block" and b["self_samples"]
           and str(b["record"]) in result["annotated_hot_blocks"]][:top]
    for rank, block in enumerate(hot, 1):
        name = f"{rank:02d}-{block['guest_eip']}-record-{block['record']}.md"
        index.append(f"| {rank} | [{block['guest_eip']}]({name}) | {block['self_samples']} | "
                     f"{100*block['self_samples']/total:.3f}% | {block['guest_cells']} | {block['counts']['code_bytes']} |")
        lines = [f"# {block['guest_eip']}", "", result["basis"], "", "## Guest x86", "", "```text"]
        lines += [f"{i['eip']:08x} {i['bytes']:<30} {i['text']}" for i in block["guest_disassembly"]]
        lines += ["```", "", "## AArch64: offset, delivered samples, instruction", "", "```text"]
        lines += [f"{i['offset']:06x} {i['self_samples']:8} {i['mnemonic']} {i['operands']} ; {i['region']}"
                  for i in result["annotated_hot_blocks"][str(block["record"])]]
        lines += ["```", ""]
        (directory / name).write_text("\n".join(lines))
    (directory / "index.md").write_text("\n".join(index) + "\n")


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("samples", type=pathlib.Path)
    p.add_argument("manifest", type=pathlib.Path)
    p.add_argument("--frames", default="4027:9942")
    p.add_argument("--top", type=int, default=50)
    p.add_argument("--output", type=pathlib.Path, required=True)
    p.add_argument("--hot-directory", type=pathlib.Path)
    args = p.parse_args()
    first, last = map(int, args.frames.split(":"))
    result = analyze(args.samples, args.manifest, first, last, args.top)
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    if args.hot_directory:
        write_hot(args.hot_directory, result, args.top)
    total = max(1, result["selected_samples"])
    print(result["basis"], "count", result["selected_samples"])
    print("interval us", result["delivery_interval_us"], "latency us", result["signal_latency_us"])
    for offset, count in result["entry_offset_samples"].items():
        print(f"entry +{offset:02x}: {count} ({100*count/total:.3f}%)")
    for key, count in list(result["host_leaf_samples"].items())[:12]:
        print(f"host {key}: {count} ({100*count/total:.3f}%)")


if __name__ == "__main__":
    main()
