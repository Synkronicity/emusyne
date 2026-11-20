#!/usr/bin/env python3
# Convert SingleStepTests MOO-format corpora (80286/80386) to the .json.bin v2 format read
# by x86_tests.cpp. MOO layout per tools/moo2json.py in the corpus repos (MIT, Daniel Balsom).
#
# v2 layout = v1 (see convert_8088.py) with magic 0x1A863F72 and one extra record per test:
#   u8 has_exception, u8 exc_number, u32 flag_address
# Final IP is stored MINUS 1: these corpora terminate via HALT, so the recorded final IP is
# one past the architectural post-instruction IP (see 80286 README, "Instruction Pointer").
# Revoked tests (revocation_list.txt) are dropped at conversion time.

import gzip
import os
import struct
import sys

REG_COUNT = 14  # ax,bx,cx,dx,cs,ss,ds,es,sp,bp,si,di,ip,flags
MAGIC_V2 = 0x1A863F72
IP_INDEX = 12
# 386 corpora use RG32 chunks: u32 mask + u32 values in this order (see dbalsom/moo)
REG_COUNT_386 = 20  # cr0,cr3,eax,ebx,ecx,edx,esi,edi,ebp,esp,cs,ds,es,fs,gs,ss,eip,eflags,dr6,dr7
MAGIC_V3 = 0x1A863F73
EIP_INDEX = 16


def parse_moo(data, revoked):
    assert data[:4] == b'MOO ', "not a MOO file"
    off = 4
    hlen = struct.unpack_from('<I', data, off)[0]
    off += 4
    off += hlen
    tests = []
    while off < len(data):
        tag = data[off:off + 4]
        off += 4
        length = struct.unpack_from('<I', data, off)[0]
        off += 4
        if tag == b'TEST':
            poff = off + 4
            t = {'name': '', 'initial': None, 'final': None, 'cycles': 0, 'exc': None, 'hash': None}
            while poff < off + length:
                subt = data[poff:poff + 4]
                poff += 4
                slen = struct.unpack_from('<I', data, poff)[0]
                poff += 4
                if subt == b'NAME':
                    nl = struct.unpack_from('<I', data, poff)[0]
                    t['name'] = data[poff + 4:poff + 4 + nl].decode()
                elif subt in (b'INIT', b'FINA'):
                    t['initial' if subt == b'INIT' else 'final'] = parse_state(data, poff, slen)
                elif subt == b'CYCL':
                    t['cycles'] = struct.unpack_from('<I', data, poff)[0]
                elif subt == b'EXCP':
                    num = data[poff]
                    fa = struct.unpack_from('<I', data, poff + 1)[0]
                    t['exc'] = (num, fa)
                elif subt == b'HASH':
                    t['hash'] = data[poff:poff + slen].hex()
                poff += slen
            if t['hash'] not in revoked:
                tests.append(t)
        off += length
    return tests


def parse_state(data, off, length):
    end = off + length
    state = {'regs': {}, 'ram': []}
    while off < end:
        tag = data[off:off + 4]
        off += 4
        sublen = struct.unpack_from('<I', data, off)[0]
        off += 4
        if tag == b'REGS':
            mask = struct.unpack_from('<H', data, off)[0]
            p = off + 2
            for i in range(REG_COUNT):
                if mask & (1 << i):
                    state['regs'][i] = struct.unpack_from('<H', data, p)[0]
                    p += 2
        elif tag == b'RG32':
            mask = struct.unpack_from('<I', data, off)[0]
            p = off + 4
            state['is32'] = True
            for i in range(REG_COUNT_386):
                if mask & (1 << i):
                    state['regs'][i] = struct.unpack_from('<I', data, p)[0]
                    p += 4
        elif tag == b'RAM ':
            count = struct.unpack_from('<I', data, off)[0]
            p = off + 4
            for _ in range(count):
                addr, byte = struct.unpack_from('<IB', data, p)
                state['ram'].append((addr, byte))
                p += 5
        off += sublen
    return state


# Per-opcode undefined-flag masks shipped WITH the corpus (80386.csv f_umask column; the 386
# hardware leaves these flag bits genuinely undefined after DIV/MUL/shift-by-N/AAM/AAD, and the
# corpus README directs using the provided mask). Bits set in the mask are validated; cleared
# bits are excluded. Same masks the 286 metadata carried. Built from the CSV at convert time.
def _load_umasks():
    import csv as _csv, os as _os
    path = _os.path.expanduser('~/dev/external/SingleStepTests-80386/80386.csv')
    if not _os.path.exists(path):
        return {}
    masks = {}
    order = {}
    for r in _csv.DictReader(open(path)):
        op = r['op']
        um = r['f_umask'].strip()
        n = order.get(op, 0)
        order[op] = n + 1
        if not um:
            continue
        val = int(um, 16)
        masks[f'{op}.{n}'] = val  # grouped: OP.regfield
        masks.setdefault(op, val) # bare OP -> first defined row
    return masks
UNDEF_FLAG_MASKS = _load_umasks()
# Intel-documented undefined flags for ops the CSV leaves blank but hardware randomizes:
# BT/BTS/BTR/BTC: only CF defined, O/S/Z/A/P undefined -> keep CF(bit0)+reserved = 0xF72B.
# BSF/BSR: only ZF defined, others undefined -> keep ZF(bit6) = 0xF76A.
for _st in ('0FA3', '0FAB', '0FB3', '0FBB', '0FBA', '0FBA.4', '0FBA.5', '0FBA.6', '0FBA.7'):
    UNDEF_FLAG_MASKS[_st] = 0xF72B
for _st in ('0FBC', '0FBD'):
    UNDEF_FLAG_MASKS[_st] = 0xF76A
# 2-operand IMUL (0FAF, 69, 6B): only CF/OF defined, SZAP undefined -> 0xFF2B (same as MUL/IMUL grp3).
for _st in ('0FAF', '69', '6B'):
    UNDEF_FLAG_MASKS[_st] = 0xFF2B
# SHLD/SHRD (0FA4/A5/AC/AD): CF/SF/ZF/PF defined; AF undefined, OF undefined for count!=1 -> mask AF+OF.
for _st in ('0FA4', '0FA5', '0FAC', '0FAD'):
    UNDEF_FLAG_MASKS[_st] = 0xF7EF


def convert_file(path, outdir, revoked):
    tests = parse_moo(gzip.open(path).read(), revoked)
    stem = os.path.basename(path).replace('.MOO.gz', '')
    name = stem + '.json.bin'
    is32 = any(t['initial'] and t['initial'].get('is32') for t in tests)
    nreg = REG_COUNT_386 if is32 else REG_COUNT
    ipidx = EIP_INDEX if is32 else IP_INDEX
    out = open(os.path.join(outdir, name), 'wb')
    mask_stem = stem
    while mask_stem[:2] in ('66', '67'):  # 66/67 prefix files reuse the base opcode's mask
        mask_stem = mask_stem[2:]
    fmask = UNDEF_FLAG_MASKS.get(stem, UNDEF_FLAG_MASKS.get(mask_stem, 0xFFFF))
    out.write(struct.pack('<IHI', MAGIC_V3 if is32 else MAGIC_V2, fmask, len(tests)))
    for t in tests:
        nm = t['name'].encode()
        out.write(struct.pack('<H', len(nm)))
        out.write(nm)
        iregs = t['initial']['regs']
        if is32:
            out.write(struct.pack('<%dI' % nreg, *[iregs.get(i, 0) for i in range(nreg)]))
        else:
            out.write(struct.pack('<14H', *[iregs.get(i, 0) for i in range(nreg)]))
        iram = t['initial']['ram']
        out.write(struct.pack('<I', len(iram)))
        for addr, val in iram:
            out.write(struct.pack('<IB', addr, val))
        fregs = dict(t['final']['regs'])
        if ipidx in fregs and 'hlt' not in t['name']:
            fregs[ipidx] = (fregs[ipidx] - 1) & (0xFFFFFFFF if is32 else 0xFFFF)
        present = 0
        vals = []
        for i in range(nreg):
            if i in fregs:
                present |= 1 << i
                vals.append(fregs[i])
        out.write(struct.pack('<I' if is32 else '<H', present))
        if vals:
            out.write(struct.pack('<%dI' % len(vals), *vals) if is32 else struct.pack('<%dH' % len(vals), *vals))
        fram = t['final']['ram']
        out.write(struct.pack('<I', len(fram)))
        for addr, val in fram:
            out.write(struct.pack('<IB', addr, val))
        out.write(struct.pack('<I', t['cycles']))
        if t['exc']:
            out.write(struct.pack('<BBI', 1, t['exc'][0], t['exc'][1]))
        else:
            out.write(struct.pack('<BBI', 0, 0, 0))
    out.close()
    return len(tests)


def main():
    src = os.path.expanduser(sys.argv[1] if len(sys.argv) > 1 else '~/dev/external/SingleStepTests-80286/v1_real_mode')
    dst = os.path.expanduser(sys.argv[2] if len(sys.argv) > 2 else '~/dev/i80286_json/v1')
    rev = os.path.join(os.path.dirname(src), 'revocation_list.txt')
    revoked = set()
    if os.path.exists(rev):
        revoked = {line.strip().lower() for line in open(rev) if line.strip()}
    os.makedirs(dst, exist_ok=True)
    total = 0
    files = sorted(f for f in os.listdir(src) if f.endswith('.MOO.gz'))
    for f in files:
        n = convert_file(os.path.join(src, f), dst, revoked)
        total += n
        print(f'{f}: {n} tests')
    print(f'{len(files)} files, {total} tests -> {dst}')


if __name__ == '__main__':
    main()
