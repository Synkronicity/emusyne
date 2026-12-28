#include "thread_placement.h"
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace thread_placement {
namespace {
struct plan {
    std::vector<std::vector<ULONG>> own; // each emulated core's CPU sets: one host core's
    std::vector<ULONG> others;
};

// (Not in every toolchain's import library.)
template<class F> F kernel32(const char *name) { return reinterpret_cast<F>(reinterpret_cast<void *>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name))); }

// CPU sets rather than affinity masks: the scheduler keeps to them, and gives way where it has to (a parked core, the power
// plan's), and a thread of ours made later gets the process's.
plan make_plan(unsigned count) {
    struct core {
        ULONG cluster{}, number{};
        BYTE efficiency{};
        std::vector<ULONG> sets;
    };
    const auto information = kernel32<BOOL(WINAPI *)(PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG, HANDLE, ULONG)>("GetSystemCpuSetInformation");
    if (!information) return {};
    ULONG length = 0;
    information(nullptr, 0, &length, GetCurrentProcess(), 0);
    std::vector<char> buffer(length);
    if (!length || !information(reinterpret_cast<PSYSTEM_CPU_SET_INFORMATION>(buffer.data()), length, &length, GetCurrentProcess(), 0)) return {};
    std::vector<core> cores;
    for (ULONG at = 0; at < length;) {
        const auto &info = *reinterpret_cast<const SYSTEM_CPU_SET_INFORMATION *>(buffer.data() + at);
        if (info.Type == CpuSetInformation) {
            const auto &s = info.CpuSet;
            const ULONG cluster = static_cast<ULONG>(s.Group) << 8 | s.LastLevelCacheIndex, number = static_cast<ULONG>(s.Group) << 8 | s.CoreIndex;
            auto found = std::ranges::find(cores, number, &core::number);
            if (found == cores.end()) found = cores.insert(cores.end(), core{cluster, number, s.EfficiencyClass, {}});
            found->sets.push_back(s.Id);
        }
        at += info.Size;
    }
    BYTE fastest = 0;
    for (const core &c : cores) fastest = std::max(fastest, c.efficiency);
    // The first cluster with enough of the fastest cores.
    std::vector<ULONG> clusters, enough;
    for (const core &c : cores)
        if (c.efficiency == fastest && std::ranges::find(clusters, c.cluster) == clusters.end()) clusters.push_back(c.cluster);
    for (const ULONG cluster : clusters)
        if (std::ranges::count_if(cores, [&](const core &c) { return c.cluster == cluster && c.efficiency == fastest; }) >= static_cast<long long>(count)) enough.push_back(cluster);
    constexpr size_t BESIDE = 2; // cores for the rest: the renderer and the GPU's thread are as busy
    if (clusters.size() < 2 || enough.empty() || cores.size() < count + BESIDE) return {};
    plan p;
    for (const core &c : cores)
        if (c.cluster == enough.front() && c.efficiency == fastest && p.own.size() < count) p.own.push_back(c.sets);
        else p.others.insert(p.others.end(), c.sets.begin(), c.sets.end());
    return p;
}

bool thread_sets(const std::vector<ULONG> &sets) {
    static const auto set = kernel32<BOOL(WINAPI *)(HANDLE, const ULONG *, ULONG)>("SetThreadSelectedCpuSets");
    return set && set(GetCurrentThread(), sets.empty() ? nullptr : sets.data(), static_cast<ULONG>(sets.size()));
}
bool process_sets(const std::vector<ULONG> &sets) {
    static const auto set = kernel32<BOOL(WINAPI *)(HANDLE, const ULONG *, ULONG)>("SetProcessDefaultCpuSets");
    return set && set(GetCurrentProcess(), sets.empty() ? nullptr : sets.data(), static_cast<ULONG>(sets.size()));
}

std::mutex lock;
unsigned placed{};
} // namespace

void place(int index, unsigned count) {
    static thread_local int mine = -1;
    // EMUSYNE_THREAD_PLACEMENT=0: left to the scheduler.
    static const bool off = std::getenv("EMUSYNE_THREAD_PLACEMENT") && *std::getenv("EMUSYNE_THREAD_PLACEMENT") == '0';
    if (off || mine == index) return;
    const std::lock_guard held(lock);
    static const plan p = make_plan(count);
    if (p.own.empty() || index >= static_cast<int>(p.own.size())) return;
    if (index < 0) {
        thread_sets({});
        if (!--placed) process_sets({});
    } else {
        if (!thread_sets(p.own[static_cast<size_t>(index)])) return;
        if (mine < 0 && !placed++) {
            process_sets(p.others);
            std::fprintf(stderr, "[host] the machine's %u cores each on a core of their own in one cluster; the rest of the process on the other %zu threads\n",
                         count, p.others.size());
        }
    }
    mine = index;
}
bool thread_each() { return false; }
} // namespace thread_placement
#else
#include <fstream>
#include <string>

namespace thread_placement {
void place(int, unsigned) {}
bool thread_each() {
#if defined(__linux__) && !defined(__ANDROID__)
    // By the board's names: both Decks (LCD Jupiter, OLED Galileo) have the four cores of two threads measured (xbox360.cpp).
    std::ifstream vendor("/sys/class/dmi/id/sys_vendor"), product("/sys/class/dmi/id/product_name");
    std::string vendor_name, product_name;
    std::getline(vendor, vendor_name);
    std::getline(product, product_name);
    return vendor_name == "Valve" && (product_name == "Jupiter" || product_name == "Galileo");
#else
    return false;
#endif
}
} // namespace thread_placement
#endif
