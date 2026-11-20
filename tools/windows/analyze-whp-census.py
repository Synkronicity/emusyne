"""Reconcile gameplay direct/MIR/CI block entries and direct-emitter rejection counts."""
import argparse
import json
from pathlib import Path
import re


def analyze(path, expected_frames=3650):
    text = path.read_text(encoding='utf-8', errors='replace')
    coverage = list(re.finditer(
        r'^\[x86-para-coverage\] interval=gameplay direct-entries=(\d+) mir-entries=(\d+)$',
        text, re.MULTILINE))
    if len(coverage) != 1:
        raise ValueError('expected one gameplay-scoped direct/MIR census')
    match = coverage[0]
    before, after = text[:match.start()], text[match.end():]
    # Ignore teardown of unused CPU variants after the measured CPU's report.
    after = re.split(r'^\[x86-para(?:-coverage)?\]', after, maxsplit=1, flags=re.MULTILINE)[0]
    summaries = list(re.finditer(r'per-frame samples: (\d+)', before))
    if not summaries or int(summaries[-1][1]) != expected_frames:
        raise ValueError('missing or wrong gameplay frame count')
    section = before[summaries[-1].end():]
    totals = {name: int(value) for name, value in re.findall(
        r'per-frame ([\w-]+)\s+total=(\d+)', section)}
    required = ('native-block-entries', 'CI-block-entries', 'native-instructions',
                'CI-instructions', 'compiled-C-calls', 'generic-fallback')
    if any(name not in totals for name in required):
        raise ValueError('missing per-frame execution totals')
    direct, mir = map(int, match.groups())
    if direct + mir != totals['native-block-entries']:
        raise ValueError('direct plus MIR does not match native block entries')
    reasons = [dict(reason=name, compiles=int(compiles), entries=int(entries))
               for name, compiles, entries in re.findall(
                   r'\[x86-para-fallback\] reason=([\w-]+) compiles=(\d+) entries=(\d+)', after)]
    opcodes = [dict(opcode=opcode, compiles=int(compiles), entries=int(entries))
               for opcode, compiles, entries in re.findall(
                   r'\[x86-para-fallback\] opcode=([0-9a-f]+) compiles=(\d+) entries=(\d+)', after)]
    for name, rows in (('reason', reasons), ('opcode', opcodes)):
        if len({row[name] for row in rows}) != len(rows) or sum(row['entries'] for row in rows) != mir:
            raise ValueError(f'{name} rejection counts do not reconcile to MIR entries')
        rows.sort(key=lambda row: row['entries'], reverse=True)
    ci = totals['CI-block-entries']
    all_entries = direct + mir + ci
    if not all_entries:
        raise ValueError('no measured block executions')
    return dict(frames=expected_frames, total_block_entries=all_entries,
                backends=[dict(backend=name, entries=count, percent=100 * count / all_entries)
                          for name, count in (('direct', direct), ('MIR', mir), ('CI', ci))],
                per_frame_totals=totals, mir_reasons=reasons, mir_reject_opcodes=opcodes,
                notes=[
                    'Counts are dynamic block entries, not unique blocks or elapsed-time shares.',
                    'Reported instruction totals are nominal decoded cells; partial exits may retire fewer.',
                    'Rejection opcode identifies the first failed emitter form; the entire MIR block is counted.',
                    'Compiled-C calls exclude other internal helpers and WHP host services.'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('log', type=Path)
    parser.add_argument('--frames', type=int, default=3650)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    try:
        result = analyze(args.log, args.frames)
    except (OSError, ValueError) as error:
        parser.exit(2, f'Invalid census evidence: {error}\n')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({key: result[key] for key in ('frames', 'backends', 'mir_reasons')}, indent=2))


if __name__ == '__main__':
    main()
