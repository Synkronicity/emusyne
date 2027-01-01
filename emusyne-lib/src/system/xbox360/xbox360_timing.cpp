// The threads' decrementers on the host's clock, how long a host thread waits by it, and the clock held for a pause.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "component/cpu/ppc/jit/ppc_jit.h"
#include "helpers/cpu_workers.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "gpu/xenos_tiling.h"
#include "xbox360_bus.h"
#include "xbox360_internal.h"
#include "xbox360_patches.h"

namespace XBOX360 {
u64 core::dec_counter(PPC::core &c) {
    if (c.dec_deadline == ~0ull) return ~0ull;
    const u64 now = host_clock.counter(), tb = c.read_tb();
    if (c.dec_deadline <= tb) return now;
    // A time base tick is 64 machine cycles at 3.2 GHz.
    const u64 ticks = c.dec_deadline - tb;
    if (ticks >> 57) return now + static_cast<u64>(static_cast<unsigned __int128>(ticks) * 64 * host_clock.counter_hz / 3'200'000'000ull);
    return now + tick_per_mc.floor(ticks * 64);
}

// The calling thread's own vCPU timer, for its decrementer (free running at EL1): its handler
// arms the event pages, so native code leaves at its next block entry and the chunk loop takes it.
void core::arm_dec(PPC::core &c, bool fired) {
    if (core_mode) {
        core_arm(worker_of(c.regs.pir), fired);
        return;
    }
    // Thread 0's one timer is for its decrementer or the timeline's next event, whichever comes
    // first: a decrementer written mid-chunk (mtdec, often its longest count, 43 s) must not put
    // the timeline's off, or thread 0's chunk, which only a timer or a kick ends, runs on that long.
    if (c.regs.pir == 0 && !device_timeline) {
        if (const u64 at = std::min(dec_counter(c), timeline_due ? timeline_due : ~u64{0}); at != ~0ull && (at != timer_at[0] || fired)) {
            host_clock.arm(at);
            timer_at[0] = at;
            dec_armed[0] = ~0ull;
        }
        return;
    }
    u64 &armed = dec_armed[c.regs.pir];
    if (c.dec_deadline == armed && !fired) return;
    armed = c.dec_deadline;
    timer_at[c.regs.pir] = 0;
    if (const u64 at = dec_counter(c); at != ~0ull) {
        host_clock.arm(at);
        timer_at[c.regs.pir] = at;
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

void core::core_wait(u32 w, u64 until) {
    const auto [a, b] = turns_of(w);
    free_bell &ba = free_bells[a], &bb = free_bells[b];
    // A ring of either since they were last looked at: they look again first. The bells stay as they are, for each one's turn to
    // take (core_loop): cleared here, the second thread's was lost to the first one's turn, which then had no end, and where the
    // first spun for the second (the kernel's rendezvous) both stood until its decrementer ran out, 43 s later (one boot in
    // eight of a game's, 2026-12-22).
    if (ba.rung.load(std::memory_order_seq_cst) || bb.rung.load(std::memory_order_seq_cst)) return;
    for (u32 t = a; t <= b; ++t) {
        if (const u64 d = dec_counter(threads[t]); d != ~0ull && (!until || d < until)) until = d;
        if (park_until[t] && (!until || park_until[t] < until)) until = park_until[t];
    }
    const auto done = [&] {
        return ba.rung.load(std::memory_order_seq_cst) || bb.rung.load(std::memory_order_seq_cst) || !free_running.load(std::memory_order_acquire) ||
               pool.quit || (until && host_clock.counter() >= until) || ci.work_waiting() ||
               (!helper_thread && work.waiting.load(std::memory_order_acquire));
    };
    if (until && until != core_timer_at[w]) {
        host_clock.arm(until);
        core_timer_at[w] = until;
    }
    // A wait that ends with a yield's park (XBOX360_YIELD_NOW_US, XBOX360_YIELD_US), before either decrementer, may end
    // late: the host's sleep then takes the whole wait on its timer. A precise sleep on HVF ends its timer 60 us early
    // and spins the rest out, a quarter of a 200 us park and more; the park's end is no deadline of the game's.
    // XBOX360_YIELD_LAX=0: precise, as before.
    // So does one that ends with any other park's look or limit (the poll park's and the waiting loop's look at their
    // bytes every 100 us, the GPU wait's limit): none is a deadline of the game's either, and a look every 100 us with
    // 60 us of each spun left such a park mostly spinning (Ridge Racer 6 1.36 -> 0.75 cores, Call of Duty 2 1.42 ->
    // 1.01, Mirror's Edge 1.20 -> 0.97, the same rates). XBOX360_PARK_LAX=0: those precise, as before.
    bool lax = false;
    if (until && (yield_lax || park_lax) && g_cpu_workers.lax_sleep) {
        const u32 timed = yield_parked.load(std::memory_order_relaxed);
        for (u32 t = a; t <= b; ++t) lax = lax || (park_until[t] == until && ((timed >> t) & 1 ? yield_lax : park_lax));
        for (u32 t = a; t <= b; ++t) lax = lax && dec_counter(threads[t]) > until;
    }
    ba.sleeping.store(1, std::memory_order_seq_cst);
    bb.sleeping.store(1, std::memory_order_seq_cst);
    late_slept[a].store(host_clock.counter(), std::memory_order_relaxed);
    late_slept[b].store(host_clock.counter(), std::memory_order_relaxed);
    if (lax) g_cpu_workers.lax_sleep(g_cpu_workers.host, true);
    while (!done()) g_cpu_workers.sleep(g_cpu_workers.host);
    if (lax) g_cpu_workers.lax_sleep(g_cpu_workers.host, false);
    // Before either's bell is looked at again (core_loop): a ringer that still saw them asleep only wakes.
    ba.sleeping.store(0, std::memory_order_seq_cst);
    bb.sleeping.store(0, std::memory_order_seq_cst);
}

void core::core_arm(u32 w, bool fired) {
    const auto [a, b] = turns_of(w);
    u64 at = std::min(dec_counter(threads[a]), dec_counter(threads[b]));
    if (core_slice_end[w]) at = std::min(at, core_slice_end[w]);
    // The next look at whether a thread only waits (wait_look_at) is the running thread's alone: the other's is taken at its own
    // turn, and one in the idle loop, stopped or suspended takes none. Counted for both, a look past due set the timer in the
    // past again at every guard, and the running thread got nowhere (Call of Duty 2: 106 million of 109 million settings, no
    // picture from frame 2,900 on).
    for (u32 t = a; t <= b; ++t) {
        if (park_until[t]) at = std::min(at, park_until[t]);
        else if (wait_look_at[t] && tls_cpu == &threads[t]) at = std::min(at, wait_look_at[t]);
    }
    if (at == ~0ull || (at == core_timer_at[w] && !fired)) return;
    host_clock.arm(at);
    core_timer_at[w] = at;
}

void core::set_wait_ticks() {
    const u64 hz = host_clock.counter_hz;
    const auto us = [&](const char *name, u64 fallback) {
        const char *v = test_env(name);
        return v ? std::strtoull(v, nullptr, 10) : fallback;
    };
    // XBOX360_PARK_US: the GPU wait's park's limit (1000; 0, no parks); XBOX360_POLL_CHECK_US (100) how often a
    // poll-parked thread looks at its word, XBOX360_POLL_MOST_US (2000) its longest park; a yield's return to its loop
    // within 200 us.
    // XBOX360_YIELD_US: a zero-length delay's wait (native_call::delay_yield). On macOS 200 us by default, with three
    // host threads only (yield_by_default: six host threads there are as they were); elsewhere none unless it is set;
    // XBOX360_YIELD_US=0 turns it off anywhere. The owner's condition as for the yield's below: no game slower. On an M4
    // over the 29 discs (X360_SWEEP.md, s16): BioShock 2 1.41 -> 1.15 cores, Dishonored 1.03 -> 0.87, Mass Effect 2
    // 1.36 -> 1.15, BioShock Infinite 1.31 -> 1.20, Mass Effect and Ridge Racer 6 4% less, no game that parks more
    // than 3% up, no 5 s step lower in any.
#if defined(__APPLE__)
    constexpr u64 yield_default_us = 200;
#else
    constexpr u64 yield_default_us = 0;
#endif
    yield_by_default = !test_env("XBOX360_YIELD_US") && yield_default_us != 0;
    yield_ticks = real_time ? hz * us("XBOX360_YIELD_US", yield_default_us) / 1'000'000 : 0;
    {
        const char *l = test_env("XBOX360_YIELD_LAX");
        yield_lax = !(l && l[0] == '0');
        const char *p = test_env("XBOX360_PARK_LAX");
        park_lax = !(p && p[0] == '0');
    }
    // XBOX360_YIELD_SPIN_US: how long a row of zero-length delays spins before its first park with three host threads (50).
    delay_spin = hz * us("XBOX360_YIELD_SPIN_US", 50) / 1'000'000;
    // The yield sleep's wait (native_call::yield_now). On macOS 200 us by default, with three host threads only
    // (yield_now_by_default: the patch is written where core_mode holds); elsewhere none unless XBOX360_YIELD_NOW_US is
    // set; XBOX360_YIELD_NOW_US=0 turns it off anywhere. The owner's condition for the Mac's default, 2026-12-25: that
    // no game is slower. On an M4 over the 29 discs (X360_SWEEP.md, s14): Fable II 1.21 -> 0.88 cores at its menu and
    // 1.67 -> 1.14 in play, Metal Gear Solid V 1.64 -> 1.31, their rates the same or higher; Halo 3, Dead Space 2 and
    // two more park now and then at the same rates; the other 23 never park. Other hosts, and six host threads, keep
    // their own question.
#if defined(__APPLE__)
    constexpr u64 yield_now_default_us = 200;
#else
    constexpr u64 yield_now_default_us = 0;
#endif
    yield_now_by_default = !test_env("XBOX360_YIELD_NOW_US") && yield_now_default_us != 0;
    yield_now_ticks = real_time ? hz * us("XBOX360_YIELD_NOW_US", yield_now_default_us) / 1'000'000 : 0;
    park_most = real_time ? hz * us("XBOX360_PARK_US", 1000) / 1'000'000 : 0;
    poll_check = hz * std::max<u64>(1, us("XBOX360_POLL_CHECK_US", 100)) / 1'000'000;
    poll_most = hz * std::max<u64>(1, us("XBOX360_POLL_MOST_US", 2000)) / 1'000'000;
    poll_recent = hz / 5000;
}

void core::begin_hold() {
    const std::lock_guard guard(hold_lock);
    if (!free_running.load(std::memory_order_acquire) || free_hold.load(std::memory_order_relaxed)) return;
    // Three cores: thread 0's core runs only inside frames, which stop with the pause (its two threads held so); the other two
    // cores hold their threads at their next turn (core_hold).
    held_threads.store(!core_mode ? 0u : shares_core(0) ? 3u : 1u, std::memory_order_relaxed);
    hold_began = std::chrono::steady_clock::now();
    hold_frame = std::atomic_ref<u64>(frames).load(std::memory_order_relaxed);
    free_hold.store(true, std::memory_order_seq_cst);
    // A running thread kicked out of its chain (it looks at the hold between chunks), a sleeping one rung.
    for (u32 t = 1; t < THREADS; ++t) free_wake(t);
    std::fprintf(stderr, "[xbox360] paused at frame %llu (%llu machine cycles): the six threads held\n",
                 static_cast<unsigned long long>(hold_frame),
                 static_cast<unsigned long long>(std::atomic_ref<u64>(machine_cycles).load(std::memory_order_relaxed)));
}

// Each thread's time base against the machine's (the shared one, at the timeline's time): ahead by what it read past the
// machine's time (a live read between the timeline's steps: well under a millisecond). At a pause's end, before any
// thread runs: a thread far ahead had read the time on through the pause.
void core::log_time_bases(const char *when) {
    char line[256];
    int used = std::snprintf(line, sizeof line, "[xbox360] %s: the threads' time bases ahead of the machine's:", when);
    for (u32 t = 0; t < THREADS && used > 0 && used < static_cast<int>(sizeof line); ++t) {
        const u64 shared = std::atomic_ref<u64>(threads[t].shared->tb).load(std::memory_order_relaxed);
        const double ahead_ms = static_cast<double>(static_cast<i64>(threads[t].tb_seen - shared)) * 64.0 / 3.2e6;
        used += std::snprintf(line + used, sizeof line - used, " t%u %.2f ms", t, ahead_ms);
    }
    std::fprintf(stderr, "%s\n", line);
}

void core::end_hold() {
    const std::lock_guard guard(hold_lock);
    if (!free_hold.load(std::memory_order_relaxed)) return;
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - hold_began).count();
    const u32 held = held_threads.load(std::memory_order_acquire);
    log_time_bases("play");
    free_hold.store(false, std::memory_order_seq_cst);
    for (u32 t = 1; t < THREADS; ++t) free_wake(t);
    // The pause is not a gap between pictures.
    const u64 paused = static_cast<u64>(seconds * static_cast<double>(host_clock.counter_hz));
    if (hitch_counter) hitch_counter += paused, hitch_at += paused;
    if (hitch_switch) hitch_switch += paused;
    if (switch_at.load(std::memory_order_relaxed)) switch_at.fetch_add(paused, std::memory_order_relaxed);
    hitch_still = 0;
    std::fprintf(stderr, "[xbox360] play after %.1f s paused at frame %llu\n", seconds, static_cast<unsigned long long>(hold_frame));
    for (u32 t = 1; t < THREADS; ++t) {
        if (held >> t & 1) continue;
        PPC::core &c = threads[t];
        std::fprintf(stderr, "[xbox360] paused: thread %u was never held (where %u, pc %08llx, suspended %d, asleep %d)\n", t,
                     free_where[t].load(std::memory_order_relaxed), static_cast<unsigned long long>(c.regs.pc & 0xffffffff),
                     std::atomic_ref<bool>(c.suspended).load(std::memory_order_relaxed) ? 1 : 0,
                     free_bells[t].sleeping.load(std::memory_order_relaxed) ? 1 : 0);
    }
}
} // namespace XBOX360
