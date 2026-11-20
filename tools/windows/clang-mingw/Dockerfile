ARG LLVM_MINGW_IMAGE=mstorsjo/llvm-mingw:dev
FROM ${LLVM_MINGW_IMAGE}

ARG SDL3_VERSION=3.4.4
ARG VULKAN_SDK_VERSION=1.3.290.0
ARG MINGW_TARGET=x86_64-w64-mingw32

RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        ca-certificates \
        curl \
        glslc \
        pkg-config \
        python3-venv \
    && rm -rf /var/lib/apt/lists/*

RUN python3 -m venv /opt/cmake \
    && /opt/cmake/bin/pip install --no-cache-dir "cmake>=3.31" ninja

RUN curl -L \
        -o "/tmp/SDL3-devel-${SDL3_VERSION}-mingw.tar.gz" \
        "https://github.com/libsdl-org/SDL/releases/download/release-${SDL3_VERSION}/SDL3-devel-${SDL3_VERSION}-mingw.tar.gz" \
    && tar -C /opt -xzf "/tmp/SDL3-devel-${SDL3_VERSION}-mingw.tar.gz" \
    && ln -s "/opt/SDL3-${SDL3_VERSION}/x86_64-w64-mingw32" /opt/sdl3-mingw \
    && rm "/tmp/SDL3-devel-${SDL3_VERSION}-mingw.tar.gz"

# Vulkan for the Windows target. The mingw toolchain finds packages ONLY inside its sysroot, so seed it with:
#   - Vulkan-Headers (header-only) -> sysroot/include, so #include <vulkan/vulkan.h> resolves;
#   - a vulkan-1 import library generated from the loader's .def via llvm-dlltool -> sysroot/lib, so the
#     linker can resolve vk* symbols. The real vulkan-1.dll ships with the user's GPU driver at runtime,
#     so we never bundle it — we only need something to link against. find_package(Vulkan) then succeeds.
RUN SYSROOT="/opt/llvm-mingw/${MINGW_TARGET}" \
    && curl -L -o /tmp/vk-headers.tar.gz \
        "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/vulkan-sdk-${VULKAN_SDK_VERSION}.tar.gz" \
    && tar -C /tmp -xzf /tmp/vk-headers.tar.gz \
    && cp -r "/tmp/Vulkan-Headers-vulkan-sdk-${VULKAN_SDK_VERSION}/include/." "${SYSROOT}/include/" \
    && curl -L -o /tmp/vulkan-1.def \
        "https://raw.githubusercontent.com/KhronosGroup/Vulkan-Loader/vulkan-sdk-${VULKAN_SDK_VERSION}/loader/vulkan-1.def" \
    && llvm-dlltool -m i386:x86-64 -D vulkan-1.dll -d /tmp/vulkan-1.def -l "${SYSROOT}/lib/libvulkan-1.dll.a" \
    && rm -rf /tmp/vk-headers.tar.gz "/tmp/Vulkan-Headers-vulkan-sdk-${VULKAN_SDK_VERSION}" /tmp/vulkan-1.def

ENV PATH="/opt/cmake/bin:${PATH}"

# git stamps the build with its commit (cmake/EmusyneCommit.cmake). The source is mounted from the host,
# owned by another user than the container's, so git is told to trust any directory.
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends git \
    && rm -rf /var/lib/apt/lists/* \
    && git config --system --add safe.directory '*'

WORKDIR /work
