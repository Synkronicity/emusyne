import unittest
from tools import x86_slow_keys as keys


class KeyTests(unittest.TestCase):
    def test_rejection_polarity_and_unknown_bits(self):
        self.assertEqual(keys.differences(1, 2, {1:'A', 2:'B'}),
                         dict(xor='0000000000000003', lost=['B'], gained=['A']))
        with self.assertRaisesRegex(ValueError, 'Unlabelled'):
            keys.differences(1, 4, {1:'A'})

    def test_multiple_keys_conserve_bins_and_mode_is_independent(self):
        rows = [(0, 6, 3, 27, 1, 2, 'native', 0, 4),
                (0, 6, 3, 27, 1, 0, 'native', 0, 6)]
        base = [(0, 6, 3, 'native', 0, 10)]
        r=keys.summarize(rows, base, [('game', 0, 2)], {1:'A', 2:'B'})['game']['groups']
        self.assertEqual(sum(x['per_frame'] for x in r), 5)
        self.assertEqual(r[0]['mode_xor'], 24)
        with self.assertRaisesRegex(ValueError, 'conserve'):
            keys.summarize(rows, base[:-1], [('game', 0, 2)], {1:'A', 2:'B'})


if __name__ == '__main__':
    unittest.main()
