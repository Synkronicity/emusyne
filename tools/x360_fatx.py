#!/usr/bin/env python3
"""Read and write the FATX volumes of an Xbox 360 hard-disk image (raw, as the emulator's hard_disk
resource is), without the emulator.

usage: x360_fatx.py IMAGE ls [PART:]PATH
       x360_fatx.py IMAGE check [PART]
       x360_fatx.py IMAGE get [PART:]PATH HOSTFILE
       x360_fatx.py IMAGE put HOSTFILE [PART:]PATH        (writes IMAGE: use a copy)

PART is data (the default; the kernel's Partition1, Hdd1:), compat, cache0 or cache1. A path's
folders are made as needed by put, and a file already there is replaced.

The 360's FATX ("XTAF") is the original Xbox's file system in big-endian (Free60's FATX page,
aerosoul94's write-up; documentation only). The drive keeps no partition table: the retail layout
is fixed (the emulator's xbox360_hdd.h, which prepares it). A volume is a 4 KiB header ("XTAF", the
volume ID, sectors per cluster, the root's first cluster), the chain map (an entry per cluster and
one more, 16 bits below 0xFFF0 clusters, else 32, rounded up to 4 KiB; entry 0 the media mark),
then the clusters from 1. A directory is a chain of clusters of 64-byte entries: name length (E5h a
deleted entry, 00h or FFh the end), attributes, the name in 42 bytes, first cluster, size, then the
created, written and accessed times, each a DOS date (years from 1980) over a DOS time, as the 17559
dashboard writes them. Sectors are 512 bytes.

The emulator's C++ FATX helper (emusyne-lib/src/helpers/fatx) reads the original Xbox's
little-endian volumes only.
"""
import os
import struct
import sys
import time

SECTOR = 512
HEADER = 0x1000
ENTRY = 64
NAME_MAX = 42
A_DIRECTORY = 0x10

# The retail layout as xbox360_hdd.h has it (byte offsets; the data partition runs to the drive's end).
PARTITIONS = {
    'cache0': (0x400 * SECTOR, 0x400000 * SECTOR),
    'cache1': (0x400400 * SECTOR, 0x400000 * SECTOR),
    'compat': (0x120EB0000, 0x10000000),
    'data': (0x130EB0000, None),
}


class FatxError(Exception):
    pass


def dos_stamp(when=None):
    t = time.localtime(time.time() if when is None else when)
    date = (t.tm_year - 1980) << 9 | t.tm_mon << 5 | t.tm_mday
    return date << 16 | t.tm_hour << 11 | t.tm_min << 5 | t.tm_sec // 2


def stamp_text(v):
    d, t = v >> 16, v & 0xFFFF
    return '%04d-%02d-%02d %02d:%02d:%02d' % (1980 + (d >> 9), d >> 5 & 15, d & 31, t >> 11, t >> 5 & 63, (t & 31) * 2)


def valid_name(name):
    return (0 < len(name) <= NAME_MAX and name not in ('.', '..')
            and all(0x20 <= ord(c) < 0x7F and c not in '"*/:<>?\\|' for c in name))


class Entry:
    """A directory entry and where it sits: the directory cluster and the byte in it."""
    __slots__ = ('name', 'attributes', 'first', 'size', 'stamps', 'cluster', 'at')

    def __init__(self, raw, cluster, at):
        self.name = raw[2:2 + raw[0]].decode('latin-1')
        self.attributes = raw[1]
        self.first, self.size, *stamps = struct.unpack_from('>5I', raw, 0x2C)
        self.stamps = tuple(stamps)
        self.cluster, self.at = cluster, at

    @property
    def directory(self):
        return bool(self.attributes & A_DIRECTORY)


class Volume:
    def __init__(self, f, offset, size, writable=False):
        self.f, self.base, self.writable = f, offset, writable
        f.seek(offset)
        magic, self.id, spc, self.root = struct.unpack('>4sIII', f.read(16))
        if magic != b'XTAF':
            raise FatxError('no XTAF volume at 0x%X' % offset)
        if spc == 0 or spc & (spc - 1) or spc * SECTOR > 1 << 20:
            raise FatxError('a cluster of %d sectors is not one FATX uses' % spc)
        self.cluster_bytes = spc * SECTOR
        entries = size // self.cluster_bytes + 1
        self.width = 2 if entries < 0xFFF0 else 4
        self.map_bytes = (entries * self.width + 0xFFF) & ~0xFFF
        self.data = offset + HEADER + self.map_bytes
        self.count = min(entries - 1, (size - HEADER - self.map_bytes) // self.cluster_bytes)
        f.seek(offset + HEADER)
        self.map = bytearray(f.read(self.map_bytes))
        if len(self.map) != self.map_bytes:
            raise FatxError('the image ends inside the chain map')
        self.fmt = '>H' if self.width == 2 else '>I'
        self.end = 0xFFFF if self.width == 2 else 0xFFFFFFFF
        self.last_bad = 0xFFF0 if self.width == 2 else 0xFFFFFFF0   # from here up: reserved, bad, end
        self.dirty = set()
        self.hint = 1
        if not 1 <= self.root <= self.count:
            raise FatxError('the root directory is outside the volume')

    # The chain map.
    def get(self, cluster):
        return struct.unpack_from(self.fmt, self.map, cluster * self.width)[0]

    def put(self, cluster, value):
        struct.pack_into(self.fmt, self.map, cluster * self.width, value)
        self.dirty.add(cluster * self.width // HEADER)

    def chain(self, first):
        out, seen, c = [], set(), first
        while True:
            if not 1 <= c <= self.count or c in seen:
                raise FatxError('a chain from cluster %d is broken at %d' % (first, c))
            seen.add(c)
            out.append(c)
            c = self.get(c)
            if c >= self.last_bad:
                if c != self.end:
                    raise FatxError('a chain from cluster %d ends in %X' % (first, c))
                return out

    def allocate(self, n):
        """n free clusters, chained and ended; one run where one is free from the hint."""
        found, c, scanned = [], self.hint, 0
        while len(found) < n and scanned < self.count:
            if self.get(c) == 0:
                found.append(c)
            c = c + 1 if c < self.count else 1
            scanned += 1
        if len(found) < n:
            raise FatxError('the volume is full')
        for a, b in zip(found, found[1:]):
            self.put(a, b)
        self.put(found[-1], self.end)
        self.hint = c
        return found

    def free(self, first):
        for c in self.chain(first):
            self.put(c, 0)

    # Clusters.
    def offset(self, cluster):
        return self.data + (cluster - 1) * self.cluster_bytes

    def read_cluster(self, cluster):
        self.f.seek(self.offset(cluster))
        return self.f.read(self.cluster_bytes)

    def write_cluster(self, cluster, data):
        self.f.seek(self.offset(cluster))
        self.f.write(data)

    # Directories.
    def entries(self, first):
        """(Entry or None for a free slot, cluster, byte) for each slot to the directory's end."""
        for cluster in self.chain(first):
            raw = self.read_cluster(cluster)
            for at in range(0, self.cluster_bytes, ENTRY):
                n = raw[at]
                if n in (0x00, 0xFF):
                    yield None, cluster, at
                    return
                if n == 0xE5:
                    yield None, cluster, at
                    continue
                if n > NAME_MAX:
                    raise FatxError('a directory entry with a name of %d bytes in cluster %d' % (n, cluster))
                yield Entry(raw[at:at + ENTRY], cluster, at), cluster, at

    def find(self, first, name):
        for e, _, _ in self.entries(first):
            if e and e.name.lower() == name.lower():
                return e
        return None

    def walk(self, path):
        """The entry at path (None for the root) and its folder's first cluster."""
        parts = [p for p in path.replace('\\', '/').split('/') if p]
        folder, e = self.root, None
        for i, name in enumerate(parts):
            e = self.find(folder, name)
            if e is None:
                raise FatxError('%s: not found' % '/'.join(parts[:i + 1]))
            if i < len(parts) - 1:
                if not e.directory:
                    raise FatxError('%s: not a folder' % '/'.join(parts[:i + 1]))
                folder = e.first
        return e, folder

    def list(self, path):
        e, _ = self.walk(path)
        if e is not None and not e.directory:
            return [e]
        return [x for x, _, _ in self.entries(self.root if e is None else e.first) if x]

    def read(self, path):
        e, _ = self.walk(path)
        if e is None or e.directory:
            raise FatxError('%s: not a file' % path)
        if not e.size:
            return b''
        return b''.join(self.read_cluster(c) for c in self.chain(e.first))[:e.size]

    def write_entry(self, cluster, at, name, attributes, first, size, stamps):
        raw = bytes([len(name), attributes]) + name.encode('latin-1').ljust(NAME_MAX, b'\xff')
        raw += struct.pack('>5I', first, size, *stamps)
        self.f.seek(self.offset(cluster) + at)
        self.f.write(raw)

    def add_entry(self, folder, name, attributes, first, size, stamp):
        if not valid_name(name):
            raise FatxError('"%s" is not a name FATX accepts' % name)
        if self.find(folder, name):
            raise FatxError('"%s" is already there' % name)
        slot = None
        for e, cluster, at in self.entries(folder):
            if e is None:
                slot = (cluster, at)
                break
        if slot is None:
            # Every slot in the chain is taken: the directory grows a cluster of FFh (no entries).
            last = self.chain(folder)[-1]
            [grown] = self.allocate(1)
            self.put(last, grown)
            self.write_cluster(grown, b'\xff' * self.cluster_bytes)
            slot = (grown, 0)
        self.write_entry(*slot, name, attributes, first, size, (stamp,) * 3)

    def make_directories(self, path, stamp):
        folder = self.root
        for name in [p for p in path.replace('\\', '/').split('/') if p]:
            e = self.find(folder, name)
            if e is None:
                [c] = self.allocate(1)
                self.write_cluster(c, b'\xff' * self.cluster_bytes)
                self.add_entry(folder, name, A_DIRECTORY, c, 0, stamp)
                folder = c
            elif not e.directory:
                raise FatxError('%s: a file is in the way' % name)
            else:
                folder = e.first
        return folder

    def write_file(self, path, data, stamp=None):
        if not self.writable:
            raise FatxError('the volume was opened to read')
        if len(data) > 0xFFFFFFFF:
            raise FatxError('a FATX file holds less than 4 GB')
        stamp = dos_stamp() if stamp is None else stamp
        parts = [p for p in path.replace('\\', '/').split('/') if p]
        if not parts:
            raise FatxError('no file name')
        folder = self.make_directories('/'.join(parts[:-1]), stamp)
        old = self.find(folder, parts[-1])
        if old is not None:
            if old.directory:
                raise FatxError('%s is a folder' % path)
            if old.first:
                self.free(old.first)
            self.f.seek(self.offset(old.cluster) + old.at)
            self.f.write(b'\xe5')
        first = 0
        if data:
            clusters = self.allocate((len(data) + self.cluster_bytes - 1) // self.cluster_bytes)
            for i, c in enumerate(clusters):
                piece = data[i * self.cluster_bytes:(i + 1) * self.cluster_bytes]
                self.write_cluster(c, piece.ljust(self.cluster_bytes, b'\0'))
            first = clusters[0]
        self.add_entry(folder, parts[-1], 0, first, len(data), stamp)
        return first

    def flush(self):
        for page in sorted(self.dirty):
            self.f.seek(self.base + HEADER + page * HEADER)
            self.f.write(self.map[page * HEADER:(page + 1) * HEADER])
        self.dirty.clear()
        self.f.flush()

    def check(self):
        """(files, folders, clusters used, problems): every chain from the root walked once, each
        file's chain as long as its size needs, no cluster in two chains, none used and unreached."""
        problems, used = [], set()
        files = folders = 0
        stack = [(self.root, '')]
        while stack:
            first, where = stack.pop()
            try:
                chain = self.chain(first)
            except FatxError as e:
                problems.append('%s/: %s' % (where, e))
                continue
            if used.intersection(chain):
                problems.append('%s/: clusters in two chains' % where)
            used.update(chain)
            for e, _, _ in self.entries(first):
                if not e:
                    continue
                path = where + '/' + e.name
                if e.directory:
                    folders += 1
                    stack.append((e.first, path))
                    continue
                files += 1
                need = (e.size + self.cluster_bytes - 1) // self.cluster_bytes
                if not need:
                    if e.first:
                        problems.append('%s: empty, with a cluster' % path)
                    continue
                try:
                    chain = self.chain(e.first)
                except FatxError as x:
                    problems.append('%s: %s' % (path, x))
                    continue
                if len(chain) != need:
                    problems.append('%s: %d clusters for %d bytes' % (path, len(chain), e.size))
                if used.intersection(chain):
                    problems.append('%s: clusters in two chains' % path)
                used.update(chain)
        marked = sum(1 for c in range(1, self.count + 1) if self.get(c))
        if marked != len(used):
            problems.append('%d clusters marked used, %d reached' % (marked, len(used)))
        return files, folders, len(used), problems


def open_partition(f, part='data', writable=False):
    if part not in PARTITIONS:
        raise FatxError('no partition %s (%s)' % (part, ', '.join(PARTITIONS)))
    offset, size = PARTITIONS[part]
    end = f.seek(0, 2)
    if size is None:
        size = end - offset
    if offset + size > end:
        raise FatxError('the image ends before the %s partition does' % part)
    return Volume(f, offset, size, writable)


def split(spec):
    part, _, path = spec.rpartition(':')
    return (part or 'data').lower(), path


def main(argv=None):
    argv = sys.argv[1:] if argv is None else argv
    if len(argv) < 2 or argv[1] not in ('ls', 'check', 'get', 'put'):
        raise SystemExit(__doc__.split('\n\n')[1])
    image, command, args = argv[0], argv[1], argv[2:]
    with open(image, 'r+b' if command == 'put' else 'rb') as f:
        try:
            if command == 'ls':
                part, path = split(args[0] if args else '')
                for e in open_partition(f, part).list(path):
                    print('%s %02x %10d  %s  %s%s' % ('d' if e.directory else '-', e.attributes, e.size,
                                                    stamp_text(e.stamps[1]), e.name, '/' if e.directory else ''))
            elif command == 'check':
                status = 0
                for part in args or PARTITIONS:
                    files, folders, used, problems = open_partition(f, part).check()
                    print('%s: %s: %d files, %d folders, %d clusters' % (part, 'PROBLEMS' if problems else 'clean',
                                                                         files, folders, used))
                    for p in problems:
                        print('    ' + p)
                    status |= bool(problems)
                return status
            elif command == 'get':
                part, path = split(args[0])
                with open(args[1], 'wb') as out:
                    out.write(open_partition(f, part).read(path))
            else:
                part, path = split(args[1])
                with open(args[0], 'rb') as src:
                    data = src.read()
                v = open_partition(f, part, writable=True)
                first = v.write_file(path, data)
                v.flush()
                print('%s:%s: %d bytes from cluster %d (byte 0x%X of the image)' % (part, path, len(data), first,
                                                                                    v.offset(first) if first else 0))
        except FatxError as e:
            raise SystemExit('%s: %s' % (image, e))
    return 0


if __name__ == '__main__':
    sys.exit(main())
