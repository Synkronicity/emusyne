#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT_DIR=$(cd "${SCRIPT_DIR}/../../.." && pwd)
DOCKER_BIN=${DOCKER_BIN:-docker}
IMAGE=${EMUSYNE_WINDOWS_IMAGE:-emusyne/windows-clang-mingw:local}
DOCKER_PLATFORM=${DOCKER_PLATFORM:-linux/amd64}
HOST_DEPS_DIR=${EMUSYNE_HOST_DEPS_DIR:-}
CONTAINER_DEPS_DIR=${EMUSYNE_CONTAINER_DEPS_DIR:-/opt/sdl3-mingw}
LLVM_MINGW_TARGET=${LLVM_MINGW_TARGET:-x86_64-w64-mingw32}
LLVM_MINGW_RUNTIME_DIR=${LLVM_MINGW_RUNTIME_DIR:-/opt/llvm-mingw/${LLVM_MINGW_TARGET}/bin}

if ! command -v "${DOCKER_BIN}" >/dev/null 2>&1; then
    for candidate in /opt/homebrew/bin/docker /opt/homebrew/Cellar/docker/*/bin/docker; do
        if [[ -x "${candidate}" ]]; then
            DOCKER_BIN=${candidate}
            break
        fi
    done
fi

if ! command -v "${DOCKER_BIN}" >/dev/null 2>&1; then
    echo "docker not found" >&2
    exit 1
fi

"${DOCKER_BIN}" build --platform "${DOCKER_PLATFORM}" -t "${IMAGE}" "${SCRIPT_DIR}"

DOCKER_MOUNTS=(-v "${ROOT_DIR}:/work")
CMAKE_DEP_ARGS=("-DEMUSYNE_LOCAL_LIBS_DIR=${CONTAINER_DEPS_DIR}")
if [[ -n "${HOST_DEPS_DIR}" && -d "${HOST_DEPS_DIR}" ]]; then
    CONTAINER_DEPS_DIR=/opt/emusyne-deps
    DOCKER_MOUNTS+=(-v "${HOST_DEPS_DIR}:${CONTAINER_DEPS_DIR}:ro")
    CMAKE_DEP_ARGS=("-DEMUSYNE_LOCAL_LIBS_DIR=${CONTAINER_DEPS_DIR}")
fi
if [[ -n "${EMUSYNE_SDL3_LIBRARY:-}" ]]; then
    CMAKE_DEP_ARGS+=("-DEMUSYNE_SDL3_LIBRARY=${EMUSYNE_SDL3_LIBRARY}")
fi
# A release's version, from its tag (release.yml); without it, the newest v* tag of the checkout.
if [[ -n "${EMUSYNE_VERSION:-}" ]]; then
    CMAKE_DEP_ARGS+=("-DEMUSYNE_VERSION=${EMUSYNE_VERSION}")
fi
# libusb-1.0 in the image's sysroot (a real Steel Battalion controller).
LIBUSB_SYSROOT=/opt/llvm-mingw/${LLVM_MINGW_TARGET}
CMAKE_DEP_ARGS+=("-DEMUSYNE_LIBUSB_INCLUDE_DIR=${LIBUSB_SYSROOT}/include/libusb-1.0"
                 "-DEMUSYNE_LIBUSB_LIBRARY=${LIBUSB_SYSROOT}/lib/libusb-1.0.dll.a")
# Extra configure arguments, space-separated (the release presets already set EMUSYNE_TEST_ENV=OFF).
if [[ -n "${EMUSYNE_CMAKE_ARGS:-}" ]]; then
    read -r -a extra_args <<< "${EMUSYNE_CMAKE_ARGS}"
    CMAKE_DEP_ARGS+=("${extra_args[@]}")
fi

mkdir -p "${ROOT_DIR}/artifacts"

for preset in ${EMUSYNE_PRESETS:-windows-clang-mingw-debug windows-clang-mingw-release}; do
    config=${preset#windows-clang-mingw-}
    artifact_name="emusyne-gui-windows-clang-mingw-${config}.zip"
    status=0
    "${DOCKER_BIN}" run --rm --platform "${DOCKER_PLATFORM}" "${DOCKER_MOUNTS[@]}" -w /work "${IMAGE}" \
        cmake --preset "${preset}" "${CMAKE_DEP_ARGS[@]}" || status=1
    if [[ ${status} -eq 0 ]]; then
        "${DOCKER_BIN}" run --rm --platform "${DOCKER_PLATFORM}" "${DOCKER_MOUNTS[@]}" -w /work "${IMAGE}" \
            cmake --build "cmake-build-${preset}" --target emusyne-gui || status=1
    fi
    if [[ ${status} -eq 0 ]]; then
        "${DOCKER_BIN}" run --rm --platform "${DOCKER_PLATFORM}" "${DOCKER_MOUNTS[@]}" -w /work "${IMAGE}" \
            cp -f "${CONTAINER_DEPS_DIR}/bin/SDL3.dll" "${LLVM_MINGW_RUNTIME_DIR}/libc++.dll" "${LLVM_MINGW_RUNTIME_DIR}/libunwind.dll" \
                "${LLVM_MINGW_RUNTIME_DIR}/libwinpthread-1.dll" "${LLVM_MINGW_RUNTIME_DIR}/libusb-1.0.dll" \
                "cmake-build-${preset}/emusyne-gui/" || status=1
    fi
    if [[ ${status} -eq 0 ]]; then
        "${DOCKER_BIN}" run --rm --platform "${DOCKER_PLATFORM}" "${DOCKER_MOUNTS[@]}" -w /work "${IMAGE}" \
            sh -lc "cd cmake-build-${preset}/emusyne-gui && cmake -E tar cf /work/artifacts/${artifact_name} --format=zip -- emusyne-gui.exe SDL3.dll libc++.dll libunwind.dll libwinpthread-1.dll libusb-1.0.dll" || status=1
    fi
    if [[ ${status} -ne 0 ]]; then
        had_failure=1
    fi
done

exit ${had_failure:-0}
