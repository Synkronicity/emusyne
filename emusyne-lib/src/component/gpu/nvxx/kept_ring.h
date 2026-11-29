#pragma once
#include "helpers/int.h"
#include <deque>
#include <unordered_map>

namespace NVxx {
class kept_ring {
public:
    static constexpr u32 none = ~0u;
    explicit kept_ring(u32 capacity) : capacity_(capacity) {}

    u32 hit(u64 id, u64 batch) {
        const auto found = resident.find(id);
        if (found == resident.end()) return none;
        entry &kept_entry = kept[found->second - popped];
        kept_entry.last_batch = batch;
        return kept_entry.offset;
    }

    [[nodiscard]] bool overrun_soon(u32 offset) const { return written_after(offset) >= capacity_ - capacity_ / 4; }

    void forget(u64 id) { resident.erase(id); }

    u32 place(u64 id, u32 size, u64 batch, u64 behind) {
        const u32 need = (size + 15) & ~15u;
        if (!need || need > capacity_ / 8) return none;
        for (;;) {
            if (kept.empty()) {
                if (head + need > capacity_) head = 0;
                break;
            }
            const u32 tail = kept.front().offset;
            if (head >= tail) {
                if (capacity_ - head >= need) break;
                if (tail > need) {
                    head = 0;
                    break;
                }
            } else if (tail - head > need) break;
            if (kept.front().last_batch + behind > batch) return none;
            if (const auto mapped = resident.find(kept.front().id); mapped != resident.end() && mapped->second == popped)
                resident.erase(mapped);
            kept.pop_front();
            ++popped;
        }
        const u32 offset = head;
        resident[id] = popped + kept.size();
        kept.push_back({id, offset, need, batch});
        head = offset + need;
        return offset;
    }

    void clear() {
        resident.clear();
        kept.clear();
        popped = 0;
        head = 0;
    }

    [[nodiscard]] u32 capacity() const { return capacity_; }
    [[nodiscard]] u32 head_offset() const { return head; }
    [[nodiscard]] bool holds(u64 id) const { return resident.count(id) != 0; }

private:
    struct entry {
        u64 id{};
        u32 offset{}, need{};
        u64 last_batch{};
    };
    [[nodiscard]] u32 written_after(u32 offset) const { return head >= offset ? head - offset : head + capacity_ - offset; }
    u32 capacity_;
    std::unordered_map<u64, u64> resident;
    std::deque<entry> kept;
    u64 popped{};
    u32 head{};
};
}
