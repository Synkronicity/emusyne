#!/usr/bin/env python3
# Option ROMs must sum to zero mod 256; nasm cannot know the total, so fix the last byte here.
import sys
p = sys.argv[1]
d = bytearray(open(p, "rb").read())
d[-1] = 0
d[-1] = (-sum(d)) & 0xFF
open(p, "wb").write(bytes(d))
print(f"{p}: {len(d)} bytes, checksum byte {d[-1]:#04x}, sum&0xFF = {sum(d) & 0xFF}")

# --header also regenerates emusyne-lib/src/system/pc/shfs_rom.h from the image
if len(sys.argv) > 2 and sys.argv[2] == "--header":
    import os
    out = os.path.join(os.path.dirname(__file__), "..", "..",
                       "emusyne-lib", "src", "system", "pc", "shfs_rom.h")
    rows = "\n".join("    " + " ".join(f"0x{b:02X}," for b in d[i:i + 16]) for i in range(0, len(d), 16))
    open(out, "w").write(
        "#pragma once\n\n"
        "// Adapter ROM image for the shared-folder redirector, built from tools/shfolder/shfsrom.asm:\n"
        "//   nasm -f bin shfsrom.asm -o shfs.rom && python3 mkrom.py shfs.rom --header\n"
        "// Embedded so a share needs no guest-side setup and no extra file: mapping it at 0xC8000 is\n"
        "// enough for POST to find it.\n"
        '#include "helpers/int.h"\n\n'
        "inline constexpr u8 shfs_rom_image[] = {\n" + rows + "\n};\n")
    print("wrote", os.path.normpath(out))
