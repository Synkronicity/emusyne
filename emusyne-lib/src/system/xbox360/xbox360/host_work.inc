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

// On the command processor's host thread: `fn` run by its vCPU inside the VM, waited for (gpu_vm_errand). Anywhere
// else, run here.
bool core::gpu_errands_now() const {
    // XBOX360_GPU_ERRAND=0 (a test switch): run here even on the host thread, as before (it corrupts memory).
    static const bool errands = !(test_env("XBOX360_GPU_ERRAND") && test_env("XBOX360_GPU_ERRAND")[0] == '0');
    return errands && tls_gpu_host && gpu_on_host.load(std::memory_order_acquire);
}

bool core::in_gpu_vcpu(bool (*fn)(const u64 *args), u64 a0, u64 a1, u64 a2, u64 a3) {
    if (!gpu_errands_now()) {
        const u64 args[4]{a0, a1, a2, a3};
        return fn(args);
    }
    gpu_errand.fn = fn;
    gpu_errand.args[0] = a0, gpu_errand.args[1] = a1, gpu_errand.args[2] = a2, gpu_errand.args[3] = a3;
    gpu_errand.done.store(false, std::memory_order_relaxed);
    gpu_errand.posted.store(true, std::memory_order_release);
    g_cpu_workers.wake(g_cpu_workers.host, GPUT);
    std::unique_lock held(free_bells[GPUT].lock);
    free_bells[GPUT].cv.wait(held, [&] { return gpu_errand.done.load(std::memory_order_acquire); });
    return gpu_errand.result;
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
        if (ci.work_one()) continue;
        const u32 k = pool.kick.load(std::memory_order_acquire);
        if (pool.quit) return 0;
        if (el1) {
            // (Said before the queue is looked at once more, a full barrier between, as wake_compiler queues before it asks.)
            compiler_asleep.store(true, std::memory_order_relaxed);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            if (!ci.work_waiting() && !ci.collect_waiting()) g_cpu_workers.sleep(g_cpu_workers.host);
            compiler_asleep.store(false, std::memory_order_relaxed);
        } else if (!ci.work_waiting() && !ci.collect_waiting()) pool.kick.wait(k, std::memory_order_acquire);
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
