} // namespace XBOX360

// The host's page size (x86-64 Windows: always 4 KB).
static long host_page_bytes() {
#if defined(_WIN32)
    return 4096;
#else
    return getpagesize();
#endif
}

namespace XBOX360 {
// The workers asked to return: std::threads joined here; at EL1 the host adapter joins its own
// (el1::stop_x360_workers, which calls this through g_cpu_workers.stop first).
void core::stop_workers() {
    if (!pool.started) return;
    place_host_thread(-1, CORES); // (this thread ran the first core)
    free_stop();
    pool.quit = true;
    pool.generation.fetch_add(1, std::memory_order_release);
    pool.kick.fetch_add(1, std::memory_order_release);
    if (g_cpu_workers.start)
        for (unsigned k = 1; k < (device_thread ? HOST_THREADS : THREADS); ++k) g_cpu_workers.wake(g_cpu_workers.host, k);
    else pool.kick.notify_all();
    for (auto &w : pool.workers) w.join();
    pool.workers.clear();
    // `quit` stays set: at EL1 nothing is joined here, and a worker that wakes later must still see
    // it. A new start clears it.
    pool.started = false;
}

bool core::threads_may_split() const {
    // At EL1 the workers must come from the host adapter: a thread started from inside the VM faults.
    // The adapter says so; RAM in the layer on a 16 KB-page host means EL1 too (process mode keeps RAM out of it there).
    if (ram_in_layer && !g_cpu_workers.start && (g_cpu_workers.resident || host_page_bytes() != 4096)) return false;
    if (hits_from || state_period || slice_log_to || trace_at || watch_length || mmu_trace) return false;
    for (const auto &c : threads)
        if (c.suspended || c.trace || c.hit_count) return false;
    return true;
}

// Host threads' names (name_host_thread) in Microsoft's numbering: hardware threads 0-5, core n holding threads 2n and
// 2n+1. A host thread's own index (worker_loop's) is not a hardware thread's past core 0's.
static constexpr std::array<const char *, 3> CORE_NAMES{"Xenon core 0 (hardware threads 0-1)", "Xenon core 1 (hardware threads 2-3)",
                                                       "Xenon core 2 (hardware threads 4-5)"};

static constexpr std::array<const char *, 6> HW_THREAD_NAMES{"Xenon thread 0 (core 0)", "Xenon thread 1 (core 0)",
                                                            "Xenon thread 2 (core 1)", "Xenon thread 3 (core 1)",
                                                            "Xenon thread 4 (core 2)", "Xenon thread 5 (core 2)"};

int core::worker_loop(unsigned index) {
    if (index == DEVICE) {
        name_host_thread(gpu_thread ? "360 devices (clock, audio, disc)" : "360 devices and Xenos command processor");
        return device_loop();
    }
    if (index == GPUT && gpu_thread && g_cpu_workers.host_thread_setup && !(test_env("XBOX360_GPU_HOST") && test_env("XBOX360_GPU_HOST")[0] == '0')) {
        // The command processor on a host thread of its own, outside the VM (XBOX360_GPU_HOST=0: on this vCPU, as before).
        // Red Dead Redemption's town 21.2 pictures a second against 19.6 (four runs each, alternating, a quiet window), its
        // renderer calls direct and its waits a condition variable's; its capture costs the same either way. What edits the
        // VM's page tables (the RAM write log's re-arm, kept pages) is this vCPU's errand (in_gpu_vcpu), inside the VM: from
        // the host thread it corrupted memory. This vCPU waits for it, so the machine's workers end as before.
        name_host_thread("360 GPU vCPU (its command processor on the host)");
        gpu_host_done.store(false, std::memory_order_relaxed);
        gpu_on_host.store(true, std::memory_order_release);
        host_call(+[](void *self) {
            auto &m = *static_cast<core *>(self);
            m.gpu_host_thread = std::thread([&m] {
                g_cpu_workers.host_thread_setup();
                tls_gpu_host = true;
                name_host_thread("Xenos command processor");
                m.gpu_loop();
                m.gpu_host_done.store(true, std::memory_order_release);
                g_cpu_workers.wake(g_cpu_workers.host, GPUT);
            });
            return 0;
        }, this);
        // Its errands (in_gpu_vcpu) run here, inside the VM, between its sleeps.
        while (!gpu_host_done.load(std::memory_order_acquire)) {
            if (gpu_errand.posted.exchange(false, std::memory_order_acq_rel)) {
                gpu_errand.result = gpu_errand.fn(gpu_errand.args);
                {
                    const std::lock_guard held(free_bells[GPUT].lock);
                    gpu_errand.done.store(true, std::memory_order_release);
                }
                free_bells[GPUT].cv.notify_all();
                continue;
            }
            g_cpu_workers.sleep(g_cpu_workers.host);
        }
        host_call(+[](void *self) {
            static_cast<core *>(self)->gpu_host_thread.join();
            return 0;
        }, this);
        gpu_on_host.store(false, std::memory_order_release);
        return 0;
    }
    if (index == GPUT) {
        if (gpu_thread) name_host_thread("Xenos command processor");
        // Its timed waits are the held ring's polls and the millisecond's retry: late by the host timer's tens of
        // microseconds is no matter, and spinning to them kept its host thread at a whole core (Red Dead's town: ~10,000
        // polls a second, each wait's last 60 us spun). XBOX360_GPU_PRECISE_SLEEP=1: as before.
        const bool lax = gpu_thread && g_cpu_workers.lax_sleep && !test_env("XBOX360_GPU_PRECISE_SLEEP");
        if (lax) g_cpu_workers.lax_sleep(g_cpu_workers.host, true);
        const int rc = gpu_thread ? gpu_loop() : 0;
        if (lax) g_cpu_workers.lax_sleep(g_cpu_workers.host, false); // the vCPU's next role precise again
        return rc;
    }
    if (index == HELPER && helper_thread) name_host_thread("360 helper (shared jobs)");
    if (index == COMPILER && compile_thread) return compiler_loop();
    // The helper, or a host vCPU past what the machine asked for: returns at once.
    if (index >= HELPER) return index == HELPER && helper_thread ? helper_loop() : 0;
    u32 seen = 0;
    bool bound = false;
    const bool el1 = g_cpu_workers.start != nullptr;
    for (;;) {
        while (pool.generation.load(std::memory_order_acquire) == seen) {
            // Idle: the machine's shared work, then the JIT's queued compiles (X360_PPC_JIT_DESIGN.md
            // section 6.2).
            if (!pool.quit && (work_one() || ci.work_one())) continue;
            const u32 k = pool.kick.load(std::memory_order_acquire);
            if (pool.generation.load(std::memory_order_acquire) != seen || ci.work_waiting() ||
                work.waiting.load(std::memory_order_acquire))
                continue;
            if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
            else pool.kick.wait(k, std::memory_order_acquire);
        }
        seen = pool.generation.load(std::memory_order_acquire);
        if (pool.quit) return 0;
        if (!bound) {
            // This host thread's own vCPU record in the host memory layer, for the cached interpreter.
            if (ram_in_layer) PPC::host_mmu::bind_thread(index);
            bound = true;
        }
        // Three cores: workers past the cores' only compile (the loop above, until the next start).
        if (free_running.load(std::memory_order_acquire) && core_mode && !runs_core(index)) {
            name_host_thread("PowerPC JIT compiles");
            continue;
        }
        if (free_running.load(std::memory_order_acquire) && core_mode) {
            free_inside.fetch_add(1, std::memory_order_acq_rel);
            core_loop(index, 0);
            if (free_inside.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                if (el1) g_cpu_workers.wake(g_cpu_workers.host, 0);
                else free_inside.notify_all();
            }
            continue;
        }
        if (free_running.load(std::memory_order_acquire)) {
            // Free running: this worker's own thread, chunk after chunk, asleep while it has
            // nothing to run, until free_stop.
            free_inside.fetch_add(1, std::memory_order_acq_rel);
            PPC::core &c = threads[index];
            tls_cpu = &c;
            name_host_thread(HW_THREAD_NAMES[index]);
            bool was_held = false;
            while (free_running.load(std::memory_order_acquire) && !pool.quit) {
                // The frontend's pause: nothing run (begin_hold); its timer armed again after.
                const bool held = free_hold.load(std::memory_order_acquire);
                if (held) hold_here(index);
                else if (was_held && dec_local && arm_running) arm_dec(c);
                was_held = held;
                microsleep_arm(index);
                if (!held && free_turn(c)) {
                    microsleep_after(index);
                    continue;
                }
                free_where[index].store(6, std::memory_order_relaxed);
                // (The JIT's compiles are the compile thread's where there is one: this thread's guest thread is deaf for
                // as long as one takes.)
                if (host_work_one(index, !compile_thread)) continue;
                free_where[index].store(3, std::memory_order_relaxed);
                free_wait(index, held ? 0 : look_again_at(index));
            }
            tls_cpu = nullptr;
            if (el1 && timer_at[index]) {
                host_clock.disarm();
                timer_at[index] = 0;
            }
            if (free_inside.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                if (el1) g_cpu_workers.wake(g_cpu_workers.host, 0);
                else free_inside.notify_all();
            }
            continue;
        }
        if (pool.runs[index]) {
            tls_cpu = &threads[index];
            if (ci_enabled) ci.run(threads[index], pool.slice);
            else threads[index].run(pool.slice);
            tls_cpu = nullptr;
        } else {
            // Its guest thread parked this quantum: compiles while another worker still runs.
            while (pool.remaining.load(std::memory_order_acquire) > 1 && ci.work_one()) {}
        }
        if (pool.remaining.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (el1) g_cpu_workers.wake(g_cpu_workers.host, 0);
            else pool.remaining.notify_one();
        }
    }
}

bool core::ensure_workers() {
    if (pool.started) return true;
    pool.quit = false;
    // The device thread too, where the host has a vCPU for it (at EL1) and XBOX360_DEVICE_THREAD
    // is not 0: then the guest threads' workers are 1-5 and it is DEVICE.
    {
        const char *device = test_env("XBOX360_DEVICE_THREAD");
        device_thread = !(device && device[0] == '0') && (!g_cpu_workers.start || g_cpu_workers.available >= THREADS);
        const char *timeline = test_env("XBOX360_DEVICE_TIMELINE");
        device_timeline = device_thread && !(timeline && timeline[0] == '0');
        const char *poll = test_env("XBOX360_DEVICE_POLL_US");
        device_poll_ticks = std::max<u64>(1, host_clock.counter_hz * (poll ? std::strtoull(poll, nullptr, 10) : 20) / 1'000'000);
    }
    {
        // On by default (XBOX360_HELPER=0 turns it off): at BioShock Infinite's title screen, with the
        // larger render pool, 12.2 -> 17.7 front-buffer resolves a second (2026-12-08).
        const char *helper = test_env("XBOX360_HELPER");
        helper_thread = device_thread && !(helper && helper[0] == '0') && (!g_cpu_workers.start || g_cpu_workers.available >= HELPER);
    }
    {
        const char *gpu = test_env("XBOX360_GPU_THREAD");
        const char *stops = test_env("XBOX360_CLOCK_STOPS");
        gpu_thread = device_timeline && helper_thread && !(gpu && gpu[0] == '0') && (!g_cpu_workers.start || g_cpu_workers.available >= GPUT);
        clock_runs_on = gpu_thread && real_time && !(stops && stops[0] == '1');
    }
    {
        const char *compiles = test_env("XBOX360_COMPILE_THREAD");
        compile_thread = gpu_thread && !(compiles && compiles[0] == '0') && (!g_cpu_workers.start || g_cpu_workers.available >= COMPILER);
    }
    const unsigned WORKERS = compile_thread ? COMPILER : gpu_thread ? GPUT : helper_thread ? HELPER : device_thread ? THREADS : THREADS - 1;
    if (g_cpu_workers.start) {
        g_cpu_workers.stop = [](void *arg) { static_cast<core *>(arg)->stop_workers(); };
        g_cpu_workers.stop_arg = this;
        if (!g_cpu_workers.start(g_cpu_workers.host, WORKERS,
                                 [](void *arg, unsigned index) { return static_cast<core *>(arg)->worker_loop(index); }, this))
            return false;
    } else {
        // At EL1 (the adapter says so, or RAM in the layer on a 16 KB-page host) a thread started from inside the VM faults.
        if (ram_in_layer && (g_cpu_workers.resident || host_page_bytes() != 4096)) return false;
        for (unsigned k = 1; k <= WORKERS; ++k) pool.workers.emplace_back([this, k] { worker_loop(k); });
    }
    pool.started = true;
    return true;
}

bool core::host_work_one(u32 worker, bool compiles) {
    const u64 from = host_clock.counter();
    const bool job = !helper_thread && work_one();
    if (!job && !(compiles && ci.work_one())) return false;
    // The ticks with the kind in the low bit (a shared job 1, a compile 0), so the longest says which it was.
    const u64 took = (host_clock.counter() - from) << 1 | (job ? 1 : 0);
    host_work_count[worker].fetch_add(1, std::memory_order_relaxed);
    host_work_ticks[worker].fetch_add(took >> 1, std::memory_order_relaxed);
    for (u64 was = host_work_longest[worker].load(std::memory_order_relaxed);
         took > was && !host_work_longest[worker].compare_exchange_weak(was, took, std::memory_order_relaxed);) {}
    return true;
}

bool core::work_one() {
    if (!work.waiting.load(std::memory_order_acquire)) return false;
    std::function<void()> job;
    {
        const std::lock_guard held(work.lock);
        if (work.jobs.empty()) return false;
        job = std::move(work.jobs.back());
        work.jobs.pop_back();
        work.waiting.fetch_sub(1, std::memory_order_acq_rel);
    }
    job();
    work.unfinished.fetch_sub(1, std::memory_order_acq_rel);
    return true;
}

void core::wake_workers() {
    pool.kick.fetch_add(1, std::memory_order_release);
    if (g_cpu_workers.start) {
        // The helper takes the shared jobs where there is one: the guest threads' hosts are left be.
        if (helper_thread) g_cpu_workers.wake(g_cpu_workers.host, HELPER);
        else
            for (unsigned k = 1; k < THREADS; ++k) g_cpu_workers.wake(g_cpu_workers.host, k);
    } else pool.kick.notify_all();
}

// The helper's loop: the shared jobs as they come, asleep between them, until the workers stop.
int core::helper_loop() {
    const bool el1 = g_cpu_workers.start != nullptr;
    for (;;) {
        if (pool.quit) return 0;
        if (work_one()) continue;
        const u32 k = pool.kick.load(std::memory_order_acquire);
        if (pool.quit) return 0;
        if (work.waiting.load(std::memory_order_acquire)) continue;
        if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
        else pool.kick.wait(k, std::memory_order_acquire);
    }
}

// The compile thread's loop: the JIT's queued compiles as they come, asleep between them, until the workers stop.
int core::compiler_loop() {
    name_host_thread("PowerPC JIT compiles");
    const bool el1 = g_cpu_workers.start != nullptr;
    for (;;) {
        if (pool.quit) return 0;
        // The dropped blocks the timeline's thread left to this one (free_collect): here alone, in front of the compiles.
        if (ci.collect_waiting()) {
            ci.collect_asked_now();
            continue;
        }
        // The audio's millisecond, where the helper is long at something else (ask_for_audio).
        if (audio_asked.load(std::memory_order_acquire) && audio_asked.exchange(false, std::memory_order_acq_rel)) audio_work(AUDIO_BY_COMPILER);
        if (ci.work_one()) continue;
        const u32 k = pool.kick.load(std::memory_order_acquire);
        if (pool.quit) return 0;
        if (el1) {
            // (Said before the queue is looked at once more, a full barrier between, as wake_compiler queues before it asks.)
            compiler_asleep.store(true, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (!ci.work_waiting() && !ci.collect_waiting() && !audio_asked.load(std::memory_order_acquire)) g_cpu_workers.sleep(g_cpu_workers.host);
            compiler_asleep.store(false, std::memory_order_relaxed);
        } else if (!ci.work_waiting() && !ci.collect_waiting() && !audio_asked.load(std::memory_order_acquire)) pool.kick.wait(k, std::memory_order_acquire);
    }
}

void core::submit_shared(std::function<void()> &&job) {
    {
        const std::lock_guard held(work.lock);
        work.unfinished.fetch_add(1, std::memory_order_acq_rel);
        work.jobs.push_back(std::move(job));
        work.waiting.fetch_add(1, std::memory_order_release);
    }
    wake_workers();
}

void core::run_shared(std::vector<std::function<void()>> &&jobs) {
    if (!pool.started || threaded) {
        for (auto &job : jobs) job();
        return;
    }
    {
        const std::lock_guard held(work.lock);
        work.unfinished.fetch_add(static_cast<u32>(jobs.size()), std::memory_order_acq_rel);
        for (auto &job : jobs) work.jobs.push_back(std::move(job));
        work.waiting.fetch_add(static_cast<u32>(jobs.size()), std::memory_order_release);
    }
    wake_workers();
    while (work.unfinished.load(std::memory_order_acquire))
        if (!work_one()) emu_cpu_relax();
}

void core::wake_compiler() {
    if (!pool.started) return;
    pool.kick.fetch_add(1, std::memory_order_release);
    if (g_cpu_workers.start) {
        // The compile thread where there is one, if it sleeps (a wake takes the host some 13 us, half of what a trace takes to
        // compile; awake, it goes on until the queue is empty). Free running on six hosts, it alone (the guest threads' take
        // none); on three, a worker without a core of its own beside it for each 8 it is behind.
        const bool free = free_running.load(std::memory_order_acquire);
        if (compile_thread) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (compiler_asleep.load(std::memory_order_relaxed) && compiler_asleep.exchange(false, std::memory_order_acq_rel))
                g_cpu_workers.wake(g_cpu_workers.host, COMPILER);
            if (free && !core_mode) return;
            if (const u32 behind = ci.queue_length(); !behind || behind % 8) return;
        }
        // One worker, in turn (a wake before its sleep ends that sleep at once).
        for (u32 tries = 0; tries < THREADS; ++tries) {
            const u32 next = pool.next_wake.fetch_add(1, std::memory_order_relaxed) % (THREADS - 1) + 1;
            if (free && core_mode && runs_core(next)) continue;
            g_cpu_workers.wake(g_cpu_workers.host, next);
            break;
        }
    } else if (compile_thread) pool.kick.notify_all(); // (one alone might be the helper's)
    else pool.kick.notify_one();
}
