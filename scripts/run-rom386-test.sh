#!/usr/bin/env bash
#
# Run mras0's rom386 protected-mode conformance ROM against the PC core.
#
# Why this exists: the SingleStepTests corpora we run in emusyne-tests are real-mode only. They say
# nothing about descriptors, gates, task switching, V86 mode, the I/O permission bitmap, paging or
# exception frames -- which is precisely where the Windows-era work lives, and where five real bugs
# were hiding when this ROM was first pointed at the core.
#
# The ROM is fetched rather than vendored: https://github.com/mras0/xemu declares no license, so we
# have no right to redistribute it inside this repository. That does mean this script needs network
# access and nasm on the first run; it caches the download afterwards.
#
# Usage:  scripts/run-rom386-test.sh [build-dir]
# Exits non-zero if any CPU variant fails, so it can gate a commit.

set -u

BUILD_DIR="${1:-cmake-build-macos-release}"
HEADLESS="$BUILD_DIR/emusyne-headless/emusyne-headless"
WORK="${TMPDIR:-/tmp}/emusyne-rom386"
UPSTREAM="https://raw.githubusercontent.com/mras0/xemu/main/test/rom386"

if [ ! -x "$HEADLESS" ]; then
    echo "no emusyne-headless at $HEADLESS -- pass the build directory as \$1" >&2
    exit 2
fi
if ! command -v nasm >/dev/null 2>&1; then
    echo "nasm is required to assemble the test ROM" >&2
    exit 2
fi

mkdir -p "$WORK/bios" || exit 2
for f in test_rom386.asm gdt.inc; do
    if [ ! -s "$WORK/$f" ]; then
        echo "fetching $f"
        curl -fsSL -o "$WORK/$f" "$UPSTREAM/$f" || { echo "could not fetch $f" >&2; exit 2; }
    fi
done

# 64 KB image that the PC core maps at F0000. The catalog firmware slot expects this exact name.
( cd "$WORK" && nasm -f bin test_rom386.asm -o bios/BIOS-bochs-legacy ) || exit 2

# The ROM drives the CGA text buffer itself, but the machine still wants a VGA option ROM present.
VGA_SRC="${EMUSYNE_PC_BIOS_DIR:-$HOME/Documents/pc}/VGABIOS-lgpl-latest.bin"
if [ -s "$VGA_SRC" ]; then
    cp "$VGA_SRC" "$WORK/bios/" 2>/dev/null
fi

status=0
for cpu in 80386 80486 pentium; do
    log="$WORK/run-$cpu.log"
    # The 386 and 486 are PC (Early) machines, the Pentium a PC (Pentium+).
    mode=pc.early
    [ "$cpu" = pentium ] && mode=pc.lle
    # The ROM reports progress on POST port 0x190 (0xFF = every test passed) and prints to the
    # 8250 at 0x3F8. PC_IO_RING captures both without needing a serial backend wired up.
    PC_IO_RING=1000000 "$HEADLESS" "$mode" - \
        --bios "$WORK/bios" --frames 900 --interval 899 \
        --machine "cpu=$cpu" --machine cpu_mhz=33_mhz --machine bios=bochs --machine ram=32_mb \
        --out "$WORK/shot-$cpu" >"$log" 2>&1

    text=$(grep '03f8' "$log" | awk '{print $NF}' | python3 -c '
import sys
data = [int(x, 16) for x in sys.stdin.read().split() if x.strip()]
sys.stdout.write("".join(chr(c) if 32 <= c < 127 or c == 10 else " " for c in data))
')
    post=$(grep '0190' "$log" | tail -1 | awk '{print $NF}')

    if [ "$post" = "ff" ] && printf '%s' "$text" | grep -q 'All tests done'; then
        printf 'rom386 %-8s PASS (POST ff)\n' "$cpu"
    else
        printf 'rom386 %-8s FAIL (POST %s)\n' "$cpu" "${post:-none}"
        # EBP in the dump is the ROM offset of the failing check: disassemble or build a listing
        # with `nasm -f bin -l test_rom386.lst` and look it up to find the exact instruction.
        printf '%s\n' "$text" | sed 's/^/    /'
        status=1
    fi
done

exit $status
