#include "host_info.h"

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include "helpers/int.h"

#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif
#if defined(_WIN32)
#include <windows.h>
#elif defined(__APPLE__)
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <sys/utsname.h>
#include <unistd.h>
#endif

namespace {
using lines = std::vector<std::string>;
void add(lines &out, const char *format, ...) {
    char text[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    out.emplace_back(text);
}
#if defined(__x86_64__) || defined(__i386__)
void x86_cpu(lines &out) {
    u32 a, b, c, d;
    char vendor[13]{};
    if (!__get_cpuid(0, &a, &b, &c, &d)) return;
    std::memcpy(vendor, &b, 4); std::memcpy(vendor + 4, &d, 4); std::memcpy(vendor + 8, &c, 4);
    char brand[49]{};
    if (__get_cpuid(0x80000000, &a, &b, &c, &d) && a >= 0x80000004)
        for (u32 leaf = 0; leaf < 3; ++leaf) {
            __get_cpuid(0x80000002 + leaf, &a, &b, &c, &d);
            const u32 words[4]{a, b, c, d};
            std::memcpy(brand + leaf * 16, words, 16);
        }
    std::string name = brand;
    while (!name.empty() && name.front() == ' ') name.erase(name.begin());
    __get_cpuid(1, &a, &b, &c, &d);
    const u32 family = ((a >> 8) & 15) + ((a >> 8 & 15) == 15 ? (a >> 20) & 255 : 0);
    const u32 model = ((a >> 4) & 15) | (((a >> 8 & 15) == 6 || (a >> 8 & 15) == 15) ? ((a >> 16) & 15) << 4 : 0);
    const u32 stepping = a & 15;
    std::string features;
    const auto feature = [&](bool on, const char *what) { if (on) features += features.empty() ? what : std::string(" ") + what; };
    feature(c & (1u << 28), "AVX");
    u32 eb = 0, ec = 0, ed = 0, ea = 0;
    if (__get_cpuid_count(7, 0, &ea, &eb, &ec, &ed)) {
        feature(eb & (1u << 5), "AVX2");
        feature(eb & (1u << 3), "BMI1");
        feature(eb & (1u << 8), "BMI2");
        feature(eb & (1u << 16), "AVX-512");
    }
    feature(c & (1u << 17), "PCID");
    if (__get_cpuid(0x80000007, &a, &b, &c, &d)) feature(d & (1u << 8), "invariant-TSC");
    add(out, "CPU: %s (%s family %u model %u stepping %u), %s", name.c_str(), vendor, family, model, stepping,
        features.c_str());
}
#endif

#if defined(_WIN32)
std::string registry_string(const char *key, const char *value) {
    char text[256]{};
    DWORD size = sizeof text;
    if (RegGetValueA(HKEY_LOCAL_MACHINE, key, value, RRF_RT_REG_SZ, nullptr, text, &size) != ERROR_SUCCESS) return {};
    return text;
}
void windows(lines &out) {
    DWORD length = 0;
    GetLogicalProcessorInformationEx(RelationProcessorCore, nullptr, &length);
    u32 cores = 0, threads = 0;
    std::vector<char> buffer(length);
    if (length && GetLogicalProcessorInformationEx(RelationProcessorCore,
            reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data()), &length))
        for (DWORD at = 0; at < length;) {
            const auto *info = reinterpret_cast<PSYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX>(buffer.data() + at);
            if (info->Relationship == RelationProcessorCore) {
                ++cores;
                for (WORD g = 0; g < info->Processor.GroupCount; ++g)
                    for (KAFFINITY mask = info->Processor.GroupMask[g].Mask; mask; mask &= mask - 1) ++threads;
            }
            at += info->Size;
        }
    add(out, "%u cores, %u threads", cores, threads);
    MEMORYSTATUSEX memory{sizeof memory};
    if (GlobalMemoryStatusEx(&memory))
        add(out, "RAM: %.1f GB (%.1f GB free)", memory.ullTotalPhys / 1073741824.0, memory.ullAvailPhys / 1073741824.0);
    // RtlGetVersion tells the true version (GetVersionEx answers what the manifest claims).
    RTL_OSVERSIONINFOW os{sizeof os};
    using get_version = LONG(WINAPI *)(RTL_OSVERSIONINFOW *);
    const auto rtl = reinterpret_cast<get_version>(
        reinterpret_cast<void *>(GetProcAddress(GetModuleHandleA("ntdll.dll"), "RtlGetVersion")));
    const char *current = "SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion";
    DWORD revision = 0, size = sizeof revision;
    RegGetValueA(HKEY_LOCAL_MACHINE, current, "UBR", RRF_RT_REG_DWORD, nullptr, &revision, &size);
    if (rtl && !rtl(&os)) {
        // Windows 11 still names itself Windows 10 in ProductName: its builds start at 22000.
        std::string product = registry_string(current, "ProductName");
        if (os.dwBuildNumber >= 22000 && product.rfind("Windows 10", 0) == 0) product.replace(8, 2, "11");
        add(out, "%s %s (%lu.%lu build %lu.%lu)", product.c_str(), registry_string(current, "DisplayVersion").c_str(),
            os.dwMajorVersion, os.dwMinorVersion, os.dwBuildNumber, revision);
    }
    const char *bios = "HARDWARE\\DESCRIPTION\\System\\BIOS";
    const std::string maker = registry_string(bios, "SystemManufacturer"), model = registry_string(bios, "SystemProductName");
    if (!maker.empty() || !model.empty())
        add(out, "machine: %s %s", maker.c_str(), model.c_str());
}
#elif defined(__APPLE__)
std::string sysctl_string(const char *name) {
    char text[256]{};
    size_t size = sizeof text;
    return sysctlbyname(name, text, &size, nullptr, 0) ? std::string{} : std::string(text);
}
void apple(lines &out) {
    i32 cores = 0, threads = 0;
    size_t size = sizeof cores;
    sysctlbyname("hw.physicalcpu", &cores, &size, nullptr, 0);
    size = sizeof threads;
    sysctlbyname("hw.logicalcpu", &threads, &size, nullptr, 0);
    unsigned long long memory = 0;
    size = sizeof memory;
    sysctlbyname("hw.memsize", &memory, &size, nullptr, 0);
#if !defined(__x86_64__)
    add(out, "CPU: %s", sysctl_string("machdep.cpu.brand_string").c_str());
#endif
    add(out, "%d cores, %d threads", cores, threads);
    add(out, "RAM: %.1f GB", memory / 1073741824.0);
    add(out, "macOS %s (%s)", sysctl_string("kern.osproductversion").c_str(), sysctl_string("kern.osversion").c_str());
    add(out, "machine: %s", sysctl_string("hw.model").c_str());
}
#elif defined(__linux__)
// A Steam Deck's kernel names itself "valve".
void linux_host(lines &out) {
    add(out, "%ld threads", sysconf(_SC_NPROCESSORS_ONLN));
    const long pages = sysconf(_SC_PHYS_PAGES), available = sysconf(_SC_AVPHYS_PAGES), page = sysconf(_SC_PAGE_SIZE);
    if (pages > 0 && page > 0)
        add(out, "RAM: %.1f GB (%.1f GB free)", f64(pages) * f64(page) / 1073741824.0,
            available > 0 ? f64(available) * f64(page) / 1073741824.0 : 0.0);
    utsname name{};
    if (!uname(&name)) add(out, "%s %s (%s)", name.sysname, name.release, name.machine);
}
#endif
}

std::vector<std::string> host_info_lines() {
    lines out;
#if defined(__x86_64__) || defined(__i386__)
    x86_cpu(out);
#endif
#if defined(_WIN32)
    windows(out);
#elif defined(__APPLE__)
    apple(out);
#elif defined(__linux__)
    linux_host(out);
#endif
    return out;
}

void log_host_info() {
    for (const std::string &line : host_info_lines()) std::fprintf(stderr, "[host] %s\n", line.c_str());
}
