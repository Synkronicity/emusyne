#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>
#if defined(_MSC_VER) && !defined(__clang__) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

namespace jsm {
class ram_write_log {
public:
    struct host_log {
        void *context{};
        bool (*fetch)(void *context, uint64_t *bits, size_t pages, bool *all){};
        bool (*rearm)(void *context, const uint64_t *bits, size_t pages){};
        // Armed marks (the 360's): a page is trusted only while it is armed and unwritten. Watched, its mark is
        // "unarmed" until end_session has armed it (rearm returning with the arming in effect on every CPU); a
        // store the host's protection catches marks it "written" at once (stored), not at the next session.
        // Without them a store between a read and the page's arming, or within a session, kept a stale hash.
        bool armed_marks{};
    };
    void attach(const uint8_t *base, size_t bytes, host_log log);
    void detach();
    [[nodiscard]] bool active() const { return host.fetch != nullptr; }
    [[nodiscard]] bool covers(const uint8_t *p, size_t bytes) const {
        size_t first, last;
        return active() && range(p, bytes, first, last);
    }
    void begin_session();
    void end_session();
    [[nodiscard]] bool in_session() const { return open; }
    void watch(const uint8_t *p, size_t bytes);
    [[nodiscard]] uint64_t stamp() { return clock.fetch_add(1, std::memory_order_acq_rel) + 1; }
    [[nodiscard]] bool unwritten(const uint8_t *p, size_t bytes, uint64_t since) const;
    void prefetch(const uint8_t *p) const {
        size_t first, last;
        if (!range(p, 1, first, last)) return;
#if defined(__GNUC__) || defined(__clang__)
        __builtin_prefetch(&marks[first]);
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
        _mm_prefetch(reinterpret_cast<const char *>(&marks[first]), _MM_HINT_T0);
#endif
    }
    void note(const uint8_t *p, size_t bytes);
    // The host's protection caught a store to page `page` (armed marks): untrusted until armed again.
    void stored(size_t page) {
        if (host.armed_marks && page < pages) marks[page].store(WRITTEN, std::memory_order_release);
    }
    static constexpr uint64_t UNARMED = ~uint64_t{0} - 1, WRITTEN = ~uint64_t{0};
    struct stats_t { uint64_t sessions, folded, cooled, watched_pages; };
    [[nodiscard]] stats_t stats() const;

private:
    bool range(const uint8_t *p, size_t bytes, size_t &first, size_t &last) const;
    void raise(size_t page, uint64_t value);
    host_log host{};
    const uint8_t *base{};
    size_t pages{}, words{};
    bool open{};
    std::atomic<uint64_t> clock{1};
    uint32_t session_index{};
    std::unique_ptr<std::atomic<uint64_t>[]> marks;
    std::vector<uint64_t> watched, fetched, to_rearm;
    std::vector<uint32_t> last_dirty, cool_until;
    std::vector<uint8_t> streak;
    uint64_t sessions{}, folded{}, cooled{};
};
extern ram_write_log &g_ram_write_log;
}
