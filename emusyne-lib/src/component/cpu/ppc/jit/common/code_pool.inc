// ---- The code pool: chunks from the host's code allocator, bump-allocated, and freed blocks'
// memory reused by size class (64-byte classes up to 16 KB; larger ones only by exact size) ----
std::mutex pool_lock;
constexpr size_t CHUNK = 4u << 20, CLASS = 64, CLASSES = 256;
struct code_pool {
    std::vector<u8 *> free_by_class[CLASSES];
    std::vector<std::pair<size_t, u8 *>> free_large;
    u8 *chunk{}, *chunk_end{};
} pools[2];
u64 reused_allocations{}, freed_allocations{};

size_t rounded(size_t bytes) { return (bytes + CLASS - 1) & ~(CLASS - 1); }

u8 *code_alloc(size_t bytes, MIR_code_alloc *alloc, bool first = false) {
    // (First compiles in chunks of their own: most run a few times, and among the traces they spread those over more pages.)
    auto &[free_by_class, free_large, chunk, chunk_end] = pools[first];
    bytes = rounded(bytes);
    if (bytes / CLASS < CLASSES) {
        auto &list = free_by_class[bytes / CLASS];
        if (!list.empty()) {
            u8 *at = list.back();
            list.pop_back();
            ++reused_allocations;
            return at;
        }
    } else {
        for (size_t i = 0; i < free_large.size(); ++i)
            if (free_large[i].first == bytes) {
                u8 *at = free_large[i].second;
                free_large.erase(free_large.begin() + static_cast<long>(i));
                ++reused_allocations;
                return at;
            }
    }
    if (!chunk || static_cast<size_t>(chunk_end - chunk) < bytes) {
        void *p = alloc->mem_map(CHUNK, alloc->user_data);
        if (!p || p == reinterpret_cast<void *>(-1)) return nullptr;
        chunk = static_cast<u8 *>(p);
        chunk_end = chunk + CHUNK;
    }
    u8 *at = chunk;
    chunk += bytes;
    return at;
}
