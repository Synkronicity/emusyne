#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace jsm {
class ram_write_log {
public:
    struct host_log {
        void *context{};
        bool (*fetch)(void *context, uint64_t *bits, size_t pages, bool *all){};
        bool (*rearm)(void *context, const uint64_t *bits, size_t pages){};
    };
    void attach(const uint8_t *base, size_t bytes, host_log log);
    void detach();
    [[nodiscard]] bool active() const { return host.fetch != nullptr; }
    void begin_session();
    void end_session();
    [[nodiscard]] bool in_session() const { return open; }
    void watch(const uint8_t *p, size_t bytes);
    [[nodiscard]] uint64_t stamp() { return clock.fetch_add(1, std::memory_order_acq_rel) + 1; }
    [[nodiscard]] bool unwritten(const uint8_t *p, size_t bytes, uint64_t since) const;
    void note(const uint8_t *p, size_t bytes);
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
