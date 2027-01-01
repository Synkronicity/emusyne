void core::free_wake(u32 t) {
    free_bell &b = free_bells[t];
    b.rung.store(1, std::memory_order_seq_cst);
    // The command processor's thread on the host (gpu_on_host): its condition variable.
    if (t == GPUT && gpu_on_host.load(std::memory_order_acquire)) {
        { const std::lock_guard held(b.lock); }
        b.cv.notify_one();
        return;
    }
    const bool asleep = b.sleeping.load(std::memory_order_seq_cst);
    if (t < THREADS) late_wake[t].store(host_clock.counter() << 1 | (asleep ? 1 : 0), std::memory_order_relaxed);
    if (core_mode && t < THREADS) {
        const u32 w = worker_of(t);
        if (asleep) {
            g_cpu_workers.wake(g_cpu_workers.host, w);
            return;
        }
        // Its core's host thread is the caller's: the other thread's chain (if it is in one) leaves
        // soon, for this one's turn. Another host thread's: kicked, whichever of the two it runs.
        if (tls_core == static_cast<int>(w)) {
            if (tls_cpu && tls_cpu != &threads[t]) ci.leave_soon();
        } else if (g_cpu_workers.kick && !kicks_off) {
            ++free_kicks;
            // Whichever of the two runs leaves at its next guard store by its word, with no interrupt sent; a chain of the
            // CI's at its chunk's end.
            if (ci.asks_by_word()) {
                PPC::jit::ask_leave(threads[t]);
                if (shares_core(t)) PPC::jit::ask_leave(threads[t ^ 1]);
            } else g_cpu_workers.kick(g_cpu_workers.host, w);
        }
        return;
    }
    if (!asleep) {
        // Running: stopped at its next native block entry (its kick handler arms its event pages),
        // unless the caller is that thread (it looks between its chunks). Without kicks it takes
        // the interrupt at its chunk's end.
        if (t < THREADS && g_cpu_workers.kick && !kicks_off && tls_cpu != &threads[t]) {
            ++free_kicks;
            if (ci.asks_by_word()) PPC::jit::ask_leave(threads[t]);
            else g_cpu_workers.kick(g_cpu_workers.host, t);
        }
        return;
    }
    if (g_cpu_workers.start) g_cpu_workers.wake(g_cpu_workers.host, t);
    else {
        { const std::lock_guard held(b.lock); }
        b.cv.notify_one();
    }
}

void core::free_wait(u32 t, u64 until) {
    free_bell &b = free_bells[t];
    // A ring since the thread's state was last looked at: look again first.
    if (b.rung.exchange(0, std::memory_order_acq_rel)) return;
    const auto done = [&] {
        return b.rung.load(std::memory_order_seq_cst) || !free_running.load(std::memory_order_acquire) || pool.quit ||
               (until && host_clock.counter() >= until) ||
               (t && t < THREADS &&
                ((!compile_thread && ci.work_waiting()) || (!helper_thread && work.waiting.load(std::memory_order_acquire))));
    };
    static const bool watch = test_env("XBOX360_FREE_DEBUG") != nullptr;
    if (watch && !until && t && t < THREADS) until = host_clock.counter() + host_clock.counter_hz;
    // Its own decrementer's expiry ends the sleep too (rule 5).
    if (dec_local && t < THREADS && !free_hold.load(std::memory_order_relaxed)) {
        if (const u64 d = dec_counter(threads[t]); d != ~0ull && (!until || d < until)) until = d;
    }
    if (!t) {
        free_until0.store(until, std::memory_order_relaxed);
        free_where[0].store(3, std::memory_order_relaxed);
    }
    // The command processor's thread on the host (gpu_on_host): a condition variable, its deadline in the VM's counter
    // (host_clock.counter() converts it there) waited for as so long from now; no WFI, no vCPU timer.
    if (t == GPUT && gpu_on_host.load(std::memory_order_acquire)) {
        std::unique_lock held(b.lock);
        b.sleeping.store(1, std::memory_order_seq_cst);
        while (!done()) {
            if (!until) {
                b.cv.wait_for(held, std::chrono::milliseconds(1));
                continue;
            }
            const u64 now = host_clock.counter();
            if (now >= until) break;
            const auto ns = static_cast<i64>(static_cast<double>(until - now) * 1e9 / static_cast<double>(host_clock.counter_hz));
            b.cv.wait_for(held, std::chrono::nanoseconds(std::max<i64>(ns, 1000)));
        }
        b.sleeping.store(0, std::memory_order_relaxed);
        b.rung.exchange(0, std::memory_order_seq_cst); // (as below)
        return;
    }
    if (g_cpu_workers.start) {
        // A vCPU's WFI: a wake (free_wake, a queued compile's) ends it, and the service timer
        // where there is a deadline. Writing the timer traps to the hypervisor: armed only where
        // the deadline is new, and left armed past an early wake (its expiry, later, while the
        // thread runs, wakes it for nothing: the thread looks at its decrementer between chunks).
        // XBOX360_TIMER_CHURN=1: armed for every wait and disarmed after it, as before.
        static const bool churn = test_env("XBOX360_TIMER_CHURN") != nullptr;
        if (until && (churn || until != timer_at[t])) {
            host_clock.arm(until);
            timer_at[t] = until;
            dec_armed[t] = ~0ull;
        }
        b.sleeping.store(1, std::memory_order_seq_cst);
        if (t < THREADS) late_slept[t].store(host_clock.counter(), std::memory_order_relaxed);
        while (!done()) {
            g_cpu_workers.sleep(g_cpu_workers.host);
            if (t < THREADS) late_wfi[t].fetch_add(1, std::memory_order_relaxed);
        }
        b.sleeping.store(0, std::memory_order_relaxed);
        if (until && churn) {
            host_clock.disarm();
            timer_at[t] = 0;
            dec_armed[t] = ~0ull;
        }
        if (watch && t && t < THREADS) free_watchdog();
    } else {
        // Process mode: a condition variable, a worker's sleep at most a millisecond (a queued
        // compile does not ring it).
        std::unique_lock held(b.lock);
        b.sleeping.store(1, std::memory_order_seq_cst);
        if (until)
            b.cv.wait_until(held, std::chrono::steady_clock::time_point(std::chrono::steady_clock::duration(until)), done);
        else b.cv.wait_for(held, std::chrono::milliseconds(1), done);
        b.sleeping.store(0, std::memory_order_relaxed);
    }
    // A full barrier: what the ringer wrote before it rang is seen by whoever looks after this.
    b.rung.exchange(0, std::memory_order_seq_cst);
}
