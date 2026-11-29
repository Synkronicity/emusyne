#include "host_memory.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#else
#include <unistd.h>
#endif

u64 host_physical_memory() {
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof status;
    return GlobalMemoryStatusEx(&status) ? u64(status.ullTotalPhys) : 0;
#elif defined(__APPLE__)
    u64 bytes = 0;
    size_t size = sizeof bytes;
    return sysctlbyname("hw.memsize", &bytes, &size, nullptr, 0) == 0 ? bytes : 0;
#else
    const long pages = sysconf(_SC_PHYS_PAGES), page = sysconf(_SC_PAGESIZE);
    return pages > 0 && page > 0 ? u64(pages) * u64(page) : 0;
#endif
}

u64 host_memory_quarters(u32 quarters) {
    const u64 physical = host_physical_memory();
    return (physical ? physical / 4 : 1ull << 30) * quarters;
}

u64 host_spare_memory([[maybe_unused]] u64 held) {
#if defined(_WIN32)
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof status;
    return GlobalMemoryStatusEx(&status) ? u64(std::min(status.ullAvailPhys, status.ullAvailPageFile)) : 0;
#elif defined(__APPLE__)
    i32 pressure = 1;
    size_t size = sizeof pressure;
    if (sysctlbyname("kern.memorystatus_vm_pressure_level", &pressure, &size, nullptr, 0) == 0 && pressure > 1) return 0;
    const u64 half = host_physical_memory() / 2;
    return half > held ? half - held : 0;
#else
    if (FILE *file = std::fopen("/proc/meminfo", "r")) {
        char line[128];
        unsigned long long kilobytes = 0;
        bool found = false;
        while (!found && std::fgets(line, sizeof line, file)) found = std::sscanf(line, "MemAvailable: %llu kB", &kilobytes) == 1;
        std::fclose(file);
        if (found) return static_cast<u64>(kilobytes) << 10;
    }
    const u64 half = host_physical_memory() / 2;
    return half > held ? half - held : 0;
#endif
}

u64 host_memory_margin() {
    constexpr u64 least = static_cast<u64>(2) << 30;
#if defined(__APPLE__)
    return least;
#else
    return std::max(least, host_physical_memory() / 4);
#endif
}

bool too_large_to_load(u64 bytes) {
    const u64 physical = host_physical_memory();
    return physical && bytes > physical / 2;
}
