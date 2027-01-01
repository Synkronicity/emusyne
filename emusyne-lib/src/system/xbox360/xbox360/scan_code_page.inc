void core::scan_code_page(u32 page) {
    const u64 base = u64{page} << 12;
    if (!ram || base + 0x1000 > RAM_SIZE) return;
    if (!title_fixes.empty()) apply_title_fixes(page);
    if (static const char *off = test_env("XBOX360_BARRIERS"); core_mode && !(off && *off == '0'))
        for (u64 at = base; at < base + 0x1000; at += 4) {
            u32 loop = 0;
            if ((ram[at] & 0xfc) != 0xf8 || !spin_barrier_clear_at(ram, at, RAM_SIZE, loop)) continue;
            const auto word = [&](u64 a) { return u32{ram[a]} << 24 | u32{ram[a + 1]} << 16 | u32{ram[a + 2]} << 8 | ram[a + 3]; };
            const spin_barrier found{word(at), word(at - 20), word(at - 16), loop};
            const std::lock_guard held(barrier_lock);
            u32 n = 0;
            const u32 count = barrier_count.load(std::memory_order_relaxed);
            while (n < count && std::memcmp(&barriers[n], &found, sizeof found)) ++n;
            if (n == barriers.size()) continue;
            if (n == count) barriers[n] = found, barrier_count.store(count + 1, std::memory_order_release);
            const u32 w = PPC::HOST_CALL | (BARRIER_CALL_BASE + n);
            for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(w >> (24 - 8 * i));
            std::fprintf(stderr, "[xbox360] a spin barrier at physical %08llx lets a core's other thread out as it is cleared (XBOX360_BARRIERS)\n",
                         static_cast<unsigned long long>(at));
            report_unmodelled("xbox360 threads", "a core's two threads take turns on one host thread: a spin barrier's clearing store has the other "
                                                 "thread read its 0 at once (found by pattern, spin_barrier_clear_at)");
        }
    if (!park_most) return;
    for (u64 at = base; at < base + 0x1000; at += 4) {
        if (ram[at] != 0x7c || ram[at + 1] != 0x42 || ram[at + 2] != 0x13 || ram[at + 3] != 0x78) continue;
        if (!d3d_gpu_wait_at(ram, at, RAM_SIZE)) continue;
        const u32 w = native_call_word(native_call::gpu_wait_park);
        for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(w >> (24 - 8 * i));
        if (park_sites.fetch_add(1, std::memory_order_relaxed) < 8)
            std::fprintf(stderr, "[xbox360] D3D's wait for the GPU at physical %08llx parks its thread until an event (XBOX360_PARK_US)\n",
                         static_cast<unsigned long long>(at));
        report_unmodelled("xbox360 D3D", "D3D's wait for the GPU parks its thread until an event (an interrupt, an end of interrupt, a GPU write the "
                                         "CPU can see) or the park's limit, in place of its polite spin (found by pattern, d3d_gpu_wait_at)");
    }
}
