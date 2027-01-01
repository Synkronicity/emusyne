namespace {
// The host's clock in a process: the steady clock in nanoseconds, and a sleep. At EL1 the resident
// board gives its own (xbox360_set_host_timer: the VM's counter, its service timer and WFI).
u64 process_counter() { return static_cast<u64>(std::chrono::steady_clock::now().time_since_epoch().count()); }
void process_wait_until(u64 counter) {
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(counter)));
}
void no_timer(u64) {}
void no_disarm() {}
} // namespace

// The process's clock where no board gave one: flips read it in fixed timing too.
void core::default_host_clock() {
    if (host_clock.counter) return;
    host_clock.counter = &process_counter;
    host_clock.counter_hz = static_cast<u64>(std::chrono::steady_clock::period::den / std::chrono::steady_clock::period::num);
    host_clock.wait_until = &process_wait_until;
    host_clock.arm = &no_timer;
    host_clock.disarm = &no_disarm;
    host_clock_rates();
}

void core::real_time_start() {
    default_host_clock();
    // XBOX360_SLOW_MOTION=n (a test): the machine's clock at 1/n of the host's, all its devices with it, so the emulator has n
    // times as long for each picture: what a game does at the speed the console gives it, whatever this host's.
    static const u64 slow = test_env("XBOX360_SLOW_MOTION") ? std::max<u64>(1, std::strtoull(test_env("XBOX360_SLOW_MOTION"), nullptr, 10)) : 1;
    static u64 slowed = 0; // (the rate it set: a resident board gives its own clock after the first start)
    if (slow > 1 && host_clock.counter_hz != slowed) {
        host_clock.counter_hz *= slow;
        slowed = host_clock.counter_hz;
        host_clock_rates(); // (the conversions' ratios are the rate's: set with the clock, 80d2cd03e)
        std::fprintf(stderr, "[xbox360] XBOX360_SLOW_MOTION: the machine's clock at 1/%llu of the host's\n", static_cast<unsigned long long>(slow));
    }
    rt_unanchored = true;
    rt_suspended = false;
    set_wait_ticks();
}

void core::set_wait_ticks() {
    const u64 hz = host_clock.counter_hz;
    const auto us = [&](const char *name, u64 fallback) {
        const char *v = test_env(name);
        return v ? std::strtoull(v, nullptr, 10) : fallback;
    };
    // XBOX360_PARK_US: the GPU wait's park's limit (1000; 0, no parks); XBOX360_POLL_CHECK_US (100) how often a
    // poll-parked thread looks at its word, XBOX360_POLL_MOST_US (2000) its longest park; a yield's return to its loop
    // within 200 us.
    // XBOX360_YIELD_US: a zero-length delay's wait (native_call::delay_yield). On macOS 200 us by default, with three
    // host threads only (yield_by_default: six host threads there are as they were); elsewhere none unless it is set;
    // XBOX360_YIELD_US=0 turns it off anywhere. The owner's condition as for the yield's below: no game slower. On an M4
    // over the 29 discs (X360_SWEEP.md, s16): BioShock 2 1.41 -> 1.15 cores, Dishonored 1.03 -> 0.87, Mass Effect 2
    // 1.36 -> 1.15, BioShock Infinite 1.31 -> 1.20, Mass Effect and Ridge Racer 6 4% less, no game that parks more
    // than 3% up, no 5 s step lower in any.
#if defined(__APPLE__)
    constexpr u64 yield_default_us = 200;
#else
    constexpr u64 yield_default_us = 0;
#endif
    yield_by_default = !test_env("XBOX360_YIELD_US") && yield_default_us != 0;
    yield_ticks = real_time ? hz * us("XBOX360_YIELD_US", yield_default_us) / 1'000'000 : 0;
    {
        const char *l = test_env("XBOX360_YIELD_LAX");
        yield_lax = !(l && l[0] == '0');
        const char *p = test_env("XBOX360_PARK_LAX");
        park_lax = !(p && p[0] == '0');
    }
    // XBOX360_YIELD_SPIN_US: how long a row of zero-length delays spins before its first park with three host threads (50).
    delay_spin = hz * us("XBOX360_YIELD_SPIN_US", 50) / 1'000'000;
    // The yield sleep's wait (native_call::yield_now). On macOS 200 us by default, with three host threads only
    // (yield_now_by_default: the patch is written where core_mode holds); elsewhere none unless XBOX360_YIELD_NOW_US is
    // set; XBOX360_YIELD_NOW_US=0 turns it off anywhere. The owner's condition for the Mac's default, 2026-12-25: that
    // no game is slower. On an M4 over the 29 discs (X360_SWEEP.md, s14): Fable II 1.21 -> 0.88 cores at its menu and
    // 1.67 -> 1.14 in play, Metal Gear Solid V 1.64 -> 1.31, their rates the same or higher; Halo 3, Dead Space 2 and
    // two more park now and then at the same rates; the other 23 never park. Other hosts, and six host threads, keep
    // their own question.
#if defined(__APPLE__)
    constexpr u64 yield_now_default_us = 200;
#else
    constexpr u64 yield_now_default_us = 0;
#endif
    yield_now_by_default = !test_env("XBOX360_YIELD_NOW_US") && yield_now_default_us != 0;
    yield_now_ticks = real_time ? hz * us("XBOX360_YIELD_NOW_US", yield_now_default_us) / 1'000'000 : 0;
    park_most = real_time ? hz * us("XBOX360_PARK_US", 1000) / 1'000'000 : 0;
    poll_check = hz * std::max<u64>(1, us("XBOX360_POLL_CHECK_US", 100)) / 1'000'000;
    poll_most = hz * std::max<u64>(1, us("XBOX360_POLL_MOST_US", 2000)) / 1'000'000;
    poll_recent = hz / 5000;
}

u64 core::rt_machine_at(u64 counter) const {
    if (counter <= rt_anchor_counter) return rt_anchor_machine;
    return rt_anchor_machine + mc_per_tick.floor(counter - rt_anchor_counter);
}

u64 core::rt_counter_at(u64 m) const {
    if (m <= rt_anchor_machine) return rt_anchor_counter;
    return rt_anchor_counter + tick_per_mc.ceil(m - rt_anchor_machine);
}
