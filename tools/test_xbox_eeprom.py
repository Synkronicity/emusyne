import unittest
import xbox_eeprom as eeprom


class EepromTests(unittest.TestCase):
    def test_rc4_standard_vector(self):
        # RFC 6229, 40-bit key, stream offset zero.
        self.assertEqual(eeprom.rc4(bytes.fromhex('0102030405'), bytes(16)).hex(),
                         'b2396305f03dc027ccc3524a0a1118a8')

    def test_ones_complement_boundaries(self):
        for words, expected in (([0], 0xffffffff), ([0xffffffff], 0),
                                ([0xffffffff, 1], 0xfffffffe),
                                ([0xffffffff] * 23, 0)):
            data = b''.join(n.to_bytes(4, 'little') for n in words)
            self.assertEqual(eeprom.checksum(data), expected)

    def test_each_authenticated_byte_detects_corruption(self):
        image = eeprom.create()
        self.assertEqual(eeprom.validate(image), 1)
        for offset in range(0xc0):
            damaged = bytearray(image)
            damaged[offset] ^= 1
            with self.assertRaises(ValueError):
                eeprom.validate(damaged)

    def test_independent_guest_checksum_equation(self):
        image = eeprom.create()
        for start, end in ((0x30, 0x60), (0x60, 0xc0)):
            accum = 0
            for at in range(start, end, 4):
                value = int.from_bytes(image[at:at+4], 'little')
                next_sum = (accum + value) & 0xffffffff
                accum = (next_sum + (next_sum < accum)) & 0xffffffff
            self.assertEqual(accum, 0xffffffff)

    def test_invalid_length(self):
        for length in (0, 255, 257):
            with self.assertRaises(ValueError):
                eeprom.validate(bytes(length))


if __name__ == '__main__':
    unittest.main()
