import collections
import contextlib
import io
import importlib.util
import pathlib
import tempfile
import unittest
from unittest import mock

from tools import x86_jit_profile as profile


class CiPathClassificationTests(unittest.TestCase):
    def test_old_and_current_ci_entries_are_not_device_work(self):
        for entry in ("run_cached_ci", "run_cached_chain", "run_cached_tier"):
            result = profile.SymbolReport()
            sample = profile.Sample(10, 1000, (1, 2),
                                    ("void cached_dispatch<test>()", f"X86::core<P2>::{entry}()"))
            profile.add_symbol_sample(result, sample)
            self.assertEqual(result.by_execution_path, {"cached CI chain": 1000})
            self.assertEqual(result.by_cached_family, {"CI instruction dispatch/body": 1000})

    def test_region_edge_is_block_bookkeeping(self):
        self.assertEqual(profile.ci_leaf_family("void X86::core<P2>::cached_region_edge<true>()"),
                         "CI block boundary/cache")


class MarkerIntervalTests(unittest.TestCase):
    def test_cfg_topology_distinguishes_legacy_unknown_from_linear(self):
        row = "R\t0\t1\t0\tblock\t1000\t1100\t4000\t8000\t12\t24\t1b\t0\t0\t0\t0\n"
        self.assertIsNone(self.load_record(row).cfg_blocks)
        self.assertEqual(self.load_record(row + "Q\t0\t0\n").cfg_blocks, 0)
        self.assertEqual(self.load_record(row + "Q\t0\t4\n").cfg_blocks, 4)
        for extra in ("Q\t0\t-1\n", "Q\t0\t13\n", "Q\t0\t4\nQ\t0\t4\n"):
            with self.assertRaisesRegex(SystemExit, "invalid CFG topology"):
                self.load_record(row + extra)

    def test_cfg_snapshot_hashes_instruction_sources_without_skipped_bytes(self):
        code = bytes.fromhex("33c9eb0e40ebd8")
        h = 14695981039346656037
        for byte in code:
            h = ((h ^ byte) * 1099511628211) & ((1 << 64)-1)
        text = (f"R\t0\t1\t0\tblock\t1000\t1100\t4000\t8000\t4\t21\t1b\t0\t0\t{h:x}\t0\n"
                "C\t0\t0\t4000\t33\t00\tc9\t2\nC\t0\t1\t4002\teb\t00\t00\t2\n"
                "C\t0\t2\t4012\t40\t00\t00\t1\nC\t0\t3\t4013\teb\t00\t00\t2\n"
                f"G\t0\t{code.hex()}\n")
        self.assertEqual(self.load_record(text).guest_code, code)
        with self.assertRaisesRegex(SystemExit, "invalid guest snapshot source layout"):
            self.load_record(text.replace("4012", "4001"))
        self.assert_left_out(text.replace(code.hex(), code.hex() + "90"))

    def test_paired_crc_snapshot_and_independent_lanes(self):
        code = b"123456789"
        value = 0x1CF96D7C340BC6D9
        text = ("R\t0\t1\t0\tblock\t1000\t1010\t4000\t8000\t9\t9\t1b\t0\t0\t"
                f"{value:016x}\t0\nG\t0\t{code.hex()}\n")
        self.assertEqual(self.load_record(text).guest_code, code)
        for mask in (1, 1 << 32):
            self.assert_left_out(text.replace(f"{value:016x}", f"{value ^ mask:016x}"))

    def test_guest_snapshot_hash_and_length(self):
        code = bytes.fromhex("90c3")
        h = 14695981039346656037
        for byte in code:
            h = ((h ^ byte) * 1099511628211) & ((1 << 64)-1)
        text = ("R\t0\t1\t0\tblock\t1000\t1010\t4000\t8000\t2\t2\t1b\t0\t0\t"
                f"{h:016x}\t0\nG\t0\t90c3\n")
        self.assertEqual(self.load_record(text).guest_code, code)
        self.assert_left_out(text.replace("G\t0\t90c3", "G\t0\t90cc"))

    @unittest.skipUnless(importlib.util.find_spec("xxhash"), "optional XXH3 snapshots require xxhash")
    def test_xxh3_guest_snapshot_hash_and_length(self):
        import xxhash
        for code in (bytes.fromhex("90c3"), bytes(range(255))):
            h = xxhash.xxh3_64_intdigest(code)
            text = ("# code-hash=xxh3-64\n"
                    f"R\t0\t1\t0\tblock\t1000\t1010\t4000\t8000\t2\t{len(code)}\t1b\t0\t0\t"
                    f"{h:016x}\t0\nG\t0\t{code.hex()}\n")
            self.assertEqual(self.load_record(text).guest_code, code)
            changed = bytes([code[0] ^ 1]) + code[1:]
            self.assert_left_out(text.replace(f"G\t0\t{code.hex()}", f"G\t0\t{changed.hex()}"))
            self.assert_left_out(text.replace(f"G\t0\t{code.hex()}", f"G\t0\t{code[:-1].hex()}"))
            with mock.patch.dict("sys.modules", {"xxhash": None}):
                with self.assertRaisesRegex(SystemExit, "XXH3 snapshots require Python package xxhash"):
                    self.load_record(text)

    @unittest.skipUnless(importlib.util.find_spec("xxhash"), "optional XXH3 snapshots require xxhash")
    def test_xxh3_sparse_snapshot(self):
        import xxhash
        code = bytes.fromhex("33c9eb0e40ebd8")
        h = xxhash.xxh3_64_intdigest(code)
        text = ("# code-hash=xxh3-64\n"
                f"R\t0\t1\t0\tblock\t1000\t1100\t4000\t8000\t4\t21\t1b\t0\t0\t{h:x}\t0\n"
                "C\t0\t0\t4000\t33\t00\tc9\t2\nC\t0\t1\t4002\teb\t00\t00\t2\n"
                "C\t0\t2\t4012\t40\t00\t00\t1\nC\t0\t3\t4013\teb\t00\t00\t2\n"
                f"G\t0\t{code.hex()}\n")
        self.assertEqual(self.load_record(text).guest_code, code)
        with self.assertRaisesRegex(SystemExit, "invalid guest snapshot source layout"):
            self.load_record(text.replace("4012", "4001"))

    def test_unknown_snapshot_hash_is_rejected(self):
        with self.assertRaisesRegex(SystemExit, "unsupported code hash"):
            self.load_record("# code-hash=unknown\n")

    def assert_left_out(self, text: str) -> None:
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            record = self.load_record(text)
        self.assertEqual(record.guest_code, b"")
        self.assertIn("do not match their record's length or hash; left out: 0", stderr.getvalue())

    def test_snapshot_past_its_cells_is_kept(self):
        # A block that compiles in the callee of its last call: the hash and snapshot take in the callee's bytes.
        code = bytes.fromhex("85c074f3e8d4f5ffff5357")
        h = 14695981039346656037
        for byte in code:
            h = ((h ^ byte) * 1099511628211) & ((1 << 64)-1)
        text = (f"R\t0\t1\t0\tblock\t1000\t1100\t4000\t8000\t3\t9\t1b\t0\t0\t{h:x}\t0\n"
                "C\t0\t0\t4000\t85\t00\tc0\t2\nC\t0\t1\t4002\t74\t00\t00\t2\n"
                "C\t0\t2\t4004\te8\t00\t00\t5\n"
                f"G\t0\t{code.hex()}\n")
        stderr = io.StringIO()
        with contextlib.redirect_stderr(stderr):
            self.assertEqual(self.load_record(text).guest_code, code)
        self.assertIn("1 guest snapshots run past their cells", stderr.getvalue())

    def load_record(self, text: str) -> profile.Record:
        with tempfile.TemporaryDirectory() as directory:
            path = pathlib.Path(directory) / "profile.tsv"
            path.write_text(text, encoding="utf-8")
            records = profile.load_manifest(path)
        self.assertEqual(len(records), 1)
        return records[0]

    def test_l2_miss_host_dispatch_collision(self) -> None:
        record = self.load_record(
            "R\t0\t1\t0\tdriver\t0000000000001000\t0000000000001080\t"
            "00000000\t00000000\t0\t0\t00\t0\t0\t0000000000000000\t"
            "0000000000000000\n"
            # This is the current manifest order after the C++ writer's kind sort.
            "M\t0\t32\t24\t0\tdriver-host-dispatch\n"
            "M\t0\t32\t29\t0\tdriver-l2-miss\n"
            "M\t0\t64\t25\t0\tdriver-resolver\n"
        )

        tied = [marker.name for marker in record.markers if marker.offset == 32]
        self.assertEqual(tied, ["driver-l2-miss", "driver-host-dispatch"])
        self.assertIsNone(profile.marker_for(record, record.start + 31))
        self.assertEqual(profile.marker_for(record, record.start + 32).name,
                         "driver-host-dispatch")
        self.assertEqual(profile.marker_for(record, record.start + 63).name,
                         "driver-host-dispatch")
        self.assertEqual(profile.marker_for(record, record.start + 64).name,
                         "driver-resolver")

        spans = {marker.name: (first, last) for marker, first, last in
                 profile.marker_spans(record) if marker is not None}
        self.assertEqual(spans["driver-l2-miss"], (32, 32))
        self.assertEqual(spans["driver-host-dispatch"], (32, 64))

        by_region = collections.Counter()
        profile.record_footprint(record, by_region, collections.Counter())
        self.assertIn("driver-l2-miss", by_region)
        self.assertEqual(by_region["driver-l2-miss"], 0)
        self.assertEqual(by_region["driver-host-dispatch"], 32)

    def test_ordinary_body_cell_tie_keeps_kind_order(self) -> None:
        record = self.load_record(
            "R\t0\t1\t0\tblock\t0000000000002000\t0000000000002040\t"
            "00001000\t00002000\t1\t1\t1f\t0\t0\t0000000000000000\t"
            "0000000000000000\n"
            "M\t0\t0\t1\t0\tblock-entry\n"
            # Deliberately reverse their input order; normal kind/index ordering must survive.
            "M\t0\t16\t3\t0\tcell\n"
            "M\t0\t16\t2\t0\tblock-body\n"
            "M\t0\t48\t4\t0\tblock-epilogue\n"
            "C\t0\t0\t00001000\t90\t00\t00\t1\n"
        )

        tied = [marker.name for marker in record.markers if marker.offset == 16]
        self.assertEqual(tied, ["block-body", "cell"])
        self.assertEqual(profile.marker_for(record, record.start + 16).name, "cell")
        spans = {(marker.name, marker.index): (first, last)
                 for marker, first, last in profile.marker_spans(record)
                 if marker is not None}
        self.assertEqual(spans[("block-body", 0)], (16, 16))
        self.assertEqual(spans[("cell", 0)], (16, 48))


class XmlSampleStreamTests(unittest.TestCase):
    def test_tagged_backtrace_wrapper_and_nested_references(self):
        xml = b'''<data>
<row><sample-time>1</sample-time><thread fmt="emu"/><weight>10</weight>
<tagged-backtrace id="1"><backtrace id="2"><frame addr="0x1234" name="hot"/></backtrace>
<uint64>0</uint64></tagged-backtrace></row>
<row><sample-time>2</sample-time><thread fmt="emu"/><weight>20</weight><tagged-backtrace ref="1"/></row>
<row><sample-time>3</sample-time><thread fmt="emu"/><weight>30</weight>
<tagged-backtrace><backtrace ref="2"/></tagged-backtrace></row></data>'''
        samples = profile.load_xml_samples(xml, '')
        self.assertEqual([s.addresses for s in samples], [(0x1234,)] * 3)
        self.assertEqual(sum(s.weight_ns for s in samples), 60)

    XML = b"""<?xml version="1.0"?>
<trace-query-result><node>
<row><sample-time id="1">100</sample-time><thread id="2" fmt="Other Thread"/>
<weight id="3">100000</weight><backtrace id="4">
<frame id="5" name="leaf" addr="0x10"/><frame id="6" name="caller" addr="0x20"/>
</backtrace></row>
<row><sample-time id="7">200</sample-time><thread id="8" fmt="EmuThread 0x123"/>
<weight ref="3"/><backtrace ref="4"/></row>
<row><sample-time ref="7"/><thread ref="8"/><weight ref="3"/><backtrace id="9">
<frame ref="5"/></backtrace></row>
</node></trace-query-result>"""

    def test_stream_resolves_references_defined_by_filtered_row(self) -> None:
        samples = profile.load_xml_samples(self.XML, "emuthread")

        self.assertEqual(len(samples), 2)
        self.assertEqual(samples[0].time_ns, 200)
        self.assertEqual(samples[0].weight_ns, 100000)
        self.assertEqual(samples[0].addresses, (0x10, 0x20))
        self.assertEqual(samples[0].symbols, ("leaf", "caller"))
        self.assertEqual(samples[1].addresses, (0x10,))
        self.assertEqual(samples[1].thread, "EmuThread 0x123")

    def test_backtrace_reference_reuses_compact_tuples(self) -> None:
        samples = profile.load_xml_samples(self.XML, "")

        self.assertEqual(len(samples), 3)
        self.assertIs(samples[0].addresses, samples[1].addresses)
        self.assertIs(samples[0].symbols, samples[1].symbols)

    def test_consumer_path_does_not_retain_samples(self) -> None:
        consumed: list[profile.Sample] = []

        retained = profile.load_xml_sample_stream(io.BytesIO(self.XML), "emuthread",
                                                  consumed.append)

        self.assertEqual(retained, [])
        self.assertEqual(len(consumed), 2)

    def test_stream_removes_only_forbidden_xml_1_0_control_bytes(self) -> None:
        dirty = self.XML.replace(b'name="leaf"', b'name="le\x01\x0baf\t"')

        samples = profile.load_xml_samples(dirty, "emuthread")
        filtered = profile.Xml10ControlFilter(io.BytesIO(b"a\x01\x0bb\t\nc\r"))

        # XML normalizes a retained attribute tab to a space; the direct filter assertion proves
        # that tab, newline, and carriage return remain available to the parser.
        self.assertEqual(samples[0].symbols[0], "leaf ")
        self.assertEqual(filtered.read(), b"ab\t\nc\r")

    def test_canonical_segments_match_current_benchmark(self) -> None:
        self.assertEqual(
            profile.CANONICAL_FRAME_SEGMENTS,
            (
                ("firmware", 0, 1200),
                ("windows_boot", 1200, 4000),
                ("deus_load", 4000, 6149),
                ("late_load_transition", 6149, 7300),
                ("steady_gameplay", 7300, 10950),
            ),
        )

    def test_stream_retains_binary_identity_through_frame_references(self) -> None:
        xml = b"""<?xml version="1.0"?>
<trace-query-result><node>
<row><sample-time>100</sample-time><thread fmt="EmuThread"/><weight>100000</weight>
<backtrace id="1"><frame id="2" name="0x1011" addr="0x1011">
<binary id="3" path="/tmp/emusyne-gui" load-addr="0x1000" arch="arm64"/>
</frame><frame id="4" name="0x1015" addr="0x1016"><binary ref="3"/></frame></backtrace></row>
<row><sample-time>200</sample-time><thread fmt="EmuThread"/><weight>100000</weight>
<backtrace><frame ref="2"/><frame ref="4"/></backtrace></row>
</node></trace-query-result>"""

        metadata = profile.TraceMetadata()
        samples = profile.load_xml_sample_stream(
            io.BytesIO(xml), "emuthread", metadata=metadata)

        expected = profile.BinaryImage("/tmp/emusyne-gui", 0x1000, "arm64")
        self.assertEqual(samples[0].images, (expected, expected))
        self.assertEqual(samples[1].images, samples[0].images)
        self.assertEqual(metadata.binaries, {expected})


class FullJitReportTests(unittest.TestCase):
    def test_generated_report_attributes_sampled_time_by_memory_tier(self) -> None:
        records = [
            profile.Record(0, 1, 0, "block", 0x1000, 0x1100, 0x10, 0x20,
                           1, 1, 0x1B, 2, 0, 0, 0),
            profile.Record(1, 1, 0, "block", 0x2000, 0x2100, 0x20, 0x30,
                           1, 1, 0x1B, 2, 1, 0, 0),
        ]
        samples = [
            profile.Sample(10, 100, (0x1004,), ("raw",), "EmuThread"),
            profile.Sample(20, 300, (0x2004,), ("checked",), "EmuThread"),
        ]

        with mock.patch("tools.x86_jit_profile.print_rank") as print_rank:
            with contextlib.redirect_stdout(io.StringIO()):
                profile.report(records, samples, 0, 100, 20, False)

        tier_call = next(call for call in print_rank.call_args_list
                         if call.args[0] == "JIT memory tier")
        self.assertEqual(tier_call.args[1], collections.Counter({1: 300, 0: 100}))
        self.assertEqual(tier_call.args[2], 400)
        self.assertEqual(tier_call.args[4](0), "raw reads + raw writes")
        self.assertEqual(tier_call.args[4](1), "raw reads + checked writes")

    def test_anonymous_pc_symbol_detection_is_deliberately_narrow(self) -> None:
        self.assertTrue(profile.is_anonymous_pc_symbol("<unknown>"))
        self.assertTrue(profile.is_anonymous_pc_symbol("0x1234abcd"))
        self.assertFalse(profile.is_anonymous_pc_symbol("helper + 0x10"))
        self.assertFalse(profile.is_anonymous_pc_symbol("0x1234abcd extra"))

    def test_compiler_report_aggregates_all_threads_and_excludes_other_work(self) -> None:
        result = profile.CompilerReport()
        compile_in = "X86::x86_native_jit<(X86::variants)6>::compile_in(...)"
        samples = (
            profile.Sample(100, 100_000, (0x10,),
                           ("make_live_from_mem", "generate_func_code", "MIR_link", compile_in),
                           "worker 1"),
            profile.Sample(200, 200_000, (0x20,),
                           ("emit_cell", compile_in), "worker 2"),
            profile.Sample(300, 400_000, (0x30,),
                           ("unrelated",), "worker 3"),
        )

        accepted = [profile.add_compiler_sample(result, sample) for sample in samples]

        self.assertEqual(accepted, [True, True, False])
        self.assertEqual(result.sample_count, 2)
        self.assertEqual(result.total, 300_000)
        self.assertEqual(result.by_thread,
                         collections.Counter({"worker 2": 200_000, "worker 1": 100_000}))
        self.assertEqual(result.by_phase,
                         collections.Counter({"native frontend/emitter": 200_000,
                                              "MIR liveness/register allocation": 100_000}))
        self.assertEqual(result.by_inclusive[compile_in], result.total)

    @mock.patch("tools.x86_jit_profile.subprocess.check_output")
    def test_binary_symbolication_batches_only_matching_raw_frames(self, check_output) -> None:
        image = profile.BinaryImage("/tmp/emusyne-gui", 0x1000, "arm64")
        sample = profile.Sample(
            100, 100_000, (0x1011, 0x8001, 0x1015),
            ("0x1011", "0x8001", "already named"), "EmuThread",
            (None, None, image),
        )
        check_output.side_effect = (
            "Load command 1\n      segname __TEXT\n       vmsize 0x100\n",
            "X86::x86_native_jit<(X86::variants)6>::compile_in(...) "
            "(in emusyne-gui) + 17\n",
        )

        samples, changed = profile.symbolicate_binary_samples(
            [sample], pathlib.Path("/tmp/emusyne-gui"), {image})

        self.assertEqual(changed, 1)
        self.assertEqual(
            samples[0].symbols,
            ("X86::x86_native_jit<(X86::variants)6>::compile_in(...)",
             "0x8001", "already named"),
        )
        self.assertTrue(profile.is_native_compile_sample(samples[0]))
        self.assertEqual(
            check_output.call_args_list,
            [mock.call(["otool", "-l", str(pathlib.Path("/tmp/emusyne-gui"))], text=True),
             mock.call(
                 ["atos", "-o", str(pathlib.Path("/tmp/emusyne-gui")), "-arch", "arm64", "-l", "0x1000",
                  "0x1011"],
                 text=True,
             )],
        )


if __name__ == "__main__":
    unittest.main()
