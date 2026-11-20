import collections
import pathlib
import struct
import tempfile
import unittest

from tools import x86_jit_ledger as ledger
from tools import x86_jit_profile as profile


def words(*values):
    return struct.pack("<" + "I"*len(values), *values)


class LedgerTests(unittest.TestCase):
    def test_auto_worker_uses_mapped_time_and_retains_host_self_time(self):
        rec = profile.Record(0, 0, 0, "block", 0x1000, 0x1010,
                             0x4000, 0x4000, 1, 1, 0, 0, 0, 0, 0)
        ranges = profile.RangeMap([rec])
        buckets = collections.defaultdict(ledger.RuntimeBucket)
        for name, pc, ns in [("EmuThread", 0x9999, 5000),
                             ("binary 0x123", 0x1000, 100),
                             ("binary 0x123", 0x9999, 200)]:
            buckets[name].add(profile.Sample(0, ns, (pc,), ("leaf",), thread=name), ranges)
        name, bucket = ledger.select_runtime_bucket(buckets, "auto")
        self.assertEqual(name, "binary 0x123")
        self.assertEqual(bucket.totals["runtime_ns"], 300)
        self.assertEqual(sum(bucket.weights.values()), 100)
        self.assertEqual(bucket.host["leaf"], 200)
        self.assertEqual(sum(bucket.unmapped.values()), 200)

    def test_auto_worker_with_no_mapped_code_fails_closed(self):
        with self.assertRaisesRegex(SystemExit, "No sampled thread"):
            ledger.select_runtime_bucket({}, "auto")

    def test_branch_skips_literal_that_decodes_as_instruction(self):
        code = words(0x14000003, 0xd503201f, 0xd503201f, 0x52800020, 0xd65f03c0, 0)
        decoded = ledger.decode_reachable(code, 0x1000)
        self.assertEqual(set(decoded), {0, 12, 16})
        self.assertEqual(decoded[0].category, "branch")
        self.assertEqual(decoded[16].category, "return")

    def test_conditional_branch_visits_both_arms(self):
        # cbz x0,+8; ret; nop; ret
        decoded = ledger.decode_reachable(words(0xb4000040, 0xd65f03c0,
                                                 0xd503201f, 0xd65f03c0), 0x1000)
        self.assertEqual(set(decoded), {0, 4, 8, 12})

    def test_frame_access_not_claimed_as_exact_spill(self):
        decoded = ledger.decode_reachable(words(0xf90007e0, 0xf94007e0, 0xd65f03c0), 0x1000)
        self.assertEqual(decoded[0].category, "store")
        self.assertEqual(decoded[4].category, "load")
        self.assertEqual(decoded[0].frame_access, "sp+8")

    def test_ledger_time_and_footprint_conserve(self):
        code = words(0x14000003, 0xd503201f, 0xd503201f, 0x52800020, 0xd65f03c0, 0)
        rec = profile.Record(0, 0, 0, "block", 0x1000, 0x1018, 0x4000, 0x4000,
                             1, 1, 0, 0, 0, 0, 0)
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)/"code"
            path.write_bytes(b"X86JITCODE1\0\0\0\0\0" + struct.pack("<QQQQ", 1, 0, 0x1000, len(code)) + code)
            report = ledger.make_ledger([rec], path, {(0, 13): 100, (0, 16): 300}, 1000)
        self.assertEqual(report["static_counts"]["decoded_instructions"], 3)
        self.assertEqual(report["static_counts"]["unclassified_or_data_bytes"], 12)
        self.assertEqual(report["mapped_jit_ns"], 400)
        self.assertEqual(sum(report["sampled_region_ns"].values()), 400)
        self.assertEqual(report["mapped_but_undecoded_ns"], 0)
        self.assertEqual(report["instruction_interior_export_ns"], 100)
        self.assertEqual(sum(sum(v.values()) for v in report["sampled_region_instruction_ns"].values()), 400)

    def test_truncated_sidecar_rejected(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)/"code"
            path.write_bytes(b"X86JITCODE1\0\0\0\0\0" + struct.pack("<QQQQ", 1, 0, 0x1000, 8) + b"1234")
            with self.assertRaisesRegex(ValueError, "truncated"):
                list(ledger.code_records(path))

    def test_mutable_thunk_has_time_but_no_claimed_disassembly(self):
        rec = profile.Record(0, 0, 0, "entry-thunk", 0x1000, 0x1010,
                             0x4000, 0x4000, 0, 0, 0, 0, 0, 0, 0)
        with tempfile.TemporaryDirectory() as tmp:
            path = pathlib.Path(tmp)/"code"
            path.write_bytes(b"X86JITCODE1\0\0\0\0\0" +
                             struct.pack("<QQQQ", 1, 0, 0x1000, 0))
            report = ledger.make_ledger([rec], path, {(0, 1): 100}, 300)
        self.assertEqual(report["mutable_thunk_self_ns"], 100)
        self.assertEqual(report["sampled_region_ns"], {"entry-thunk": 100})
        self.assertEqual(report["static_counts"], {"mutable_thunk_bytes": 16})
        self.assertEqual(report["sampled_instruction_class_ns"], {})
        self.assertEqual(report["mapped_but_undecoded_ns"], 0)
        self.assertEqual(report["annotated_hot_blocks"], {})
        self.assertEqual(report["blocks"], [])


if __name__ == "__main__":
    unittest.main()
