#!/usr/bin/env python3
# Convert SingleStepTests 8088 v2 JSON (.json.gz) to the .json.bin format read by x86_tests.cpp.
#
# Source: ~/dev/external/SingleStepTests-8088/v2/
# Output: ~/dev/i8086_json/v2/<name>.json.bin
#
# Per-file binary layout (all little-endian):
#   u32 magic 0x1A863F71
#   u16 flags_mask        (from metadata.json flags-mask; 0xFFFF = all flags defined)
#   u32 num_tests
#   per test:
#     u16 name_len, name bytes
#     u16 initial_regs[14]   ax,bx,cx,dx,cs,ss,ds,es,sp,bp,si,di,ip,flags
#     u32 n_initial_ram, then n x { u32 addr, u8 val }
#     u16 final_present_mask (bit i = reg i present, same order as above)
#     u16 final_regs[popcount(mask)]
#     u32 n_final_ram, then n x { u32 addr, u8 val }
#     u32 num_cycles

import gzip
import json
import os
import struct
import sys

SRC = os.path.expanduser('~/dev/external/SingleStepTests-8088/v2')
DST = os.path.expanduser('~/dev/i8086_json/v2')

REG_ORDER = ['ax', 'bx', 'cx', 'dx', 'cs', 'ss', 'ds', 'es', 'sp', 'bp', 'si', 'di', 'ip', 'flags']
MAGIC = 0x1A863F71


def flags_mask_for(meta, fname):
    # fname like "00.json.gz" or "D2.6.json.gz" (opcode[.reg-subfield])
    parts = os.path.basename(fname).split('.')
    op = parts[0].upper()
    ent = meta['opcodes'].get(op)
    if ent is None:
        return 0xFFFF
    if len(parts) > 2 and 'reg' in ent:
        ent = ent['reg'].get(parts[1], ent)
    return ent.get('flags-mask', 0xFFFF)


def convert_file(path, mask, outdir):
    tests = json.load(gzip.open(path))
    name = os.path.basename(path).replace('.json.gz', '.json.bin')
    out = open(os.path.join(outdir, name), 'wb')
    out.write(struct.pack('<IHI', MAGIC, mask, len(tests)))
    for t in tests:
        nm = t['name'].encode()
        out.write(struct.pack('<H', len(nm)))
        out.write(nm)
        iregs = t['initial']['regs']
        out.write(struct.pack('<14H', *[iregs[r] for r in REG_ORDER]))
        iram = t['initial']['ram']
        out.write(struct.pack('<I', len(iram)))
        for addr, val in iram:
            out.write(struct.pack('<IB', addr, val))
        fregs = t['final']['regs']
        present = 0
        vals = []
        for i, r in enumerate(REG_ORDER):
            if r in fregs:
                present |= 1 << i
                vals.append(fregs[r])
        out.write(struct.pack('<H', present))
        if vals:
            out.write(struct.pack('<%dH' % len(vals), *vals))
        fram = t['final']['ram']
        out.write(struct.pack('<I', len(fram)))
        for addr, val in fram:
            out.write(struct.pack('<IB', addr, val))
        out.write(struct.pack('<I', len(t['cycles'])))
    out.close()
    return len(tests)


def main():
    os.makedirs(DST, exist_ok=True)
    meta = json.load(open(os.path.join(SRC, 'metadata.json')))
    total = 0
    files = sorted(f for f in os.listdir(SRC) if f.endswith('.json.gz'))
    for f in files:
        mask = flags_mask_for(meta, f)
        n = convert_file(os.path.join(SRC, f), mask, DST)
        total += n
        print(f'{f}: {n} tests, flags_mask={mask:04X}')
    print(f'{len(files)} files, {total} tests -> {DST}')


if __name__ == '__main__':
    sys.exit(main())
