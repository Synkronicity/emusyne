#!/usr/bin/env python3
"""An Xbox 360 gamer profile made for an emulated console, and put on its hard drive image.

A profile is an STFS package of type CON (Free60's STFS page, documentation only), made and signed
by the console that created it:
- the console's certificate from its keyvault (0x9C8) at 0x004, the package signature at 0x1AC:
  PKCS#1 v1.5 with SHA-1 over 0x22C-0x344 (the licenses, the header hash and its size), by the
  console's private key (keyvault 0x298), stored byte-reversed;
- the header hash at 0x32C: SHA-1 over 0x344 to the data's start (0xA000);
- the data from 0xA000: a level-0 hash table (and its unused twin) and 4 KB blocks, each block's
  SHA-1 in the table; the volume descriptor's top hash is the table's SHA-1;
- the file table in block 0; the Account file in block 1: 404 bytes, the account data (flags 1, the
  gamertag in UTF-16 at +8, the rest zero, as on profiles the owner's console made) behind an 8-byte
  confounder, RC4-encrypted under HMAC-SHA1 with the retail key 0x19 (a hypervisor constant, so
  profiles roam), the first 16 bytes that HMAC of the plain data.
Checked against two profiles from a real console: their hashes, signature and account HMAC verify
with the routines here (verify), and a package made here passes the same checks.

The profile's ID (its offline XUID): 0xE000 above, a 16-bit number, then 32 bits the console's
profiles share (both of a real console's do; the 1888 dashboard on the made-up console used
0x5AF96887 for its own). How those 32 bits are made is not known: --low32 sets them, and by default
they are 0x8D and the console ID's bits 4-27, the pattern of the real console's (a guess, which
XAM may not check). The device ID field is left zero (not known how a drive's is made).

The dashboard's own Create Profile writes a package this verifies in full, with the same certificate
this puts in; the 1888 XAM then refuses to sign it in ("Can't Sign In"), as it refuses this one:
the made-up console's certificate has no valid Microsoft signature.

Usage:
  x360_profile.py verify PACKAGE
  x360_profile.py make --inputs DIR --gamertag NAME [--number N] --out PACKAGE [--hdd IMAGE]
"""
import argparse
import hashlib
import hmac
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import x360_nand  # noqa: E402  (kv_decrypt)

ACCOUNT_KEY = bytes.fromhex('E1BC159C73B1EAE9AB3170F3AD47EBF3')  # retail XeKeys 0x19
DATA_BASE = 0xA000
BLOCK = 0x1000
PROFILE_TITLE = 0xFFFE07D1
CONTENT_PROFILE = 0x00010000
KV_CONSOLE_KEY, KV_CONSOLE_CERT = 0x298, 0x9C8
FAT_TIME = 0x35764000  # 2006-11-22 08:00 as a FAT date and time: a fixed stamp, so builds are equal


def rc4(key, data):
    s = list(range(256))
    j = 0
    for i in range(256):
        j = (j + s[i] + key[i % len(key)]) & 255
        s[i], s[j] = s[j], s[i]
    i = j = 0
    out = bytearray()
    for b in data:
        i = (i + 1) & 255
        j = (j + s[i]) & 255
        s[i], s[j] = s[j], s[i]
        out.append(b ^ s[(s[i] + s[j]) & 255])
    return bytes(out)


def account_decrypt(blob):
    """The plain account data (after the confounder) and whether its HMAC matches."""
    head = blob[:16]
    plain = rc4(hmac.new(ACCOUNT_KEY, head, hashlib.sha1).digest()[:16], blob[16:])
    return plain[8:], hmac.new(ACCOUNT_KEY, plain, hashlib.sha1).digest()[:16] == head


def account_encrypt(data, confounder=bytes(8)):
    plain = confounder + data
    head = hmac.new(ACCOUNT_KEY, plain, hashlib.sha1).digest()[:16]
    return head + rc4(hmac.new(ACCOUNT_KEY, head, hashlib.sha1).digest()[:16], plain)


def account_data(gamertag):
    data = bytearray(0x17C)
    data[0:4] = (1).to_bytes(4, 'big')
    name = gamertag.encode('utf-16-be')
    if len(name) > 30:
        raise ValueError('a gamertag is at most 15 characters')
    data[8:8 + len(name)] = name
    return bytes(data)


def xecrypt_bn(raw):
    """XeCrypt's big numbers: qwords, least significant first, each big-endian."""
    return sum(int.from_bytes(raw[i:i + 8], 'big') << (64 * (i // 8)) for i in range(0, len(raw), 8))


SHA1_DIGEST_INFO = bytes.fromhex('3021300906052b0e03021a05000414')


def pkcs1_sha1(digest, bytes_long):
    pad = bytes_long - 3 - len(SHA1_DIGEST_INFO) - len(digest)
    return b'\x00\x01' + b'\xff' * pad + b'\x00' + SHA1_DIGEST_INFO + digest


def cert_public(cert):
    exponent = struct.unpack('>I', cert[0x24:0x28])[0]
    return exponent, xecrypt_bn(cert[0x28:0xA8])


def block_offset(block, shift=1):
    """A data block's offset: the level-0 tables (two each, shift 1) every 0xAA blocks, the level-1
    every 0x70E4."""
    n = block + (((block + 0xAA) // 0xAA) << shift)
    if block >= 0xAA:
        n += ((block + 0x70E4) // 0x70E4) << shift
        if block >= 0x70E4:
            n += ((block + 0x4AF768) // 0x4AF768) << shift
    return DATA_BASE + n * BLOCK


def verify(pkg):
    """Each check's failure, or an empty list."""
    bad = []
    if pkg[:4] != b'CON ':
        bad.append('not a CON package')
    if hashlib.sha1(pkg[0x344:DATA_BASE]).digest() != pkg[0x32C:0x340]:
        bad.append('the header hash')
    exponent, n = cert_public(pkg[4:4 + 0x1A8])
    m = pow(int.from_bytes(pkg[0x1AC:0x22C][::-1], 'big'), exponent, n).to_bytes(128, 'big')
    if m != pkcs1_sha1(hashlib.sha1(pkg[0x22C:0x344]).digest(), 128):
        bad.append('the signature')
    vd = pkg[0x379:0x379 + 0x24]
    allocated = struct.unpack('>I', vd[28:32])[0]
    if allocated > 0xAA:
        bad.append('more than one level-0 hash table (not checked here)')
        return bad
    # Each table is kept twice; the descriptor's byte 2, bit 1, names the one in use.
    active = DATA_BASE + ((vd[2] >> 1) & 1) * BLOCK
    table = pkg[active:active + BLOCK]
    if hashlib.sha1(table).digest() != vd[8:28]:
        bad.append('the top hash')
    for b in range(allocated):
        if not table[0x18 * b + 20] & 0x80:
            continue  # a free block (status 0): not hashed
        o = block_offset(b)
        if hashlib.sha1(pkg[o:o + BLOCK]).digest() != table[0x18 * b:0x18 * b + 20]:
            bad.append('block %d hash' % b)
    return bad


def file_entry(name, start, blocks, size):
    e = bytearray(0x40)
    e[:len(name)] = name.encode('ascii')
    e[0x28] = 0x40 | len(name)  # contiguous
    e[0x29:0x2C] = blocks.to_bytes(3, 'little')
    e[0x2C:0x2F] = blocks.to_bytes(3, 'little')
    e[0x2F:0x32] = start.to_bytes(3, 'little')
    e[0x32:0x34] = b'\xff\xff'  # in the root
    e[0x34:0x38] = size.to_bytes(4, 'big')
    e[0x38:0x3C] = FAT_TIME.to_bytes(4, 'big')
    e[0x3C:0x40] = FAT_TIME.to_bytes(4, 'big')
    return bytes(e)


def build(kv_plain, gamertag, xuid, files=()):
    """The signed package: Account first, then `files` as (name, bytes), all contiguous."""
    cert = kv_plain[KV_CONSOLE_CERT:KV_CONSOLE_CERT + 0x1A8]
    contents = [('Account', account_encrypt(account_data(gamertag)))] + list(files)
    blocks = [bytearray(BLOCK)]  # the file table
    table = bytearray()
    for name, data in contents:
        start = len(blocks)
        count = (len(data) + BLOCK - 1) // BLOCK
        for i in range(count):
            blocks.append(bytearray(data[i * BLOCK:(i + 1) * BLOCK].ljust(BLOCK, b'\0')))
        table += file_entry(name, start, count, len(data))
    blocks[0][:len(table)] = table
    if len(blocks) > 0xAA:
        raise ValueError('more blocks than one hash table covers')
    hashes = bytearray(BLOCK)
    for b, data in enumerate(blocks):
        hashes[0x18 * b:0x18 * b + 20] = hashlib.sha1(data).digest()
        hashes[0x18 * b + 20] = 0x80  # allocated
        hashes[0x18 * b + 21:0x18 * b + 24] = b'\xff\xff\xff'
    pkg = bytearray(DATA_BASE + 2 * BLOCK + len(blocks) * BLOCK)
    pkg[0:4] = b'CON '
    pkg[4:4 + 0x1A8] = cert
    pkg[0x22C:0x234] = b'\xff' * 8  # the first license: everyone
    pkg[0x340:0x344] = (0x971A).to_bytes(4, 'big')  # the header's size (metadata version 2)
    pkg[0x344:0x348] = CONTENT_PROFILE.to_bytes(4, 'big')
    pkg[0x348:0x34C] = (2).to_bytes(4, 'big')
    pkg[0x360:0x364] = PROFILE_TITLE.to_bytes(4, 'big')
    pkg[0x36C:0x371] = cert[2:7]  # the console ID
    pkg[0x371:0x379] = xuid.to_bytes(8, 'big')
    vd = bytearray(0x24)
    vd[0] = 0x24
    vd[3:5] = (1).to_bytes(2, 'little')  # the file table: one block, block 0
    vd[8:28] = hashlib.sha1(hashes).digest()
    vd[28:32] = len(blocks).to_bytes(4, 'big')
    pkg[0x379:0x379 + 0x24] = vd
    name = gamertag.encode('utf-16-be')
    pkg[0x411:0x411 + len(name)] = name  # the display name (English)
    pkg[0x1711] = 0x40  # transfer flags, as the real profiles have them
    pkg[DATA_BASE:DATA_BASE + BLOCK] = hashes
    for b, data in enumerate(blocks):
        o = block_offset(b)
        pkg[o:o + BLOCK] = data
    pkg[0x32C:0x340] = hashlib.sha1(pkg[0x344:DATA_BASE]).digest()
    pkg[0x1AC:0x22C] = sign(kv_plain, hashlib.sha1(pkg[0x22C:0x344]).digest())
    return bytes(pkg)


def sign(kv_plain, digest):
    key = kv_plain[KV_CONSOLE_KEY:KV_CONSOLE_KEY + 0x1D0]
    count, exponent = struct.unpack('>II', key[:8])
    n = xecrypt_bn(key[16:16 + 8 * count])
    half = 8 * count // 2
    p = xecrypt_bn(key[16 + 8 * count:16 + 8 * count + half])
    q = xecrypt_bn(key[16 + 8 * count + half:16 + 8 * count + 2 * half])
    if p * q != n:
        raise ValueError('the keyvault console key: P x Q is not its modulus')
    d = pow(exponent, -1, (p - 1) * (q - 1))
    s = pow(int.from_bytes(pkcs1_sha1(digest, 8 * count), 'big'), d, n)
    return s.to_bytes(8 * count, 'big')[::-1]


def profile_xuid(cert, number, low32=None):
    """0xE000 above, `number` (16 bits) next, then `low32`, or 0x8D and the console ID's bits 4-27."""
    if low32 is None:
        console = int.from_bytes(cert[2:7], 'big')
        low32 = (0x8D << 24) | ((console >> 4) & 0xFFFFFF)
    return (0xE000 << 48) | ((number & 0xFFFF) << 32) | (low32 & 0xFFFFFFFF)


# ---------------------------------------------------------------- the drive's data partition

DATA_PARTITION = 0x130EB0000
CLUSTER = 0x4000


class Fatx:
    """A FATX volume in an image file, written in place (xbox360_hdd.cpp's layout)."""

    def __init__(self, f, start, size):
        self.f, self.start = f, start
        f.seek(start)
        head = f.read(16)
        if head[:4] != b'XTAF':
            raise ValueError('no FATX volume at %#x' % start)
        clusters = size // CLUSTER + 1
        self.width = 2 if clusters < 0xFFF0 else 4
        self.map_bytes = (clusters * self.width + 0xFFF) & ~0xFFF
        self.clusters = clusters

    def cluster_at(self, c):
        return self.start + 0x1000 + self.map_bytes + (c - 1) * CLUSTER

    def link(self, c, value=None):
        self.f.seek(self.start + 0x1000 + c * self.width)
        if value is None:
            return int.from_bytes(self.f.read(self.width), 'big')
        self.f.write(value.to_bytes(self.width, 'big'))

    def end(self):
        return (1 << (8 * self.width)) - 1

    def allocate(self, count):
        found = []
        c = 2
        while len(found) < count:
            if c >= self.clusters:
                raise ValueError('the volume is full')
            if self.link(c) == 0:
                found.append(c)
            c += 1
        for a, b in zip(found, found[1:] + [None]):
            self.link(a, b if b else self.end())
        return found

    def entries(self, c):
        self.f.seek(self.cluster_at(c))
        block = self.f.read(CLUSTER)
        for i in range(0, CLUSTER, 64):
            yield i, block[i:i + 64]

    def lookup(self, directory, name):
        for _, e in self.entries(directory):
            if e[0] == 0xFF or e[0] == 0:
                return None
            if e[0] != 0xE5 and e[2:2 + e[0]].decode('latin1').lower() == name.lower():
                return struct.unpack('>II', e[44:52])
        return None

    def add_entry(self, directory, name, attr, first, size):
        for i, e in self.entries(directory):
            if e[0] in (0xFF, 0, 0xE5):
                entry = bytearray(b'\xff' * 64)
                entry[0] = len(name)
                entry[1] = attr
                entry[2:2 + len(name)] = name.encode('ascii')
                entry[44:52] = struct.pack('>II', first, size)
                for k in (52, 56, 60):
                    entry[k:k + 4] = FAT_TIME.to_bytes(4, 'big')
                self.f.seek(self.cluster_at(directory) + i)
                self.f.write(entry)
                return
        raise ValueError('a full directory cluster (more clusters not done)')

    def mkdir(self, parent, name):
        found = self.lookup(parent, name)
        if found:
            return found[0]
        (c,) = self.allocate(1)
        self.f.seek(self.cluster_at(c))
        self.f.write(b'\xff' * CLUSTER)
        self.add_entry(parent, name, 0x10, c, 0)
        return c

    def write_file(self, parent, name, data):
        if self.lookup(parent, name):
            raise ValueError('%s exists already' % name)
        chain = self.allocate((len(data) + CLUSTER - 1) // CLUSTER)
        for i, c in enumerate(chain):
            self.f.seek(self.cluster_at(c))
            self.f.write(data[i * CLUSTER:(i + 1) * CLUSTER].ljust(CLUSTER, b'\0'))
        self.add_entry(parent, name, 0, chain[0], len(data))


def install(image, pkg, xuid):
    size = os.path.getsize(image) - DATA_PARTITION
    with open(image, 'r+b') as f:
        v = Fatx(f, DATA_PARTITION, size)
        d = v.mkdir(1, 'Content')
        d = v.mkdir(d, '%016X' % xuid)
        d = v.mkdir(d, '%08X' % PROFILE_TITLE)
        d = v.mkdir(d, '%08X' % CONTENT_PROFILE)
        v.write_file(d, '%016X' % xuid, pkg)


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest='cmd', required=True)
    v = sub.add_parser('verify')
    v.add_argument('package')
    m = sub.add_parser('make')
    m.add_argument('--inputs', required=True, help='an x360_inputs.py folder (kv.bin, cpu_key.txt)')
    m.add_argument('--gamertag', required=True)
    m.add_argument('--number', type=lambda s: int(s, 0), default=1)
    m.add_argument('--low32', type=lambda s: int(s, 0), help="the XUID's low 32 bits")
    m.add_argument('--out', required=True)
    m.add_argument('--hdd', help='a prepared hard drive image to put the profile on')
    args = ap.parse_args()
    if args.cmd == 'verify':
        pkg = open(args.package, 'rb').read()
        bad = verify(pkg)
        acc = None
        if not bad:
            entry = pkg[block_offset(0):block_offset(0) + 0x40]
            if entry[:7] == b'Account':
                start = int.from_bytes(entry[0x2F:0x32], 'little')
                blob = pkg[block_offset(start):block_offset(start) + 404]
                acc = account_decrypt(blob)[1]
        print('%s: %s%s' % (args.package, 'verified' if not bad else 'FAILED: ' + ', '.join(bad),
                            '' if acc is None else ', account HMAC ' + ('ok' if acc else 'BAD')))
        return 0 if not bad and acc is not False else 1
    cpu = bytes.fromhex(open(os.path.join(args.inputs, 'cpu_key.txt')).read().strip())
    kv, ok = x360_nand.kv_decrypt(open(os.path.join(args.inputs, 'kv.bin'), 'rb').read(), cpu)
    if not ok:
        print('kv.bin does not decrypt with cpu_key.txt')
        return 1
    xuid = profile_xuid(kv[KV_CONSOLE_CERT:KV_CONSOLE_CERT + 0x1A8], args.number, args.low32)
    pkg = build(kv, args.gamertag, xuid)
    bad = verify(pkg)
    if bad:
        print('the package made fails: ' + ', '.join(bad))
        return 1
    with open(args.out, 'wb') as f:
        f.write(pkg)
    print('profile %016X (%s): %d bytes, verified' % (xuid, args.gamertag, len(pkg)))
    if args.hdd:
        install(args.hdd, pkg, xuid)
        print('on %s: Content\\%016X\\FFFE07D1\\00010000\\%016X' % (args.hdd, xuid, xuid))
    return 0


if __name__ == '__main__':
    sys.exit(main())
