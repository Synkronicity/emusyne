#!/usr/bin/env python3
"""EL1 catalogue lifecycle tests, each launch in a fresh process/address space."""
import argparse
from pathlib import Path
import subprocess
import tempfile


def check(binary, output):
    def run(name, mode, before=None):
        path = output / (name + ".catalog")
        if before is not None:
            path.write_bytes(before)
        proc = subprocess.run([str(binary), str(path), mode], capture_output=True,
                              text=True, timeout=60)
        log = proc.stdout + proc.stderr
        (output / (name + ".log")).write_text(log)
        assert proc.returncode == 0, (name, proc.returncode, log)
        assert "result=0 PASS" in log, (name, log)
        assert not Path(str(path) + ".tmp").exists(), name
        print(name, "PASS", flush=True)
        return path, log

    path, log = run("off", "off")
    assert not path.exists() and "[x86-native-catalog]" not in log
    path, log = run("cold", "cold")
    seed = path.read_bytes()
    assert "saved 3 ordered snapshots" in log and ", hits=0" in log
    _, log = run("warm", "warm", seed)
    assert ", hits=3, ready=3" in log
    _, log = run("changed", "changed", seed)
    # Only unchanged tail blocks may match; the changed arithmetic must be live-decoded.
    assert ", hits=2, ready=2" in log
    corrupt = bytearray(seed)
    corrupt[-1] ^= 0x80
    for name, data, message in (
        ("checksum", corrupt, "ignored corrupt/unsupported snapshot"),
        ("truncated", seed[:-1], "truncated cells"),
        ("incompatible", b"NOTACAT!" + seed[8:], "ignored incompatible/corrupt"),
    ):
        _, log = run(name, "cold", data)
        assert message in log and ", hits=0" in log, (name, log)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    if args.output:
        args.output.mkdir(parents=True, exist_ok=False)
        check(args.binary.resolve(), args.output.resolve())
    else:
        with tempfile.TemporaryDirectory(prefix="emusyne-catalog-") as folder:
            check(args.binary.resolve(), Path(folder))
