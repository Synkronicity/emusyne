#pragma once
// The process host's capabilities (services.h): guest code runs as the process's own and its memory
// is mapped with the operating system's own calls (mapping.h, win32.h).
#include "services.h"
#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace host_memory {
inline const capabilities &process_capabilities() {
#if defined(_WIN32)
    constexpr uint32_t page = 4096;
#else
    const auto page = static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
#endif
    static const capabilities process{
#if defined(__aarch64__)
        .isa = instruction_set::aarch64,
        .remap = remap_cost::system_call,
        .ordering = memory_ordering::absent,
#else
        .isa = instruction_set::x86_64,
        .remap = remap_cost::system_call,
        .ordering = memory_ordering::tso_inherent,
#endif
        .host_page_bytes = page, .granule_bytes = page, .vcpus = 1,
#if defined(_WIN32)
        .process_mapping = false,
#else
        .process_mapping = true,
#endif
#if (defined(__linux__) || defined(__ANDROID__)) && defined(__aarch64__)
        .wake = true,
#else
        // A Linux arm64 signal keeps its syndrome in a record process_context.h does not read.
        .fault_direction = true,
#endif
    };
    return process;
}
} // namespace host_memory
