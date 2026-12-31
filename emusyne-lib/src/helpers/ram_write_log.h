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
        // The host's protection sees only the stores made inside the guest (HVF: the machine runs in the VM, and a
        // thread outside it, the GPU's pull job or a disk's, reaches an armed page with no fault): the emulator's
        // own device stores are noted (note_host_store).
        bool host_stores_unseen{};
        // Optional, with armed marks: rearm only takes the pages, and the host arms them when it cheaply can (HVF: on a
        // CPU's own thread). The pages whose arming has come into effect since the last call: begin_session takes them, and
        // none is trusted before.
        bool (*armed_since)(void *context, uint64_t *bits, size_t pages){};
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
    // Why unwritten() would say no (a census's): 0 it would say yes; 1 no session open or out of range; 2 a page
    // cooling (dirty in too many sessions running, or armed again and again for nothing: not watched for a while); 3 a page not watched (dirty as the
    // session began, or never watched); 4 a page watched this session, not armed till its end; 5 a store caught
    // on a page since it was armed; 6 a page marked since `since` (folded in, or noted).
    [[nodiscard]] int untrusted_why(const uint8_t *p, size_t bytes, uint64_t since) const;
    // A page's history (a missed write's report): the stamps of its last note, fold, arming and caught store
    // (0 where none), its mark now, the session of its last fold and the session now.
    struct page_history { uint64_t noted, folded, armed, stored, mark; uint32_t fold_session, session; };
    [[nodiscard]] page_history history(const uint8_t *p) const;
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
    // A store one of the emulator's devices made (a DMA transfer, the GPU's own writes): noted where the host's
    // protection would not have caught it (host_log::host_stores_unseen).
    void note_host_store(const uint8_t *p, size_t bytes) {
        if (host.host_stores_unseen) note(p, bytes);
    }
    // Moved on by whatever may turn an unwritten() that said yes into a no (a store caught or noted, a session's folding in):
    // while it stands still, such a yes stands. Read before the question, for an answer kept with it.
    [[nodiscard]] uint64_t changes() const { return changed.load(std::memory_order_acquire); }
    // The same of these bytes alone: moved on by what touched their megabytes, or everything. (Red Dead Redemption stores to its
    // vertex buffers all the time: by changes() every texture's yes was asked for again at each draw.)
    [[nodiscard]] uint64_t changes(const uint8_t *p, size_t bytes) const {
        size_t first, last;
        uint64_t sum = changed_whole.load(std::memory_order_acquire);
        if (range(p, bytes, first, last))
            for (size_t a = first >> AREA_LOG2; a <= last >> AREA_LOG2; ++a) sum += areas[a].load(std::memory_order_acquire);
        return sum;
    }
    // The host's protection caught a store to page `page` (armed marks): untrusted until armed again.
    void stored(size_t page) {
        if (host.armed_marks && page < pages) {
            marks[page].store(WRITTEN, std::memory_order_release);
            last_stored[page].store(clock.load(std::memory_order_relaxed), std::memory_order_relaxed);
            change_at(page);
            changed.fetch_add(1, std::memory_order_acq_rel);
            // Seen by every core before the store the caller lets through: a release orders only what came
            // before it, and the guest's store, made after the fault returns, could show before the mark.
            std::atomic_thread_fence(std::memory_order_seq_cst);
        }
    }
    static constexpr uint64_t UNARMED = ~uint64_t{0} - 1, WRITTEN = ~uint64_t{0};
    struct stats_t { uint64_t sessions, folded, cooled, watched_pages, armed_early, cooled_idle; };
    [[nodiscard]] stats_t stats() const;

private:
    bool range(const uint8_t *p, size_t bytes, size_t &first, size_t &last) const {
        if (!bytes || p < base || static_cast<size_t>(p - base) >= (pages << 12) || bytes > (pages << 12) - static_cast<size_t>(p - base)) return false;
        first = static_cast<size_t>(p - base) >> 12;
        last = (static_cast<size_t>(p - base) + bytes - 1) >> 12;
        return true;
    }
    static constexpr unsigned AREA_LOG2 = 8; // (pages of an area: a megabyte)
    void change_at(size_t page) { areas[page >> AREA_LOG2].fetch_add(1, std::memory_order_acq_rel); }
    void change_all() {
        changed_whole.fetch_add(1, std::memory_order_acq_rel);
        changed.fetch_add(1, std::memory_order_acq_rel);
    }
    void raise(size_t page, uint64_t value);
    host_log host{};
    const uint8_t *base{};
    size_t pages{}, words{};
    bool open{};
    std::atomic<uint64_t> clock{1}, changed{0}, changed_whole{0};
    std::unique_ptr<std::atomic<uint64_t>[]> areas;
    uint32_t session_index{};
    std::unique_ptr<std::atomic<uint64_t>[]> marks;
    // Each page's last note, fold, arming and caught store (page_history's).
    std::unique_ptr<std::atomic<uint64_t>[]> last_noted, last_folded, last_armed, last_stored;
    std::vector<uint64_t> watched, fetched, to_rearm;
    std::vector<uint32_t> last_dirty, cool_until;
    std::vector<uint8_t> streak;
    // The bytes of a page not trusted that reads have asked to be watched since it cooled or was last armed (armed marks:
    // watch): what was hashed of it for want of trust.
    std::vector<uint32_t> asked;
    // Armed marks: the bytes of the page that reads were vouched for since it was armed (unwritten said yes: the caller's
    // thread's alone), how many armings running a store ended before they had paid (idle_arms), and how far its cooling
    // for that has grown (cool_level).
    mutable std::vector<uint32_t> vouched;
    std::vector<uint8_t> idle_arms, cool_level;
    void arm();
    void armed(const uint64_t *bits);
    uint64_t sessions{}, folded{}, cooled{}, armed_early{}, cooled_idle{};
};
extern ram_write_log &g_ram_write_log;
}
