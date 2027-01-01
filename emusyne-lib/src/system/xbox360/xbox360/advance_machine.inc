bool core::advance_machine(u64 step) {
    // Suspended threads an interrupt raised without the machine's lock would have woken.
    if (const u32 wakes = deferred_wakes.exchange(0, std::memory_order_acq_rel)) interrupt_wakes(wakes);
    const u64 before = machine_cycles;
    std::atomic_ref<u64>(machine_cycles).store(before + step, std::memory_order_release);
    if (blank_trail_now.on) blank_trail_now.step_marks[0] = host_clock.counter();
    if (disc_came.load(std::memory_order_relaxed) && disc_came.exchange(false, std::memory_order_acquire)) disc_data_came();
    if (blank_trail_now.on) blank_trail_now.step_marks[1] = host_clock.counter();
    // XBOX360_SATA_DELAY_US: a held transfer whose time has come moves now. The hard disk's, free running with a helper
    // thread, as that thread's job (under the machine's lock, as a guest thread's own move): its write is the host's file's
    // too, and one that allocates is synced, 20 ms on a Steam Deck once after every power-on of a game whose row holds its
    // disk's transfers (title_disk_us), in this step, on the thread that sends the vertical blanks (one 5 to 13 ms late in
    // every such start). A guest thread at the port's registers before the job runs finds the hold released and moves it
    // itself; the job then finds nothing to move. (The DVD's move is a copy out of memory: here, as it was.)
    for (u32 n = 0; n < 2; ++n)
        if (sata_delay &d = sata_delays[n]; d.due && !d.released && machine_cycles >= d.due) {
            d.released = true;
            if (n && helper_thread && device_timeline && free_running.load(std::memory_order_acquire))
                submit_shared([this, n] {
                    const machine_guard held(*this);
                    sata_move(n ? sata_hdd : sata_dvd);
                });
            else sata_move(n ? sata_hdd : sata_dvd);
        }
    if (blank_trail_now.on) blank_trail_now.step_marks[4] = host_clock.counter();
    for (u32 n = 0; n < 2; ++n)
        if (const u64 due = sata_lines[n].due; due && machine_cycles >= due) sata_answer(n);
    if (blank_trail_now.on) blank_trail_now.step_marks[2] = host_clock.counter();
    // The SMC's clock interrupt, each millisecond of machine time (smc.h).
    if (machine_cycles / CLOCK_PERIOD != before / CLOCK_PERIOD) {
        // XBOX360_CLOCK_OWED=0: the milliseconds of a late step lost but one, as before 2026-12-15.
        static const bool owed = !(test_env("XBOX360_CLOCK_OWED") && test_env("XBOX360_CLOCK_OWED")[0] == '0');
        if (smc.clock_tick(owed ? machine_cycles / CLOCK_PERIOD - before / CLOCK_PERIOD : 1)) pci_interrupt(0);
        // The USB controllers' time-driven state (EHCI's frame list rollover), each millisecond.
        for (u32 i = 0; i < ehci.size(); ++i) {
            ehci[i].advance(machine_cycles);
            ehci_interrupt(i);
        }
        ohci_frames();
        // The XMA decoder's running contexts served, then the audio engines play on: here on the
        // fixed clock; free running, as work of its own (queue_audio).
        if (free_running.load(std::memory_order_acquire)) queue_audio(machine_cycles);
        else audio_service(machine_cycles);
        apply_guest_patches();
        // A command processor ring held by a WAIT_REG_MEM tries again (and the display's events):
        // below, with the GPU's other steps.
        gpu_tick_owed = true;
    }
    // The GPU's steps, under its lock: the millisecond's tick, the display's vertical blank and line
    // compare after they fall, a ring held by a WAIT_REG_MEM polled (GPU::core::WAIT_POLL). The
    // fixed clock takes them here, in that order, so every step is exact.
    if (blank_trail_now.on) {
        // XBOX360_VBLANK_LOG=2: a step of the timeline that took over a millisecond, and which part of it.
        const u64 now = host_clock.counter();
        blank_trail_now.step_marks[3] = now;
        const auto ms = [&](u64 a, u64 b) { return static_cast<double>(b - a) * 1e3 / static_cast<double>(host_clock.counter_hz); };
        const u64 *k = blank_trail_now.step_marks;
        if (now - k[0] > host_clock.counter_hz / 1000)
            std::fprintf(stderr, "[long step] frame %llu: %.2f ms: the disc's data %.2f, the drives' held transfers %.2f, their interrupts %.2f, the millisecond's work "
                                 "(clock, USB, audio queued, patches) %.2f\n",
                         static_cast<unsigned long long>(frames), ms(k[0], now), ms(k[0], k[1]), ms(k[1], k[4]), ms(k[4], k[2]), ms(k[2], now));
    }
    const bool poll_crossed = machine_cycles / GPU::core::WAIT_POLL != before / GPU::core::WAIT_POLL;
    const bool display_now = machine_cycles >= xenos_gpu.display_due;
    // Free running, all of them after the timeline's steps, with the machine's lock let go
    // (gpu_steps): only owed here, so the timeline never runs the command processor (a held ring's
    // poll runs its commands on) or waits for it under the machine's lock.
    if (free_running.load(std::memory_order_acquire)) {
        if (!device_thread && poll_crossed && xenos_gpu.cp.held()) gpu_poll_owed = true;
    } else if (gpu_tick_owed || gpu_poll_owed || display_now || (poll_crossed && xenos_gpu.cp.held())) {
        const gpu_guard held(*this);
        {
            char why[200];
            if (gpu_tick_owed) {
                gpu_tick_owed = false;
                if (!xenos_gpu.tick(machine_cycles, why, sizeof why)) {
                    cpu().stop("%s", why);
                    return false;
                }
            }
            if (machine_cycles >= xenos_gpu.display_due && !xenos_gpu.display_events(machine_cycles, why, sizeof why)) {
                cpu().stop("%s", why);
                return false;
            }
            // Polled where the ring is held after the tick (as before the GPU had its own lock).
            const bool poll = (gpu_poll_owed || poll_crossed) && xenos_gpu.cp.held();
            gpu_poll_owed = false;
            if (poll && !xenos_gpu.poll(machine_cycles, why, sizeof why)) {
                cpu().stop("%s", why);
                return false;
            }
        }
    }
    // XBOX360_STOP_AT=N stops the machine once N machine cycles have passed, for its report.
    if (stop_at && machine_cycles >= stop_at) {
        threads[0].stop("stopped by request at %llu machine cycles (XBOX360_STOP_AT)",
                        static_cast<unsigned long long>(machine_cycles));
        return false;
    }
    // The time base at 1/64 of the machine's cycles: the ticks the step crossed, at once.
    const u64 ticks = (machine_cycles >> 6) - (before >> 6);
    for (auto &c : cores) c.tick(ticks);
    const bool free = free_running.load(std::memory_order_acquire);
    if (!dec_local)
        for (u32 t = 0; t < THREADS; ++t)
            if (threads[t].tick(ticks) && free) free_wake(t);
    return true;
}
