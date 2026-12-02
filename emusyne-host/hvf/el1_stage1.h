#pragma once
#include <cstddef>
#include <cstdint>

namespace el1 {

class stage1_tables {
public:
    bool initialize(uint64_t *root, void *pool, size_t pool_bytes, unsigned va_bits = 39);
    bool prepare_identity(uint64_t address, size_t bytes);
    bool map(uint64_t address, uint64_t ipa, size_t bytes, bool writable, bool resident);
    bool protect(uint64_t address, size_t bytes, bool readable, bool writable, bool resident);
    bool unmap(uint64_t address, size_t bytes, bool resident);
    size_t used_bytes() const { return used_ * 4096; }
    bool translate(uint64_t address, uint64_t &ipa, uint64_t &descriptor) const;
    // The page gets its own last-level entry now (any block over it split), so a later change to
    // it is one entry's.
    bool prepare_leaf(uint64_t address, bool resident) { return leaf(address, true, resident) != nullptr; }
    // Several vCPUs share these tables: invalidate in every one (the inner-shareable forms).
    static inline bool broadcast{};
private:
    uint64_t va_limit_{1ull << 39};
    bool valid_range(uint64_t address, size_t bytes) const;
    uint64_t *root_{};
    uint64_t *pool_{};
    size_t capacity_{}, used_{};
    uint64_t *allocate();
    uint64_t *level1(uint64_t address, bool create, bool resident);
    uint64_t *child(uint64_t *entry, uint64_t address, unsigned shift, bool create,
                    bool resident);
    uint64_t *leaf(uint64_t address, bool create, bool resident);
    static void replace(uint64_t *entry, uint64_t value, uint64_t address,
                        bool large, bool resident);
    static void sync(uint64_t address, bool large, bool resident);
    static void sync_range(uint64_t address, size_t bytes, bool resident);
};

} // namespace el1
