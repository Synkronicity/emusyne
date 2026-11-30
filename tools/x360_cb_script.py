#!/usr/bin/env python3
"""Decode the Xbox 360 second-stage loader's board-initialisation script.

usage: x360_cb_script.py CB.dec.bin [--offset N --length N] [--list] [--summary]

CB 8192 (the plain stage x360_nand.py extracts) carries a table of board-initialisation steps and
a small interpreter for it (CB+0x630c; its loop at CB+0x63bc). The interpreter takes the table
from CB+0x8b8, 0x5a54 bytes; --offset and --length name another. --list prints every step;
--summary (the default) lists the addresses the script writes and reads, PCI configuration space
decoded into device, function and register.

The step format, as the interpreter reads it (32-bit big-endian words):

    bits 26-31  opcode
    bits 21-25  operand A selector       bits 16-20  operand B selector
    bits 0-15   an address's low half, or a branch or call target (in words from the start)
    bits 0-2    the register a result goes to

    selector 0-14   the number selector - 7
             15     the next word of the script
             16-23  a fixed high half (0000 D000 D001 E101 E102 E104 E108 E400) and the low 16 bits
             24-31  V0-V7, eight 32-bit registers

    0-7    compare A with B (unsigned 32 bits) and branch: != <= >= always == > < never
    8      store32 little-endian: A to [B]
    9      store32 little-endian: A to [B] and to [B+0x100]
    10     load32 little-endian: [B] into the register A names
    11     B == 1: call the target; otherwise return (from the last call; with none, the script ends)
    12     wait B microseconds (the time base, 50 MHz, times 50)
    13     sync
    14,15  clear the destination register
    16-18  nothing
    19-24  add, and, byte-swap B, or, A - B, xor
    25,26  store16 / load16 little-endian
    27-29  multiply, divide, remainder (unsigned)
    30     swap V4-V7 with one of four saved banks (A & 3)
    31     fails the script
    32-63  rotate A left by (opcode & 31) and AND with B
"""
import argparse
import collections
import struct
import sys

# The interpreter packs these in two registers and rotates one out for each selector: 16-19 take
# 0000 D000 D001 E101 (r15), 20-23 take E102 E104 E108 E400 (r14).
HIGH_HALVES = [0x0000, 0xd000, 0xd001, 0xe101, 0xe102, 0xe104, 0xe108, 0xe400]
BRANCH = {0: '!=', 1: '<=', 2: '>=', 3: 'always', 4: '==', 5: '>', 6: '<', 7: 'never'}
ALU = {19: '+', 20: '&', 22: '|', 23: '-', 24: '^', 27: '*', 28: '/', 29: '%'}


class operand:
    def __init__(self, kind, value):
        self.kind, self.value = kind, value  # kind: 'imm', 'addr', 'reg'

    def __str__(self):
        if self.kind == 'reg':
            return f'V{self.value}'
        if self.kind == 'addr':
            return f'0x{self.value:08x}'
        return f'0x{self.value:x}' if self.value > 9 or self.value < 0 else str(self.value)


def pci(address):
    """PCI configuration space at 0xD0000000, memory-mapped as ECAM lays it out (bus << 20, device
    << 15, function << 12, register): libxenon finds the GPU at 0xD0010000 (0:2.0), the DVD drive at
    0xD0108000 (1:1.0), the hard disk at 0xD0110000 (1:2.0) and USB at 0xD0120000/0xD0121000."""
    if address >> 24 != 0xd0:
        return ''
    return (f'  [pci {(address >> 20) & 0xff}:{(address >> 15) & 31}.{(address >> 12) & 7} '
            f'reg 0x{address & 0xfff:03x}]')


def decode(words, start=0):
    """Every step from `start` to the end, in order: (index, text, effects), where effects lists
    ('write'|'read', address-or-None, size, value-or-None)."""
    i = start
    while i < len(words):
        at = i
        w = words[i]
        i += 1

        def operand_at(sel):
            nonlocal i
            if sel < 15:
                return operand('imm', sel - 7)
            if sel == 15:
                v = words[i] if i < len(words) else 0
                i += 1
                return operand('imm', v)
            if sel < 24:
                return operand('addr', (HIGH_HALVES[sel - 16] << 16) | (w & 0xffff))
            return operand('reg', sel - 24)

        sel_a, sel_b = (w >> 21) & 31, (w >> 16) & 31
        a, b = operand_at(sel_a), operand_at(sel_b)
        op = (w >> 26) & 63
        target = w & 0xffff
        dest = f'V{w & 7}'
        addr = b.value if b.kind in ('addr', 'imm') else None
        effects = []
        if op < 8:
            text = f'if {a} {BRANCH[op]} {b} goto {target}' if op not in (3, 7) else ('goto %d' % target if op == 3 else 'nop (never)')
        elif op in (8, 9):
            value = a.value if a.kind != 'reg' else None
            places = [addr] if op == 8 else ([addr, addr + 0x100] if addr is not None else [None, None])
            for p in places:
                effects.append(('write', p, 4, value))
            text = f'store32 [{b}]{" and +0x100" if op == 9 else ""} <- {a}'
        elif op == 10:
            effects.append(('read', addr, 4, None))
            text = f'V{sel_a & 7} <- load32 [{b}]'
        elif op == 11:
            text = f'call {target}' if b.kind == 'imm' and b.value == 1 else 'return'
        elif op == 12:
            text = f'wait {b} us'
        elif op == 13:
            text = 'sync'
        elif op in (14, 15):
            text = f'{dest} <- 0'
        elif op in (16, 17, 18):
            text = 'nop'
        elif op in ALU:
            text = f'{dest} <- {a} {ALU[op]} {b}'
        elif op == 21:
            text = f'{dest} <- byteswap {b}'
        elif op == 25:
            effects.append(('write', addr, 2, a.value if a.kind != 'reg' else None))
            text = f'store16 [{b}] <- {a}'
        elif op == 26:
            effects.append(('read', addr, 2, None))
            text = f'V{sel_a & 7} <- load16 [{b}]'
        elif op == 30:
            text = f'swap V4-V7 with bank {a}'
        elif op == 31:
            text = 'fail'
        else:
            text = f'{dest} <- rotl({a}, {op & 31}) & {b}'
        yield at, text, effects


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    parser.add_argument('cb')
    parser.add_argument('--offset', type=lambda v: int(v, 0), default=0x8b8)
    parser.add_argument('--length', type=lambda v: int(v, 0), default=0x5a54)
    parser.add_argument('--list', action='store_true')
    parser.add_argument('--summary', action='store_true')
    args = parser.parse_args(argv)
    data = open(args.cb, 'rb').read()
    blob = data[args.offset:args.offset + args.length]
    words = list(struct.unpack('>%dI' % (len(blob) // 4), blob))
    steps = list(decode(words))
    if args.list:
        for at, text, effects in steps:
            extra = ''.join(pci(e[1]) for e in effects if e[1] is not None)
            print(f'{at:5d}  {words[at]:08x}  {text}{extra}')
    if args.summary or not args.list:
        writes = collections.OrderedDict()
        reads = collections.OrderedDict()
        indirect = collections.Counter()
        for at, text, effects in steps:
            for kind, address, size, value in effects:
                if address is None:
                    indirect[kind] += 1
                    continue
                table = writes if kind == 'write' else reads
                table.setdefault((address, size), []).append(value)
        print(f'{len(steps)} steps; {len(writes)} addresses written, {len(reads)} read; '
              f'{indirect["write"]} writes and {indirect["read"]} reads through a register')
        regions = collections.Counter((a >> 16) for (a, _s) in list(writes) + list(reads))
        print('by 64 KiB region: ' + ', '.join(f'0x{r:04x}xxxx: {n}' for r, n in sorted(regions.items())))
        for title, table in (('written', writes), ('read', reads)):
            print(f'\n{title}:')
            for (address, size), values in sorted(table.items()):
                shown = sorted({v for v in values if v is not None})
                vals = ', '.join(f'0x{v:x}' for v in shown[:4]) + (' ...' if len(shown) > 4 else '')
                print(f'  0x{address:08x} ({size})  x{len(values)}{"  " + vals if vals else ""}{pci(address)}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
