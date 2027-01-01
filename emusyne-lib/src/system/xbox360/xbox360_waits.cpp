// Threads that only wait, known by their code: wait sites parked at their first turn, polling loops found from a yield.
#include <algorithm>
#include <cstdio>
#include <cstring>

#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "component/cpu/ppc/jit/ppc_jit.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "gpu/xenos_tiling.h"
#include "xbox360_bus.h"
#include "xbox360_internal.h"
#include "xbox360_patches.h"

namespace XBOX360 {
void core::scan_code_page(u32 page) {
    const u64 base = u64{page} << 12;
    if (!ram || base + 0x1000 > RAM_SIZE) return;
    if (!title_fixes.empty()) apply_title_fixes(page);
    if (static const char *off = test_env("XBOX360_BARRIERS"); core_mode && !(off && *off == '0'))
        for (u64 at = base; at < base + 0x1000; at += 4) {
            u32 loop = 0;
            if ((ram[at] & 0xfc) != 0xf8 || !spin_barrier_clear_at(ram, at, RAM_SIZE, loop)) continue;
            const auto word = [&](u64 a) { return u32{ram[a]} << 24 | u32{ram[a + 1]} << 16 | u32{ram[a + 2]} << 8 | ram[a + 3]; };
            const spin_barrier found{word(at), word(at - 20), word(at - 16), loop};
            const std::lock_guard held(barrier_lock);
            u32 n = 0;
            const u32 count = barrier_count.load(std::memory_order_relaxed);
            while (n < count && std::memcmp(&barriers[n], &found, sizeof found)) ++n;
            if (n == barriers.size()) continue;
            if (n == count) barriers[n] = found, barrier_count.store(count + 1, std::memory_order_release);
            const u32 w = PPC::HOST_CALL | (BARRIER_CALL_BASE + n);
            for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(w >> (24 - 8 * i));
            std::fprintf(stderr, "[xbox360] a spin barrier at physical %08llx lets a core's other thread out as it is cleared (XBOX360_BARRIERS)\n",
                         static_cast<unsigned long long>(at));
            report_unmodelled("xbox360 threads", "a core's two threads take turns on one host thread: a spin barrier's clearing store has the other "
                                                 "thread read its 0 at once (found by pattern, spin_barrier_clear_at)");
        }
    if (!park_most) return;
    for (u64 at = base; at < base + 0x1000; at += 4) {
        if (ram[at] != 0x7c || ram[at + 1] != 0x42 || ram[at + 2] != 0x13 || ram[at + 3] != 0x78) continue;
        if (!d3d_gpu_wait_at(ram, at, RAM_SIZE)) continue;
        const u32 w = native_call_word(native_call::gpu_wait_park);
        for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(w >> (24 - 8 * i));
        if (park_sites.fetch_add(1, std::memory_order_relaxed) < 8)
            std::fprintf(stderr, "[xbox360] D3D's wait for the GPU at physical %08llx parks its thread until an event (XBOX360_PARK_US)\n",
                         static_cast<unsigned long long>(at));
        report_unmodelled("xbox360 D3D", "D3D's wait for the GPU parks its thread until an event (an interrupt, an end of interrupt, a GPU write the "
                                         "CPU can see) or the park's limit, in place of its polite spin (found by pattern, d3d_gpu_wait_at)");
    }
}

// The park's host call put over the place a look found on its loop (wait_loop::site). False where it cannot be: every number
// used, the place taken out before, or its word no longer the one the look read.
u32 core::wait_site_install(const wait_loop &w) {
    const std::lock_guard held(wait_lock);
    u32 n = 0;
    const u32 count = wait_site_count.load(std::memory_order_relaxed);
    while (n < count && wait_sites[n].ea != w.site.ea) ++n;
    if (n == WAIT_SITES || (n < count && wait_sites[n].retired.load(std::memory_order_relaxed)) || idle_top_of(w.site.ea)) return 0;
    u8 *p = ram + w.site.physical;
    if ((u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3]) != w.site.op) return 0;
    wait_site &s = wait_sites[n];
    s.ea = w.site.ea;
    s.physical = w.site.physical;
    s.displaced = w.site.op;
    s.steps.store(w.steps, std::memory_order_relaxed);
    // Known before any thread can meet the word.
    if (n == count) wait_site_count.store(count + 1, std::memory_order_release);
    __atomic_store_n(reinterpret_cast<u32 *>(p), __builtin_bswap32(PPC::HOST_CALL | (WAIT_CALL_BASE + n)), __ATOMIC_RELEASE);
    ci.invalidate_word(static_cast<u32>(w.site.physical));
    char text[64];
    PPC::disassemble(s.displaced, s.ea, text, sizeof text);
    if (n < 24)
        std::fprintf(stderr, "[xbox360] waiting loop %u: the loop through %08llx (a round of %u instructions) parks its thread at %08llx (%s) while it only waits\n",
                     n, static_cast<unsigned long long>(w.at), w.steps, static_cast<unsigned long long>(s.ea), text);
    report_unmodelled("xbox360 waiting loop", "a loop that leaves its registers and memory as they were parks its thread until a byte it read or stored "
                                              "differs or an interrupt comes (found by running a round aside; a host call over one instruction: XBOX360_WAIT_LOOPS)");
    return n + 1;
}

void core::wait_site_retire(u32 n) {
    const std::lock_guard held(wait_lock);
    wait_site &s = wait_sites[n];
    if (s.retired.exchange(true, std::memory_order_acq_rel)) return;
    u8 *p = ram + s.physical;
    if ((u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3]) == (PPC::HOST_CALL | (WAIT_CALL_BASE + n))) {
        __atomic_store_n(reinterpret_cast<u32 *>(p), __builtin_bswap32(s.displaced), __ATOMIC_RELEASE);
        ci.invalidate_word(static_cast<u32>(s.physical));
    }
    std::fprintf(stderr, "[xbox360] waiting loop %u at %08llx taken out: met %llu times, parked %llu times, %.0f ms\n", n, static_cast<unsigned long long>(s.ea),
                 static_cast<unsigned long long>(s.hits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(s.parks.load(std::memory_order_relaxed)),
                 static_cast<double>(s.ticks.load(std::memory_order_relaxed)) * 1e3 / static_cast<double>(host_clock.counter_hz));
}

// A waiting loop's own call: the instruction it displaced, then the look; a thread that only waits stops here, at the call
// (met again as it goes on: the instruction once more, to the same effect, and the next look).
bool core::wait_call(PPC::core &c, u32 n, u64 &cycles) {
    cycles = 0;
    if (n >= wait_site_count.load(std::memory_order_acquire)) return false;
    wait_site &s = wait_sites[n];
    PPC::decode(s.displaced)->exec(c, s.displaced);
    const u32 t = c.regs.pir;
    if (!wait_loops_on || s.retired.load(std::memory_order_relaxed) || !free_running.load(std::memory_order_relaxed) || &cpu() != &c || t >= THREADS ||
        c.regs.pc != c.next_address(s.ea + 4))
        return true;
    // Parked already, and here again before its chain left (the interpreter's): no second look.
    if ((wait_parked.load(std::memory_order_relaxed) >> t) & 1) {
        c.regs.pc = s.ea;
        ci.leave_soon();
        return true;
    }
    if (const u64 hits = s.hits.fetch_add(1, std::memory_order_relaxed) + 1; !(hits & 0xffff)) {
        // Under 2 us parked a meeting (131 ms over the 65,536): the call costs about what it saves.
        const u64 ticks = s.ticks.load(std::memory_order_relaxed);
        if (ticks - s.ticks_then.exchange(ticks, std::memory_order_relaxed) < host_clock.counter_hz * 0x10000 / 500'000) {
            wait_site_retire(n);
            return true;
        }
    }
    const u64 now = host_clock.counter();
    if (now < wait_quiet_until[t]) return true;
    if (!wait_park(c, now, 4 * s.steps.load(std::memory_order_relaxed) + 64)) {
        wait_quiet_until[t] = now + ((host_clock.counter_hz / 40'000) << wait_quiet_shift[t]);
        wait_quiet_shift[t] = static_cast<u8>(std::min<u32>(wait_quiet_shift[t] + 1u, 6u));
        return true;
    }
    wait_quiet_shift[t] = 0;
    s.parks.fetch_add(1, std::memory_order_relaxed);
    wait_at_site[t] = n + 1;
    wait_pc[t] = c.regs.pc = s.ea;
    ci.leave_soon();
    return true;
}

// Thread c, at its turn with no interrupt to take: parked if where it stands is a loop it can only wait in.
bool core::wait_begin(PPC::core &c) {
    const u32 t = c.regs.pir;
    const u64 now = host_clock.counter();
    // Asked (wait_round): its interrupts land in one place. The one that brought the question is most likely being handled
    // now, so the looks begin a little later (40, 120, 280, 600 and 1240 us).
    if (wait_ask[t].exchange(0, std::memory_order_relaxed) && !wait_look_at[t]) {
        wait_from_ask[t] = true;
        wait_look_soon(t, now, 5, 40);
    }
    if (!wait_look_at[t] || now < wait_look_at[t]) return false;
    wait_look_at[t] = 0;
    if (wait_park(c, now, wait_loop::MOST_STEPS)) {
        if (wait_from_ask[t]) wait_nots[t][(wait_asked_for[t].load(std::memory_order_relaxed) >> 2) & 31].shift.store(0, std::memory_order_relaxed);
        return true;
    }
    if (wait_tries[t] > 1) {
        --wait_tries[t];
        wait_delay[t] *= 2;
        wait_look_at[t] = now + wait_delay[t];
        return false;
    }
    wait_tries[t] = 0;
    if (!wait_from_ask[t]) return false;
    // Asked, and never found in such a loop: its address left alone 4 ms, then twice as long each time, a quarter of a second
    // at most.
    const u64 pc = wait_asked_for[t].load(std::memory_order_relaxed);
    wait_not &no = wait_nots[t][(pc >> 2) & 31];
    const u32 shift = no.pc.load(std::memory_order_relaxed) == pc ? std::min(no.shift.load(std::memory_order_relaxed) + 1, 6u) : 0;
    no.pc.store(pc, std::memory_order_relaxed);
    no.shift.store(shift, std::memory_order_relaxed);
    no.until.store(now + ((host_clock.counter_hz / 250) << shift), std::memory_order_release);
    return false;
}

// The threads whose interrupts keep landing on the same few addresses, asked to look whether they only wait (the timeline's
// thread, once a millisecond: the kernel's clock interrupts every thread about that often).
void core::wait_round() {
    if (!wait_loops_on || !free_running.load(std::memory_order_acquire)) return;
    const u64 now = host_clock.counter();
    if (now < wait_round_at) return;
    wait_round_at = now + host_clock.counter_hz / 1000;
    for (u32 t = 0; t < THREADS; ++t) {
        wait_sample &s = wait_samples[t];
        u64 taken = 0;
        for (const auto &n : irq_taken[t]) taken += n.load(std::memory_order_relaxed);
        if (taken == s.taken) continue;
        s.taken = taken;
        if ((wait_parked.load(std::memory_order_relaxed) >> t) & 1) continue;
        // Parked in the last 4 ms: its loop's own call or its timed looks have it in hand.
        if (const u64 at = wait_parked_at[t].load(std::memory_order_relaxed); at && now - at < host_clock.counter_hz / 250) continue;
        const u64 pc = std::atomic_ref<u64>(threads[t].regs.srr0).load(std::memory_order_relaxed);
        if (idle_parking && idle_top_of(pc)) continue;
        const bool again = std::find(s.pcs.begin(), s.pcs.end(), pc) != s.pcs.end();
        s.pcs[s.next++ % s.pcs.size()] = pc;
        if (!again) continue;
        const wait_not &no = wait_nots[t][(pc >> 2) & 31];
        if (no.pc.load(std::memory_order_relaxed) == pc && now < no.until.load(std::memory_order_acquire)) continue;
        wait_asked_for[t].store(pc, std::memory_order_relaxed);
        wait_ask[t].store(1, std::memory_order_relaxed);
        free_wake(t);
    }
}

void core::wait_report() const {
    u64 parks = 0, looks = 0;
    for (u32 t = 0; t < THREADS; ++t) parks += wait_parks[t], looks += wait_looks[t];
    if (!looks) return;
    const double hz = static_cast<double>(host_clock.counter_hz);
    std::fprintf(stderr, "[xbox360] waiting loops: %llu looks, %llu parks; by thread", static_cast<unsigned long long>(looks), static_cast<unsigned long long>(parks));
    for (u32 t = 0; t < THREADS; ++t)
        std::fprintf(stderr, " t%u %.1f s (%llu parks, %llu looks)", t, static_cast<double>(wait_ticks[t]) / hz, static_cast<unsigned long long>(wait_parks[t]),
                     static_cast<unsigned long long>(wait_looks[t]));
    std::fprintf(stderr, "\n");
    std::vector<std::pair<u64, wait_count>> loops(wait_counts.begin(), wait_counts.end());
    std::sort(loops.begin(), loops.end(), [](const auto &a, const auto &b) { return a.second.ticks > b.second.ticks; });
    for (size_t n = 0; n < std::min<size_t>(loops.size(), 12); ++n) {
        const auto &[at, k] = loops[n];
        std::fprintf(stderr, "[xbox360]   loop %08llx: %llu parks, %.1f s, longest %.0f us; ended by a change %llu, an interrupt %llu, the limit %llu, else %llu\n",
                     static_cast<unsigned long long>(at), static_cast<unsigned long long>(k.parks), static_cast<double>(k.ticks) / hz, static_cast<double>(k.longest) * 1e6 / hz,
                     static_cast<unsigned long long>(k.changed), static_cast<unsigned long long>(k.interrupted), static_cast<unsigned long long>(k.limit),
                     static_cast<unsigned long long>(k.other));
    }
    for (u32 n = 0; n < wait_site_count.load(std::memory_order_relaxed); ++n) {
        const wait_site &k = wait_sites[n];
        std::fprintf(stderr, "[xbox360]   its own call %u at %08llx: met %llu times, parked %llu times, %.1f s%s\n", n, static_cast<unsigned long long>(k.ea),
                     static_cast<unsigned long long>(k.hits.load(std::memory_order_relaxed)), static_cast<unsigned long long>(k.parks.load(std::memory_order_relaxed)),
                     static_cast<double>(k.ticks.load(std::memory_order_relaxed)) / hz, k.retired.load(std::memory_order_relaxed) ? ", taken out" : "");
    }
    std::vector<std::pair<u32, u64>> refused(wait_refusals.begin(), wait_refusals.end());
    std::sort(refused.begin(), refused.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    std::fprintf(stderr, "[xbox360]   looks that found none, by the instruction that says so:");
    for (size_t n = 0; n < std::min<size_t>(refused.size(), 10); ++n) {
        char text[64] = "did not come round";
        if (refused[n].first) PPC::disassemble(refused[n].first, 0, text, sizeof text);
        std::fprintf(stderr, " %s%s %llu", n ? "; " : "", text, static_cast<unsigned long long>(refused[n].second));
    }
    std::fprintf(stderr, "\n");
}

namespace {
// Whether the words round a return address are a polling loop's: the call (bl) before it; at it a load
// (lwz, lbz, lhz, ld) from a base register; then a compare of the loaded register (cmpw/cmplw, cmpd/cmpld,
// cmpwi/cmplwi) and a conditional branch on that compare's field, no CTR, back to before the call, within
// 256 instructions: `while (*p > n) { ...; Sleep(0); }`.
bool poll_loop_words(u32 call, u32 load, u32 compare, u32 branch, u64 ra) {
    if ((call >> 26) != 18 || (call & 3) != 1) return false;
    const u32 lop = load >> 26;
    if (!(lop == 32 || lop == 34 || lop == 40 || (lop == 58 && (load & 3) == 0))) return false;
    const u32 rt = (load >> 21) & 31, rb = (load >> 16) & 31;
    if (!rb || rb == rt) return false;
    const u32 cop = compare >> 26;
    if (cop == 31) {
        const u32 xo = (compare >> 1) & 0x3ff;
        if ((xo != 0 && xo != 32) || (compare & 1)) return false;
    } else if (cop != 10 && cop != 11) {
        return false;
    }
    if (((compare >> 16) & 31) != rt || ((compare >> 22) & 1)) return false;
    const u32 crf = (compare >> 23) & 7;
    if ((branch >> 26) != 16 || (branch & 3) != 0) return false;
    const u32 bo = (branch >> 21) & 31, bi = (branch >> 16) & 31;
    if (!(bo & 4) || (bo & 16) || (bi >> 2) != crf) return false;
    const i64 bd = static_cast<i16>(branch & 0xfffc);
    const u64 target = ra + 8 + static_cast<u64>(bd);
    return bd < 0 && target < ra - 4 && ra + 8 - target <= 1024;
}

// Whether the loop goes round again with the registers as they are: the compare's field as the compare
// sets it, the branch's condition on it.
bool poll_goes_round(const PPC::core &c, u32 compare, u32 branch) {
    const u32 op = compare >> 26, ra = (compare >> 16) & 31;
    const bool wide = (compare >> 21) & 1;
    u64 a = c.regs.gpr[ra], b;
    bool sign;
    if (op == 31) {
        b = c.regs.gpr[(compare >> 11) & 31];
        sign = ((compare >> 1) & 0x3ff) == 0;
    } else if (op == 11) {
        b = static_cast<u64>(static_cast<i64>(static_cast<i16>(compare & 0xffff)));
        sign = true;
    } else {
        b = compare & 0xffff;
        sign = false;
    }
    if (!wide) {
        a = sign ? static_cast<u64>(static_cast<i64>(static_cast<i32>(a))) : static_cast<u32>(a);
        b = sign ? static_cast<u64>(static_cast<i64>(static_cast<i32>(b))) : static_cast<u32>(b);
    }
    const bool lt = sign ? static_cast<i64>(a) < static_cast<i64>(b) : a < b;
    const bool gt = sign ? static_cast<i64>(a) > static_cast<i64>(b) : a > b;
    const u32 field = (lt ? 8u : 0u) | (gt ? 4u : 0u) | (a == b ? 2u : 0u) | ((c.regs.xer >> 31) & 1u);
    const u32 bo = (branch >> 21) & 31, bi = (branch >> 16) & 31;
    return ((field >> (3 - (bi & 3))) & 1) == ((bo >> 3) & 1);
}

u32 poll_load_bytes(u32 load) {
    switch (load >> 26) {
    case 34: return 1;
    case 40: return 2;
    case 58: return 8;
    default: return 4;
    }
}
} // namespace

// Whether the 17559 kernel has another thread to run on this hardware thread's processor now: one standing as its next,
// or one ready at the running thread's priority, which NtYieldExecution or a zero-length delay switches to. The
// processor's block is r13; its queues' block at +0x100: +0 the running thread, +4 the next, +0x60 the priorities with
// ready threads; a thread's priority its byte at +0x70. Anything unreadable counts as a taker (no park).
bool core::yield_has_taker(const PPC::core &c) {
    if (!ram) return true;
    const auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea & ~3ull, access::read);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) return false;
        const u8 *p = ram + t.physical;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    const u64 queues = static_cast<u32>(c.regs.gpr[13]) + 0x100;
    u32 running = 0, next = 0, ready = 0, at_priority = 0;
    if (!word(queues, running) || !word(queues + 4, next) || !word(queues + 0x60, ready) || !running) return true;
    if (next) return true;
    if (!word(running + 0x70, at_priority)) return true;
    const u32 priority = (at_priority >> (8 * (3 - ((running + 0x70) & 3)))) & 0xff;
    return priority >= 32 || ((ready >> priority) & 1);
}

// At a zero-length yield (KeDelayExecutionThread's host call): the return addresses on the back chain
// (the yield's caller, and five frames above), each in the title's image looked at once; one that is a
// polling loop's (poll_loop_words) gets the poll park's host call over its load.
void core::poll_find(PPC::core &c) {
    if (!ram) return;
    const auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea, access::read);
        if (t.what == translation::kind::fault) return false;
        const u8 *p = bytes_at(t, 4, false);
        if (!p) return false;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    std::array<u64, 6> returns{};
    u32 count = 0;
    returns[count++] = static_cast<u32>(c.regs.lr);
    u64 frame = static_cast<u32>(c.regs.gpr[1]);
    while (count < returns.size()) {
        u32 caller = 0, saved = 0;
        if (!word(frame, caller) || !caller || caller <= frame || caller - frame > 0x10000 || !word(caller - 8, saved)) break;
        returns[count++] = saved;
        frame = caller;
    }
    for (u32 i = 0; i < count; ++i) {
        const u64 ra = returns[i];
        if (ra < 0x82000000ull || ra >= 0xa0000000ull || (ra & 3)) continue; // the title's image only
        {
            const std::lock_guard held(poll_lock);
            if (std::find(poll_looked.begin(), poll_looked.end(), ra) != poll_looked.end()) continue;
            if (poll_looked.size() >= 4096) return;
            poll_looked.push_back(ra);
        }
        u32 w[4];
        bool read = true;
        for (u32 k = 0; k < 4 && read; ++k) read = word(ra - 4 + 4 * k, w[k]);
        if (!read || !poll_loop_words(w[0], w[1], w[2], w[3], ra)) continue;
        const translation t = translate(ra, access::read);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) continue;
        const u32 n = poll_count.load(std::memory_order_relaxed);
        if (n >= POLL_SITES) return;
        // Pure: no call (bl, bcl, bclrl, bcctrl) from the loop's head to the yield's call.
        const i64 bd = static_cast<i16>(w[3] & 0xfffc);
        const u64 head = ra + 8 + static_cast<u64>(bd);
        bool pure = true;
        for (u64 at = head; at < ra - 4 && pure; at += 4) {
            u32 x = 0;
            if (!word(at, x)) { pure = false; break; }
            const u32 op = x >> 26;
            if ((op == 18 || op == 16) && (x & 1)) pure = false;
            if (op == 19 && (x & 1) && (((x >> 1) & 0x3ff) == 16 || ((x >> 1) & 0x3ff) == 528)) pure = false;
        }
        poll_site &site = poll_sites[n];
        site.ea = ra;
        site.displaced = w[1];
        site.compare = w[2];
        site.branch = w[3];
        site.pure = pure;
        poll_count.store(n + 1, std::memory_order_release);
        const u32 call = PPC::HOST_CALL | (POLL_CALL_BASE + n);
        __atomic_store_n(reinterpret_cast<u32 *>(ram + t.physical), __builtin_bswap32(call), __ATOMIC_RELEASE);
        ci.invalidate_word(static_cast<u32>(t.physical));
        char load[64], compare[64], branch[64];
        PPC::disassemble(w[1], ra, load, sizeof load);
        PPC::disassemble(w[2], ra + 4, compare, sizeof compare);
        PPC::disassemble(w[3], ra + 8, branch, sizeof branch);
        std::fprintf(stderr, "[xbox360] poll park %u: the loop at %08llx (%s; %s; %s), %s, after a yield %u frames up, parks until its word changes\n",
                     n, static_cast<unsigned long long>(ra), load, compare, branch, pure ? "nothing else called in it" : "other calls in it", i);
        report_unmodelled("xbox360 poll park", "a polling loop after a yield parks its thread until a store to its word, an event or a change "
                                               "of the word (found by its yield, a host call over its load: XBOX360_POLL_PARK)");
    }
}

// The poll park's host call over site `n`'s load: the load as the loop's own; then, straight after this
// thread's zero-length yield on the same stack, where the loop would go round again, the thread parks
// until the word has a store-conditional, an event comes, the word changes or the limit; the load again.
bool core::poll_call(PPC::core &c, u32 n, u64 &cycles) {
    cycles = 0;
    if (n >= poll_count.load(std::memory_order_acquire)) return false;
    const poll_site &s = poll_sites[n];
    if (PPC::native_host_call) {
        // From native code: where the displaced load would raise a storage exception (a page not mapped yet), it is
        // not run here (the throw cannot pass native code: Mass Effect 2's abort at frame ~5,300); the interpreter
        // runs the call again and takes the exception.
        const u32 base = (s.displaced >> 16) & 31;
        const i64 disp = (s.displaced >> 26) == 58 ? static_cast<i16>(s.displaced & 0xfffc) : static_cast<i16>(s.displaced & 0xffff);
        if (translate(c.next_address((base ? c.regs.gpr[base] : 0) + static_cast<u64>(disp)), access::read).what == translation::kind::fault)
            return false;
    }
    PPC::decode(s.displaced)->exec(c, s.displaced);
    const u32 th = c.regs.pir;
    if (!poll_park || !free_running.load(std::memory_order_relaxed) || &cpu() != &c || th >= THREADS || c.regs.pc != s.ea + 4)
        return true;
    const u64 now = host_clock.counter();
    const u64 sp = c.regs.gpr[1];
    const bool after_yield = poll_yield_at[th] && now - poll_yield_at[th] < poll_recent && sp > poll_yield_sp[th] &&
                             sp - poll_yield_sp[th] < 0x4000;
    poll_yield_at[th] = 0;
    if (!after_yield || !poll_goes_round(c, s.compare, s.branch)) return true;
    const u32 bytes = poll_load_bytes(s.displaced);
    const u32 rb = (s.displaced >> 16) & 31;
    const i64 d = (s.displaced >> 26) == 58 ? static_cast<i16>(s.displaced & 0xfffc) : static_cast<i16>(s.displaced & 0xffff);
    const u64 ea = c.next_address(c.regs.gpr[rb] + static_cast<u64>(d));
    const translation t = translate(ea, access::read);
    if (t.what != translation::kind::ram || t.physical + bytes > RAM_SIZE || (t.physical & (bytes - 1))) return true;
    const u8 *p = ram + t.physical;
    const auto value = [&] {
        u64 v = 0;
        for (u32 k = 0; k < bytes; ++k) v = v << 8 | __atomic_load_n(p + k, __ATOMIC_ACQUIRE);
        return v;
    };
    const u64 seen = park_events.load(std::memory_order_seq_cst);
    const u32 bit = 1u << th;
    if (core_mode) {
        // Three cores: no sleep here (its core's other thread runs on this host thread). The thread's turns pass it by (free_turn)
        // until the word changes (a store-conditional to it wakes it at once; anything else is seen at its next look, every
        // poll_check), an event comes or poll_most passes; then the load runs again, so the loop reads the word as it is. Mirror's
        // Edge's main thread, waiting on its workers' job counter through Sleep(0), had kept a host core busy (the park was six's
        // only: it slept the host thread).
        const u32 rt = (s.displaced >> 21) & 31;
        const u64 loaded = bytes == 8 ? c.regs.gpr[rt] : c.regs.gpr[rt] & ((1ull << (8 * bytes)) - 1);
        poll_physical[th] = t.physical;
        poll_bytes[th] = bytes;
        poll_site_of[th] = n;
        poll_watch[th].store(ea & ~7ull, std::memory_order_seq_cst);
        poll_parked.fetch_or(bit, std::memory_order_seq_cst);
        // Taken after the watch is up (a store-conditional from now on wakes it), and the park only if it is still what the loop
        // read: changed in between, the loop goes on.
        poll_initial[th] = value();
        if (poll_initial[th] != loaded) {
            poll_parked.fetch_and(~bit, std::memory_order_seq_cst);
            poll_watch[th].store(~0ull, std::memory_order_relaxed);
            return true;
        }
        park_seen[th] = seen;
        park_began[th] = now;
        poll_limit[th] = now + poll_most;
        park_until[th] = std::min(poll_limit[th], now + poll_check);
        parked.fetch_or(bit, std::memory_order_seq_cst);
        c.regs.pc = s.ea; // this call again at its next turn: the load, and no park (its yield has been looked at)
        ci.leave_soon();
        cycles = 0;
        return true;
    }
    poll_watch[th].store(ea & ~7ull, std::memory_order_seq_cst);
    if (PPC::jit::cycle_tally) smt_mark(th, false, now);
    parked.fetch_or(bit, std::memory_order_seq_cst);
    poll_parked.fetch_or(bit, std::memory_order_seq_cst);
    const u64 initial = value(), end = now + poll_most;
    const u64 stores_before = poll_store_wakes.load(std::memory_order_relaxed);
    const u64 looping_from = host_clock.counter();
    u64 waits = 0, longest_wait = 0;
    bool changed = false;
    poll_site &site = poll_sites[n];
    for (;;) {
        if (park_events.load(std::memory_order_seq_cst) != seen) {
            site.by_event.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        if (value() != initial) {
            changed = true;
            (poll_store_wakes.load(std::memory_order_relaxed) != stores_before ? site.by_store : site.by_change).fetch_add(1, std::memory_order_relaxed);
            break;
        }
        const u64 at = host_clock.counter();
        if (at >= end) {
            ++poll_timeouts[th];
            site.by_limit.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        // Its own decrementer due: the interrupt is the thread's to take (inside this call it cannot, and
        // the sleep would end at once, again and again, until the limit).
        if (dec_local && dec_counter(threads[th]) <= at) {
            site.by_event.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        const u64 want = std::min(end, at + poll_check);
        const u64 asleep_from = host_clock.counter();
        free_wait(th, want);
        ++waits;
        longest_wait = std::max(longest_wait, host_clock.counter() - asleep_from);
        // A sleep far past its deadline (XBOX360_POLL_LATE=1 reports each, a few): what its timer was.
        if (const u64 woke = host_clock.counter(); woke > want + host_clock.counter_hz / 200) {
            static std::atomic<u32> told{0};
            static const bool tell = test_env("XBOX360_POLL_LATE") != nullptr;
            if (tell && told.fetch_add(1, std::memory_order_relaxed) < 12)
                std::fprintf(stderr, "[xbox360] poll park: thread %u slept %.1f ms past its deadline (asked %.0f us; timer_at %+.1f ms, "
                                     "dec %+.1f ms from the deadline; bell %u, frame %llu)\n",
                             th, static_cast<double>(woke - want) * 1e3 / host_clock.counter_hz,
                             static_cast<double>(want - at) * 1e6 / host_clock.counter_hz,
                             timer_at[th] ? (static_cast<double>(timer_at[th]) - static_cast<double>(want)) * 1e3 / host_clock.counter_hz : 0.0,
                             dec_local ? (static_cast<double>(dec_counter(threads[th])) - static_cast<double>(want)) * 1e3 / host_clock.counter_hz : 0.0,
                             free_bells[th].rung.load(std::memory_order_relaxed), static_cast<unsigned long long>(frames));
        }
    }
    poll_parked.fetch_and(~bit, std::memory_order_seq_cst);
    parked.fetch_and(~bit, std::memory_order_seq_cst);
    poll_watch[th].store(~0ull, std::memory_order_relaxed);
    const u64 to = host_clock.counter();
    if (to - now > host_clock.counter_hz / 200 && test_env("XBOX360_POLL_LATE")) {
        static std::atomic<u32> told{0};
        if (told.fetch_add(1, std::memory_order_relaxed) < 12)
            std::fprintf(stderr, "[xbox360] poll park: thread %u parked %.1f ms (%.1f ms before its loop; %llu waits, the longest %.1f ms; frame %llu)\n",
                         th, static_cast<double>(to - now) * 1e3 / host_clock.counter_hz,
                         static_cast<double>(looping_from - now) * 1e3 / host_clock.counter_hz, static_cast<unsigned long long>(waits),
                         static_cast<double>(longest_wait) * 1e3 / host_clock.counter_hz, static_cast<unsigned long long>(frames));
    }
    if (PPC::jit::cycle_tally) smt_mark(th, true, to);
    ++poll_parks[th];
    poll_park_ticks[th] += to - now;
    if (changed) ++poll_changed[th];
    site.parks.fetch_add(1, std::memory_order_relaxed);
    site.ticks.fetch_add(to - now, std::memory_order_relaxed);
    if (to - now > site.longest.load(std::memory_order_relaxed)) site.longest.store(to - now, std::memory_order_relaxed);
    // The sleep may have taken a ring meant for an interrupt or the thread's decrementer: the chain
    // leaves at its next block entry, and the thread's turn looks.
    ci.leave_soon();
    // From native code, a page that went while the thread slept (its TLB entry reloaded by another): declined as
    // before the park, the interpreter running the call again to take the exception (Mass Effect 2 at frame ~5,100,
    // 71f4f082e's check having passed before the park).
    if (PPC::native_host_call && translate(ea, access::read).what == translation::kind::fault) return false;
    PPC::decode(s.displaced)->exec(c, s.displaced); // the word as it is now, for the loop's compare
    cycles = slept(th, to - now);
    return true;
}
} // namespace XBOX360
