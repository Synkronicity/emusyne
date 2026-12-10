ARG LLVM_MINGW_IMAGE=mstorsjo/llvm-mingw:dev
FROM ${LLVM_MINGW_IMAGE}

ARG SDL3_VERSION=3.4.4
ARG VULKAN_SDK_VERSION=1.3.290.0
ARG LIBUSB_VERSION=1.0.30
ARG LIBUSB_SHA256=fea36f34f9156400209595e300840767ab1a385ede1dc7ee893015aea9c6dbaf
ARG MINGW_TARGET=x86_64-w64-mingw32

RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
        bzip2 \
        ca-certificates \
        curl \
        glslc \
        make \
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

# libusb-1.0 for a real Steel Battalion controller: built from its release source into the sysroot
# (include/libusb-1.0, lib/libusb-1.0.dll.a, bin/libusb-1.0.dll), which the release zip ships beside the exe.
RUN SYSROOT="/opt/llvm-mingw/${MINGW_TARGET}" \
    && curl -L -o /tmp/libusb.tar.bz2 \
        "https://github.com/libusb/libusb/releases/download/v${LIBUSB_VERSION}/libusb-${LIBUSB_VERSION}.tar.bz2" \
    && echo "${LIBUSB_SHA256}  /tmp/libusb.tar.bz2" | sha256sum -c - \
    && tar -C /tmp -xjf /tmp/libusb.tar.bz2 \
    && cd "/tmp/libusb-${LIBUSB_VERSION}" \
    && ./configure --host="${MINGW_TARGET}" CC="${MINGW_TARGET}-clang" --prefix="${SYSROOT}" --disable-static \
    && make -j"$(nproc)" install \
    && cd / && rm -rf /tmp/libusb.tar.bz2 "/tmp/libusb-${LIBUSB_VERSION}"

ENV PATH="/opt/cmake/bin:${PATH}"

# git stamps the build with its commit (cmake/EmusyneCommit.cmake). The source is mounted from the host,
# owned by another user than the container's, so git is told to trust any directory.
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends git \
    && rm -rf /var/lib/apt/lists/* \
    && git config --system --add safe.directory '*'

WORKDIR /work
