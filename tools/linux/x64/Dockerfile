FROM ubuntu:24.04

ARG SDL3_VERSION=3.4.4
ARG VULKAN_SDK_VERSION=1.3.290.0

ENV DEBIAN_FRONTEND=noninteractive

RUN apt-get update \
    && apt-get install -y --no-install-recommends \
        build-essential \
        ca-certificates \
        curl \
        file \
        glslc \
        libasound2-dev \
        libdbus-1-dev \
        libegl1-mesa-dev \
        libgl1-mesa-dev \
        libibus-1.0-dev \
        libpulse-dev \
        libudev-dev \
        libvulkan-dev \
        libwayland-dev \
        libx11-dev \
        libxcursor-dev \
        libxext-dev \
        libxi-dev \
        libxinerama-dev \
        libxkbcommon-dev \
        libxkbcommon-x11-dev \
        libxrandr-dev \
        libxrender-dev \
        libxss-dev \
        libxtst-dev \
        pkg-config \
        python3-venv \
        wayland-protocols \
    && rm -rf /var/lib/apt/lists/*

RUN python3 -m venv /opt/cmake \
    && /opt/cmake/bin/pip install --no-cache-dir "cmake>=3.31" ninja

ENV PATH="/opt/cmake/bin:${PATH}"

RUN curl -L \
        -o "/tmp/SDL3-${SDL3_VERSION}.tar.gz" \
        "https://github.com/libsdl-org/SDL/releases/download/release-${SDL3_VERSION}/SDL3-${SDL3_VERSION}.tar.gz" \
    && tar -C /tmp -xzf "/tmp/SDL3-${SDL3_VERSION}.tar.gz" \
    && cmake -S "/tmp/SDL3-${SDL3_VERSION}" -B /tmp/sdl3-build -GNinja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX=/opt/sdl3 \
        -DSDL_SHARED=ON \
        -DSDL_STATIC=OFF \
        -DSDL_TEST_LIBRARY=OFF \
    && cmake --build /tmp/sdl3-build \
    && cmake --install /tmp/sdl3-build \
    && rm -rf "/tmp/SDL3-${SDL3_VERSION}" /tmp/sdl3-build "/tmp/SDL3-${SDL3_VERSION}.tar.gz"

ENV PKG_CONFIG_PATH="/opt/sdl3/lib/pkgconfig"

# Ubuntu 24.04's Vulkan headers (1.3.275) predate VK_KHR_dynamic_rendering_local_read, which the NVxx
# renderer uses. Khronos' headers of the Windows image's release go to /opt/vulkan-headers, and the build
# script names them; Ubuntu's loader stays (the extension is reached through feature structs alone).
RUN curl -L -o /tmp/vk-headers.tar.gz \
        "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/vulkan-sdk-${VULKAN_SDK_VERSION}.tar.gz" \
    && tar -C /tmp -xzf /tmp/vk-headers.tar.gz \
    && mkdir -p /opt/vulkan-headers \
    && cp -r "/tmp/Vulkan-Headers-vulkan-sdk-${VULKAN_SDK_VERSION}/include" /opt/vulkan-headers/ \
    && rm -rf /tmp/vk-headers.tar.gz "/tmp/Vulkan-Headers-vulkan-sdk-${VULKAN_SDK_VERSION}"

# Upstream Clang 22 from apt.llvm.org (Ubuntu's clang is too old for the SH4/SH2 preserve_none fast
# dispatch the project's hard guard requires) + libc++ (the project builds against libc++ on macOS and
# the Windows llvm-mingw build; libstdc++ trips an incomplete-type std::vector instantiation libc++ accepts).
RUN apt-get update \
    && apt-get install -y --no-install-recommends gnupg lsb-release software-properties-common \
    && curl -fsSL https://apt.llvm.org/llvm.sh -o /tmp/llvm.sh \
    && chmod +x /tmp/llvm.sh \
    && /tmp/llvm.sh 22 \
    && apt-get install -y --no-install-recommends libc++-22-dev libc++abi-22-dev \
    && rm -rf /var/lib/apt/lists/* /tmp/llvm.sh \
    && ln -sf /usr/bin/clang-22 /usr/local/bin/clang \
    && ln -sf /usr/bin/clang++-22 /usr/local/bin/clang++

# git stamps the build with its commit (cmake/EmusyneCommit.cmake). The source is mounted from the host,
# owned by another user than the container's, so git is told to trust any directory.
RUN apt-get update \
    && DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends git \
    && rm -rf /var/lib/apt/lists/* \
    && git config --system --add safe.directory '*'

WORKDIR /work
