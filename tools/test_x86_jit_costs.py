import unittest
from tools import x86_jit_costs as costs
from tools import x86_jit_ledger as ledger
from tools import x86_jit_profile as profile


class CostTests(unittest.TestCase):
    def record(self):
        r = profile.Record(0, 0, 0, "block", 0x1000, 0x1100, 0x4000, 0x8000, 1, 1, 0x1b, 0, 0, 0, 0)
        r.markers = [profile.Marker(16, 1, 0, "block-entry"), profile.Marker(32, 6, 0, "block-side-exit")]
        return r

    def insns(self, rows):
        result = {}
        for offset, m, op in rows:
            category, frame = ledger.classify(m, op)
            result[offset] = ledger.Instruction(offset, m, op, category, frame)
        return result

    def test_common_restore_is_not_misclassified_as_only_side_exit(self):
        insns = self.insns([(0, "str", "x29, [sp]"), (4, "str", "q8, [x29, #0x80]"),
                            (32, "ldr", "q8, [x29, #0x80]"), (36, "ldr", "x29, [x29]")])
        tags = costs.tags_for(insns, self.record(), {})
        self.assertIn("abi-save", tags[4])
        self.assertIn("abi-restore", tags[32])
        self.assertIn("abi-restore", tags[36])

    def test_window_math_is_separate_from_memory_instruction_and_guest_arithmetic(self):
        insns = self.insns([(0, "add", "w0, w0, #1"), (4, "lsr", "x8, x0, #12"),
                            (8, "lsl", "x8, x8, #14"), (12, "ldr", "x9, [x19, #0x100]"),
                            (16, "add", "x8, x8, x9"), (20, "ldr", "w11, [x8]")])
        tags = costs.tags_for(insns, self.record(), {"raw_read": 0x100})
        self.assertNotIn("raw-window-address-math", tags[0])
        for offset in (4, 8, 16):
            self.assertIn("raw-window-address-math", tags[offset])
        self.assertIn("raw-window-access-instruction", tags[20])
        self.assertNotIn("raw-window-address-math", tags[20])

    def test_decode_exact_x86_snapshot(self):
        r = self.record()
        r.guest_code = bytes.fromhex("90c3")
        r.cells = {0: profile.Cell(0x4000, 0x90, 0, 0, 1), 1: profile.Cell(0x4001, 0xc3, 0, 0, 1)}
        self.assertEqual([i["text"] for i in costs.x86_disassembly(r)], ["nop", "ret"])


if __name__ == "__main__":
    unittest.main()
