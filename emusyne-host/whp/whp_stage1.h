#pragma once
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace whp {
class stage1_tables {
public:
    bool initialize(void *pool, size_t bytes, uint64_t physical_base);
    bool map(uint64_t va, uint64_t pa, size_t bytes, bool writable, bool executable, bool resident,
             bool large_backing = false);
    // remote false: no other VP holds a translation of it (a VP's own guard page), so none is stopped.
    bool protect(uint64_t va, size_t bytes, bool readable, bool writable, bool resident, bool remote = true);
    bool unmap(uint64_t va, size_t bytes, bool resident);
    // Edits between hold(true) and hold(false), by one thread, reach the other VPs together, before the second returns. The
    // tables' lock is held between them (this thread's own edits, a fault's among them, go on under it), interrupts off
    // inside the VM: briefly.
    void hold(bool on);
    bool translate(uint64_t va, uint64_t &pa, uint64_t &flags) const;
    uint64_t *leaf_entry(uint64_t va) const;
    uint64_t root_physical() const { return physical_; }
    size_t used_bytes() const { return used_ * 4096; }
    uint64_t large_leaf_installs() const { return large_installs_; }
    uint64_t large_leaf_splits() const { return large_splits_; }
    bool host_invalidation_pending() const { return host_invalidation_pending_; }
    void acknowledge_host_invalidation() { host_invalidation_pending_ = false; }
    // Bumped by every change to a present entry, whoever made it: a VP whose TLB was filled at an older
    // generation reloads CR3 before it runs again (the VP that made a resident edit invalidated its own).
    uint64_t generation() const { return generation_.load(std::memory_order_acquire); }
    const std::atomic<uint64_t> *generation_at() const { return &generation_; }
    // Other VPs' TLBs after an edit that took a right away or moved a page (x86 has no broadcast invalidation): called
    // with the edit's generation and the VPs it concerns (`users`, a bit each), under the tables' lock, before the edit
    // returns. A right added needs nothing: a stale entry's fault is spurious, and the fault invalidates it.
    void (*remote_invalidate)(uint64_t generation, uint32_t vps){};
    // Which VPs may hold translations of a range (null: every one).
    uint32_t (*users)(uint64_t va, size_t bytes){};
    // Called over and over inside the VM while the lock is another's: its holder may wait for this VP to flush, whose
    // interrupts are off here.
    void (*while_waiting)(){};
    // Called inside the VM after the lock's release (a kick deferred while this thread's VM side held it).
    void (*after_release)(){};
private:
    // Edits from several VPs, and from the host while a VP runs: one at a time (a spin: no OS call in the VM).
    // The holder's TEB (0 free), taken in one compare-and-swap: a VP stopped just after taking it still shows as its
    // holder (its host side must not take it then).
    std::atomic<uint64_t> lock_{0};
public:
    uint64_t lock_owner() const { return lock_.load(std::memory_order_acquire); }
    // Where the holder took the lock (a stall's diagnosis).
    std::atomic<uint64_t> lock_owner_site{0};
private:
    std::atomic<uint64_t> generation_{0};
    friend struct stage1_lock;
    // hold's (the lock's holder's): under way, the VPs its edits concern so far, the interrupt flag as it found it.
    bool held_{};
    uint32_t held_vps_{};
    uint64_t held_flags_{};
    friend class tlb_updates;
    uint64_t *pool_{};
    uint64_t physical_{};
    size_t capacity_{}, used_{};
    uint64_t large_installs_{}, large_splits_{};
    bool host_invalidation_pending_{};
    uint64_t *allocate();
    uint64_t *table(uint64_t descriptor) const;
    uint64_t *directory_entry(uint64_t va, bool create, uint64_t &range_end);
    uint64_t *leaf_table(uint64_t &entry, bool create, bool &allocation_failed);
    static bool valid_range(uint64_t va, size_t bytes);
};
}
