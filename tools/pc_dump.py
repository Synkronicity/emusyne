#!/usr/bin/env python3
"""Inspect a PC machine written by the headless REPL's "dump <dir>" command.

usage: pc_dump.py DIR regs                   registers, descriptor caches, PAM
       pc_dump.py DIR gdt                    present GDT descriptors
       pc_dump.py DIR sel SEL                one descriptor (GDT or LDT)
       pc_dump.py DIR dis SEL:OFF [N] [BACK] disassemble N bytes (BACK before) with ndisasm
       pc_dump.py DIR lin ADDR [N]           hex dump through the page tables
       pc_dump.py DIR phys ADDR [N]          hex dump of physical memory
       pc_dump.py DIR find DWORD...          physical addresses of a dword sequence in RAM

Physical reads follow the bus as far as the dump allows: DRAM, the PAM shadow
under C0000-FFFFF, the BIOS image at its base and the top-of-4GB alias. VGA
memory and option ROMs are not in the dump and read as FFh. Paging is 32-bit
with 4 KiB and PSE 4 MiB pages (no PAE).

A fault the guest already handled can still be found: search RAM for the CPU's
exception frame, e.g. "find <EIP> <CS>" and read the error code below it.
"""
import os
import struct
import subprocess
import sys
import tempfile


class Dump:
    def __init__(self, path):
        self.ram = open(os.path.join(path, 'ram.bin'), 'rb').read()
        self.bios = open(os.path.join(path, 'bios.bin'), 'rb').read()
        self.cpu = {}
        for line in open(os.path.join(path, 'cpu.txt')):
            name, value = line.split()
            self.cpu[name] = int(value, 16)
        self.bios_base = self.cpu.get('BIOS.base', 0x100000 - len(self.bios))

    def pam(self, address):
        """Read/write-enable bits of the 440FX/440BX PAM granule holding address."""
        if address >= 0xf0000:
            return self.cpu['PAM0'] >> 4 & 3
        block = (address - 0xc0000) >> 14
        return self.cpu['PAM%d' % (1 + block // 2)] >> (4 * (block & 1)) & 3

    def phys8(self, address):
        if address >= 0xfff00000 and (address & 0xfffff) >= self.bios_base:
            return self.bios[(address & 0xfffff) - self.bios_base]
        if 0xc0000 <= address < 0x100000:
            if self.pam(address) & 1 and address < len(self.ram):
                return self.ram[address]
            if address >= self.bios_base:
                return self.bios[address - self.bios_base]
            return 0xff
        if 0xa0000 <= address < 0xc0000:
            return 0xff
        return self.ram[address] if address < len(self.ram) else 0xff

    def phys(self, address, count):
        return bytes(self.phys8(address + i) for i in range(count))

    def translate(self, linear):
        if not self.cpu['CR0'] & 0x80000000:
            return linear
        pde = struct.unpack('<I', self.phys((self.cpu['CR3'] & 0xfffff000) + (linear >> 22) * 4, 4))[0]
        if not pde & 1:
            return None
        if pde & 0x80 and self.cpu['CR4'] & 0x10:
            return (pde & 0xffc00000) | (linear & 0x3fffff)
        pte = struct.unpack('<I', self.phys((pde & 0xfffff000) + (linear >> 12 & 0x3ff) * 4, 4))[0]
        return (pte & 0xfffff000) | (linear & 0xfff) if pte & 1 else None

    def linear(self, address, count):
        out = bytearray()
        for i in range(count):
            physical = self.translate((address + i) & 0xffffffff)
            if physical is None:
                raise SystemExit('linear %08x is not present' % (address + i))
            out.append(self.phys8(physical))
        return bytes(out)

    def descriptor(self, selector):
        base, limit = ((self.cpu['LDTR.base'], self.cpu['LDTR.limit']) if selector & 4
                       else (self.cpu['GDTR.base'], self.cpu['GDTR.limit']))
        if (selector & ~7) + 7 > limit:
            return None
        low, high = struct.unpack('<II', self.linear(base + (selector & ~7), 8))
        seg_limit = (low & 0xffff) | (high & 0xf0000)
        if high & 0x800000:
            seg_limit = seg_limit << 12 | 0xfff
        return {'base': low >> 16 | (high & 0xff) << 16 | (high & 0xff000000), 'limit': seg_limit,
                'type': high >> 8 & 0x1f, 'dpl': high >> 13 & 3, 'present': bool(high & 0x8000),
                'big': bool(high & 0x400000), 'raw': (high, low)}


def describe(selector, d):
    kind = ('code' if d['type'] & 8 else 'data') if d['type'] & 0x10 else 'system'
    return ('sel %04x: base=%08x limit=%08x type=%02x (%s) dpl=%d present=%d %s raw=%08x:%08x' %
            (selector, d['base'], d['limit'], d['type'], kind, d['dpl'], d['present'],
             '32-bit' if d['big'] else '16-bit', d['raw'][0], d['raw'][1]))


def hexdump(address, data):
    for i in range(0, len(data), 16):
        print('%08x: %s' % (address + i, ' '.join('%02x' % b for b in data[i:i + 16])))


def ndisasm(code, origin, bits):
    with tempfile.NamedTemporaryFile(delete=False) as f:
        f.write(code)
    try:
        return subprocess.run(['ndisasm', '-b%d' % bits, '-o', '0x%x' % origin, f.name],
                              capture_output=True, text=True, check=True).stdout
    finally:
        os.unlink(f.name)


def main(argv):
    if len(argv) < 3:
        raise SystemExit(__doc__)
    dump, command, args = Dump(argv[1]), argv[2], argv[3:]
    count = lambda index, default: int(args[index], 0) if len(args) > index else default
    if command == 'regs':
        for name, value in dump.cpu.items():
            if not name.startswith(('ST', 'FPU')):
                print('%-18s %08x' % (name, value))
    elif command == 'gdt':
        for selector in range(8, dump.cpu['GDTR.limit'] + 1, 8):
            d = dump.descriptor(selector)
            if d and d['present']:
                print(describe(selector, d))
    elif command == 'sel':
        selector = int(args[0], 16)
        d = dump.descriptor(selector)
        print(describe(selector, d) if d else 'sel %04x: outside its table' % selector)
    elif command == 'dis':
        selector, offset = (int(part, 16) for part in args[0].split(':'))
        size, back = count(1, 48), count(2, 0)
        if dump.cpu['CR0'] & 1 and not dump.cpu['EFLAGS'] & 0x20000:
            d = dump.descriptor(selector)
            print(describe(selector, d))
            base, bits = d['base'], 32 if d['big'] else 16
        else:
            base, bits = selector << 4, 16
        print('linear %08x' % (base + offset))
        print(ndisasm(dump.linear(base + offset - back, size + back), offset - back, bits), end='')
    elif command in ('lin', 'phys'):
        address = int(args[0], 16)
        size = count(1, 64)
        hexdump(address, dump.linear(address, size) if command == 'lin' else dump.phys(address, size))
    elif command == 'find':
        pattern = b''.join(struct.pack('<I', int(word, 16)) for word in args)
        at = dump.ram.find(pattern)
        while at >= 0:
            print('phys %08x' % at)
            at = dump.ram.find(pattern, at + 1)
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main(sys.argv)
