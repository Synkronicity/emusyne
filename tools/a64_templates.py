#!/usr/bin/env python3
"""Assemble copied-tier AArch64 template fragments into a checked-in C++ table.

A source file holds fragments written as ordinary AArch64 assembly:

    // @fragment name
    ands  w10, w9, #0xfffc
    b.eq  Lslow
    ldr   w13, [x19, #0]      // @uimm P_GDTR_BASE 2
    ...
    // @end

Markers in an instruction's trailing comment describe construction-time patches and
exact-PC recovery sites; the assembler supplies every encoding, including internal branch
displacements, so no instruction word is written by hand:

    @rd P [init]  @rn P [init]  @rm P [init]   patched register field (P_ id or P_x+n)
    @uimm P scale                              patched unsigned 12-bit immediate
    @imm16 P                                   patched MOVZ/MOVK 16-bit immediate
    @service                                   a BL to the owner's shared service thunk
    @const64 P                                 first of four MOVZ/MOVK words (dest reg taken)
    @terminal                                  the fragment's BR to the driver return token
    @load N base=xR [mut=Label]                raw access the fault map recovers
    @store N base=xR value=wR [value2=xR] [mut=Label]   (value2: a 16-byte STP's high half)

`// @snippet name` ... `// @end` defines shared source text that `// @include name` pastes
into a fragment (or another snippet) before its conditionals are evaluated.
`// @include name labels=S` appends S to every label the pasted text defines, so one
fragment can paste a snippet that holds labels more than once.

`// @fragment name variants=a|b,c|d` expands one source into the cartesian product of its
tag axes (name_a_c, name_a_d, ...). A trailing `@if t1|t2` / `@ifnot t` keeps one line only
in matching variants; a line holding only `// @if tags` or `// @ifnot tags` opens a block
closed by `// @endif`.

A fragment whose conditionals name `warm` also yields a twin, name_warm, built with that tag
set; one naming `hot` also yields name_hot, built with both `warm` and `hot`. A twin drops only
checks a cell already proved earlier in the same run (the copied SSE guard and rounding check);
the base fragment's `warm` and `hot` fields name them. Each twin is checked over its control flow:
no register or flag a dropped line wrote may be read before the twin writes it, and dropped lines
hold no label and no recovery, service or terminal marker.

`// @outline` ... `// @endoutline` moves the lines between them to the end of the fragment's
outlined section (opening one with `// @cold` if the fragment has none), so a snippet pasted
into the inline section can keep its rare path out of line.

Fragments are position independent: branches stay inside the fragment, and a branch to a
label on the fragment's end falls through into whatever the caller splices next. The
generated file is included inside the template library constructor and defines one
`a64_fragment` per variant.
"""
import argparse
import itertools
import re
import subprocess
import sys
import tempfile
from pathlib import Path

INSN = re.compile(r'^\s*([A-Za-z][\w.]*)\b')
LABEL = re.compile(r'^\s*([A-Za-z_][\w]*):')


def expand_snippets(text):
    """Return [(line_number, line)] with `// @snippet name` ... `// @end` blocks removed and
    every `// @include name` replaced by that snippet's lines (conditionals included)."""
    snippets, body, current, name = {}, [], None, None
    for number, line in enumerate(text.splitlines(), 1):
        mark = re.match(r'^\s*//\s*@snippet\s+(\w+)\s*$', line)
        if mark:
            if current is not None:
                sys.exit(f'line {number}: nested snippet')
            name, current = mark.group(1), []
            continue
        if current is not None:
            if re.match(r'^\s*//\s*@end\b', line):
                snippets[name], current = current, None
            else:
                current.append((number, line))
            continue
        body.append((number, line))
    if current is not None:
        sys.exit(f'snippet {name} has no @end')
    def expand(lines, depth=0):
        if depth > 8:
            sys.exit('snippet includes nest too deeply')
        out = []
        for number, line in lines:
            include = re.match(r'^\s*//\s*@include\s+(\w+)(?:\s+labels=(\w+))?\s*$', line)
            if include:
                if include.group(1) not in snippets:
                    sys.exit(f'line {number}: unknown snippet {include.group(1)}')
                pasted = expand(snippets[include.group(1)], depth + 1)
                if include.group(2):
                    defined = {m.group(1) for _, l in pasted if (m := LABEL.match(l))}
                    if defined:
                        rename = re.compile(r'\b(' + '|'.join(sorted(defined)) + r')\b')
                        pasted = [(n, rename.sub(lambda m: m.group(1) + include.group(2), l))
                                  for n, l in pasted]
                out += pasted
            else:
                out.append((number, line))
        return out
    return expand(body)


def outline(name, lines):
    """Move each `// @outline` ... `// @endoutline` block to the end of the outlined section."""
    inline, outlined, inside = [], [], False
    for n, l in lines:
        if re.match(r'^\s*//\s*@outline\s*$', l):
            if inside:
                sys.exit(f'line {n}: nested @outline')
            inside = True
        elif re.match(r'^\s*//\s*@endoutline\s*$', l):
            if not inside:
                sys.exit(f'line {n}: @endoutline without @outline')
            inside = False
        else:
            (outlined if inside else inline).append((n, l))
    if inside:
        sys.exit(f'fragment {name}: unterminated @outline block')
    if outlined and not any(re.match(r'^\s*//\s*@cold\s*$', l) for _, l in inline):
        inline.append((outlined[0][0], '// @cold'))
    return inline + outlined


TWINS = (('warm', ('warm',)), ('hot', ('warm', 'hot')))


def select(name, current, tags):
    """The lines of `current` kept in the variant carrying `tags`: [(index, line_no, line)]."""
    kept, active = [], [True]
    for index, (n, l) in enumerate(current):
        block = re.match(r'^\s*//\s*@(if|ifnot)\s+([\w|]+)\s*$', l)
        if block:
            hit = bool(set(block.group(2).split('|')) & set(tags))
            active.append(active[-1] and hit != (block.group(1) == 'ifnot'))
            continue
        if re.match(r'^\s*//\s*@endif\s*$', l):
            if len(active) == 1:
                sys.exit(f'line {n}: @endif without @if')
            active.pop()
            continue
        if not active[-1]:
            continue
        cond = re.search(r'@if(not)?\s+([\w|]+)', l)
        if cond:
            hit = bool(set(cond.group(2).split('|')) & set(tags))
            if hit == bool(cond.group(1)):
                continue
            l = l[:cond.start()] + l[cond.end():]
        kept.append((index, n, l))
    if len(active) != 1:
        sys.exit(f'fragment {name}: unterminated @if block')
    return kept


def mentioned_tags(current):
    tags = set()
    for _, l in current:
        for cond in re.finditer(r'@if(?:not)?\s+([\w|]+)', l):
            tags |= set(cond.group(1).split('|'))
    return tags


def twin_lines(name, base, twin):
    """The twin's lines with a `// @inject regs` line where each run of dropped lines was: the
    registers and flags those lines wrote, for check_twin_liveness."""
    kept = {index for index, _, _ in twin}
    last = max(i for i, (index, _, _) in enumerate(base) if index not in kept)
    for index, n, l in base[:last]:
        code = l.partition('//')[0]
        match = BRANCH.match(code.strip())
        if LABEL.match(code) or (match and match.group(2) != 'Lexact'):
            sys.exit(f'fragment {name} line {n}: a check a twin drops is not on the straight '
                     'path (a label, or a branch other than to Lexact, comes before it)')
    out, dropped = [], set()
    for index, n, l in base:
        if index in kept:
            if dropped:
                out.append((n, '// @inject ' + ' '.join(sorted(map(str, dropped)))))
                dropped = set()
            out.append((n, l))
            continue
        code, _, comment = l.partition('//')
        if LABEL.match(code) or re.search(r'@(load|store|service|terminal)\b', comment):
            sys.exit(f'fragment {name} line {n}: a twin drops a label or a marked line')
        if code.strip():
            dropped |= gpr_uses(code.strip())[0]
    if dropped:
        out.append((base[-1][1], '// @inject ' + ' '.join(sorted(map(str, dropped)))))
    return out


def split_fragments(text):
    """Yield (variant_name, lines, twins). `variants=a|b,c|d` makes the cartesian product; lines
    with `@if t1|t2` keep only in variants carrying a listed tag, `@ifnot t` the reverse. A
    variant's twins (TWINS) come just before it; twins maps each twin's kind to its name."""
    fragments, current, name, groups = [], None, None, []
    for number, line in expand_snippets(text):
        mark = re.match(r'^\s*//\s*@fragment\s+(\w+)(?:\s+variants=(\S+))?', line)
        if mark:
            if current is not None:
                sys.exit(f'line {number}: nested fragment')
            name, current = mark.group(1), []
            groups = [g.split('|') for g in mark.group(2).split(',')] if mark.group(2) else []
            if {kind for kind, _ in TWINS} & {t for g in groups for t in g}:
                sys.exit(f'line {number}: a variant tag names a twin')
            continue
        if re.match(r'^\s*//\s*@end\b', line):
            if current is None:
                sys.exit(f'line {number}: @end outside a fragment')
            mentioned = mentioned_tags(current)
            for tags in itertools.product(*groups) if groups else [()]:
                variant = '_'.join((name,) + tuple(tags))
                base = select(variant, current, tags)
                # A twin exists where it drops lines the one before it keeps: a variant whose
                # base holds no rounding check has no hot twin (which would claim one).
                twins, previous = {}, base
                for kind, extra in TWINS:
                    if kind not in mentioned:
                        continue
                    twin = select(variant, current, tags + extra)
                    if len(twin) == len(previous):
                        continue
                    if kind == 'hot' and 'warm' not in twins:
                        sys.exit(f'fragment {variant}: a hot twin without a warm one')
                    twins[kind], previous = f'{variant}_{kind}', twin
                    fragments.append((twins[kind], outline(variant, twin_lines(variant, base, twin)),
                                      {}))
                fragments.append((variant, outline(variant, [(n, l) for _, n, l in base]), twins))
            current = None
            continue
        if current is not None:
            current.append((number, line))
    if current is not None:
        sys.exit(f'fragment {name} has no @end')
    return fragments


BRANCH = re.compile(r'^(b(?:\.\w+)?|cbn?z|tbn?z)\s+(?:.*,\s*)?(\w+)\s*$')


def parse_lines(lines):
    """Return (asm_lines, [(offset, markers, line_no, insn_text)], labels, byte_size, cold).

    A `// @cold` line moves the rest of the fragment to its outlined section; `cold` is that
    byte offset (None without one). labels maps name -> (offset, section is cold)."""
    asm, entries, labels, offset, cold = [], [], {}, 0, None
    for number, line in lines:
        if re.match(r'^\s*//\s*@cold\s*$', line):
            if cold is not None:
                sys.exit(f'line {number}: second @cold')
            cold = offset
            continue
        code, _, comment = line.partition('//')
        asm.append(code)
        label = LABEL.match(code)
        if label:
            labels[label.group(1)] = (offset, cold is not None)
            code = code[label.end():]
        insn = code.strip()
        if not insn or insn.startswith('.'):
            continue
        markers = re.findall(r'@(\w+)([^@]*)', comment)
        entries.append((offset, [(k, v.split()) for k, v in markers], number, insn))
        offset += 4
    return asm, entries, labels, offset, cold


def cross_links(entries, labels, cold):
    """Branches between the inline and outlined sections: (source, target, target is cold).
    A label on the boundary belongs to the section it is written in."""
    links = []
    if cold is None:
        return links
    for offset, _, number, insn in entries:
        match = BRANCH.match(insn)
        if not match or match.group(2) not in labels:
            continue
        target, target_cold = labels[match.group(2)]
        if (offset >= cold) != target_cold:
            links.append((offset, target, target_cold))
    return links


def assemble(asm_lines, expected_bytes, name):
    with tempfile.TemporaryDirectory() as tmp:
        source = Path(tmp, 'f.s')
        source.write_text('.text\n.p2align 2\n' + '\n'.join(asm_lines) + '\n')
        obj = Path(tmp, 'f.o')
        subprocess.run(['clang', '-c', '-target', 'arm64-apple-macos', str(source), '-o', str(obj)],
                       check=True)
        dump = subprocess.run(['otool', '-t', str(obj)], check=True, capture_output=True,
                              text=True).stdout
    words = []
    for line in dump.splitlines()[2:]:
        parts = line.split()
        words += [int(w, 16) for w in parts[1:]]
    if len(words) * 4 != expected_bytes:
        sys.exit(f'{name}: assembled {len(words) * 4} bytes, counted {expected_bytes} '
                 '(pseudo-instruction expanded?)')
    return words


def register_number(text):
    match = re.match(r'[wx](\d+)$', text)
    if not match:
        sys.exit(f'bad register {text}')
    return int(match.group(1))


def param(text):
    base, _, add = text.partition('+')
    return f'baseline_template_library::{base}' + (f' + {add}' if add else '')


def emit(name, words, entries, labels, cold, twins):
    patches, recovery = [], []
    label_offsets = {k: v[0] for k, v in labels.items()}
    for offset, markers, number, insn in entries:
        for kind, args in markers:
            where = f'fragment {name} line {number}'
            if kind in ('rd', 'rn', 'rm'):
                init = int(args[1]) if len(args) > 1 else 0
                patches.append(f'{{native_ci::patch_kind::a64_{kind}, {offset}, {param(args[0])}, '
                               f'{init}, 0, 0}}')
            elif kind == 'imm16':
                patches.append(f'{{native_ci::patch_kind::a64_imm16, {offset}, {param(args[0])}, '
                               f'0, 0, 0}}')
            elif kind == 'service':
                patches.append(f'{{native_ci::patch_kind::service_link, {offset}, '
                               f'native_ci::no_parameter, 0, 0, 0}}')
            elif kind == 'uimm':
                patches.append(f'{{native_ci::patch_kind::a64_uimm12, {offset}, {param(args[0])}, '
                               f'0, 0, {int(args[1])}}}')
            elif kind == 'const64':
                reg = register_number(insn.split()[1].rstrip(','))
                patches.append(f'{{native_ci::patch_kind::constant64, {offset}, {param(args[0])}, '
                               f'0, {reg}, 0}}')
            elif kind == 'terminal':
                reg = register_number(insn.split()[1])
                patches.append(f'{{native_ci::patch_kind::terminal, {offset}, '
                               f'native_ci::no_parameter, 0, {reg}, 0}}')
            elif kind in ('load', 'store'):
                fields = dict(a.split('=', 1) for a in args[1:])
                mutation = label_offsets[fields['mut']] if 'mut' in fields else offset
                value = register_number(fields['value']) if 'value' in fields else None
                value2 = register_number(fields['value2']) if 'value2' in fields else None
                recovery.append(
                    f'{{{offset}, {mutation}, {int(args[0])}, native_ci::fault_access::{kind}, '
                    f'{{.base = {{{register_number(fields["base"])}}}'
                    + (f', .value_register = {{{value}}}' if value is not None else '')
                    + (f', .value_register2 = {{{value2}}}' if value2 is not None else '')
                    + '}}')
            else:
                sys.exit(f'{where}: unknown marker @{kind}')
            if kind in ('load', 'store', 'terminal') and cold is not None and offset >= cold:
                sys.exit(f'{where}: @{kind} is not allowed in the outlined section')
    lines = [f'    static const std::array<u32, {len(words)}> {name}_words{{{{']
    for n in range(0, len(words), 6):
        lines.append('        ' + ', '.join(f'0x{w:08x}u' for w in words[n:n + 6]) + ',')
    lines.append('    }};')
    lines.append(f'    static const std::array<native_ci::patch, {len(patches)}> {name}_patches{{{{')
    lines += [f'        native_ci::patch{p},' for p in patches]
    lines.append('    }};')
    if recovery:
        lines.append(f'    static const std::array<native_ci::recovery_site, {len(recovery)}> '
                     f'{name}_recovery{{{{')
        lines += [f'        native_ci::recovery_site{r},' for r in recovery]
        lines.append('    }};')
    else:
        lines.append(f'    static const std::array<native_ci::recovery_site, 0> {name}_recovery{{}};')
    links = cross_links(entries, labels, cold)
    if links:
        lines.append(f'    static const std::array<a64_cross_link, {len(links)}> '
                     f'{name}_links{{{{')
        lines += [f'        a64_cross_link{{{a}, {b}, {str(c).lower()}}},'
                  for a, b, c in links]
        lines.append('    }};')
    else:
        lines.append(f'    static const std::array<a64_cross_link, 0> {name}_links{{}};')
    split = len(words) * 4 if cold is None else cold
    twin_fields = ''.join(f', &{twins[kind]}' if kind in twins else ', nullptr'
                          for kind, _ in TWINS) if twins else ''
    lines.append(f'    static const a64_fragment {name}{{{name}_words, {name}_patches, '
                 f'{name}_recovery, {split}, {name}_links{twin_fields}}};')
    return '\n'.join(lines)


VREG = re.compile(r'\b[bhsdqv](\d+)\b')
STORE_FIRST = ('str', 'stp', 'stur', 'fcmp', 'fcmpe', 'fccmp', 'fccmpe')


def vector_uses(insn):
    """(written, read) vector register numbers of one instruction, by operand position: the
    first operand is written unless the mnemonic reads it (stores, compares); a lane insert
    (`mov v1.d[1], x11`) also reads its destination."""
    mnemonic, _, rest = insn.partition(' ')
    operands = [o.strip() for o in re.split(r',(?![^\[{]*[\]}])', rest) if o.strip()]
    written, read = set(), set()
    for n, operand in enumerate(operands):
        regs = {int(r) for r in VREG.findall(operand)}
        if n == 0 and mnemonic not in STORE_FIRST:
            written |= regs
            if re.search(r'\.[bhsd]\[\d+\]', operand):
                read |= regs
        else:
            read |= regs
    return written, read


def check_vector_liveness(name, entries):
    """A checked cell calls C (baseline_checked_access) right before each guest access, which
    keeps only x0-x30: no vector register may carry a value across one. Textual order stands in
    for control flow (fragments are forward code), so this is conservative."""
    uses = [vector_uses(insn) for _, _, _, insn in entries]
    for site, (_, markers, number, _) in enumerate(entries):
        if not any(kind in ('load', 'store') for kind, _ in markers):
            continue
        defined = set()
        for written, _ in uses[:site]:
            defined |= written
        live = set(defined)
        for later in range(site + 1, len(uses)):
            written, read = uses[later]
            if read & live:
                sys.exit(f'fragment {name} line {number}: v{min(read & live)} is live across '
                         f'this guest access (read at line {entries[later][2]})')
            live -= written


GPR = re.compile(r'\b[xw](\d+)\b')
NO_DEST = {'str', 'strb', 'strh', 'stp', 'stnp', 'stur', 'sturb', 'sturh', 'stlr', 'stlrb',
           'stlrh', 'cmp', 'cmn', 'tst', 'ccmp', 'ccmn', 'cbz', 'cbnz', 'tbz', 'tbnz', 'b', 'br',
           'blr', 'bl', 'ret', 'msr', 'fcmp', 'fcmpe', 'fccmp', 'fccmpe', 'prfm', 'dmb', 'dsb',
           'isb', 'nop'}
PAIR_LOADS = {'ldp', 'ldnp', 'ldpsw', 'ldxp', 'ldaxp'}
READ_DEST = {'movk', 'bfi', 'bfxil', 'bfm'}
SETS_FLAGS = {'cmp', 'cmn', 'tst', 'ccmp', 'ccmn', 'adds', 'subs', 'ands', 'bics', 'adcs', 'sbcs',
              'negs', 'ngcs', 'fcmp', 'fcmpe', 'fccmp', 'fccmpe'}
READS_FLAGS = {'csel', 'csinc', 'csinv', 'csneg', 'cset', 'csetm', 'cinc', 'cinv', 'cneg', 'adc',
               'adcs', 'sbc', 'sbcs', 'ngc', 'ngcs', 'ccmp', 'ccmn', 'fccmp', 'fccmpe', 'fcsel'}


def gpr_uses(insn):
    """(written, read) of one instruction: x/w register numbers and 'nzcv'. The first operand
    is written unless the mnemonic only reads it (READ_DEST both); a pair load writes two, a
    writeback address writes its base. A BL to the shared service thunk reads w10 and w16."""
    mnemonic, _, rest = insn.partition(' ')
    operands = [o.strip() for o in re.split(r',(?![^\[{]*[\]}])', rest) if o.strip()]
    written, read = set(), set()
    dests = 0 if mnemonic in NO_DEST else 2 if mnemonic in PAIR_LOADS else 1
    for n, operand in enumerate(operands):
        regs = {int(r) for r in GPR.findall(operand)}
        if n < dests and not operand.startswith('['):
            written |= regs
            if mnemonic in READ_DEST:
                read |= regs
        else:
            read |= regs
            if operand.startswith('[') and (operand.endswith('!') or n + 1 < len(operands)):
                written |= regs if operand.endswith('!') else {
                    int(r) for r in GPR.findall(operand.split(',')[0])}
    if mnemonic == 'bl':
        written.add(30)
        read |= {10, 16}
    if mnemonic == 'mrs' and len(operands) > 1 and operands[1] == 'nzcv':
        read.add('nzcv')
    if mnemonic == 'msr' and operands and operands[0] == 'nzcv':
        written.add('nzcv')
    if mnemonic in SETS_FLAGS:
        written.add('nzcv')
    if mnemonic in READS_FLAGS or mnemonic.startswith('b.'):
        read.add('nzcv')
    return written, read


def check_twin_liveness(name, lines):
    """Over the twin's control flow (branches to its labels, fall-through otherwise), a value a
    dropped line wrote (`// @inject`) must not reach a read before the twin writes it. The inline
    section's end, and a label on it, leave the fragment (the outlined section is placed apart)."""
    insns, labels, injected, cold = [], {}, {}, None
    for n, l in lines:
        inject = re.match(r'^\s*//\s*@inject\s+(.*)$', l)
        if inject:
            injected.setdefault(len(insns), set()).update(
                int(r) if r.isdigit() else r for r in inject.group(1).split())
            continue
        if re.match(r'^\s*//\s*@cold\s*$', l):
            cold = len(insns)
            continue
        code = l.partition('//')[0]
        label = LABEL.match(code)
        if label:
            labels[label.group(1)] = (len(insns), cold is not None)
            code = code[label.end():]
        insn = code.strip()
        if insn and not insn.startswith('.'):
            insns.append((n, insn))
    end = cold if cold is not None else len(insns)
    def successors(i):
        mnemonic, _, rest = insns[i][1].partition(' ')
        target = rest.split(',')[-1].strip()
        out = []
        if target in labels and (mnemonic in ('b', 'cbz', 'cbnz', 'tbz', 'tbnz') or
                                 mnemonic.startswith('b.')):
            at, in_cold = labels[target]
            if in_cold or at < end:
                out.append(at)
        if mnemonic not in ('b', 'br', 'ret') and i + 1 != end:
            out.append(i + 1)
        return [s for s in out if s < len(insns)]
    live = [set() for _ in insns]
    work = []
    for i, regs in injected.items():
        if i < len(insns):
            live[i] |= regs
            work.append(i)
    while work:
        i = work.pop()
        written, read = gpr_uses(insns[i][1])
        if read & live[i]:
            sys.exit(f'fragment {name} line {insns[i][0]}: reads {sorted(map(str, read & live[i]))}, '
                     'which a dropped check wrote')
        out = live[i] - written
        for s in successors(i):
            if not out <= live[s]:
                live[s] |= out
                work.append(s)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('source')
    parser.add_argument('output')
    args = parser.parse_args()
    source = Path(args.source)
    out = [f'// Generated by tools/a64_templates.py from {source.name}; do not edit.',
           '// Included inside the baseline_template_library constructor (a64_fragment, P_ ids).']
    for name, lines, twins in split_fragments(source.read_text()):
        if any(re.match(r'^\s*//\s*@inject\b', l) for _, l in lines):
            check_twin_liveness(name, lines)
            lines = [(n, l) for n, l in lines if not re.match(r'^\s*//\s*@inject\b', l)]
        asm, entries, labels, size, cold = parse_lines(lines)
        check_vector_liveness(name, entries)
        out.append(emit(name, assemble(asm, size, name), entries, labels, cold, twins))
    Path(args.output).write_text('\n'.join(out) + '\n')


if __name__ == '__main__':
    main()
