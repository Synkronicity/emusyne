#pragma once
#include <cstddef>
#include <cstdint>

namespace whp {
class stage1_tables {
public:
    bool initialize(void *pool, size_t bytes, uint64_t physical_base);
    bool map(uint64_t va, uint64_t pa, size_t bytes, bool writable, bool executable, bool resident,
             bool large_backing = false);
    bool protect(uint64_t va, size_t bytes, bool readable, bool writable, bool resident);
    bool unmap(uint64_t va, size_t bytes, bool resident);
    bool translate(uint64_t va, uint64_t &pa, uint64_t &flags) const;
    uint64_t *leaf_entry(uint64_t va) const;
    uint64_t root_physical() const { return physical_; }
    size_t used_bytes() const { return used_ * 4096; }
    uint64_t large_leaf_installs() const { return large_installs_; }
    uint64_t large_leaf_splits() const { return large_splits_; }
    bool host_invalidation_pending() const { return host_invalidation_pending_; }
    void acknowledge_host_invalidation() { host_invalidation_pending_ = false; }
private:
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
