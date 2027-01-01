// The calls guest code makes into this program, and the patches to the console's code (xbox360_patches.h) put in.
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "component/cpu/ppc/jit/ppc_jit.h"
#include "helpers/ram_write_log.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "gpu/xenos_tiling.h"
#include "xbox360_bus.h"
#include "xbox360_internal.h"
#include "xbox360_patches.h"

namespace XBOX360 {
// The guest patches (xbox360_patches.h), each once its expected words hold and the boot chain has
// handed over: before that the hypervisor and kernel in RAM are CD's base image, which an update's CF
// hashes byte for byte (CF 5766 at 0x3C0638: SHA-1 of RAM from 0, against the hash CG carries) and
// refuses where a patch has changed it.
void core::apply_guest_patches() {
    if (!ram || !chain_done) return;
    const auto &list = guest_patches();
    const auto word = [&](u32 at) { return u32{ram[at]} << 24 | u32{ram[at + 1]} << 16 | u32{ram[at + 2]} << 8 | ram[at + 3]; };
    for (size_t n = 0; n < list.size(); ++n) {
        if (guest_patched >> n & 1) continue;
        const guest_patch &p = list[n];
        // The start of a title on the hard drive: where there is one, but for a console set to start at the dashboard.
        if ((start_title_path.empty() || console_options.start_up == 2) && p.write.front().second == native_call_word(native_call::start_title)) continue;
        if (console_options.sign_in != 1 && p.write.front().second == native_call_word(native_call::make_profiles)) continue;
        if (p.virtual_addresses) {
            // Translated as thread 0's code sees them; tried again later where any does not translate yet.
            PPC::core *was = running;
            if (!tls_cpu) running = &threads[0];
            guest_patch at = p;
            bool mapped = true;
            for (auto *side : {&at.expect, &at.write})
                for (auto &[a, value] : *side) {
                    const translation t = translate(a, access::fetch);
                    if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) mapped = false;
                    else a = static_cast<u32>(t.physical);
                }
            running = was;
            if (!mapped) continue;
            bool holds = true;
            for (const auto &[a, value] : at.expect) holds = holds && word(a) == value;
            if (!holds) continue;
            for (const auto &[a, value] : at.write)
                for (u32 i = 0; i < 4; ++i) ram[a + i] = static_cast<u8>(value >> (24 - 8 * i));
            for (const auto &[a, value] : at.write) {
                ci.invalidate_page(a >> 12);
            }
            guest_patched |= u64{1} << n;
            report_unmodelled(p.component, p.report);
            continue;
        }
        if (host_calls_off && std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return (w.second >> 26) == (PPC::HOST_CALL >> 26); }))
            continue;
        // The yield's patch only where it can act: real time, XBOX360_YIELD_US set or the poll park on.
        if ((!yield_ticks || (yield_by_default && !core_mode)) && !poll_park &&
            std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return w.second == native_call_word(native_call::delay_yield); }))
            continue;
        // (Written once free running has begun, the kernel's image in RAM before that. With three host threads the thread's
        // turns pass it by for the wait: free_turn's yield park.)
        if ((!yield_now_ticks || !free_running.load(std::memory_order_acquire) || (yield_now_by_default && !core_mode)) &&
            std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return w.second == native_call_word(native_call::yield_now); }))
            continue;
        // The halt report in real time only (the fixed clock's code and state hashes unchanged).
        if (!halt_report && std::any_of(p.write.begin(), p.write.end(), [](const auto &w) { return w.second == native_call_word(native_call::halt_all); }))
            continue;
        bool holds = true;
        for (const auto &[at, value] : p.expect) holds = holds && word(at) == value;
        if (!holds) continue;
        for (const auto &[at, value] : p.write)
            for (u32 i = 0; i < 4; ++i) ram[at + i] = static_cast<u8>(value >> (24 - 8 * i));
        if (p.code) {
            u32 last = ~0u;
            for (const auto &[at, value] : p.write) {
                if (at >> 12 == last) continue;
                last = at >> 12;
                ci.invalidate_page(last);
            }
        }
        guest_patched |= u64{1} << n;
        report_unmodelled(p.component, p.report);
    }
}

bool core::ram_span(u64 ea, u64 bytes, access a, std::pair<u64, u64> avoid) {
    while (bytes) {
        const translation t = translate(ea, a);
        if (t.what != translation::kind::ram || !t.page_bytes) return false;
        const u64 take = std::min(bytes, t.page_bytes - (ea & (t.page_bytes - 1)));
        if (t.physical + take > RAM_SIZE) return false;
        if (avoid.second && t.physical < avoid.first + avoid.second && avoid.first < t.physical + take) return false;
        ea = cpu().next_address(ea + take);
        bytes -= take;
    }
    return true;
}

namespace {
// Guest bytes for the native SHA-1, read where they lie: each piece the run of RAM to its page's end.
// Checked as RAM beforehand (core::ram_span).
struct guest_bytes final : sha_bytes {
    core &m;
    u64 ea;
    guest_bytes(core &m, u64 ea) : m(m), ea(ea) {}
    std::span<const u8> piece(u64 offset, u64 most) const override {
        const u64 at = m.cpu().next_address(ea + offset);
        const translation t = m.translate(at, access::read);
        return {m.ram + t.physical, std::min(most, t.page_bytes - (at & (t.page_bytes - 1)))};
    }
};

// The same bytes through the guest's own load path, a byte at a time (XBOX360_HOST_CALLS=verify).
struct loaded_bytes final : sha_bytes {
    core &m;
    u64 ea;
    mutable u8 bytes[64]{};
    loaded_bytes(core &m, u64 ea) : m(m), ea(ea) {}
    std::span<const u8> piece(u64 offset, u64 most) const override {
        const u64 n = std::min<u64>(most, sizeof bytes);
        for (u64 i = 0; i < n; ++i) bytes[i] = static_cast<u8>(m.read(m.cpu().next_address(ea + offset + i), 1));
        return {bytes, n};
    }
};
} // namespace

void core::arm_traps() {
    if (!trap_count) {
        const char *e = test_env("XBOX360_TRAP");
        trap_from = std::strtoull(e, nullptr, 0);
        for (const char *p = std::strchr(e, ','); p && trap_count < TRAPS; p = std::strchr(p + 1, ','))
            trap_sites[trap_count++].ea = std::strtoull(p + 1, nullptr, 16);
    }
    if (frames < trap_from) return;
    PPC::core *was = running;
    if (!tls_cpu) running = &threads[0];
    if (!(cpu().regs.msr & PPC::MSR_IR)) return void(running = was); // (its addresses are RAM's now: another frame's end)
    for (u32 n = 0; n < trap_count; ++n) {
        trap_site &s = trap_sites[n];
        const u32 call = PPC::HOST_CALL | (TRAP_CALL_BASE + n);
        if (s.armed) {
            // Still ours? A load may have written the image over it, or another program's page may be there now.
            const u8 *q = ram + s.physical;
            const translation now = translate(s.ea, access::fetch);
            const bool moved = now.what == translation::kind::ram && now.physical != s.physical;
            if (!moved && (u32{q[0]} << 24 | u32{q[1]} << 16 | u32{q[2]} << 8 | q[3]) == call) continue;
            s.armed = false;
        }
        const translation t = translate(s.ea, access::fetch);
        if (t.what != translation::kind::ram || t.physical + 4 > RAM_SIZE) continue;
        u8 *p = ram + t.physical;
        const u32 there = u32{p[0]} << 24 | u32{p[1]} << 16 | u32{p[2]} << 8 | p[3];
        if (!there) continue;
        s.physical = t.physical;
        if (there == call) {
            s.armed = true;
            continue;
        }
        s.displaced = there;
        __atomic_store_n(reinterpret_cast<u32 *>(p), __builtin_bswap32(call), __ATOMIC_RELEASE);
        ci.invalidate_word(static_cast<u32>(t.physical));
        s.armed = true;
        char text[64];
        PPC::disassemble(s.displaced, s.ea, text, sizeof text);
        std::fprintf(stderr, "[xbox360] trap %u armed at %08llx (physical %08llx, displaced: %s) frame %llu\n", n, static_cast<unsigned long long>(s.ea),
                     static_cast<unsigned long long>(t.physical), text, static_cast<unsigned long long>(frames));
    }
    running = was;
}

bool core::run_host_call(PPC::core &c, u32 n, u64 &cycles) {
    if (n >= POLL_CALL_BASE && n < POLL_CALL_BASE + POLL_SITES) return poll_call(c, n - POLL_CALL_BASE, cycles);
    if (n >= WAIT_CALL_BASE && n < WAIT_CALL_BASE + WAIT_SITES) return wait_call(c, n - WAIT_CALL_BASE, cycles);
    if (n >= TRAP_CALL_BASE && n < TRAP_CALL_BASE + TRAPS) {
        trap_site &s = trap_sites[n - TRAP_CALL_BASE];
        cycles = 0;
        // XBOX360_TRAP_IF=rN=value: report only hits where that register holds the value (low 32 bits).
        static const char *cond = test_env("XBOX360_TRAP_IF");
        static const u32 cond_reg = cond && cond[0] == 'r' ? static_cast<u32>(std::strtoul(cond + 1, nullptr, 10)) & 31 : 0;
        static const u32 cond_value = cond && std::strchr(cond, '=') ? static_cast<u32>(std::strtoull(std::strchr(cond, '=') + 1, nullptr, 16)) : 0;
        const bool wanted = !cond || static_cast<u32>(c.regs.gpr[cond_reg]) == cond_value;
        if (wanted && trap_hit_frame == ~0ull) trap_hit_frame = frames;
        // XBOX360_TRAP_HITS=n: each trap's hits reported (64).
        static const u64 most_hits = test_env("XBOX360_TRAP_HITS") ? std::strtoull(test_env("XBOX360_TRAP_HITS"), nullptr, 0) : 64;
        if (wanted && s.hits++ < most_hits) {
            const auto &r = c.regs;
            std::fprintf(stderr, "[xbox360] trap at %08llx: thread %u, lr %08llx, ctr %llx, r3 %llx r4 %llx r5 %llx r6 %llx r7 %llx r8 %llx r11 %llx (frame %llu)\n",
                         static_cast<unsigned long long>(s.ea), static_cast<unsigned>(r.pir), static_cast<unsigned long long>(r.lr),
                         static_cast<unsigned long long>(r.ctr), static_cast<unsigned long long>(r.gpr[3]), static_cast<unsigned long long>(r.gpr[4]),
                         static_cast<unsigned long long>(r.gpr[5]), static_cast<unsigned long long>(r.gpr[6]), static_cast<unsigned long long>(r.gpr[7]),
                         static_cast<unsigned long long>(r.gpr[8]), static_cast<unsigned long long>(r.gpr[11]), static_cast<unsigned long long>(frames));
            print_back_chain(r.gpr[1]);
            // XBOX360_TRAP_DUMP=path: RAM written there at the first hit of any trap (the code that called it resident).
            static bool dumped = false;
            if (const char *path = test_env("XBOX360_TRAP_DUMP"); path && !dumped && ram) {
                dumped = true;
                if (FILE *f = std::fopen(path, "wb")) {
                    const size_t written = std::fwrite(ram, 1, RAM_SIZE, f);
                    std::fclose(f);
                    std::fprintf(stderr, "[xbox360] trap: RAM written to %s (%zu bytes)\n", path, written);
                }
            }
        }
        // XBOX360_TRAP_HOLD_US=n: the thread held there n us at each reported hit (a race between threads opened wide).
        static const u64 hold = test_env("XBOX360_TRAP_HOLD_US") ? std::strtoull(test_env("XBOX360_TRAP_HOLD_US"), nullptr, 0) : 0;
        if (hold && wanted && s.hits <= most_hits)
            for (const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(hold); std::chrono::steady_clock::now() < until;) {}
        PPC::decode(s.displaced)->exec(c, s.displaced);
        return true;
    }
    if (n >= BARRIER_CALL_BASE && n < BARRIER_CALL_BASE + barrier_count.load(std::memory_order_acquire)) {
        cycles = 0;
        const spin_barrier &b = barriers[n - BARRIER_CALL_BASE];
        const u64 at = c.cia;
        const u32 t = c.regs.pir;
        if (!shares_core(t) || !free_running.load(std::memory_order_relaxed) || &cpu() != &c) {
            PPC::decode(b.store)->exec(c, b.store);
            return true;
        }
        const u32 base = (b.store >> 16) & 31, value = (b.load >> 21) & 31, clear = (b.store >> 21) & 31, field = (b.compare >> 23) & 7;
        // The sibling, between turns of its own on this host thread: in the loop on this doubleword, wherever it stands in it
        // (even about to clear the doubleword itself)?
        PPC::core &other = threads[t ^ 1];
        const u64 pc = other.regs.pc, width = c.mode64() ? ~0ull : 0xffffffffull;
        const bool there = pc <= at && at - pc <= b.loop && !(pc & 3) && other.mode64() == c.mode64() &&
                           !((other.regs.gpr[base] ^ c.regs.gpr[base]) & width);
        // The doubleword's bytes go by hardware thread. The sibling's is set, and it stands elsewhere: on its way to the loop, or
        // in an interrupt out of it. It goes first, and this store waits for it: a turn at a time, 20 ms, and 16 turns at least. (By
        // time alone it gave up at once where this host thread stood outside the machine meanwhile, between two frames: the sibling
        // had not run, and missed the 0.)
        if (!there) {
            const translation d = translate((c.regs.gpr[base] + static_cast<u64>(static_cast<i64>(static_cast<i16>(b.store & 0xfffc)))) & width, access::read);
            const u64 now = host_clock.counter();
            if (d.what == translation::kind::ram && d.physical + 8 <= RAM_SIZE && ram[d.physical + (t ^ 1)]) {
                if (!barrier_since[t]) barrier_since[t] = now, barrier_turns[t] = 0;
                if (++barrier_turns[t] <= 16 || now - barrier_since[t] < host_clock.counter_hz / 50) {
                    c.regs.pc = at;
                    ci.leave_soon();
                    return true;
                }
                if (barriers_late.fetch_add(1, std::memory_order_relaxed) < 8)
                    std::fprintf(stderr, "[xbox360] a spin barrier at %08llx cleared without its other thread, %u: pc %08llx lr %08llx msr %llx, r%u %llx "
                                         "(here %llx), the doubleword %08x%08x\n",
                                 static_cast<unsigned long long>(at), t ^ 1, static_cast<unsigned long long>(pc), static_cast<unsigned long long>(other.regs.lr),
                                 static_cast<unsigned long long>(other.regs.msr), base, static_cast<unsigned long long>(other.regs.gpr[base]),
                                 static_cast<unsigned long long>(c.regs.gpr[base]), __builtin_bswap32(*reinterpret_cast<const u32 *>(ram + d.physical)),
                                 __builtin_bswap32(*reinterpret_cast<const u32 *>(ram + d.physical + 4)));
            }
        }
        if (barrier_since[t]) barriers_waited.fetch_add(1, std::memory_order_relaxed);
        barrier_since[t] = 0;
        PPC::decode(b.store)->exec(c, b.store);
        (there ? barriers_met : barriers_alone).fetch_add(1, std::memory_order_relaxed);
        if (there) { // it reads the 0 now, and returns
            other.regs.gpr[value] = other.regs.gpr[clear] = 0;
            other.regs.crf[field] = static_cast<u8>(2 | (other.regs.xer >> 31));
            other.regs.pc = at + 4;
        }
        return true;
    }
    const auto call = static_cast<native_call>(n);
    if (call == native_call::start_title) return start_title_call(c, cycles);
    if (call == native_call::make_profiles) return make_profiles_call(c, cycles);
    if (call == native_call::gpu_wait_park) {
        // Its time asleep credited at the wall clock's rate, as a turn's idle park is (the host call's
        // cycles come off the chain's budget, which the run loop counts as run).
        cycles = park_most && free_running.load(std::memory_order_relaxed) && &cpu() == &c && c.regs.pir < THREADS ? park(c.regs.pir) : 0;
        PPC::decode(GPU_WAIT_PARK_DISPLACED)->exec(c, GPU_WAIT_PARK_DISPLACED);
        return true;
    }
    if (call == native_call::halt_all) {
        std::fprintf(stderr, "[xbox360] the guest halts every processor (the kernel's 0x8006A8B0): asked by thread %u, from %08llx (msr %016llx)\n",
                     static_cast<unsigned>(c.regs.pir), static_cast<unsigned long long>(c.regs.lr), static_cast<unsigned long long>(c.regs.msr));
        for (u32 r = 0; r < 32; r += 8)
            std::fprintf(stderr, "[xbox360]   r%-2u %08llx %08llx %08llx %08llx %08llx %08llx %08llx %08llx\n", r,
                         static_cast<unsigned long long>(c.regs.gpr[r]), static_cast<unsigned long long>(c.regs.gpr[r + 1]),
                         static_cast<unsigned long long>(c.regs.gpr[r + 2]), static_cast<unsigned long long>(c.regs.gpr[r + 3]),
                         static_cast<unsigned long long>(c.regs.gpr[r + 4]), static_cast<unsigned long long>(c.regs.gpr[r + 5]),
                         static_cast<unsigned long long>(c.regs.gpr[r + 6]), static_cast<unsigned long long>(c.regs.gpr[r + 7]));
        print_back_chain(c.regs.gpr[1]);
        print_stack_code_words(c.regs.gpr[1]);
        PPC::decode(HALT_ALL_DISPLACED)->exec(c, HALT_ALL_DISPLACED);
        return true;
    }
    if (call == native_call::yield_now) {
        if (c.regs.pir < THREADS && static_cast<u32>(c.regs.lr) != YIELD_NOW_FROM_DELAY) ++yield_now_calls[c.regs.pir];
        // NtYieldExecution(): from the sixteenth this thread makes with less than a millisecond between them, each waits
        // first, an interrupt (its bell) ending the wait.
        // (Not the one a zero-length KeDelayExecutionThread makes itself: that delay has its own wait, delay_yield, and its
        // loop's park.)
        u64 yield_credit = 0;
        if (yield_now_ticks && free_running.load(std::memory_order_relaxed) && &cpu() == &c && c.regs.pir < THREADS &&
            static_cast<u32>(c.regs.lr) != YIELD_NOW_FROM_DELAY) {
            const u32 th = c.regs.pir;
            const u64 now = host_clock.counter();
            // From the sixteenth in a row: a few yields while another thread holds a lock are left as they are.
            // (A park's own length does not break the row: twice the wait where that is over a millisecond.)
            const u64 row = std::max<u64>(host_clock.counter_hz / 1000, 2 * yield_now_ticks);
            yield_run[th] = yield_last[th] && now - yield_last[th] < row ? yield_run[th] + 1 : 0;
            if (yield_run[th] >= 15 && core_mode) {
                // Three host threads: the chain leaves at its next block entry (the kernel's routine has taken no lock
                // yet) and the thread's turns pass it by (free_turn) until the wait's end, its decrementer or an
                // interrupt for it, its core's host thread running its sibling or asleep meanwhile. Not a park the
                // machine's events end (its bit is not in `parked`): they come by the ten thousand a second, and the
                // loop waits for a time, not for one of them. The time is credited as idle, as a park's is.
                // (Not while the kernel has another thread for this processor: the yield is about to hand it the core.)
                if (!park_until[th] && !yield_has_taker(c)) {
                    park_began[th] = now;
                    park_until[th] = now + yield_now_ticks;
                    yield_parked.fetch_or(1u << th, std::memory_order_seq_cst);
                    ci.leave_soon();
                    ++yield_sleeps[th];
                }
            } else if (yield_run[th] >= 15) {
                free_wait(th, now + yield_now_ticks);
                ++yield_sleeps[th];
                const u64 took = host_clock.counter() - now;
                yield_sleep_ticks[th] += took;
                yield_credit = slept(th, took);
            }
            yield_last[th] = host_clock.counter();
        }
        PPC::decode(HOST_CALL_DISPLACED)->exec(c, HOST_CALL_DISPLACED);
        cycles = yield_credit;
        return true;
    }
    if (call == native_call::delay_yield) {
        // KeDelayExecutionThread(mode, alertable, interval at r5): a zero interval (Sleep(0)) this thread
        // made within a millisecond of its last waits first, an interrupt (its bell) ending the wait.
        u64 yield_credit = 0;
        if ((yield_ticks || poll_park) && free_running.load(std::memory_order_relaxed) && &cpu() == &c && c.regs.pir < THREADS) {
            const translation t = translate(c.regs.gpr[5], access::read);
            if (t.what == translation::kind::ram && !(t.physical & 7) && t.physical + 8 <= RAM_SIZE) {
                u64 interval;
                std::memcpy(&interval, ram + t.physical, 8);
                if (!interval) {
                    const u32 th = c.regs.pir;
                    ++delay_zero_calls[th];
                    const u64 now = host_clock.counter();
                    // The poll park: the loop this yield came from, its site found (or made) on the back chain.
                    if (poll_park) {
                        poll_yield_at[th] = now;
                        poll_yield_sp[th] = c.regs.gpr[1];
                        poll_find(c);
                    }
                    const bool looping = yield_ticks && !yield_by_default && !core_mode && yield_last[th] && now - yield_last[th] < host_clock.counter_hz / 1000;
                    if (looping) {
                        free_wait(th, now + yield_ticks);
                        ++yield_sleeps[th];
                        const u64 took = host_clock.counter() - now;
                        yield_sleep_ticks[th] += took;
                        yield_credit = slept(th, took);
                    }
                    // Three host threads: a Sleep(0) loop the poll park has no site for (its test is a call, or under a
                    // lock: BioShock 2's worker, three million zero-length delays a second) parks as a yield's
                    // loop does (yield_now), from the sixteenth in a row: the chain leaves at its next block entry
                    // (KeDelayExecutionThread has taken no lock yet) and the thread's turns pass it by until the
                    // wait's end, its decrementer or an interrupt for it. A loop the poll park took since this
                    // thread's last zero-length delay is the poll park's: its row starts again. And not while the
                    // kernel has another thread for this processor (yield_has_taker): Sleep(0) is about to run it.
                    // Only a loop that has spun for a while: a park and its wake cost about 40 us of host time here, so
                    // a wait that ends sooner is cheaper spun out (Metal Gear Solid V's workers between jobs: parked
                    // from the sixteenth alone, 2,000 more parks a second and 5% more CPU for nothing). The row is of
                    // delays less than delay_spin apart (after a park: the park's length), and it parks once it has
                    // lasted that long; from then on every round parks.
                    if (yield_ticks && core_mode) {
                        const u64 apart = delay_parked[th] ? std::max<u64>(host_clock.counter_hz / 1000, 2 * yield_ticks) : delay_spin;
                        const bool polled = poll_parks[th] != delay_polls[th];
                        delay_polls[th] = poll_parks[th];
                        if (!polled && yield_last[th] && now - yield_last[th] < apart) ++delay_run[th];
                        else delay_run[th] = 0, delay_began[th] = now;
                        delay_parked[th] = false;
                        if (delay_run[th] >= 15 && now - delay_began[th] >= delay_spin && !park_until[th] && !yield_has_taker(c)) {
                            park_began[th] = now;
                            park_until[th] = now + yield_ticks;
                            yield_parked.fetch_or(1u << th, std::memory_order_seq_cst);
                            ci.leave_soon();
                            ++yield_sleeps[th];
                            delay_parked[th] = true;
                        }
                    }
                    yield_last[th] = host_clock.counter();
                }
            }
        }
        PPC::decode(HOST_CALL_DISPLACED)->exec(c, HOST_CALL_DISPLACED);
        cycles = yield_credit;
        return true;
    }
    if (call != native_call::sha_update && call != native_call::sha_transform) return false;
    // The hypervisor's SHA-1 (xbox360_patches.h): its state and bytes read through the thread's own
    // translation (its keyed and real-mode views), in place; the state copied out and back (it may lie
    // across two pages). Where any of it is not RAM, or the bytes overlap the state, the displaced mflr
    // r12 runs and the guest's own code goes on.
    const u64 state_ea = c.regs.gpr[3], data_ea = c.regs.gpr[4];
    const bool update = call == native_call::sha_update;
    const u32 state_bytes = update ? SHA_STATE_BYTES : 20, data_bytes = update ? static_cast<u32>(c.regs.gpr[5]) : 64;
    // The state's RAM: one run, or two across a page's end.
    std::pair<u64, u64> state_run[2]{};
    bool usable = ram && &cpu() == &c;
    if (usable) {
        u64 at = state_ea, left = state_bytes;
        for (u32 k = 0; k < 2 && left; ++k) {
            const translation t = translate(at, access::write);
            if (t.what != translation::kind::ram || !t.page_bytes) break;
            const u64 take = std::min(left, t.page_bytes - (at & (t.page_bytes - 1)));
            if (t.physical + take > RAM_SIZE) break;
            state_run[k] = {t.physical, take};
            at = c.next_address(at + take);
            left -= take;
        }
        usable = !left && ram_span(data_ea, data_bytes, access::read, state_run[0]) &&
                 (!state_run[1].second || ram_span(data_ea, data_bytes, access::read, state_run[1]));
    }
    if (!usable) {
        // The first few said in full: which part was not RAM, or the overlap.
        if (const u64 k = host_call_fallbacks.fetch_add(1, std::memory_order_relaxed); k < 8) {
            const translation ts = translate(state_ea, access::write), td = translate(data_ea, access::read);
            char why[256];
            std::snprintf(why, sizeof why,
                          "a SHA-1 host call the hypervisor's own code ran: state %016llx (%s %llx), %u bytes at %016llx "
                          "(%s %llx)%s",
                          static_cast<unsigned long long>(state_ea), ts.what == translation::kind::ram ? "RAM" : "not RAM",
                          static_cast<unsigned long long>(ts.physical), data_bytes, static_cast<unsigned long long>(data_ea),
                          td.what == translation::kind::ram ? "RAM" : "not RAM", static_cast<unsigned long long>(td.physical),
                          ts.what == translation::kind::ram && td.what == translation::kind::ram ? ", overlapping or crossing out of RAM" : "");
            report_unmodelled("xbox360 hypervisor", why);
        }
        PPC::decode(HOST_CALL_DISPLACED)->exec(c, HOST_CALL_DISPLACED);
        cycles = 0;
        return true;
    }
    u8 state[SHA_STATE_BYTES];
    std::memcpy(state, ram + state_run[0].first, state_run[0].second);
    std::memcpy(state + state_run[0].second, ram + state_run[1].first, state_run[1].second);
    const guest_bytes data(*this, data_ea);
    if (update) {
        cycles = xecrypt_sha_update_cycles(u32{state[0]} << 24 | u32{state[1]} << 16 | u32{state[2]} << 8 | state[3], data_bytes, data_ea) - 1;
        u8 check[SHA_STATE_BYTES];
        if (host_calls_verify) std::memcpy(check, state, sizeof check);
        xecrypt_sha_update(state, data, data_bytes, data_ea);
        if (host_calls_verify) {
            xecrypt_sha_update(check, loaded_bytes(*this, data_ea), data_bytes, data_ea);
            if (std::memcmp(check, state, sizeof check) != 0) {
                char why[200];
                std::snprintf(why, sizeof why, "a native SHA-1 update differs from its bytes read by the guest's loads: state %016llx, %u bytes at %016llx",
                              static_cast<unsigned long long>(state_ea), data_bytes, static_cast<unsigned long long>(data_ea));
                report_unmodelled("xbox360 hypervisor", why);
                std::fprintf(stderr, "[xbox360] %s\n", why);
            }
        }
        host_sha_updates.fetch_add(1, std::memory_order_relaxed);
        host_sha_bytes.fetch_add(data_bytes, std::memory_order_relaxed);
    } else {
        u8 block[64];
        std::span<const u8> p = data.piece(0, 64);
        if (p.size() < 64) {
            std::memcpy(block, p.data(), p.size());
            const std::span<const u8> rest = data.piece(p.size(), 64 - p.size());
            std::memcpy(block + p.size(), rest.data(), rest.size());
            p = {block, 64};
        }
        cycles = xecrypt_sha_transform_cycles() - 1;
        xecrypt_sha_transform(state, p.data());
        host_sha_transforms.fetch_add(1, std::memory_order_relaxed);
    }
    std::memcpy(ram + state_run[0].first, state, state_run[0].second);
    std::memcpy(ram + state_run[1].first, state + state_run[0].second, state_run[1].second);
    jsm::g_ram_write_log.note(ram + state_run[0].first, state_run[0].second);
    if (state_run[1].second) jsm::g_ram_write_log.note(ram + state_run[1].first, state_run[1].second);
    c.regs.pc = c.next_address(c.regs.lr & ~3ull);
    return true;
}
} // namespace XBOX360
