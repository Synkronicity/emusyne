// XBOX360_RENDER_JITTER=permille,max_us,seed: random pauses on the render worker, before a batch is
// recorded and before one retires (as XBOX360_JITTER's in the CPU threads' turns), for timing hangs.
void render_jitter() {
    struct config {
        u32 permille{};
        u64 max_us{1};
        u64 state{1};
    };
    static config c = [] {
        config r;
        if (const char *j = test_env("XBOX360_RENDER_JITTER")) {
            char *end{};
            r.permille = static_cast<u32>(std::strtoul(j, &end, 10));
            r.max_us = std::max<u64>(1, *end == ',' ? std::strtoull(end + 1, &end, 10) : 2000);
            r.state = (*end == ',' ? std::strtoull(end + 1, nullptr, 10) : 1) * 0x9E3779B97F4A7C15ull | 1;
            std::fprintf(stderr, "[xenos renderer] jitter: %u in 1000 batches paused up to %llu us\n", r.permille,
                         static_cast<unsigned long long>(r.max_us));
        }
        return r;
    }();
    if (!c.permille) return;
    u64 &x = c.state; // the render worker's alone
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    if (x % 1000 >= c.permille) return;
    std::this_thread::sleep_for(std::chrono::microseconds((x >> 20) % c.max_us));
}
