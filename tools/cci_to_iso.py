#!/usr/bin/env python3
"""A CCI (Cerbios Compressed Image, Repackinator's) Xbox disc image to the XISO it compresses.

Usage: cci_to_iso.py GAME.cci [OUT.iso]     (or GAME.1.cci: every slice GAME.N.cci, in order)

The format, as Team Resurgent's XboxToolkit reads it (documentation): each file (a slice; images past
4 GB come split as NAME.1.cci, NAME.2.cci, ...) starts with a 32-byte header,

    "CCIM", header size (32), uncompressed bytes (u64), index offset (u64),
    block size (2048), version (1), index alignment (2), two reserved bytes,

little-endian, and holds its sectors in turn after it. At the index offset, one u32 a sector and one
more at the end: bits 30:0 are the sector's file offset >> alignment, bit 31 marks it LZ4-compressed.
A sector stored in fewer than 2048 bytes, or compressed, is a padding count byte, then a raw LZ4
block (the stored size less the padding and its byte); any other is the 2048 bytes themselves.

LZ4 blocks decode through macOS's libcompression where it exists, else through the decoder below.
"""
import ctypes
import glob
import os
import re
import struct
import sys

SECTOR = 2048


def lz4_block_decode(src, size):
    """A raw LZ4 block (no frame) to its size bytes: sequences of a token (literal length in the high
    nibble, match length - 4 in the low, 15 extended by bytes summed until one below 255), the
    literals, then a match's little-endian 16-bit distance back."""
    out = bytearray()
    i = 0
    while i < len(src):
        token = src[i]
        i += 1
        length = token >> 4
        if length == 15:
            while True:
                b = src[i]
                i += 1
                length += b
                if b != 255:
                    break
        out += src[i:i + length]
        i += length
        if i >= len(src):
            break
        distance = src[i] | src[i + 1] << 8
        i += 2
        length = token & 15
        if length == 15:
            while True:
                b = src[i]
                i += 1
                length += b
                if b != 255:
                    break
        length += 4
        start = len(out) - distance
        if distance <= 0 or start < 0:
            raise ValueError("LZ4 match before the block's start")
        for k in range(length):  # a match may overlap what it writes
            out.append(out[start + k])
    if len(out) != size:
        raise ValueError(f"LZ4 block gave {len(out)} bytes, not {size}")
    return bytes(out)


def system_lz4():
    """libcompression's raw LZ4 decoder (COMPRESSION_LZ4_RAW), or None."""
    try:
        lib = ctypes.CDLL("/usr/lib/libcompression.dylib")
    except OSError:
        return None
    decode = lib.compression_decode_buffer
    decode.restype = ctypes.c_size_t
    decode.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p,
                       ctypes.c_int]
    out = ctypes.create_string_buffer(SECTOR)

    def run(src, size):
        n = decode(out, size, src, len(src), None, 0x101)
        if n != size:
            raise ValueError(f"LZ4 block gave {n} bytes, not {size}")
        return out.raw[:size]
    return run


def slices_of(path):
    """Every slice of a split image (NAME.N.cci) in order, or the one file."""
    m = re.match(r"^(.*)\.(\d)\.cci$", path, re.IGNORECASE)
    if not m:
        return [path]
    return sorted(glob.glob(glob.escape(m.group(1)) + ".?.cci") + glob.glob(glob.escape(m.group(1)) + ".?.CCI"))


def convert(path, out_path):
    decode = system_lz4() or lz4_block_decode
    sectors_written = 0
    with open(out_path, "wb") as out:
        for part in slices_of(path):
            with open(part, "rb") as f:
                magic, header_size, total, index_offset, block, version, alignment = struct.unpack(
                    "<4sIQQIBB", f.read(30))
                if magic != b"CCIM" or header_size != 32 or block != SECTOR or version != 1:
                    raise ValueError(f"{part}: not a CCI image (magic {magic!r}, header {header_size}, "
                                     f"block {block}, version {version})")
                count = total // SECTOR
                f.seek(index_offset)
                index = struct.unpack(f"<{count + 1}I", f.read(4 * (count + 1)))
                for n in range(count):
                    at = (index[n] & 0x7FFFFFFF) << alignment
                    stored = ((index[n + 1] & 0x7FFFFFFF) << alignment) - at
                    f.seek(at)
                    if stored == SECTOR and not index[n] & 0x80000000:
                        out.write(f.read(SECTOR))
                    else:
                        padding = f.read(1)[0]
                        out.write(decode(f.read(stored - padding - 1), SECTOR))
                    sectors_written += 1
                    if sectors_written % 65536 == 0:
                        print(f"\r{sectors_written * SECTOR / 1e9:.2f} GB", end="", file=sys.stderr, flush=True)
    print(f"\r{part}: {sectors_written} sectors ({sectors_written * SECTOR / 1e9:.2f} GB) to {out_path}",
          file=sys.stderr)


if __name__ == "__main__":
    if len(sys.argv) not in (2, 3):
        print(__doc__.split("\n\n")[0] + "\n\nUsage: cci_to_iso.py GAME.cci [OUT.iso]", file=sys.stderr)
        sys.exit(2)
    source = sys.argv[1]
    target = sys.argv[2] if len(sys.argv) == 3 else re.sub(r"(\.\d)?\.cci$", "", source, flags=re.IGNORECASE) + ".iso"
    if os.path.exists(target):
        print(f"{target} exists; not overwriting", file=sys.stderr)
        sys.exit(1)
    convert(source, target)
