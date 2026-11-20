import io
import pathlib
import struct
import tempfile
import unittest
from unittest import mock
from tools import x86_native_pc_samples as native, x86_jit_profile as profile
from tools import x86_native_pc_entry_audit as entry_audit


def data(rows):
    return native.MAGIC + native.HEADER.pack(32, len(rows), 100000, 1, 1,
        1000, 2000, 1000000, len(rows), 0, 0, 0) + b"".join(native.RECORD.pack(*r) for r in rows)


class NativeSamplesTests(unittest.TestCase):
    def read(self, raw):
        source = io.BytesIO(raw)
        return list(native.read_records(source, native.read_header(source)))

    def test_exact_pc_and_timestamps(self):
        rows = [(1030, 0x1000, 20, 1029), (1040, 0x1004, 21, 1039)]
        self.assertEqual(self.read(data(rows)), rows)

    def test_bad_records_rejected_not_rounded(self):
        for row in [(1030, 0x1001, 20, 1029), (999, 0x1000, 20, 998),
                    (2001, 0x1000, 20, 2000), (1030, 0x1000, 20, 1031)]:
            with self.assertRaises(ValueError):
                self.read(data([row]))

    def test_truncation_and_trailing_bytes(self):
        raw = data([(1030, 0x1000, 20, 1029)])
        for bad in (raw[:10], raw[:80], raw[:-1], raw + b"x"):
            with self.assertRaises(ValueError):
                self.read(bad)

    def test_counts_are_not_mislabeled_cpu_nanoseconds(self):
        value = native.count_units({"self_ns": 4, "nested": [{"cost_ns": {"nop": 3}}]})
        self.assertEqual(value, {"self_samples": 4, "nested": [{"cost_samples": {"nop": 3}}]})

    def test_lifetime_mapping_and_frame_filter_and_hot_output(self):
        record = profile.Record(0, 0, 0, "block", 0x1000, 0x1008,
            0x4000, 0x4000, 1, 1, 0, 0, 0, 0, 0,
            born_unix_ns=1000020, retired_unix_ns=1000035, guest_code=b"\x90")
        record.cells[0] = profile.Cell(0x4000, 0x90, 0, 0, 1)
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            sample, manifest = root/"samples", root/"jit.tsv"
            sample.write_bytes(data([(1030, 0x1000, 20, 1029), (1040, 0x1000, 20, 1039),
                                    (1050, 0x1000, 21, 1049)]))
            manifest.write_text("")
            (root/"jit.tsv.code").write_bytes(b"X86JITCODE1\0\0\0\0\0" +
                struct.pack("<QQQQII", 1, 0, 0x1000, 8, 0xd503201f, 0xd65f03c0))
            with mock.patch.object(profile, "load_manifest", return_value=[record]):
                result = native.analyze(sample, manifest, 20, 21)
            self.assertEqual(result["selected_samples"], 2)
            self.assertEqual(result["mapped_jit_samples"], 1)
            self.assertEqual(result["entry_offset_samples"], {0: 1})
            self.assertEqual(result["unmapped_reason_samples"], {"outside-lifetime": 1})
            self.assertNotIn("runtime_sampled_ns", result)
            native.write_hot(root/"hot", result, 1)
            self.assertIn("NOT on-CPU", (root/"hot/index.md").read_text())

    def test_independent_entry_audit_never_resolves_ranges_or_markers(self):
        record = profile.Record(0, 0, 0, "block", 0x1000, 0x1018,
                                0x4000, 0x4000, 1, 1, 0, 0, 0, 0, 0)
        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            (root/"native-pc.bin").write_bytes(data(
                [(1030, 0x1000, 4027, 1029), (1040, 0x1010, 4027, 1039)]))
            (root/"jit.tsv.code").write_bytes(b"X86JITCODE1\0\0\0\0\0" +
                struct.pack("<QQQQ6I", 1, 0, 0x1000, 24,
                    *([0xd503201f] * 4), 0x9280000b, 0xd65f03c0))
            with mock.patch.object(profile, "load_manifest", return_value=[record]), \
                 mock.patch.object(profile.RangeMap, "resolve", side_effect=AssertionError), \
                 mock.patch.object(profile, "marker_for", side_effect=AssertionError):
                result = entry_audit.audit(root)
            self.assertEqual(result["exact_pc_word_counts"],
                             {"+00:word=d503201f": 1, "+10:word=9280000b": 1})
            self.assertEqual(result["landing_samples"], 1)
            self.assertEqual(result["landing_addresses"], 1)
            self.assertEqual(result["landing_top_share"]["1"], 1)
            self.assertEqual(result["top_landings"][0]["guest_identities"],
                             [{"eip": "00004000", "cells": 1}])


if __name__ == "__main__":
    unittest.main()
