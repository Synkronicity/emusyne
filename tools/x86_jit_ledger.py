#!/usr/bin/env python3
"""Pair final AArch64 code with sampled self time. Requires Python capstone.

Decode reachable native control flow, not literal pools as fake instructions. Unknown indirect
targets/data remain explicit. Samples are statistical CPU time, never dynamic instruction counts.
"""
from __future__ import annotations

import argparse
import collections
import dataclasses
import json
import pathlib
import re
import struct
import sys

if __package__:
    from . import x86_jit_profile as profile
    from . import x86_jit_costs as costs
else:
    import x86_jit_profile as profile
    import x86_jit_costs as costs


@dataclasses.dataclass
class Instruction:
    offset: int
    mnemonic: str
    operands: str
    category: str
    frame_access: str | None = None


def decoder():
    try:
        import capstone
    except ImportError as error:
        raise SystemExit("The final-code ledger needs the Python capstone package") from error
    result = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_LITTLE_ENDIAN)
    result.skipdata = True
    return result


def flow(mnemonic):
    if mnemonic.startswith("bl"):
        return "call"
    if mnemonic.startswith(("ret", "eret")):
        return "return"
    if mnemonic in ("b", "br", "braa", "brab", "braaz", "brabz"):
        return "jump"
    if mnemonic.startswith("b.") or mnemonic in ("cbz", "cbnz", "tbz", "tbnz"):
        return "conditional"
    return "ordinary"


_FRAME = re.compile(r"\[(sp|fp|x29)(?:,\s*#(-?(?:0x[0-9a-f]+|[0-9]+)))?(?:\]|,)")
_TARGET = re.compile(r"#(0x[0-9a-f]+|[0-9]+)$")
_VECTOR = re.compile(r"(?:^|,\s*)[vqdsbh][0-9]+(?:\b|\.)")


def classify(mnemonic, operands) -> tuple[str, str | None]:
    control = flow(mnemonic)
    if control == "call":
        return "call", None
    if control == "return":
        return "return", None
    if control in ("jump", "conditional"):
        return "branch", None
    # Literal loads have no memory operand in Capstone. Prefetches aren't loads.
    if mnemonic.startswith(("prfm", "prfum")):
        return "prefetch", None
    if "[" in operands or mnemonic.startswith(("ldr", "ldur", "ldp", "ldnp")):
        if mnemonic.startswith(("ld", "cas", "swp")):
            category = "load" if mnemonic.startswith("ld") else "atomic"
        elif mnemonic.startswith("st"):
            category = "store"
        else:
            category = "memory-other"
        match = _FRAME.search(operands)
        frame = f"{match[1]}{int(match[2] or '0', 0):+d}" if match else None
        # This includes ABI save/restore and locals. Do not call all frame traffic RA spills.
        return category, frame
    if mnemonic.startswith("f") or _VECTOR.search(operands):
        return "fp/simd", None
    if mnemonic in ("mrs", "msr", "dmb", "dsb", "isb", "svc", "brk", "hlt"):
        return "system", None
    return "integer/other", None


def decode_reachable(code: bytes, base: int, seeds=()) -> dict[int, Instruction]:
    disasm = decoder()
    # One C disassembler pass per record. Constructing a detailed Capstone instruction for
    # each four-byte slice is prohibitively expensive for tens of millions of emitted words.
    decoded = {address-base: (mnemonic, operands)
               for address, size, mnemonic, operands in disasm.disasm_lite(code, base)
               if size == 4 and mnemonic not in (".byte", "udf")}
    pending = [0, *seeds]
    result: dict[int, Instruction] = {}
    while pending:
        offset = pending.pop()
        while offset not in result and 0 <= offset <= len(code)-4 and offset % 4 == 0:
            insn = decoded.get(offset)
            if insn is None:
                break
            mnemonic, operands = insn
            category, frame = classify(mnemonic, operands)
            result[offset] = Instruction(offset, mnemonic, operands, category, frame)
            control = flow(mnemonic)
            if control in ("call", "jump", "conditional"):
                match = _TARGET.search(operands)
                if match:
                    target = int(match[1], 0)-base
                    if 0 <= target < len(code) and target % 4 == 0:
                        pending.append(target)
            if control in ("return", "jump") or mnemonic in ("brk", "hlt"):
                break
            offset += 4
    return result


def code_records(path: pathlib.Path):
    """Stream records once, validating truncation and duplicate identities."""
    with path.open("rb") as stream:
        if stream.read(16) != b"X86JITCODE1\0\0\0\0\0":
            raise ValueError("invalid code sidecar magic")
        header = stream.read(8)
        if len(header) != 8:
            raise ValueError("truncated code sidecar count")
        count, = struct.unpack("<Q", header)
        seen = set()
        for _ in range(count):
            header = stream.read(24)
            if len(header) != 24:
                raise ValueError("truncated code record header")
            sequence, base, length = struct.unpack("<QQQ", header)
            if sequence in seen:
                raise ValueError(f"duplicate code sequence {sequence}")
            seen.add(sequence)
            data = stream.read(length)
            if len(data) != length:
                raise ValueError("truncated machine code")
            yield sequence, base, data
        if stream.read(1):
            raise ValueError("trailing bytes in code sidecar")


def cell_label(record, offset):
    marker = profile.marker_for(record, record.start+offset)
    if marker and marker.kind == 3 and marker.index in record.cells:
        cell = record.cells[marker.index]
        return f"{cell.guest_eip:08x} op={cell.opcode:02x}/{cell.opcode2:02x}"
    return "-"


def make_ledger(records, code_path, pc_weights, total_ns, top=15, layout=None):
    # xctrace exports instruction-interior byte addresses (commonly +1) for anonymous code.
    # Keep range/lifetime matching on the exported address, then charge its containing A64 word.
    interior_ns = sum(ns for (_, offset), ns in pc_weights.items() if offset % 4)
    aligned_weights = collections.Counter()
    for (seq, offset), ns in pc_weights.items():
        aligned_weights[seq, offset & ~3] += ns
    pc_weights = aligned_weights
    by_sequence = {r.sequence: r for r in records}
    counts = collections.Counter()
    region_counts = collections.defaultdict(collections.Counter)
    opcode_counts = collections.defaultdict(collections.Counter)
    sampled = collections.Counter()
    region_time = collections.Counter()
    region_instruction_time = collections.defaultdict(collections.Counter)
    entry_instruction_time = collections.Counter()
    block_time = collections.Counter()
    sampled_offsets = collections.defaultdict(list)
    for (seq, offset), ns in pc_weights.items():
        block_time[seq] += ns
        sampled_offsets[seq].append(offset)
    hot = set([seq for seq, _ in block_time.most_common()
               if by_sequence[seq].record_type == "block"][:top])
    hot.update(seq for seq, _ in block_time.most_common(top)
               if by_sequence[seq].record_type != "block")
    cost_time = collections.Counter()
    blocks = []
    annotated = {}
    seen = set()
    time_only_ns = 0
    for sequence, base, code in code_records(code_path):
        if sequence not in by_sequence:
            raise ValueError(f"code sequence {sequence} has no manifest record")
        record = by_sequence[sequence]
        if base != record.start or (code and len(code) != record.end-record.start):
            raise ValueError(f"manifest/code mismatch for {sequence}")
        seen.add(sequence)
        if not code:
            if record.record_type == "entry-thunk":
                counts["mutable_thunk_bytes"] += record.end-record.start
                time_only_ns += block_time[sequence]
                region_time["entry-thunk"] += block_time[sequence]
            else:
                counts["missing_code_bytes"] += record.end-record.start
            continue
        # Semantic markers denote executable boundaries, including out-of-line entry arms.
        # Sampled PCs can reveal additional indirect targets; no speculative table decoding.
        seeds = [m.offset for m in record.markers if m.offset < len(code)]
        seeds += sampled_offsets[sequence]
        insns = decode_reachable(code, base, seeds)
        cost_tags = costs.tags_for(insns, record, layout or {})
        local = collections.Counter()
        local_cost = collections.Counter()
        frame_slots = set()
        for offset, insn in insns.items():
            local[insn.category] += 1
            marker = profile.marker_for(record, base+offset)
            region = profile.marker_label(marker, record.record_type)
            region_counts[region][insn.category] += 1
            if marker and marker.kind == 3 and marker.index in record.cells:
                cell = record.cells[marker.index]
                opcode = f"{cell.opcode:02x}" + (f"/{cell.opcode2:02x}" if cell.opcode == 15 else "")
                opcode_counts[opcode][insn.category] += 1
            if insn.frame_access:
                local["frame_memory_instructions"] += 1
                frame_slots.add(insn.frame_access)
            weight = pc_weights.get((sequence, offset), 0)
            if weight:
                sampled[insn.category] += weight
                region_time[region] += weight
                region_instruction_time[region][insn.mnemonic] += weight
                if region == "block-entry":
                    entry_instruction_time[f"{insn.mnemonic} {insn.operands}"] += weight
                for tag in cost_tags[offset]:
                    cost_time[tag] += weight
                    local_cost[tag] += weight
        local["frame_slot_addresses"] = len(frame_slots)
        local["decoded_instructions"] = len(insns)
        local["code_bytes"] = len(code)
        local["unclassified_or_data_bytes"] = len(code)-4*len(insns)
        counts.update(local)
        blocks.append({"record": sequence, "record_type": record.record_type,
                       "guest_eip": f"{record.guest_eip:08x}",
                       "guest_cells": record.icount, "self_ns": block_time[sequence],
                       "fp_variant": record.fp_variant, "memory_tier": record.memory_tier,
                       "counts": dict(local),
                       "guest_disassembly": costs.x86_disassembly(record) if sequence in hot else [],
                       "cost_ns": dict(local_cost)})
        if sequence in hot:
            annotated[str(sequence)] = [
                {**dataclasses.asdict(insn), "self_ns": pc_weights.get((sequence, offset), 0),
                 "region": profile.marker_label(profile.marker_for(record, base+offset), record.record_type),
                 "guest_cell": cell_label(record, offset), "cost_tags": sorted(cost_tags[offset])}
                for offset, insn in sorted(insns.items())]
    if seen != set(by_sequence):
        raise ValueError("manifest records missing from code sidecar")
    mapped_ns = sum(pc_weights.values())
    return {"static_counts": dict(counts), "static_by_region": dict(region_counts),
            "static_by_guest_opcode": dict(opcode_counts), "sampled_instruction_class_ns": dict(sampled),
            "sampled_region_ns": dict(region_time), "runtime_sampled_ns": total_ns,
            "sampled_region_instruction_ns": {k: dict(v) for k, v in region_instruction_time.items()},
            "sampled_entry_instruction_ns": dict(entry_instruction_time.most_common()),
            "sampled_cost_tags_ns": dict(cost_time),
            "mapped_jit_ns": mapped_ns,
            "mutable_thunk_self_ns": time_only_ns,
            "mapped_but_undecoded_ns": mapped_ns-sum(sampled.values())-time_only_ns,
            "instruction_interior_export_ns": interior_ns,
            "blocks": sorted(blocks, key=lambda b: b["self_ns"], reverse=True),
            "annotated_hot_blocks": annotated,
            "caveats": ["Static counts are not dynamic execution counts.",
                        "Frame-memory accesses include ABI saves and locals, not just RA spills.",
                        "Cost tags overlap; address math is a conservative straight-line slice, not all EA work.",
                        "Unclassified bytes include literal pools, alignment, and unreachable/unknown code.",
                        "Cell markers are optimized source associations, not exact causal cost boundaries.",
                        "Sampled instruction time is statistical; stalls/skid may affect adjacent PCs."]}


def write_hot_directory(directory, report, top):
    directory.mkdir()  # refuse overwriting a previous evidence set
    total = max(1, report["runtime_sampled_ns"])
    index = ["# Time-hot guest blocks", "", "Ranked by sampled native self time, not entry counts.",
             "Static successor hints do not establish executed adjacency. Cost tags overlap.", "",
             "| Rank | Block | Self ms | Runtime % | Guest cells | Native bytes | Last guest instruction |",
             "|---:|---|---:|---:|---:|---:|---|"]
    blocks = [b for b in report["blocks"] if b["record_type"] == "block" and b["self_ns"]][:top]
    for rank, block in enumerate(blocks, 1):
        seq = str(block["record"])
        name = f"{rank:02d}-{block['guest_eip']}-record-{seq}.md"
        guest = block["guest_disassembly"]
        last = guest[-1]["text"] if guest else "snapshot unavailable"
        index.append(f"| {rank} | [{block['guest_eip']}]({name}) | {block['self_ns']/1e6:.3f} | "
                     f"{100*block['self_ns']/total:.3f} | {block['guest_cells']} | "
                     f"{block['counts']['code_bytes']} | {last} |")
        lines = [f"# Guest {block['guest_eip']}, record {seq}", "",
                 f"Native self: {block['self_ns']/1e6:.3f} ms; {100*block['self_ns']/total:.3f}% runtime.",
                 f"Guest cells: {block['guest_cells']}; native bytes: {block['counts']['code_bytes']}; "
                 f"FP variant: {block['fp_variant']}; memory tier: {block['memory_tier']}.", "",
                 "## Matched costs (overlapping tags, not predicted speedups)", ""]
        for tag, ns in sorted(block["cost_ns"].items(), key=lambda item: -item[1]):
            lines.append(f"- {tag}: {ns/1e6:.3f} ms, {100*ns/block['self_ns']:.2f}% of this block's self time")
        lines += ["", "## Exact x86 snapshot", "", "```text"]
        lines += [f"{i['eip']:08x}  {i['bytes']:<30} {i['text']}" for i in guest]
        if not guest:
            lines.append("UNAVAILABLE: do not reconstruct from current RAM or opcode metadata.")
        lines += ["```", "", "## AArch64 generated code", "", "```text",
                  "offset   self-ms    instruction ; region / guest / cost tags"]
        for insn in report["annotated_hot_blocks"].get(seq, []):
            lines.append(f"{insn['offset']:06x} {insn['self_ns']/1e6:9.3f}  "
                         f"{insn['mnemonic']} {insn['operands']} ; {insn['region']} / "
                         f"{insn['guest_cell']} / {','.join(insn['cost_tags'])}")
        lines += ["```", ""]
        (directory/name).write_text("\n".join(lines))
    (directory/"index.md").write_text("\n".join(index)+"\n")


def write_markdown(path, report, top):
    total = max(1, report["runtime_sampled_ns"])
    lines = ["# JIT final-code/time ledger", "",
             f"Runtime sampled CPU: {report['runtime_sampled_ns']/1e9:.3f} s. "
             f"Mapped JIT: {report['mapped_jit_ns']/1e9:.3f} s. "
             f"Compiler (all threads): {report['compiler_cpu_ns']/1e9:.3f} CPU s.", "",
             "## Generated regions", "", "| Region | Self CPU seconds | % runtime |",
             "|---|---:|---:|"]
    for name, ns in sorted(report["sampled_region_ns"].items(), key=lambda item: -item[1]):
        lines.append(f"| {name} | {ns/1e9:.4f} | {100*ns/total:.2f}% |")
    lines += ["", "## Host leaves outside the generated map", "",
              "| Host symbol | Self CPU seconds | % runtime |", "|---|---:|---:|"]
    for name, ns in list(report["host_leaf_ns"].items())[:top]:
        lines.append(f"| {name.replace('|', '/')} | {ns/1e9:.4f} | {100*ns/total:.2f}% |")
    lines += ["", "## Static final code", "", "| Metric | Count |", "|---|---:|"]
    for name, value in report["static_counts"].items():
        lines.append(f"| {name} | {value:,} |")
    lines += ["", "## Hot native disassembly", "",
              "Percentages below use the same runtime denominator. Dots omit cold offsets, not samples.", ""]
    for block in report["blocks"][:top]:
        if not block["self_ns"]:
            continue
        seq = str(block["record"])
        insns = report["annotated_hot_blocks"].get(seq, [])
        if not insns:
            continue
        identity = (f"guest EIP {block['guest_eip']}" if block["record_type"] == "block"
                    else block["record_type"])
        lines += [f"### Record {seq}, {identity}", "",
                  f"{block['self_ns']/1e9:.4f} s self / {100*block['self_ns']/total:.2f}% runtime; "
                  f"{block['guest_cells']} guest cells; {block['counts']['code_bytes']} native bytes.", "",
                  "```text", " offset   self-ms   %runtime  native instruction / region / guest association"]
        hottest = sorted(range(len(insns)), key=lambda i: -insns[i]["self_ns"])[:6]
        shown = set()
        for index in hottest:
            shown.update(range(max(0, index-3), min(len(insns), index+4)))
        previous = -1
        for index in sorted(shown):
            if index != previous+1:
                lines.append(" ...")
            insn = insns[index]
            lines.append(f" +{insn['offset']:05x} {insn['self_ns']/1e6:9.3f} "
                         f"{100*insn['self_ns']/total:8.3f}%  {insn['mnemonic']} {insn['operands']}"
                         f" / {insn['region']} / {insn['guest_cell']}")
            previous = index
        lines += ["```", ""]
    lines += ["## Attribution limits", "",
              f"Unknown anonymous host PCs: {report['unknown_anonymous_ns']/1e9:.4f} s.",
              f"Unmapped reasons (ns): {report['unmapped_reason_ns']}.",
              f"Mapped but undecoded samples: {report['mapped_but_undecoded_ns']/1e9:.4f} s.", ""]
    lines += [f"Mutable entry-thunk time (no immutable disassembly claimed): "
              f"{report['mutable_thunk_self_ns']/1e9:.4f} s.", ""]
    lines += [f"- {text}" for text in report["caveats"]]
    path.write_text("\n".join(lines)+"\n")


@dataclasses.dataclass
class RuntimeBucket:
    weights: collections.Counter = dataclasses.field(default_factory=collections.Counter)
    host: collections.Counter = dataclasses.field(default_factory=collections.Counter)
    unmapped: collections.Counter = dataclasses.field(default_factory=collections.Counter)
    totals: collections.Counter = dataclasses.field(default_factory=collections.Counter)

    def add(self, sample, ranges):
        self.totals["samples"] += 1
        self.totals["runtime_ns"] += sample.weight_ns
        pc = sample.addresses[0] if sample.addresses else 0
        record, reason = ranges.resolve(pc, sample.wall_time_ns)
        if record is not None:
            self.weights[record.sequence, pc-record.start] += sample.weight_ns
        else:
            self.unmapped[reason] += sample.weight_ns
            symbol = sample.symbols[0] if sample.symbols else "<unknown>"
            self.host[symbol] += sample.weight_ns


def select_runtime_bucket(buckets, thread):
    if thread.lower() == "auto":
        scores = {name: sum(bucket.weights.values()) for name, bucket in buckets.items()}
        if not scores or not max(scores.values()):
            raise SystemExit("No sampled thread executes mapped JIT code; inspect trace/map coverage")
        thread = max(scores, key=scores.get)
    bucket = buckets.get(thread, RuntimeBucket())
    if not bucket.totals["samples"]:
        raise SystemExit("No runtime samples matched. Use x86_jit_profile.py --list-threads; "
                         "do not interpret an empty profile as zero execution cost.")
    return thread, bucket


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("manifest", type=pathlib.Path)
    parser.add_argument("--code", type=pathlib.Path)
    parser.add_argument("--trace", type=pathlib.Path)
    parser.add_argument("--timeline", type=pathlib.Path)
    parser.add_argument("--frames")
    parser.add_argument("--thread", default="auto", help="auto (mapped JIT worker) or name substring")
    parser.add_argument("--top", type=int, default=15)
    parser.add_argument("--output", type=pathlib.Path, required=True)
    parser.add_argument("--report", type=pathlib.Path, help="readable Markdown with hot disassembly")
    parser.add_argument("--hot-directory", type=pathlib.Path, help="full paired disassembly for top guest blocks")
    parser.add_argument("--exclude-runtime-compiler", action="store_true",
                        help="explicitly exclude native compilation from the runtime denominator")
    args = parser.parse_args()
    records = profile.load_manifest(args.manifest)
    ranges = profile.RangeMap(records)
    bucket = RuntimeBucket()
    selected_thread = None
    compiler = profile.CompilerReport()
    if args.trace:
        if not args.timeline or not args.frames or not args.thread:
            parser.error("trace requires timeline and frames START:END")
        first, last = map(int, args.frames.split(":"))
        start, end = profile.timeline_window(args.timeline, first, last,
                            profile.trace_start_unix_ns(profile.export_toc(args.trace)))
        buckets = collections.defaultdict(RuntimeBucket)
        automatic = args.thread.lower() == "auto"
        def consume(sample):
            if not start <= sample.time_ns < end:
                return
            compiling = profile.add_compiler_sample(compiler, sample)
            if compiling and args.exclude_runtime_compiler:
                return
            if not automatic and args.thread.lower() not in sample.thread.lower():
                return
            buckets[sample.thread if automatic else args.thread].add(sample, ranges)
        profile.load_trace_samples(args.trace, "", consume)
        selected_thread, bucket = select_runtime_bucket(buckets, args.thread)
    weights, host, unmapped_reasons, totals = bucket.weights, bucket.host, bucket.unmapped, bucket.totals
    layout = {}
    with args.manifest.open() as source:
        for line in source:
            if line.startswith("# cpu-layout "):
                layout = {k: int(v) for k, v in re.findall(r"(\w+)=(-?\d+)", line)}
                break
    report = make_ledger(records, args.code or pathlib.Path(str(args.manifest)+".code"),
                         weights, totals["runtime_ns"], args.top, layout)
    report["host_leaf_ns"] = dict(host.most_common())
    report["unmapped_reason_ns"] = dict(unmapped_reasons)
    report["unknown_anonymous_ns"] = sum(ns for name, ns in host.items()
                                         if profile.is_anonymous_pc_symbol(name))
    report["compiler_cpu_ns"] = compiler.total
    report["compiler_by_thread_ns"] = dict(compiler.by_thread)
    report["runtime_samples"] = totals["samples"]
    report["runtime_thread"] = selected_thread
    report["runtime_compiler_excluded"] = args.exclude_runtime_compiler
    args.output.write_text(json.dumps(report, indent=2)+"\n")
    if args.report:
        write_markdown(args.report, report, args.top)
    if args.hot_directory:
        write_hot_directory(args.hot_directory, report, args.top)
    print(f"Ledger: {len(records)} records; {report['static_counts'].get('decoded_instructions', 0):,} "
          f"decoded AArch64 instructions; runtime samples {totals['samples']:,}")
    print(f"Runtime {totals['runtime_ns']/1e9:.3f}s; mapped JIT {report['mapped_jit_ns']/1e9:.3f}s; "
          f"compiler {compiler.total/1e9:.3f} CPU s")
    for region, ns in sorted(report["sampled_region_ns"].items(), key=lambda item: -item[1])[:args.top]:
        print(f"{ns/1e9:9.3f}s {100*ns/max(1, totals['runtime_ns']):6.2f}% runtime {region}")
    print(f"Full ledger and annotated hot blocks: {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
