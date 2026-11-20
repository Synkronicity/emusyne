"""Exercise the streaming tool independently of the emulator/vendor dependencies."""
import json
import os
import pathlib
import shlex
import subprocess
import tempfile
import unittest

ROOT = pathlib.Path(__file__).resolve().parent.parent
ACCESS = "access R 0x100000 0x400000 4 wb ram 0x1000 0x2400 0 wb wb\n"


class StreamingTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix="p6-memory-timing-tests-")
        cls.binary = pathlib.Path(cls.directory.name) / "analyzer"
        cls.native_tests = pathlib.Path(cls.directory.name) / "native-tests"
        compiler = shlex.split(os.environ.get("CXX", "c++"))
        flags = ["-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-pedantic"]
        for source, output in [("x86_memory_timing.cpp", cls.binary),
                               ("test_x86_memory_timing.cpp", cls.native_tests)]:
            subprocess.run(compiler + flags + [str(ROOT / "tools" / source),
                           "-o", str(output)], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def run_tool(self, events, *args, valid=True):
        result = subprocess.run([str(self.binary), *args], input=events,
                                text=True, capture_output=True, check=False)
        self.assertEqual(result.returncode, 0 if valid else 1, result.stderr)
        return result

    def rows(self, events, *args):
        return [json.loads(line) for line in self.run_tool(events, *args).stdout.splitlines()]

    def test_native_reference_matrix(self):
        result = subprocess.run([str(self.native_tests)], text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn("checks passed", result.stdout)
        print(result.stdout.strip())

    def test_help_exits_without_reading_stdin(self):
        result = self.run_tool("not a stream", "--help")
        self.assertIn("memory-timing-v1", result.stdout)

    def test_help_example_runs(self):
        help_text = self.run_tool("", "--help").stdout.split("Example:\n", 1)[1]
        rows = self.rows(help_text)
        self.assertTrue(rows[-1]["complete"])

    def test_warm_frames_and_totals(self):
        rows = self.rows("memory-timing-v1\n" + ACCESS + "frame 4\n" +
                         ACCESS + "frame 5\nend\n")
        self.assertEqual(rows[0]["model"], "p2")
        self.assertFalse(rows[0]["calibrated_cycles"])
        self.assertEqual(rows[1]["counts"]["dtlb_misses"], 1)
        self.assertEqual(rows[2]["counts"]["dtlb_misses"], 0)
        self.assertEqual(rows[2]["counts"]["l1d_misses"], 0)
        self.assertEqual(rows[-1]["counts"]["loads"], 2)
        self.assertTrue(rows[-1]["complete"])

    def test_presets(self):
        for name, size, ways in [("p2", 512*1024, 4), ("p3-katmai", 512*1024, 4),
                                 ("p3-coppermine", 256*1024, 8)]:
            with self.subTest(model=name):
                c = self.rows("memory-timing-v1\nend\n", "--model", name)[0]
                self.assertEqual((c["l2_bytes"], c["l2_ways"]), (size, ways))

    def test_update_and_device_categories(self):
        rows = self.rows("memory-timing-v1\n"
                         "ad 0x2400 0x400007 0x400067 wb\n"
                         "access R 0xa0000 0xa0000 4 uc mmio - - 0 wb wb\n"
                         "port R 0x3da 1\nport W 0x3c0 1\nend\n")
        c = rows[-1]["counts"]
        self.assertEqual((c["observed_ad_updates"], c["observed_a_sets"],
                          c["observed_d_sets"]), (1, 1, 1))
        self.assertEqual((c["mmio_reads"], c["port_reads"], c["port_writes"]), (1, 1, 1))

    def test_all_models_share_stream_without_sharing_cache_state(self):
        trace = "memory-timing-v1\n" + ACCESS + "frame 0\n" + ACCESS + "frame 1\nend\n"
        together = self.rows(trace, "--model", "all")
        for name in ["p2", "p3-katmai", "p3-coppermine"]:
            apart = self.rows(trace, "--model", name)
            self.assertEqual([row for row in together if row["model"] == name], apart)

    def test_bad_streams_fail_without_complete_summary(self):
        bad = ["", "end\n", "memory-timing-v1\n", "memory-timing-v1\n" + ACCESS,
               "memory-timing-v1\nend\nframe 0\n", "memory-timing-v1\nunknown\nend\n",
               "memory-timing-v1\nframe 5\nframe 5\nend\n",
               "memory-timing-v1\nframe 5\nframe 4\nend\n",
               "memory-timing-v1\ncr3 -1 0\nend\n",
               "memory-timing-v1\ncr3 0x100000000 0\nend\n",
               "memory-timing-v1\ncr3 0x1000 2\nend\n",
               "memory-timing-v1\nport R 0x3da 0\nend\n",
               "memory-timing-v1\n" + ACCESS.replace("wb ram", "wc ram") + "end\n",
               "memory-timing-v1\n" + ACCESS.replace("0x2400", "-") + "end\n",
               "memory-timing-v1\n" + ACCESS.replace(" 4 wb", " 4097 wb") + "end\n",
               "memory-timing-v1\n" + ACCESS.rstrip() + " extra\nend\n"]
        for text in bad:
            with self.subTest(text=text):
                result = self.run_tool(text, valid=False)
                self.assertNotIn('"complete":true', result.stdout)
                self.assertIn("memory timing: line", result.stderr)

    def test_unknown_model_rejected(self):
        self.run_tool("", "--model", "p3", valid=False)

    def test_comments_and_final_partial_frame(self):
        rows = self.rows("# hello\n\nmemory-timing-v1\nframe 0\n" + ACCESS + "end\n")
        self.assertEqual(rows[1]["counts"]["loads"], 0)
        self.assertEqual(rows[-1]["counts"]["loads"], 1)


if __name__ == "__main__":
    unittest.main()
