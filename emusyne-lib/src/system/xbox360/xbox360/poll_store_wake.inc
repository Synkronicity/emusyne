u64 core::poll_word(u32 t) const {
    const u8 *p = ram + poll_physical[t];
    u64 v = 0;
    for (u32 k = 0; k < poll_bytes[t]; ++k) v = v << 8 | __atomic_load_n(p + k, __ATOMIC_ACQUIRE);
    return v;
}

// A word another thread polls had a store-conditional: its parked threads wake (the address as the
// reservation holds it; the word's doubleword).
void core::poll_store_wake(u64 ea) {
    const u64 key = ea & ~7ull;
    u32 at = ~0u; // the doubleword in RAM, found where a waiting loop's filter passes it
    for (u32 m = poll_parked.load(std::memory_order_acquire); m; m &= m - 1) {
        const u32 t = static_cast<u32>(std::countr_zero(m));
        if (t < THREADS && ((wait_parked.load(std::memory_order_acquire) >> t) & 1)) {
            // A waiting loop's (wait_begin). Its words by their places in their pages first (the reservation's address is not
            // the physical one), then, for the few that pass, by where they are in RAM.
            if (!(wait_lines[t].load(std::memory_order_acquire) & wait_loop::line_bit(ea))) continue;
            if (at == ~0u) {
                const translation tr = tls_cpu ? translate(ea, access::read) : translation{translation::kind::fault};
                at = tr.what == translation::kind::ram ? static_cast<u32>(tr.physical >> 3) : ~0u - 1;
            }
            const u32 count = std::min<u32>(wait_key_count[t].load(std::memory_order_relaxed), wait_loop::MOST_WORDS);
            for (u32 n = 0; n < count; ++n)
                if (wait_keys[t][n].load(std::memory_order_relaxed) == at) {
                    wait_touched.fetch_or(1u << t, std::memory_order_seq_cst);
                    free_wake(t);
                    break;
                }
            continue;
        }
        if (t < THREADS && poll_watch[t].load(std::memory_order_acquire) == key) {
            poll_store_wakes.fetch_add(1, std::memory_order_relaxed);
            free_wake(t);
        }
    }
}
