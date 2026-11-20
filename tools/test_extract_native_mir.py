import io
import unittest
from tools.extract_native_mir import extract, hoist_declarations


class ExtractNativeMirTests(unittest.TestCase):
    def capture(self, eip, complete=True, attributes=True):
        return (f"[x86-native] block at eip={eip} phys=1 icount=1 span=1 mode=1b\n"
                + ("[x86-native-mir-replay] abi=1 prefix=16 align=16 opt=2\n"
                   "[x86-native-mir-light] leaf\n" if attributes else "")
                + "block:\tmodule\n\tuse\t42, value\n"
                + ("\tendmodule\n" if complete else ""))

    def test_selects_first_matching_complete_module_and_keeps_uses(self):
        text, meta = extract(io.StringIO(self.capture("11111111")
                             + self.capture("10b10228") + "huge diary ignored\n"), 0x10b10228)
        self.assertEqual(text, "block:\tmodule\n\tuse\t42, value\n\tendmodule\n")
        self.assertEqual(meta["light_prototypes"], ["leaf"])
        self.assertEqual((meta["abi"], meta["prefix"], meta["align"], meta["opt"]), (1, 16, 16, 2))
        self.assertEqual(len(meta["mir_sha256"]), 64)

    def test_late_module_declarations_precede_first_use(self):
        raw = ("m: module\ninitial: proto i64\nf: func\n"
               "call late, helper, result\nL1:\nuse 42, result\nendfunc\n"
               "late: proto i64, i64:a\n\tforward helper\n"
               "data: i64 12\nhelper: func i64, i64:a\nret a\nendfunc\nendmodule\n")
        text, count = hoist_declarations(raw)
        self.assertEqual(count, 2)
        self.assertEqual(text, raw.replace("late: proto i64, i64:a\n\tforward helper\n", "")
                         .replace("f: func\n", "late: proto i64, i64:a\n\tforward helper\nf: func\n"))
        # Re-extraction is stable and does not touch bodies, USE markers or storage.
        self.assertEqual(hoist_declarations(text), (text, 0))
        diary = self.capture("10b10228").split("block:\tmodule")[0] + raw
        result, metadata = extract(io.StringIO(diary), 0x10b10228)
        self.assertEqual(result, text)
        self.assertEqual(metadata['hoisted_declarations'], 2)
        self.assertNotEqual(metadata['mir_sha256'], metadata['raw_mir_sha256'])

    def test_partial_capture_is_not_accepted(self):
        with self.assertRaisesRegex(ValueError, "complete MIR module not found"):
            extract(io.StringIO(self.capture("10b10228", complete=False)), 0x10b10228)

    def test_missing_attributes_are_not_guessed(self):
        with self.assertRaisesRegex(ValueError, "lacks explicit replay attributes"):
            extract(io.StringIO(self.capture("10b10228", attributes=False)), 0x10b10228)

    def test_nonmatching_block_is_not_substituted(self):
        with self.assertRaisesRegex(ValueError, "complete MIR module not found"):
            extract(io.StringIO(self.capture("11111111")), 0x10b10228)


if __name__ == "__main__":
    unittest.main()
