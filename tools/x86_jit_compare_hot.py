#!/usr/bin/env python3
"""Compare exact code identities ranked by a specified measured baseline profile.

This is a static before/after audit, not new timing or dynamic instruction counts.
Unknown/missing guest snapshots are never substituted with current memory.
"""
import argparse
import collections
import json
from pathlib import Path

try:
    from tools import x86_jit_profile as profile, x86_jit_ledger as ledger
except ModuleNotFoundError:
    import x86_jit_profile as profile
    import x86_jit_ledger as ledger


def identity(r):
    return (r.guest_eip, r.guest_code, r.mode, r.fp_variant, r.memory_tier,
            r.required_mask, r.icount)


def inspect(record, path):
    base, code = profile.load_code_record(Path(str(path)+".code"), record.sequence)
    if base != record.start or len(code) != record.end-record.start:
        raise ValueError("manifest/code mismatch")
    decoded = ledger.decode_reachable(code, base, [m.offset for m in record.markers])
    return dict(bytes=len(code), instructions=len(decoded),
                frame_memory=sum(bool(i.frame_access) for i in decoded.values()),
                calls=sum(i.category == "call" for i in decoded.values())), decoded


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("baseline", type=Path)
    p.add_argument("candidate", type=Path)
    p.add_argument("--ledger", type=Path, required=True)
    p.add_argument("--output", type=Path, required=True)
    p.add_argument("--top", type=int, default=50)
    args = p.parse_args()
    old = {r.sequence: r for r in profile.load_manifest(args.baseline)}
    by_key = collections.defaultdict(list)
    for r in profile.load_manifest(args.candidate):
        if r.record_type == "block" and r.guest_code:
            by_key[identity(r)].append(r)
    measured = json.loads(args.ledger.read_text())
    hot = [b for b in measured["blocks"] if b["record_type"] == "block" and b["self_ns"]][:args.top]
    args.output.mkdir()  # Refuse overwriting prior evidence.
    rows = []
    lines = ["# Static comparison of baseline time-hot blocks", "",
             "Ranked by baseline sampled self time; this is not a new time profile.",
             "The earliest exact match is shown; all matching sizes are retained.", "",
             "| Rank | EIP | Baseline self ms | Bytes before → after | Frame memory before → after |",
             "|---:|---|---:|---|---|"]
    for rank, b in enumerate(hot, 1):
        before = old[b["record"]]
        if before.guest_eip != int(b["guest_eip"], 16):
            raise ValueError("ledger/manifest identity mismatch")
        matches = sorted(by_key[identity(before)], key=lambda r: r.sequence) if before.guest_code else []
        if not matches:
            rows.append(dict(rank=rank, eip=b["guest_eip"], status="no-exact-match"))
            lines.append(f"| {rank} | {b['guest_eip']} | {b['self_ns']/1e6:.3f} | missing | — |")
            continue
        after = matches[0]
        a, adis = inspect(before, args.baseline)
        z, zdis = inspect(after, args.candidate)
        sizes = sorted({r.end-r.start for r in matches})
        rows.append(dict(rank=rank, eip=b["guest_eip"], old_record=before.sequence,
                         new_record=after.sequence, old=a, new=z,
                         matching_copies=len(matches), matching_sizes=sizes))
        name = f"{rank:02d}-{b['guest_eip']}.md"
        lines.append(f"| {rank} | [{b['guest_eip']}]({name}) | {b['self_ns']/1e6:.3f} | "
                     f"{a['bytes']} → {z['bytes']} | {a['frame_memory']} → {z['frame_memory']} |")
        body = [f"# {b['guest_eip']}", "", f"Matching candidate sizes: {sizes}", "",
                "## Exact guest code", "", "```text"]
        body += [f"{i['eip']:08x} {i['bytes']:<30} {i['text']}" for i in profile_guest(before)]
        body += ["```", ""]
        for label, insns in (("Baseline", adis), ("Candidate", zdis)):
            body += [f"## {label}", "", "```text"]
            body += [f"{off:06x} {i.mnemonic} {i.operands}" for off, i in sorted(insns.items())]
            body += ["```", ""]
        (args.output/name).write_text("\n".join(body)+"\n")
    (args.output/"index.md").write_text("\n".join(lines)+"\n")
    (args.output/"comparison.json").write_text(json.dumps(rows, indent=2)+"\n")
    matched = [r for r in rows if "old" in r]
    print(f"Exact matches: {len(matched)}/{len(rows)}")
    for metric in ("bytes", "instructions", "frame_memory", "calls"):
        print(metric, sum(r["old"][metric] for r in matched), "->",
              sum(r["new"][metric] for r in matched))


def profile_guest(record):
    return ledger.costs.x86_disassembly(record)


if __name__ == "__main__":
    main()
