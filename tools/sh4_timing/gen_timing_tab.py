#!/usr/bin/env python3
# Generates emusyne-lib/src/component/cpu/sh4/sh4_timing_tab.h: per-opcode pipeline-timing
# attributes DERIVED from the SH-4 Software Manual (Renesas REJ09B0318-0600, Section 8):
#   - Table 8.1: instruction groups (MT/EX/BR/LS/FE/CO)
#   - Table 8.2: parallel-executability (dual-issue pairing; MT+MT pairs, other same-group
#     pairs do not, CO never pairs) -- encoded in the runtime model, not this table
#   - Table 8.3: issue rate per instruction (manual_table83.txt = verbatim pdftotext extract)
#
# Slice handling mirrors the decode table build (interpreter/decode.cpp):
# OE rows fill slice 0 (SZ=0,PR=0), slices 1-3 copy from 0, OEo rows override slice
# (sz<<1)|pr. This is how the manual's double-precision rows (e.g. FCMP/EQ DRm,DRn = CO,
# issue 2 -- which flycast's slice-agnostic table misses) land only in the PR=1 slice.
#
# is_mem marks instructions that occupy the memory-access pipe for the empirical
# memory-pressure surcharge: data-accessing '@' forms plus PREF/LDTLB, minus MOVA (address
# calc), OCBI/OCBP/OCBWB (cache management), and JMP/JSR (register-indirect jumps, no data
# access). The PREF/LDTLB inclusion matches the calibration of the surcharge constants.
#
# Every OE/OEo row must join Table 8.3, appear in EXTRA, or be explicitly listed
# in DEFERRED_ROWS. Deferred rows preserve the checked-in runtime fallback; their
# timing needs a separate semantic decision, not an accidental generator repair.
# Any other missing row is a hard error. --strict also rejects deferred rows.
#
# usage: python3 gen_timing_tab.py

import argparse, io, re, sys, os
from pathlib import Path

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, '..', '..'))
OPCODES_CPP = os.path.join(REPO, 'emusyne-lib/src/component/cpu/sh4/interpreter/decode.cpp')
MANUAL = os.path.join(HERE, 'manual_table83.txt')
OUT = os.path.join(REPO, 'emusyne-lib/src/component/cpu/sh4/sh4_timing_tab.h')

GROUPS = {'MT': 0, 'EX': 1, 'BR': 2, 'LS': 3, 'FE': 4, 'CO': 5}

# forms the manual spells differently from our decode table; ours -> manual
ALIASES = {
    'braf rm': 'braf rn',             # manual names the register field n
    'bsrf rm': 'bsrf rn',
    'jmp @rm': 'jmp @rn',
    'jsr @rm': 'jsr @rn',
    'fmov xdm,@-rn': 'fmov xdm,@-rm', # manual row 229 typo: operand is really @-Rn
}

# undocumented SH7091 instructions absent from Table 8.3: group/issue by analogy with their
# FE-pipe family (FSQRT/FIPR), cross-checked against flycast's table (FE, issue 1)
EXTRA = {
    'fsrra': ('FE', 1, 0),
    'fsca':  ('FE', 1, 0),
}

# Exact decoder rows added after the timing table was generated. Leave them out
# of the emitted table, matching its existing CO/1/non-memory default. Assigning
# nop0 the NOP/MT group, or marking SGR as a memory operation, changes scheduling.
# This list is an explicit outstanding timing-model gap, NOT hardware timing data.
DEFERRED_ROWS = {
    ('OE', '0000000000000000', 'nop0', 0),
    ('OE', '0100mmmm00110110', 'lds.l @Rm+,SGR', 0),
}

MEM_EXCLUDE = {'mova', 'ocbi', 'ocbp', 'ocbwb', 'jmp', 'jsr'}  # '@' but no data access
MEM_INCLUDE = {'ldtlb', 'pref'}  # no/ignored '@' but occupies the memory pipe (calibration-faithful)


def norm(form):
    s = form.strip().lower()
    s = re.sub(r'\s+', ' ', s)
    s = s.replace(' ,', ',').replace(', ', ',')
    # manual writes "FMOV @Rm,DRn" for double forms; our decode says "fmov.d @Rm,DRn"
    s = re.sub(r'^fmov\.[sd] ', 'fmov ', s)
    s = s.replace('rp_bank', 'rn_bank').replace('rm_bank', 'rn_bank')
    s = re.sub(r'disp\d*', 'disp', s)
    return s


def parse_manual():
    rows = {}
    line_re = re.compile(
        r'^\s*(?:[A-Za-z-]+[A-Za-z ()-]*?)?\s*(\d{1,3})\s+'
        r'([A-Z][A-Z0-9./]*)\s+'
        r'([A-Za-z0-9#@,()+\-_.ó]+)?\s+'
        r'(MT|EX|BR|LS|FE|CO)\s+(\d+)\s')
    for line in Path(MANUAL).read_text(encoding='utf-8').splitlines():
        m = line_re.search(line)
        if not m:
            m2 = re.search(r'^\s*(?:[A-Za-z-]+[A-Za-z ()-]*?)?\s*(\d{1,3})\s+([A-Z][A-Z0-9./]*)\s+(MT|EX|BR|LS|FE|CO)\s+(\d+)\s', line)
            if m2:
                rows[norm(m2.group(2))] = (m2.group(3), int(m2.group(4)))
            continue
        num, mnem, ops, grp, issue = m.groups()
        form = mnem if ops is None else f'{mnem} {ops}'
        rows[norm(form)] = (grp, int(issue))
    return rows


def parse_ours():
    """Sequential decode-table rows: [('OE', pattern, form)] / [('OEo', pattern, form, szpr)]"""
    out = []
    for line in Path(OPCODES_CPP).read_text(encoding='utf-8').splitlines():
        m = re.search(r'\bOE\("([01nmdi]{16})",\s*&core::\w+,\s*"([^"]+)"', line)
        if m:
            out.append(('OE', m.group(1), m.group(2), 0))
            continue
        m = re.search(r'\bOEo\("([01nmdi]{16})",\s*&core::\w+,\s*"([^"]+)",\s*(\d)\s*,\s*(\d)\s*\)', line)
        if m:
            out.append(('OEo', m.group(1), m.group(2), (int(m.group(3)) << 1) | int(m.group(4))))
    return out


def attrs_for(form):
    key = ALIASES.get(norm(form), norm(form))
    if key in EXTRA:
        grp, issue, ismem = EXTRA[key]
        return GROUPS[grp], issue, ismem
    manual = attrs_for.manual
    if key not in manual:
        return None
    grp, issue = manual[key]
    base = key.split(' ')[0]
    ismem = 1 if ((('@' in key) and base not in MEM_EXCLUDE) or base in MEM_INCLUDE) else 0
    return GROUPS[grp], issue, ismem


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--check', action='store_true', help='compare generated bytes without writing')
    parser.add_argument('--strict', action='store_true', help='fail on explicitly deferred timing rows too')
    args = parser.parse_args()
    attrs_for.manual = parse_manual()
    ours = parse_ours()
    print(f'manual rows: {len(attrs_for.manual)}   our decode rows: {len(ours)}')

    deferred = [row for row in ours if row in DEFERRED_ROWS]
    for kind, p, form, sl in deferred:
        print(f'DEFERRED timing: {p} "{form}"; preserving existing table fallback')
    if args.strict and deferred:
        return 1
    ours = [row for row in ours if row not in DEFERRED_ROWS]
    missing = [(p, f) for kind, p, f, s in ours if attrs_for(f) is None]
    if missing:
        print('UNMATCHED decode rows (fix ALIASES or EXTRA):')
        for p, f in missing:
            print(f'  {p}  "{f}"')
        sys.exit(1)

    base = [(p, f, *attrs_for(f)) for kind, p, f, s in ours if kind == 'OE']
    ovr = [(s, p, f, *attrs_for(f)) for kind, p, f, s in ours if kind == 'OEo']

    with io.StringIO() as f:
        f.write('// GENERATED by tools/sh4_timing/gen_timing_tab.py -- DO NOT EDIT.\n')
        f.write('// SH4 pipeline-timing attributes per instruction form, derived from the SH-4\n')
        f.write('// Software Manual (Renesas REJ09B0318-0600) Tables 8.1/8.3; see the generator\n')
        f.write('// header for the full provenance notes. Patterns are the decode-table bit-strings.\n')
        f.write('// Build order mirrors the decode build: base rows fill slice 0, slices 1-3 copy\n')
        f.write('// slice 0, override rows patch slice (SZ<<1)|PR (double-precision group changes).\n')
        f.write('// group: 0=MT 1=EX 2=BR 3=LS 4=FE 5=CO; issue: Table 8.3 issue rate; is_mem: see generator.\n')
        f.write('#pragma once\n\nnamespace SH4 {\n\n')
        f.write('struct sh4_timing_row { const char *pattern; unsigned char group, issue, is_mem; };\n')
        f.write('struct sh4_timing_ovr { unsigned char szpr; sh4_timing_row row; };\n\n')
        f.write(f'static const sh4_timing_row sh4_timing_rows[{len(base)}] = {{\n')
        for p, form, grp, issue, ismem in base:
            f.write(f'    {{ "{p}", {grp}, {issue}, {ismem} }}, // {form}\n')
        f.write('};\n\n')
        f.write(f'static const sh4_timing_ovr sh4_timing_ovrs[{len(ovr)}] = {{\n')
        for s, p, form, grp, issue, ismem in ovr:
            f.write(f'    {{ {s}, {{ "{p}", {grp}, {issue}, {ismem} }} }}, // {form}\n')
        f.write('};\n\n} // namespace SH4\n')
        generated = f.getvalue()
    if args.check:
        with open(OUT, encoding='utf-8') as current:
            matches = current.read() == generated
        print('PASS: checked-in timing table matches' if matches else 'FAIL: checked-in timing table differs')
        return 0 if matches else 1
    with open(OUT, 'w', encoding='utf-8') as f:
        f.write(generated)
    print(f'wrote {OUT}: {len(base)} base rows + {len(ovr)} slice overrides')


if __name__ == '__main__':
    sys.exit(main())
