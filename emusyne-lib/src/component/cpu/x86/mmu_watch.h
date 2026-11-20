#pragma once

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
#include <cstdio>
#include <cstdint>
#if defined(__APPLE__)
#include <execinfo.h>
#endif

namespace X86::mmu_watch {
struct configuration {
    uint32_t page{UINT32_MAX};
    uint64_t from{}, to{UINT64_MAX};
    bool stacks{};
};

namespace detail {
struct state {
    configuration options;
    uint32_t count{};
};
inline state watch;
}

inline const configuration &config() { return detail::watch.options; }
inline void configure(const configuration &options) { detail::watch = {options}; }

inline void note(const char *event, uint32_t linear, uint32_t physical,
                 uint32_t owner_tag, uint32_t pte, u32 permissions,
                 u32 mapped, uint64_t master, uint32_t eip,
                 bool native, bool collision = false) {
    const auto &cfg = config();
    auto &count = detail::watch.count;
    const uint32_t page = linear >> 12;
    if (cfg.page == UINT32_MAX || master < cfg.from || master >= cfg.to ||
        (collision ? ((page & 2047) != (cfg.page & 2047)) : page != cfg.page) ||
        count >= 2048)
        return;
    std::fprintf(stderr,
        "[PC-MMU-WATCH] n=%u event=%s linear=%08x physical=%08x tag=%08x "
        "pte=%08x permissions=%02x mapped=%u master=%llu eip=%08x native=%u\n",
        count++, event, linear, physical, owner_tag, pte, permissions, mapped,
        static_cast<unsigned long long>(master), eip, native ? 1u : 0u);
#if defined(__APPLE__)
    if (cfg.stacks) {
        void *frames[10];
        const i32 frame_count = backtrace(frames, 10);
        backtrace_symbols_fd(frames, frame_count, 2);
    }
#endif
}
} // namespace X86::mmu_watch
#endif
