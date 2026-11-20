import tempfile
from pathlib import Path
import unittest
from tools import x86_slow_census as census


class CensusTests(unittest.TestCase):
    def test_zero_frames_resumes_and_attempts_are_distinct(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"slow.csv"
            path.write_text("frame,reason,mode,lane,family,count\n"
                "0,-1,0,frame,0,0\n0,6,27,ci,1,2\n0,6,27,native,2,3\n"
                "0,6,27,resume,1,7\n0,6,27,resolver,0,11\n1,-1,0,frame,0,0\n")
            frames, rows = census.load(path)
            result = census.summarize(frames, rows, [("game", 0, 2)])["game"]
            self.assertEqual(result["counts"]["new_blocks"]["mean"], 2.5)
            self.assertEqual(result["counts"]["resume"]["total"], 7)
            self.assertEqual(result["counts"]["resolver"]["total"], 11)
            self.assertEqual(result["kinds"][0]["cpl"], 3)
            self.assertEqual(result["kinds"][0]["reason"], "key-mismatch")
            hot=Path(tmp)/'hot.csv'
            hot.write_text('frame,native,ci,resume,resolver\n0,27,8,4,20\n1,0,0,0,0\n')
            denominator=census.load_hot(hot,2)
            total=census.summarize(frames,rows,[("game",0,2)],denominator)['game']
            self.assertEqual(total['all_counts']['new_blocks']['total'],40)
            self.assertEqual(total['slow_share']['new_blocks'],.125)
            self.assertEqual(total['slow_share']['native'],.1)
            with self.assertRaises(ValueError):census.load_hot(hot,3)

    def test_percentile_and_bounds(self):
        self.assertEqual(census.distribution([0]*99+[100])["p99"], 0)
        with self.assertRaises(ValueError):
            census.summarize([], [], [("game", 0, 1)])

    def test_nonflat_cs_mode_bit(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"slow.csv"
            path.write_text("frame,reason,mode,lane,family,count\n"
                            "0,-1,0,frame,0,0\n0,8,255,native,15,13\n")
            frames, rows = census.load(path)
            result = census.summarize(frames, rows, [("game", 0, 1)])["game"]
            self.assertEqual(result["counts"]["native"]["total"], 13)

    def test_reject_missing_frame(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"slow.csv"
            path.write_text("frame,reason,mode,lane,family,count\n1,-1,0,frame,0,0\n")
            with self.assertRaises(ValueError):
                census.load(path)


if __name__ == "__main__":
    unittest.main()
