#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <set>
#include <string>
#include <utility>

#include "helpers/int.h"

namespace unmodelled_detail {
struct said_call {
    std::atomic<bool> ready{};
    const char *area{}, *what{};
    u64 value{};
};
// Room for many more reports than a run makes: a full table would send every call down the locked
// path (one Xbox 360 boot reports ~1300 distinct register values).
inline constexpr u32 said_bits = 14, said_slots = 1u << said_bits;
inline std::array<said_call, said_slots> said_calls{};
inline u32 said_slot(const char *area, const char *what, u64 value) {
    const u64 h = (static_cast<u64>(reinterpret_cast<uintptr_t>(area)) ^
                   (static_cast<u64>(reinterpret_cast<uintptr_t>(what)) << 1) ^ (value * 0x9e3779b97f4a7c15ull)) *
                  0xbf58476d1ce4e5b9ull;
    return static_cast<u32>(h >> (64 - said_bits));
}
}

inline void report_unmodelled(const char *area, const char *what, u64 value = ~u64{0}) {
    using namespace unmodelled_detail;
    const u32 home = said_slot(area, what, value);
    for (u32 n = 0, at = home; n < said_slots; ++n, at = (at + 1) & (said_slots - 1)) {
        const said_call &call = said_calls[at];
        if (!call.ready.load(std::memory_order_acquire)) break;
        if (call.area == area && call.what == what && call.value == value) return;
    }
    static std::mutex lock;
    static std::set<std::pair<std::string, u64>> said;
    std::lock_guard guard(lock);
    for (u32 n = 0, at = home; n < said_slots; ++n, at = (at + 1) & (said_slots - 1)) {
        said_call &call = said_calls[at];
        if (!call.ready.load(std::memory_order_relaxed)) {
            call.area = area;
            call.what = what;
            call.value = value;
            call.ready.store(true, std::memory_order_release);
            break;
        }
        if (call.area == area && call.what == what && call.value == value) break;
    }
    if (!said.emplace(std::string(area) + '\0' + what, value).second) return;
    if (value == ~u64{0}) std::fprintf(stderr, "\n[unmodelled] %s: %s\n", area, what);
    else std::fprintf(stderr, "\n[unmodelled] %s: %s (%llxh)\n", area, what, static_cast<unsigned long long>(value));
}
