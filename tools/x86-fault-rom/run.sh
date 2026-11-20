#!/usr/bin/env bash
# Assemble and run the Pentium fault/recovery BIOS against Jocasta.
set -u

ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BUILD_DIR="${1:-$ROOT/cmake-build-audio-txn}"
HEADLESS="$BUILD_DIR/emusyne-headless/emusyne-headless"
WORK="${TMPDIR:-/tmp}/emusyne-pentium-faults"
BIOS_SOURCE="${EMUSYNE_PC_BIOS_DIR:-$HOME/Documents/pc}"

if [ ! -x "$HEADLESS" ]; then
    echo "no emusyne-headless at $HEADLESS -- pass the build directory as \$1" >&2
    exit 2
fi
for source in \
    "$ROOT/emusyne-lib/src/component/cpu/x86/x86.cpp" \
    "$ROOT/emusyne-lib/src/component/cpu/x86/x86_core.inc" \
    "$ROOT/emusyne-lib/src/component/cpu/x86/x86.h" \
    "$ROOT/emusyne-lib/src/component/cpu/x86/native/native_jit.h"; do
    if [ "$source" -nt "$HEADLESS" ]; then
        echo "stale emusyne-headless: $(basename "$source") is newer; rebuild $BUILD_DIR first" >&2
        exit 2
    fi
done
if ! command -v nasm >/dev/null 2>&1; then
    echo "nasm is required to assemble the fault ROM" >&2
    exit 2
fi

mkdir -p "$WORK/bios" || exit 2
nasm -f bin "$ROOT/tools/x86-fault-rom/pentium_faults.asm" \
    -o "$WORK/bios/BIOS-bochs-legacy" || exit 2
if [ "$(wc -c < "$WORK/bios/BIOS-bochs-legacy" | tr -d ' ')" != 65536 ]; then
    echo "assembled BIOS is not exactly 65536 bytes" >&2
    exit 2
fi
if [ -s "$BIOS_SOURCE/VGABIOS-lgpl-latest.bin" ]; then
    cp "$BIOS_SOURCE/VGABIOS-lgpl-latest.bin" "$WORK/bios/"
fi

LOG="$WORK/run.log"
PC_IO_RING=100000 "$HEADLESS" pc.lle - \
    --bios "$WORK/bios" --frames 30 --interval 29 \
    --machine cpu=pentium --machine cpu_mhz=33_mhz --machine bios=bochs --machine ram=4_mb \
    --out "$WORK/shot" >"$LOG" 2>&1

TEXT=$(grep '03f8' "$LOG" | awk '{print $NF}' | python3 -c '
import sys
data = [int(x, 16) for x in sys.stdin.read().split() if x.strip()]
sys.stdout.write("".join(chr(c) if 32 <= c < 127 or c == 10 else " " for c in data))
')
POST=$(grep '0190' "$LOG" | tail -1 | awk '{print $NF}')
printf '%s' "$TEXT"
if [ "$POST" = ff ] && printf '%s' "$TEXT" | grep -q 'summary pass=' && \
        printf '%s' "$TEXT" | grep -q ' fail=00000000'; then
    echo "pentium-faults PASS (POST ff)"
    exit 0
fi
echo "pentium-faults FAIL (POST ${POST:-none}); raw log: $LOG" >&2
exit 1
