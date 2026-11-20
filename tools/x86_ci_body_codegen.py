#!/usr/bin/env python3
"""Reject out-of-line x86 instruction-body calls in final AArch64 CI handlers.

Resolve Mach-O linker stubs using the indirect-symbol table, not objdump's
nearest-symbol annotation. This checks code generation, not execution frequency.
Indirect device/service calls are counted but cannot be classified by this test.
"""
import argparse
from collections import Counter, defaultdict
import hashlib
import json
from pathlib import Path
import re
import struct
import subprocess

CI_HANDLERS = frozenset(('cached_dispatch', 'cached_scalar', 'cached_memory',
                        'cached_control', 'cached_system', 'cached_segment', 'cached_far', 'cached_string',
                        'cached_register_transfer', 'cached_x87', 'cached_simd'))
CI_ENTRIES = frozenset(('cached_block_tier_entry', 'cached_block_prefix_entry',
                       'cached_block_native_prefix_entry', 'cached_block_fetch_prefix_entry',
                       'cached_native_ci_entry'))


def is_hot_ci_entry(symbol):
    return bool(re.search(r'cached_block_prefix_entryILb0ELb[01]ELb[01]ELb0ELb0EE', symbol))


def method(symbol, variant):
    prefix = f"__ZN3X864coreILNS_8variantsE{variant}EE"
    if not symbol.startswith(prefix):
        return None
    match = re.match(r"(\d+)(.*)", symbol[len(prefix):])
    return match[2][:int(match[1])] if match else None


def symbol_addresses(nm, indirect):
    result = defaultdict(set)
    for line in nm.splitlines():
        match = re.match(r"^([0-9a-fA-F]+)\s+\w\s+(\S+)$", line)
        if match:
            result[int(match[1], 16)].add(match[2])
    for line in indirect.splitlines():
        match = re.match(r"^0x([0-9a-fA-F]+)\s+\d+\s+(\S+)$", line)
        if match:
            result[int(match[1], 16)].add(match[2])
    return result


def inspect_disassembly(text, symbols, variant, handlers=CI_HANDLERS):
    functions = {}
    current = None
    for line in text.splitlines():
        header = re.match(r"^([0-9a-fA-F]+) <(.+)>:$", line)
        if header:
            current = header[2] if method(header[2], variant) in handlers else None
            if current:
                functions[current] = dict(instructions=0, indirect_calls=0, body_calls=[])
            continue
        if current is None:
            continue
        insn = re.match(r"^\s*([0-9a-fA-F]+):\s+[0-9a-fA-F]+\s+(\S+)\s*(.*)$", line)
        if not insn:
            continue
        row = functions[current]
        row['instructions'] += 1
        row['indirect_calls'] += insn[2] in ('blr', 'blraa', 'blrab')
        if insn[2] not in ('bl', 'b'):
            continue
        target = re.match(r"0x([0-9a-fA-F]+)\b", insn[3])
        if not target:
            continue
        for symbol in symbols.get(int(target[1], 16), ()):
            name = method(symbol, variant)
            forbidden_hot_setup = is_hot_ci_entry(current) and name in (
                'note_cached_block_entry', 'note_cached_fetch_page_miss',
                'native_note_entry', 'native_resident_relinquish', 'qualify_ci_hot_policy',
                'cached_native_ci_entry', 'begin_ci_clock', 'end_ci_clock')
            if name and (forbidden_hot_setup or name.startswith('ins_') or name in (
                    'esc_387', 'esc_387_impl', 'esc_387_body', 'sse_body', 'mmx_body',
                    'fpu_env_store', 'fpu_env_load',
                    'fpu_bcd_load', 'fpu_bcd_store', 'cpuid', 'cpuid_impl',
                    'div286_impl', 'div386_32_impl', 'far_transfer', 'far_transfer_body',
                    'pm_ret_far', 'pm_ret_far_body', 'ret_far_body', 'iret_body',
                    # These are legitimate cold/debug entries, not instruction
                    # implementations for ordinary tail-called CI bodies.
                    'execute_decoded_cell_once', 'step', 'step_unchecked',
                    'step_unchecked_impl', 'run_virtual_block', 'run_cached_chain',
                    'run_cached_ci', 'begin_instruction', 'service_pending_interrupt',
                    'prepare_cached_ci_entry', 'debugger_step_unchecked')):
                row['body_calls'].append(dict(pc=insn[1], target=target[1],
                                              method=name, symbol=symbol))
    return functions


def inspect_terminal_contract(text):
    """Audit the ordinary HOT/SLOW terminal's post-deadline straight-line edge.

    Accounting before the comparison is reported, not silently called lean.
    Diagnostic, SLOW and synchronous-exception terminals are not this path.
    """
    instructions = []
    for line in text.splitlines():
        match = re.match(r'^\s*([0-9a-fA-F]+):\s+[0-9a-fA-F]+\s+(\S+)\s*(.*)$', line)
        if match:
            instructions.append((match[2], match[3].split(';')[0].strip()))
    jumps = [n for n, (op, _) in enumerate(instructions) if op == 'br']
    if len(jumps) != 1:
        return dict(passed=False, error='Expected one direct aperture tail branch')
    end = jumps[0]
    gates = [n for n, (op, _) in enumerate(instructions[:end]) if op.startswith('b.')]
    if len(gates) != 1:
        return dict(passed=False, error='Expected only the scheduler deadline branch')
    gate = gates[-1]
    accounting_stores = sum(op.startswith(('str', 'stur', 'stp'))
                            for op, _ in instructions[:gate])
    path = instructions[gate + 1:end + 1]
    # Current compiler uses LDL-acquire (LDAPR or LDAR), a folded -8 load and
    # BR. Address preparation may use LDR/ADD/LSL/UBFIZ, but not a check, store,
    # call, stack restore, or second dispatch between deadline and final target.
    allowed = {'ldr', 'add', 'lsl', 'ubfiz', 'ldapr', 'ldar', 'ldur', 'br'}
    prefix = re.fullmatch(r'(x\d+), \[(x\d+), #-(?:0x)?8\]', path[-2][1]) if len(path) >= 2 else None
    acquired = [(n, re.fullmatch(r'(x\d+), \[(x\d+)\]', args))
                for n, (op, args) in enumerate(path) if op in ('ldapr', 'ldar')]
    base = re.fullmatch(r'(x\d+), \[(x\d+), #[^\]]+\]', path[0][1]) if len(path) >= 3 else None
    eip = re.fullmatch(r'w(\d+), \[(x\d+), #[^\]]+\]', path[1][1]) if len(path) >= 3 else None
    slot = re.fullmatch(r'(x\d+), (x\d+), (x\d+), lsl #(?:0x)?3', path[2][1]) if len(path) >= 3 else None
    passed = (accounting_stores == 1 and gate > 0 and instructions[gate-1][0] == 'cmp' and
              instructions[gate][0] in ('b.hs', 'b.cs') and
              len(path) == 6 and [op for op, _ in path[:3]] == ['ldr', 'ldr', 'add'] and
              all(op in allowed for op, _ in path) and
              path[-2][0] in ('ldr', 'ldur') and prefix is not None and
              path[-1] == ('br', prefix[1]) and len(acquired) == 1 and
              acquired[0][1] is not None and acquired[0][1][1] == prefix[2] and
              acquired[0][0] == len(path) - 3 and
              base is not None and eip is not None and slot is not None and
              base[2] == eip[2] and slot[2] == base[1] and slot[3] == 'x' + eip[1] and
              acquired[0][1][2] == slot[1] and
              all('sp' not in args for _, args in path))
    return dict(passed=bool(passed), post_deadline_instructions=len(path),
                before_deadline_instructions=gate-1, accounting_stores=accounting_stores, path=path)


def inspect(binary, llvm_bin, variant):
    with binary.open('rb') as stream:
        header = stream.read(8)
    if len(header) != 8 or struct.unpack('<II', header) != (0xFEEDFACF, 0x0100000C):
        raise ValueError('This code-generation gate requires a thin AArch64 Mach-O binary')
    with binary.open('rb') as stream:
        digest_before = hashlib.file_digest(stream, 'sha256').hexdigest()
    def run(tool, *args):
        return subprocess.check_output([str(llvm_bin / tool), *args, str(binary)], text=True)
    nm = run('llvm-nm', '--defined-only')
    symbols = symbol_addresses(nm, run('llvm-objdump', '--macho', '--indirect-symbols'))
    handlers = sorted({name for names in symbols.values() for name in names
                       if method(name, variant) in CI_HANDLERS})
    if not handlers:
        raise ValueError('No CI handler symbols: stripped/wrong binary is not a pass')
    functions = {}
    for first in range(0, len(handlers), 32):
        batch = handlers[first:first + 32]
        text = run('llvm-objdump', '--disassemble-symbols=' + ','.join(batch))
        functions.update(inspect_disassembly(text, symbols, variant))
    missing = set(handlers) - functions.keys()
    if missing or any(not row['instructions'] for row in functions.values()):
        raise ValueError(f'Incomplete disassembly: {len(missing)} missing handlers')
    counts = Counter(call['method'] for row in functions.values() for call in row['body_calls'])
    failures = {name: row['body_calls'] for name, row in functions.items() if row['body_calls']}
    terminals = {name for names in symbols.values() for name in names
                 if method(name, variant) == 'cached_block_end' and
                 'cached_block_endILb1ELb0ELb1E' in name and
                 'cached_block_endILb1ELb0ELb1ELb1E' not in name}
    if len(terminals) != 1:
        raise ValueError('Missing/ambiguous ordinary HOT/SLOW CI terminal')
    terminal_symbol = next(iter(terminals))
    terminal = inspect_terminal_contract(run('llvm-objdump', '--disassemble-symbols=' + terminal_symbol))
    entries = sorted({name for names in symbols.values() for name in names
                      if method(name, variant) in CI_ENTRIES})
    if not entries:
        raise ValueError('Missing CI entry symbols')
    entry_rows = inspect_disassembly(
        run('llvm-objdump', '--disassemble-symbols=' + ','.join(entries)),
        symbols, variant, CI_ENTRIES)
    if set(entries) != entry_rows.keys() or any(not r['instructions'] for r in entry_rows.values()):
        raise ValueError('Incomplete CI entry disassembly')
    entry_failures = {name: row['body_calls'] for name, row in entry_rows.items() if row['body_calls']}
    hot_ci_entries = sum(is_hot_ci_entry(name) for name in entries)
    if hot_ci_entries < 4:
        raise ValueError('Missing ordinary HOT CI entry template variants')
    with binary.open('rb') as stream:
        digest = hashlib.file_digest(stream, 'sha256').hexdigest()
    if digest != digest_before:
        raise ValueError('Binary changed during disassembly; reject mixed evidence')
    return dict(binary=str(binary), sha256=digest, variant=variant,
                handlers=len(functions), instructions=sum(r['instructions'] for r in functions.values()),
                handler_families=dict(Counter(method(name, variant) for name in functions)),
                indirect_calls=sum(r['indirect_calls'] for r in functions.values()),
                body_call_counts=dict(counts), failures=failures, terminal_contract=terminal,
                entry_handlers=len(entries), entry_failures=entry_failures,
                hot_ci_entries=hot_ci_entries,
                passed=not failures and not entry_failures and terminal['passed'])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('--llvm-bin', type=Path, default=Path('/opt/homebrew/opt/llvm/bin'))
    parser.add_argument('--variant', type=int, default=7)
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    result = inspect(args.binary.resolve(), args.llvm_bin, args.variant)
    args.output.write_text(json.dumps(result, indent=2) + '\n')
    print(json.dumps({k: v for k, v in result.items() if k != 'failures'}))
    raise SystemExit(0 if result['passed'] else 1)


if __name__ == '__main__':
    main()
