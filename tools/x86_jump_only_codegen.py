#!/usr/bin/env python3
"""Check and render the directed JMP experiment's final AArch64 code, not MIR."""
import argparse
import json
from pathlib import Path

import capstone

try:
    from tools import x86_jit_profile as profile, x86_jit_ledger as ledger
except ModuleNotFoundError:
    import x86_jit_profile as profile
    import x86_jit_ledger as ledger


def inspect(directory):
    engine = capstone.Cs(capstone.CS_ARCH_ARM64, capstone.CS_MODE_ARM)
    result = []
    for arm in (0, 1, 2):
        manifest = directory / f"arm{arm}.tsv"
        records = {r.sequence: r for r in profile.load_manifest(manifest)}
        for seq, base, code in ledger.code_records(Path(str(manifest) + ".code")):
            record = records[seq]
            if record.record_type != "block" or record.guest_eip != 0x110:
                continue
            assert record.guest_code == bytes.fromhex("eb0e")
            insns = list(engine.disasm(code, base))
            first_jump = next(n for n, i in enumerate(insns) if i.mnemonic == "br")
            hot = insns[:first_jump + 1]
            assert not any(i.mnemonic in ("bl", "blr") or "sp" in i.op_str
                           for i in insns)
            conditional = sum(i.mnemonic.startswith("b.") for i in hot)
            assert conditional == (0 if arm == 2 else 1)
            assert sum(i.mnemonic == "mov" and "#-1" in i.op_str for i in hot) == (arm == 0)
            result.append(dict(arm=arm, guest="00000110", bytes=len(code),
                hot_instructions=len(hot), scheduler_branches=conditional,
                instructions=[f"+{i.address-base:03x} {i.mnemonic} {i.op_str}" for i in insns]))
            break
        else:
            raise ValueError(f"No exact guest 0x110 snapshot for arm {arm}")
    assert result[2]["hot_instructions"] < result[1]["hot_instructions"] < result[0]["hot_instructions"]
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = inspect(args.directory)
    args.output.write_text(json.dumps(result, indent=2) + "\n")
    for arm in result:
        print({k: v for k, v in arm.items() if k != "instructions"})


if __name__ == "__main__":
    main()
