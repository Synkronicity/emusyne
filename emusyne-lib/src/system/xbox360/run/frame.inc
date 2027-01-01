// The cycles published first, then whether it is idle: the credit's publication clears the mark
// before it publishes the cycles, so this can miss a credit for an instant (the next look has it)
// but never counts one twice.
u64 core::rt_tally(u32 t, u64 now) {
    const u64 cycles = perf_cycles[t].load(std::memory_order_acquire);
    const u64 since = std::atomic_ref<u64>(tally_idle_since[t]).load(std::memory_order_acquire);
    if (!since || now <= since) return cycles;
    return cycles + mc_per_tick.floor(now - since);
}

u64 core::smt_both(u32 core_index, u64 now) {
    smt_core &k = smt[core_index];
    const std::lock_guard held(k.lock);
    return k.both_ticks + (k.both_since && now > k.both_since ? now - k.both_since : 0);
}

// The on-screen stats (perf_report): the game's pictures, a flip or a resolve into the buffer on
// screen; free running with the cycle tally, each thread's cycles (rt_tally: asleep credited at
// 3.2 GHz) and its capacity, 3.2 GHz of wall time less 1.6 GHz of its core's time with both its
// threads running.
bool core::get_perf(perf_report &out) {
    out = {};
    out.picture_counts = 2;
    out.pictures[0] = perf_flips.load(std::memory_order_relaxed);
    out.pictures[1] = xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed);
    out.frame_seq = shown_seq.load(std::memory_order_acquire);
    for (u32 i = 0; i < perf_report::FRAME_RING; ++i) out.frame_ms[i] = std::bit_cast<float>(shown_ms[i].load(std::memory_order_relaxed));
    if (host_clock.counter_hz) {
        const auto part = [&](const char *name, u64 ns) { out.host_part[out.host_parts++] = {name, ns}; };
        const auto ns_of = [&](u64 ticks) { return static_cast<u64>(static_cast<double>(ticks) / static_cast<double>(host_clock.counter_hz) * 1e9); };
        static constexpr const char *THREAD[THREADS] = {"t0", "t1", "t2", "t3", "t4", "t5"};
        for (u32 t = 0; t < THREADS; ++t) part(THREAD[t], ns_of(perf_run_ticks[t].load(std::memory_order_relaxed)));
        const u64 ring = xenos_gpu.cp.run_ticks.load(std::memory_order_relaxed), waits = xenos_gpu.cp.renderer_ticks.load(std::memory_order_relaxed);
        part("commands", ns_of(ring - std::min(ring, waits)));
        const auto &port = xenos_gpu.cp.renderer;
        u64 busy = 0, jobs = 0, queue = 0;
        if (port.times) port.times(port.context, busy, jobs, queue), part("render", busy);
        // (Counted only where asked for, XBOX360_RENDER_TIMES: else 0, which would read as an idle GPU.)
        if (const u64 gpu = port.gpu_busy ? port.gpu_busy(port.context) : 0) part("GPU", gpu);
    }
    if (!PPC::jit::cycle_tally || !free_running.load(std::memory_order_acquire) || !host_clock.counter_hz) return true;
    const u64 now = host_clock.counter(), hz = host_clock.counter_hz;
    const auto cycles_in = [&](u64 ticks, u64 rate) {
        return static_cast<u64>(static_cast<unsigned __int128>(ticks) * rate / hz);
    };
    const u64 whole = cycles_in(now, 3'200'000'000ull);
    out.threads = THREADS;
    for (u32 t = 0; t < THREADS; ++t) {
        out.thread[t].cycles = rt_tally(t, now);
        out.thread[t].capacity = whole - cycles_in(smt_both(t / 2, now), 1'600'000'000ull);
    }
    return true;
}

void core::profile_start() {
    // On the host (at EL1 the machine cannot start a thread, nor free what the sampler allocates).
    host_call(+[](void *self) {
        static_cast<core *>(self)->profile_begin();
        return 0;
    }, this);
}

void core::profile_stop() {
    if (!profile_thread.joinable()) return;
    host_call(+[](void *self) {
        static_cast<core *>(self)->profile_end();
        return 0;
    }, this);
}

void core::stall_start() {
    host_call(+[](void *self) {
        auto &m = *static_cast<core *>(self);
        m.stall_running.store(true, std::memory_order_release);
        m.stall_thread = std::thread([&m] {
            u64 seen = ~0ull, since = m.host_clock.counter(), said = 0;
            while (m.stall_running.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(250));
                const u64 now = m.host_clock.counter(), f = std::atomic_ref<u64>(m.frames).load(std::memory_order_relaxed);
                if (f != seen) {
                    seen = f, since = now, said = 0;
                    continue;
                }
                const u64 ms = (now - since) * 1000 / m.host_clock.counter_hz;
                if (ms < m.stall_watch_ms || (said && now - said < 5 * m.host_clock.counter_hz)) continue;
                said = now;
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[xbox360 stall] %s frame %llu has not ended for %llu ms\n", stamp, static_cast<unsigned long long>(f),
                             static_cast<unsigned long long>(ms));
                m.stall_report(now);
            }
        });
        return 0;
    }, this);
}

void core::stall_stop() {
    if (!stall_thread.joinable()) return;
    host_call(+[](void *self) {
        auto &m = *static_cast<core *>(self);
        m.stall_running.store(false, std::memory_order_release);
        m.stall_thread.join();
        return 0;
    }, this);
}

// A gap between the game's pictures of XBOX360_HITCH_MS or more, logged at the end of the display's frame the next came in: its
// wall-clock time and its length, from switch to switch by the host's clock. (Not from frame end to frame end: a game that
// switches just after the vertical blank would seem to come a refresh late, then a refresh early, with no picture late.) Then what
// was done from the frame's end after the picture before to this one's, whole refreshes: the machine's time, each thread's share of
// it running guest code and its speed (cycles emulated, asleep at 3.2 GHz), the time waiting idle or dropped behind the clock, and
// the render worker's time drawing, jobs, and hand-overs' waits for room in its queue.
void core::rt_hitch(u64 now) {
    const u64 at = switch_at.load(std::memory_order_acquire);
    const u64 fronts = xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed);
    const bool switched = at != hitch_switch;
    // A resolve into the surface shown is a picture only where no switch has come for a second.
    const bool resolved = !switched && fronts != hitch_fronts && (!at || (now > at && now - at > host_clock.counter_hz));
    if (!switched && !resolved) {
        // A stall that goes on: said every 5 s, so a hang shows before (or without) the next picture.
        const u64 seconds = hitch_counter && now > hitch_at ? (now - hitch_at) / host_clock.counter_hz : 0;
        if (seconds >= 5 && seconds / 5 > hitch_still && hitch_lines < 2000) {
            hitch_still = seconds / 5;
            ++hitch_lines;
            char stamp[16];
            wall_stamp(stamp);
            std::fprintf(stderr, "[xbox360 hitch] %s frame %llu: still no picture after %llu s\n", stamp,
                         static_cast<unsigned long long>(frames), static_cast<unsigned long long>(seconds));
            stall_report(now);
        }
        return;
    }
    hitch_still = 0;
    u64 busy = 0, jobs = 0, queue = 0;
    if (xenos_gpu.cp.renderer.times) xenos_gpu.cp.renderer.times(xenos_gpu.cp.renderer.context, busy, jobs, queue);
    const u64 gpu = xenos_gpu.cp.renderer.gpu_busy ? xenos_gpu.cp.renderer.gpu_busy(xenos_gpu.cp.renderer.context) : 0;
    const u64 ring = xenos_gpu.cp.run_ticks.load(std::memory_order_relaxed), ring_wait = xenos_gpu.cp.renderer_ticks.load(std::memory_order_relaxed);
    const double hz = static_cast<double>(host_clock.counter_hz);
    const u64 came = switched ? at : now;
    // (Taken only with its switch: one that comes between the two reads is said a frame later, not lost.)
    const u64 longest = switch_gap.exchange(0, std::memory_order_relaxed);
    const u64 ticks = switched && !hitch_by_front ? longest : came > hitch_at ? came - hitch_at : 0;
    const u64 gap = hitch_counter ? static_cast<u64>(static_cast<double>(ticks) / hz * 1e9) : 0;
    // XBOX360_HITCH_FROM=frame: none before it, and 20,000 lines in place of 2,000.
    static const u64 hitch_from = test_env("XBOX360_HITCH_FROM") ? std::strtoull(test_env("XBOX360_HITCH_FROM"), nullptr, 0) : 0;
    if (hitch_counter && gap >= hitch_ns && frames >= hitch_from && hitch_lines < (hitch_from ? 20000u : 2000u)) {
        ++hitch_lines;
        char stamp[16];
        wall_stamp(stamp);
        const double wall = static_cast<double>(now - hitch_counter) / hz;
        std::fprintf(stderr, "[xbox360 hitch] %s frame %llu: no picture for %.0f ms%s; in the %.0f ms of whole frames: machine %.0f ms, idle %.0f ms; render %.0f ms "
                             "busy, %llu jobs, %.0f ms queue waits, ring put off %llu times; threads busy/GHz",
                     stamp, static_cast<unsigned long long>(frames), static_cast<double>(gap) / 1e6, switched ? "" : " (by the frames' ends)", wall * 1e3, static_cast<double>(machine_cycles - hitch_machine) / 3.2e6,
                     static_cast<double>(rt_wait_ticks - hitch_wait) / hz * 1e3,
                     static_cast<double>(busy - hitch_render_busy) / 1e6, static_cast<unsigned long long>(jobs - hitch_render_jobs),
                     static_cast<double>(queue - hitch_render_queue) / 1e6,
                     static_cast<unsigned long long>(xenos_gpu.cp.backlog_holds.load(std::memory_order_relaxed) - hitch_holds));
        for (u32 t = 0; t < THREADS; ++t)
            std::fprintf(stderr, " t%u %.0f%%/%.1f", t,
                         100.0 * static_cast<double>(perf_run_ticks[t].load(std::memory_order_relaxed) - hitch_run[t]) / hz / std::max(wall, 1e-9),
                         PPC::jit::cycle_tally ? static_cast<double>(rt_tally(t, now) - hitch_cycles[t]) / std::max(wall, 1e-9) / 1e9 : 0.0);
        std::fprintf(stderr, "; GPU %.0f ms, ring %.0f ms (%.0f waiting for the renderer); %llu draws, the picture before %llu, %llu of a scene in a row; %.0f ms compiling guest code (%.0f of them blocks at their first run), %llu memory faults (%llu pages mapped)\n", static_cast<double>(gpu - hitch_gpu) / 1e6,
                     static_cast<double>(ring - hitch_ring) / hz * 1e3, static_cast<double>(ring_wait - hitch_ring_wait) / hz * 1e3,
                     static_cast<unsigned long long>(xenos_gpu.cp.draws_done.load(std::memory_order_relaxed) - hitch_draws), static_cast<unsigned long long>(hitch_draws_before),
                     static_cast<unsigned long long>(hitch_scene_run), static_cast<double>(ci.compile_ns.load(std::memory_order_relaxed) - hitch_compile) / 1e6,
                     static_cast<double>(ci.build_ns.load(std::memory_order_relaxed) - hitch_build) / 1e6,
                     static_cast<unsigned long long>(PPC::host_mmu::counters().faults - hitch_faults),
                     static_cast<unsigned long long>(PPC::host_mmu::counters().read_maps + PPC::host_mmu::counters().write_maps - hitch_maps));
    }
    {
        const u64 draws = xenos_gpu.cp.draws_done.load(std::memory_order_relaxed);
        hitch_scene_run = hitch_draws_before >= 150 ? hitch_scene_run + 1 : 0; // (the pictures before the one that ends here)
        hitch_compile = ci.compile_ns.load(std::memory_order_relaxed);
        hitch_build = ci.build_ns.load(std::memory_order_relaxed);
        const auto mmu = PPC::host_mmu::counters();
        hitch_faults = mmu.faults, hitch_maps = mmu.read_maps + mmu.write_maps;
        hitch_draws_before = draws - hitch_draws, hitch_draws = draws;
    }
    hitch_gpu = gpu;
    hitch_ring = ring;
    hitch_ring_wait = ring_wait;
    hitch_counter = now;
    hitch_at = came;
    hitch_switch = at;
    hitch_fronts = fronts;
    hitch_by_front = !switched;
    hitch_machine = machine_cycles;
    hitch_wait = rt_wait_ticks;
    hitch_render_busy = busy;
    hitch_render_jobs = jobs;
    hitch_render_queue = queue;
    hitch_holds = xenos_gpu.cp.backlog_holds.load(std::memory_order_relaxed);
    for (u32 t = 0; t < THREADS; ++t) {
        hitch_run[t] = perf_run_ticks[t].load(std::memory_order_relaxed);
        if (PPC::jit::cycle_tally) hitch_cycles[t] = rt_tally(t, now);
    }
}

u32 core::finish_frame() {
    // One frame of the display's: the machine runs to the start of the display's next frame
    // (xenos_gpu.frame_end_after), the schedule its vertical blanks fall on, at the programmed mode's
    // rate or the one set (NTSC's 60000/1001 Hz: 160,160,000 cycles every three frames). The
    // frontend's frame work and its pause happen here, at the frame's end; the frontend is told
    // the rate.
    const u64 period = xenos_gpu.frame_period.load(std::memory_order_acquire);
    if (period != frame_period_ran) {
        frame_period_ran = period;
        pios.display.display.set_fps(3.2e9 * static_cast<double>(period & 0xffff) / static_cast<double>(period >> 16));
    }
    const u64 at = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    run_to = xenos_gpu.frame_end_after(clock_runs_on && frame_at && frame_at < at ? frame_at : at);
    run_cpu(run_to > at ? run_to - at : 0);
    frame_at = run_to;
    run_to = 0;
    ++frames;
    xenos_gpu.cp.frame.store(frames, std::memory_order_relaxed);
    xenos_gpu.cp.picture_blanks.store(held_frame_limit(), std::memory_order_relaxed);
    if (xenos_gpu.cp.dumper) xenos_gpu.cp.dumper->frame_ended(frames);
    // XBOX360_RAM_DUMP_AT=trigger,path (a debugging aid): once the trigger file appears, RAM as this frame's end
    // leaves it written to path (once): a frame a watcher picks from the stills, the guest's and resolves' bytes.
    if (static const char *dump_at = test_env("XBOX360_RAM_DUMP_AT"); dump_at && ram) {
        static bool done = false;
        static const std::string trigger = std::string(dump_at).substr(0, std::string(dump_at).find(','));
        static const std::string out = std::string(dump_at).find(',') == std::string::npos ? std::string()
                                                                                         : std::string(dump_at).substr(std::string(dump_at).find(',') + 1);
        if (!done && !out.empty())
            if (FILE *t = std::fopen(trigger.c_str(), "rb")) {
                std::fclose(t);
                done = true;
                if (FILE *f = std::fopen(out.c_str(), "wb")) {
                    const size_t written = std::fwrite(ram, 1, RAM_SIZE, f);
                    std::fclose(f);
                    std::fprintf(stderr, "[xbox360] frame %llu: RAM written to %s (%zu bytes)\n", static_cast<unsigned long long>(frames), out.c_str(), written);
                }
            }
    }
    if (!title_fixes.empty() && frames == title_fixes_from + 7200 && !title_fixes_made.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[xbox360] title %08X: none of its fixes is in its code two minutes after its disc came: another version of it, or that code has not run\n", disc_title_id);
    if (test_env("XBOX360_TRAP")) arm_traps();
    // XBOX360_DROP_AT=frame,address (a test's): the native code that holds the instruction there dropped once, as where the machine
    // puts a call of its own into the guest's code; the word stays. (What a wait loop found at a bad moment costs, at the same moment
    // in every run.)
    if (static const char *const drop = test_env("XBOX360_DROP_AT"); drop) {
        static bool dropped = false;
        const char *const comma = std::strchr(drop, ',');
        if (comma && !dropped && frames >= std::strtoull(drop, nullptr, 0)) {
            PPC::core *const was = running;
            if (!tls_cpu) running = &threads[0];
            const translation t = translate(std::strtoull(comma + 1, nullptr, 16), access::fetch);
            running = was;
            if (t.what == translation::kind::ram && t.physical + 4 <= RAM_SIZE) {
                dropped = true;
                ci.invalidate_word(static_cast<u32>(t.physical));
                std::fprintf(stderr, "[xbox360] frame %llu: the native code of %s dropped (XBOX360_DROP_AT)\n", static_cast<unsigned long long>(frames), comma + 1);
            }
        }
    }
    // XBOX360_PEEK=frame,address:bytes[,address:bytes...] (a debugging aid): at that frame's end each range of guest virtual
    // memory, translated as thread 0 sees it, written to XBOX360_PEEK_DIR (or the working folder) as <address>.bin, to read
    // the code a back chain names (big-endian words, as RAM holds them). A word that does not translate is written as zero
    // (offsets kept). A frame of "trap" peeks at the end of the frame in which XBOX360_TRAP's first reported hit came.
    if (static const char *peek = test_env("XBOX360_PEEK"); peek && ram) {
        static bool done = false;
        static const u64 at = std::strtoull(peek, nullptr, 0);
        if (!done && frames >= (peek[0] == 't' ? trap_hit_frame : at)) {
            done = true;
            const char *dir = test_env("XBOX360_PEEK_DIR");
            PPC::core *was = running;
            if (!tls_cpu) running = &threads[0];
            for (const char *p = std::strchr(peek, ','); p; p = std::strchr(p + 1, ',')) {
                char *end{};
                const u64 ea = std::strtoull(p + 1, &end, 16);
                const u64 bytes = end && *end == ':' ? std::strtoull(end + 1, nullptr, 0) : 0x400;
                std::vector<u8> out;
                u64 missing = 0;
                for (u64 a = ea; a < ea + bytes; a += 4) {
                    // Through the page table as the guest's code sees it (its MSR's IR, which a frame's end finds set
                    // more often than DR), then the data side's page walk for pages that refuse a fetch (no-execute data).
                    translation tr = translate(a, access::fetch);
                    if (tr.what == translation::kind::fault) {
                        PPC::core::segment seg;
                        PPC::core::tlb_hit hit;
                        if (cpu().segment_lookup(a, false, seg) && cpu().tlb_translate(seg.vsid, a, seg.shift, false, hit))
                            tr.what = translation::kind::ram, tr.physical = hit.physical;
                    }
                    if (tr.what != translation::kind::ram || tr.physical + 4 > RAM_SIZE) {
                        out.insert(out.end(), 4, u8{0});
                        missing += 4;
                        continue;
                    }
                    out.insert(out.end(), ram + tr.physical, ram + tr.physical + 4);
                }
                if (missing == out.size()) out.clear();
                char path[600];
                std::snprintf(path, sizeof path, "%s%s%08llx.bin", dir ? dir : "", dir ? "/" : "", static_cast<unsigned long long>(ea));
                if (FILE *f = std::fopen(path, "wb")) {
                    std::fwrite(out.data(), 1, out.size(), f);
                    std::fclose(f);
                }
                std::fprintf(stderr, "[xbox360] frame %llu: peeked %zu bytes at %08llx (%llu not mapped)\n", static_cast<unsigned long long>(frames),
                             out.size(), static_cast<unsigned long long>(ea), static_cast<unsigned long long>(missing));
            }
            running = was;
        }
    }
    // XBOX360_POKE=frame,address:byte[,address:byte...] (a debugging aid, the write beside XBOX360_PEEK): at that frame's
    // end each byte is written to guest virtual memory, translated as thread 0 sees it: an experiment's "what if this
    // flag were set". Straight into RAM, past the write log: for a title's own data, not for what the GPU reads, and
    // not for code that has run (what the JIT compiled from the old bytes runs on: a loop patched at frame 3,000 that
    // had been running since 2,500 went on as it was).
    if (static const char *poke = test_env("XBOX360_POKE"); poke && ram) {
        static bool done = false;
        static const u64 at = std::strtoull(poke, nullptr, 0);
        if (!done && frames >= at) {
            done = true;
            PPC::core *was = running;
            if (!tls_cpu) running = &threads[0];
            for (const char *p = std::strchr(poke, ','); p; p = std::strchr(p + 1, ',')) {
                char *end{};
                const u64 ea = std::strtoull(p + 1, &end, 16);
                const u8 value = end && *end == ':' ? static_cast<u8>(std::strtoull(end + 1, nullptr, 0)) : u8{1};
                translation tr = translate(ea, access::read);
                if (tr.what == translation::kind::fault) {
                    PPC::core::segment seg;
                    PPC::core::tlb_hit hit;
                    if (cpu().segment_lookup(ea, false, seg) && cpu().tlb_translate(seg.vsid, ea, seg.shift, false, hit))
                        tr.what = translation::kind::ram, tr.physical = hit.physical;
                }
                const bool mapped = tr.what == translation::kind::ram && tr.physical < RAM_SIZE;
                const u8 before = mapped ? ram[tr.physical] : u8{0};
                if (mapped) ram[tr.physical] = value;
                std::fprintf(stderr, "[xbox360] frame %llu: poked %08llx: %02x -> %02x%s\n", static_cast<unsigned long long>(frames),
                             static_cast<unsigned long long>(ea), before, value, mapped ? "" : " (not mapped: nothing written)");
            }
            running = was;
        }
    }
    if (!profile_trigger.empty() && profile_from == ~0ull - 1)
        if (FILE *f = std::fopen(profile_trigger.c_str(), "rb")) {
            std::fclose(f);
            profile_from = frames + 1;
            profile_to = profile_from + profile_count;
        }
    if (!gpu_trace_trigger.empty() && gpu_trace_from == ~0ull - 1)
        if (FILE *f = std::fopen(gpu_trace_trigger.c_str(), "rb")) {
            std::fclose(f);
            gpu_trace_from = frames + 1;
            gpu_trace_to = gpu_trace_from + gpu_trace_count;
            std::fprintf(stderr, "[xbox360] GPU trace from frame %llu\n", static_cast<unsigned long long>(gpu_trace_from));
        }
    if (gpu_trace_to) xenos_gpu.cp.tracing.store(frames >= gpu_trace_from && frames < gpu_trace_to, std::memory_order_relaxed);
    if (stall_watch_ms && frames == 1 && !stall_thread.joinable()) stall_start();
    if (profile_to) {
        if (frames == profile_from) profile_start();
        if (frames == profile_to) profile_stop();
    }
    if (tlb_census_to) {
        if (frames == tlb_census_from) {
            // The census's stack walks read through the calling thread's translation.
            static core *census_machine;
            census_machine = this;
            PPC::tlb_census_peek = [](u64 ea, bool &ok) -> u32 {
                ok = false;
                core &m = *census_machine;
                const translation t = m.translate(ea, access::read);
                if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE || !m.ram) return 0;
                ok = true;
                const u8 *p = m.ram + t.physical;
                return u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3];
            };
            PPC::tlb_census_start();
        }
        if (frames == tlb_census_to) PPC::tlb_census_report();
    }
    // Resolves not waited for in real time; the fixed clock waits at each (its order exact).
    // XBOX360_SYNC_RESOLVES=1: waited for in real time too.
    xenos_gpu.cp.async_resolves.store(real_time && !(sync_resolves && frames >= sync_resolves_from), std::memory_order_relaxed);
    if (real_time && hitch_ns) rt_hitch(host_clock.counter());
    if (real_time && rt_stats_every && frames % rt_stats_every == 0) {
        const u64 now = host_clock.counter();
        // The yield sleeps' and parks' counts at the last stretch's end: taken at the first (which
        // prints nothing), so the first printed stretch counts its own, not those since power-on.
        static std::array<u64, THREADS> yield_ticks_seen{}, yield_sleeps_seen{}, park_ticks_seen{}, park_sleeps_seen{}, park_quick_seen{},
            park_out_seen{};
        if (!rt_stats_counter)
            for (u32 t = 0; t < THREADS; ++t) {
                yield_ticks_seen[t] = yield_sleep_ticks[t], yield_sleeps_seen[t] = yield_sleeps[t];
                park_ticks_seen[t] = park_ticks[t], park_sleeps_seen[t] = park_sleeps[t], park_quick_seen[t] = park_quick[t];
                park_out_seen[t] = park_timeouts[t];
            }
        if (rt_stats_counter) {
            const double wall = static_cast<double>(now - rt_stats_counter) / static_cast<double>(host_clock.counter_hz);
            const double machine = static_cast<double>(machine_cycles - rt_stats_machine) / 3.2e9;
            const double waited = static_cast<double>(rt_wait_ticks - rt_stats_wait) / static_cast<double>(host_clock.counter_hz);
            // The game's frames: the scan-out's surface changing (a flip), or a resolve into the surface
            // it shows (a game that copies each frame into one front buffer), a second of wall time.
            const double flips = static_cast<double>(perf_flips.load(std::memory_order_relaxed) - rt_stats_flips);
            const double fronts = static_cast<double>(xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed) - rt_stats_fronts);
            std::fprintf(stderr,
                         "[xbox360 real time] frame %llu: %.2f s wall, %.2f s machine (%.0f%%), %.2f s waiting idle; %.1f flips a second, "
                         "%.1f resolves into the front buffer\n",
                         static_cast<unsigned long long>(frames), wall, machine, 100.0 * machine / std::max(wall, 1e-9), waited,
                         flips / std::max(wall, 1e-9), fronts / std::max(wall, 1e-9));
            // XBOX360_SHOW_PA=ea[,ea...] (a debugging aid): each address's translation now, as thread 0 would make it (for
            // XBOX360_HW_WATCH, which takes physical addresses), and the doubleword there.
            if (const char *show = test_env("XBOX360_SHOW_PA"); show && *show && ram) {
                for (const char *p = show; *p;) {
                    char *end{};
                    const u64 ea = std::strtoull(p, &end, 16);
                    if (end == p) break;
                    // As each thread would make it (each core's TLB its own).
                    char line[512];
                    int at = std::snprintf(line, sizeof line, "[xbox360] show pa: %08llx:", static_cast<unsigned long long>(ea));
                    for (u32 t = 0; t < THREADS && at < static_cast<int>(sizeof line) - 48; ++t) {
                        PPC::core *was = running, *was_tls = tls_cpu;
                        running = tls_cpu = &threads[t];
                        const translation tr = translate(ea, access::read);
                        running = was, tls_cpu = was_tls;
                        if (tr.what == translation::kind::ram && tr.physical + 4 <= RAM_SIZE)
                            at += std::snprintf(line + at, sizeof line - at, " t%u %08llx=%02x%02x%02x%02x", t, static_cast<unsigned long long>(tr.physical),
                                                ram[tr.physical], ram[tr.physical + 1], ram[tr.physical + 2], ram[tr.physical + 3]);
                        else at += std::snprintf(line + at, sizeof line - at, " t%u none", t);
                    }
                    std::fprintf(stderr, "%s\n", line);
                    p = *end == ',' ? end + 1 : end;
                }
            }
            // The frame-time ring's pictures over the stretch (perf_report's, as the overlay's graph
            // takes them): how many, their mean and longest machine time.
            {
                const u64 seq = shown_seq.load(std::memory_order_acquire);
                const u64 n = std::min<u64>(seq - std::min(rt_stats_shown, seq), perf_report::FRAME_RING);
                double sum = 0, worst = 0;
                // And how many scan-outs each took (1, 2, 3, 4, 5 or more): a game presenting every nth vblank
                // never shows one in fewer (Far Cry 3's cage: 3, so 20 a second at most).
                u64 by[5]{};
                const u64 period = xenos_gpu.frame_period.load(std::memory_order_relaxed);
                const double scan_ms = static_cast<double>(period >> 16) / static_cast<double>(std::max<u64>(period & 0xffff, 1)) / 3.2e6;
                for (u64 i = seq - n; i < seq; ++i) {
                    const double ms = std::bit_cast<float>(shown_ms[i % perf_report::FRAME_RING].load(std::memory_order_relaxed));
                    sum += ms;
                    worst = std::max(worst, ms);
                    if (scan_ms > 0) ++by[std::min<u64>(4, static_cast<u64>(std::max(1.0, ms / scan_ms + 0.5)) - 1)];
                }
                if (n)
                    std::fprintf(stderr, "[xbox360 real time]   shown frames: %llu, mean %.1f ms, longest %.1f ms; by scan-outs: 1 %llu, 2 %llu, 3 %llu, 4 %llu, 5+ %llu\n",
                                 static_cast<unsigned long long>(n), sum / static_cast<double>(n), worst, static_cast<unsigned long long>(by[0]),
                                 static_cast<unsigned long long>(by[1]), static_cast<unsigned long long>(by[2]), static_cast<unsigned long long>(by[3]),
                                 static_cast<unsigned long long>(by[4]));
                rt_stats_shown = seq;
                // The hard disk's use over the stretch (disk_use).
                static u64 disk_was[6]{};
                const u64 disk_now[6] = {disk_used.commands[0].load(), disk_used.commands[1].load(), disk_used.sectors[0].load(),
                                         disk_used.sectors[1].load(), disk_used.accesses.load(), disk_used.ticks.load()};
                if (disk_now[4] != disk_was[4])
                    std::fprintf(stderr, "[xbox360 real time]   hard disk: %llu reads (%.1f MB), %llu writes (%.1f MB), %llu register accesses, %.1f ms in them\n",
                                 static_cast<unsigned long long>(disk_now[0] - disk_was[0]), (disk_now[2] - disk_was[2]) / 2048.0,
                                 static_cast<unsigned long long>(disk_now[1] - disk_was[1]), (disk_now[3] - disk_was[3]) / 2048.0,
                                 static_cast<unsigned long long>(disk_now[4] - disk_was[4]), 1e3 * static_cast<double>(disk_now[5] - disk_was[5]) / static_cast<double>(emu_rdtsc_hz()));
                std::copy(std::begin(disk_now), std::end(disk_now), std::begin(disk_was));
                static u64 disc_was[3]{};
                const u64 disc_now[3] = {disc_used.commands[0].load(), disc_used.sectors[0].load(), disc_used.ticks.load()};
                if (disc_now[0] != disc_was[0])
                    std::fprintf(stderr, "[xbox360 real time]   disc: %llu reads (%.1f MB), %.1f ms in them\n",
                                 static_cast<unsigned long long>(disc_now[0] - disc_was[0]), (disc_now[1] - disc_was[1]) / 2048.0,
                                 1e3 * static_cast<double>(disc_now[2] - disc_was[2]) / static_cast<double>(emu_rdtsc_hz()));
                std::copy(std::begin(disc_now), std::end(disc_now), std::begin(disc_was));
            }
            // Every way out of native code (and the cached interpreter's chains) into C a second, by why, and those that went on in place.
            if (ci_enabled) {
                static u64 ended_was[16]{}, stayed_was[16]{};
                static const char *const names[12] = {"none", "miss", "budget", "interp", "pc64", "stale", "hot", "guard", "ee", "event", "mode", "yield"};
                double all = 0;
                char text[2][400]{};
                for (u32 way = 0; way < 2; ++way) {
                    const u64 *const now = way ? ci.stats.went_on : ci.stats.chains_ended;
                    u64 *const was = way ? stayed_was : ended_was;
                    size_t used = 0;
                    for (u32 k = 0; k < 12; ++k) {
                        const double rate = static_cast<double>(now[k] - was[k]) / std::max(wall, 1e-9);
                        was[k] = now[k];
                        if (!way) all += rate;
                        if (rate >= 1 && used < sizeof text[way]) used += static_cast<size_t>(std::snprintf(text[way] + used, sizeof text[way] - used, " %s %.0f", names[k], rate));
                    }
                }
                static u64 modes_was = 0;
                const u64 modes_now = ci.stats.native_modes;
                std::fprintf(stderr, "[xbox360 real time]   left for C, a second: %.0f:%s; went on in place:%s; modes changed natively: %.0f\n", all, text[0],
                             text[1], static_cast<double>(modes_now - modes_was) / std::max(wall, 1e-9));
                modes_was = modes_now;
                if (ci.exit_census) {
                    static u64 ticks_was[2]{};
                    const u64 ticks_now[2] = {ci.stats.go_on_ticks, ci.stats.between_ticks};
                    const auto ms = [&](u32 k) { return 1e3 * static_cast<double>(ticks_now[k] - ticks_was[k]) / static_cast<double>(emu_rdtsc_hz()) / std::max(wall, 1e-9); };
                    std::fprintf(stderr, "[xbox360 real time]   that took, ms a second over the threads: going on in place %.1f, the loop between chains %.1f\n", ms(0), ms(1));
                    std::copy(std::begin(ticks_now), std::end(ticks_now), std::begin(ticks_was));
                }
            }
            // Queued work taken on the hosts that run guest threads (host_work_one): how much, and the longest one piece kept its
            // threads waiting.
            {
                static u64 count_was[THREADS]{}, ticks_was[THREADS]{};
                static double longest_ever = 0;
                static bool longest_ever_job = false;
                static u64 longest_ever_frame = 0;
                char text[400]{};
                size_t used = 0;
                for (u32 w = 0; w < THREADS; ++w) {
                    const u64 count = host_work_count[w].load(std::memory_order_relaxed), ticks = host_work_ticks[w].load(std::memory_order_relaxed);
                    const u64 most = host_work_longest[w].exchange(0, std::memory_order_relaxed);
                    const double longest = 1e3 * static_cast<double>(most >> 1) / static_cast<double>(host_clock.counter_hz);
                    if (count != count_was[w] && used < sizeof text)
                        used += static_cast<size_t>(std::snprintf(text + used, sizeof text - used, " %s %u: %llu, %.2f ms in all, the longest %.2f ms (a %s);", core_mode ? "core" : "thread", w,
                                                                  static_cast<unsigned long long>(count - count_was[w]),
                                                                  1e3 * static_cast<double>(ticks - ticks_was[w]) / static_cast<double>(host_clock.counter_hz), longest,
                                                                  most & 1 ? "shared job" : "compile"));
                    if (longest > longest_ever) longest_ever = longest, longest_ever_job = most & 1, longest_ever_frame = frames;
                    count_was[w] = count;
                    ticks_was[w] = ticks;
                }
                if (used)
                    std::fprintf(stderr, "[xbox360 real time]   queued work on the guest threads' hosts:%s the run's longest %.2f ms (a %s, by frame %llu)\n", text, longest_ever,
                                 longest_ever_job ? "shared job" : "compile", static_cast<unsigned long long>(longest_ever_frame));
                // What the three cores' turn-taking costs: each core's time in its turns less its threads' time in their runs.
                if (core_mode) {
                    static u64 turn_was[CORES]{}, turns_was[CORES]{}, run_was[THREADS]{};
                    char cost[300]{};
                    size_t at = 0;
                    for (u32 w = 0; w < CORES; ++w) {
                        const u64 turn = core_turn_ticks[w].load(std::memory_order_relaxed), turns = core_turns[w].load(std::memory_order_relaxed);
                        u64 run = 0;
                        for (u32 t = 2 * w; t < 2 * w + 2; ++t) {
                            const u64 now = perf_run_ticks[t].load(std::memory_order_relaxed);
                            run += now - run_was[t];
                            run_was[t] = now;
                        }
                        const double in_turns = static_cast<double>(turn - turn_was[w]), outside = std::max(0.0, in_turns - static_cast<double>(run));
                        const double n = static_cast<double>(turns - turns_was[w]);
                        if (at < sizeof cost)
                            at += static_cast<size_t>(std::snprintf(cost + at, sizeof cost - at, " core %u %.0f turns a second, %.2f ms a second outside their runs (%.0f ns a turn);", w,
                                                                    n / std::max(wall, 1e-9), 1e3 * outside / static_cast<double>(host_clock.counter_hz) / std::max(wall, 1e-9),
                                                                    n ? 1e9 * outside / static_cast<double>(host_clock.counter_hz) / n : 0.0));
                        turn_was[w] = turn;
                        turns_was[w] = turns;
                    }
                    std::fprintf(stderr, "[xbox360 real time]   the cores' turns:%s\n", cost);
                }
            }
            // XBOX360_BLOCK_COUNT=1: the instructions each thread got through, the share counted outside native code (what a device
            // access or a yield is charged as well as what is interpreted), and its speed while it ran.
            if (PPC::jit::block_count) {
                static u64 was[THREADS][3]{};
                double all = 0;
                std::fprintf(stderr, "[xbox360 real time]   guest instructions, M/s (cycles counted outside native code, waits and device accesses too; GHz while running):");
                for (u32 t = 0; t < THREADS; ++t) {
                    const u64 is[3] = {threads[t].cycles, threads[t].native_count, perf_run_ticks[t].load(std::memory_order_relaxed)};
                    const double ran = static_cast<double>(is[0] - was[t][0]), native = static_cast<double>(is[1] - was[t][1]);
                    const double seconds = static_cast<double>(is[2] - was[t][2]) / static_cast<double>(host_clock.counter_hz);
                    std::fprintf(stderr, " t%u %.0f (%.1f%%; %.2f)", t, ran / std::max(wall, 1e-9) / 1e6, ran > 0 ? 100.0 * (ran - native) / ran : 0.0,
                                 seconds > 0 ? ran / seconds / 1e9 : 0.0);
                    all += ran;
                    std::copy(std::begin(is), std::end(is), std::begin(was[t]));
                }
                std::fprintf(stderr, "; all %.0f\n", all / std::max(wall, 1e-9) / 1e6);
            }
            // The cycle tally: each thread's cycles emulated over the stretch (its instructions, each
            // device access at its cost, time asleep at the wall clock's rate), GHz of wall against
            // the Xenon's 3.2.
            if (PPC::jit::cycle_tally) {
                std::fprintf(stderr, "[xbox360 real time]   GHz (3.2 keeping up):");
                for (u32 t = 0; t < THREADS; ++t)
                    std::fprintf(stderr, " t%u %.2f", t, static_cast<double>(rt_tally(t, now) - rt_stats_cycles[t]) / std::max(wall, 1e-9) / 1e9);
                std::fprintf(stderr, "\n");
                // The cores' sharing: each thread's share of wall time running guest code (not parked
                // or asleep), each core's with both its threads running (each then has half the core,
                // 1.6 GHz), and each thread's speed against that capacity (the GUI's per-thread figure:
                // 3.2 GHz alone, 1.6 sharing; asleep counts as keeping up).
                const double hz = static_cast<double>(host_clock.counter_hz);
                std::fprintf(stderr, "[xbox360 real time]   SMT: busy");
                for (u32 t = 0; t < THREADS; ++t)
                    std::fprintf(stderr, " t%u %.0f%%", t,
                                 100.0 * static_cast<double>(perf_run_ticks[t].load(std::memory_order_relaxed) - rt_stats_run[t]) / hz / std::max(wall, 1e-9));
                std::fprintf(stderr, "; both busy");
                for (u32 k = 0; k < THREADS / 2; ++k)
                    std::fprintf(stderr, " c%u %.0f%%", k, 100.0 * static_cast<double>(smt_both(k, now) - rt_stats_both[k]) / hz / std::max(wall, 1e-9));
                std::fprintf(stderr, "; speed");
                const u64 whole = static_cast<u64>(static_cast<unsigned __int128>(now) * 3'200'000'000ull / host_clock.counter_hz);
                for (u32 t = 0; t < THREADS; ++t) {
                    const u64 capacity = whole - static_cast<u64>(static_cast<unsigned __int128>(smt_both(t / 2, now)) * 1'600'000'000ull / host_clock.counter_hz);
                    const double share = capacity > rt_stats_capacity[t] ? 100.0 * static_cast<double>(rt_tally(t, now) - rt_stats_cycles[t]) /
                                                                            static_cast<double>(capacity - rt_stats_capacity[t]) : 0.0;
                    std::fprintf(stderr, " t%u %.0f%%", t, share);
                }
                std::fprintf(stderr, "\n");
                // The chip's priority hints (three cores): of each thread's running time, the share at low and at high
                // priority, and its ms a second at low priority in turns whose sibling had work.
                if (core_mode) {
                    std::fprintf(stderr, "[xbox360 real time]   by the chip's priority hints:");
                    for (u32 t = 0; t < THREADS; ++t) {
                        u64 d[3], dw[3], all = 0;
                        for (u32 k = 0; k < 3; ++k) {
                            const u64 v = smt_ticks[t][k].load(std::memory_order_relaxed), vw = smt_wait_ticks[t][k].load(std::memory_order_relaxed);
                            d[k] = v - rt_stats_smt[t][k], dw[k] = vw - rt_stats_smt_wait[t][k];
                            rt_stats_smt[t][k] = v, rt_stats_smt_wait[t][k] = vw;
                            all += d[k];
                        }
                        std::fprintf(stderr, " t%u low %.0f%% high %.0f%% of %.0f ms a second, low with its sibling waiting %.1f ms;", t,
                                     all ? 100.0 * static_cast<double>(d[0]) / static_cast<double>(all) : 0.0,
                                     all ? 100.0 * static_cast<double>(d[2]) / static_cast<double>(all) : 0.0,
                                     1000.0 * static_cast<double>(all) / hz / std::max(wall, 1e-9),
                                     1000.0 * static_cast<double>(dw[0]) / hz / std::max(wall, 1e-9));
                    }
                    std::fprintf(stderr, "\n");
                }
                // The yield sleep: each thread's share of wall time in it, and its sleeps.
                if (yield_ticks || yield_now_ticks) {
                    auto &ticks_seen = yield_ticks_seen, &sleeps_seen = yield_sleeps_seen;
                    std::fprintf(stderr, "[xbox360 real time]   yield sleeps:");
                    for (u32 t = 0; t < THREADS; ++t) {
                        std::fprintf(stderr, " t%u %.0f%% (%llu)", t,
                                     100.0 * static_cast<double>(yield_sleep_ticks[t] - ticks_seen[t]) / hz / std::max(wall, 1e-9),
                                     static_cast<unsigned long long>(yield_sleeps[t] - sleeps_seen[t]));
                        ticks_seen[t] = yield_sleep_ticks[t];
                        sleeps_seen[t] = yield_sleeps[t];
                    }
                    std::fprintf(stderr, "\n");
                }
                // Poll parks: each thread's share of wall time in them, and their count.
                if (poll_park && poll_count.load(std::memory_order_relaxed)) {
                    std::fprintf(stderr, "[xbox360 real time]   poll parks:");
                    for (u32 t = 0; t < THREADS; ++t) {
                        std::fprintf(stderr, " t%u %.0f%% (%llu)", t,
                                     100.0 * static_cast<double>(poll_park_ticks[t] - poll_park_ticks_seen[t]) / hz / std::max(wall, 1e-9),
                                     static_cast<unsigned long long>(poll_parks[t] - poll_parks_seen[t]));
                        poll_park_ticks_seen[t] = poll_park_ticks[t];
                        poll_parks_seen[t] = poll_parks[t];
                    }
                    u64 changed = 0, timeouts = 0;
                    for (u32 t = 0; t < THREADS; ++t) changed += poll_changed[t], timeouts += poll_timeouts[t];
                    std::fprintf(stderr, "; %u sites; since the start %llu woken by a store-conditional, %llu by a change, %llu at the limit\n",
                                 poll_count.load(std::memory_order_relaxed),
                                 static_cast<unsigned long long>(poll_store_wakes.load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(changed), static_cast<unsigned long long>(timeouts));
                    for (u32 i = 0; i < poll_count.load(std::memory_order_relaxed); ++i) {
                        poll_site &p = poll_sites[i];
                        if (!p.parks.load(std::memory_order_relaxed)) continue;
                        std::fprintf(stderr, "[xbox360 real time]     site %u %08llx%s: %llu parks, %.1f s, ended by store %llu change %llu event %llu limit %llu, longest %.0f us\n",
                                     i, static_cast<unsigned long long>(p.ea), p.pure ? " (pure)" : "", static_cast<unsigned long long>(p.parks.load()),
                                     static_cast<double>(p.ticks.load()) / hz, static_cast<unsigned long long>(p.by_store.load()),
                                     static_cast<unsigned long long>(p.by_change.load()), static_cast<unsigned long long>(p.by_event.load()),
                                     static_cast<unsigned long long>(p.by_limit.load()), static_cast<double>(p.longest.load()) * 1e6 / hz);
                    }
                }
                // Parks (gpu_wait_park): each thread's share of wall time parked, its parks, those that
                // returned at once (an event since it last looked), and those its limit ended.
                if (park_most && park_sites.load(std::memory_order_relaxed)) {
                    auto &ticks_seen = park_ticks_seen, &sleeps_seen = park_sleeps_seen, &quick_seen = park_quick_seen, &out_seen = park_out_seen;
                    std::fprintf(stderr, "[xbox360 real time]   parked:");
                    for (u32 t = 0; t < THREADS; ++t) {
                        if (park_sleeps[t] == sleeps_seen[t] && park_quick[t] == quick_seen[t]) continue;
                        std::fprintf(stderr, " t%u %.0f%% (%llu parks, %llu at once, %llu to the limit)", t,
                                     100.0 * static_cast<double>(park_ticks[t] - ticks_seen[t]) / hz / std::max(wall, 1e-9),
                                     static_cast<unsigned long long>(park_sleeps[t] - sleeps_seen[t]),
                                     static_cast<unsigned long long>(park_quick[t] - quick_seen[t]),
                                     static_cast<unsigned long long>(park_timeouts[t] - out_seen[t]));
                        ticks_seen[t] = park_ticks[t];
                        sleeps_seen[t] = park_sleeps[t];
                        quick_seen[t] = park_quick[t];
                        out_seen[t] = park_timeouts[t];
                    }
                    std::fprintf(stderr, " (GPU writes: %llu read pointer, %llu packets', %llu late)",
                                 static_cast<unsigned long long>(xenos_gpu.cp.written_counts[0].load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(xenos_gpu.cp.written_counts[1].load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(xenos_gpu.cp.written_counts[2].load(std::memory_order_relaxed)));
                    std::fprintf(stderr, " (%llu events: %llu the GPU's memory writes, %llu ends of interrupt, %llu interrupts raised)\n",
                                 static_cast<unsigned long long>(park_events.load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(park_event_sources[0].load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(park_event_sources[1].load(std::memory_order_relaxed)),
                                 static_cast<unsigned long long>(park_event_sources[2].load(std::memory_order_relaxed)));
                }
            }
        }
        if (PPC::jit::cycle_tally) {
            const u64 whole = static_cast<u64>(static_cast<unsigned __int128>(now) * 3'200'000'000ull / host_clock.counter_hz);
            for (u32 t = 0; t < THREADS; ++t) {
                rt_stats_cycles[t] = rt_tally(t, now);
                rt_stats_run[t] = perf_run_ticks[t].load(std::memory_order_relaxed);
                rt_stats_capacity[t] = whole - static_cast<u64>(static_cast<unsigned __int128>(smt_both(t / 2, now)) * 1'600'000'000ull / host_clock.counter_hz);
            }
            for (u32 k = 0; k < THREADS / 2; ++k) rt_stats_both[k] = smt_both(k, now);
        }
        rt_stats_flips = perf_flips.load(std::memory_order_relaxed);
        rt_stats_fronts = xenos_gpu.cp.front_resolves.load(std::memory_order_relaxed);
        rt_stats_counter = now;
        rt_stats_machine = machine_cycles;
        rt_stats_wait = rt_wait_ticks;
    }
    // XBOX360_PC_SAMPLE=frame: from that frame on, each frame's end prints every thread that is not
    // in the kernel's idle loop (1888: 0x8005F2A0-0x8005F2C0; 17559: 0x8007588C), with its LR and
    // stack pointer. XBOX360_PC_SAMPLE_CHAIN=1 adds each one's back chain, read through that
    // thread's translation while it may be running (a test's: racy, its words may be stale).
    // XBOX360_PARK_STATS=N: every N frames, each thread's slices run and parked, and the machine time
    // skipped with every thread parked.
    if (park_stats_every && frames % park_stats_every == 0) {
        std::fprintf(stderr, "[xbox360 park] frame %llu: skipped %.1f%%;", static_cast<unsigned long long>(frames),
                     100.0 * static_cast<double>(park_skipped) / static_cast<double>(machine_cycles - park_from));
        for (u32 t = 0; t < THREADS; ++t)
            std::fprintf(stderr, " t%u %llu/%llu", t, static_cast<unsigned long long>(park_stats[t].ran),
                         static_cast<unsigned long long>(park_stats[t].ran + park_stats[t].parked));
        std::fprintf(stderr, " (slices run/started)\n");
        park_stats = {};
        park_skipped = 0;
        park_from = machine_cycles;
    }
    if (hv_trace_from && frames >= hv_trace_from)
        for (auto &c : threads) c.hv_trace = true;
    if (pc_sample_from && frames >= pc_sample_from) {
        static const bool chain = test_env("XBOX360_PC_SAMPLE_CHAIN") != nullptr;
        for (auto &c : threads)
            if ((c.regs.pc < 0x8005f2a0 || c.regs.pc > 0x8005f2c0) && c.regs.pc != 0x8007588c) {
                std::fprintf(stderr, "[xbox360 sample] frame %llu thread %u pc %08llx lr %08llx r1 %08llx\n", static_cast<unsigned long long>(frames),
                             c.regs.pir, static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.lr),
                             static_cast<unsigned long long>(c.regs.gpr[1]));
                if (chain) {
                    PPC::core *const was = tls_cpu;
                    tls_cpu = &c;
                    print_back_chain(c.regs.gpr[1]);
            print_stack_code_words(c.regs.gpr[1]);
                    tls_cpu = was;
                }
            }
    }
    // Free running, the threads write the GPU's registers meanwhile: scan_out reads them under the
    // machine's lock and draws the picture after it (XBOX360_SCAN_OUT_LOCKED=1: all of it locked).
    static const bool locked = test_env("XBOX360_SCAN_OUT_LOCKED") != nullptr;
    auto &display = pios.display.display;
    // Free running, the picture is drawn by a pool job (a parked worker's, or the machine thread's
    // if none took it by the next frame's end): drawing it on the machine thread held the timeline
    // back (with the threads' own decrementers, 81% of real time against 100% without the drawing).
    // The frontend shows the buffer not being drawn (active_draw_buffer ^ 1): flipped when the
    // job is done, so it sees a picture a frame late, never a half-drawn one.
    // XBOX360_SCAN_OUT_SYNC=1: drawn here, as before.
    static const bool sync = test_env("XBOX360_SCAN_OUT_SYNC") != nullptr;
    if (free_running.load(std::memory_order_acquire) && pool.started && !sync && !locked) {
        // The last picture still being drawn: shown when done, this frame's not drawn (the machine
        // thread does not wait for it). Untaken for four frames (every worker busy): drawn here.
        if (scan_busy.load(std::memory_order_acquire)) {
            if (scan_taken.load(std::memory_order_acquire) || ++scan_waited < 4) return display.active_draw_buffer;
            while (scan_busy.load(std::memory_order_acquire))
                if (!work_one()) emu_cpu_relax();
        }
        if (scan_started) display.active_draw_buffer ^= 1;
        scan_started = true;
        scan_waited = 0;
        scan_taken.store(false, std::memory_order_relaxed);
        scan_busy.store(true, std::memory_order_release);
        submit_shared([this] {
            scan_taken.store(true, std::memory_order_release);
            scan_out();
            scan_busy.store(false, std::memory_order_release);
        });
        return display.active_draw_buffer;
    }
    // Not free running: any job still drawing finished first.
    while (scan_busy.load(std::memory_order_acquire))
        if (!work_one()) emu_cpu_relax();
    if (scan_started) {
        // The last job's picture shown, as the flip after it would have.
        display.active_draw_buffer ^= 1;
        scan_started = false;
    }
    if (locked) {
        const machine_guard guard(*this);
        scan_out();
    } else scan_out();
    display.active_draw_buffer ^= 1;
    return display.active_draw_buffer;
}
