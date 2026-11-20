#!/usr/bin/env bash
# Build for x86-64 Linux (Clang 21, System V ABI) in Docker and run a JIT test.
# Default test = sh4-mir-selftest (the SH4->MIR differential check). Validates the x86-64 JIT codegen
# on SysV, isolated from the Windows (Win64 ABI) boundary in sh4_jit_enter.
#
# Usage:
#   tools/linux/x64/jit-test.sh                 # build + run sh4-mir-selftest
#   JIT_RUN_ARGS="--frames 600 --no-render --option sh4_cached_interp=1 --option sh4_interp_mode=2" \
#       tools/linux/x64/jit-test.sh             # build emusyne-headless + custom headless run (e.g. SC boot in JIT mode)
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT_DIR=$(cd "${SCRIPT_DIR}/../../.." && pwd)
DOCKER_BIN=${DOCKER_BIN:-docker}
IMAGE=${EMUSYNE_LINUX_X64_CLANG_IMAGE:-emusyne/linux-x64-clang:local}
PLATFORM=${DOCKER_PLATFORM:-linux/amd64}
BUILD_DIR=cmake-build-linux-x64-clang

ROM_DIR=${EMUSYNE_DC_ROM_DIR:-$HOME/Documents/emu/rom/dreamcast}
BIOS_DIR=${EMUSYNE_DC_BIOS_DIR:-$HOME/Documents/emu/bios/dreamcast}
SC_GDI=${EMUSYNE_DC_GDI:-Soul Calibur v1.000 (1999)(Namco)(NTSC)(US)[!][4S T-1401N]/Soul Calibur v1.000 (1999)(Namco)(NTSC)(US)[!][4S T-1401N].gdi}
JIT_RUN_ARGS=${JIT_RUN_ARGS:-}
if [[ -z "${JIT_RUN_ARGS}" ]]; then
    TARGET=sh4-mir-selftest
    RUN="/work/${BUILD_DIR}/emusyne-headless/sh4-mir-selftest"
else
    TARGET=emusyne-headless
    RUN="/work/${BUILD_DIR}/emusyne-headless/emusyne-headless dreamcast \"/rom/${SC_GDI}\" --bios /bios ${JIT_RUN_ARGS}"
fi

if ! command -v "${DOCKER_BIN}" >/dev/null 2>&1; then
    for c in /opt/homebrew/bin/docker /usr/local/bin/docker; do [[ -x "$c" ]] && DOCKER_BIN=$c && break; done
fi

echo ">>> building image ${IMAGE} (${PLATFORM})"
"${DOCKER_BIN}" build --platform "${PLATFORM}" -f "${SCRIPT_DIR}/Dockerfile.clang" -t "${IMAGE}" "${SCRIPT_DIR}"

echo ">>> configure + build ${TARGET} (Clang 21, GUI off) + run: ${RUN}"
"${DOCKER_BIN}" run --rm --platform "${PLATFORM}" \
    -v "${ROOT_DIR}:/work" \
    -v "${ROM_DIR}:/rom:ro" \
    -v "${BIOS_DIR}:/bios:ro" \
    -w /work "${IMAGE}" bash -lc "
        set -e
        cmake -S /work -B /work/${BUILD_DIR} -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DEMUSYNE_BUILD_GUI=OFF \
            -DCMAKE_C_COMPILER=clang-21 -DCMAKE_CXX_COMPILER=clang++-21 \
            -DCMAKE_CXX_FLAGS=-stdlib=libc++ \"-DCMAKE_EXE_LINKER_FLAGS=-stdlib=libc++ -rdynamic\"
        cmake --build /work/${BUILD_DIR} --target ${TARGET} -j\$(nproc)
        echo '=== ABI/arch of the built binary ==='
        file /work/${BUILD_DIR}/emusyne-headless/${TARGET}
        echo '=== running ==='
        ${RUN}
    "
