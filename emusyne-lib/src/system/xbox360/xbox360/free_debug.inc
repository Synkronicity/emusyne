// XBOX360_FREE_DEBUG: once a second each thread's state; every 5 s the busy threads' commonest PCs
// (sampled at each of the timeline's steps), the first time one is hot its code disassembled
// (and XBOX360_FREE_DUMP=address's, for thread 3).
void core::free_debug(u64 end) {
    static std::array<std::unordered_map<u32, u32>, THREADS> hist;
    static u64 last_hist, last_state;
    static std::array<bool, THREADS> dumped{};
    for (u32 t = 1; t < THREADS; ++t)
        if (const u32 pc = static_cast<u32>(threads[t].regs.pc); pc < 0x8005f2a0 || pc > 0x8005f2c0) ++hist[t][pc & ~0xfu]; // the 1888 idle loop left out
    const u64 now = host_clock.counter();
    const auto dump = [&](u32 t, u32 from, u32 to) {
        for (u32 ea = from; ea < to; ea += 4) {
            const translation tr = translate(ea, access::fetch);
            if (tr.what != translation::kind::ram) break;
            const u8 *w = ram + tr.physical;
            const u32 op = u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | w[3];
            char text[80];
            PPC::disassemble(op, ea, text, sizeof text);
            std::fprintf(stderr, "[free]   t%u %08x %08x %s\n", t, ea, op, text);
        }
    };
    if (now - last_hist > 5 * host_clock.counter_hz) {
        last_hist = now;
        for (u32 t = 1; t < THREADS; ++t) {
            std::vector<std::pair<u32, u32>> v(hist[t].begin(), hist[t].end());
            std::sort(v.begin(), v.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            std::fprintf(stderr, "[free] pcs t%u:", t);
            for (size_t i = 0; i < v.size() && i < 10; ++i) std::fprintf(stderr, " %08x:%u", v[i].first, v[i].second);
            std::fprintf(stderr, "\n");
            if (!dumped[t] && !v.empty() && v[0].second > 1000) {
                dumped[t] = true;
                // Translated as thread t's (read while it runs: a debug view).
                PPC::core *was = tls_cpu;
                tls_cpu = &threads[t];
                dump(t, v[0].first - 0x20, v[0].first + 0x30);
                if (const char *at = test_env("XBOX360_FREE_DUMP"); at && t == 3) {
                    const u32 from = static_cast<u32>(std::strtoull(at, nullptr, 0));
                    dump(t, from, from + 0xa0);
                }
                tls_cpu = was;
            }
            hist[t].clear();
        }
    }
    if (now - last_state > host_clock.counter_hz) {
        last_state = now;
        std::fprintf(stderr, "[free] mc %llu end %llu clock %llu |", static_cast<unsigned long long>(machine_cycles),
                     static_cast<unsigned long long>(end), static_cast<unsigned long long>(rt_machine_at(now)));
        for (u32 t = 0; t < THREADS; ++t)
            std::fprintf(stderr, " t%u pc %08llx i%llu s%d d%d seq %u r%u sl%u;", t, static_cast<unsigned long long>(threads[t].regs.pc),
                         static_cast<unsigned long long>(threads[t].cycles), static_cast<int>(threads[t].suspended),
                         static_cast<int>(threads[t].dec_pending), free_seq[t].load(), free_bells[t].rung.load(), free_bells[t].sleeping.load());
        std::fprintf(stderr, " inside %u kicks %llu\n", free_inside.load(), static_cast<unsigned long long>(free_kicks.load()));
    }
}

void core::free_watchdog() {
    const u64 now = host_clock.counter(), steps = free_steps.load(std::memory_order_relaxed);
    u64 at = free_watch_at.load(std::memory_order_relaxed);
    if (now - at < 2 * host_clock.counter_hz || !free_watch_at.compare_exchange_strong(at, now)) return;
    if (free_watch_steps.exchange(steps) != steps) return;
    std::fprintf(stderr, "[free] watchdog: the timeline stopped at %llu steps; lock owner %d;", (unsigned long long)steps, mutex_owner.load());
    for (u32 t = 0; t < THREADS; ++t)
        std::fprintf(stderr, " t%u where %u pc %08llx lr %08llx seq %u;", t, free_where[t].load(), (unsigned long long)threads[t].regs.pc,
                     (unsigned long long)threads[t].regs.lr, free_seq[t].load());
    std::fprintf(stderr, " lock next %u serving %u; t0 until %llu now %llu rung %u sleeping %u mc %llu\n", machine_mutex.next.load(), machine_mutex.serving.load(),
                 (unsigned long long)free_until0.load(), (unsigned long long)now, free_bells[0].rung.load(), free_bells[0].sleeping.load(),
                 (unsigned long long)machine_cycles);
}
