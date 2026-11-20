#pragma once

#include "helpers/int.h"
#include <set>

struct breakpoints_t {
    static constexpr u32 NBITS = 8192, MASK = NBITS - 1;
    u64 bitmap[NBITS / 64]{};
    std::set<u32> exact{};
    breakpoints_t **slot{};
    u32 skip_pc{};
    bool skip_requested{}, step_requested{};

    bool maybe(u32 pc) const { u32 i = (pc >> 1) & MASK; return (bitmap[i >> 6] >> (i & 63)) & 1; }

    bool hit(u32 pc) {
        if (skip_requested && pc == skip_pc) { skip_requested = false; return false; }
        return maybe(pc) && exact.count(pc) != 0;
    }
    bool step_fire() {
        if (!step_requested) return false;
        step_requested = false;
        return true;
    }

    void bind(breakpoints_t **owner) { slot = owner; refresh(); }
    void refresh() { if (slot) *slot = (exact.empty() && !step_requested) ? nullptr : this; }

    void add(u32 pc) { exact.insert(pc); set_bit(pc); refresh(); }
    void remove(u32 pc) { exact.erase(pc); rebuild(); refresh(); }
    void request_step() { step_requested = true; refresh(); }
    void request_skip(u32 pc) { skip_pc = pc; skip_requested = true; refresh(); }

private:
    void set_bit(u32 pc) { u32 i = (pc >> 1) & MASK; bitmap[i >> 6] |= (1ull << (i & 63)); }
    void rebuild() { for (auto &w : bitmap) w = 0; for (u32 pc : exact) set_bit(pc); }
};
