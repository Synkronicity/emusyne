#include "whp_stage1.h"
#include <algorithm>
#include <initializer_list>

namespace whp {
// Inside the VM held with interrupts off: a VP's timer interrupt arms guard pages (an edit here), and one landing
// while the same VP held the lock spun on it forever.
struct stage1_lock {
    stage1_tables &t;
    uint64_t flags{};
    bool in_vm{}, nested{}, kept{};
    explicit stage1_lock(stage1_tables &tables) : t(tables) {
        uint16_t cs;
        asm volatile("mov %%cs, %0" : "=r"(cs));
        in_vm = (cs & 3) == 0;
        if (in_vm) asm volatile("pushfq; popq %0; cli" : "=r"(flags)::"memory");
        uint64_t teb;
        asm volatile("mov %%gs:0x30, %0" : "=r"(teb));
        // (Inside this thread's own hold: the lock is its already.)
        nested = t.lock_.load(std::memory_order_relaxed) == teb && t.held_;
        if (nested) return;
        for (uint64_t free = 0; !t.lock_.compare_exchange_weak(free, teb, std::memory_order_acquire); free = 0)
            while (t.lock_.load(std::memory_order_relaxed)) {
                if (in_vm && t.while_waiting) t.while_waiting();
                __builtin_ia32_pause();
            }
        t.lock_owner_site.store(reinterpret_cast<uint64_t>(__builtin_return_address(0)), std::memory_order_relaxed);
    }
    // Goes on without its scope (hold): given back by one that adopts it.
    void keep() { kept = true; }
    struct adopt {};
    stage1_lock(stage1_tables &tables, uint64_t flags_then, adopt) : t(tables), flags(flags_then) {
        uint16_t cs;
        asm volatile("mov %%cs, %0" : "=r"(cs));
        in_vm = (cs & 3) == 0;
    }
    ~stage1_lock() {
        if (kept || nested) return; // (interrupts stay off till the hold ends)
        t.lock_.store(0, std::memory_order_release);
        if (in_vm && (flags & 0x200)) asm volatile("sti" ::: "memory");
        if (in_vm && t.after_release) t.after_release();
    }
};
namespace {
constexpr uint64_t address_mask = 0x000ffffffffff000ull;
constexpr uint64_t nx = 1ull << 63;
constexpr uint64_t accessed_dirty = (1ull << 5) | (1ull << 6);
constexpr uint64_t large_page = 1ull << 7, large_bytes = 1ull << 21;

class tlb_updates {
    bool resident_, full_, changed_{};
    uint64_t steps_{};
    bool &host_pending_;
    std::atomic<uint64_t> &generation_;
    void (*remote_invalidate_)(uint64_t, uint64_t);
    uint64_t *held_steps_; // where a hold adds them up (null: none under way)
public:
    tlb_updates(size_t bytes, bool resident, bool &host_pending, std::atomic<uint64_t> &generation,
                void (*remote_invalidate)(uint64_t, uint64_t), uint64_t *held_steps)
        : resident_(resident), full_(bytes > 16 * 4096), host_pending_(host_pending), generation_(generation),
          remote_invalidate_(remote_invalidate), held_steps_(held_steps) {}
    void replace(uint64_t &entry, uint64_t value, uint64_t va) {
        const uint64_t old = entry;
        const bool was_present = (old & 1) != 0;
        entry = value;
        // Non-present translations are not cached on x86.
        if (!was_present) return;
        // A right taken away or the page moved: other VPs' cached translations must go before the edit returns, and
        // each VP flushes as it next enters (the generation). A right added needs neither (a stale entry's fault is
        // spurious and invalidates it); nor does an edit made with no remote invalidation (a VP's own guard page,
        // whose VP the caller flushes).
        if (remote_invalidate_ && (!(value & 1) || ((old & 2) && !(value & 2)) || (!(old & nx) && (value & nx)) ||
                                   ((old ^ value) & (address_mask | large_page)))) {
            ++steps_;
            generation_.fetch_add(1, std::memory_order_acq_rel);
        }
        if (!resident_) { host_pending_ = true; return; }
        if (full_) changed_ = true;
        else asm volatile("invlpg (%0)" : : "r"(va) : "memory");
    }

    ~tlb_updates() {
        if (changed_) {
            uint64_t root;
            asm volatile("mov %%cr3, %0\n\tmov %0, %%cr3" : "=&r"(root) : : "memory");
        }
        if (steps_ && held_steps_) *held_steps_ += steps_;
        else if (steps_ && remote_invalidate_) remote_invalidate_(generation_.load(std::memory_order_acquire), steps_);
    }
};
}

bool stage1_tables::valid_range(uint64_t va, size_t bytes) {
    return bytes && !((va | bytes) & 4095) && va < (1ull << 47) && bytes <= (1ull << 47) - va;
}

bool stage1_tables::initialize(void *pool, size_t bytes, uint64_t physical_base) {
    if (!pool || !bytes || ((reinterpret_cast<uintptr_t>(pool) | bytes | physical_base) & 4095) ||
        physical_base >= (1ull << 48) || bytes > (1ull << 48) - physical_base) return false;
    pool_ = static_cast<uint64_t *>(pool);
    physical_ = physical_base;
    capacity_ = bytes / 4096;
    used_ = 0;
    large_installs_ = large_splits_ = 0;
    host_invalidation_pending_ = false;
    return allocate() != nullptr;
}

uint64_t *stage1_tables::allocate() {
    if (used_ == capacity_) return nullptr;
    auto *p = pool_ + 512 * used_++;
    for (size_t i = 0; i != 512; ++i) static_cast<volatile uint64_t *>(p)[i] = 0;
    return p;
}

uint64_t *stage1_tables::table(uint64_t descriptor) const {
    const uint64_t pa = descriptor & address_mask;
    if (pa < physical_ || pa - physical_ >= used_bytes()) return nullptr;
    return pool_ + (pa - physical_) / 8;
}

uint64_t *stage1_tables::directory_entry(uint64_t va, bool create, uint64_t &range_end) {
    auto *p = pool_;
    for (unsigned shift : {39u, 30u}) {
        range_end = (va | ((1ull << shift) - 1)) + 1;
        auto &entry = p[(va >> shift) & 511];
        if (!(entry & 1)) {
            if (!create) return nullptr;
            auto *child = allocate();
            if (!child) return nullptr;
            entry = physical_ + uint64_t(child - pool_) * 8 + 3;
        }
        if (entry & large_page) return nullptr;
        p = table(entry);
        if (!p) return nullptr;
    }
    range_end = (va | (large_bytes - 1)) + 1;
    return &p[(va >> 21) & 511];
}

uint64_t *stage1_tables::leaf_table(uint64_t &entry, bool create, bool &allocation_failed) {
    if (entry & large_page) {
        auto *child = allocate();
        if (!child) { allocation_failed = true; return nullptr; }
        const uint64_t base = entry & address_mask & ~(large_bytes - 1);
        const uint64_t attrs = entry & ~address_mask & ~large_page;
        for (uint64_t i = 0; i < 512; ++i) child[i] = (base + i * 4096) | attrs;
        // x86's ordered stores need no ARM break-before-make.
        __atomic_store_n(&entry, physical_ + uint64_t(child - pool_) * 8 + 3, __ATOMIC_RELEASE);
        ++large_splits_;
        return child;
    }
    if (!(entry & 1)) {
        if (!create) return nullptr;
        auto *child = allocate();
        if (!child) { allocation_failed = true; return nullptr; }
        entry = physical_ + uint64_t(child - pool_) * 8 + 3;
        return child;
    }
    return table(entry);
}

bool stage1_tables::map(uint64_t va, uint64_t pa, size_t bytes, bool writable, bool executable,
                       bool resident, bool large_backing) {
    if (!valid_range(va, bytes) || (pa & 4095) || pa >= (1ull << 48) || bytes > (1ull << 48) - pa) return false;
    const stage1_lock held(*this);
    tlb_updates updates(bytes, resident, host_invalidation_pending_, generation_, remote_invalidate, held_ ? &held_steps_ : nullptr);
    for (uint64_t address = va; address < va + bytes;) {
        uint64_t range_end;
        auto *directory = directory_entry(address, true, range_end);
        if (!directory) return false;
        range_end = std::min(range_end, va + bytes);
        const uint64_t physical = pa + address - va;
        const uint64_t attrs = 1 | (writable ? 2 : 0) | (executable ? 0 : nx);
        const uint64_t old_physical = (*directory & address_mask & ~(large_bytes - 1)) +
                                      (address & (large_bytes - 1));
        const uint64_t old_attrs = *directory & ~address_mask & ~accessed_dirty & ~large_page;
        if ((*directory & large_page) && old_physical == physical && old_attrs == attrs) {
            address = range_end;
            continue;
        }
        if (large_backing && !((address | physical) & (large_bytes - 1)) &&
            range_end - address == large_bytes && (!*directory || (*directory & large_page))) {
            updates.replace(*directory, physical | attrs | large_page, address);
            ++large_installs_;
            address = range_end;
            continue;
        }
        bool allocation_failed = false;
        auto *leaves = leaf_table(*directory, true, allocation_failed);
        if (!leaves) return false;
        for (; address < range_end; address += 4096) {
            auto &entry = leaves[(address >> 12) & 511];
            const uint64_t value = (pa + address - va) | 1 | (writable ? 2 : 0) | (executable ? 0 : nx);
            // Hardware A/D bits do not change a binding or its permissions.
            if ((entry & ~accessed_dirty) == value) continue;
            updates.replace(entry, value, address);
        }
    }
    return true;
}

bool stage1_tables::protect(uint64_t va, size_t bytes, bool readable, bool writable, bool resident, bool remote) {
    if (!valid_range(va, bytes) || (writable && !readable)) return false;
    const stage1_lock held(*this);
    tlb_updates updates(bytes, resident, host_invalidation_pending_, generation_, remote ? remote_invalidate : nullptr, held_ ? &held_steps_ : nullptr);
    for (uint64_t address = va; address < va + bytes;) {
        uint64_t range_end;
        auto *directory = directory_entry(address, false, range_end);
        range_end = std::min(range_end, va + bytes);
        if (!directory) { address = range_end; continue; }
        if (*directory & large_page) {
            const uint64_t value = (*directory & ~3ull) | (readable ? 1 : 0) | (writable ? 2 : 0);
            if (value == *directory) { address = range_end; continue; }
            if (!(address & (large_bytes - 1)) && range_end - address == large_bytes) {
                updates.replace(*directory, value, address);
                address = range_end;
                continue;
            }
        }
        bool allocation_failed = false;
        auto *leaves = leaf_table(*directory, false, allocation_failed);
        if (allocation_failed) return false;
        if (!leaves) { address = range_end; continue; }
        for (; address < range_end; address += 4096) {
            auto &entry = leaves[(address >> 12) & 511];
            if (!entry) continue;
            const uint64_t value = (entry & ~3ull) | (readable ? 1 : 0) | (writable ? 2 : 0);
            if (entry == value) continue;
            updates.replace(entry, value, address);
        }
    }
    return true;
}

bool stage1_tables::unmap(uint64_t va, size_t bytes, bool resident) {
    if (!valid_range(va, bytes)) return false;
    const stage1_lock held(*this);
    tlb_updates updates(bytes, resident, host_invalidation_pending_, generation_, remote_invalidate, held_ ? &held_steps_ : nullptr);
    for (uint64_t address = va; address < va + bytes;) {
        uint64_t range_end;
        auto *directory = directory_entry(address, false, range_end);
        range_end = std::min(range_end, va + bytes);
        if (!directory) { address = range_end; continue; }
        if ((*directory & large_page) && !(address & (large_bytes - 1)) && range_end - address == large_bytes) {
            updates.replace(*directory, 0, address);
            address = range_end;
            continue;
        }
        bool allocation_failed = false;
        auto *leaves = leaf_table(*directory, false, allocation_failed);
        if (allocation_failed) return false;
        if (!leaves) { address = range_end; continue; }
        for (; address < range_end; address += 4096) {
            auto &entry = leaves[(address >> 12) & 511];
            if (!entry) continue;
            updates.replace(entry, 0, address);
        }
    }
    return true;
}

void stage1_tables::hold(bool on) {
    if (on) {
        stage1_lock held(*this);
        if (held.nested) return; // (one inside another ends with the first hold(false))
        held_ = true, held_steps_ = 0, held_flags_ = held.flags;
        held.keep();
        return;
    }
    uint64_t teb;
    asm volatile("mov %%gs:0x30, %0" : "=r"(teb));
    if (lock_.load(std::memory_order_relaxed) != teb || !held_) return;
    const stage1_lock held(*this, held_flags_, stage1_lock::adopt{});
    held_ = false;
    if (const uint64_t steps = held_steps_; steps && remote_invalidate) remote_invalidate(generation_.load(std::memory_order_acquire), steps);
}

bool stage1_tables::translate(uint64_t va, uint64_t &pa, uint64_t &flags) const {
    if (va >= (1ull << 47)) return false;
    const uint64_t *p = pool_;
    for (unsigned shift : {39u, 30u, 21u}) {
        const auto entry = p[(va >> shift) & 511];
        if (!(entry & 1)) return false;
        if (entry & large_page) {
            if (shift != 21) return false;
            pa = (entry & address_mask & ~(large_bytes - 1)) | (va & (large_bytes - 1));
            flags = entry & ~address_mask;
            return true;
        }
        p = table(entry);
        if (!p) return false;
    }
    const auto entry = p[(va >> 12) & 511];
    if (!(entry & 1)) return false;
    pa = (entry & address_mask) | (va & 4095);
    flags = entry & ~address_mask;
    return true;
}

uint64_t *stage1_tables::leaf_entry(uint64_t va) const {
    if (va >= (1ull << 47)) return nullptr;
    uint64_t *p = pool_;
    for (unsigned shift : {39u, 30u, 21u}) {
        const auto entry = p[(va >> shift) & 511];
        if (!(entry & 1) || (entry & large_page)) return nullptr;
        p = table(entry);
        if (!p) return nullptr;
    }
    return &p[(va >> 12) & 511];
}
}

