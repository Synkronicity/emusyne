"""Check lifetime attribution and sample conservation before trusting a JIT profile."""
import importlib.util
from pathlib import Path
import tempfile
import unittest

spec = importlib.util.spec_from_file_location("whp_jit_profile", Path(__file__).with_name("analyze-whp-jit-profile.py"))
profile = importlib.util.module_from_spec(spec)
spec.loader.exec_module(profile)
from x86_jit_profile import Record, Marker


def record(seq, born, retired=0):
    return Record(seq, seq, 0, "block", 0x5000, 0x5020, 0x401000, 0x1000,
                  2, 4, 1, 0, 0, 0, 0, born_unix_ns=born, retired_unix_ns=retired)


class AttributionTests(unittest.TestCase):
    def test_reused_arena(self):
        old, new = record(1, 100, 200), record(2, 200)
        index = profile.CodeIndex([old, new])
        self.assertIs(index.resolve(0x501f, 199)[0], old)
        self.assertIs(index.resolve(0x5000, 200)[0], new)
        self.assertEqual(index.resolve(0x5020, 200), (None, "unmapped"))
        self.assertEqual(index.resolve(0x5000, 99), (None, "no live record"))
        self.assertEqual(index.resolve(0x5000, 0), (None, "missing sample timestamp"))

    def test_ambiguous_lifetime(self):
        index = profile.CodeIndex([record(1, 100), record(2, 200)])
        self.assertEqual(index.resolve(0x5000, 210), (None, "ambiguous lifetime"))

    def test_missing_birth_is_not_guessed(self):
        self.assertEqual(profile.CodeIndex([record(1, 0)]).resolve(0x5000, 210),
                         (None, "no live record"))

    def test_conservation_and_frame_filter(self):
        para = record(1, 100)
        para.markers = [Marker(0, 100, 0, "para-entry"), Marker(8, 101, 0, "para-body")]
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            linker, samples = root / "image.map", root / "samples.csv"
            linker.write_text("1000 100 16 .text\n1000 0 16             function\n")
            samples.write_text("# image_base=0x100000 period_ms=10\nframe,rip,rsp,in_fault,unix_ns\n"
                               "7299,0x5000,0x0,0,210\n"
                               "7300,0x5000,0x0,0,210\n"
                               "7300,0x5008,0x0,0,210\n"
                               "7301,0x101000,0x0,1,210\n"
                               "7301,0x9000,0x0,0,210\n"
                               "10950,0x5000,0x0,0,210\n")
            result, blocks, locations = profile.analyze(samples, linker, [para], 7300, 10950)
        self.assertEqual(result["samples"], 4)
        self.assertEqual(result["inside_fault_callback"], 1)
        self.assertEqual(blocks[1], 2)
        self.assertEqual(sum(locations.values()), 2)
        self.assertEqual({r["category"]: r["samples"] for r in result["categories"]},
                         {"para": 2, "executable": 1, "unmapped": 1})


if __name__ == "__main__":
    unittest.main()
