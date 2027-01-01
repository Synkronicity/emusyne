// Free running (xbox360_bus.h): real time, every thread started, nothing that needs the fixed
// interleaving, and not turned off (XBOX360_THREADED=0).
bool core::free_ready() const { return real_time && free_allowed && threads_may_split(); }

void core::jitter(u32 t) {
    u64 &x = jitter_state[t];
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    if (x % 1000 >= jitter_permille) return;
    ++jitter_pauses[t];
    host_clock.spin_until(host_clock.counter() + (x >> 20) % jitter_max_ticks);
}
