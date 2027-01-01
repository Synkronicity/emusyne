// One host pause's time here in nanoseconds, for the spin hint's delay (0 where native code has none to make): the least
// of a few short runs.
static double host_pause_ns() {
#if defined(__x86_64__)
    double least = 1e9;
    for (int round = 0; round < 6; ++round) {
        constexpr int COUNT = 500;
        const auto from = std::chrono::steady_clock::now();
        for (int k = 0; k < COUNT; ++k) __builtin_ia32_pause();
        least = std::min(least, std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - from).count() / COUNT);
    }
    return least;
#else
    return 0;
#endif
}

void core::reset() {
    free_stop();
    default_host_clock();
    // At power-on only core 0's thread 0 runs (CTRL[TE0] set); the others wait, suspended.
    // LPCR at power-on: TL set, the TLB loaded by software. Cell's power-on LPCR is zero, but on the
    // Xenon nothing writes TL or SDR1 (CB only sets RMI, read-modify-write, at CB+0x3490), and the
    // 4532 hypervisor reloads the TLB itself from its storage interrupts (HV+0x1100). Inferred.
    for (auto &c : cores) {
        c.reset();
        c.lpcr = PPC::LPCR_TL;
    }
    report_unmodelled("xbox360 threads", "LPCR[TL] set at power-on (the TLB loaded by software), as inferred from CB and the hypervisor");
    for (u32 t = 0; t < THREADS; ++t) {
        threads[t].reset();
        threads[t].regs.pir = t;
        threads[t].suspended = t != 0;
    }
    cores[0].ctrl = PPC::CTRL_TE0;
    ever_ran = {};
    ever_ran[0] = true;
    running = &threads[0];
    machine_cycles = 0;
    iic.reset();
    sata_dvd.reset();
    sata_hdd.reset();
    sata_delays = {};
    sata_lines = {};
    for (auto &e : ehci) e.reset();
    ehci_irq = {};
    for (u32 i = 0; i < ohci.size(); ++i) {
        ohci[i].port_count = i ? 5 : 4;
        ohci[i].frame_ticks = CLOCK_PERIOD;
        ohci[i].unsourced_descriptors =
            "root hub descriptor read: no source gives the 360's (power switching, over-current): the launch Xbox's values";
        ohci[i].reset();
    }
    ohci_irq = {};
    pci_reasserted = {};
    soc.reset();
    pci.reset();
    xenos_bridge.reset();
    pci_bridge.reset();
    {
        const audio_guard held(*this);
        audio.reset();
        audio_irq = false;
        audio_publish();
    }
    audio_io.store(0, std::memory_order_relaxed);
    xma_io.store(0, std::memory_order_relaxed);
    ethernet.reset();
    xma.reset();
    xmad.reset();
    xmad.run_jobs = [this](std::vector<std::function<void()>> &&jobs) { run_shared(std::move(jobs)); };
    xmad.settle_context = this;
    xmad.settle_ram = [](void *m, u32 physical, u32 bytes) { static_cast<core *>(m)->settle_kept(physical, bytes); };
    {
        const gpu_guard held(*this);
        xenos_gpu.reset();
    }
    apply_refresh();
    gpu_io.store(0, std::memory_order_relaxed);
    smc.reset();
    sfcx.reset(nand.size());
    post = 0;
    chain_done = false;
    fuse_control.clear();
    stop_reported = false;
    sram.fill(0);
    if (!firmware_ready) {
        threads[0].stop("no firmware: nand.bin, fuses.bin and key_1bl.bin are needed");
        return;
    }
    // The one kernel this core supports: another stops here, said (a 1888 flash had hung at frame 0).
    if (kernel_build != SUPPORTED_KERNEL) {
        threads[0].stop("the console's flash boots kernel 2.0.%u.0; only 2.0.%u.0 is supported: choose a firmware folder "
                        "holding a %u console's flash (nand.bin)", kernel_build, SUPPORTED_KERNEL, SUPPORTED_KERNEL);
        return;
    }
    // The options' settings into the flash at the first power-on; a reboot keeps the flash's own (the
    // console may have changed them, and the host's time zone query, localtime_r, faults inside
    // the EL1 host's run loop).
    if (!rebooting) apply_console_options();
    // Fresh zero pages each power-on, which the system maps as they are touched.
    if (ram_in_layer) {
        std::memset(ram, 0, RAM_SIZE);
        PPC::host_mmu::invalidate_all();
        PPC::host_mmu::invalidate_all_code();
    } else if (const std::lock_guard moved(xenos_gpu.cp.ram_moves); !take_ram_into_layer()) {
        ram_owned.reset(static_cast<u8 *>(std::calloc(RAM_SIZE, 1)));
        ram = ram_owned.get();
    }
    if (!ram) {
        threads[0].stop("cannot allocate %llu MB of RAM", static_cast<unsigned long long>(RAM_SIZE >> 20));
        return;
    }
    // XBOX360_HW_WATCH=physical,bytes[,r|w|rw][,hits][,fFRAME] (xbox360_bus.h): parsed here, armed at
    // FRAME by the host memory layer (PPC::host_mmu::watch).
    if (const char *w = test_env("XBOX360_HW_WATCH"); w && *w && !hw_watch.bytes) {
        char *end{};
        hw_watch.physical = static_cast<u32>(std::strtoul(w, &end, 0));
        hw_watch.bytes = end && *end == ',' ? static_cast<u32>(std::strtoul(end + 1, &end, 0)) : 8u;
        while (end && *end == ',') {
            ++end;
            if (*end == 'r' || *end == 'w') {
                hw_watch.read = hw_watch.write = false;
                for (; *end == 'r' || *end == 'w'; ++end) (*end == 'r' ? hw_watch.read : hw_watch.write) = true;
            } else if (*end == 'f') {
                hw_watch.from_frame = std::strtoull(end + 1, &end, 0);
            } else {
                hw_watch.budget = std::strtoull(end, &end, 0);
            }
        }
        if (!EMUSYNE_HW_WATCH) {
            std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: this build has no watch (build with -DEMUSYNE_HW_WATCH=1): nothing watched\n");
            hw_watch.bytes = 0;
        } else if (!hw_watch.bytes || (hw_watch.physical & 0xfff) + hw_watch.bytes > 0x1000 || hw_watch.physical + hw_watch.bytes > RAM_SIZE) {
            std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: %#x bytes at %#x: one 4 KB page of RAM at most; nothing watched\n",
                         hw_watch.bytes, hw_watch.physical);
            hw_watch.bytes = 0;
        }
    }
    // XBOX360_TRACE=N prints thread XBOX360_TRACE_THREAD's (0 unless given) first N instructions,
    // or N from its XBOX360_TRACE_FROM'th on (through the interpreter: set XBOX360_NO_CI=1 to see
    // every one).
    for (auto &c : threads) c.trace = c.trace_from = 0;
    if (const char *trace = test_env("XBOX360_TRACE")) {
        const char *which = test_env("XBOX360_TRACE_THREAD");
        const char *from = test_env("XBOX360_TRACE_FROM");
        PPC::core &c = threads[which ? std::strtoul(which, nullptr, 0) % THREADS : 0];
        c.trace = std::strtoull(trace, nullptr, 0);
        c.trace_from = from ? std::strtoull(from, nullptr, 0) : 0;
    }
    trace_at = test_env("XBOX360_TRACE_AT") ? std::strtoull(test_env("XBOX360_TRACE_AT"), nullptr, 0) : 0;
    if (trace_at)
        for (auto &c : threads) c.trace_from = ~0ull;
    // XBOX360_PC_HITS=pc,pc,... (up to 32) prints each time any thread reaches one, 10,000 lines a
    // thread at most (through the interpreter: set XBOX360_NO_CI=1).
    for (auto &c : threads) {
        c.hit_count = c.hits_left = 0;
        c.hits_seen.clear();
        // XBOX360_PC_HITS_UNIQUE=1: each (pc, lr, r3) printed once per thread.
        c.hits_unique = test_env("XBOX360_PC_HITS_UNIQUE") != nullptr;
    }
    hits_from = 0;
    if (const char *hits = test_env("XBOX360_PC_HITS")) {
        for (const char *at = hits; *at && threads[0].hit_count < threads[0].hit_pcs.size();) {
            char *end = nullptr;
            const u64 pc = std::strtoull(at, &end, 0);
            if (end == at) break;
            for (auto &c : threads) {
                c.hit_pcs[c.hit_count++] = pc;
                c.hits_left = 10000;
            }
            // XBOX360_PC_HITS_FROM=cycles: the cached interpreter runs until then, and the hits count
            // from there (run_cpu arms them).
            if (const char *from = test_env("XBOX360_PC_HITS_FROM")) {
                hits_from = std::strtoull(from, nullptr, 0);
                for (auto &c : threads) c.hits_left = 0;
            }
            at = *end == ',' ? end + 1 : end;
        }
    }
    mmu_trace = test_env("XBOX360_MMU_TRACE") != nullptr;
    irq_latency = test_env("XBOX360_IRQ_LATENCY") != nullptr;
    sata_trace = test_env("XBOX360_SATA_TRACE") != nullptr;
    audio_trace = test_env("XBOX360_AUDIO_TRACE") != nullptr;
    if (const char *n = test_env("XBOX360_AUDIO_EVENTS")) audio_events.assign(std::max(1, std::atoi(n)), audio_event{});
    watch_physical = watch_length = watch_printed = 0;
    if (const char *w = test_env("XBOX360_WATCH"); w && *w) {
        char *end = nullptr;
        watch_physical = std::strtoull(w, &end, 0);
        watch_length = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : 8;
    }
    census.clear();
    guest_patched = 0;
    host_calls_off = test_env("XBOX360_HOST_CALLS") && !std::strcmp(test_env("XBOX360_HOST_CALLS"), "0");
    host_calls_verify = test_env("XBOX360_HOST_CALLS") && !std::strcmp(test_env("XBOX360_HOST_CALLS"), "verify");
    pc_sample_from = test_env("XBOX360_PC_SAMPLE") ? std::strtoull(test_env("XBOX360_PC_SAMPLE"), nullptr, 0) : 0;
    hv_trace_from = test_env("XBOX360_HV_TRACE") ? std::max<u64>(1, std::strtoull(test_env("XBOX360_HV_TRACE"), nullptr, 0)) : 0;
    stop_at = test_env("XBOX360_STOP_AT") ? std::strtoull(test_env("XBOX360_STOP_AT"), nullptr, 0) : 0;
    // XBOX360_NO_PARK=1: threads in the idle loop spin through their slices, as before parking.
    idle_parking = test_env("XBOX360_NO_PARK") == nullptr;
    // XBOX360_THREADED=1: the fixed clock's threads on host threads in quanta (run_parallel).
    // Real time runs them free (run_free) unless XBOX360_THREADED=0.
    {
        const char *threaded_env = test_env("XBOX360_THREADED");
        threads_allowed = threaded_env && std::strcmp(threaded_env, "0") != 0;
        free_allowed = !threaded_env || std::strcmp(threaded_env, "0") != 0;
    }
    // XBOX360_TIMING and XBOX360_STATE_HASH choose the clock over the "Timing" option (applied at
    // power-on after this): before 2026-12-04 the option won, so runs asked for the fixed clock ran
    // real time from frame 0.
    timing_forced = test_env("XBOX360_TIMING") || test_env("XBOX360_STATE_HASH");
    if (const char *timing = test_env("XBOX360_TIMING")) real_time = std::strcmp(timing, "fixed") != 0;
    if (test_env("XBOX360_STATE_HASH") && real_time) {
        std::fprintf(stderr, "[xbox360] XBOX360_STATE_HASH: the fixed clock (state hashes compare only on it)\n");
        real_time = false;
    }
    {
        set_wait_ticks();
        // XBOX360_POLL_PARK=0: no poll park; XBOX360_POLL_CHECK_US (100) how often a parked thread looks at
        // its word, XBOX360_POLL_MOST_US (2000) its longest park. Set before any code is built (native code's
        // store-conditionals carry the wake's call only with it).
        {
            const char *pp = test_env("XBOX360_POLL_PARK");
            poll_park_allowed = real_time && !(pp && *pp == '0');
            const char *wl = test_env("XBOX360_WAIT_LOOPS");
            wait_loops_on = real_time && !(wl && *wl == '0');
            wait_parked.store(0, std::memory_order_relaxed);
            for (auto &l : wait_lines) l.store(0, std::memory_order_relaxed);
            for (auto &k : wait_samples) k = {};
            wait_look_at = wait_pc = wait_delay = wait_parks = wait_ticks = wait_looks = {};
            wait_tries = {};
            wait_from_ask = {};
            wait_at_site = {};
            wait_quiet_until = {};
            wait_quiet_shift = {};
            for (auto &at : wait_parked_at) at.store(0, std::memory_order_relaxed);
            wait_touched.store(0, std::memory_order_relaxed);
            wait_round_at = 0;
            wait_counts.clear();
            wait_refusals.clear();
            // RAM is fresh: the loops' own calls went with it.
            wait_site_count.store(0, std::memory_order_relaxed);
            for (wait_site &k : wait_sites) {
                k.ea = 0, k.physical = k.displaced = 0;
                k.steps.store(0, std::memory_order_relaxed);
                for (auto *n : {&k.hits, &k.parks, &k.ticks, &k.ticks_then}) n->store(0, std::memory_order_relaxed);
                k.retired.store(false, std::memory_order_relaxed);
            }
            poll_parked.store(0, std::memory_order_relaxed);
            apply_poll_park();
            free_hold.store(false, std::memory_order_relaxed);
            held_threads.store(0, std::memory_order_relaxed);
            for (auto &w : poll_watch) w.store(~0ull, std::memory_order_relaxed);
            poll_yield_at = poll_yield_sp = poll_parks = poll_park_ticks = poll_changed = poll_timeouts = {};
            poll_physical = poll_initial = poll_limit = {};
            poll_bytes = poll_site_of = {};
            poll_parks_seen = poll_park_ticks_seen = {};
            poll_store_wakes.store(0, std::memory_order_relaxed);
            poll_count.store(0, std::memory_order_relaxed);
            const std::lock_guard held(poll_lock);
            poll_looked.clear();
        }
        halt_report = real_time;
        yield_last = yield_sleeps = yield_sleep_ticks = {};
        yield_run = delay_run = {};
        delay_polls = delay_began = {};
        delay_parked = {};
        yield_parked.store(0, std::memory_order_relaxed);
        // XBOX360_PARK_US=n: a park's limit (default 1000 us); 0, no parks (set_wait_ticks). Real time only:
        // the fixed clock's code is left as it is, so its state hashes are unchanged.
        park_events.store(0, std::memory_order_relaxed);
        parked.store(0, std::memory_order_relaxed);
        park_seen = park_sleeps = park_quick = park_timeouts = park_ticks = {};
        park_sites.store(0, std::memory_order_relaxed);
        barrier_count.store(0, std::memory_order_relaxed);
        {
            const std::lock_guard catching(catcher_lock);
            catcher = {};
        }
        for (auto *n : {&barriers_met, &barriers_alone, &barriers_waited, &barriers_late}) n->store(0, std::memory_order_relaxed);
        barrier_since.fill(0);
    }
    rt_waits = rt_wait_ticks = 0;
    rt_stats_every = test_env("XBOX360_RT_STATS") ? std::strtoull(test_env("XBOX360_RT_STATS"), nullptr, 0) : 0;
    rt_stats_counter = rt_stats_machine = rt_stats_wait = 0;
    if (const char *hitch = test_env("XBOX360_HITCH_MS")) hitch_ns = std::strtoull(hitch, nullptr, 0) * 1'000'000ull;
    hitch_counter = hitch_lines = hitch_at = hitch_switch = hitch_fronts = 0;
    hitch_by_front = false;
    switch_at.store(0, std::memory_order_relaxed), switch_gap.store(0, std::memory_order_relaxed);
    rt_suspended = false;
    if (real_time) real_time_start();
    quantum = test_env("XBOX360_QUANTUM") ? std::max<u64>(1024, std::strtoull(test_env("XBOX360_QUANTUM"), nullptr, 0)) : 65536;
    park_stats_every = test_env("XBOX360_PARK_STATS") ? std::strtoull(test_env("XBOX360_PARK_STATS"), nullptr, 0) : 0;
    park_stats = {};
    park_skipped = park_from = 0;
    state_period = test_env("XBOX360_STATE_HASH") ? std::strtoull(test_env("XBOX360_STATE_HASH"), nullptr, 0) : 0;
    state_next = state_period;
    slice_log_from = slice_log_to = 0;
    gpu_trace_from = gpu_trace_to = 0;
    sync_resolves = test_env("XBOX360_SYNC_RESOLVES") != nullptr;
    // XBOX360_SYNC_RESOLVES=N (N above 1): from frame N on only (past a game's loading).
    sync_resolves_from = sync_resolves ? std::max<u64>(1, std::strtoull(test_env("XBOX360_SYNC_RESOLVES"), nullptr, 0)) : 0;
    if (sync_resolves_from <= 1) sync_resolves_from = 0;
    profile_stop();
    stall_stop();
    // XBOX360_LATE_LEAST=0 (a test switch): a late frame's turns not bounded by its least, as before 2026-12-23.
    late_least = !(test_env("XBOX360_LATE_LEAST") && test_env("XBOX360_LATE_LEAST")[0] == '0');
    stall_watch_ms = test_env("XBOX360_STALL_WATCH") ? std::strtoull(test_env("XBOX360_STALL_WATCH"), nullptr, 0) : 0;
    profile_from = profile_to = 0;
    profile_trigger.clear();
    tlb_census_from = tlb_census_to = 0;
    if (const char *e = test_env("XBOX360_TLB_CENSUS")) {
        char *end{};
        tlb_census_from = std::strtoull(e, &end, 0);
        tlb_census_to = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : tlb_census_from + 600;
    }
    if (const char *e = test_env("XBOX360_GUEST_PROFILE")) {
        char *end{};
        if (e[0] == '@') {
            // The file, then the window's length in frames: from and to set when it appears.
            const char *comma = std::strchr(e, ',');
            profile_trigger.assign(e + 1, comma ? comma : e + std::strlen(e));
            const u64 length = comma ? std::strtoull(comma + 1, &end, 0) : 600;
            profile_from = ~0ull - 1;
            profile_to = ~0ull - 1;
            profile_count = length;
        } else {
            profile_from = std::strtoull(e, &end, 0);
            profile_to = end && *end == ',' ? std::strtoull(end + 1, &end, 0) : profile_from + 600;
        }
        profile_us = end && *end == ',' ? std::max<u64>(10, std::strtoull(end + 1, nullptr, 0)) : 100;
    }
    gpu_trace_trigger.clear();
    if (const char *e = test_env("XBOX360_GPU_TRACE_FRAMES")) {
        char *end{};
        if (e[0] == '@') {
            const char *comma = std::strchr(e, ',');
            gpu_trace_trigger.assign(e + 1, comma ? comma : e + std::strlen(e));
            gpu_trace_count = comma ? std::strtoull(comma + 1, nullptr, 0) : 1;
            gpu_trace_from = gpu_trace_to = ~0ull - 1; // off till the file appears
        } else {
            gpu_trace_from = std::strtoull(e, &end, 0);
            gpu_trace_to = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : gpu_trace_from + 1;
        }
    }
    xenos_gpu.cp.tracing.store(!gpu_trace_to, std::memory_order_relaxed);
    // XBOX360_DUMP=path[,first frame[,frames]]: the draw packets dumped (xenos_dump.h) for xenos-replay.
    xenos_gpu.cp.frame.store(0, std::memory_order_relaxed);
    xenos_gpu.cp.dumper.reset();
    if (const char *e = test_env("XBOX360_DUMP")) {
        auto d = std::make_unique<XENOS::dump_writer>();
        std::string error;
        if (d->open(e, XENOS::REG::REGISTER_COUNT, error)) {
            std::fprintf(stderr, "[xbox360] dumping draws to %s\n", d->path.c_str());
            xenos_gpu.cp.dumper = std::move(d);
        } else {
            std::fprintf(stderr, "[xbox360] %s\n", error.c_str());
        }
    }
    if (const char *e = test_env("XBOX360_SLICE_LOG")) {
        char *end{};
        slice_log_from = std::strtoull(e, &end, 0);
        slice_log_to = end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : ~0ull;
    }
    ci.invalidate_all();
    ci.stats = {};
    ci_enabled = ram_in_layer && !test_env("XBOX360_NO_CI");
    ci.verify = test_env("XBOX360_CI_VERIFY") != nullptr;
    ci.key_stats = test_env("XBOX360_KEY_STATS") != nullptr;
    // The JIT (X360_PPC_JIT_DESIGN.md): on wherever the CI runs and the host gives a code pool;
    // XBOX360_NO_JIT=1 leaves the CI alone (to check one against the other).
    ci.jit = test_env("XBOX360_NO_JIT") == nullptr && !ci.verify;
    // XBOX360_JIT_CENSUS=1: native code counts what it runs (printed with the CI's counters).
    ci.census = test_env("XBOX360_JIT_CENSUS") != nullptr;
    ci.exit_census = test_env("XBOX360_EXIT_CENSUS") != nullptr;
    // XBOX360_GUEST_PROFILE: blocks keep PPC::core::profile_pc (from the start: native code is
    // built with the stores or without).
    ci.profile = test_env("XBOX360_GUEST_PROFILE") != nullptr;
    // XBOX360_JIT_NO_TRACES=1: native code a block at a time, as before traces (to bisect).
    ci.traces = test_env("XBOX360_JIT_NO_TRACES") == nullptr;
    // The spin hint's delay. On the console or r31,r31,r31 gives the thread's core up for 16 cycles (5 ns), and the spin
    // counts around it were chosen with that in every round; in native code it cost nothing, a round of
    // RtlEnterCriticalSection's counted spin took ~3 ns where the console's takes ~8, and the lock was seldom won before
    // the count ran out: then an event wait, the dispatcher's lock twice and an IPI for each miss (Rise of the Tomb
    // Raider's ridge: 79-85% of pictures at two refreshes; with the delay 93-94%, half the IPIs, the dispatcher spinlock's
    // waits a quarter). As many host pauses as come nearest SPIN_HINT_NS, one at least (one is 19 ns on Zen 2, ~43 on
    // Intel since Skylake, ~3 before); 64 made the main thread spin a tenth of its time away. XBOX360_SPIN_PAUSE=n: that
    // many (0: none, as before).
    {
        constexpr double SPIN_HINT_NS = 20;
        const double one = host_pause_ns();
        ci.spin_pause = one > 0 ? static_cast<u32>(std::clamp(std::lround(SPIN_HINT_NS / one), 1l, 64l)) : 0;
        if (const char *n = test_env("XBOX360_SPIN_PAUSE")) ci.spin_pause = static_cast<u32>(std::min<unsigned long>(std::strtoul(n, nullptr, 10), 64));
        static bool said = false;
        if (!said && one > 0) {
            said = true;
            std::fprintf(stderr, "[xbox360] spin hints: %u host pause%s each (one takes %.1f ns here)\n", ci.spin_pause, ci.spin_pause == 1 ? "" : "s", one);
        }
    }
    // Compiled where each block is built, on the running thread (for checking), or queued for the
    // workers (the default). XBOX360_JIT_SYNC=hot: where the default compiles (hot entries, traces),
    // but at once on the running thread (the bench's mode).
    ci.jit_sync = test_env("XBOX360_JIT_SYNC") != nullptr;
    ci.jit_sync_hot = ci.jit_sync && !std::strcmp(test_env("XBOX360_JIT_SYNC"), "hot");
    ci.wake_worker = [](void *opaque) { static_cast<core *>(opaque)->wake_compiler(); };
    ci.wake_opaque = this;
    for (auto &c : threads) c.census = test_env("XBOX360_CENSUS") ? &census : nullptr;
    xlat_enabled = test_env("XBOX360_NO_XLAT_CACHE") == nullptr;
    xlat = {};
    ++xlat_epoch;
    mapping_changes = 0;
    generation_causes = {};
    hid6_seen = 0;
    kernel_seen = kernel_runs = false;
    xenos_gpu.connect(ram, RAM_SIZE);
    xenos_gpu.machine = this;
    xenos_gpu.surface_written = [](void *m, u32 address, bool changed) { static_cast<core *>(m)->note_flip(address, changed, false); };
    xenos_gpu.cp.swap_machine = this;
    xenos_gpu.cp.swap_resolved = [](void *m, u32 begin, u32 end, u64 serial) { return static_cast<core *>(m)->swap_resolved(begin, end, serial); };
    xenos_gpu.cp.swap_compose = [](void *m) { static_cast<core *>(m)->swap_compose(); };
    swaps = {};
    xenos_gpu.graphics_interrupt = [](void *m, char *why, size_t why_size) {
        return static_cast<core *>(m)->graphics_interrupt(why, why_size);
    };
    xenos_gpu.ana_write = [](void *m, u32 reg, u32 value) {
        auto &smc = static_cast<core *>(m)->smc;
        smc.ana[reg] = value;
        smc.ana_written[reg] = true;
        report_unmodelled("xbox360 SMC", "ANA register written (through XDVO): kept, no video output modelled (register)", reg);
    };
    xenos_gpu.interrupt = [](void *m, u32 mask, char *why, size_t why_size) {
        return static_cast<core *>(m)->gpu_interrupt(mask, why, why_size);
    };
    // Marking pages kept revokes them from the CPUs' mappings (the VM's tables): from the command processor's host
    // thread, an errand (in_gpu_vcpu); unmarking only clears bits.
    xenos_gpu.kept_pages = [](void *m, u32 begin, u32 end, bool on) {
        auto &k = *static_cast<core *>(m);
        if (!on || !k.gpu_errands_now()) return k.mark_kept(begin, end, on);
        k.in_gpu_vcpu(+[](const u64 *a) {
            reinterpret_cast<core *>(a[0])->mark_kept(static_cast<u32>(a[1]), static_cast<u32>(a[2]), true);
            return true;
        }, reinterpret_cast<u64>(&k), begin, end);
    };
    xenos_gpu.kept_page = [](void *m, u32 physical) { return static_cast<core *>(m)->kept_page(physical); };
    xenos_gpu.page_story = [](void *m, u32 physical, char *out, size_t size) { static_cast<core *>(m)->page_story(physical, out, size); };
    xenos_gpu.keep_pages = [](void *m, u32 begin, u32 end, u64 serial, std::vector<u32> *taken) {
        auto &k = *static_cast<core *>(m);
        if (!k.gpu_errands_now()) return k.mark_kept(begin, end, true, serial, taken);
        k.errand_taken.clear();
        k.in_gpu_vcpu(+[](const u64 *a) {
            auto *c = reinterpret_cast<core *>(a[0]);
            c->mark_kept(static_cast<u32>(a[1]), static_cast<u32>(a[1] >> 32), true, a[2], a[3] ? &c->errand_taken : nullptr);
            return true;
        }, reinterpret_cast<u64>(&k), begin | (u64{end} << 32), serial, taken != nullptr);
        if (taken) taken->insert(taken->end(), k.errand_taken.begin(), k.errand_taken.end());
    };
    xenos_gpu.take_back = [](void *m, u32 begin, u32 end) { return static_cast<core *>(m)->take_back(begin, end); };
    xenos_gpu.cp.port.kept_bits = kept_bits.data();
    xenos_gpu.cp.port.kept_serials = kept_serials.data();
    XENOS::set_kept_bits(kept_bits.data());
    xenos_gpu.memory_written = [](void *m) {
        static_cast<core *>(m)->park_event_sources[0].fetch_add(1, std::memory_order_relaxed);
        static_cast<core *>(m)->note_event();
        static_cast<core *>(m)->wait_gpu_wrote();
    };
    boot_stand_in();
}
