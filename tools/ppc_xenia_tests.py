#!/usr/bin/env python3
"""Turn Xenia's PowerPC instruction tests into vectors for emusyne's ppc-xenia-tests runner.

usage: ppc_xenia_tests.py XENIA_TESTING_DIR [OUT_DIR] [--llvm-bin DIR]

XENIA_TESTING_DIR is xenia's src/xenia/cpu/ppc/testing (BSD licence): one .s file an instruction,
each test a `test_` label, its annotations (#_ REGISTER_IN r5 0x10, #_ MEMORY_OUT ...) and code
that ends in blr. OUT_DIR (default ~/dev/ppc_xenia) gets one .ppctest file per .s file:

    code <hex>                the binary, loaded at 0x80000000; tests that follow share it
    test <name> <offset>      a test: its entry, as an offset into the last code line
    in <reg> <value>          REGISTER_IN (r0-r31, cr, f0-f31, v0-v127), value as Xenia writes it
    out <reg> <value>         REGISTER_OUT
    mem_in <address> <hex>    MEMORY_IN: bytes at a 32-bit address
    mem_out <address> <hex>   MEMORY_OUT
    skip <reason>             a test that cannot be assembled here

Xenia assembles with a build of binutils that knows the Xbox 360's VMX128; this uses Homebrew
LLVM, which does not, and which wants %r5 where Xenia writes r5 and 8 where it writes
`mfspr r12, lr`. The code is linked at 0x80000000, where the runner loads it, so tests that take
absolute addresses (lis r11, table@h; .long label) get them; it is linked at 0xFFFFFFFF80000000, as
lis builds that address in a 64-bit register. A file that does not assemble whole
is assembled a test at a time, so one bad line costs only its own test.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

LABEL = re.compile(r'^\s*(test_[\w.]+)\s*:')
ANNOTATION = re.compile(r'^\s*#_\s*(REGISTER_IN|REGISTER_OUT|MEMORY_IN|MEMORY_OUT)\s+(\S+)\s+(.*?)\s*$')
REGISTER = re.compile(r'(?<![\w%])(cr[0-7]|[rfv]\d{1,3})(?!\w)')
SPR_NAME = re.compile(r'(?<![\w%])(lr|ctr|xer)(?!\w)')
SPR_NUMBER = {'xer': '1', 'lr': '8', 'ctr': '9'}
KEYS = {'REGISTER_IN': 'in', 'REGISTER_OUT': 'out', 'MEMORY_IN': 'mem_in', 'MEMORY_OUT': 'mem_out'}
# 0x80000000 as lis builds it in a 64-bit register, so @h/@l and .long relocations are in range;
# its low word is the 32-bit address the runner loads at.
LOAD_ADDRESS = 0xFFFFFFFF80000000


def llvm_syntax(line):
    """Xenia's operands (r5, f1, v3, cr6) as LLVM writes them (%r5 ...), and the SPR names mfspr and
    mtspr take (lr, ctr, xer) as their numbers; comments untouched."""
    code, hash_, comment = line.rstrip('\n').partition('#')
    m = re.match(r'^(\s*)([A-Za-z_.][\w.]*)(\s+)(.*)$', code)
    if m and not code.strip().endswith(':') and not m.group(2).startswith('.'):
        operands = REGISTER.sub(r'%\1', m.group(4))
        if m.group(2) in ('mfspr', 'mtspr'):
            operands = SPR_NAME.sub(lambda s: SPR_NUMBER[s.group(1)], operands)
        code = m.group(1) + m.group(2) + m.group(3) + operands
    return code + hash_ + comment + '\n'


def parse(path):
    """The file's lines and its tests: name, first line, annotations."""
    lines = open(path).readlines()
    tests = []
    for n, line in enumerate(lines):
        m = LABEL.match(line)
        if m:
            tests.append({'label': m.group(1), 'start': n, 'notes': []})
            continue
        m = ANNOTATION.match(line)
        if m and tests:
            tests[-1]['notes'].append((KEYS[m.group(1)], m.group(2), m.group(3)))
    for i, t in enumerate(tests):
        t['end'] = tests[i + 1]['start'] if i + 1 < len(tests) else len(lines)
    return lines, tests


def first_error(stderr):
    first = next((l for l in stderr.splitlines() if 'error:' in l), stderr.strip())
    return first.split('error:', 1)[-1].strip()


def assemble(source, llvm_bin, lld, work):
    """The .text bytes linked at LOAD_ADDRESS and the offsets of its test_ labels, or None and the
    first error."""
    src = os.path.join(work, 't.s')
    obj = os.path.join(work, 't.o')
    linked = os.path.join(work, 't.elf')
    binary = os.path.join(work, 't.bin')
    with open(src, 'w') as f:
        f.write(source)
    r = subprocess.run([os.path.join(llvm_bin, 'clang'), '--target=powerpc64-unknown-elf', '-mcpu=970', '-c',
                        '-x', 'assembler', src, '-o', obj], capture_output=True, text=True)
    if r.returncode:
        return None, first_error(r.stderr)
    r = subprocess.run([lld, '--section-start=.text=%#x' % LOAD_ADDRESS, '-e', '%#x' % LOAD_ADDRESS, '-static',
                        '-o', linked, obj], capture_output=True, text=True)
    if r.returncode:
        return None, 'does not link: ' + first_error(r.stderr)
    subprocess.run([os.path.join(llvm_bin, 'llvm-objcopy'), '-O', 'binary', '-j', '.text', linked, binary], check=True)
    nm = subprocess.run([os.path.join(llvm_bin, 'llvm-nm'), '--defined-only', linked], capture_output=True, text=True,
                        check=True).stdout
    offsets = {}
    for line in nm.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2].startswith('test_'):
            offsets[parts[2]] = int(parts[0], 16) - LOAD_ADDRESS
    with open(binary, 'rb') as f:
        return (f.read(), offsets), None


def notes_lines(test):
    return [f'{key} {a} {b}\n' for key, a, b in test['notes']]


def convert(path, out_dir, llvm_bin, lld, work):
    lines, tests = parse(path)
    if not tests:
        return None
    name = os.path.splitext(os.path.basename(path))[0]
    out = [f'# {name}.s, from xenia (BSD licence), assembled by tools/ppc_xenia_tests.py\n']
    kept = skipped = 0
    whole, _error = assemble(''.join(llvm_syntax(l) for l in lines), llvm_bin, lld, work)
    if whole:
        code, offsets = whole
        out.append(f'code {code.hex()}\n')
        for t in tests:
            out.append(f'test {t["label"][5:]} {offsets[t["label"]]:x}\n')
            out += notes_lines(t)
            kept += 1
    else:
        for t in tests:
            chunk, error = assemble(''.join(llvm_syntax(l) for l in lines[t['start']:t['end']]), llvm_bin, lld,
                                    work)
            if chunk:
                code, offsets = chunk
                out.append(f'code {code.hex()}\n')
                out.append(f'test {t["label"][5:]} {offsets[t["label"]]:x}\n')
                kept += 1
            else:
                out.append(f'test {t["label"][5:]} 0\n')
                out.append(f'skip does not assemble with LLVM: {error}\n')
                skipped += 1
            out += notes_lines(t)
    with open(os.path.join(out_dir, name + '.ppctest'), 'w') as f:
        f.writelines(out)
    return kept, skipped


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('testing_dir')
    parser.add_argument('out_dir', nargs='?', default=os.path.expanduser('~/dev/ppc_xenia'))
    parser.add_argument('--llvm-bin', default='/opt/homebrew/opt/llvm/bin')
    parser.add_argument('--lld', default=shutil.which('ld.lld') or '/opt/homebrew/bin/ld.lld')
    args = parser.parse_args(argv)
    os.makedirs(args.out_dir, exist_ok=True)
    files = sorted(f for f in os.listdir(args.testing_dir) if f.endswith('.s'))
    kept = skipped = converted = 0
    with tempfile.TemporaryDirectory() as work:
        for f in files:
            result = convert(os.path.join(args.testing_dir, f), args.out_dir, args.llvm_bin, args.lld, work)
            if result:
                converted += 1
                kept += result[0]
                skipped += result[1]
    print(f'{converted} files, {kept} tests assembled, {skipped} that LLVM cannot assemble; in {args.out_dir}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
