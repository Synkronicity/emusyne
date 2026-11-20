#!/usr/bin/env python3
"""Freeze hot native owners, then prove their full instruction bodies join sampled CFGs.

Selection weights interrupted native PCs, pooling FP/memory variants by EIP,
source hash and mode. The denominator is ALL EL1 samples, including compilation
and device work. This is sampled execution share, not modeled guest cycles.
Graph membership requires identical instruction PCs and bytes, not just an entry
address. Q records prove installed topology; lifetime-aware samples prove use.
"""
import argparse
import collections
import csv
import json
import re
from pathlib import Path

import x86_jit_profile as jit


def instruction_bytes(record):
    """G concatenates C instructions in guest-PC order, excluding graph holes."""
    if not record.guest_code or len(record.cells) != record.icount:
        raise ValueError(f"Missing full guest source for owner {record.sequence}")
    result, offset = {}, 0
    for cell in sorted(record.cells.values(), key=lambda c: c.guest_eip):
        if cell.guest_eip in result:
            raise ValueError("Duplicate guest instruction")
        result[cell.guest_eip] = record.guest_code[offset:offset + cell.length].hex()
        offset += cell.length
    if offset != len(record.guest_code):
        raise ValueError("Guest source length differs from instruction lengths")
    return result


def capture(root):
    metadata = json.loads((root / 'el1-pc.csv.json').read_text())
    with (root / 'el1-pc.csv').open() as stream:
        rows = list(csv.DictReader(stream))
    if not rows or len(rows) != metadata['samples'] or metadata['errors'] or metadata['full']:
        raise ValueError('Empty, incomplete or failed capture')
    records = jit.load_manifest(root / 'jit.tsv')
    ranges = jit.RangeMap(records)
    hits, cells = collections.Counter(), collections.defaultdict(collections.Counter)
    for row in rows:
        pc = int(row['pc'], 16)
        record = ranges.lookup(pc, int(row['unix_ns']))
        if record is None or record.record_type != 'block':
            continue
        hits[record.sequence] += 1
        marker = jit.marker_for(record, pc)
        if marker and marker.kind == 3 and marker.index in record.cells:
            cells[record.sequence][record.cells[marker.index].guest_eip] += 1
    return records, hits, cells, len(rows)


def select(root, percent):
    records, hits, _, total = capture(root)
    by_id = {r.sequence: r for r in records}
    logical = collections.defaultdict(collections.Counter)
    for sequence, count in hits.items():
        r = by_id[sequence]
        logical[(r.guest_eip, r.code_hash, r.mode)][sequence] = count
    selected, cumulative = [], 0
    for identity, variants in sorted(logical.items(), key=lambda item: -sum(item[1].values())):
        count = sum(variants.values())
        cumulative += count
        r = by_id[variants.most_common(1)[0][0]]
        source = instruction_bytes(r)
        selected.append(dict(guest_eip=f'{identity[0]:08x}', code_hash=f'{identity[1]:016x}',
            mode=identity[2], samples=count, percent_all_el1=count * 100 / total,
            cumulative_percent_all_el1=cumulative * 100 / total, representative=r.sequence,
            icount=r.icount, instructions={f'{pc:08x}': data for pc, data in source.items()},
            variants=[dict(sequence=seq, samples=n, cfg_blocks=by_id[seq].cfg_blocks)
                      for seq, n in variants.most_common()]))
        if cumulative * 100 / total >= percent:
            break
    if cumulative * 100 / total < percent:
        raise ValueError('Native owner samples do not reach requested share')
    return dict(basis=__doc__, capture=str(root.resolve()), total_el1_samples=total,
                native_owner_samples=sum(hits.values()), selected_count=len(selected),
                selected_percent_all_el1=cumulative * 100 / total, selected=selected)


def decode_neighbor_cell(decoder, pc, data):
    # The frontend uses UD0 plus an immediate byte for its private driver ABI.
    # Capstone sees a two-byte trap and may decode the argument as an opcode.
    # This external-service boundary must never invent a fallthrough neighbor.
    raw = bytes.fromhex(data)
    if len(raw) == 3 and raw[:2] == b'\x0f\xff':
        return None
    instructions = list(decoder.disasm(raw, pc))
    if len(instructions) != 1 or instructions[0].size != len(raw):
        raise ValueError(f'Incomplete instruction decode at {pc:08x}')
    return instructions[0]


def neighborhoods(root, selection):
    """Freeze observed direct neighbors using the same baseline source snapshots.

    Capstone is used only by this offline expansion step. Replay and native code
    never depend on it. Call/return and indirect targets remain graph boundaries.
    """
    import capstone
    modes = {t['mode'] for t in selection['selected']}
    if any(not mode & 1 for mode in modes):
        raise ValueError('Neighborhood expansion currently requires 32-bit CS')
    records = [r for r in jit.load_manifest(root / 'jit.tsv')
               if r.record_type == 'block' and r.mode in modes]
    decoder = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
    decoder.detail = True
    sources = {r.sequence: instruction_bytes(r) for r in records}
    by_pc, by_entry, decoded = collections.defaultdict(list), collections.defaultdict(list), {}
    for r in records:
        by_entry[(r.mode, r.guest_eip)].append(r)
        for pc, data in sources[r.sequence].items():
            by_pc[(r.mode, pc)].append(r)
            key = r.mode, pc, data
            if key not in decoded:
                decoded[key] = decode_neighbor_cell(decoder, pc, data)
    targets = []
    for target in selection['selected']:
        center = {int(pc, 16): data for pc, data in target['instructions'].items()}
        wanted, connections, added = dict(center), {}, []
        def neighbor(pc, incoming):
            candidates = (by_pc if incoming else by_entry)[(target['mode'], pc)]
            if not candidates:
                raise ValueError(f'Missing observed neighbor at {pc:08x}')
            # Incoming prefixes retain their setup block. For successors retain
            # the longest observed linear owner starting at the destination.
            r = (min(candidates, key=lambda r: r.guest_eip) if incoming else
                 max(candidates, key=lambda r: r.icount))
            subset = {p: data for p, data in sources[r.sequence].items() if p <= pc} if incoming else sources[r.sequence]
            for p, data in subset.items():
                if p in wanted and wanted[p] != data:
                    raise ValueError(f'Conflicting neighbor instruction at {p:08x}')
                wanted[p] = data
            added.append(dict(entry=f'{r.guest_eip:08x}', sequence=r.sequence,
                role='predecessor' if incoming else 'successor', instructions=len(subset)))
        for (mode, pc, data), insn in decoded.items():
            if mode != target['mode'] or insn is None:
                continue
            inside = center.get(pc) == data
            destinations = []
            if insn.group(capstone.CS_GRP_JUMP):
                if insn.operands[0].type == capstone.x86.X86_OP_IMM:
                    destinations.append(('jump', insn.operands[0].imm & 0xffffffff))
                    if insn.id != capstone.x86.X86_INS_JMP:
                        destinations.append(('fallthrough', pc + insn.size))
            elif not any(insn.group(g) for g in (capstone.CS_GRP_CALL, capstone.CS_GRP_RET,
                                                capstone.CS_GRP_IRET, capstone.CS_GRP_INT)):
                if pc + insn.size == int(target['guest_eip'], 16):
                    destinations.append(('fallthrough', pc + insn.size))
            for kind, destination in destinations:
                enters = destination in center
                if not inside and not enters:
                    continue
                if not inside:
                    neighbor(pc, True)
                if inside and not enters:
                    neighbor(destination, False)
                connections[(pc, destination)] = dict(source=f'{pc:08x}', target=f'{destination:08x}',
                    kind=kind, source_bytes=data, source_asm=f'{insn.mnemonic} {insn.op_str}')
        expanded = dict(target, center_instructions=target['instructions'],
            instructions={f'{pc:08x}': data for pc, data in sorted(wanted.items())},
            neighborhood_icount=len(wanted), connections=list(connections.values()), neighbors=added)
        targets.append(expanded)
    return dict(selection, selected=targets,
        scope='Original hot bodies plus observed direct-jump/fallthrough predecessors and successor blocks; requires a common sampled graph and internal connections.')


def load_cfg_log(path):
    """Read existing cold compiler descriptions; never infer edges from proximity."""
    graphs, current = {}, None
    def finish():
        if current is None or not current['blocks']:
            return
        if len(current['cells']) != current['nodes'] or len(current['bbs']) != current['blocks']:
            raise ValueError('Incomplete CFG compiler description')
        key = current['key']
        if key in graphs and graphs[key] != current:
            raise ValueError('Conflicting topology for the same compiled source variant')
        graphs[key] = current
    with path.open() as stream:
        for line in stream:
            if line.startswith(('[x86-cfg-native]', '[x86-cfg-construct]')):
                finish()
                current = None
                if not line.startswith('[x86-cfg-native] phase=compiled '):
                    continue
                fields = dict(re.findall(r'(\w+)=([^\s]+)', line))
                current = dict(key=(int(fields['entry'], 16), int(fields['hash'], 16),
                    int(fields['fp']), int(fields['phys'], 16)),
                    nodes=int(fields['nodes']), blocks=int(fields['blocks']), cells={}, bbs={}, edges=[])
            elif current is not None and line.startswith(
                    ('[x86-cfg-cell]', '[x86-cfg-bb]', '[x86-cfg-edge]')):
                # Native MIR/code traces can interleave megabyte hex lines.  They
                # contain no topology and make this unanchored regex quadratic.
                fields = dict(re.findall(r'(\w+)=([^\s]+)', line))
                if line.startswith('[x86-cfg-cell]'):
                    current['cells'][int(fields['n'])] = dict(pc=int(fields['pc'], 16),
                        bb=int(fields['bb']), length=int(fields['len']))
                elif line.startswith('[x86-cfg-bb]'):
                    current['bbs'][int(fields['bb'])] = dict(first=int(fields['first']), count=int(fields['count']))
                elif line.startswith('[x86-cfg-edge]'):
                    current['edges'].append(dict(bb=int(fields['bb']), pc=int(fields['pc'], 16),
                        target=int(fields['target']), stop=int(fields['stop']), checkpoint=bool(int(fields['check']))))
    finish()
    return graphs


def internal_connections(record, graph, connections):
    if graph is None or graph['blocks'] != record.cfg_blocks:
        return None
    if len(graph['cells']) != record.icount or any(
            n not in record.cells or record.cells[n].guest_eip != c['pc'] or
            record.cells[n].length != c['length'] for n, c in graph['cells'].items()):
        raise ValueError('Compiler description and profile map disagree')
    by_pc = {c['pc']: (n, c) for n, c in graph['cells'].items()}
    result = []
    for connection in connections:
        source, target = int(connection['source'], 16), int(connection['target'], 16)
        if source not in by_pc or target not in by_pc:
            return None
        n, cell = by_pc[source]
        nt, destination = by_pc[target]
        match = None
        if connection['kind'] == 'fallthrough' and cell['bb'] == destination['bb'] and n + 1 == nt and source + cell['length'] == target:
            match = dict(source=connection['source'], target=connection['target'],
                         kind='within-basic-block', checkpoint=False)
        else:
            block = graph['bbs'][cell['bb']]
            if n == block['first'] + block['count'] - 1:
                for edge in graph['edges']:
                    if edge['bb'] == cell['bb'] and edge['pc'] == target and edge['target'] == destination['bb'] and edge['stop'] == 0:
                        if target <= source and not edge['checkpoint']:
                            return None
                        match = dict(source=connection['source'], target=connection['target'],
                                     kind='internal-edge', checkpoint=edge['checkpoint'])
                        break
        if match is None:
            return None
        result.append(match)
    return result


def audit(root, selection):
    records, hits, cells, total = capture(root)
    targets = selection['selected']
    descriptions = load_cfg_log(root / 'console.log') if any(t.get('connections') for t in targets) else {}
    by_pc = collections.defaultdict(list)
    for r in records:
        if r.record_type == 'block' and r.cfg_blocks is not None:
            pcs = {c.guest_eip for c in r.cells.values()}
            for target in targets:
                if r.mode == target['mode'] and int(target['guest_eip'], 16) in pcs:
                    by_pc[target['guest_eip']].append(r)
    results = []
    for target in targets:
        wanted = {int(pc, 16): data for pc, data in target['instructions'].items()}
        center = {int(pc, 16) for pc in target.get('center_instructions', target['instructions'])}
        owners = []
        for r in by_pc[target['guest_eip']]:
            actual = instruction_bytes(r)
            if not all(actual.get(pc) == data for pc, data in wanted.items()):
                continue
            connections = internal_connections(r, descriptions.get((r.guest_eip, r.code_hash, r.fp_variant, r.physical)), target['connections']) if target.get('connections') else []
            owners.append(dict(sequence=r.sequence, entry=f'{r.guest_eip:08x}',
                code_hash=f'{r.code_hash:016x}', cfg_blocks=r.cfg_blocks, icount=r.icount,
                fp_variant=r.fp_variant, memory_tier=r.memory_tier,
                native_samples=hits[r.sequence],
                selected_body_samples=sum(cells[r.sequence][pc] for pc in center),
                connections_internal=connections is not None, connections=connections))
        joined = [o for o in owners if o['cfg_blocks'] >= 2 and o['connections_internal']]
        used = any(o['selected_body_samples'] > 0 for o in joined)
        results.append(dict(guest_eip=target['guest_eip'],
            baseline_percent_all_el1=target['percent_all_el1'],
            all_instructions_match=True if owners else False,
            sampled_cfg_contains_full_body=used,
            owners=sorted(owners, key=lambda o: -o['selected_body_samples'])))
    return dict(capture=str(root.resolve()), total_el1_samples=total,
        selected_count=len(targets), baseline_percent_all_el1=selection['selected_percent_all_el1'],
        all_selected_join_sampled_cfg=all(r['sampled_cfg_contains_full_body'] for r in results),
        selected=results)



def coverage_curve(root):
    """Rank installed graphs without conflating linear owners or FP variants.

    Every percentage keeps its denominator explicit. This ranks interrupted-PC
    samples in graph bodies, not guest cycle counts or entry frequency. Native
    publication/seam/driver work is outside those bodies and remains in ALL EL1.
    """
    records, hits, _, total = capture(root)
    grouped = collections.defaultdict(list)
    kinds = collections.Counter()
    for r in records:
        if r.record_type != 'block' or not hits[r.sequence]:
            continue
        kind = 'unknown' if r.cfg_blocks is None else 'graph' if r.cfg_blocks >= 2 else 'linear'
        kinds[kind] += hits[r.sequence]
        if kind == 'graph':
            grouped[(r.guest_eip, r.code_hash, r.mode)].append(r)
    native = sum(kinds.values())
    graphs, cumulative = [], 0
    ordered = sorted(grouped.items(),
                     key=lambda pair: (-sum(hits[r.sequence] for r in pair[1]), pair[0]))
    for (pc, code_hash, mode), variants in ordered:
        samples = sum(hits[r.sequence] for r in variants)
        cumulative += samples
        graphs.append(dict(rank=len(graphs) + 1, guest_eip=f'{pc:08x}',
            code_hash=f'{code_hash:016x}', mode=mode, samples=samples,
            sampled_artifacts=len(variants), max_instructions=max(r.icount for r in variants),
            max_basic_blocks=max(r.cfg_blocks for r in variants),
            sampled_artifact_body_bytes=sum(r.end - r.start for r in variants),
            percent_all_el1=samples * 100 / total,
            percent_native_owners=samples * 100 / native,
            cumulative_percent_all_el1=cumulative * 100 / total,
            cumulative_percent_native_owners=cumulative * 100 / native))
    curve = []
    for count in sorted({min(n, len(graphs)) for n in (5, 10, 25, 50, 100, 200, 400, 800, len(graphs))} - {0}):
        row = graphs[count - 1]
        curve.append(dict(graphs=count,
            percent_all_el1=row['cumulative_percent_all_el1'],
            percent_native_owners=row['cumulative_percent_native_owners'],
            sampled_artifacts=sum(g['sampled_artifacts'] for g in graphs[:count]),
            sampled_artifact_body_bytes=sum(g['sampled_artifact_body_bytes'] for g in graphs[:count])))
    return dict(capture=str(root.resolve()),
        basis='Interrupted PCs in installed multi-block graph bodies; FP/memory/recompiled variants pooled by entry/source hash/mode. Body bytes include every sampled artifact, excluding thunks/seams. Does not prove frozen-neighborhood membership.',
        total_el1_samples=total, native_owner_samples=native,
        graph_samples=kinds['graph'], linear_samples=kinds['linear'],
        unknown_topology_samples=kinds['unknown'], other_el1_samples=total - native,
        logical_graph_count=len(graphs), curve=curve, graphs=graphs)

def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    parser.add_argument('--selection', type=Path, help='Frozen selection to audit; otherwise select')
    parser.add_argument('--expand-neighborhoods', action='store_true', help='Expand a frozen selection using observed predecessor/successor source; requires Capstone')
    parser.add_argument('--percent', type=float, default=30)
    parser.add_argument('--curve', action='store_true', help='Rank installed graphs and report coverage per graph budget')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    if not 0 < args.percent <= 100:
        parser.error('percent must be in (0,100]')
    if args.expand_neighborhoods and not args.selection:
        parser.error('--expand-neighborhoods requires --selection')
    if args.curve and (args.selection or args.expand_neighborhoods):
        parser.error('--curve cannot be combined with a selection or expansion')
    if args.curve:
        result = coverage_curve(args.capture)
    elif args.selection:
        selection = json.loads(args.selection.read_text())
        result = neighborhoods(args.capture, selection) if args.expand_neighborhoods else audit(args.capture, selection)
    else:
        result = select(args.capture, args.percent)
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({k: v for k, v in result.items() if k not in ('selected', 'graphs', 'basis')}, indent=2))
    if args.selection and not args.expand_neighborhoods and not result['all_selected_join_sampled_cfg']:
        raise SystemExit(1)


if __name__ == '__main__':
    main()
