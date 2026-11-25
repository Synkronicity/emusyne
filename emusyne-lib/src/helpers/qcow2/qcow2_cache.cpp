#include <algorithm>

#include "qcow2_cache.h"

namespace qcow2 {

void slice_cache::setup(u64 budget_bytes, u32 slice_bytes) {
    bytes_per_slice = slice_bytes;
    const u64 count = std::max<u64>(1, std::min<u64>(budget_bytes / slice_bytes, 1u << 20));
    slots.assign(count, SLOT{});
    data.assign(count * slice_bytes, 0);
    where.clear();
    where.reserve(count);
    clear();
}

void slice_cache::clear() {
    where.clear();
    free_slots.clear();
    for (u32 n = static_cast<u32>(slots.size()); n--;) {
        slots[n] = SLOT{};
        free_slots.push_back(n);
    }
    head = tail = none;
    dirty_slots = 0;
}

void slice_cache::unlink(u32 slot) {
    SLOT &s = slots[slot];
    if (s.prev != none) slots[s.prev].next = s.next;
    else head = s.next;
    if (s.next != none) slots[s.next].prev = s.prev;
    else tail = s.prev;
    s.prev = s.next = none;
}

void slice_cache::push_front(u32 slot) {
    SLOT &s = slots[slot];
    s.prev = none;
    s.next = head;
    if (head != none) slots[head].prev = slot;
    head = slot;
    if (tail == none) tail = slot;
}

u8 *slice_cache::find(u64 at) {
    const auto found = where.find(at);
    if (found == where.end()) {
        ++misses;
        return nullptr;
    }
    ++hits;
    const u32 slot = found->second;
    if (slot != head) {
        unlink(slot);
        push_front(slot);
    }
    return data.data() + u64{slot} * bytes_per_slice;
}

bool slice_cache::victim_dirty() const {
    return free_slots.empty() && dirty_slots == slots.size();
}

u8 *slice_cache::insert(u64 at) {
    drop(at);
    u32 slot;
    if (!free_slots.empty()) {
        slot = free_slots.back();
        free_slots.pop_back();
    } else {
        slot = tail;
        while (slots[slot].dirty) slot = slots[slot].prev;
        unlink(slot);
        where.erase(slots[slot].at);
    }
    slots[slot] = SLOT{};
    slots[slot].at = at;
    where.emplace(at, slot);
    push_front(slot);
    return data.data() + u64{slot} * bytes_per_slice;
}

void slice_cache::mark_dirty(u64 at, slice_kinds kind) {
    const auto found = where.find(at);
    if (found == where.end()) return;
    SLOT &s = slots[found->second];
    if (!s.dirty) ++dirty_slots;
    s.dirty = true;
    s.kind = kind;
    s.stamp = ++clock;
}

std::vector<std::pair<u64, const u8 *>> slice_cache::dirty(slice_kinds kind) const {
    std::vector<std::pair<u64, const u8 *>> out;
    for (u32 n = 0; n < slots.size(); ++n) {
        if (slots[n].dirty && slots[n].kind == kind) {
            out.emplace_back(slots[n].at, data.data() + u64{n} * bytes_per_slice);
        }
    }
    std::sort(out.begin(), out.end());
    return out;
}

void slice_cache::mark_clean(slice_kinds kind) {
    for (SLOT &s : slots) {
        if (s.dirty && s.kind == kind) {
            s.dirty = false;
            --dirty_slots;
        }
    }
}

void slice_cache::mark_clean(slice_kinds kind, u64 stamp) {
    for (SLOT &s : slots) {
        if (s.dirty && s.kind == kind && s.stamp <= stamp) {
            s.dirty = false;
            --dirty_slots;
        }
    }
}

void slice_cache::drop(u64 at) {
    const auto found = where.find(at);
    if (found == where.end()) return;
    const u32 slot = found->second;
    where.erase(found);
    unlink(slot);
    if (slots[slot].dirty) --dirty_slots;
    slots[slot] = SLOT{};
    free_slots.push_back(slot);
}

void slice_cache::drop_range(u64 at, u64 bytes) {
    for (u64 offset = at - at % bytes_per_slice; offset < at + bytes; offset += bytes_per_slice) drop(offset);
}

} // namespace qcow2
