#pragma once
#include <unordered_map>
#include <utility>
#include <vector>

#include "helpers/int.h"

namespace qcow2 {

enum slice_kinds : u8 {
    SLICE_refcount, // refcount blocks
    SLICE_table, // L2 tables
};

struct slice_cache {
    void setup(u64 budget_bytes, u32 slice_bytes);
    [[nodiscard]] u32 slice_bytes() const { return bytes_per_slice; }
    [[nodiscard]] u8 *find(u64 at);
    [[nodiscard]] bool victim_dirty() const;
    [[nodiscard]] u8 *insert(u64 at);
    void mark_dirty(u64 at, slice_kinds kind);
    [[nodiscard]] std::vector<std::pair<u64, const u8 *>> dirty(slice_kinds kind) const;
    void mark_clean(slice_kinds kind);
    void mark_clean(slice_kinds kind, u64 stamp);
    [[nodiscard]] u64 newest_stamp() const { return clock; }
    [[nodiscard]] u64 dirty_count() const { return dirty_slots; }
    void drop_range(u64 at, u64 bytes);
    void drop(u64 at);
    void clear();
    [[nodiscard]] u64 memory_bytes() const { return data.size(); }
    u64 hits{};
    u64 misses{};

private:
    static constexpr u32 none = ~0u;
    struct SLOT {
        u64 at{};
        u32 prev{none};
        u32 next{none};
        bool dirty{};
        slice_kinds kind{};
        u64 stamp{};
    };
    void unlink(u32 slot);
    void push_front(u32 slot);
    u32 bytes_per_slice{};
    std::vector<SLOT> slots;
    std::vector<u8> data;
    std::vector<u32> free_slots;
    std::unordered_map<u64, u32> where;
    u32 head{none};
    u32 tail{none};
    u64 dirty_slots{};
    u64 clock{};
};

} // namespace qcow2
