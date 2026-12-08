#!/usr/bin/env python3
"""List or take apart an Xbox 360 STFS package (CON, LIVE, PIRS), such as a system update's
su20076000_00000000.

usage: x360_stfs.py PACKAGE [OUTDIR]

With OUTDIR its files are written there; without, they are listed. Only read-only packages (one
hash table per level, as Microsoft's signed packages are) and packages under 0x70E4 blocks
(about 115 MB) are read. Free60's STFS page is the documentation: the volume descriptor at 0x379,
data from the header's size rounded up to 4 KiB, each 0xAA data blocks preceded by their level-0
hash table, a level-1 table before the second group, file table entries of 0x40 bytes.
"""
import os
import struct
import sys

BLOCK = 0x1000
GROUP = 0xAA          # data blocks per level-0 hash table
LEVEL1 = 0x70E4       # data blocks per level-1 hash table


def stfs_files(data):
    """[(path, bytes)] for every file in the package, folders left out."""
    if data[:4] not in (b'CON ', b'LIVE', b'PIRS'):
        raise SystemExit('not an STFS package (no CON/LIVE/PIRS magic)')
    header_size = struct.unpack_from('>I', data, 0x340)[0]
    base = (header_size + BLOCK - 1) & ~(BLOCK - 1)
    vd = data[0x379:0x379 + 0x24]
    if not vd[2] & 1:
        raise SystemExit('a package with two hash tables per level is not read here')
    table_blocks = struct.unpack_from('<H', vd, 3)[0]
    table_start = int.from_bytes(vd[5:8], 'little')

    def offset(block):
        if block >= LEVEL1:
            raise SystemExit('a package past 0x70E4 blocks is not read here')
        n = block + (block + GROUP) // GROUP
        if block >= GROUP:
            n += (block + LEVEL1) // LEVEL1
        return base + n * BLOCK

    def next_block(block):
        # The level-0 table of the block's group: the group's own table, after the level-1 table
        # once past the first group.
        group = block // GROUP
        n = group * (GROUP + 1)
        if block >= GROUP:
            n += (block + LEVEL1) // LEVEL1
        entry = base + n * BLOCK + 0x18 * (block % GROUP)
        return int.from_bytes(data[entry + 0x15:entry + 0x18], 'big')

    def read(start, count, contiguous):
        out, block = [], start
        for _ in range(count):
            out.append(data[offset(block):offset(block) + BLOCK])
            block = block + 1 if contiguous else next_block(block)
        return b''.join(out)

    table = read(table_start, table_blocks, False)
    entries = []
    for at in range(0, len(table), 0x40):
        e = table[at:at + 0x40]
        if not e[0]:
            break
        flags = e[0x28]
        entries.append(dict(name=e[:flags & 0x3F].decode('latin-1'), folder=bool(flags & 0x80),
                            contiguous=bool(flags & 0x40), blocks=int.from_bytes(e[0x29:0x2C], 'little'),
                            start=int.from_bytes(e[0x2F:0x32], 'little'),
                            parent=struct.unpack_from('>h', e, 0x32)[0], size=struct.unpack_from('>I', e, 0x34)[0]))

    def path(index):
        e = entries[index]
        return e['name'] if e['parent'] < 0 else path(e['parent']) + '/' + e['name']

    return [(path(i), read(e['start'], e['blocks'], e['contiguous'])[:e['size']])
            for i, e in enumerate(entries) if not e['folder']]


def stfs_verify(data):
    """The package's content ID (0x32C: the SHA-1 of the header from 0x344 to its size rounded up to
    4 KiB, which XboxUnity lists as an update's hash), once its hashes check out from the header
    down: the volume descriptor's top hash over the top table, each level-1 entry over its level-0
    table, each level-0 entry over its data block (entries of 0x18 bytes: the SHA-1, then the
    block's state and next block). The header's signature is the console's to check. A read-only
    package of one hash table per level, as stfs_files reads."""
    import hashlib
    header_size = struct.unpack_from('>I', data, 0x340)[0]
    content_id = data[0x32C:0x340]
    base = (header_size + BLOCK - 1) & ~(BLOCK - 1)
    if hashlib.sha1(data[0x344:base]).digest() != content_id:
        raise SystemExit('the header does not hash to its content ID')
    vd = data[0x379:0x379 + 0x24]
    if not vd[2] & 1:
        raise SystemExit('a package with two hash tables per level is not read here')
    blocks = struct.unpack_from('>I', vd, 0x1C)[0]
    if blocks > LEVEL1:
        raise SystemExit('a package past 0x70E4 blocks is not read here')

    def block(n):
        if base + (n + 1) * BLOCK > len(data):
            raise SystemExit('the package ends before its block %d' % n)
        return data[base + n * BLOCK:base + (n + 1) * BLOCK]

    def sha(n):
        return hashlib.sha1(block(n)).digest()

    groups = (blocks + GROUP - 1) // GROUP
    tables0 = [0] if groups <= 1 else [g * (GROUP + 1) + (g > 0) for g in range(groups)]
    top = 0 if groups <= 1 else GROUP + 1           # the level-1 table follows the first group
    if sha(top) != vd[8:0x1C]:
        raise SystemExit('the top hash table does not match the volume descriptor')
    if groups > 1:
        for g, t in enumerate(tables0):
            if sha(t) != block(top)[0x18 * g:0x18 * g + 20]:
                raise SystemExit('level-0 table %d does not match its level-1 entry' % g)
    for n in range(blocks):
        g = n // GROUP
        entry = block(tables0[g])[0x18 * (n % GROUP):0x18 * (n % GROUP) + 20]
        backing = n + (n + GROUP) // GROUP + ((n + LEVEL1) // LEVEL1 if n >= GROUP else 0)
        if sha(backing) != entry:
            raise SystemExit('data block %d does not match its hash' % n)
    return content_id


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) not in (1, 2):
        print(__doc__.split('\n\n')[1])
        return 2
    with open(argv[0], 'rb') as f:
        files = stfs_files(f.read())
    for name, body in files:
        if len(argv) == 2:
            target = os.path.join(argv[1], *name.split('/'))
            os.makedirs(os.path.dirname(target), exist_ok=True)
            with open(target, 'wb') as f:
                f.write(body)
        print(f'{len(body):10d}  {name}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
