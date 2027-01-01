void core::run_parallel(u64 slice, const std::array<bool, 6> &runs) {
    constexpr unsigned WORKERS = THREADS - 1;
    const bool el1 = g_cpu_workers.start != nullptr;
    if (!ensure_workers()) {
        threads[0].stop("threaded mode: the host could not start the CPU workers");
        return;
    }
    pool.runs = runs;
    pool.slice = slice;
    pool.remaining.store(WORKERS, std::memory_order_release);
    threaded = true;
    ci.shared = true;
    pool.generation.fetch_add(1, std::memory_order_release);
    pool.kick.fetch_add(1, std::memory_order_release);
    if (el1)
        for (unsigned k = 1; k <= WORKERS; ++k) g_cpu_workers.wake(g_cpu_workers.host, k);
    else pool.kick.notify_all();
    if (runs[0]) {
        tls_cpu = &threads[0];
        if (ci_enabled) ci.run(threads[0], slice);
        else threads[0].run(slice);
        tls_cpu = nullptr;
    }
    while (pool.remaining.load(std::memory_order_acquire)) {
        if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
        else pool.remaining.wait(pool.remaining.load(std::memory_order_acquire), std::memory_order_acquire);
    }
    threaded = false;
    // No thread is inside a block now: the ones dropped during the quantum go.
    ci.shared = false;
    ci.collect();
}
