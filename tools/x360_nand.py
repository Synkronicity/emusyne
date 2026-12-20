#!/usr/bin/env python3
"""Inspect, take apart, build and re-key Xbox 360 NAND flash images.

usage: x360_nand.py inspect IMAGE [--key-1bl K] [--cpu-key K] [--full-ecc]
       x360_nand.py extract IMAGE DIR [--key-1bl K] [--cpu-key K]
       x360_nand.py build OUT [--key-1bl K] [--cb F --cd F --ce F ...] [--payload OFF:F]
       x360_nand.py full OUT BOOT --smc-config F
       x360_nand.py rekey IMAGE OUT --key-1bl K --cpu-key OLD --new-cpu-key NEW
       x360_nand.py wrap OUT PAYLOAD --name CB [--entry N] [--build N]
       x360_nand.py kv OUT --cpu-key K (--blank | --plain F | --from F --old-cpu-key K)
       x360_nand.py fuses OUT --cpu-key K [--console phat|slim|devkit]
       x360_nand.py cpukey (gen | check K)
       x360_nand.py selftest

Keys are 32 hex digits, or @FILE holding 16 raw bytes or the hex text. The 1BL key is not
included here; it comes from a console's boot ROM.

Where each fact comes from: the page ECC and spare-byte layouts follow libxenon; the flash
header, the SMC scrambling and the CB/CD/CE/CF/CG key chain follow Free60's imgbuild and wiki;
the keyvault wrapping and the CPU key's validity rule follow J-Runner. The reader has been run on
the XeLL images of J-Runner's package; it has not been run on a full console dump.
"""
import argparse
import hashlib
import hmac
import math
import os
import struct
import sys

PAGE, SPARE = 0x200, 0x10
RAW_PAGE = PAGE + SPARE
KV_BYTES = 0x4000
SMC_BYTES = 0x3000
FLASH_MAGIC = 0xFF4F


# ---------------------------------------------------------------- primitives

def rc4(key, data):
    s = list(range(256))
    j = 0
    for i in range(256):
        j = (j + s[i] + key[i % len(key)]) & 0xFF
        s[i], s[j] = s[j], s[i]
    out = bytearray(len(data))
    i = j = 0
    for n, byte in enumerate(data):
        i = (i + 1) & 0xFF
        j = (j + s[i]) & 0xFF
        s[i], s[j] = s[j], s[i]
        out[n] = byte ^ s[(s[i] + s[j]) & 0xFF]
    return bytes(out)


def hkey(secret, *parts):
    """The first 16 bytes of HMAC-SHA1 over the parts in order: every stage key is one."""
    h = hmac.new(secret, digestmod=hashlib.sha1)
    for part in parts:
        h.update(part)
    return h.digest()[:16]


def rotsum_sha(first, second):
    """XeCryptRotSumSha. Checked on stock stages: for 30 CB_A/CB_B pairs of J-Runner's package the
    digest of CB_B (its first 0x10 bytes, then 0x140 on) is the 20 bytes at 0x39C of CB_A."""
    mask = (1 << 64) - 1
    s = [0, 0, 0, 0]
    for buf in (first, second):
        for at in range(0, len(buf) & ~7, 8):
            q = int.from_bytes(buf[at:at + 8], 'big')
            s[1] = (s[1] + q) & mask
            if s[1] < q:
                s[0] = (s[0] + 1) & mask
            s[3] = (s[3] - q) & mask
            if s[3] > q:
                s[2] = (s[2] - 1) & mask
            s[1] = ((s[1] << 29) | (s[1] >> 35)) & mask
            s[3] = ((s[3] << 31) | (s[3] >> 33)) & mask
    block = b''.join(v.to_bytes(8, 'big') for v in s)
    h = hashlib.sha1()
    h.update(block + block + first + second)
    inverse = bytes(b ^ 0xFF for b in block)
    h.update(inverse + inverse)
    return h.digest()


# ---------------------------------------------------------------- boot-ROM signatures
#
# How CD 8192 checks CF against the boot ROM's RSA key, read from its code (0x1988 the check,
# 0x2760 the padded block, 0x1AD0 RotSumSha):
#   hash  = RotSumSha(CF[0:0x20], CF[0x330:size rounded to 16]), CF decrypted from 0x30 on
#   block = 224 zero bytes, 0x01, a 10-byte salt ("XBOX_ROM_6" for CF), H, 0xBC, where
#           H = SHA-1(8 zero bytes, hash, salt); the first 235 bytes RC4'd with H as the key,
#           then the top bit cleared; read as one big-endian number
#   check = s^e computed with Montgomery products and no conversion into Montgomery form, so the
#           result is s^e * R^-(e-1) mod n, R = 2^2048, and that must equal the block.
# The key and the signature are qword arrays, qword 0 the least significant, each big-endian.

CF_SIG_SALT = b'XBOX_ROM_6'
RSA_BITS = 2048


def bnqw_to_int(raw):
    return sum(int.from_bytes(raw[at:at + 8], 'big') << (64 * (at // 8)) for at in range(0, len(raw), 8))


def int_to_bnqw(value, qwords):
    return b''.join(((value >> (64 * i)) & ((1 << 64) - 1)).to_bytes(8, 'big') for i in range(qwords))


def sig_block(digest, salt):
    """The number a signature over digest must come to (XeCryptBnQwBeSigFormat, as CD builds it)."""
    block = bytearray(256)
    block[224] = 1
    block[225:235] = salt[:10]
    block[255] = 0xBC
    h = hashlib.sha1(bytes(8) + digest + salt[:10]).digest()
    block[235:255] = h
    block[:235] = rc4(h, bytes(block[:235]))
    block[0] &= 0x7F
    return int.from_bytes(block, 'big')


def sig_holds(sig, block, modulus, exponent):
    r_inverse = pow(1 << RSA_BITS, -(exponent - 1), modulus)
    return pow(sig, exponent, modulus) * r_inverse % modulus == block


def cf_signature(cf, key_1bl):
    """(signature, the block it must come to) for one CF as stored, or None if the key does not
    decrypt it to code."""
    size = struct.unpack_from('>L', cf, 12)[0]
    padded = (size + 0xF) & ~0xF
    if len(cf) < padded or padded < 0x340:
        return None
    key = hkey(key_1bl, cf[0x20:0x30])
    plain = cf[:0x30] + rc4(key, cf[0x30:padded])
    if entropy(plain[0x340:padded]) >= 7.5:
        return None
    return bnqw_to_int(plain[0x230:0x330]), sig_block(rotsum_sha(plain[:0x20], plain[0x330:padded]), CF_SIG_SALT)


def _gmp():
    """GMP through ctypes: an exponent of 65537 needs numbers of ~134 million bits."""
    import ctypes
    import ctypes.util
    for name in (ctypes.util.find_library('gmp'), '/opt/homebrew/lib/libgmp.10.dylib',
                 '/usr/local/lib/libgmp.10.dylib', 'libgmp.so.10'):
        if not name:
            continue
        try:
            return ctypes, ctypes.CDLL(name)
        except OSError:
            continue
    raise SystemExit('GMP is needed to find the key (brew install gmp, or the libgmp10 package)')


def rsa_modulus_from_signatures(pairs, exponent):
    """The modulus every (signature, block) pair was made with: the gcd of s^e - block * R^(e-1)
    over the pairs, small factors removed. Two or three pairs are enough."""
    ctypes, gmp = _gmp()

    class Mpz(ctypes.Structure):
        _fields_ = [('alloc', ctypes.c_int), ('size', ctypes.c_int), ('limbs', ctypes.c_void_p)]

    def make(value):
        z = Mpz()
        gmp.__gmpz_init_set_str(ctypes.byref(z), format(value, 'x').encode(), 16)
        return z

    def value(z):
        buf = ctypes.create_string_buffer(gmp.__gmpz_sizeinbase(ctypes.byref(z), 16) + 2)
        gmp.__gmpz_get_str(buf, 16, ctypes.byref(z))
        return int(buf.value, 16)

    acc = None
    for sig, block in pairs:
        t, u = make(sig), make(block)
        gmp.__gmpz_pow_ui(ctypes.byref(t), ctypes.byref(t), ctypes.c_ulong(exponent))
        gmp.__gmpz_mul_2exp(ctypes.byref(u), ctypes.byref(u), ctypes.c_ulong(RSA_BITS * (exponent - 1)))
        gmp.__gmpz_sub(ctypes.byref(t), ctypes.byref(t), ctypes.byref(u))
        if acc is None:
            acc = t
        else:
            gmp.__gmpz_gcd(ctypes.byref(acc), ctypes.byref(acc), ctypes.byref(t))
    n = value(acc)
    for p in range(2, 1 << 16):
        while n > 1 and n % p == 0:
            n //= p
    return n


def rsa_public_key(modulus, exponent):
    """XECRYPT_RSAPUB_2048 as CD reads it: qword count, exponent, a reserved qword, the modulus."""
    return struct.pack('>LLQ', RSA_BITS // 64, exponent, 0) + int_to_bnqw(modulus, RSA_BITS // 64)


def entropy(data):
    if not data:
        return 0.0
    counts = [0] * 256
    for b in data:
        counts[b] += 1
    total = len(data)
    return abs(sum(c / total * math.log2(c / total) for c in counts if c))


def read_file(path):
    with open(path, 'rb') as f:
        return f.read()


def parse_key(text, what='key'):
    if text is None:
        return None
    if text.startswith('@'):
        raw = read_file(text[1:])
        if len(raw) == 16:
            return raw
        text = raw.decode('ascii', 'replace')
    text = ''.join(text.split())
    try:
        key = bytes.fromhex(text)
    except ValueError:
        key = b''
    if len(key) != 16:
        raise SystemExit(f'{what}: expected 32 hex digits or @file of 16 bytes')
    return key


# ---------------------------------------------------------------- page ECC and spare bytes
# libxenon sfcx_calcecc_ex: a 26-bit code over 0x1066 bits (512 data bytes, 12 spare bytes and
# the low six bits of spare byte 12), each word inverted and taken least significant bit first.

ECC_POLY = 0x6954559


def _ecc_table():
    table = []
    for value in range(256):
        for _ in range(8):
            value = (value ^ ECC_POLY) >> 1 if value & 1 else value >> 1
        table.append(value)
    return table


_ECC_TABLE = _ecc_table()
_INVERT = bytes(b ^ 0xFF for b in range(256))


def ecc_serial(data, spare):
    """The reference loop, one bit at a time; the table form below must agree with it."""
    page = bytes(data) + bytes(spare)
    val = v = 0
    for i in range(0x1066):
        if not i & 31:
            v = ~int.from_bytes(page[i // 8:i // 8 + 4], 'little') & 0xFFFFFFFF
        val ^= v & 1
        v >>= 1
        if val & 1:
            val ^= ECC_POLY
        val >>= 1
    return ~val & 0x3FFFFFF


def ecc_value(data, spare):
    crc = 0
    table = _ECC_TABLE
    for byte in (bytes(data) + bytes(spare[:12])).translate(_INVERT):
        crc = table[(crc ^ byte) & 0xFF] ^ (crc >> 8)
    v = spare[12] ^ 0xFF
    for _ in range(6):
        crc ^= v & 1
        v >>= 1
        if crc & 1:
            crc ^= ECC_POLY
        crc >>= 1
    return ~crc & 0x3FFFFFF


def ecc_bytes(value, spare12):
    return bytes(((spare12 & 0x3F) | ((value << 6) & 0xC0), (value >> 2) & 0xFF,
                  (value >> 10) & 0xFF, (value >> 18) & 0xFF))


def ecc_stored_ok(data, spare):
    return ecc_bytes(ecc_value(data, spare), spare[12]) == bytes(spare[12:16])


# Spare layouts, libxenon's META_TYPE_0/1/2: 0 = small block before Jasper, 1 = Jasper 16 MB,
# 2 = large block (128 KiB blocks).
PAGES_PER_BLOCK = {0: 32, 1: 32, 2: 256}
_BLOCK_AT = {0: 0, 1: 1, 2: 1}       # low byte of the block number; the high byte follows it
_VALID_AT = {0: 5, 1: 5, 2: 0}
_SEQ_AT = {0: (2, 3, 4, 6), 1: (0, 3, 4, 6), 2: (5, 3, 4, 6)}


def spare_block(spare, meta):
    return spare[_BLOCK_AT[meta]] | (spare[_BLOCK_AT[meta] + 1] << 8)


def spare_valid(spare, meta):
    return spare[_VALID_AT[meta]] == 0xFF


def spare_sequence(spare, meta):
    return sum(spare[at] << (8 * n) for n, at in enumerate(_SEQ_AT[meta]))


def make_spare(data, meta, block, fs_type=0, fs_sequence=0):
    """A page's spare bytes: its block number, not bad, the file system's block type and sequence
    (Free60's NAND_File_System page; layout 0 only), and the ECC."""
    spare = bytearray(SPARE)
    spare[_BLOCK_AT[meta]] = block & 0xFF
    spare[_BLOCK_AT[meta] + 1] = (block >> 8) & 0xFF
    spare[_VALID_AT[meta]] = 0xFF
    if fs_type or fs_sequence:
        if meta != 0:
            raise SystemExit('file system spare fields are written for the small-block layout (0) only')
        for n, at in enumerate(_SEQ_AT[meta]):
            spare[at] = (fs_sequence >> (8 * n)) & 0xFF
        spare[12] = fs_type & 0x3F
    spare[12:16] = ecc_bytes(ecc_value(data, spare), spare[12])
    return bytes(spare)


def detect_meta(raw):
    """libxenon rawflash_checkImage_meta: block 0 and block 1 name themselves in their spare."""
    if len(raw) < 0x4410:
        return None
    first, second = raw[0x200:0x210], raw[0x4400:0x4410]
    if first[0] | (first[1] << 8) == 0 and first[5] == 0xFF and \
            second[0] | (second[1] << 8) == 1 and second[5] == 0xFF:
        return 0
    if first[1] | (first[2] << 8) == 0 and first[5] == 0xFF and \
            second[1] | (second[2] << 8) == 1 and second[5] == 0xFF:
        return 1
    if second[1] | (second[2] << 8) == 0 and second[0] == 0xFF and first[0] == 0xFF:
        return 2
    return None


class Image:
    """A flash image as logical bytes, with its spare bytes when the file carried them."""

    def __init__(self, data, spare=None, meta=None):
        self.data = bytearray(data)
        self.spare = bytearray(spare) if spare is not None else None
        self.meta = meta

    @property
    def pages(self):
        return len(self.data) // PAGE

    def page_spare(self, page):
        return self.spare[page * SPARE:(page + 1) * SPARE]

    @classmethod
    def load(cls, path):
        raw = read_file(path)
        if len(raw) >= RAW_PAGE and len(raw) % RAW_PAGE == 0:
            meta = detect_meta(raw)
            if meta is not None or ecc_stored_ok(raw[:PAGE], raw[PAGE:RAW_PAGE]):
                data, spare = bytearray(), bytearray()
                for at in range(0, len(raw), RAW_PAGE):
                    data += raw[at:at + PAGE]
                    spare += raw[at + PAGE:at + RAW_PAGE]
                return cls(data, spare, meta)
        if len(raw) % PAGE:
            raise SystemExit(f'{path}: {len(raw):#x} bytes is neither whole 0x200 pages nor '
                             f'whole 0x210 pages')
        return cls(raw)

    def raw_bytes(self, meta):
        """Every page with a spare naming its block: kept where the file had one and the data
        is unchanged, made afresh otherwise."""
        per_block = PAGES_PER_BLOCK[meta]
        out = bytearray()
        made = {}
        for page in range(self.pages):
            data = bytes(self.data[page * PAGE:(page + 1) * PAGE])
            block = page // per_block
            if self.spare is not None and self.meta == meta:
                spare = bytearray(self.page_spare(page))
                spare[12:16] = ecc_bytes(ecc_value(data, spare), spare[12])
            else:
                uniform = data.count(data[:1]) == PAGE
                spare = made.get((data[0], block)) if uniform else None
                if spare is None:
                    spare = make_spare(data, meta, block)
                    if uniform:
                        made[(data[0], block)] = spare
            out += data
            out += spare
        return bytes(out)

    def save(self, path, meta=None):
        with open(path, 'wb') as f:
            f.write(bytes(self.data) if meta is None else self.raw_bytes(meta))


# ---------------------------------------------------------------- flash header
# Free60 imgbuild's ">HHLLL64s5LLLLLLLL", with its 0x20712 split into slots and keyvault version.
# patch_slot_size and smc_config_offset are names from memory: imgbuild writes zero in both.

HEADER = struct.Struct('>HHHHLL64s16sLLHHLLLLL')
HEADER_FIELDS = ('magic', 'build', 'qfe', 'flags', 'cb_offset', 'cf1_offset', 'copyright',
                 'reserved', 'kv_length', 'patch_offset', 'patch_slots', 'kv_version',
                 'kv_offset', 'patch_slot_size', 'smc_config_offset', 'smc_length', 'smc_offset')
assert HEADER.size == 0x80


def parse_header(data):
    return dict(zip(HEADER_FIELDS, HEADER.unpack_from(data, 0)))


def make_header(**fields):
    values = dict(magic=FLASH_MAGIC, build=1888, qfe=0, flags=0, cb_offset=0x8000,
                  cf1_offset=0, copyright=b'', reserved=bytes(16), kv_length=KV_BYTES,
                  patch_offset=0, patch_slots=2, kv_version=0x0712, kv_offset=0x4000,
                  patch_slot_size=0, smc_config_offset=0, smc_length=SMC_BYTES, smc_offset=0x1000)
    values.update(fields)
    return HEADER.pack(*(values[name] for name in HEADER_FIELDS))


# ---------------------------------------------------------------- boot stages

STAGE = struct.Struct('>2sHHHLL')     # name, build, pairing, flags, entry, size; salt at 0x10
STAGE_IDS = {2: 'CB', 4: 'CD', 5: 'CE', 6: 'CF', 7: 'CG'}
SALT_AT = {'CF': 0x20}                # every other stage keeps its salt at 0x10
CB_HEADER = 0x140                     # 1BL: 0x20 header, pad, 0x100 signature at 0x40
CBB_HASH_IN_CBA = 0x39C               # Free60 CB_Code: CB_A's copy of CB_B's hash


class Stage:
    def __init__(self, name, offset, blob):
        self.name, self.offset, self.blob = name, offset, bytes(blob)
        (self.magic, self.build, self.pairing, self.flags,
         self.entry, self.size) = STAGE.unpack_from(blob, 0)
        self.kind = name[:2]

    @property
    def salt_at(self):
        return SALT_AT.get(self.kind, 0x10)

    @property
    def salt(self):
        return self.blob[self.salt_at:self.salt_at + 16]

    def describe(self):
        return (f'{self.name:5} at {self.offset:#08x}  {self.magic.decode("latin1")} build '
                f'{self.build:5}  entry {self.entry:#07x}  size {self.size:#07x}  '
                f'salt {self.salt.hex()}')


def walk_stages(data, offset, wanted, limit=None):
    """The stages laid end to end from offset, each padded to 16 bytes (imgbuild's walk)."""
    stages = []
    limit = len(data) if limit is None else min(limit, len(data))
    for _ in range(30):
        if offset + 0x20 > limit:
            break
        magic, _build, _pairing, _flags, _entry, size = STAGE.unpack_from(data, offset)
        ident = magic[1] & 0xF
        if magic[:1] not in (b'C', b'S') or ident not in wanted:
            break
        padded = (size + 0xF) & ~0xF
        if size < 0x20 or offset + padded > limit:
            break
        stages.append(Stage(STAGE_IDS[ident], offset, data[offset:offset + padded]))
        offset += padded
        if ident == max(wanted):
            break
    cbs = [s for s in stages if s.kind == 'CB']
    if len(cbs) == 2:
        cbs[0].name, cbs[1].name = 'CB_A', 'CB_B'
    return stages


def stage_crypt(blob, salt_at, key, first_bytes):
    """RC4 over everything after the salt, with first_bytes put where the salt sits."""
    return blob[:salt_at] + first_bytes + rc4(key, blob[salt_at + 16:])


def looks_decrypted(stage, plain):
    """Code is far from random. CE and CG are compressed, so they cannot be judged this way."""
    if stage.kind in ('CE', 'CG'):
        return None
    return entropy(plain[stage.salt_at + 16:]) < 7.5


# CB_B's key, as CB_A makes it (CB_A 1942 0x898-0x924): HMAC(CB_A's key, CB_B's salt, the CPU key),
# and where CB_A has flag 0x1000 (CB_A 1942's 0x1800; 9188's 0x0800 has not) CB_A's first 16 bytes
# after those, its flags (bytes 6-7) zeroed.
def cb_b_key(cb_a_key, cb_a_head, salt, cpu_key):
    parts = [salt, cpu_key or bytes(16)]
    if struct.unpack_from('>H', cb_a_head, 6)[0] & 0x1000:
        parts.append(bytes(cb_a_head[:6]) + bytes(2) + bytes(cb_a_head[8:16]))
    return hkey(cb_a_key, *parts)


def decrypt_chain(stages, key_1bl, cpu_key=None):
    """Each stage's plain form (its key where its salt was) and how its key was made.

    CB: HMAC(1BL key, salt). CB_B: HMAC(CB_A key, salt + CPU key). CD and CE: HMAC(previous
    stage's key, salt); cb_b_key for a CB_A with flag 0x1000; a paired CD of build 1920 or later then takes HMAC(CPU key, that), which
    imgbuild has commented out for its zero-paired images, so both are tried. CF: HMAC(1BL key,
    salt at 0x20). CG: HMAC(the 16 bytes at 0x330 of the plain CF, salt).
    """
    out = {}
    previous = None
    cf_plain = None
    cb_a_head = bytes(16)
    for stage in stages:
        note = ''
        if looks_decrypted(stage, stage.blob):
            # A glitch image keeps its patched CD unencrypted: its patched CB_B does not decrypt it.
            out[stage.name] = (stage.blob, None, 'stored unencrypted')
            if stage.kind == 'CF':
                cf_plain = stage.blob
            continue
        if stage.name in ('CB', 'CB_A'):
            key = hkey(key_1bl, stage.salt)
            cb_a_head = bytes(stage.blob[:16])
        elif stage.name == 'CB_B':
            key = cb_b_key(previous, cb_a_head, stage.salt, cpu_key)
            note = 'CPU key mixed in' if cpu_key else 'CPU key taken as zero'
        elif stage.kind == 'CD':
            key = hkey(previous, stage.salt)
            plain = stage_crypt(stage.blob, 0x10, key, key)
            if cpu_key and not looks_decrypted(stage, plain):
                mixed = hkey(cpu_key, key)
                if looks_decrypted(stage, stage_crypt(stage.blob, 0x10, mixed, mixed)):
                    key, note = mixed, 'CPU key mixed in'
        elif stage.kind == 'CE':
            key = hkey(previous, stage.salt)
        elif stage.kind == 'CF':
            key = hkey(key_1bl, stage.salt)
        else:
            key = hkey(cf_plain[0x330:0x340], stage.salt)
        plain = stage_crypt(stage.blob, stage.salt_at, key, key)
        if stage.kind == 'CF':
            cf_plain = plain
        else:
            previous = key
        out[stage.name] = (plain, key, note)
    return out


def check_1bl_header(stage):
    """The header tests Free60's 1bl_Code page lists, without the RSA signature."""
    problems = []
    if int.from_bytes(stage.magic, 'big') & 0xFFF != 0x342:
        problems.append('magic is not ?B')
    if stage.size < 0x264 or stage.size - 0x264 > 0xBD9C:
        problems.append(f'size {stage.size:#x} is outside 0x264..0xC000')
    if stage.entry & 3:
        problems.append('entry is not a multiple of 4')
    if stage.entry < 0x264:
        problems.append('entry is below 0x264 (0x3B8 on a slim)')
    if stage.entry >= stage.size & ~3:
        problems.append('entry is past the end')
    if stage.offset & 0xF:
        problems.append('offset is not a multiple of 16')
    return problems


def wrap_stage(payload, name, build=1, entry=None, pairing=0, flags=0):
    """A plain stage container round a payload: header, zero up to entry, then the payload."""
    header = {'CB': 0x3C0, 'CF': 0x340}.get(name[:2], 0x20)
    entry = header if entry is None else entry
    if entry < 0x20 or entry & 3:
        raise SystemExit('entry must be a multiple of 4, at or past 0x20')
    size = entry + len(payload)
    blob = STAGE.pack(name[:2].encode(), build, pairing, flags, entry, size)
    blob += bytes(entry - len(blob)) + payload
    return blob + bytes(-len(blob) % 16)


# ---------------------------------------------------------------- SMC and keyvault

def smc_crypt(data, decrypt):
    """imgbuild's SMC scrambling: each byte is XORed with a rolling key that the cipher byte feeds."""
    key = [0x42, 0x75, 0x4E, 0x79]
    out = bytearray(len(data))
    for i, byte in enumerate(data):
        result = byte ^ (key[i & 3] & 0xFF)
        cipher = byte if decrypt else result
        mod = cipher * 0xFB
        out[i] = result
        key[(i + 1) & 3] += mod
        key[(i + 2) & 3] += mod >> 8
    return bytes(out)


KV_VERSION = b'\x07\x12'


def kv_digest(plain, cpu_key):
    return hkey(cpu_key, plain[16:], KV_VERSION)


def kv_decrypt(blob, cpu_key):
    """J-Runner's decryptkv and encryptkv_hmac: the first 16 bytes are an HMAC of the plain rest
    plus the bytes 07 12, and they key the RC4 over the rest. Returns the plain keyvault and
    whether that HMAC matches."""
    plain = blob[:16] + rc4(hkey(cpu_key, blob[:16]), blob[16:])
    return plain, kv_digest(plain, cpu_key) == blob[:16]


def kv_encrypt(plain, cpu_key):
    digest = kv_digest(plain, cpu_key)
    return digest + rc4(hkey(cpu_key, digest), plain[16:])


# A provisioned console's keyvault, made here: no real console's. The 1888 hypervisor (HV 0x8410)
# walks XeKeys 0-56 by its own tables (sizes at HV 0x10118, offsets from KV +0x18 at HV 0x10208)
# and calls the console manufacturing unless every key not marked skipped (18-56) holds a non-zero
# byte; a manufacturing console loads only images flagged manufacturing-aware (HV 0x3264: XEX
# image flags & 6 above 2), which the dashboard is not. These are those 39 keys, as (offset, size):
KV_PROVISIONED = ([(0x90, 16), (0xA0, 16), (0xB0, 12), (0xBC, 12), (0xC8, 2), (0xD0, 16), (0xE0, 16), (0xF0, 16),
                   (0x100, 16), (0x110, 24)] + [(0x128 + 16 * n, 16) for n in range(23)] +
                  [(0x298, 0x1D0), (0x468, 0x390), (0x7F8, 0x1D0), (0x9C8, 0x1A8), (0xB70, 0x1388), (0x1EF8, 0x2108)])
# What some of them hold (Free60's KeyVault page, documentation only): the console's and the
# motherboard's serial numbers (ASCII), the game region (0x00FF, North America), the console's,
# XEIKA's and Cardea's RSA private keys (1024, 2048 and 1024 bits) and the console certificate.
KV_CONSOLE_SERIAL, KV_MOBO_SERIAL, KV_REGION = 0xB0, 0xBC, 0xC8
KV_CONSOLE_KEY, KV_XEIKA_KEY, KV_CARDEA_KEY, KV_CONSOLE_CERT = 0x298, 0x468, 0x7F8, 0x9C8
KV_REGION_NORTH_AMERICA = 0x00FF
KV_RSA_EXPONENT = 0x10001  # a choice: no source gives the console keys' exponent


def _probable_prime(rng, bits):
    while True:
        n = rng.getrandbits(bits) | (1 << (bits - 1)) | 1
        if all(n % p for p in (3, 5, 7, 11, 13, 17, 19, 23, 29, 31, 37)) and all(
                pow(rng.randrange(2, n - 1), n - 1, n) == 1 for _ in range(24)):
            if (n - 1) % KV_RSA_EXPONENT:
                return n


def _xecrypt_bn(value, qwords):
    """XeCrypt's big numbers: qwords, least significant first, each big-endian."""
    return b''.join(((value >> (64 * i)) & (2 ** 64 - 1)).to_bytes(8, 'big') for i in range(qwords))


def kv_rsa_private(rng, bits):
    """XECRYPT_RSAPRV: qword count, public exponent, 8 reserved bytes, then the modulus, P, Q, the
    two CRT exponents and Q's inverse mod P. Returns the record and the modulus."""
    while True:
        p, q = _probable_prime(rng, bits // 2), _probable_prime(rng, bits // 2)
        if p != q and (p * q).bit_length() == bits:
            break
    if p < q:
        p, q = q, p
    n, d = p * q, pow(KV_RSA_EXPONENT, -1, (p - 1) * (q - 1))
    cqw = bits // 64
    record = (cqw.to_bytes(4, 'big') + KV_RSA_EXPONENT.to_bytes(4, 'big') + bytes(8) + _xecrypt_bn(n, cqw) +
              b''.join(_xecrypt_bn(x, cqw // 2) for x in (p, q, d % (p - 1), d % (q - 1), pow(q, -1, p))))
    return record, n


def kv_synthetic(seed):
    """A plain keyvault for a made-up retail console, from `seed`: every key the hypervisor checks
    filled. The console certificate (Free60's layout: size, console ID, part number, privileges,
    console type 2 = retail, manufacturing date, exponent, modulus, signature) carries the console
    key's public half; its signature is random, as only Microsoft could make one."""
    import random
    rng = random.Random(seed)
    kv = bytearray(KV_BYTES)
    for offset, size in KV_PROVISIONED:
        kv[offset:offset + size] = bytes(rng.randrange(1, 256) for _ in range(size))
    kv[0x10:0x18] = rng.randbytes(8)  # the confounder
    kv[0x18] = 0  # manufacturing mode: off
    digits = lambda n: ''.join(rng.choice('0123456789') for _ in range(n)).encode()
    kv[KV_CONSOLE_SERIAL:KV_CONSOLE_SERIAL + 12] = digits(12)
    kv[KV_MOBO_SERIAL:KV_MOBO_SERIAL + 12] = digits(12)
    kv[KV_REGION:KV_REGION + 2] = KV_REGION_NORTH_AMERICA.to_bytes(2, 'big')
    console, modulus = kv_rsa_private(rng, 1024)
    kv[KV_CONSOLE_KEY:KV_CONSOLE_KEY + len(console)] = console
    for offset, bits in ((KV_XEIKA_KEY, 2048), (KV_CARDEA_KEY, 1024)):
        record, _ = kv_rsa_private(rng, bits)
        kv[offset:offset + len(record)] = record
    cert = (0x1A8.to_bytes(2, 'big') + rng.randbytes(5) + b'X800001-001' + bytes(4) + bytes(2) +
            (2).to_bytes(4, 'big') + b'11-22-05' + KV_RSA_EXPONENT.to_bytes(4, 'big') + _xecrypt_bn(modulus, 16) +
            bytes(rng.randrange(1, 256) for _ in range(256)))
    assert len(cert) == 0x1A8
    kv[KV_CONSOLE_CERT:KV_CONSOLE_CERT + 0x1A8] = cert
    return bytes(kv)


def kv_unprovisioned(plain):
    """The first key the 1888 hypervisor finds empty, as (offset, size), or None: provisioned."""
    for offset, size in KV_PROVISIONED:
        if not any(plain[offset:offset + size]):
            return offset, size
    return None


# ---------------------------------------------------------------- CPU key and fuses

def cpu_key_ecd(key):
    """The key with its last 22 bits recomputed from the first 106. Follows CalculateCPUKeyECD in
    J-Runner with Extras (MIT; copyright Nick Stefanou, Josh Davidson, Mena Azer and other J-Runner
    developers; the notice is in NOTICES.md), whose VerifyKey also wants exactly 53 of those 106 bits
    set: cpu_key_problems."""
    key = bytearray(key)
    acc1 = acc2 = 0
    for n in range(0x80):
        byte = key[n >> 3]
        bit = (byte >> (n & 7)) & 1
        if n < 0x6A:
            acc1 ^= bit
            if acc1 & 1:
                acc1 ^= 0x360325
            acc2 ^= bit
        elif n < 0x7F:
            if bit != (acc1 & 1):
                key[n >> 3] = byte ^ (1 << (n & 7))
            acc2 ^= acc1 & 1
        elif bit != acc2:
            key[15] = byte ^ 0x80
        acc1 >>= 1
    return bytes(key)


def cpu_key_weight(key):
    return sum(bin(b).count('1') for b in key[:13]) + bin(key[13] & 3).count('1')


def cpu_key_problems(key):
    problems = []
    if cpu_key_weight(key) != 53:
        problems.append(f'{cpu_key_weight(key)} of its first 106 bits are set, not 53')
    if cpu_key_ecd(key) != bytes(key):
        problems.append('its last 22 bits are not the check bits of the rest')
    return problems


def cpu_key_generate(seed=None):
    """A well-formed key by that rule. The default is fixed, so every image built here shares it."""
    import random
    rng = random.Random(0x360 if seed is None else seed)
    ones = set(rng.sample(range(106), 53))
    key = bytearray(16)
    for n in ones:
        key[n >> 3] |= 1 << (n & 7)
    return cpu_key_ecd(key)


CONSOLE_LINE = {'phat': '0F0F0F0F0F0F0FF0', 'slim': '0F0F0F0F0F0FF0F0',
                'devkit': '0F0F0F0F0F0F0F0F', 'testkit': '0F0F0F0F0F0FF00F'}


def counter_lines(count, lines):
    digits = ('F' * count).ljust(16 * lines, '0')
    if len(digits) > 16 * lines:
        raise SystemExit('counter is too large for its fuse lines')
    return [digits[n * 16:(n + 1) * 16] for n in range(lines)]


# Fuse line 2, CB's lock-down: CB and the hypervisor take its count as the place of its last burned
# digit (16 less its trailing zero digits); CB_B 1942 (0x3D1C-0x3DC8) wants it to be CB's own value
# or one its mask allows (CB+0x3B2: bit n-1 for value n; 1942's 0x0523, values 1, 2, 6, 9 and 11),
# and on a console of type 1 (phat) digits 3, 4, 6 and 7 unburned. So each CB update burns the one
# digit of its value: lock-down n is digit n-1.
def cb_fuse_line(burned):
    digits = ['0'] * 16
    for value in burned:
        if not 1 <= value <= 16:
            raise SystemExit(f'a CB lock-down value of {value} has no digit in fuse line 2')
        digits[value - 1] = 'F'
    return ''.join(digits)


def fuse_lines(cpu_key, console='phat', cb_ldv=0, update_ldv=0, cb_burned=None):
    """The twelve lines of Free60's Fusesets page. Line 00 is that page's sample value; each
    lockdown count is taken as one F digit per update, as its 'FFFF000000000000 (4 updates)'. With
    cb_burned (the CB lock-down values burned), line 2 is cb_fuse_line's instead of cb_ldv F digits."""
    high, low = cpu_key[:8].hex().upper(), cpu_key[8:].hex().upper()
    line2 = [cb_fuse_line(cb_burned)] if cb_burned else counter_lines(cb_ldv, 1)
    return (['C0FFFFFFFFFFFFFF', CONSOLE_LINE[console]] + line2 +
            [high, high, low, low] + counter_lines(update_ldv, 5))


# ---------------------------------------------------------------- building

# CB's pairing data (CB 1888, CB+0x3AC0): the 32 bytes at CB+0x20, which the boot ROM hands CB in
# r27-r30. All zero (a zero-paired CB) CB passes on flag 1, which the 1888 hypervisor (HV 0x8358)
# takes for a console still in manufacturing: only manufacturing images load. Otherwise CB+0x30
# must be the first 16 bytes of HMAC-SHA1(CPU key, CB+0x10, CB+0x20..0x2F, the rotate-sum of the
# flash's SMC image as stored, 0x3000 bytes from the header's SMC offset), or CB panics A4 (CB
# 0x3D38-0x3DF8; the rotate-sum is CB 0x4E88). CB+0x10 by then holds CB's key, not its salt: the
# boot ROM writes the key there. A factory writes this when it pairs a console. CB copies CB+0x20
# to CD+0x20, and CD 1888 wants byte 3 of it to be the update sequence, fuse lines 7-11's count.
def cb_pairing(cpu_key, cb_key, nonce, smc_stored):
    if len(smc_stored) != 0x3000:
        raise SystemExit('CB pairing covers a 0x3000-byte SMC image')
    s0 = s1 = 0
    mask = 2 ** 64 - 1
    rotl = lambda v, n: ((v << n) | (v >> (64 - n))) & mask
    for (word,) in struct.iter_unpack('>I', smc_stored):
        s0 = rotl((s0 + word) & mask, 29)
        s1 = rotl((s1 - word) & mask, 31)
    rotsum = s0.to_bytes(8, 'big') + s1.to_bytes(8, 'big')
    return nonce + hkey(cpu_key, cb_key, nonce, rotsum)


# An update's CF paired to one console, as CD 1888 checks it (CD 0x5A8-0x880, called from 0xD44 for
# each of the two slots, 64 KiB apart from the header's patch offset, the one with the higher target
# version first). CF+0x10 is the base version it patches (build << 16 | QFE; the kernel CE unpacked
# at 0 must be it) and CF+0x14 the target. CD decrypts CF with HMAC(1BL key, CF+0x20) and leaves
# that key at CF+0x20, checks the boot ROM's signature over CF's first 0x20 bytes and everything
# from 0x330, then: CF+0x220 must be the first 16 bytes of HMAC-SHA1(CPU key, CF[0:0x220] as it
# then is), CF+0x21B the slot's index, and CF+0x21C CB's pairing word (CB+0x20, handed to CD+0x20)
# with its low byte replaced by the update sequence in fuse lines 7-11 (CD 0x890). A CF with flag
# 0x4000 may instead hold that word plus one: an update installed but its fuse not yet burned.
# None of this is under the signature: an update installer writes it, and also CF+0x30 (CF 17559
# 0x3E8-0x570): where CG goes on past the slot. CF reads the flash header's slot size (+0x70; 0 is
# 64 KiB), takes what of CG fits in the slot after CF, then a big-endian 16-bit count of 16 KiB
# blocks at CF+0x30 and that many block numbers after it, the rest of CG in their order.
def pair_cf(stored, key_1bl, cpu_key, slot, word, cg_blocks=()):
    salt = bytes(stored[0x20:0x30])
    key = hkey(key_1bl, salt)
    plain = bytearray(stage_crypt(bytes(stored), 0x20, key, key))
    listed = struct.pack(f'>{len(cg_blocks) + 1}H', len(cg_blocks), *cg_blocks)
    if len(listed) > 0x1E0:
        raise SystemExit(f'{len(cg_blocks)} CG blocks are more than CF+0x30 can list')
    plain[0x30:0x30 + len(listed)] = listed
    plain[0x21B] = slot
    plain[0x21C:0x220] = struct.pack('>L', word)
    plain[0x220:0x230] = hkey(cpu_key, bytes(plain[:0x220]))
    return stage_crypt(bytes(plain), 0x20, key, salt)


def update_pair(blob):
    """(CF, CG) as an update stores them, CF first and CG at the next 16 bytes (xboxupd.bin), CG
    as long as CF+0x1C says (CF copies that much)."""
    magic, _build, _qfe, _flags, _entry, size = STAGE.unpack_from(blob, 0)
    if magic != b'CF':
        raise SystemExit('the update does not start with a CF')
    at = (size + 0xF) & ~0xF
    cg_span = struct.unpack_from('>L', blob, 0x1C)[0]
    cg_magic = blob[at:at + 2]
    if cg_magic != b'CG' or at + cg_span > len(blob):
        raise SystemExit(f'no CG of {cg_span:#x} bytes after the CF at {at:#x}')
    return bytes(blob[:size]), bytes(blob[at:at + cg_span])


def build_image(key_1bl=None, cpu_key=None, stages=None, smc=None, kv=None, payloads=(),
                megabytes=16, zero_pair=True, salt=bytes(16), copyright=None, fill=0xFF, pair_cb=None,
                update=None, update_ldv=0):
    """imgbuild's layout: header, SMC at 0x1000, keyvault at 0x4000, CB/CD/CE from 0x8000, the
    update pair at the next 16 KiB boundary, then whatever payloads were asked for. pair_cb, 16
    bytes, pairs CB to the CPU key and the SMC image (cb_pairing) in place of zero pairing.
    update, an update's CF and CG as stored (xboxupd.bin), goes in the first update slot, its CF
    paired to the CPU key, CB's pairing and the update sequence update_ldv (pair_cf)."""
    stages = dict(stages or {})
    smc_stored = smc_crypt((smc or b'').ljust(SMC_BYTES, b'\0')[:SMC_BYTES], False)
    if pair_cb is not None and (not cpu_key or len(pair_cb) != 16):
        raise SystemExit('pairing CB needs the CPU key and 16 bytes')
    image = bytearray([fill]) * (megabytes << 20)
    placed = []

    def put(offset, blob, what):
        if offset + len(blob) > len(image):
            raise SystemExit(f'{what} does not fit at {offset:#x}')
        for start, end, other in placed:
            if offset < end and start < offset + len(blob):
                raise SystemExit(f'{what} at {offset:#x} overlaps {other}')
        image[offset:offset + len(blob)] = blob
        placed.append((offset, offset + len(blob), what))

    if stages and key_1bl is None:
        raise SystemExit('boot stages need --key-1bl')
    offset = 0x8000
    previous = None
    default_salt = salt
    for name in ('CB', 'CB_A', 'CB_B', 'CD', 'CE'):
        plain = stages.get(name)
        if plain is None:
            continue
        # A stage keeps its own salt where it has one: the stage before checks a hash that covers
        # it (CD 1888 panics 0xB3 on a CE whose salt was cleared).
        salt = plain[0x10:0x20] if any(plain[0x10:0x20]) else default_salt
        if name in ('CB', 'CB_A'):
            key = hkey(key_1bl, salt)
            # A split CB's pairing is CB_B's (it hands CB_B+0x20 to CD+0x20); CB_A's stays zero.
            if pair_cb is not None and name == 'CB':
                plain = plain[:0x20] + cb_pairing(cpu_key, key, pair_cb, smc_stored) + plain[0x40:]
            elif zero_pair or pair_cb is not None:
                plain = plain[:0x20] + bytes(0x20) + plain[0x40:]
        elif name == 'CB_B':
            key = cb_b_key(previous, stages['CB_A'], salt, cpu_key)
            # CB_B 1942 copies its +0x20 to CD+0x20, where CD's update check finds the pairing word
            # (pair_cf); whether it checks +0x30 as CB 1888 does is not known, so it is made the same.
            if pair_cb is not None:
                plain = plain[:0x20] + cb_pairing(cpu_key, key, pair_cb, smc_stored) + plain[0x40:]
        else:
            key = hkey(previous, salt)
            if name == 'CD' and cpu_key and not zero_pair and 'CB_B' not in stages:
                key = hkey(cpu_key, key)
        previous = key
        blob = stage_crypt(plain, 0x10, key, salt)
        put(offset, blob, name)
        offset += len(blob)
    base_size = (offset + 0x3FFF) & ~0x3FFF
    salt = default_salt
    if update is not None:
        if pair_cb is None or 'CF' in stages:
            raise SystemExit('an update needs a paired CB (--pair-cb) and no --cf/--cg')
        cf, cg = update_pair(update)
        word = int.from_bytes(pair_cb[:3], 'big') << 8 | update_ldv
        # 64 KiB slots, as CD 1888 has them: what of CG does not fit after CF goes in whole
        # blocks past both slots, listed at CF+0x30.
        cf_span = (len(cf) + 0xF) & ~0xF
        first = min(len(cg), UPDATE_SLOT - cf_span)
        blocks = []
        at = base_size + UPDATE_SLOTS
        for start in range(first, len(cg), SMALL_BLOCK):
            put(at, cg[start:start + SMALL_BLOCK], f'CG block {len(blocks)}')
            blocks.append(at // SMALL_BLOCK)
            at += SMALL_BLOCK
        put(base_size, pair_cf(cf, key_1bl, cpu_key, 0, word, blocks), 'CF')
        put(base_size + cf_span, cg[:first], 'CG')
    if 'CF' in stages:
        plain = stages['CF']
        if zero_pair:
            plain = plain[:0x21C] + bytes(4) + plain[0x220:]
        cf = stage_crypt(plain, 0x20, hkey(key_1bl, salt), salt)
        put(base_size, cf, 'CF')
        if 'CG' in stages:
            cg = stage_crypt(stages['CG'], 0x10, hkey(plain[0x330:0x340], salt), salt)
            put(base_size + len(cf), cg, 'CG')
    put(0x1000, smc_stored, 'SMC')
    put(0x4000, (kv or b'').ljust(KV_BYTES, b'\0')[:KV_BYTES], 'keyvault')
    for at, blob, what in payloads:
        put(at, blob, what)
    if copyright is None:
        build = STAGE.unpack_from(stages['CB'] if 'CB' in stages else stages.get('CB_A', bytes(16)), 0)[1]
        copyright = b'zeropair image, emusyne x360_nand, CB=%d' % build
    # With no update pair the slot offsets are 0, which CD 1888 takes from a manufacturing CB (flag
    # 1) and boots CE alone; from a paired CB it reads the two update slots (CD 0x04000C14), whose
    # offset must be 16 KiB-aligned, past CE and leave UPDATE_SLOTS bytes in the flash (else panic
    # B5): empty, erased ones are a console with no update yet.
    slot = base_size if 'CF' in stages or update is not None or pair_cb is not None else 0
    header = make_header(cf1_offset=slot, patch_offset=slot, copyright=copyright[:64])
    put(0, header.ljust(0x200, b'\0'), 'header')
    return Image(image)


# A whole 16 MB small-block flash, as xeBuild writes one: the boot image at the start, the four
# config blocks just below the 32 reserved blocks at the top (libxenon's size_usable_fs, 0x3E0 of
# 0x400 blocks; the config blocks 0x3DC-0x3DF, the 4532 kernel's first logical read there is block
# 0x3DD), filled from xeBuild's donor smc_config (64 KiB, four blocks), and every other page 0xFF.
# Every page carries spare bytes naming its block, as an image whose ECC is added over the whole of
# it does (raw_bytes); an erased block on a real part would read 0xFF spare bytes too, and what the
# kernel does with one is not known.
SMALL_BLOCK = 0x4000
CONFIG_BLOCKS, RESERVED_BLOCKS = 4, 0x20


# The flash file system (Free60's NAND_File_System; RGBuild's NAND/FileSystem.cs and build360's
# pkg/nand/filesystem.go, documentation only): files in whole 16 KiB blocks, chained through a block
# map, listed in a root block whose spare bytes give it type 0x30 and a sequence (the highest is
# current). The root block's pages alternate: even pages 256 big-endian block map entries each
# (0x1FFE free, 0x1FFB reserved, 0x1FFF a chain's last block and the root's own, else a file's next
# block), odd pages 16 entries of 0x20 bytes (the name in 0x16 bytes, the first block, the size, a
# DOS time stamp; all big-endian). Free is 0x1FFE: the 1888 and 4532 kernels' drivers count every
# other entry, masked to 13 bits, as a block in use (1888 0x800769BC), and RGBuild agrees; build360
# writes 0, which makes them count every block used and their free count underflow.
FS_ROOT_TYPE = 0x30
FS_FREE, FS_RESERVED, FS_LAST = 0x1FFE, 0x1FFB, 0x1FFF


def strip_updates(boot):
    """The boot image up to its base kernel: the update slot (CF, CG) and anything after it (XeLL)
    cut off, and the header's slot offsets zeroed."""
    header = parse_header(boot.data)
    end = header['cf1_offset']
    if not 0 < end < len(boot.data):
        raise SystemExit('the boot image has no update slot to cut off')
    data = bytearray(boot.data[:end])
    fields = dict(header)
    fields.update(cf1_offset=0, patch_offset=0)
    data[0:HEADER.size] = make_header(**{k: fields[k] for k in HEADER_FIELDS})
    spare = bytearray(boot.spare[:end // PAGE * SPARE]) if boot.spare is not None else None
    if spare is not None:
        spare[0:SPARE] = make_spare(bytes(data[0:PAGE]), 0, 0)
    return Image(data, spare, boot.meta)


def file_system(files, first_block, last_block, reserved_blocks):
    """(the root block's bytes, {block: data}) for files [(name, bytes)] placed from first_block up
    to last_block (exclusive); the root takes the next block after the files."""
    block_map = [FS_FREE] * (SMALL_BLOCK // PAGE // 2 * 256)
    for b in reserved_blocks:
        block_map[b] = FS_RESERVED
    entries = []
    blocks = {}
    nxt = first_block
    for name, body in files:
        raw = name.encode('ascii')
        if len(raw) > 0x16:
            raise SystemExit(f'{name}: a file name longer than 0x16 bytes')
        count = (len(body) + SMALL_BLOCK - 1) // SMALL_BLOCK
        if nxt + count + 1 > last_block:
            raise SystemExit(f'{name}: the file system is full')
        chain = list(range(nxt, nxt + count))
        for i, b in enumerate(chain):
            blocks[b] = body[i * SMALL_BLOCK:(i + 1) * SMALL_BLOCK].ljust(SMALL_BLOCK, b'\xff')
            block_map[b] = chain[i + 1] if i + 1 < count else FS_LAST
        nxt += count
        first = chain[0] if chain else FS_LAST
        entries.append(raw.ljust(0x16, b'\0') + struct.pack('>HII', first, len(body), 0))
    if len(entries) > SMALL_BLOCK // PAGE // 2 * 16:
        raise SystemExit('more files than the root block lists')
    root_block = nxt
    block_map[root_block] = FS_LAST
    pages = []
    for page in range(SMALL_BLOCK // PAGE):
        if page % 2 == 0:
            n = page // 2
            pages.append(struct.pack('>256H', *block_map[n * 256:(n + 1) * 256]))
        else:
            n = page // 2
            pages.append(b''.join(entries[n * 16:(n + 1) * 16]).ljust(PAGE, b'\0'))
    return root_block, b''.join(pages), blocks


UPDATE_SLOT = 0x10000
UPDATE_SLOTS = 2 * UPDATE_SLOT  # two 64 KiB update slots


def full_image(boot, smc_config, megabytes=16, files=None):
    if megabytes != 16:
        raise SystemExit('only a 16 MB small-block flash is laid out here')
    if boot.spare is None or boot.meta != 0:
        raise SystemExit('the boot image needs spare bytes in the small-block layout (0)')
    size = megabytes << 20
    blocks = size // SMALL_BLOCK
    config_at = (blocks - RESERVED_BLOCKS - CONFIG_BLOCKS) * SMALL_BLOCK
    if len(smc_config) != CONFIG_BLOCKS * SMALL_BLOCK:
        raise SystemExit(f'the smc_config is {len(smc_config):#x} bytes, not four blocks')
    if len(boot.data) > config_at:
        raise SystemExit(f'the boot image ({len(boot.data):#x} bytes) runs into the config blocks')
    data = bytearray(boot.data) + bytearray([0xFF]) * (size - len(boot.data))
    data[config_at:config_at + len(smc_config)] = smc_config
    root = None
    if files:
        boot_blocks = (len(boot.data) + SMALL_BLOCK - 1) // SMALL_BLOCK
        config_block = config_at // SMALL_BLOCK
        reserved = list(range(boot_blocks)) + list(range(config_block, config_block + CONFIG_BLOCKS))
        # Update slots past the boot image's last written block (empty ones, erased) stay the boot
        # image's, so the file system does not take them.
        first = boot_blocks
        header = parse_header(boot.data)
        slots = header['patch_offset'] if header['magic'] == FLASH_MAGIC else 0
        if slots and not slots % SMALL_BLOCK and slots + UPDATE_SLOTS <= config_at:
            reserved += [b for b in range(slots // SMALL_BLOCK, (slots + UPDATE_SLOTS) // SMALL_BLOCK) if b not in reserved]
            first = max(first, (slots + UPDATE_SLOTS) // SMALL_BLOCK)
        root, root_data, blocks = file_system(files, first, config_block, reserved)
        for b, body in blocks.items():
            data[b * SMALL_BLOCK:(b + 1) * SMALL_BLOCK] = body
        data[root * SMALL_BLOCK:(root + 1) * SMALL_BLOCK] = root_data
    spare = bytearray(boot.spare)
    erased = {}
    for page in range(len(boot.data) // PAGE, size // PAGE):
        block = page * PAGE // SMALL_BLOCK
        page_data = bytes(data[page * PAGE:(page + 1) * PAGE])
        if block == root:
            spare += make_spare(page_data, 0, block, FS_ROOT_TYPE, 1)
        elif page_data.count(0xFF) == PAGE:
            if block not in erased:
                erased[block] = make_spare(page_data, 0, block)
            spare += erased[block]
        else:
            spare += make_spare(page_data, 0, block)
    return Image(data, spare, 0)


# ---------------------------------------------------------------- commands

def find_stages(image):
    header = parse_header(image.data)
    stages = walk_stages(image.data, header['cb_offset'], {2, 4, 5})
    updates = []
    slot = header['cf1_offset']
    if 0 < slot < len(image.data):
        updates = walk_stages(image.data, slot, {6, 7})
    return header, stages, updates


def check_ecc(image, every):
    bad = []
    step = 1 if every else max(1, image.pages // 2048)
    for page in range(0, image.pages, step):
        data = image.data[page * PAGE:(page + 1) * PAGE]
        spare = image.page_spare(page)
        if spare.count(0xFF) == SPARE and data.count(0xFF) == PAGE:
            continue                       # erased
        if not ecc_stored_ok(data, spare):
            bad.append(page)
    return bad, (image.pages + step - 1) // step


def cmd_inspect(args):
    image = Image.load(args.image)
    key_1bl, cpu_key = parse_key(args.key_1bl, '1BL key'), parse_key(args.cpu_key, 'CPU key')
    print(f'{args.image}: {len(image.data):#x} logical bytes, {image.pages} pages, '
          + ('no spare bytes' if image.spare is None else
             f'spare bytes present, layout {image.meta if image.meta is not None else "unknown"}'))
    if image.spare is not None:
        bad, checked = check_ecc(image, args.full_ecc)
        print(f'  ECC: {checked - len(bad)} of {checked} checked pages agree'
              + (f'; first bad pages {bad[:8]}' if bad else '')
              + ('' if args.full_ecc else ' (a sample; --full-ecc checks every page)'))
        if image.meta is not None:
            per_block = PAGES_PER_BLOCK[image.meta]
            moved = [b for b in range(min(64, image.pages // per_block))
                     if spare_valid(image.page_spare(b * per_block), image.meta) and
                     spare_block(image.page_spare(b * per_block), image.meta) != b]
            if moved:
                print(f'  blocks that do not name themselves (remapped): {moved[:8]}; this tool '
                      f'reads blocks in file order')
    header = parse_header(image.data)
    if header['magic'] != FLASH_MAGIC:
        print(f'  no flash header: the first two bytes are {header["magic"]:#06x}, not 0xFF4F')
        return 1
    print('  header:')
    for name in HEADER_FIELDS:
        value = header[name]
        if name == 'reserved':
            continue
        shown = repr(value.rstrip(b'\0').decode('latin1')) if name == 'copyright' else f'{value:#x}'
        print(f'    {name:18} {shown}')
    header, stages, updates = find_stages(image)
    if not stages:
        print(f'  no boot stage at cb_offset {header["cb_offset"]:#x}')
    for stage in stages + updates:
        print('  ' + stage.describe())
    for stage in stages[:1]:
        problems = check_1bl_header(stage)
        print('  1BL header checks on ' + stage.name + ': ' +
              ('pass (signature not checked)' if not problems else '; '.join(problems)))
    smc = smc_crypt(image.data[header['smc_offset']:header['smc_offset'] + header['smc_length']], True)
    print(f'  SMC unscrambled: entropy {entropy(smc):.2f} bits per byte, first bytes {smc[:8].hex()}')
    kv = bytes(image.data[header['kv_offset']:header['kv_offset'] + KV_BYTES])
    if cpu_key:
        plain, good = kv_decrypt(kv, cpu_key)
        print('  keyvault: its HMAC ' + ('matches this CPU key' if good else
              'does not match this CPU key'))
        if good:
            # J-Runner reads the serial here and takes a zero 0x40..0x60 as its own validity test.
            serial = plain[0xB0:0xBC].rstrip(b'\0').decode('latin1')
            print(f'  keyvault: serial {serial!r}; bytes 0x40..0x60 are '
                  + ('zero, as J-Runner expects' if not any(plain[0x40:0x60]) else 'not all zero'))
        for problem in cpu_key_problems(cpu_key):
            print(f'  CPU key: {problem}')
    if key_1bl:
        chain = decrypt_chain(stages + updates, key_1bl, cpu_key)
        for stage in stages + updates:
            plain, key, note = chain[stage.name]
            verdict = looks_decrypted(stage, plain)
            print(f'  {stage.name:5} key {key.hex() if key else "none":32}  entropy {entropy(plain[0x30:]):.2f}  '
                  + {True: 'looks like code', False: 'looks random: wrong key or scheme',
                     None: 'compressed, cannot be judged by entropy'}[verdict]
                  + (f'  ({note})' if note else ''))
        if 'CB_A' in chain and 'CB_B' in chain:
            body = chain['CB_B'][0]
            digest = rotsum_sha(body[:0x10], body[CB_HEADER:])
            stored = chain['CB_A'][0][CBB_HASH_IN_CBA:CBB_HASH_IN_CBA + 20]
            print('  CB_B hash against the one in CB_A: ' +
                  ('match' if digest == stored else
                   'no match: this CB_B is not the one CB_A expects (patched, as a glitch image is)'))
    return 0


def cmd_extract(args):
    image = Image.load(args.image)
    key_1bl, cpu_key = parse_key(args.key_1bl, '1BL key'), parse_key(args.cpu_key, 'CPU key')
    header, stages, updates = find_stages(image)
    os.makedirs(args.dir, exist_ok=True)

    def write(name, blob):
        with open(os.path.join(args.dir, name), 'wb') as f:
            f.write(blob)
        print(f'  {name}: {len(blob):#x} bytes')

    smc = image.data[header['smc_offset']:header['smc_offset'] + header['smc_length']]
    write('smc.enc.bin', bytes(smc))
    write('smc.dec.bin', smc_crypt(smc, True))
    kv = bytes(image.data[header['kv_offset']:header['kv_offset'] + KV_BYTES])
    write('kv.enc.bin', kv)
    if cpu_key:
        plain, good = kv_decrypt(kv, cpu_key)
        write('kv.dec.bin', plain)
        if not good:
            print('  keyvault HMAC does not match: kv.dec.bin is probably not plain')
    chain = decrypt_chain(stages + updates, key_1bl, cpu_key) if key_1bl else {}
    for stage in stages + updates:
        write(f'{stage.name.lower()}.enc.bin', stage.blob)
        if stage.name in chain:
            write(f'{stage.name.lower()}.dec.bin', chain[stage.name][0])
    return 0


def cmd_build(args):
    key_1bl, cpu_key = parse_key(args.key_1bl, '1BL key'), parse_key(args.cpu_key, 'CPU key')
    stages = {}
    for name in ('CB', 'CB_A', 'CB_B', 'CD', 'CE', 'CF', 'CG'):
        path = getattr(args, name.lower())
        if path:
            stages[name] = read_file(path)
    payloads = []
    for item in args.payload or ():
        at, _, path = item.partition(':')
        payloads.append((int(at, 0), read_file(path), os.path.basename(path)))
    image = build_image(key_1bl, cpu_key, stages,
                        smc=read_file(args.smc) if args.smc else None,
                        kv=read_file(args.kv) if args.kv else None,
                        payloads=payloads, megabytes=args.size_mb, zero_pair=not args.paired,
                        pair_cb=bytes.fromhex(args.pair_cb) if args.pair_cb else None,
                        update=read_file(args.update) if args.update else None, update_ldv=args.update_ldv)
    image.save(args.out, None if args.logical else args.meta)
    print(f'{args.out}: {os.path.getsize(args.out):#x} bytes, '
          + ('logical pages only' if args.logical else f'with spare bytes, layout {args.meta}'))
    return 0


def trim_erased(image):
    """The image up to its last block that is not all 0xFF (a whole-flash boot image's tail)."""
    end = len(image.data)
    while end >= SMALL_BLOCK and image.data[end - SMALL_BLOCK:end].count(0xFF) == SMALL_BLOCK:
        end -= SMALL_BLOCK
    spare = image.spare[:end // PAGE * SPARE] if image.spare is not None else None
    return Image(bytearray(image.data[:end]), spare, image.meta)


def cmd_full(args):
    boot = trim_erased(Image.load(args.boot))
    if args.base_only:
        boot = strip_updates(boot)
    files = None
    if args.fs:
        skip = set(args.skip or ())
        files = [(n, read_file(os.path.join(args.fs, n))) for n in sorted(os.listdir(args.fs))
                 if n not in skip and os.path.isfile(os.path.join(args.fs, n))]
    image = full_image(boot, read_file(args.smc_config), files=files)
    image.save(args.out, 0)
    print(f'{args.out}: {os.path.getsize(args.out):#x} bytes, the boot image'
          + (' (base kernel only)' if args.base_only else '') + ', the config blocks'
          + (f' and {len(files)} files' if files else ''))
    return 0


def cmd_rekey(args):
    """Only what the CPU key touches is rewritten: the keyvault, CB_B, and a CD whose key has it
    mixed in. The update pair's pairing bytes are left alone (their rule is not known here)."""
    image = Image.load(args.image)
    key_1bl = parse_key(args.key_1bl, '1BL key')
    old, new = parse_key(args.cpu_key, 'CPU key'), parse_key(args.new_cpu_key, 'new CPU key')
    header, stages, _updates = find_stages(image)
    kv_at = header['kv_offset']
    plain, good = kv_decrypt(bytes(image.data[kv_at:kv_at + KV_BYTES]), old)
    if good:
        image.data[kv_at:kv_at + KV_BYTES] = kv_encrypt(plain, new)
        print('  keyvault: re-encrypted')
    else:
        print('  keyvault: its HMAC does not match the old CPU key; left as it was')
    chain = decrypt_chain(stages, key_1bl, old)
    previous = None
    changed = False
    for stage in stages:
        plain, key, note = chain[stage.name]
        if key is None:
            continue                        # stored unencrypted: nothing of the CPU key in it
        if stage.name == 'CB_B':
            new_key = hkey(previous, stage.salt, new)
        elif stage.kind == 'CD' and note:
            new_key = hkey(new, hkey(previous, stage.salt))
        elif changed:
            new_key = hkey(previous, stage.salt)
        else:
            previous = key
            continue
        blob = stage_crypt(plain, 0x10, new_key, stage.salt)
        image.data[stage.offset:stage.offset + len(blob)] = blob
        print(f'  {stage.name}: re-encrypted')
        previous, changed = new_key, True
    meta = image.meta if image.meta is not None else args.meta
    image.save(args.out, None if image.spare is None and args.logical else meta)
    print(f'{args.out}: written')
    return 0


def cmd_wrap(args):
    blob = wrap_stage(read_file(args.payload), args.name, args.build, args.entry)
    with open(args.out, 'wb') as f:
        f.write(blob)
    stage = Stage(args.name, 0x8000, blob)
    print(stage.describe())
    if stage.kind == 'CB':
        problems = check_1bl_header(stage)
        print('1BL header checks: ' + ('pass; it is not signed, so a real boot ROM stops at '
              'its signature test' if not problems else '; '.join(problems)))
    return 0


def cmd_kv(args):
    cpu_key = parse_key(args.cpu_key, 'CPU key')
    if args.blank:
        plain = bytes(KV_BYTES)
    elif args.synthetic is not None:
        plain = kv_synthetic(args.synthetic)
    elif args.plain:
        plain = read_file(args.plain)
    else:
        plain, good = kv_decrypt(read_file(args.source),
                                 parse_key(args.old_cpu_key, 'old CPU key'))
        if not good:
            raise SystemExit('the source keyvault HMAC does not match --old-cpu-key')
    if len(plain) != KV_BYTES:
        raise SystemExit(f'a keyvault is {KV_BYTES:#x} bytes')
    with open(args.out, 'wb') as f:
        f.write(kv_encrypt(plain, cpu_key))
    print(f'{args.out}: keyvault wrapped for CPU key {cpu_key.hex().upper()}')
    empty = kv_unprovisioned(plain)
    print(f'  provisioned: every key the 1888 hypervisor checks is filled' if not empty else
          f'  not provisioned: the 1888 hypervisor finds the key at {empty[0]:#x} ({empty[1]} bytes) empty and '
          f'calls the console manufacturing (only manufacturing images load)')
    return 0


def cmd_fuses(args):
    cpu_key = parse_key(args.cpu_key, 'CPU key')
    burned = [int(v) for v in args.cb_burned.split(',')] if args.cb_burned else None
    lines = fuse_lines(cpu_key, args.console, args.cb_ldv, args.update_ldv, burned)
    with open(args.out, 'w') as f:
        f.writelines(f'fuseset {n:02d}: {line}\n' for n, line in enumerate(lines))
    with open(os.path.splitext(args.out)[0] + '.bin', 'wb') as f:
        f.write(bytes.fromhex(''.join(lines)))
    for n, line in enumerate(lines):
        print(f'fuseset {n:02d}: {line}')
    for problem in cpu_key_problems(cpu_key):
        print(f'note: this CPU key is not well formed: {problem}')
    return 0


def cmd_cpukey(args):
    if args.action == 'gen':
        print(cpu_key_generate(args.seed).hex().upper())
        return 0
    problems = cpu_key_problems(parse_key(args.key, 'CPU key'))
    print('well formed' if not problems else '; '.join(problems))
    return 1 if problems else 0


def cmd_selftest(_args):
    import random
    rng = random.Random(360)
    assert rc4(bytes.fromhex('0102030405'), bytes(16)).hex() == 'b2396305f03dc027ccc3524a0a1118a8'
    for _ in range(64):
        data, spare = rng.randbytes(PAGE), bytearray(rng.randbytes(SPARE))
        assert ecc_value(data, spare) == ecc_serial(data, spare)
    smc = rng.randbytes(SMC_BYTES)
    assert smc_crypt(smc_crypt(smc, False), True) == smc
    cpu = cpu_key_generate()
    assert not cpu_key_problems(cpu)
    kv = rng.randbytes(KV_BYTES)
    assert kv_decrypt(kv_encrypt(kv, cpu), cpu) == (kv_encrypt(kv, cpu)[:16] + kv[16:], True)
    key_1bl = rng.randbytes(16)
    plain = {name: wrap_stage(rng.randbytes(16) * size, name, build)
             for name, size, build in (('CB', 0x400, 1921), ('CD', 0x300, 1921), ('CE', 0x900, 1888),
                                       ('CF', 0x200, 4532), ('CG', 0x500, 4532))}
    image = build_image(key_1bl, None, plain, smc=smc, kv=kv_encrypt(kv, cpu))
    raw = image.raw_bytes(0)
    assert len(raw) == 0x1080000 and detect_meta(raw) == 0
    again = Image(bytearray().join(raw[at:at + PAGE] for at in range(0, len(raw), RAW_PAGE)),
                  bytearray().join(raw[at + PAGE:at + RAW_PAGE] for at in range(0, len(raw), RAW_PAGE)), 0)
    assert again.data == image.data and not check_ecc(again, False)[0]
    header, stages, updates = find_stages(again)
    assert [s.name for s in stages + updates] == ['CB', 'CD', 'CE', 'CF', 'CG']
    chain = decrypt_chain(stages + updates, key_1bl)
    for name, blob in plain.items():
        salt_at = SALT_AT.get(name, 0x10)
        got = chain[name][0]
        want = blob[:0x20] + bytes(0x20) + blob[0x40:] if name == 'CB' else \
            blob[:0x21C] + bytes(4) + blob[0x220:] if name == 'CF' else blob
        assert got[:salt_at] + got[salt_at + 16:] == want[:salt_at] + want[salt_at + 16:], name
    assert smc_crypt(again.data[header['smc_offset']:header['smc_offset'] + SMC_BYTES], True) == smc
    print('selftest passed')
    return 0


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = parser.add_subparsers(dest='command', required=True)

    def keys(p, cpu=True):
        p.add_argument('--key-1bl')
        if cpu:
            p.add_argument('--cpu-key')

    p = sub.add_parser('inspect'); p.add_argument('image'); keys(p)
    p.add_argument('--full-ecc', action='store_true'); p.set_defaults(run=cmd_inspect)
    p = sub.add_parser('extract'); p.add_argument('image'); p.add_argument('dir'); keys(p)
    p.set_defaults(run=cmd_extract)
    p = sub.add_parser('build'); p.add_argument('out'); keys(p)
    for name in ('cb', 'cb-a', 'cb-b', 'cd', 'ce', 'cf', 'cg', 'smc', 'kv'):
        p.add_argument('--' + name, dest=name.replace('-', '_'))
    p.add_argument('--payload', action='append', metavar='OFFSET:FILE')
    p.add_argument('--size-mb', type=int, default=16, choices=(16, 64))
    p.add_argument('--meta', type=int, default=0, choices=(0, 1, 2))
    p.add_argument('--logical', action='store_true', help='no spare bytes')
    p.add_argument('--paired', action='store_true', help='keep pairing bytes; mix the CPU key into CD')
    p.add_argument('--pair-cb', metavar='HEX16', help="pair CB to the CPU key and the SMC image (cb_pairing), "
                   "these 16 bytes at CB+0x20: a retail console's CB, not a manufacturing one's")
    p.add_argument('--update', metavar='XBOXUPD', help="an update's CF and CG as stored (a system update's "
                   "xboxupd.bin), put in the first slot with its CF paired to this console (pair_cf); needs --pair-cb")
    p.add_argument('--update-ldv', type=int, default=0,
                   help='with --update, the update sequence the CF is paired to: fuse lines 7-11 must hold it')
    p.set_defaults(run=cmd_build)
    p = sub.add_parser('full'); p.add_argument('out'); p.add_argument('boot')
    p.add_argument('--smc-config', required=True)
    p.add_argument('--base-only', action='store_true', help='cut the update slot (CF, CG) and XeLL off the boot image')
    p.add_argument('--fs', help='a folder whose files go in the flash file system')
    p.add_argument('--skip', action='append', help='a file of --fs to leave out (repeatable)')
    p.set_defaults(run=cmd_full)
    p = sub.add_parser('rekey'); p.add_argument('image'); p.add_argument('out'); keys(p)
    p.add_argument('--new-cpu-key', required=True)
    p.add_argument('--meta', type=int, default=0, choices=(0, 1, 2))
    p.add_argument('--logical', action='store_true'); p.set_defaults(run=cmd_rekey)
    p = sub.add_parser('wrap'); p.add_argument('out'); p.add_argument('payload')
    p.add_argument('--name', default='CB', choices=('CB', 'CD', 'CE', 'CF', 'CG'))
    p.add_argument('--entry', type=lambda v: int(v, 0)); p.add_argument('--build', type=int, default=1)
    p.set_defaults(run=cmd_wrap)
    p = sub.add_parser('kv'); p.add_argument('out'); p.add_argument('--cpu-key', required=True)
    group = p.add_mutually_exclusive_group(required=True)
    group.add_argument('--blank', action='store_true'); group.add_argument('--plain')
    group.add_argument('--synthetic', type=lambda v: int(v, 0), metavar='SEED',
                       help='a made-up provisioned retail console from SEED (kv_synthetic)')
    group.add_argument('--from', dest='source'); p.add_argument('--old-cpu-key')
    p.set_defaults(run=cmd_kv)
    p = sub.add_parser('fuses'); p.add_argument('out'); p.add_argument('--cpu-key', required=True)
    p.add_argument('--console', default='phat', choices=sorted(CONSOLE_LINE))
    p.add_argument('--cb-ldv', type=int, default=0); p.add_argument('--update-ldv', type=int, default=0)
    p.add_argument('--cb-burned', metavar='N,N,...', help='the CB lock-down values burned, one digit each '
                   '(cb_fuse_line), in place of --cb-ldv F digits')
    p.set_defaults(run=cmd_fuses)
    p = sub.add_parser('cpukey'); p.add_argument('action', choices=('gen', 'check'))
    p.add_argument('key', nargs='?'); p.add_argument('--seed', type=int); p.set_defaults(run=cmd_cpukey)
    p = sub.add_parser('selftest'); p.set_defaults(run=cmd_selftest)
    args = parser.parse_args(argv)
    return args.run(args)


if __name__ == '__main__':
    sys.exit(main())
