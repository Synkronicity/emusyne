void core::print_host_calls() const {
    if (!host_sha_updates && !host_sha_transforms && !host_call_fallbacks) return;
    std::fprintf(stderr, "[xbox360] host calls: SHA-1 %llu updates of %.1f MB, %llu blocks; %llu left to the guest's code\n",
                 static_cast<unsigned long long>(host_sha_updates.load()), static_cast<double>(host_sha_bytes.load()) / 1e6,
                 static_cast<unsigned long long>(host_sha_transforms.load()), static_cast<unsigned long long>(host_call_fallbacks.load()));
}

void core::free_stop() {
    if (!free_running.exchange(false, std::memory_order_acq_rel)) return;
    if (microsleep_ticks && std::any_of(microsleeps.begin(), microsleeps.end(), [](u64 n) { return n != 0; })) {
        std::fprintf(stderr, "[xbox360] microsleeps (XBOX360_MICROSLEEP_US) by thread:");
        for (u32 t = 0; t < THREADS; ++t) std::fprintf(stderr, " %llu", static_cast<unsigned long long>(microsleeps[t]));
        std::fprintf(stderr, "\n");
    }
    // A picture still being drawn by a worker: finished (or taken here) before the threads stop.
    while (scan_busy.load(std::memory_order_acquire))
        if (!work_one()) emu_cpu_relax();
    for (u32 t = 1; t < THREADS; ++t) free_wake(t);
    if (device_thread) free_wake(DEVICE);
    if (gpu_thread) free_wake(GPUT);
    // The audio's millisecond still queued: done here (its job, when a thread runs it, finds it done).
    audio_work();
    // A guest the VM left mid-run (g_guest_abandoned): its threads inside never come back, and may hold
    // the machine's locks, so it is not waited for, and what takes those locks below is skipped (its
    // close had waited here for ever, 2026-12-12).
    const auto abandoned = [] { return g_guest_abandoned && g_guest_abandoned(); };
    if (g_cpu_workers.start)
        while (free_inside.load(std::memory_order_acquire) && !abandoned()) g_cpu_workers.sleep(g_cpu_workers.host);
    else if (g_guest_abandoned)
        while (free_inside.load(std::memory_order_acquire) && !abandoned()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
    else
        for (u32 n; (n = free_inside.load(std::memory_order_acquire));) free_inside.wait(n, std::memory_order_acquire);
    if (abandoned()) {
        std::fprintf(stderr, "[xbox360] free running stopped with the guest left mid-run (%s): %u threads not waited for, the rest of "
                             "the stop skipped\n", g_guest_abandoned(), free_inside.load(std::memory_order_relaxed));
        threaded = false;
        ci.shared = false;
        ci.free_running = false;
        return;
    }
    // The shared jobs still queued or running (a held hard disk transfer: advance_machine), done while the machine's lock is
    // one: below, `threaded` off, a guard takes none, and what follows a stop may be the drive's own end.
    while (work.unfinished.load(std::memory_order_acquire))
        if (!work_one()) emu_cpu_relax();
    // A write pointer posted after the device thread's last turn: its ring run here.
    if (device_thread && xenos_gpu.cp.has_posted()) {
        char why[200];
        const gpu_guard held(*this);
        if (!xenos_gpu.cp.run_posted(why, sizeof why)) {
            const machine_guard guard(*this);
            cpu().stop("%s", why);
        }
    }
    if (g_cpu_workers.start && (timer_at[0] || core_timer_at[0])) {
        host_clock.disarm();
        timer_at[0] = 0;
        core_timer_at[0] = 0;
    }
    if (dec_local) {
        g_jit_guards.timer_events = false;
        for (auto &c : threads) {
            c.stop_live_dec();
            c.mem.dec_written = nullptr;
            c.irq_pending = c.irq_priority = nullptr;
            c.irq_counts = nullptr;
        }
        dec_local = false;
    }
    for (auto &c : threads) c.mem.time_base = nullptr;
    threaded = false;
    ci.shared = false;
    // Free running's native code keeps no budget: none of it may run on the fixed clock (as free
    // running's start dropped the fixed clock's). Dropped when the fixed clock next runs (run_cpu),
    // so the census's counts survive a stop at the end.
    free_code_left = ci.free_layouts();
    ci.free_running = false;
    ci.collect();
    free_dead = 0;
    iic.hold_ipis = true;
    if (ci.exit_census) ci.print_exit_census(); // (also at the end: the periodic block is the cycle tally's)
    std::fprintf(stderr, "[xbox360] free running stopped at %llu machine cycles (%llu kicks); the audio's milliseconds: %llu by the shared jobs' threads, %llu by the compile thread, %llu by the timeline's\n",
                 static_cast<unsigned long long>(machine_cycles), static_cast<unsigned long long>(free_kicks.load()),
                 static_cast<unsigned long long>(audio_by[AUDIO_BY_JOB].load()), static_cast<unsigned long long>(audio_by[AUDIO_BY_COMPILER].load()),
                 static_cast<unsigned long long>(audio_by[AUDIO_BY_TIMELINE].load()));
    {
        const auto ms = [&](u32 k) { return static_cast<double>(audio_longest[k]) * 1e3 / static_cast<double>(host_clock.counter_hz); };
        std::fprintf(stderr, "[xbox360] the audio's longest millisecond: the decoder's lock %.2f ms, decoding %.2f, the audio's lock %.2f, playing %.2f\n", ms(0), ms(1), ms(2), ms(3));
    }
    if (const u64 n = ipi_writes.load()) std::fprintf(stderr, "[xbox360] IPIs written: %llu, %.0f host ticks each\n",
                                                      static_cast<unsigned long long>(n), static_cast<double>(ipi_ticks.load()) / static_cast<double>(n));
    hw_watch_report();
    std::fprintf(stderr, "[xbox360] clock interrupts: %llu milliseconds passed, %llu of their interrupts made up after a late step, %llu still owed\n",
                 static_cast<unsigned long long>(smc.elapsed_ms), static_cast<unsigned long long>(smc.clock_made_up),
                 static_cast<unsigned long long>(smc.clock_owed));
    if (smc.replies_behind || !smc.replies.empty())
        std::fprintf(stderr, "[xbox360] SMC replies that waited behind another: %llu; not taken yet: %zu\n",
                     static_cast<unsigned long long>(smc.replies_behind), smc.replies.size());
    for (const auto &[what, l] : {std::pair{"milliseconds", late_ms}, std::pair{"vertical blanks", late_blank},
                                  std::pair{"thread, awake for a millisecond", late_rise}, std::pair{"waits for the machine's lock", late_lock},
                                  std::pair{"audio milliseconds, begun after they were queued", late_audio}})
        if (l.count)
            std::fprintf(stderr, "[xbox360] the clock's %s: %llu, %.3f ms late on average, %llu over 1 ms, %llu over 5 ms, the worst %.2f ms (frame %llu)\n", what,
                         static_cast<unsigned long long>(l.count), l.total / 3.2e6 / l.count, static_cast<unsigned long long>(l.over_1ms),
                         static_cast<unsigned long long>(l.over_5ms), l.worst / 3.2e6, static_cast<unsigned long long>(l.worst_frame));
    std::fprintf(stderr, "[xbox360] vertical blanks raised with the last one not acknowledged yet: %llu; interrupts taken in the middle of a wait for the GPU: %llu; "
                         "display events sent while another thread held the machine's lock: %llu\n",
                 static_cast<unsigned long long>(xenos_gpu.vblanks_unseen), static_cast<unsigned long long>(gave_way.load()), static_cast<unsigned long long>(blanks_ahead));
    if (const u64 n = turns_passed.load())
        std::fprintf(stderr, "[xbox360] waits for the GPU's copies that gave the core's turn to its other thread: %llu, ms parked by thread %.0f %.0f %.0f %.0f %.0f %.0f\n",
                     static_cast<unsigned long long>(n), take_park_ticks[0] * 1e3 / host_clock.counter_hz, take_park_ticks[1] * 1e3 / host_clock.counter_hz,
                     take_park_ticks[2] * 1e3 / host_clock.counter_hz, take_park_ticks[3] * 1e3 / host_clock.counter_hz, take_park_ticks[4] * 1e3 / host_clock.counter_hz,
                     take_park_ticks[5] * 1e3 / host_clock.counter_hz);
    std::fprintf(stderr, "[xbox360] those over 1 ms, by the lock's holder: threads 0-5 %llu %llu %llu %llu %llu %llu, others %llu; waits for the GPU's copies: %.0f ms for their pages, %.0f for the GPU's lock, %.0f in the release\n",
                 (unsigned long long)late_lock_owner[0], (unsigned long long)late_lock_owner[1], (unsigned long long)late_lock_owner[2], (unsigned long long)late_lock_owner[3],
                 (unsigned long long)late_lock_owner[4], (unsigned long long)late_lock_owner[5], (unsigned long long)late_lock_owner[6], 1e3 * pause_stages[0] / host_clock.counter_hz,
                 1e3 * pause_stages[1] / host_clock.counter_hz, 1e3 * pause_stages[2] / host_clock.counter_hz);
    for (u32 t = 0; t < THREADS; ++t)
        if (const lateness &l = pauses[t]; l.count)
            std::fprintf(stderr, "[xbox360] thread %u waited for the GPU's copies %llu times, %.1f ms in all, %llu over 1 ms, %llu over 5 ms, the longest %.1f ms (frame %llu)\n", t,
                         static_cast<unsigned long long>(l.count), l.total / 3.2e6, static_cast<unsigned long long>(l.over_1ms),
                         static_cast<unsigned long long>(l.over_5ms), l.worst / 3.2e6, static_cast<unsigned long long>(l.worst_frame));
    for (const auto &[offset, by] : register_waits)
        for (u32 t = 0; t < THREADS; ++t)
            if (const register_wait &w = by[t]; w.over_1ms)
                std::fprintf(stderr, "[xbox360] thread %u waited for the GPU's lock to %s +0x%x %llu times, %.1f ms in all, %llu over 1 ms, the longest %.1f ms\n", t,
                             offset & 1 ? "write" : "read", offset & ~1u, static_cast<unsigned long long>(w.count), 1e3 * w.ticks / host_clock.counter_hz,
                             static_cast<unsigned long long>(w.over_1ms), 1e3 * w.worst / host_clock.counter_hz);
    std::fprintf(stderr, "[xbox360] flips within 0.2 ms of the vertical blank %llu, later but before their soft deadline %llu, after it %llu (the latest by %.2f ms)\n",
                 static_cast<unsigned long long>(flips_by[0].load()), static_cast<unsigned long long>(flips_by[1].load()), static_cast<unsigned long long>(flips_by[2].load()),
                 flip_latest.load() / 3.2e6);
    if (catcher.by_soft + catcher.late)
        std::fprintf(stderr, "[xbox360] flips by their field's soft deadline %llu (%llu after another for the same field), later and seen at once %llu "
                             "(%llu from the vertical blank's handler), left to the next field %llu, off the blank on a variable refresh display %llu; "
                             "the soft deadline %.0f ms after scanout starts, returned to it %llu times\n",
                     static_cast<unsigned long long>(catcher.by_soft), static_cast<unsigned long long>(catcher.superseded),
                     static_cast<unsigned long long>(catcher.late), static_cast<unsigned long long>(catcher.handler_late),
                     static_cast<unsigned long long>(catcher.next_field), static_cast<unsigned long long>(catcher.followed),
                     static_cast<double>(catcher.buffer) / flip_catcher::MILLISECOND, static_cast<unsigned long long>(catcher.resets));
    std::fprintf(stderr, "[xbox360] pictures held and shown at their flip %llu, composed at it %llu, changed without one (a fade: taken as a flip) %llu; "
                         "no flip in the field and the surface in RAM: %llu; changes left to the next field, theirs having its picture: %llu\n",
                 static_cast<unsigned long long>(shown_held.load()), static_cast<unsigned long long>(shown_composed.load()), static_cast<unsigned long long>(shown_changed.load()),
                 static_cast<unsigned long long>(shown_from_ram.load()), static_cast<unsigned long long>(left_to_flip.load()));
    std::fprintf(stderr, "[xbox360] textures copied for the renderer: %llu (%.0f MB); shapes with bytes no texel comes from: %zu, their texels' bytes hashed %llu times\n",
                 static_cast<unsigned long long>(xenos_gpu.cp.texture_counts().textures_copied), xenos_gpu.cp.texture_counts().texture_bytes_copied / 1048576.0,
                 xenos_gpu.cp.texture_counts().texel_maps.size(), static_cast<unsigned long long>(xenos_gpu.cp.texture_counts().ranges_hashed));
    std::fprintf(stderr, "[xbox360] known textures looked up %llu times, unchanged since the last %llu\n",
                 static_cast<unsigned long long>(xenos_gpu.cp.texture_counts().known_asked), static_cast<unsigned long long>(xenos_gpu.cp.texture_counts().known_stood));
    if (xenos_gpu.vblanks_merged) std::fprintf(stderr, "[xbox360] vertical blanks that fell together with a later one: %llu\n", static_cast<unsigned long long>(xenos_gpu.vblanks_merged));
    if (xenos_gpu.cp.keep_resolves)
    {
        const auto &k = xenos_gpu.cp.kept_release_causes;
        std::fprintf(stderr, "[xbox360] resolves kept on the GPU: %llu accesses reached them (CPU or device), %llu releases into RAM (%.1f MB; "
                             "%llu trapped, %llu draws, %llu memory exports, %llu budget, %llu CP writes, %llu polls); %u pages kept now; "
                             "%llu textures put together from the copies and RAM\n",
                     static_cast<unsigned long long>(kept_traps.load()), static_cast<unsigned long long>(xenos_gpu.cp.kept_releases.load()),
                     xenos_gpu.cp.kept_release_bytes.load() / 1048576.0, static_cast<unsigned long long>(k[0].load()),
                     static_cast<unsigned long long>(k[1].load()), static_cast<unsigned long long>(k[2].load()), static_cast<unsigned long long>(k[3].load()),
                     static_cast<unsigned long long>(k[4].load()), static_cast<unsigned long long>(k[5].load()), kept_count.load(),
                     static_cast<unsigned long long>(XENOS::textures_gathered.load()));
        if (xenos_gpu.cp.exports_kept) {
            std::fprintf(stderr, "[xbox360] memory exports kept on the GPU, for draws that sample them: %llu, %llu of them into a copy that held their old "
                                 "bytes; %llu put into RAM after all\n",
                         static_cast<unsigned long long>(xenos_gpu.cp.exports_kept), static_cast<unsigned long long>(xenos_gpu.cp.exports_in_place),
                         static_cast<unsigned long long>(xenos_gpu.cp.exports_released));
        }
        std::fprintf(stderr, "[xbox360] kept pages taken back alone: %llu; %llu accesses ran on from the last one's, %llu pages taken ahead for them; "
                             "the most accesses in a frame %u (frame %llu)\n",
                     static_cast<unsigned long long>(pages_taken_back.load()), static_cast<unsigned long long>(takes_run_on.load()),
                     static_cast<unsigned long long>(pages_ahead.load()), traps_most.load(), static_cast<unsigned long long>(traps_most_frame.load()));
        std::fprintf(stderr, "[xbox360] kept pages wanted alone and given up, the whole copies released: %llu of more than 256 pages, %llu a copy ending "
                             "inside a page, after 50 ms: %llu not recorded, %llu not converted, %llu in flight\n",
                     static_cast<unsigned long long>(take_refusals[0].load()), static_cast<unsigned long long>(take_refusals[1].load()),
                     static_cast<unsigned long long>(take_refusals[2].load()), static_cast<unsigned long long>(take_refusals[3].load()),
                     static_cast<unsigned long long>(take_refusals[4].load()));
    }
    {
        char cp_state[400];
        xenos_gpu.cp.describe(cp_state, sizeof cp_state);
        std::fprintf(stderr, "[xbox360] the GPU's command processor: %s\n", cp_state);
        xenos_gpu.cp.print_int_events();
        for (u32 e = 0; e < 2; ++e) {
            const AUDIO::engine &a = audio.engines[e];
            std::fprintf(stderr,
                         "[xbox360] audio engine %u: ring %08x control %08x index %u last valid %u remaining %u of %u%s, at %llu; "
                         "held %u times for an unanswered interrupt; played its last valid descriptor out %u times\n",
                         e, a.list, a.control, a.index, a.last_valid, a.remaining, a.length, a.waiting ? " waiting" : "",
                         static_cast<unsigned long long>(a.at), a.holds, a.dry);
        }
        // The XMA decoder's running contexts and their first ten words (xbox360_xma.h), and its counts:
        // a hang waiting on decoded audio shows its context here.
        if (u32 array; xma.peek(0x0, array) && ram) {
            u32 running = 0;
            for (u32 word = 0; word < xmad.running.size(); ++word) running += static_cast<u32>(__builtin_popcount(xmad.running[word]));
            std::fprintf(stderr, "[xbox360] XMA decoder: %u contexts running (array %08x); %llu frames, %llu broken, %llu subframes written\n",
                         running, array, static_cast<unsigned long long>(xmad.frames), static_cast<unsigned long long>(xmad.broken),
                         static_cast<unsigned long long>(xmad.subframes));
            if (xmad.left)
                std::fprintf(stderr, "[xbox360] XMA kicks left to decode beside the CPU: %llu contexts; the job served %llu, a lock or clear first %llu\n",
                             static_cast<unsigned long long>(xmad.left), static_cast<unsigned long long>(xmad.left_to_job),
                             static_cast<unsigned long long>(xmad.left_to_cpu));
            for (u32 index = 0; index < XBOX360::xma_decoder::CONTEXTS; ++index) {
                if (!(xmad.running[index / 32] >> (index % 32) & 1)) continue;
                const u64 at = u64(array) + u64(index) * XBOX360::xma_decoder::CONTEXT_BYTES;
                if (at + 64 > RAM_SIZE) continue;
                std::fprintf(stderr, "[xbox360]   context %3u:", index);
                for (u32 i = 0; i < 10; ++i) {
                    const u8 *p = ram + at + 4 * i;
                    std::fprintf(stderr, " %08x", (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3]);
                }
                std::fprintf(stderr, "\n");
            }
        }
        // XBOX360_RAM_DUMP_AT_END=path: RAM as free running left it (a hang's code and data).
        if (const char *path = test_env("XBOX360_RAM_DUMP_AT_END"); path && ram)
            if (FILE *f = std::fopen(path, "wb")) {
                const size_t written = std::fwrite(ram, 1, RAM_SIZE, f);
                std::fclose(f);
                std::fprintf(stderr, "[xbox360] RAM written to %s (%zu bytes)\n", path, written);
            }
        // XBOX360_VMEM_DUMP_AT_END=path: the guest's 32-bit virtual memory (the heap, the images and the
        // kernel's views of RAM) as a sparse file at each page's virtual address, through a thread's translation with data relocation on (the title's address space),
        // and path.map: each run of mapped pages (first and last address). To read a game's objects.
        // The pages are found here, through the thread's translation; the files are the host's to write, outside the VM
        // (a stream's seeks and writes from inside it are served by the host's adapter, and not every host serves them all).
        if (const char *path = test_env("XBOX360_VMEM_DUMP_AT_END"); path && ram) {
            PPC::core *with = nullptr;
            for (u32 t = 1; t < THREADS && !with; ++t)
                if (threads[t].regs.msr & PPC::MSR_DR) with = &threads[t];
            if (!with && (threads[0].regs.msr & PPC::MSR_DR)) with = &threads[0];
            // Pages that follow one another in both address spaces, as one piece.
            struct vmem_piece {
                u64 ea, physical, pages;
            };
            struct vmem_dump {
                const char *path;
                std::string map_path;
                const u8 *ram;
                std::vector<vmem_piece> pieces;
                bool written;
            } dump{path, std::string(path) + ".map", ram, {}, false};
            u64 pages = 0, probed = 0;
            if (with) {
                PPC::core *const saved = tls_cpu;
                tls_cpu = with;
                for (u64 ea = 0; ea < 0x100000000ull; ea += 0x1000) {
                    const translation tr = translate(ea, access::read);
                    u64 physical = tr.physical;
                    bool mapped = tr.what == translation::kind::ram && tr.physical + 0x1000 <= RAM_SIZE;
                    // A page the TLB does not hold: the hypervisor's own miss handler asked (probe_page).
                    if (!mapped && tr.what == translation::kind::fault && tr.fault == translation::cause::not_found) {
                        u64 real = 0;
                        u32 shift = 0;
                        if (probe_page(*with, ea, real, shift)) {
                            ++probed;
                            physical = (real & 0x1fffffffull) + (ea & ((u64{1} << shift) - 1) & ~0xfffull);
                            mapped = physical + 0x1000 <= RAM_SIZE;
                        }
                    }
                    if (!mapped) continue;
                    physical &= ~0xfffull;
                    ++pages;
                    if (!dump.pieces.empty()) {
                        vmem_piece &last = dump.pieces.back();
                        if (last.ea + (last.pages << 12) == ea && last.physical + (last.pages << 12) == physical) {
                            ++last.pages;
                            continue;
                        }
                    }
                    dump.pieces.push_back({ea, physical, 1});
                }
                tls_cpu = saved;
                host_call(+[](void *context) {
                    auto &d = *static_cast<vmem_dump *>(context);
                    FILE *out = std::fopen(d.path, "wb");
                    FILE *map = out ? std::fopen(d.map_path.c_str(), "w") : nullptr;
                    bool good = out && map;
                    // Each page at its address in the file; the map's runs by virtual address alone.
                    u64 from = 0, end = 0;
                    bool listing = false;
                    for (const vmem_piece &p : d.pieces) {
                        if (!good) break;
#if defined(_WIN32)
                        good = !_fseeki64(out, static_cast<long long>(p.ea), SEEK_SET);
#else
                        good = !fseeko(out, static_cast<off_t>(p.ea), SEEK_SET);
#endif
                        good = good && std::fwrite(d.ram + p.physical, 0x1000, p.pages, out) == p.pages;
                        if (listing && p.ea != end)
                            std::fprintf(map, "%08llx %08llx\n", static_cast<unsigned long long>(from), static_cast<unsigned long long>(end - 1));
                        if (!listing || p.ea != end) from = p.ea;
                        end = p.ea + (p.pages << 12);
                        listing = true;
                    }
                    if (good && listing)
                        std::fprintf(map, "%08llx %08llx\n", static_cast<unsigned long long>(from), static_cast<unsigned long long>(end - 1));
                    if (map) good = !std::fclose(map) && good;
                    if (out) good = !std::fclose(out) && good;
                    d.written = good;
                    return 0;
                }, &dump);
            }
            if (dump.written)
                std::fprintf(stderr, "[xbox360] virtual memory written to %s (%llu pages, %llu of them by the hypervisor's miss handler, "
                             "through thread %u's translation; runs in %s)\n", path, static_cast<unsigned long long>(pages),
                             static_cast<unsigned long long>(probed), static_cast<unsigned>(with->regs.pir), dump.map_path.c_str());
            else
                std::fprintf(stderr, "[xbox360] XBOX360_VMEM_DUMP_AT_END: %s\n", with ? "cannot write the file" : "no thread with data relocation on");
        }
        for (u32 n = 0; n < 2; ++n)
            if (const sata_hold &h = sata_holds[n]; h.moves.load())
                std::fprintf(stderr, "[xbox360] SATA %s transfers held their guest thread: %llu moves, %.1f ms in all, worst %.2f ms, "
                                     "%llu over 1 ms, %llu over 5 ms\n",
                             n ? sata_hdd.name : sata_dvd.name, static_cast<unsigned long long>(h.moves.load()), h.ns.load() / 1e6,
                             h.worst_ns.load() / 1e6, static_cast<unsigned long long>(h.over_1ms.load()),
                             static_cast<unsigned long long>(h.over_5ms.load()));
        for (u32 n = 0; n < 2; ++n)
            if (const sata_line &l = sata_lines[n]; l.raised)
                std::fprintf(stderr, "[xbox360] SATA %s interrupts: %llu, %.0f us after their rise (worst %.0f us), put off %llu times for the "
                                     "driver's thread, cause read away before %llu\n",
                             n ? sata_hdd.name : sata_dvd.name, static_cast<unsigned long long>(l.raised), l.cycles / 3200.0 / l.raised, l.worst / 3200.0,
                             static_cast<unsigned long long>(l.put_off), static_cast<unsigned long long>(l.taken_back));
        for (const SATA::port *p : {&sata_dvd, &sata_hdd})
            std::fprintf(stderr, "[xbox360] SATA %s: status %02x error %02x command count %02x, interrupt %d (seen %d, nIEN %d); "
                                 "bus master command %02x status %02x\n",
                         p->name, p->drive.status, p->drive.error, p->drive.sec_count, p->drive.irq, p->irq_seen, (p->drive.devctl >> 1) & 1,
                         p->dma.command, p->dma.status);
        print_disk_census();
        print_generation_causes(nullptr, 0);
        for (u32 slot = 0; slot < pci_reasserted.size(); ++slot)
            if (pci_reasserted[slot])
                std::fprintf(stderr, "[xbox360] PCI routing slot %u's line raised again while high: %llu times\n", slot,
                             static_cast<unsigned long long>(pci_reasserted[slot]));
        // The audio controller's last events (XBOX360_AUDIO_EVENTS), oldest first.
        const u64 n = audio_events.size(), from = audio_event_count > n ? audio_event_count - n : 0;
        for (u64 i = from; i < audio_event_count; ++i) {
            const audio_event &e = audio_events[i % n];
            std::fprintf(stderr, "[xbox360 audio event] %llu t%u %c +%02x %08x: control %08x %08x position %08x %08x; line %s%s; thread 4 pending %08x priority %02x\n",
                         static_cast<unsigned long long>(e.at), e.thread, e.kind, e.offset, e.value, e.control[0], e.control[1], e.position[0],
                         e.position[1], e.line & 1 ? "high" : "low", e.line & 2 ? " (raised)" : "", e.pending, e.priority);
        }
    }
    // XBOX360_END_DUMP=address:bytes[,...] (as thread 0 translates, a fetch where a read does not:
    // code pages; *address: at the word there; paddress: the physical address, RAM's, as the
    // hypervisor's real-mode code is reached): each word and its disassembly, for reading a stuck
    // driver's code and data.
    if (const char *list = test_env("XBOX360_END_DUMP")) {
        PPC::core *const was = tls_cpu;
        tls_cpu = &threads[0];
        bool physical = false;
        const auto word_at = [&](u64 ea, u32 &op) {
            if (physical) {
                if (ea + 4 > RAM_SIZE) return false;
                const u8 *w = ram + ea;
                op = u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | w[3];
                return true;
            }
            translation tr = translate(ea, access::read);
            if (tr.what != translation::kind::ram) tr = translate(ea, access::fetch);
            if (tr.what != translation::kind::ram) return false;
            const u8 *w = ram + tr.physical;
            op = u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | w[3];
            return true;
        };
        for (const char *p = list; *p;) {
            // tN:address: as thread N translates, each word's physical address printed too.
            u32 as = 0;
            const bool as_thread = p[0] == 't' && p[1] >= '0' && p[1] <= '5' && p[2] == ':';
            if (as_thread) {
                as = static_cast<u32>(p[1] - '0');
                p += 3;
            }
            tls_cpu = &threads[as];
            physical = *p == 'p';
            const bool indirect = !physical && *p == '*';
            char *end{};
            u64 from = std::strtoull(p + (indirect || physical), &end, 0);
            const u64 bytes = *end == ':' ? std::strtoull(end + 1, &end, 0) : 0x40;
            if (u32 v{}; indirect) from = word_at(from, v) ? v : 0;
            for (u64 ea = from & ~3ull; ea < from + bytes; ea += 4) {
                u32 op{};
                if (!word_at(ea, op)) {
                    std::fprintf(stderr, "[xbox360 end] %08llx does not translate\n", static_cast<unsigned long long>(ea));
                    break;
                }
                char text[80];
                PPC::disassemble(op, ea, text, sizeof text);
                if (as_thread) {
                    translation tr = translate(ea, access::read);
                    std::fprintf(stderr, "[xbox360 end] t%u %08llx (physical %llx) %08x %s\n", as, static_cast<unsigned long long>(ea),
                                 static_cast<unsigned long long>(tr.what == translation::kind::ram ? tr.physical : ~0ull), op, text);
                } else std::fprintf(stderr, "[xbox360 end] %08llx %08x %s\n", static_cast<unsigned long long>(ea), op, text);
            }
            if (*end != ',') break;
            p = end + 1;
        }
        tls_cpu = was;
    }
    // Each thread as the run left it, with its interrupt controller block: a run that ends stuck
    // (every thread idle) shows whether an interrupt is still pending for one, and why it is not taken.
    for (u32 t = 0; t < THREADS; ++t) {
        const PPC::core &c = threads[t];
        const IIC::thread_block &b = iic.blocks[t];
        std::fprintf(stderr,
                     "[xbox360] thread %u: pc %016llx lr %016llx msr %016llx (EE %d)%s%s; interrupts pending %08x fresh %08x, "
                     "in service %u, task priority %llx, deliverable %02x\n",
                     t, static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.lr),
                     static_cast<unsigned long long>(c.regs.msr), (c.regs.msr & PPC::MSR_EE) ? 1 : 0, c.suspended ? " suspended" : "",
                     idle_top_of(c.regs.pc) ? " in the idle loop" : "", b.pending, b.fresh, b.in_service_count,
                     static_cast<unsigned long long>(IIC::priority(b)), iic.deliverable(t));
        // One that is not idle: its registers, its code about pc and lr, and its stack's back chain.
        if (!idle_top_of(c.regs.pc) && !c.suspended) {
            for (u32 r = 0; r < 32; r += 8)
                std::fprintf(stderr, "[xbox360]   r%-2u %016llx %016llx %016llx %016llx %016llx %016llx %016llx %016llx\n", r,
                             static_cast<unsigned long long>(c.regs.gpr[r]), static_cast<unsigned long long>(c.regs.gpr[r + 1]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 2]), static_cast<unsigned long long>(c.regs.gpr[r + 3]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 4]), static_cast<unsigned long long>(c.regs.gpr[r + 5]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 6]), static_cast<unsigned long long>(c.regs.gpr[r + 7]));
            PPC::core *const was = tls_cpu;
            tls_cpu = &threads[t];
            for (const u64 at : {c.regs.pc, c.regs.lr}) {
                for (u64 ea = (at & ~3ull) - 0xc0; ea < (at & ~3ull) + 0x80; ea += 4) {
                    const translation tr = translate(ea, access::fetch);
                    if (tr.what != translation::kind::ram) break;
                    const u8 *w = ram + tr.physical;
                    const u32 op = u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | w[3];
                    char text[80];
                    PPC::disassemble(op, ea, text, sizeof text);
                    std::fprintf(stderr, "[xbox360]   %s%08llx %08x %s\n", ea == at ? ">" : " ", static_cast<unsigned long long>(ea), op, text);
                }
                std::fprintf(stderr, "[xbox360]   --\n");
            }
            // Every GPR (a busy thread's loop reads its objects through them), then CTR, and the back chain.
            for (u32 r = 0; r < 32; r += 8)
                std::fprintf(stderr, "[xbox360]   r%-2u %08llx %08llx %08llx %08llx %08llx %08llx %08llx %08llx\n", r,
                             static_cast<unsigned long long>(c.regs.gpr[r]), static_cast<unsigned long long>(c.regs.gpr[r + 1]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 2]), static_cast<unsigned long long>(c.regs.gpr[r + 3]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 4]), static_cast<unsigned long long>(c.regs.gpr[r + 5]),
                             static_cast<unsigned long long>(c.regs.gpr[r + 6]), static_cast<unsigned long long>(c.regs.gpr[r + 7]));
            std::fprintf(stderr, "[xbox360]   ctr %llx; back chain:\n", static_cast<unsigned long long>(c.regs.ctr));
            print_back_chain(c.regs.gpr[1]);
            print_stack_code_words(c.regs.gpr[1]);
            tls_cpu = was;
        }
    }
    if (const u64 met = barriers_met.load(std::memory_order_relaxed), alone = barriers_alone.load(std::memory_order_relaxed); met + alone)
        std::fprintf(stderr, "[xbox360] spin barriers cleared: %llu with the core's other thread in the loop, %llu without it; %llu waited for it, "
                             "%llu in vain\n",
                     static_cast<unsigned long long>(met), static_cast<unsigned long long>(alone),
                     static_cast<unsigned long long>(barriers_waited.load(std::memory_order_relaxed)),
                     static_cast<unsigned long long>(barriers_late.load(std::memory_order_relaxed)));
    if (test_env("XBOX360_THREADS_AT_END")) print_guest_threads();
    if (machine_lock::profile) {
        std::vector<machine_lock::hold> top;
        for (const auto &h : machine_lock::holds)
            if (h.pc) top.push_back(h);
        std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.ticks > b.ticks; });
        u64 freq;
        freq = emu_rdtsc_hz();
        std::fprintf(stderr, "[xbox360] the machine's lock held, by where it was taken (ms in all, times, us each):");
        std::fprintf(stderr, "\n");
        for (size_t i = 0; i < top.size() && i < 12; ++i) {
            Dl_info info{};
            const bool named = dladdr(reinterpret_cast<void *>(top[i].pc), &info) && info.dli_sname;
            std::fprintf(stderr, "[xbox360]   %s+%llu: %.0f ms, %llu times, %.1f us each\n", named ? info.dli_sname : "?",
                         named ? static_cast<unsigned long long>(top[i].pc - reinterpret_cast<u64>(info.dli_saddr)) : 0ull,
                         1e3 * static_cast<double>(top[i].ticks) / static_cast<double>(freq), static_cast<unsigned long long>(top[i].count),
                         1e6 * static_cast<double>(top[i].ticks) / static_cast<double>(freq) / static_cast<double>(top[i].count));
        }
    }
    if (test_env("XBOX360_IO_HIST")) {
        std::vector<std::pair<u64, u64>> top;
        for (const auto &[at, n] : io_hist()) top.push_back({n, at});
        std::sort(top.rbegin(), top.rend());
        // The time held under the machine's lock by address (bit 61), in ms.
        {
            std::vector<std::pair<u64, u64>> timed;
            for (const auto &[n, at] : top)
                if ((at >> 61) & 1) timed.push_back({n, at});
            std::sort(timed.rbegin(), timed.rend());
            u64 freq;
            freq = emu_rdtsc_hz();
            std::fprintf(stderr, "[xbox360] the machine's lock held by device accesses, by address (ms):");
            for (size_t i = 0; i < timed.size() && i < 16; ++i)
                std::fprintf(stderr, " %s%011llx %.1f", (timed[i].second & 1) ? "w" : "r",
                             static_cast<unsigned long long>(timed[i].second & ~1ull & ~(1ull << 61)), 1e3 * static_cast<double>(timed[i].first) / static_cast<double>(freq));
            std::fprintf(stderr, "\n");
        }
        // The busiest exact addresses, with how they were reached.
        {
            std::vector<std::pair<u64, u64>> exact;
            for (const auto &[physical, ways] : io_hist_eas()) {
                u64 n = 0;
                for (const auto &[text, count] : ways) n += count;
                exact.push_back({n, physical});
            }
            std::sort(exact.rbegin(), exact.rend());
            for (size_t i = 0; i < exact.size() && i < 8; ++i) {
                std::fprintf(stderr, "[xbox360]   %011llx %llu:", static_cast<unsigned long long>(exact[i].second), static_cast<unsigned long long>(exact[i].first));
                std::vector<std::pair<u64, std::string>> ways;
                for (const auto &[text, count] : io_hist_eas()[exact[i].second]) ways.push_back({count, text});
                std::sort(ways.rbegin(), ways.rend());
                for (size_t j = 0; j < ways.size() && j < 8; ++j) std::fprintf(stderr, " [%s] %llu", ways[j].second.c_str(), static_cast<unsigned long long>(ways[j].first));
                std::fprintf(stderr, "\n");
            }
        }
        // All of them, then those that took the machine's lock (marked with bit 60).
        for (const bool locked : {false, true}) {
            std::fprintf(stderr, "[xbox360] device accesses by address%s:", locked ? ", under the machine's lock" : "");
            size_t shown = 0;
            for (size_t i = 0; i < top.size() && shown < 16; ++i) {
                if (((top[i].second >> 60) & 1) != locked || ((top[i].second >> 61) & 1)) continue;
                ++shown;
                std::fprintf(stderr, " %s%011llx %llu", (top[i].second & 1) ? "w" : "r",
                             static_cast<unsigned long long>(top[i].second & ~1ull & ~(1ull << 60)), static_cast<unsigned long long>(top[i].first));
            }
            std::fprintf(stderr, "\n");
        }
    }
    // Each thread's host time running its chunks, its chunks, and the turns it was found parked;
    // free running with the cycle tally, the cycles it emulated (instructions, each device access at
    // its cost, time asleep at the wall clock's rate) a second of wall clock, against the Xenon's 3.2.
    const double hz = static_cast<double>(host_clock.counter_hz);
    const double wall = free_counter_from ? static_cast<double>(host_clock.counter() - free_counter_from) / hz : 0.0;
    for (u32 t = 0; t < THREADS; ++t) {
        const double ran = static_cast<double>(perf_run_ticks[t].load()) / hz;
        const double cycles = free_counter_from ? static_cast<double>(threads[t].cycles - free_cycles_from[t]) : 0.0;
        std::fprintf(stderr, "[xbox360]   thread %u ran %.1f s in %llu chunks, parked at %llu turns", t, ran,
                     static_cast<unsigned long long>(park_stats[t].ran), static_cast<unsigned long long>(park_stats[t].parked));
        if (PPC::jit::cycle_tally && free_counter_from && ran > 0 && wall > 0)
            std::fprintf(stderr, "; %.2fG cycles emulated (asleep at the wall clock's rate): %.2f GHz of %.1f s wall, 3.2 keeping up",
                         cycles / 1e9, cycles / wall / 1e9, wall);
        std::fprintf(stderr, "\n");
    }
    wait_report();
    if (ci_enabled) ci.print_stats();
    print_host_calls();
}

// Where the CPU stopped and why: its registers, the last POST code and the instruction it stopped at.
void core::report_stop() {
    std::atomic_ref<bool>(stop_reported).store(true, std::memory_order_release);
    if (!census.empty()) print_census();
    if (ci_enabled) ci.print_stats();
    print_host_calls();
    print_generation_causes(nullptr, 0);
    const auto &r = cpu().regs;
    std::fprintf(stderr, "[xbox360] thread %u stopped after %llu of its instructions (%llu cycles in all): %s\n", r.pir,
                 static_cast<unsigned long long>(cpu().cycles), static_cast<unsigned long long>(machine_cycles),
                 cpu().stop_reason);
    for (const auto &c : threads)
        if (&c != &cpu())
            std::fprintf(stderr, "[xbox360]   thread %u %s  pc %016llx  %llu instructions, %llu interrupts\n",
                         c.regs.pir, c.suspended ? (ever_ran[c.regs.pir] ? "suspended" : "not started") : "running",
                         static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.cycles),
                         static_cast<unsigned long long>(c.interrupts_taken));
    std::fprintf(stderr, "[xbox360]   thread %u took %llu interrupts\n", r.pir,
                 static_cast<unsigned long long>(cpu().interrupts_taken));
    if (!firmware_ready) return;
    std::fprintf(stderr, "[xbox360]   POST %02x  pc %016llx  lr %016llx  ctr %016llx\n", post,
                 static_cast<unsigned long long>(r.pc), static_cast<unsigned long long>(r.lr),
                 static_cast<unsigned long long>(r.ctr));
    std::fprintf(stderr, "[xbox360]   msr %016llx  cr %08x  xer %08x\n", static_cast<unsigned long long>(r.msr),
                 r.cr_value(), r.xer);
    for (u32 i = 0; i < 32; i += 4)
        std::fprintf(stderr, "[xbox360]   r%-2u %016llx  r%-2u %016llx  r%-2u %016llx  r%-2u %016llx\n", i,
                     static_cast<unsigned long long>(r.gpr[i]), i + 1, static_cast<unsigned long long>(r.gpr[i + 1]),
                     i + 2, static_cast<unsigned long long>(r.gpr[i + 2]), i + 3,
                     static_cast<unsigned long long>(r.gpr[i + 3]));
    // XBOX360_RAM_DUMP=path writes RAM there as it stands, to read the code that ran.
    // XBOX360_RAM_DUMP_BYTES=N writes only RAM's first N bytes.
    if (const char *path = test_env("XBOX360_RAM_DUMP"); path && ram) {
        u64 bytes = RAM_SIZE;
        if (const char *limit = test_env("XBOX360_RAM_DUMP_BYTES")) bytes = std::min<u64>(RAM_SIZE, std::strtoull(limit, nullptr, 0));
        if (FILE *f = std::fopen(path, "wb")) {
            const size_t written = std::fwrite(ram, 1, bytes, f);
            const bool closed = std::fclose(f) == 0;
            if (written == bytes && closed) {
                std::fprintf(stderr, "[xbox360]   RAM written to %s\n", path);
            } else {
                std::remove(path);
                std::fprintf(stderr, "[xbox360]   RAM NOT written to %s: %zu of %llu bytes went out (disk full?)\n", path,
                             written, static_cast<unsigned long long>(bytes));
            }
        } else {
            std::fprintf(stderr, "[xbox360]   cannot write RAM to %s\n", path);
        }
    }
    // XBOX360_STOP_CHAIN=address[,address...]: each a frame to follow besides r1's (another thread's
    // stack, found from a pointer into it).
    std::vector<u64> chains{r.gpr[1]};
    for (const char *from = test_env("XBOX360_STOP_CHAIN"); from && *from;) {
        char *end = nullptr;
        const u64 at = std::strtoull(from, &end, 0);
        if (end == from) break;
        chains.push_back(at);
        from = *end == ',' ? end + 1 : end;
    }
    for (u64 frame : chains) print_back_chain(frame);
    auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea, access::read);
        if (t.what == translation::kind::fault) return false;
        const u8 *p = bytes_at(t, 4, false);
        if (!p) return false;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    // XBOX360_STOP_WORDS=address,count[;address,count...] prints count words of guest memory from
    // each address.
    for (const char *spec = test_env("XBOX360_STOP_WORDS"); spec && *spec;) {
        char *end = nullptr;
        u64 at = std::strtoull(spec, &end, 0) & ~3ull;
        if (end == spec) break;
        u64 count = 64;
        if (*end == ',') count = std::strtoull(end + 1, &end, 0);
        for (u64 n = 0; n < count; ++n, at += 4) {
            u32 value = 0;
            if (n % 8 == 0) std::fprintf(stderr, "%s[xbox360]   %08llx:", n ? "\n" : "", static_cast<unsigned long long>(at));
            if (word(at, value)) std::fprintf(stderr, " %08x", value);
            else std::fprintf(stderr, " --------");
        }
        std::fprintf(stderr, "\n");
        spec = *end == ';' ? end + 1 : end;
    }
    // XBOX360_STOP_DUMP=address,length,path[;...] writes each virtual range to a file, translated a
    // page at a time from the stopped thread's view (zeros where a page does not translate).
    for (const char *spec = test_env("XBOX360_STOP_DUMP"); spec && *spec;) {
        char *end = nullptr;
        const u64 from = std::strtoull(spec, &end, 0);
        if (end == spec || *end != ',') break;
        const u64 length = std::strtoull(end + 1, &end, 0);
        if (*end != ',') break;
        const char *path = end + 1;
        const char *stop = std::strchr(path, ';');
        const std::string file(path, stop ? static_cast<size_t>(stop - path) : std::strlen(path));
        std::vector<u8> bytes(length);
        u64 missing = 0;
        for (u64 at = 0; at < length; at += 4) {
            u32 value = 0;
            if (!word(from + at, value)) {
                ++missing;
                continue;
            }
            for (u32 i = 0; i < 4 && at + i < length; ++i) bytes[at + i] = static_cast<u8>(value >> (24 - 8 * i));
        }
        if (FILE *f = std::fopen(file.c_str(), "wb")) {
            std::fwrite(bytes.data(), 1, bytes.size(), f);
            std::fclose(f);
            std::fprintf(stderr, "[xbox360]   %08llx+%llx written to %s (%llu words did not translate)\n", static_cast<unsigned long long>(from),
                         static_cast<unsigned long long>(length), file.c_str(), static_cast<unsigned long long>(missing));
        }
        spec = stop ? stop + 1 : path + file.size();
    }
    // The display's timing and viewport as the CPU wrote them (the kernel's line waits read them).
    std::fprintf(stderr, "[xbox360]   display:");
    for (u32 offset : {0x6000u, 0x6004u, 0x6008u, 0x600cu, 0x6010u, 0x6014u, 0x6018u, 0x601cu, 0x6020u, 0x6534u, 0x6538u, 0x653cu, 0x6540u, 0x6544u, 0x6580u, 0x6584u}) {
        u32 value = 0;
        std::fprintf(stderr, " +%x %s", offset, xenos_gpu.display_value(offset, value) ? "" : "(unwritten)");
        std::fprintf(stderr, "%x", value);
    }
    std::fprintf(stderr, "\n");
    if (const translation t = translate(r.pc, access::fetch); t.what != translation::kind::fault)
        if (const u8 *p = bytes_at(t, 4, false)) {
            const u32 op = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
            char text[80];
            PPC::disassemble(op, r.pc, text, sizeof text);
            std::fprintf(stderr, "[xbox360]   at pc: %08x  %s\n", op, text);
        }
}
