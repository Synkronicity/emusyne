"""Generator reproducibility and explicit-gap behavior; never edits the real table."""
import contextlib
import io
from pathlib import Path
import tempfile
import unittest
from unittest.mock import patch

import gen_timing_tab as gen


class TimingGeneratorTests(unittest.TestCase):
    def run_generator(self, *args):
        with patch('sys.argv', ['gen_timing_tab.py', *args]), contextlib.redirect_stdout(io.StringIO()):
            return gen.main()

    def test_checked_in_table_matches_without_write(self):
        original = Path(gen.OUT).read_bytes()
        self.assertEqual(self.run_generator('--check'), 0)
        self.assertEqual(Path(gen.OUT).read_bytes(), original)

    def test_strict_reports_deferred_rows(self):
        self.assertEqual(self.run_generator('--check', '--strict'), 1)

    def test_unknown_row_is_still_an_error(self):
        rows = gen.parse_ours() + [('OE', '1111111111111111', 'new-unmodeled-op', 0)]
        with patch.object(gen, 'parse_ours', return_value=rows), self.assertRaises(SystemExit) as error:
            self.run_generator('--check')
        self.assertEqual(error.exception.code, 1)

    def test_deferred_match_is_exact(self):
        self.assertEqual(set(gen.parse_ours()) & gen.DEFERRED_ROWS, gen.DEFERRED_ROWS)
        rows = [('OE', '0000000000000001', 'nop0', 0)]
        with patch.object(gen, 'parse_ours', return_value=rows), self.assertRaises(SystemExit):
            self.run_generator('--check')

    def test_mismatch_fails_and_generation_restores_fixture(self):
        with tempfile.TemporaryDirectory() as directory:
            output = Path(directory) / 'timing.h'
            output.write_text('wrong\n')
            with patch.object(gen, 'OUT', str(output)):
                self.assertEqual(self.run_generator('--check'), 1)
                self.assertEqual(output.read_text(), 'wrong\n')
                self.assertIsNone(self.run_generator())
                self.assertEqual(self.run_generator('--check'), 0)


if __name__ == '__main__':
    unittest.main()
