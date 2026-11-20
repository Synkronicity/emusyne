#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
ROOT_DIR=$(cd "${SCRIPT_DIR}/../../.." && pwd)
DOCKER_BIN=${DOCKER_BIN:-docker}
IMAGE=${EMUSYNE_LINUX_X64_IMAGE:-emusyne/linux-x64:local}
DOCKER_PLATFORM=${DOCKER_PLATFORM:-linux/amd64}
HOST_DEPS_DIR=${EMUSYNE_HOST_DEPS_DIR:-}
CONTAINER_DEPS_DIR=${EMUSYNE_CONTAINER_DEPS_DIR:-/opt/sdl3}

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
# Extra configure arguments, space-separated; the release workflow passes -DEMUSYNE_TEST_ENV=OFF here.
if [[ -n "${EMUSYNE_CMAKE_ARGS:-}" ]]; then
    read -r -a extra_args <<< "${EMUSYNE_CMAKE_ARGS}"
    CMAKE_DEP_ARGS+=("${extra_args[@]}")
fi

# Upstream Clang 22 + libc++ (the SH4/SH2 preserve_none fast dispatch the project's hard guard requires;
# libstdc++ trips an incomplete-type std::vector instantiation that libc++ accepts). -rdynamic keeps the
# backtrace symbol names the crash handler prints.
CMAKE_COMPILER_ARGS=(
    "-DCMAKE_C_COMPILER=clang-22"
    "-DCMAKE_CXX_COMPILER=clang++-22"
    "-DCMAKE_CXX_FLAGS=-stdlib=libc++"
    "-DCMAKE_EXE_LINKER_FLAGS=-stdlib=libc++ -rdynamic"
    # The image's Khronos headers, newer than Ubuntu's (see the Dockerfile).
    "-DVulkan_INCLUDE_DIR=/opt/vulkan-headers/include"
)

mkdir -p "${ROOT_DIR}/artifacts"

for preset in ${EMUSYNE_PRESETS:-linux-x64-debug linux-x64-release}; do
    config=${preset#linux-x64-}
    artifact_name="emusyne-gui-linux-x64-${config}.tar.gz"
    status=0
    "${DOCKER_BIN}" run --rm --platform "${DOCKER_PLATFORM}" "${DOCKER_MOUNTS[@]}" -w /work "${IMAGE}" \
        cmake --preset "${preset}" "${CMAKE_DEP_ARGS[@]}" "${CMAKE_COMPILER_ARGS[@]}" || status=1
    if [[ ${status} -eq 0 ]]; then
        "${DOCKER_BIN}" run --rm --platform "${DOCKER_PLATFORM}" "${DOCKER_MOUNTS[@]}" -w /work "${IMAGE}" \
            cmake --build "cmake-build-${preset}" --target emusyne-gui || status=1
    fi
    if [[ ${status} -eq 0 ]]; then
        "${DOCKER_BIN}" run --rm --platform "${DOCKER_PLATFORM}" "${DOCKER_MOUNTS[@]}" -w /work "${IMAGE}" \
            sh -lc "set -e; dst='cmake-build-${preset}/emusyne-gui'; cp -f -L '${CONTAINER_DEPS_DIR}/lib/libSDL3.so.0' \"\$dst/\"; for lib in libc++.so.1 libc++abi.so.1 libgcc_s.so.1; do p=\$(clang++-22 -stdlib=libc++ -print-file-name=\$lib); [ -e \"\$p\" ] || p=\$(find /usr/lib /lib -name \$lib 2>/dev/null | head -1); cp -f -L \"\$p\" \"\$dst/\"; done" || status=1
    fi
    if [[ ${status} -eq 0 ]]; then
        "${DOCKER_BIN}" run --rm --platform "${DOCKER_PLATFORM}" "${DOCKER_MOUNTS[@]}" -w /work "${IMAGE}" \
            file "cmake-build-${preset}/emusyne-gui/emusyne-gui" || status=1
    fi
    if [[ ${status} -eq 0 ]]; then
        "${DOCKER_BIN}" run --rm --platform "${DOCKER_PLATFORM}" "${DOCKER_MOUNTS[@]}" -w /work "${IMAGE}" \
            sh -lc "cd cmake-build-${preset}/emusyne-gui && cmake -E tar czf /work/artifacts/${artifact_name} --format=gnutar -- emusyne-gui libSDL3.so.0 libc++.so.1 libc++abi.so.1 libgcc_s.so.1" || status=1
    fi
    if [[ ${status} -ne 0 ]]; then
        had_failure=1
    fi
done

exit ${had_failure:-0}
