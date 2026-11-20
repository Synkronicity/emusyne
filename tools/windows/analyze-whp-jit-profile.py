"""Resolve WHP wall-time samples against executable symbols and timestamped JIT code.

JIT arena addresses can be reused. Ambiguous or missing lifetime evidence stays
unresolved; a later compilation must never steal samples from an earlier one.
"""
import argparse
from bisect import bisect_right
from collections import Counter, defaultdict
import csv
import json
from pathlib import Path
import re
import struct
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from x86_jit_profile import load_manifest


class CodeIndex:
    def __init__(self, records):
        self.pages = defaultdict(list)
        for record in records:
            for page in range(record.start >> 12, ((record.end - 1) >> 12) + 1):
                self.pages[page].append(record)

    def resolve(self, pc, unix_ns):
        candidates = [r for r in self.pages.get(pc >> 12, ()) if r.start <= pc < r.end]
        if not candidates:
            return None, "unmapped"
        if not unix_ns:
            return None, "missing sample timestamp"
        # Even a single record may belong to a different reuse of the arena.
        live = [r for r in candidates if r.born_unix_ns and r.born_unix_ns <= unix_ns
                and (not r.retired_unix_ns or unix_ns < r.retired_unix_ns)]
        if len(live) != 1:
            return None, "ambiguous lifetime" if len(live) > 1 else "no live record"
        return live[0], None


def phase(record, offset):
    markers = [m for m in record.markers if m.offset <= offset]
    if not markers:
        return "unmarked"
    marker = markers[-1]
    return {41: "native-c-seam", 42: "native-x87-publication"}.get(marker.kind, marker.name)


def backend(record):
    if any(m.name == "para-entry" for m in record.markers):
        return "para"
    return "mir" if record.record_type == "block" else record.record_type


def read_linker_map(path):
    symbols, text_end = {}, 0
    for line in path.read_text(encoding="utf-8").splitlines():
        match = re.match(r"^([0-9a-f]+) ([0-9a-f]+)\s+\d+ ( +)(.*)$", line)
        if match and len(match[3]) >= 12:
            symbols[int(match[1], 16)] = match[4]
        match = re.match(r"^([0-9a-f]+) ([0-9a-f]+)\s+\d+ \.text$", line)
        if match:
            text_end = int(match[1], 16) + int(match[2], 16)
    if not symbols or not text_end:
        raise ValueError("linker map contains no recognized executable text")
    return symbols, sorted(symbols), text_end


def selected_code(path, wanted):
    result = {}
    with path.open("rb") as source:
        if source.read(16) != b"X86JITCODE1\0\0\0\0\0":
            raise ValueError("invalid code sidecar magic")
        count, = struct.unpack("<Q", source.read(8))
        for _ in range(count):
            seq, base, length = struct.unpack("<QQQ", source.read(24))
            if seq in wanted:
                code = source.read(length)
                if len(code) != length:
                    raise ValueError("truncated code sidecar")
                result[seq] = (base, code)
            else:
                source.seek(length, 1)
    if result.keys() != wanted:
        raise ValueError(f"missing selected code records: {wanted - result.keys()}")
    return result


def disassemble(path, records, code_path, locations, counts):
    import capstone
    code_records = selected_code(code_path, {r.sequence for r in records})
    host = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_64)
    lines = ["# Sample-selected Windows x86 code", "",
             "Host code is the exact emitted snapshot. Counts are resident wall-time samples,",
             "not instruction executions. Body spans include operand rewrites and FP metadata.", ""]
    sizes = []
    for record in records:
        base, code = code_records[record.sequence]
        if base != record.start or len(code) != record.end - record.start:
            raise ValueError("code/manifest range mismatch")
        lines += [f"## {backend(record)} record {record.sequence}, guest {record.guest_eip:08x}", "",
                  f"Samples: {counts[record.sequence]}; guest cells: {record.icount}; "
                  f"host bytes: {len(code)}; required mask: {record.required_mask:016x}; "
                  f"memory tier: {record.memory_tier} (0 raw, 1 checked writes, 2 checked).", ""]
        if record.guest_code:
            guest = capstone.Cs(capstone.CS_ARCH_X86,
                                capstone.CS_MODE_32 if record.mode & 1 else capstone.CS_MODE_16)
            lines += ["Guest source:", "", "```asm"]
            pos = 0
            for cell in sorted(record.cells.values(), key=lambda c: c.guest_eip):
                chunk = record.guest_code[pos:pos + cell.length]
                decoded = list(guest.disasm(chunk, cell.guest_eip))
                for insn in decoded:
                    lines.append(f"{insn.address:08x}  {insn.bytes.hex():24} {insn.mnemonic} {insn.op_str}")
                if sum(i.size for i in decoded) != len(chunk):
                    lines.append(f"; undecoded guest bytes: {chunk.hex()}")
                pos += cell.length
            lines += ["```", ""]
        else:
            lines += ["Guest byte snapshot unavailable.", ""]
        lines += ["Host source (left column: samples in instruction byte range):", "", "```asm"]
        last_phase, decoded_bytes, instructions = None, 0, Counter()
        for insn in host.disasm(code, base):
            offset = insn.address - base
            region = phase(record, offset)
            if region != last_phase:
                lines.append(f"; {region}")
                last_phase = region
            samples = sum(locations[(record.sequence, n)] for n in range(offset, offset + insn.size))
            lines.append(f"{samples:5} +{offset:04x} {insn.bytes.hex():30} {insn.mnemonic} {insn.op_str}")
            decoded_bytes += insn.size
            instructions[region] += 1
        if decoded_bytes != len(code):
            lines.append(f"; undecoded trailing bytes at +{decoded_bytes:x}: {code[decoded_bytes:].hex()}")
        lines += ["```", ""]
        sizes.append({"sequence": record.sequence, "backend": backend(record),
                      "guest_cells": record.icount, "host_bytes": len(code),
                      "decoded_bytes": decoded_bytes, "static_instructions_by_span": dict(instructions)})
    path.write_text("\n".join(lines), encoding="utf-8")
    return sizes


def analyze(samples, map_path, records, first, last):
    index = CodeIndex(records)
    symbols, addresses, text_end = read_linker_map(map_path)
    groups, functions, phases, blocks, locations = (Counter() for _ in range(5))
    frames, faults, total = [], 0, 0
    with samples.open(encoding="utf-8") as source:
        image_base = int(re.search(r"image_base=(0x[0-9a-f]+)", source.readline())[1], 16)
        for row in csv.DictReader(source):
            if any(v is None or v == "" for v in row.values()):
                continue
            frame, pc = int(row["frame"]), int(row["rip"], 16)
            if not first <= frame < last:
                continue
            frames.append(frame)
            faults += int(row["in_fault"])
            total += 1
            rva = pc - image_base
            if 0x1000 <= rva < text_end:
                symbol_index = bisect_right(addresses, rva) - 1
                name = symbols[addresses[symbol_index]] if symbol_index >= 0 else "[unmapped executable]"
                groups["executable"] += 1
                functions[name] += 1
                continue
            record, error = index.resolve(pc, int(row.get("unix_ns", 0)))
            if record is None:
                groups[error] += 1
                continue
            kind, offset = backend(record), pc - record.start
            groups[kind] += 1
            phases[(kind, phase(record, offset))] += 1
            blocks[record.sequence] += 1
            locations[(record.sequence, offset)] += 1
    assert sum(groups.values()) == total
    assert sum(functions.values()) + sum(blocks.values()) + sum(
        count for key, count in groups.items() if key not in {"executable", "para", "mir", "driver", "entry-thunk"}) == total
    def percent(count):
        return round(100 * count / total, 4) if total else 0
    report = {"kind": "resident wall-time cancellation samples; not on-core CPU samples or execution counts",
              "samples": total, "frames": [min(frames), max(frames)] if frames else [],
              "inside_fault_callback": faults,
              "categories": [{"category": k, "samples": n, "percent": percent(n)} for k, n in groups.most_common()],
              "phases": [{"backend": k[0], "phase": k[1], "samples": n, "percent": percent(n)} for k, n in phases.most_common()],
              "functions": [{"symbol": k, "samples": n, "percent": percent(n)} for k, n in functions.most_common()]}
    by_sequence = {r.sequence: r for r in records}
    report["hot_records"] = [{"sequence": seq, "samples": count, "percent": percent(count),
                              "backend": backend(by_sequence[seq]), "guest_eip": hex(by_sequence[seq].guest_eip),
                              "guest_cells": by_sequence[seq].icount,
                              "memory_tier": by_sequence[seq].memory_tier}
                             for seq, count in blocks.most_common(100)]
    return report, blocks, locations


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("samples", type=Path)
    parser.add_argument("--map", required=True, type=Path)
    parser.add_argument("--jit-map", required=True, type=Path)
    parser.add_argument("--first", type=int, default=7300)
    parser.add_argument("--last", type=int, default=10950)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--disassembly", type=Path)
    args = parser.parse_args()
    records = load_manifest(args.jit_map)
    report, blocks, locations = analyze(args.samples, args.map, records, args.first, args.last)
    if args.disassembly:
        by_sequence = {r.sequence: r for r in records}
        selected = []
        for kind, limit in (("para", 10), ("mir", 5), ("driver", 3)):
            selected += [by_sequence[seq] for seq, _ in blocks.most_common()
                         if backend(by_sequence[seq]) == kind][:limit]
        report["selected_static_code"] = disassemble(args.disassembly, selected,
                Path(str(args.jit_map) + ".code"), locations, blocks)
    args.output.write_text(json.dumps(report, indent=2), encoding="utf-8")
    print(json.dumps({k: report[k] for k in ("samples", "frames", "inside_fault_callback", "categories", "phases")}, indent=2))
    for row in report["functions"][:20]:
        print(f"{row['percent']:7.3f}% {row['samples']:6} {row['symbol'][:200]}")


if __name__ == "__main__":
    main()
