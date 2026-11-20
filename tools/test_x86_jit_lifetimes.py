import dataclasses
import unittest

from tools import x86_jit_profile as p


def record(sequence=0, start=0x1000, end=0x1100, born=100, retired=200):
    return p.Record(sequence, sequence, 0, "block", start, end, 0x4000, 0x4000,
                    1, 1, 0, 0, 0, 0, 0, born_unix_ns=born, retired_unix_ns=retired)


class LifetimeTests(unittest.TestCase):
    def test_reused_address_is_not_newest_wins(self):
        old, new = record(), record(1, born=300, retired=0)
        ranges = p.RangeMap([new, old])
        self.assertIs(ranges.lookup(0x1000, 100), old)
        self.assertIs(ranges.lookup(0x10fc, 199), old)
        self.assertIsNone(ranges.lookup(0x1000, 200))
        self.assertIsNone(ranges.lookup(0x1000, 299))
        self.assertIs(ranges.lookup(0x1000, 300), new)
        self.assertIsNone(ranges.lookup(0x1100, 300))
        self.assertIsNone(ranges.lookup(0x1000))

    def test_legacy_overlap_fails_closed(self):
        ranges = p.RangeMap([record(born=0, retired=0), record(1, born=0, retired=0)])
        self.assertIsNone(ranges.lookup(0x1000, 150))

    def test_no_32_record_lookback_limit(self):
        outer = record(end=0x10000)
        inner = [record(i+1, 0x1100+i*8, 0x1104+i*8) for i in range(100)]
        self.assertIs(p.RangeMap([outer] + inner).lookup(0x8000, 150), outer)

    def test_active_overlapping_ranges_are_ambiguous(self):
        self.assertIsNone(p.RangeMap([record(), record(1)]).lookup(0x1000, 150))

    def test_worker_selection_uses_jit_pcs_not_thread_name(self):
        samples = [p.Sample(0, 10000, (0x9999,), thread="Main Thread"),
                   p.Sample(0, 100, (0x1000,), thread="binary 0x123", wall_time_ns=150),
                   p.Sample(0, 1000, (0x9999,), thread="EmuThread")]
        self.assertEqual(p.choose_jit_thread([record()], samples), "binary 0x123")

    def test_leaf_callers_do_not_double_count_inclusive_syscalls(self):
        samples = [p.Sample(0, 100, (), ("__mmap", "map_page", "0x1234", "resolver")),
                   p.Sample(0, 200, (), ("__mmap", "map_page", "0x5678", "resolver")),
                   p.Sample(0, 500, (), ("other", "__mmap", "resolver"))]
        costs = p.leaf_caller_costs(samples, {"__mmap"})
        self.assertEqual(dict(costs), {("__mmap", ("map_page", "resolver")): 300})


if __name__ == "__main__":
    unittest.main()
