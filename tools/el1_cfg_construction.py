#!/usr/bin/env python3
"""Match frozen bodies against immutable CFG construction snapshots.

This diagnoses source/admission decisions only. Construction, including a
"selected" reason, does not prove native publication, internal edges, or use.
Use el1_cfg_coverage.py and a sampled profile for those separate requirements.
"""
import argparse
import json
from pathlib import Path


def fields(line):
    result = {}
    for item in line.split(']', 1)[1].split():
        key, separator, value = item.partition('=')
        if not separator or key in result:
            raise ValueError('Malformed or duplicate construction field')
        result[key] = value
    return result


def load_constructions(path):
    records, current = [], None

    def finish():
        if current is None:
            return
        missing = []
        for n in range(current['nodes']):
            cell = current['cells'].get(n)
            if cell is None or cell.get('unavailable') or 'bytes' not in cell:
                missing.append(n)
        current['missing_source_nodes'] = missing
        current['source_complete'] = bool(current['nodes'] and not missing)
        records.append(current)

    with Path(path).open() as stream:
        for line in stream:
            if line.startswith('[x86-cfg-construct]'):
                finish()
                f = fields(line)
                current = dict(entry=int(f['entry'], 16), nodes=int(f['nodes']),
                    blocks=int(f['blocks']), mode=int(f['mode'], 16) if 'mode' in f else None,
                    reason=f['reason'], cells={}, edges=[], page_mappings={},
                    source_pages=int(f['source_pages']) if 'source_pages' in f else None,
                    instruction_limit=int(f['instruction_limit']) if 'instruction_limit' in f else None,
                    cycle_limit=int(f['cycle_limit']) if 'cycle_limit' in f else None)
                if not 0 <= current['nodes'] <= 4096 or not 0 <= current['blocks'] <= 64:
                    raise ValueError('Construction exceeds decoder limits')
            elif line.startswith(('[x86-cfg-native]', '[x86-cfg-describe]')):
                finish()
                current = None
            elif current is not None and line.startswith('[x86-cfg-cell]'):
                f = fields(line)
                n, pc, bb = int(f['n']), int(f['pc'], 16), int(f['bb'])
                if not 0 <= n < current['nodes'] or n in current['cells']:
                    raise ValueError('Invalid or duplicate construction cell index')
                unavailable = f.get('unavailable') == '1'
                if not 0 <= pc < 1 << 32 or not 0 <= bb < (1 << 32 if unavailable else current['blocks']):
                    raise ValueError('Invalid construction cell PC/block')
                cell = dict(pc=pc, bb=bb, unavailable=unavailable)
                if not cell['unavailable']:
                    cell['length'] = int(f['len'])
                    if not 1 <= cell['length'] <= 15 or pc + cell['length'] > 1 << 32:
                        raise ValueError('Invalid construction instruction length')
                current['cells'][n] = cell
            elif current is not None and line.startswith('[x86-cfg-source]'):
                f = fields(line)
                n, pc = int(f['n']), int(f['pc'], 16)
                cell = current['cells'].get(n)
                if cell is None or cell['unavailable'] or cell['pc'] != pc or 'bytes' in cell:
                    raise ValueError('Source does not identify one available construction cell')
                raw = f['bytes']
                if len(raw) != 2 * cell['length'] or any(c not in '0123456789abcdefABCDEF' for c in raw):
                    raise ValueError('Source byte length/encoding disagrees with decoded cell')
                physical = [int(value, 16) for value in f['physical'].split(',')]
                if len(physical) != cell['length']:
                    raise ValueError('Physical source length disagrees with decoded cell')
                for offset, address in enumerate(physical):
                    linear = pc + offset
                    if not 0 <= address < 1 << 32 or (address & 4095) != (linear & 4095):
                        raise ValueError('Physical source offset disagrees with linear address')
                    page, mapped = linear >> 12, address >> 12
                    if current['page_mappings'].setdefault(page, mapped) != mapped:
                        raise ValueError('Conflicting immutable source page mappings')
                cell.update(bytes=raw.lower(), physical=physical)
            elif current is not None and line.startswith('[x86-cfg-edge]'):
                f = fields(line)
                current['edges'].append(dict(bb=int(f['bb']), pc=int(f['pc'], 16),
                    target=int(f['target']), stop=int(f['stop']), checkpoint=bool(int(f['check']))))
            # Ignore unrelated compiler/MIR/code lines before parsing fields. Some
            # are megabytes long; an unanchored key/value regex can be quadratic.
    finish()
    return records


def match_bodies(records, selection):
    indexed = []
    for sequence, record in enumerate(records):
        if not record['source_complete'] or record['mode'] is None:
            continue
        source = {}
        for cell in record['cells'].values():
            if cell['pc'] in source:
                raise ValueError('Duplicate instruction PC in construction snapshot')
            source[cell['pc']] = cell['bytes']
        indexed.append((sequence, record, source))
    results = []
    for target in selection['selected']:
        wanted = {int(pc, 16): data.lower() for pc, data in target['instructions'].items()}
        matches = []
        for sequence, record, source in indexed:
            if record['mode'] != target['mode'] or not wanted or not all(source.get(pc) == data for pc, data in wanted.items()):
                continue
            match = dict(construction=sequence, entry=f"{record['entry']:08x}",
                nodes=record['nodes'], blocks=record['blocks'], reason=record['reason'])
            for key in ('source_pages', 'instruction_limit', 'cycle_limit'):
                if record[key] is not None:
                    match[key] = record[key]
            matches.append(match)
        results.append(dict(guest_eip=target['guest_eip'], mode=target['mode'],
            frozen_source_hash=target.get('code_hash'), source_matches=matches))
    return dict(basis=__doc__, constructions=len(records),
        complete_source_snapshots=sum(r['source_complete'] for r in records),
        snapshots_with_mode=sum(r['mode'] is not None for r in records),
        native_membership_proven=False, selected=results)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('selection', type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    result = match_bodies(load_constructions(args.log), json.loads(args.selection.read_text()))
    args.output.write_text(json.dumps(result, indent=2) + '\n')


if __name__ == '__main__':
    main()
