// Free running: the GPU's steps the timeline owes (advance_machine), under the GPU's lock only, the
// machine's let go: the millisecond's tick, the display's events where due, a held ring's poll.
bool core::gpu_steps() {
    if (!gpu_tick_owed && !gpu_poll_owed && std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) < xenos_gpu.display_due)
        return true;
    // Another thread runs the command processor (a write pointer's ring, under the GPU's lock): the
    // steps stay owed, and this thread goes back to its own guest code rather than spin for the
    // lock (thread 0, whose host thread the timeline rides, lost half its time so in CoD2's level).
    const gpu_guard held(*this, gpu_guard::try_t{});
    if (threaded && !held.locked) {
        ++gpu_steps_deferred;
        return true;
    }
    const u64 now = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    char why[200];
    bool ok = true;
    if (gpu_tick_owed) {
        gpu_tick_owed = false;
        ok = xenos_gpu.tick(now, why, sizeof why);
    }
    if (ok && now >= xenos_gpu.display_due) ok = xenos_gpu.display_events(now, why, sizeof why);
    if (ok && gpu_poll_owed) {
        gpu_poll_owed = false;
        if (xenos_gpu.cp.held()) ok = xenos_gpu.poll(now, why, sizeof why);
    }
    if (!ok) {
        const machine_guard guard(*this);
        cpu().stop("%s", why);
    }
    return ok;
}

// The device thread (DEVICE): asleep until free running, then the GPU's work as it comes
// (device_turn) and asleep between (a vCPU's WFI; while a ring is held, until its next poll), until
// free running stops. It runs no guest code: the guest threads' kicks and compiles are not its.
int core::device_loop() {
    // The host's vCPU for it, with the machine not asking for it (XBOX360_DEVICE_THREAD=0): done.
    if (!device_thread) return 0;
    const bool el1 = g_cpu_workers.start != nullptr;
    bool bound = false;
    for (;;) {
        while (!pool.quit && !free_running.load(std::memory_order_acquire)) {
            const u32 k = pool.kick.load(std::memory_order_acquire);
            if (pool.quit || free_running.load(std::memory_order_acquire)) break;
            if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
            else pool.kick.wait(k, std::memory_order_acquire);
        }
        if (pool.quit) return 0;
        if (!bound) {
            // A vCPU record of its own in the host memory layer (the RAM write log's sessions).
            // (The command processor's, where it runs here.)
            if (ram_in_layer) PPC::host_mmu::bind_thread(gpu_thread ? DEVICE + 1 : DEVICE);
            bound = true;
        }
        free_inside.fetch_add(1, std::memory_order_acq_rel);
        bool failed = false;
        while (free_running.load(std::memory_order_acquire) && !pool.quit) {
            // The machine stops (failed): free running ends.
            u64 until = 0;
            if (jitter_permille) jitter(DEVICE);
            if (!failed && device_timeline && !device_timeline_step(until)) failed = true;
            if (gpu_thread) {
                // The GPU's part is its own thread's: rung where the timeline owes it a step.
                if (gpu_tick_owed.load(std::memory_order_acquire)) free_wake(GPUT);
                free_where[DEVICE].store(3, std::memory_order_relaxed);
                free_wait(DEVICE, failed ? 0 : until);
                continue;
            }
            if (!failed && !device_turn(DEVICE)) failed = true;
            free_where[DEVICE].store(3, std::memory_order_relaxed);
            if (!failed && xenos_gpu.cp.held()) until = until ? std::min(until, device_poll_at) : device_poll_at;
            // A turn the GPU's lock put off (device_turn): tried again in 0.1 ms (or a poll's time, if longer).
            if (device_retry_soon) {
                device_retry_soon = false;
                const u64 soon = host_clock.counter() + std::max<u64>(device_poll_ticks, host_clock.counter_hz / 10000);
                until = until ? std::min(until, soon) : soon;
            }
            free_wait(DEVICE, failed ? 0 : until);
        }
        if (el1 && timer_at[DEVICE]) {
            host_clock.disarm();
            timer_at[DEVICE] = 0;
        }
        if (free_inside.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (el1) g_cpu_workers.wake(g_cpu_workers.host, 0);
            else free_inside.notify_all();
        }
    }
}

// The GPU's thread (GPUT): the command processor's work as it comes (device_turn): the ring's posted write pointer, the
// millisecond's retry of what it holds back, a held ring's polls. It may wait for the renderer; nothing waits for it.
int core::gpu_loop() {
    // On the host (gpu_on_host): no vCPU to sleep or arm a timer on; its waits are the bell's condition variable. The
    // machine's own threads are still the VM's (`vm`): the last out of free running wakes the machine's vCPU, not a
    // waiter on the atomic (on the host the machine thread had waited for ever in free_stop: its stall at a load).
    const bool vm = g_cpu_workers.start != nullptr;
    const bool el1 = vm && !gpu_on_host.load(std::memory_order_acquire);
    bool bound = false;
    for (;;) {
        while (!pool.quit && !free_running.load(std::memory_order_acquire)) {
            const u32 k = pool.kick.load(std::memory_order_acquire);
            if (pool.quit || free_running.load(std::memory_order_acquire)) break;
            if (el1) g_cpu_workers.sleep(g_cpu_workers.host);
            else if (gpu_on_host.load(std::memory_order_acquire)) {
                std::unique_lock held(free_bells[GPUT].lock);
                free_bells[GPUT].cv.wait_for(held, std::chrono::milliseconds(1));
            } else pool.kick.wait(k, std::memory_order_acquire);
        }
        if (pool.quit) return 0;
        if (!bound) {
            if (ram_in_layer) PPC::host_mmu::bind_thread(DEVICE); // the command processor's record (the RAM write log's sessions)
            bound = true;
        }
        free_inside.fetch_add(1, std::memory_order_acq_rel);
        bool failed = false;
        while (free_running.load(std::memory_order_acquire) && !pool.quit) {
            u64 until = 0;
            if (jitter_permille) jitter(GPUT);
            if (!failed && !device_turn(GPUT)) failed = true;
            free_where[GPUT].store(3, std::memory_order_relaxed);
            if (!failed && xenos_gpu.cp.held()) until = device_poll_at;
            if (device_retry_soon) {
                device_retry_soon = false;
                const u64 soon = host_clock.counter() + std::max<u64>(device_poll_ticks, host_clock.counter_hz / 10000);
                until = until ? std::min(until, soon) : soon;
            }
            free_wait(GPUT, failed ? 0 : until);
        }
        if (el1 && timer_at[GPUT]) {
            host_clock.disarm();
            timer_at[GPUT] = 0;
        }
        if (free_inside.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            if (vm) g_cpu_workers.wake(g_cpu_workers.host, 0);
            else free_inside.notify_all();
        }
    }
}
