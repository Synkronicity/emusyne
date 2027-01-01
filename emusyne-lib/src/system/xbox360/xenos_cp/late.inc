namespace {
// XBOX360_HOLD_LOG=n[,skip]: n held WAIT_REG_MEMs (after the first skip), how long each held and
// when the interrupt before it was raised.
long hold_log = -1, hold_skip = 0;
std::chrono::steady_clock::time_point hold_since{}, interrupt_raised{};
u32 hold_poll = 0;
bool holding = false;
} // namespace

namespace {
std::array<std::atomic<u64>, 5> interrupt_waits{}, interrupt_wait_ticks{};
u64 counter_now() {
    u64 t;
    t = emu_rdtsc();
    return t;
}
} // namespace

void core::print_interrupt_waits(double seconds) {
    u64 hz;
    hz = emu_rdtsc_hz();
    static const char *const KIND[5] = {"nothing (raised at once)", "a resolve into RAM", "a memory export", "a query's write", "a write after the renderer"};
    for (u32 k = 0; k < 5; ++k) {
        const u64 n = interrupt_waits[k].exchange(0), t = interrupt_wait_ticks[k].exchange(0);
        if (n && seconds > 0) std::fprintf(stderr, "[xbox360 profile]   INTERRUPTs waiting for %s: %.1f a second, %.2f ms each\n", KIND[k], n / seconds, 1e3 * t / hz / n);
    }
}

void core::apply_late_writes(bool all) {
    bool any = false;
    while (!late_writes.empty() && (all || (late_writes.front().job && (!renderer.finished || renderer.finished(renderer.context, late_writes.front().job))))) {
        const late_write &w = late_writes.front();
        u8 *p = port.ram + w.at;
        for (u32 i = 0; i < 4; ++i) p[i] = static_cast<u8>(w.word >> (8 * i));
        late_writes.pop_front();
        any = true;
    }
    // All of them in RAM: no word is still to come (deferred_writes), and a memory poll reads RAM. Left there, an old word
    // answered for one the CP or the CPU had written since: a WAIT_REG_MEM passed on it ran the ring ahead of the game
    // (Batman: Arkham City hung after its logos, every time), and one it did not pass waited for the whole renderer.
    if (any && late_writes.empty() && !renderer_writes_later) deferred_writes.clear(), deferred_overflow = false;
    if (any) written_counts[2].fetch_add(1, std::memory_order_relaxed);
    if (any && port.memory_written) port.memory_written(port.context);
}

bool core::raise_late(char *why, size_t why_size) {
    // The writes before them first (an INTERRUPT's callback sees them).
    if (!late_writes.empty()) apply_late_writes(false);
    while (!late_interrupts.empty() &&
           (!renderer.finished || renderer.finished(renderer.context, late_interrupts.front().job) ||
            (late_interrupts.front().deadline != ~0ull && port.gpu_clocks && port.gpu_clocks(port.context) >= late_interrupts.front().deadline))) {
        interrupt_raised = std::chrono::steady_clock::now();
        const u32 mask = late_interrupts.front().mask;
        // XBOX360_STORE_CHECK: the INTERRUPTs raised at their hold's end, the work before them not done.
        static const bool store_check = test_env("XBOX360_STORE_CHECK") != nullptr;
        if (store_check && renderer.finished) {
            static u64 raised = 0, early = 0;
            early += !renderer.finished(renderer.context, late_interrupts.front().job);
            if (++raised % 1000 == 0)
                std::fprintf(stderr, "[xenos store check] frame %llu: INTERRUPTs raised %llu, %llu of them before the renderer had finished the work they wait for\n",
                             static_cast<unsigned long long>(frame.load(std::memory_order_relaxed)), static_cast<unsigned long long>(raised),
                             static_cast<unsigned long long>(early));
        }
        {
            const auto &li = late_interrupts.front();
            const u32 k = std::min<u32>(li.kind, 4);
            interrupt_waits[k].fetch_add(1, std::memory_order_relaxed);
            if (li.pushed) interrupt_wait_ticks[k].fetch_add(counter_now() - li.pushed, std::memory_order_relaxed);
        }
        late_interrupts.pop_front();
        cpu_int_status.fetch_or(mask, std::memory_order_acq_rel);
        note_int('R', mask);
        if (!port.interrupt || !port.interrupt(port.context, mask, why, why_size)) return false;
    }
    return true;
}

bool core::retry(char *why, size_t why_size) {
    if ((!late_interrupts.empty() || !late_writes.empty()) && !raise_late(why, why_size)) return false;
    if (!waiting) return true;
    waiting = false;
    return run(why, why_size);
}
