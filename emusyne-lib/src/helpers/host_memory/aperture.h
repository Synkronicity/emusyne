#pragma once

static constexpr u64 HOST_DISPATCH_APERTURE_BYTES = (u64{1} << LINEAR_BITS) << SLOT_SHIFT;

static constexpr u32 HOST_DISPATCH_BANKS = HOST_DISPATCH_JIT_BANKS + 1;
static constexpr u32 HOST_DISPATCH_BACKING_BANKS = HOST_DISPATCH_JIT_BANKS;
static constexpr u32 HOST_DISPATCH_FALLBACK_PAGES = 1;
static constexpr u64 HOST_DISPATCH_TOTAL_BYTES =
    HOST_DISPATCH_APERTURE_BYTES * HOST_DISPATCH_BACKING_BANKS;
static constexpr size_t HOST_DISPATCH_GUEST_PAGE_BYTES = size_t{4096} << SLOT_SHIFT;
// A slot per 1 << (3 - SLOT_SHIFT) bytes of guest code: every byte for x86 (SLOT_SHIFT 3), every
// 4-byte instruction for a fixed-width set (1). Publications keep the byte offset in the page; the
// slot is that offset scaled.
static_assert(SLOT_SHIFT <= 3, "an 8-byte slot covers at least one byte of guest code");
static constexpr u32 HOST_DISPATCH_SLOTS_PER_PAGE = HOST_DISPATCH_GUEST_PAGE_BYTES / sizeof(void *);
static constexpr u32 dispatch_slot(u32 offset) { return offset >> (3 - SLOT_SHIFT); }

struct window_context;
struct dispatch_suffix_dependency;

struct dispatch_publication {
    publication_offset offset{};
    u32 end{};
    void *entry{};
    void *validation{};
    u32 *owner_version{};
    u8 *owner_rearm{};
    std::shared_ptr<validation_state> proof;
    std::shared_ptr<dispatch_suffix_dependency> suffix;
    bool requires_validation() const {
        return proof->primary_invalid || proof->suffix_invalid;
    }
};
struct dispatch_parked_page {
    u32 generation{}, binding{};
    std::vector<u32> pending;
    std::vector<dispatch_publication> records;
};
struct dispatch_state {
    bool enabled{};
    size_t fallback_bytes{};
    u64 file_offset{}, bytes{}, fallback_file_offset{};
    u8 *physical{}, *fallback_page{};
    u8 *slow_aperture{};
    void *fallback[HOST_DISPATCH_BANKS]{};
#if defined(_WIN32)
    std::vector<u8> chunk_committed;
    bool commit_reported{};
#endif
    u32 generation{1};
    std::vector<u32> page_generation;
    std::vector<u32> linear_binding;
    std::vector<u8> live_banks;
    std::vector<u32> alias_live_pages;
    std::unordered_map<u32, std::vector<dispatch_suffix_dependency *>> suffix_physical;
    std::unordered_map<u32, std::vector<dispatch_suffix_dependency *>> suffix_linear;
    std::unordered_map<u32, std::vector<dispatch_publication>> published_slots;
    std::unordered_map<u32, dispatch_parked_page> parked;
    std::vector<u8> code_write_quarantine;
};
static dispatch_state g_dispatch;
static inline void *load_dispatch_fallback(u8 bank) {
    return __atomic_load_n(&g_dispatch.fallback[bank], __ATOMIC_ACQUIRE);
}

static inline void store_dispatch_fallback(u8 bank, void *value) {
    __atomic_store_n(&g_dispatch.fallback[bank], value, __ATOMIC_RELEASE);
}

struct dispatch_suffix_dependency {
    u32 physical{}, linear{}, begin{}, end{};
    window_context *context{};
    void **slot{};
    void *validation{};
    size_t physical_pos{}, linear_pos{};
    bool physical_registered{}, linear_registered{};
    validation_state *proof{};
    std::unique_ptr<dispatch_suffix_dependency> next;

    void register_indices() {
        auto &p = g_dispatch.suffix_physical[physical];
        physical_pos = p.size();
        p.push_back(this);
        physical_registered = true;
        auto &l = g_dispatch.suffix_linear[linear];
        linear_pos = l.size();
        l.push_back(this);
        linear_registered = true;
    }

    ~dispatch_suffix_dependency() {
        const auto remove = [this](auto &index, u32 key, size_t pos, bool physical_index) {
            auto found = index.find(key);
            assert(found != index.end());
            auto &v = found->second;
            assert(pos < v.size() && v[pos] == this);
            v[pos] = v.back();
            if (physical_index) v[pos]->physical_pos = pos;
            else v[pos]->linear_pos = pos;
            v.pop_back();
            if (v.empty()) index.erase(found);
        };
        if (physical_registered) remove(g_dispatch.suffix_physical, physical, physical_pos, true);
        if (linear_registered) remove(g_dispatch.suffix_linear, linear, linear_pos, false);
    }

    void invalidate() {
        proof->suffix_invalid = 1;
        __atomic_store_n(slot, validation, __ATOMIC_RELEASE);
    }
};
