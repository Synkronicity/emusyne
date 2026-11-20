#pragma once
#include "helpers/int.h"
#if defined(XBOX_DIAG)
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include "helpers/test_env.h"
#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#endif

// The counter is the TSC, the virtual counter on AArch64, read inside a VM as well, with no
// system call.
namespace jsm::stall {
inline u64 now() {
#if defined(__x86_64__) || defined(_M_X64)
    return __rdtsc();
#elif defined(__aarch64__)
    u64 v; __asm__ __volatile__("mrs %0, cntvct_el0" : "=r"(v)); return v;
#else
    return u64(std::chrono::steady_clock::now().time_since_epoch().count());
#endif
}
struct settings_t {
    bool on{};
    u64 threshold{};
    f64 ticks_ms{};
};
inline settings_t settings;
struct watch {
    // Inside a VM the counter can read otherwise than on the host.
    u64 last{};
    u64 last_board{};
    u64 left{};
    u32 depth{};
    struct entry { const char *what; u64 detail; u32 depth; u64 ticks; u32 count; };
    static constexpr u32 kept = 24;
    std::array<entry, kept> work{};
    u32 entries{};
    u64 reported{};
};
inline thread_local watch state;
inline void configure() {
    const char *v = test_env("XBOX_STALL_MS");
    const f64 ms = v && *v ? std::strtod(v, nullptr) : 0.0;
    if (ms <= 0) return;
    const auto c0 = std::chrono::steady_clock::now(); const u64 t0 = now();
    while (std::chrono::steady_clock::now() - c0 < std::chrono::milliseconds(20)) {}
    const auto c1 = std::chrono::steady_clock::now(); const u64 t1 = now();
    const f64 elapsed = std::chrono::duration<f64, std::milli>(c1 - c0).count();
    settings.ticks_ms = static_cast<f64>(t1 - t0) / elapsed;
    settings.threshold = static_cast<u64>(ms * settings.ticks_ms);
    settings.on = settings.ticks_ms > 0;
    std::fprintf(stderr, "[stall] pauses over %.1f ms are said (XBOX_STALL_MS), %.1f counter ticks a microsecond\n",
                 ms, settings.ticks_ms / 1000.0);
}
inline void note(const char *what, u64 detail, u32 depth, u64 ticks) {
    auto &s = state;
    for (u32 n = 0; n < s.entries; ++n) {
        auto &e = s.work[n];
        if (e.what == what && e.detail == detail && e.depth == depth) { e.ticks += ticks; ++e.count; return; }
    }
    if (s.entries < watch::kept) { s.work[s.entries++] = {what, detail, depth, ticks, 1}; return; }
    auto *least = std::min_element(s.work.begin(), s.work.end(), [](const watch::entry &a, const watch::entry &b) { return a.ticks < b.ticks; });
    if (least->ticks < ticks) *least = {what, detail, depth, ticks, 1};
}
struct scope {
    u64 t0; const char *what; u64 detail;
    scope(const char *w, u64 d = 0) : t0(settings.on ? now() : 0), what(w), detail(d) { if (settings.on) ++state.depth; }
    ~scope() { if (settings.on) { --state.depth; note(what, detail, state.depth, now() - t0); } }
    scope(const scope &) = delete; scope &operator=(const scope &) = delete;
};
inline void left_frame() { if (settings.on) state.left = now(); }
inline void entered_frame() { if (settings.on && state.left) note("outside the machine (the frontend, between frames)", 0, 0, now() - state.left); }
inline void step(u64 frame, u64 board_ns) {
    auto &s = state;
    if (!settings.on) return;
    const f64 ms = settings.ticks_ms;
    const u64 board_us_since = board_ns > s.last_board ? (board_ns - s.last_board) / 1000 : 0;
    s.last_board = board_ns;
    const u64 t = now(), gap = t - s.last;
    if (s.last && gap > settings.threshold) {
        std::sort(s.work.begin(), s.work.begin() + s.entries, [](const watch::entry &a, const watch::entry &b) { return a.ticks > b.ticks; });
        u64 outer = 0;
        for (u32 n = 0; n < s.entries; ++n) if (!s.work[n].depth) outer += s.work[n].ticks;
        std::fprintf(stderr, "[stall] f%llu: %.1f ms since the last scheduler step (board %llu us):",
                     static_cast<unsigned long long>(frame), static_cast<f64>(gap) / ms, static_cast<unsigned long long>(board_us_since));
        for (u32 n = 0; n < s.entries && n < 10; ++n) {
            const auto &e = s.work[n];
            if (static_cast<f64>(e.ticks) / ms < 0.05) break;
            std::fprintf(stderr, "%s %s%s", n ? ";" : "", e.depth ? std::string(e.depth, '>').c_str() : "", e.what);
            if (e.detail) std::fprintf(stderr, " %llx", static_cast<unsigned long long>(e.detail));
            std::fprintf(stderr, " %.1f ms", static_cast<f64>(e.ticks) / ms);
            if (e.count > 1) std::fprintf(stderr, " (%u)", e.count);
        }
        std::fprintf(stderr, "; untimed %.1f ms\n", static_cast<f64>(gap > outer ? gap - outer : 0) / ms);
        ++s.reported;
    }
    s.entries = 0; s.last = t; s.depth = 0;
}
}
#else
// Built with EMUSYNE_XBOX_DIAG only; here every scope and step is empty.
namespace jsm::stall {
inline void configure() {}
struct scope {
    explicit scope(const char *, u64 = 0) {}
    scope(const scope &) = delete; scope &operator=(const scope &) = delete;
};
inline void left_frame() {}
inline void entered_frame() {}
inline void step(u64, u64) {}
}
#endif
