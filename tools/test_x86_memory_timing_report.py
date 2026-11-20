import copy
import json
import tempfile
import unittest
from pathlib import Path
from tools.x86_memory_timing_report import read_profile


class ReportTests(unittest.TestCase):
    def profile(self):
        rows = [{"type": "configuration", "from_frame": 10, "to_frame": 12}]
        for name in ("p2", "p3-katmai", "p3-coppermine"):
            rows += [{"type": "frame", "model": name, "frame": 11, "counts": {"loads": 10}},
                     {"type": "frame", "model": name, "frame": 12, "counts": {"loads": 20}},
                     {"type": "total", "model": name, "counts": {"loads": 30}}]
        rows.append({"type": "coverage", "interval_complete": True,
                     "unsupported_descriptions": 0})
        return rows

    def read(self, rows, start=0, end=2**64-1):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "profile.jsonl"
            path.write_text("".join(json.dumps(r) + "\n" for r in rows))
            return read_profile(path, start, end)

    def test_end_boundary_selection(self):
        _, _, selected = self.read(self.profile(), 10, 11)
        self.assertEqual(selected["p2"]["loads"], 10)
        _, _, selected = self.read(self.profile(), 11, 12)
        self.assertEqual(selected["p2"]["loads"], 20)

    def test_rejects_truncated_or_unsupported_capture(self):
        rows = self.profile()
        with self.assertRaisesRegex(ValueError, "footer"):
            self.read(rows[:-1])
        rows[-1]["interval_complete"] = False
        with self.assertRaisesRegex(ValueError, "footer"):
            self.read(rows)
        rows[-1]["interval_complete"] = True
        rows[-1]["unsupported_descriptions"] = 1
        with self.assertRaisesRegex(ValueError, "unsupported"):
            self.read(rows)

    def test_rejects_inconsistent_totals_or_frames(self):
        rows = self.profile()
        broken = copy.deepcopy(rows)
        broken[3]["counts"]["loads"] = 31
        with self.assertRaisesRegex(ValueError, "totals"):
            self.read(broken)
        broken = copy.deepcopy(rows)
        broken[2]["frame"] = 11
        with self.assertRaisesRegex(ValueError, "monotonic"):
            self.read(broken)

    def test_rejects_empty_selection(self):
        with self.assertRaisesRegex(ValueError, "no frames"):
            self.read(self.profile(), 20, 30)

    def test_port_sites_must_match_frame_totals(self):
        rows = self.profile()
        rows[0]["version"] = 2
        for row in rows:
            if row.get("model") and row["type"] in ("frame", "total"):
                row["counts"]["port_reads"] = 3 if row["type"] == "total" else 1 + (row["frame"] == 12)
        for frame, count in ((11, 1), (12, 2)):
            rows.append({"type": "port_site", "frame": frame, "port": 0x40,
                         "width": 1, "write": False, "linear_pc": 0x1234,
                         "cr3": 0x1000, "count": count})
        self.read(rows)
        rows[-1]["count"] = 1
        with self.assertRaisesRegex(ValueError, "port-site totals"):
            self.read(rows)

    def test_port_overflow_is_not_silently_partial(self):
        rows = self.profile() + [{"type": "port_overflow", "frame": 11, "count": 1}]
        with self.assertRaisesRegex(ValueError, "overflow"):
            self.read(rows)

    def test_declared_sample_gaps_and_missing_frames(self):
        rows = self.profile()
        rows[0].update(version=2, capture_intervals=[[10, 11], [19, 20]])
        for row in rows:
            if row["type"] == "frame" and row["frame"] == 12:
                row["frame"] = 20
        self.read(rows)
        rows[0]["capture_intervals"] = [[10, 20]]
        with self.assertRaisesRegex(ValueError, "missing declared"):
            self.read(rows)

    def test_pressure_snapshots_cover_frames_and_real_cr3_reloads(self):
        rows = self.profile()
        rows[0].update(version=2, pressure_snapshots=True)
        for frame in (11, 12):
            rows.append({"type": "pressure", "frame": frame, "after_cr3": False,
                         "tables": {}, "projection": {}, "reference": {}})
        self.read(rows)
        rows[-1]["after_cr3"] = True
        with self.assertRaisesRegex(ValueError, "pressure snapshot"):
            self.read(rows)
        rows[-1]["after_cr3"] = False
        rows.append({"type": "pressure", "frame": 11, "after_cr3": True,
                     "tables": {}, "projection": {}, "reference": {}})
        with self.assertRaisesRegex(ValueError, "CR3 snapshots"):
            self.read(rows)


if __name__ == "__main__":
    unittest.main()
