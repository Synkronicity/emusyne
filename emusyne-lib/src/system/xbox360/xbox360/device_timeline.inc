// The timeline on the device thread: the machine's events up to the host clock's time, never past
// the frame's end (free_end: there thread 0's host thread is rung, and run_free returns), the
// audio's millisecond where no idle thread took it within 2 ms, the dropped blocks freed. `until`:
// the host counter at its next event (0: the frame's end reached, asleep until run_free's next).
bool core::device_timeline_step(u64 &until) {
    // XBOX360_VBLANK_LOG=2: this thread's steps noted for a late vertical blank's line (clock_display).
    static const bool blank_trail = test_env("XBOX360_VBLANK_LOG") && test_env("XBOX360_VBLANK_LOG")[0] == '2';
    blank_trail_now.on = blank_trail;
    free_where[DEVICE].store(4, std::memory_order_relaxed);
    const u64 frame_end = free_end.load(std::memory_order_acquire);
    // The clock runs on past the frame's end: without a limit while thread 0's host is in the frame (whatever holds it
    // there), CLOCK_PAST from where it left once it is out (a frontend that has stopped without a pause).
    // XBOX360_CLOCK_PAST_FRAME=1 (a test switch): from the frame's end whoever is where, as before.
    static const bool by_frame = test_env("XBOX360_CLOCK_PAST_FRAME") != nullptr;
    const u64 past = by_frame ? frame_end + CLOCK_PAST
                   : frame_running.load(std::memory_order_acquire) ? ~0ull : std::max(frame_end, frame_left.load(std::memory_order_acquire)) + CLOCK_PAST;
    const u64 end = clock_runs_on && !free_hold.load(std::memory_order_acquire) ? past : frame_end;
    const u64 began = machine_cycles;
    bool ok = true;
    u64 event;
    {
        const u64 rose = host_clock.counter();
        const int owner = mutex_owner.load(std::memory_order_relaxed);
        if (blank_trail) blank_trail_now.owner_pc = machine_mutex.taken_pc;
        // The display's events are under its own lock, not the machine's: one whose time comes while another thread holds the
        // machine's (a device's write, a change of the memory map: 14 and 20 ms each at a game's start) goes out from here, at
        // its time, its interrupt raised as the command processor raises its own. XBOX360_BLANKS_AHEAD=0 (a test switch): not.
        static const bool ahead_on = !(test_env("XBOX360_BLANKS_AHEAD") && test_env("XBOX360_BLANKS_AHEAD")[0] == '0');
        bool ahead_ok = gpu_thread && real_time && ahead_on;
        if (blank_trail) blank_trail_now.ahead_seen = blank_trail_now.ahead_done = 0;
        const machine_guard guard(*this, [&] {
            // Only what this thread's own loop below would send, up to `end`: in a pause nothing past the frame's end (the
            // host's clock goes on through a pause, and an event sent ahead then is an interrupt raised into a held machine and
            // a display's time the machine has to catch up with after it: no vertical blank for as long as the wait was); with
            // the frontend away without a pause, CLOCK_PAST from where it left. In play `end` has no limit while thread 0's
            // host is in a frame: a ring run that holds the lock for 650 ms at a console's start is where these events must
            // go out at their time.
            // (XBOX360_BLANKS_AHEAD=2, a test switch: without that bound, as 09c7a308b had it, for XBOX360_TEST_PAUSE.)
            const u64 due = xenos_gpu.display_due.load(std::memory_order_relaxed);
            static const bool unbound = test_env("XBOX360_BLANKS_AHEAD") && test_env("XBOX360_BLANKS_AHEAD")[0] == '2';
            if (ahead_ok && (due <= end || unbound) && rt_machine_at(host_clock.counter()) >= due) {
                if (blank_trail && !blank_trail_now.ahead_seen)
                    blank_trail_now.ahead_seen = host_clock.counter(), blank_trail_now.ahead_due = xenos_gpu.display_due.load(std::memory_order_relaxed),
                    blank_trail_now.ahead_blanks = xenos_gpu.vblanks;
                ahead_ok = clock_display(true);
                if (blank_trail) blank_trail_now.ahead_done = host_clock.counter();
            }
        });
        {
            const u64 got_at = host_clock.counter();
            if (blank_trail) {
                blank_trail_now.rose = rose, blank_trail_now.got = got_at, blank_trail_now.owner = owner;
                blank_trail_now.owner_where = owner >= 0 && owner < static_cast<int>(HOST_THREADS) ? free_where[static_cast<u32>(owner)].load(std::memory_order_relaxed) : 0;
            }
            const u64 real = rt_machine_at(rose), got = rt_machine_at(got_at), due = (machine_cycles / CLOCK_PERIOD + 1) * CLOCK_PERIOD;
            if (real >= due) late_rise.note(real - due, frames);
            late_lock.note(got > real ? got - real : 0, frames);
            if (got > real + CLOCK_PERIOD) ++late_lock_owner[owner >= 0 && owner < static_cast<int>(THREADS) ? static_cast<u32>(owner) : THREADS];
        }
        // Wakes an interrupt raised without the machine's lock deferred (interrupt_wakes).
        if (const u32 wakes = deferred_wakes.exchange(0, std::memory_order_acq_rel)) interrupt_wakes(wakes);
        // To the host clock's time, and once more to where it has come meanwhile (a few times at most): what came due
        // while a step ran long goes out now, not at this thread's next wake.
        for (u32 pass = 0; ok && pass < 4; ++pass) {
            const u64 target = std::min(std::max(machine_cycles, rt_machine_at(host_clock.counter())), end);
            if (machine_cycles >= target) break;
            while (ok && machine_cycles < target) {
                const u64 step = std::min(target - machine_cycles, std::max<u64>(next_event() - machine_cycles, 1));
                const u64 ms = machine_cycles / CLOCK_PERIOD;
                ok = advance_machine(step);
                if (machine_cycles / CLOCK_PERIOD != ms) {
                    const u64 real = rt_machine_at(host_clock.counter()), at = machine_cycles / CLOCK_PERIOD * CLOCK_PERIOD;
                    late_ms.note(real > at ? real - at : 0, frames);
                }
                if (gpu_thread) {
                    xenos_gpu.clock = machine_cycles;
                    if (ok && machine_cycles >= xenos_gpu.display_due) ok = clock_display();
                }
            }
        }
        event = std::min(next_event(), end);
        if (machine_cycles < frame_end) event = std::min(event, frame_end);
    }
    const u64 reached = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    if (!ok || (reached >= frame_end && (began < frame_end || !clock_runs_on))) free_wake(0);
    if (!ok) return false;
    if (blank_trail) blank_trail_now.tail_from = host_clock.counter();
    late_interrupts();
    if (blank_trail) blank_trail_now.tail_parts[0] = host_clock.counter();
    wait_round();
    if (blank_trail) blank_trail_now.tail_parts[1] = host_clock.counter();
    until = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= end ? 0 : std::max<u64>(rt_counter_at(event), 1);
    free_where[DEVICE].store(11, std::memory_order_relaxed);
    if (audio_queued.load(std::memory_order_acquire) && host_clock.counter() - audio_queued_at > host_clock.counter_hz / 500) audio_work(true);
    if (blank_trail) blank_trail_now.tail_parts[2] = host_clock.counter();
    free_where[DEVICE].store(5, std::memory_order_relaxed);
    free_collect();
    if (blank_trail) blank_trail_now.asked = until, blank_trail_now.tail_to = host_clock.counter();
    return true;
}
