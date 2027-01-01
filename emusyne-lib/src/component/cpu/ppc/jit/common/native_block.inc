u32 rounds_offset() {
    static const u32 offset = [] {
        native_block probe;
        return static_cast<u32>(reinterpret_cast<const u8 *>(&probe.rounds) - reinterpret_cast<const u8 *>(&probe));
    }();
    return offset;
}

u32 executions_offset() {
    static const u32 offset = [] {
        native_block probe;
        return static_cast<u32>(reinterpret_cast<const u8 *>(&probe.executions) - reinterpret_cast<const u8 *>(&probe));
    }();
    return offset;
}

native_block::~native_block() {
    if (!allocation) return;
    const size_t bytes = rounded(allocation_bytes);
    const std::lock_guard held(pool_lock);
    code_pool &p = pools[first];
    if (bytes / CLASS < CLASSES) p.free_by_class[bytes / CLASS].push_back(allocation);
    else p.free_large.push_back({bytes, allocation});
    ++freed_allocations;
}

void pool_counts(u64 &reused, u64 &freed) {
    const std::lock_guard held(pool_lock);
    reused = reused_allocations;
    freed = freed_allocations;
}
