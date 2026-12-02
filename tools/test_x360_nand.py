import contextlib
import hashlib
import io
import math
import os
import random
import tempfile
import unittest

import x360_nand as nand


def code_like(rng, size):
    """Low-entropy filler, so a rightly decrypted stage reads as code and a wrong key as noise."""
    return rng.randbytes(16) * (size // 16)


def plain_stages(rng, split=False):
    sizes = (('CB_A', 0x400, 9188), ('CB_B', 0x600, 9188)) if split else (('CB', 0x800, 6723),)
    sizes += (('CD', 0x300, 6723), ('CE', 0x900, 1888), ('CF', 0x200, 17559), ('CG', 0x500, 17559))
    return {name: nand.wrap_stage(code_like(rng, size), name, build) for name, size, build in sizes}


def without_salt(blob, name):
    at = nand.SALT_AT.get(name[:2], 0x10)
    return blob[:at] + blob[at + 16:]


def quiet(argv):
    with contextlib.redirect_stdout(io.StringIO()) as out:
        code = nand.main(argv)
    return code, out.getvalue()


class PrimitiveTests(unittest.TestCase):
    def test_rc4_standard_vector(self):
        # RFC 6229, 40-bit key, stream offset zero.
        self.assertEqual(nand.rc4(bytes.fromhex('0102030405'), bytes(16)).hex(),
                         'b2396305f03dc027ccc3524a0a1118a8')

    def test_ecc_matches_libxenon(self):
        # From libxenon's sfcx_calcecc_ex compiled natively (its word load written little-endian).
        ramp = bytes(i & 0xFF for i in range(512))
        first = bytearray(16)
        first[0], first[5] = 5, 0xFF
        second = bytearray(16)
        second[1], second[2], second[5] = 0x34, 0x02, 0xFF
        for data, spare, want in ((bytes(512), bytes(16), '80f86c77'),
                                  (b'\xff' * 512, bytes(16), 'c076ee5f'),
                                  (ramp, bytes(first), 'c0f3971b'),
                                  (ramp, bytes(second), '4007332b')):
            self.assertEqual(nand.ecc_bytes(nand.ecc_value(data, spare), 0).hex(), want)

    def test_ecc_table_agrees_with_bit_loop(self):
        rng = random.Random(7)
        for _ in range(40):
            data, spare = rng.randbytes(512), rng.randbytes(16)
            self.assertEqual(nand.ecc_value(data, spare), nand.ecc_serial(data, spare))

    def test_ecc_keeps_the_six_bits_it_shares_a_byte_with(self):
        spare = bytearray(16)
        spare[12] = 0x2C
        stored = nand.ecc_bytes(nand.ecc_value(bytes(512), spare), spare[12])
        self.assertEqual(stored[0] & 0x3F, 0x2C)
        spare[12:16] = stored
        self.assertTrue(nand.ecc_stored_ok(bytes(512), spare))
        spare[3] ^= 1
        self.assertFalse(nand.ecc_stored_ok(bytes(512), spare))

    def test_spare_layouts_follow_libxenon(self):
        # block number low byte, valid marker: sfcx_set_blocknumber and sfcx_set_pagevalid.
        for meta, block_at, valid_at in ((0, 0, 5), (1, 1, 5), (2, 1, 0)):
            spare = nand.make_spare(bytes(512), meta, 0x0234)
            self.assertEqual((spare[block_at], spare[block_at + 1], spare[valid_at]), (0x34, 0x02, 0xFF))
            self.assertEqual(nand.spare_block(spare, meta), 0x0234)
            self.assertTrue(nand.spare_valid(spare, meta))
            self.assertTrue(nand.ecc_stored_ok(bytes(512), spare))

    def test_smc_scrambling(self):
        # Worked by hand from imgbuild: key 42 75 4E 79, each cipher byte times 0xFB feeds the key.
        self.assertEqual(nand.smc_crypt(bytes(2), False).hex(), '422b')
        data = random.Random(3).randbytes(0x3000)
        self.assertEqual(nand.smc_crypt(nand.smc_crypt(data, False), True), data)
        self.assertNotEqual(nand.smc_crypt(data, False), nand.smc_crypt(data, True))


class HashTests(unittest.TestCase):
    def test_rotsum_sha_is_pinned(self):
        # The routine was checked on stock CB_A/CB_B pairs, which cannot live in this tree; this
        # pins its answer for made-up input so a later edit cannot change it unnoticed.
        digest = nand.rotsum_sha(bytes(range(16)), bytes((i * 7 + 3) & 0xFF for i in range(0x200)))
        self.assertEqual(digest.hex(), '1f52e82174f8ba3fe1e5e3948690794ec911b27f')


class RomSignatureTests(unittest.TestCase):
    """The boot ROM's signature check as CD 8192 makes it, on a made-up 2048-bit key."""

    @staticmethod
    def prime(rng, bits, exponent):
        while True:
            p = rng.getrandbits(bits) | (1 << (bits - 1)) | 1
            if (p - 1) % exponent and all(pow(a, p - 1, p) == 1 for a in (2, 3, 5, 7, 11, 13)):
                return p

    def test_modulus_from_signatures(self):
        rng, e = random.Random(7), 3
        while True:
            p, q = self.prime(rng, 1024, e), self.prime(rng, 1024, e)
            if (p * q).bit_length() == 2048:
                break
        n = p * q
        d = pow(e, -1, (p - 1) * (q - 1) // math.gcd(p - 1, q - 1))
        # Signed so that CD's check, s^e * R^-(e-1) mod n, comes to the block.
        r_power = pow(1 << nand.RSA_BITS, e - 1, n)
        pairs = []
        for i in range(4):
            block = nand.sig_block(hashlib.sha1(bytes([i])).digest(), nand.CF_SIG_SALT)
            pairs.append((pow(block * r_power % n, d, n), block))
        self.assertTrue(all(nand.sig_holds(sig, block, n, e) for sig, block in pairs))
        self.assertFalse(nand.sig_holds(pairs[0][0], pairs[1][1], n, e))
        try:
            found = nand.rsa_modulus_from_signatures(pairs[:3], e)
        except SystemExit:
            self.skipTest('no GMP')
        self.assertEqual(found, n)

    def test_block_shape(self):
        block = nand.sig_block(bytes(20), nand.CF_SIG_SALT).to_bytes(256, 'big')
        self.assertEqual(block[-1], 0xBC)
        self.assertLess(block[0], 0x80)

    def test_bnqw_round_trip(self):
        value = random.Random(3).getrandbits(2048)
        raw = nand.int_to_bnqw(value, 32)
        self.assertEqual(nand.bnqw_to_int(raw), value)
        self.assertEqual(raw[:8], (value & ((1 << 64) - 1)).to_bytes(8, 'big'))  # qword 0 first


class HeaderTests(unittest.TestCase):
    def test_header_is_imgbuilds(self):
        header = nand.make_header(cf1_offset=0x70000, patch_offset=0x70000, copyright=b'x')
        self.assertEqual(len(header), 0x80)
        self.assertEqual(header[:4].hex(), 'ff4f0760')
        for offset, value in ((0x08, 0x8000), (0x0C, 0x70000), (0x60, 0x4000), (0x64, 0x70000),
                              (0x68, 0x20712), (0x6C, 0x4000), (0x78, 0x3000), (0x7C, 0x1000)):
            self.assertEqual(int.from_bytes(header[offset:offset + 4], 'big'), value, hex(offset))
        parsed = nand.parse_header(header)
        self.assertEqual((parsed['patch_slots'], parsed['kv_version']), (2, 0x0712))

    def test_wrap_and_boot_rom_checks(self):
        blob = nand.wrap_stage(bytes(0x100), 'CB', build=1921)
        stage = nand.Stage('CB', 0x8000, blob)
        self.assertEqual((stage.entry, stage.size, len(blob) % 16), (0x3C0, 0x4C0, 0))
        self.assertEqual(nand.check_1bl_header(stage), [])
        for bad in (nand.wrap_stage(bytes(0xC000), 'CB'), nand.wrap_stage(bytes(16), 'CD')):
            self.assertTrue(nand.check_1bl_header(nand.Stage('CB', 0x8000, bad)))


class ChainTests(unittest.TestCase):
    def setUp(self):
        self.rng = random.Random(360)
        self.key_1bl = self.rng.randbytes(16)
        self.cpu = nand.cpu_key_generate()

    def decrypted(self, image, cpu_key=None):
        _header, stages, updates = nand.find_stages(image)
        return stages + updates, nand.decrypt_chain(stages + updates, self.key_1bl, cpu_key)

    def test_zero_paired_image_needs_no_cpu_key(self):
        plain = plain_stages(self.rng)
        image = nand.build_image(self.key_1bl, None, plain)
        stages, chain = self.decrypted(image)
        self.assertEqual([s.name for s in stages], ['CB', 'CD', 'CE', 'CF', 'CG'])
        self.assertEqual(stages[0].offset, 0x8000)
        self.assertEqual(stages[3].offset % 0x4000, 0)
        for name, blob in plain.items():
            self.assertEqual(without_salt(chain[name][0], name), without_salt(blob, name), name)
        # Each plain stage carries its own key where its salt was, as the boot ROM leaves it.
        self.assertEqual(chain['CB'][0][0x10:0x20], nand.hkey(self.key_1bl, bytes(16)))

    def test_paired_image_mixes_the_cpu_key_into_cd(self):
        plain = plain_stages(self.rng)
        image = nand.build_image(self.key_1bl, self.cpu, plain, zero_pair=False)
        stages, chain = self.decrypted(image, self.cpu)
        self.assertEqual(chain['CD'][2], 'CPU key mixed in')
        for name in ('CD', 'CE'):
            self.assertEqual(without_salt(chain[name][0], name), without_salt(plain[name], name))
        stages, chain = self.decrypted(image)
        self.assertIs(nand.looks_decrypted(stages[1], chain['CD'][0]), False)

    def test_split_cb_mixes_the_cpu_key_into_cb_b(self):
        plain = plain_stages(self.rng, split=True)
        image = nand.build_image(self.key_1bl, self.cpu, plain, zero_pair=False)
        stages, chain = self.decrypted(image, self.cpu)
        self.assertEqual([s.name for s in stages][:3], ['CB_A', 'CB_B', 'CD'])
        for name in ('CB_A', 'CB_B', 'CD', 'CE'):
            self.assertEqual(without_salt(chain[name][0], name), without_salt(plain[name], name))
        _stages, wrong = self.decrypted(image, bytes(16))
        self.assertNotEqual(wrong['CB_B'][0], chain['CB_B'][0])

    def test_unencrypted_stage_is_taken_as_it_is(self):
        # J-Runner's glitch images store their patched CD plain.
        plain = plain_stages(self.rng, split=True)
        image = nand.build_image(self.key_1bl, None, plain)
        _header, stages, _updates = nand.find_stages(image)
        cd = next(s for s in stages if s.kind == 'CD')
        image.data[cd.offset:cd.offset + len(plain['CD'])] = plain['CD']
        stages, chain = self.decrypted(image)
        self.assertEqual(chain['CD'], (plain['CD'], None, 'stored unencrypted'))
        self.assertEqual(chain['CB_B'][2], 'CPU key taken as zero')

    def test_rekey_moves_an_image_to_another_cpu_key(self):
        other = nand.cpu_key_generate(seed=2)
        self.assertNotEqual(other, self.cpu)
        kv_plain = bytes(16) + self.rng.randbytes(nand.KV_BYTES - 16)
        for split in (False, True):
            plain = plain_stages(self.rng, split)
            image = nand.build_image(self.key_1bl, self.cpu, plain, zero_pair=False,
                                     kv=nand.kv_encrypt(kv_plain, self.cpu))
            with tempfile.TemporaryDirectory() as folder:
                source, target = os.path.join(folder, 'a.bin'), os.path.join(folder, 'b.bin')
                image.save(source, 0)
                code, _ = quiet(['rekey', source, target, '--key-1bl', self.key_1bl.hex(),
                                 '--cpu-key', self.cpu.hex(), '--new-cpu-key', other.hex()])
                self.assertEqual(code, 0)
                moved = nand.Image.load(target)
            self.assertEqual(moved.meta, 0)
            self.assertEqual(nand.check_ecc(moved, True)[0], [])
            _stages, chain = self.decrypted(moved, other)
            for name in ('CD', 'CE') + (('CB_B',) if split else ()):
                self.assertEqual(without_salt(chain[name][0], name), without_salt(plain[name], name))
            got, good = nand.kv_decrypt(bytes(moved.data[0x4000:0x8000]), other)
            self.assertTrue(good)
            self.assertEqual(got[16:], kv_plain[16:])


class FileTests(unittest.TestCase):
    def test_raw_and_logical_files_round_trip(self):
        rng = random.Random(5)
        image = nand.build_image(rng.randbytes(16), None, plain_stages(rng),
                                 payloads=[(0xC0000, rng.randbytes(0x1234), 'payload')])
        with tempfile.TemporaryDirectory() as folder:
            for meta, size in ((0, 0x1080000), (1, 0x1080000), (None, 0x1000000)):
                path = os.path.join(folder, f'{meta}.bin')
                image.save(path, meta)
                self.assertEqual(os.path.getsize(path), size)
                back = nand.Image.load(path)
                self.assertEqual(back.data, image.data)
                self.assertEqual(back.meta, meta)
                if meta is not None:
                    self.assertEqual(nand.check_ecc(back, True)[0], [])
                    self.assertEqual(nand.spare_block(back.page_spare(33 * 32 + 7), meta), 33)
            code, text = quiet(['inspect', os.path.join(folder, '0.bin')])
        self.assertEqual(code, 0)
        self.assertIn('CB    at 0x008000', text)
        self.assertIn('1BL header checks on CB: pass', text)

    def test_full_image_puts_the_config_blocks_below_the_reserved_ones(self):
        rng = random.Random(6)
        boot = nand.Image(rng.randbytes(0x8000), None, None)
        boot = nand.Image(boot.data, bytearray().join(nand.make_spare(boot.data[p * 0x200:(p + 1) * 0x200], 0, p // 32)
                                                      for p in range(boot.pages)), 0)
        config = rng.randbytes(4 * 0x4000)
        full = nand.full_image(boot, config)
        self.assertEqual(len(full.data), 0x1000000)
        self.assertEqual(bytes(full.data[:0x8000]), bytes(boot.data))
        self.assertEqual(bytes(full.data[0x3DC * 0x4000:0x3E0 * 0x4000]), config)
        self.assertEqual(full.data[0x3E0 * 0x4000:].count(0xFF), 0x20 * 0x4000)
        self.assertEqual(nand.check_ecc(full, True)[0], [])
        for block in (1, 2, 0x3DD, 0x3FF):
            self.assertEqual(nand.spare_block(full.page_spare(block * 32 + 5), 0), block)
        with self.assertRaises(SystemExit):
            nand.full_image(boot, config[:0x4000])

    def test_full_image_writes_a_file_system_the_reader_follows(self):
        rng = random.Random(7)
        boot = nand.Image(rng.randbytes(0x8000), None, None)
        boot = nand.Image(boot.data, bytearray().join(nand.make_spare(boot.data[p * 0x200:(p + 1) * 0x200], 0, p // 32)
                                                      for p in range(boot.pages)), 0)
        files = [('big.xex', rng.randbytes(0x9000)), ('small.bin', rng.randbytes(0x10)), ('empty', b'')]
        full = nand.full_image(boot, rng.randbytes(4 * 0x4000), files=files)
        self.assertEqual(nand.check_ecc(full, True)[0], [])
        # The root block: spare type 0x30, sequence 1; read its map and entries back.
        roots = [b for b in range(0x400) if full.page_spare(b * 32)[12] & 0x3F == nand.FS_ROOT_TYPE]
        self.assertEqual(len(roots), 1)
        root = roots[0]
        self.assertEqual(nand.spare_sequence(full.page_spare(root * 32), 0), 1)
        body = bytes(full.data[root * 0x4000:(root + 1) * 0x4000])
        block_map = [int.from_bytes(body[p * 0x200 + 2 * i:p * 0x200 + 2 * i + 2], 'big')
                     for p in range(0, 32, 2) for i in range(256)]
        entries = [body[p * 0x200 + e * 0x20:p * 0x200 + (e + 1) * 0x20] for p in range(1, 32, 2) for e in range(16)]
        self.assertEqual(block_map[0], nand.FS_RESERVED)        # the boot image
        self.assertEqual(block_map[0x3DC], nand.FS_RESERVED)    # a config block
        self.assertEqual(block_map[root], nand.FS_LAST)         # the root's own entry
        self.assertEqual(block_map[0x3E0], 0x1FFE)              # free: every unused block
        for (name, data), entry in zip(files, entries):
            self.assertEqual(entry[:0x16].rstrip(b'\0').decode(), name)
            first, size = int.from_bytes(entry[0x16:0x18], 'big'), int.from_bytes(entry[0x18:0x1C], 'big')
            self.assertEqual(size, len(data))
            read, b = b'', first
            while b != nand.FS_LAST:
                read += bytes(full.data[b * 0x4000:(b + 1) * 0x4000])
                b = block_map[b]
            self.assertEqual(read[:size], data)

    def test_build_keeps_a_stages_own_salt(self):
        rng = random.Random(8)
        key_1bl = rng.randbytes(16)
        ce = nand.STAGE.pack(b'CE', 1888, 0, 0, 0, 0x100) + rng.randbytes(16) + rng.randbytes(0x100 - 0x20)
        image = nand.build_image(key_1bl, None, {'CB': code_like(rng, 0x400), 'CD': code_like(rng, 0x400), 'CE': ce})
        header = nand.parse_header(image.data)
        self.assertEqual(header['cf1_offset'], 0)               # no update pair: no slot
        at = 0x8000 + 0x400 + 0x400
        self.assertEqual(bytes(image.data[at + 0x10:at + 0x20]), ce[0x10:0x20])

    def test_payloads_may_not_overlap(self):
        with self.assertRaises(SystemExit):
            nand.build_image(payloads=[(0x4000, bytes(16), 'on the keyvault')])


class KeyTests(unittest.TestCase):
    def test_cpu_key_rule_is_jrunners(self):
        key = nand.cpu_key_generate()
        self.assertEqual(nand.cpu_key_generate(), key)
        self.assertEqual(nand.cpu_key_weight(key), 53)
        self.assertEqual(nand.cpu_key_problems(key), [])
        for bit in (0, 60, 105, 106, 126, 127):
            damaged = bytearray(key)
            damaged[bit >> 3] ^= 1 << (bit & 7)
            self.assertTrue(nand.cpu_key_problems(damaged), bit)
        self.assertTrue(nand.cpu_key_problems(bytes(16)))

    def test_keyvault_wrapping(self):
        cpu = nand.cpu_key_generate()
        plain = bytes(16) + random.Random(9).randbytes(nand.KV_BYTES - 16)
        wrapped = nand.kv_encrypt(plain, cpu)
        # J-Runner: the stored 16 bytes are HMAC(CPU key, plain rest + 07 12), and key the RC4.
        self.assertEqual(wrapped[:16], nand.hkey(cpu, plain[16:], b'\x07\x12'))
        self.assertEqual(wrapped[16:], nand.rc4(nand.hkey(cpu, wrapped[:16]), plain[16:]))
        got, good = nand.kv_decrypt(wrapped, cpu)
        self.assertTrue(good)
        self.assertEqual(got[16:], plain[16:])
        self.assertFalse(nand.kv_decrypt(wrapped, nand.cpu_key_generate(seed=2))[1])

    def test_fuse_lines(self):
        cpu = bytes.fromhex('00112233445566778899AABBCCDDEEFF')
        lines = nand.fuse_lines(cpu, 'phat', cb_ldv=2, update_ldv=18)
        self.assertEqual(len(lines), 12)
        self.assertEqual(lines[1], '0F0F0F0F0F0F0FF0')
        self.assertEqual(lines[2], 'FF00000000000000')
        self.assertEqual(lines[3:7], ['0011223344556677'] * 2 + ['8899AABBCCDDEEFF'] * 2)
        self.assertEqual(lines[7:9], ['F' * 16, 'FF' + '0' * 14])
        self.assertEqual(nand.fuse_lines(cpu, 'slim')[1], '0F0F0F0F0F0FF0F0')


class ProvisionTests(unittest.TestCase):
    """A made-up retail console: its keyvault and CB's pairing (what the 1888 hypervisor and CB check)."""

    def test_synthetic_keyvault_is_provisioned_and_reproducible(self):
        kv = nand.kv_synthetic(7)
        self.assertEqual(len(kv), nand.KV_BYTES)
        self.assertIsNone(nand.kv_unprovisioned(kv))
        self.assertEqual(kv, nand.kv_synthetic(7))
        self.assertNotEqual(kv, nand.kv_synthetic(8))
        self.assertEqual(kv[0x18], 0)                                     # manufacturing mode off
        self.assertEqual(kv[nand.KV_REGION:nand.KV_REGION + 2], b'\x00\xff')
        self.assertTrue(kv[nand.KV_CONSOLE_SERIAL:nand.KV_CONSOLE_SERIAL + 12].isdigit())
        self.assertEqual(nand.kv_unprovisioned(bytes(nand.KV_BYTES)), (0x90, 16))

    def test_console_certificate_carries_the_console_keys_modulus(self):
        kv = nand.kv_synthetic(3)
        key, cert = kv[nand.KV_CONSOLE_KEY:nand.KV_CONSOLE_KEY + 0x1D0], kv[nand.KV_CONSOLE_CERT:nand.KV_CONSOLE_CERT + 0x1A8]
        self.assertEqual(int.from_bytes(key[:4], 'big'), 16)              # 16 qwords: 1024 bits
        self.assertEqual(cert[:2], b'\x01\xa8')
        self.assertEqual(int.from_bytes(cert[0x18:0x1C], 'big'), 2)      # retail
        self.assertEqual(cert[0x28:0xA8], key[0x10:0x90])                 # the same modulus
        bn = lambda b: sum(int.from_bytes(b[8 * i:8 * i + 8], 'big') << (64 * i) for i in range(len(b) // 8))
        n, p, q = bn(key[0x10:0x90]), bn(key[0x90:0xD0]), bn(key[0xD0:0x110])
        self.assertEqual(p * q, n)
        m = 0x1234567
        self.assertEqual(pow(pow(m, nand.KV_RSA_EXPONENT, n), pow(nand.KV_RSA_EXPONENT, -1, (p - 1) * (q - 1)), n), m)

    def test_cb_pairing_is_cb_1888s_mac(self):
        rng = random.Random(5)
        cpu, cb_key, nonce, smc = rng.randbytes(16), rng.randbytes(16), rng.randbytes(16), rng.randbytes(0x3000)
        s0 = s1 = 0
        for i in range(0, 0x3000, 4):
            w = int.from_bytes(smc[i:i + 4], 'big')
            s0 = ((s0 + w) % 2 ** 64)
            s0 = ((s0 << 29) | (s0 >> 35)) % 2 ** 64
            s1 = ((s1 - w) % 2 ** 64)
            s1 = ((s1 << 31) | (s1 >> 33)) % 2 ** 64
        mac = nand.hmac.new(cpu, cb_key + nonce + s0.to_bytes(8, 'big') + s1.to_bytes(8, 'big'), hashlib.sha1).digest()[:16]
        self.assertEqual(nand.cb_pairing(cpu, cb_key, nonce, smc), nonce + mac)


if __name__ == '__main__':
    unittest.main()
