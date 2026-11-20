"""Keep frame-state equivalence distinct from cumulative block-boundary equivalence."""
import importlib.util
from pathlib import Path
import unittest
import json
import subprocess
import sys
import tempfile

spec = importlib.util.spec_from_file_location("frame_trace_lockstep",
    Path(__file__).parent / "pc-boot/frame_trace_lockstep.py")
controller = importlib.util.module_from_spec(spec)
spec.loader.exec_module(controller)


class ComparisonTests(unittest.TestCase):
    def run_synthetic(self, state_only=False, crash=False, relative=False):
        with tempfile.TemporaryDirectory(prefix="frame-proof-test-") as temporary:
            root = Path(temporary)
            fixture = root / "fixture"
            fixture.mkdir()
            for name in ("benchmark.zip", "emusyne-emu.ini", "imgui.ini"):
                (fixture / name).write_text("test fixture\n")
            environment = root / "test.env"
            environment.write_text("TEST_BLOCKS=100\n")
            binary = root / "emulator"
            binary.write_text(f"#!{sys.executable}\n" + '''import os, signal, sys, threading
done = threading.Event()
signal.signal(signal.SIGUSR1, lambda *_: done.set())
if os.environ.get("TEST_CRASH") == "1":
    raise SystemExit(7)
with open(sys.argv[sys.argv.index("--pc-trace") + 1], "w") as trace:
    trace.write("@frame frame=0 blocks=" + os.environ["TEST_BLOCKS"] +
                " h=abcd eip=1234 s=dead mcyc=123 ram=beef\\n")
    trace.flush()
with open(sys.argv[sys.argv.index("--pc-frame-gate") + 1], "w") as ready:
    ready.write("frame=0\\n")
    ready.flush()
done.wait(10)
''')
            binary.chmod(0o700)
            output = root / "proof"
            command = [sys.executable, str(Path(controller.__file__)),
                       "--left-binary", str(binary), "--right-binary", str(binary),
                       "--left-env", str(environment), "--right-env", str(environment),
                       "--right-set", "TEST_BLOCKS=101", "--fixture", str(fixture),
                       "--output", str(output), "--max-frames", "1", "--frame-batch"]
            if state_only:
                command.append("--frame-state-only")
            if crash:
                command += ["--right-set", "TEST_CRASH=1"]
            if relative:
                command = [value.removeprefix(str(root) + "/") for value in command]
            result = subprocess.run(command, cwd=root, capture_output=True, text=True, timeout=30)
            return result.returncode, json.loads((output / "proof.json").read_text())

    def test_relative_paths_survive_child_working_directory(self):
        code, proof = self.run_synthetic(state_only=True, relative=True)
        self.assertEqual(code, 0)
        self.assertEqual(proof["status"], "passed")

    def test_frame_batch_honors_shape_comparison(self):
        code, proof = self.run_synthetic()
        self.assertEqual(code, 1)
        self.assertEqual(proof["status"], "mismatch")
        self.assertEqual(proof["matched_frames"], 0)

    def test_frame_batch_explicit_state_only_allows_different_counts(self):
        code, proof = self.run_synthetic(state_only=True)
        self.assertEqual(code, 0)
        self.assertEqual(proof["status"], "passed")
        self.assertEqual(proof["matched_frames"], 1)

    def test_process_crash_does_not_leave_running_proof(self):
        code, proof = self.run_synthetic(crash=True)
        self.assertNotEqual(code, 0)
        self.assertEqual(proof["status"], "failed")
        self.assertIn("process exited", proof["error"])

    def test_frame_state_mode_does_not_prove_block_shape(self):
        a = "@frame frame=5 blocks=100 h=abcd eip=1234 s=dead mcyc=123 ram=beef\n"
        b = a.replace("blocks=100 h=abcd", "blocks=101 h=eeee")
        self.assertEqual(controller.canonical(a, True), controller.canonical(b, True))
        self.assertNotEqual(controller.canonical(a, False), controller.canonical(b, False))

    def test_both_modes_keep_ram_cpu_and_cycle_differences(self):
        a = "@frame frame=5 blocks=100 h=abcd eip=1234 s=dead mcyc=123 ram=beef\n"
        for mode in (False, True):
            for old, new in (("s=dead", "s=abcd"), ("mcyc=123", "mcyc=124"),
                             ("ram=beef", "ram=eeee")):
                self.assertNotEqual(controller.canonical(a, mode),
                                    controller.canonical(a.replace(old, new), mode))


if __name__ == "__main__":
    unittest.main()
