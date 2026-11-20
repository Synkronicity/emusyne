import dataclasses
import unittest
from tools import x86_jit_compare_hot as compare
from tools import x86_jit_profile as profile


class HotIdentityTests(unittest.TestCase):
    def test_identity_tracks_guest_shape_and_specialization_not_host_address(self):
        r = profile.Record(0, 0, 0, "block", 0x1000, 0x1100, 0x4000,
                           0x8000, 1, 1, 0x1b, 0, 0, 0, 1)
        r.guest_code = b"\x90"
        key = compare.identity(r)
        for field in ("guest_eip", "mode", "fp_variant", "memory_tier", "required_mask", "icount"):
            other = dataclasses.replace(r, **{field: getattr(r, field)+1})
            self.assertNotEqual(key, compare.identity(other), field)
        self.assertNotEqual(key, compare.identity(dataclasses.replace(r, guest_code=b"\xcc")))
        self.assertEqual(key, compare.identity(dataclasses.replace(r, start=0x2000, end=0x2200)))


if __name__ == "__main__":
    unittest.main()
