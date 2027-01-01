inline u32 load_be32(const u8 *p) {
    u32 v;
    std::memcpy(&v, p, 4);
    return std::byteswap(v);
}

static u64 steady_ns() { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
// A compile's host time, added to engine::compile_ns when it ends. By the processor's own counter: the steady clock leaves the
// VM for the host on every read (Apple's: two a build, ~5,700 a second in Mirror's Edge, most of the VM's exits there besides
// throws' unwinding; in a WHP guest 5 us a read, two for a build of 3).
struct compile_timer {
    std::atomic<u64> &into;
    const u64 from = emu_rdtsc();
    ~compile_timer() { into.fetch_add(static_cast<u64>(static_cast<double>(emu_rdtsc() - from) * ns_a_tick()), std::memory_order_relaxed); }
    static double ns_a_tick() {
        static const double ns = 1e9 / static_cast<double>(std::max<u64>(emu_rdtsc_hz(), 1));
        return ns;
    }
};
