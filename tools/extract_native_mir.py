#!/usr/bin/env python3
"""Extract the first complete selected-EIP MIR module without reading a huge diary into RAM."""
import argparse
import hashlib
import json
from pathlib import Path
import re



def hoist_declarations(text):
    """Make MIR_output_module's late prototype/forward items scanner-readable.

    The C API permits creating module declarations while a function is open, so
    dumps can put them after their first use. The text scanner requires those
    declarations first. Move only single-line, storage-free declaration items;
    preserve every function body and the order of all storage/function items.
    """
    lines = text.splitlines(keepends=True)
    kept, late = [], []
    first_function = None
    in_function = False
    for line in lines:
        if re.match(r"\S+:\s+func(?:\s|$)", line):
            if first_function is None:
                first_function = len(kept)
            in_function = True
        elif line.strip() == 'endfunc':
            in_function = False
        declaration = (re.match(r"\S+:\s+proto(?:\s|$)", line)
                       or re.match(r"\s+forward\s+\S+\s*$", line))
        if declaration and not in_function and first_function is not None:
            late.append(line)
        else:
            kept.append(line)
    if late:
        kept[first_function:first_function] = late
    return ''.join(kept), len(late)

def extract(lines, eip):
    active = False
    metadata = {}
    module = []
    for line in lines:
        header = re.match(r"\[x86-native\] block at eip=([0-9a-fA-F]+)\b", line)
        if header:
            active = int(header[1], 16) == eip
            metadata = {"block": line.strip(), "light_prototypes": []}
            module = []
        if not active:
            continue
        if line.startswith("[x86-native-mir-replay] "):
            metadata.update({key: int(value) for key, value in
                             re.findall(r"(abi|prefix|align|opt)=(\d+)", line)})
        elif line.startswith("[x86-native-mir-light] "):
            metadata["light_prototypes"].append(line.split()[-1])
        elif re.match(r"\S+:\s+module\s*$", line):
            if module:
                raise ValueError("nested module before endmodule")
            module.append(line)
        elif module:
            module.append(line)
            if line.strip() == "endmodule":
                if not all(key in metadata for key in ("abi", "prefix", "align", "opt")):
                    raise ValueError("capture lacks explicit replay attributes")
                raw = "".join(module)
                text, hoisted = hoist_declarations(raw)
                metadata["raw_mir_sha256"] = hashlib.sha256(raw.encode()).hexdigest()
                metadata["hoisted_declarations"] = hoisted
                metadata["mir_sha256"] = hashlib.sha256(text.encode()).hexdigest()
                return text, metadata
    raise ValueError("selected complete MIR module not found (capture may still be running)")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("console", type=Path)
    parser.add_argument("eip", type=lambda value: int(value, 16))
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    meta = args.output.with_suffix(".json")
    if args.output.exists() or meta.exists():
        parser.error("refusing existing output or metadata")
    with args.console.open() as source:
        text, metadata = extract(source, args.eip)
    metadata["source_console"] = str(args.console.resolve())
    with args.output.open("x") as output:
        output.write(text)
    with meta.open("x") as output:
        json.dump(metadata, output, indent=2)
        output.write("\n")
    print(json.dumps(metadata))


if __name__ == "__main__":
    main()
