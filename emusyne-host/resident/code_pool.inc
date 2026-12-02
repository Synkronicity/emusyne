// An x86-64 resident host's code pool: 4 KiB pages, one bit each, claimed first fit from where the
// last claim ended, under a spin lock. A fragment: included inside the host's code_memory
// namespace (unnamed), after pool_tag, the host's contains() and its _mm_pause.
constexpr size_t maximum_capacity = 4ull << 30, granule = 4096;
std::array<uint64_t, maximum_capacity / granule / 64> used{};
std::atomic_flag lock = ATOMIC_FLAG_INIT;
uintptr_t base{};
size_t capacity{}, live{}, search_page{};
uint64_t vm{};
struct guard {
    guard() { while (lock.test_and_set(std::memory_order_acquire)) _mm_pause(); }
    ~guard() { lock.clear(std::memory_order_release); }
};
bool occupied(size_t page) { return (used[page / 64] >> (page % 64)) & 1; }

void mark(size_t page, bool value) {
    if (value) used[page / 64] |= uint64_t{1} << (page % 64);
    else used[page / 64] &= ~(uint64_t{1} << (page % 64));
}

void *claim(size_t bytes) {
    guard held;
    if (!base || !bytes || bytes > capacity || bytes % granule) {
        std::fprintf(stderr, "%s invalid allocation bytes=%zu live=%zu capacity=%zu\n", pool_tag, bytes, live, capacity);
        return nullptr;
    }
    const size_t needed = bytes / granule, total = capacity / granule;
    const size_t start = search_page;
    for (unsigned scan = 0; scan < (start ? 2u : 1u); ++scan) {
        size_t run = 0;
        for (size_t p = scan ? 0 : start; p < total; ++p) {
            run = occupied(p) ? 0 : run + 1;
            if (run != needed) continue;
            const size_t first = p + 1 - needed;
            for (size_t n = first; n <= p; ++n) mark(n, true);
            search_page = p + 1;
            live += bytes;
            return reinterpret_cast<void *>(base + first * granule);
        }
    }
    std::fprintf(stderr, "%s exhausted allocation bytes=%zu live=%zu capacity=%zu\n", pool_tag, bytes, live, capacity);
    return nullptr;
}

int unmap(void *pointer, size_t bytes, void *) {
    guard held;
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    if (!contains(address, bytes) || (((address - base) | bytes) & (granule - 1))) return -1;
    const size_t first = (address - base) / granule, count = bytes / granule;
    for (size_t n = first; n < first + count; ++n) if (!occupied(n)) return -1;
    for (size_t n = first; n < first + count; ++n) mark(n, false);
    live -= bytes;
    if (first < search_page) search_page = first;
    return 0;
}
