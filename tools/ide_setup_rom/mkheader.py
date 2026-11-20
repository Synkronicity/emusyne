#!/usr/bin/env python3
# Fix the option ROM checksum (the image must sum to zero mod 256) and regenerate
# emusyne-lib/src/system/pc/pc_ide_setup_rom.h from it.
import os, sys
p = sys.argv[1]
d = bytearray(open(p, "rb").read())
d[-1] = 0
d[-1] = (-sum(d)) & 0xFF
open(p, "wb").write(bytes(d))
out = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..",
                   "emusyne-lib", "src", "system", "pc", "pc_ide_setup_rom.h")
rows = "\n".join("    " + " ".join(f"0x{b:02X}," for b in d[i:i + 16]) for i in range(0, len(d), 16))
open(out, "w").write(
    "#pragma once\n\n"
    "// IDE setup adapter ROM for the compatible board, built from tools/ide_setup_rom/idesetup.asm:\n"
    "//   nasm -f bin idesetup.asm -o idesetup.rom && python3 mkheader.py idesetup.rom\n"
    "// It programs the PIIX3 primary channel for PIO 4 / multiword DMA 2 and selects those modes on\n"
    "// drive 0, as a period BIOS does and SeaBIOS does not. Mapped at 0xC9800 for POST's ROM scan.\n"
    '#include "helpers/int.h"\n\n'
    "inline constexpr u8 pc_ide_setup_rom_image[] = {\n" + rows + "\n};\n")
print(f"{p}: {len(d)} bytes, checksum {d[-1]:#04x}; wrote {os.path.normpath(out)}")
