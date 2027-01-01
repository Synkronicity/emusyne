// How the machine runs: a frame's budget by the fixed clock's slices, or free running, each core's threads on host threads
// of their own beside the device timeline's.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <thread>

#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "component/cpu/ppc/jit/ppc_jit.h"
#include "helpers/cpu_workers.h"
#include "helpers/emu_rdtsc.h"
#include "helpers/host_call.h"
#include "helpers/host_debug.h"
#include "helpers/jit_guards.h"
#include "helpers/report_unmodelled.h"
#include "helpers/sha1.h"
#include "helpers/test_env.h"
#include "helpers/wall_stamp.h"
#include "gpu/xenos_tiling.h"
#include "xbox360_bus.h"
#include "xbox360_internal.h"
#include "xbox360_patches.h"

#if !defined(_WIN32)
#include <unistd.h>
#endif

#if !defined(_WIN32)
#include <dlfcn.h>
#else
// Windows has no dladdr: code addresses print without a symbol's name.
namespace {
struct Dl_info { const char *dli_sname = nullptr; void *dli_saddr = nullptr; };
[[maybe_unused]] int dladdr(const void *, Dl_info *) { return 0; }
} // namespace
#endif

namespace XBOX360 {
// The threads take turns, SLICE instructions each, in a fixed order, so every run is the same. The
// hardware runs them side by side, so a round of slices is SLICE cycles of machine time for all of
// them: the time base and decrementers advance once per round.
static constexpr u64 SLICE = 1024;

static u64 state_hash(const PPC::core &c) {
    u64 h = 0xcbf29ce484222325ull;
    auto mix = [&](u64 v) { h = (h ^ v) * 0x100000001b3ull; };
    for (u64 v : c.regs.gpr) mix(v);
    for (u64 v : c.regs.fpr) mix(v);
    mix(c.regs.pc), mix(c.regs.lr), mix(c.regs.ctr), mix(c.regs.msr), mix(c.regs.cr_value());
    mix(c.regs.xer), mix(c.regs.dec), mix(c.regs.srr0), mix(c.regs.srr1), mix(c.dec_pending);
    return h;
}

// The vector registers and the floating-point status, apart (a NaN's bits may differ between the tiers).
static u64 vector_hash(const PPC::core &c) {
    u64 h = 0xcbf29ce484222325ull;
    auto mix = [&](u64 v) { h = (h ^ v) * 0x100000001b3ull; };
    for (const auto &v : c.regs.vr)
        for (u32 w : v.w) mix(w);
    mix(c.regs.fpscr), mix(c.regs.vscr);
    return h;
}

// Memory's, a megabyte at a time: four lanes of 8 bytes, so that 512 MB takes a moment.
static u32 memory_hash(const u8 *p, size_t bytes) {
    u64 h[4] = {1, 2, 3, 4};
    for (size_t at = 0; at + 32 <= bytes; at += 32)
        for (u32 k = 0; k < 4; ++k) {
            u64 v;
            std::memcpy(&v, p + at + 8 * k, 8);
            h[k] = (h[k] ^ v) * 0x9e3779b97f4a7c15ull;
            h[k] ^= h[k] >> 32;
        }
    const u64 all = ((h[0] * 31 + h[1]) * 31 + h[2]) * 31 + h[3];
    return static_cast<u32>(all ^ (all >> 32));
}

void core::log_state(const PPC::core &c, const char *what) const {
    std::fprintf(stderr, "[xbox360 state] %s %llu t%u pc %016llx msr %016llx lr %016llx dec %08x%s %016llx i%llu\n", what,
                 static_cast<unsigned long long>(machine_cycles), c.regs.pir, static_cast<unsigned long long>(c.regs.pc),
                 static_cast<unsigned long long>(c.regs.msr), static_cast<unsigned long long>(c.regs.lr), c.regs.dec,
                 c.dec_pending ? "*" : "", static_cast<unsigned long long>(state_hash(c)),
                 static_cast<unsigned long long>(c.cycles));
    // XBOX360_SLICE_REGS=1: each logged state's registers too, to find which one two runs differ in.
    static const bool regs = test_env("XBOX360_SLICE_REGS") != nullptr;
    if (!regs) return;
    std::fprintf(stderr, "[xbox360 regs] t%u cr %08x xer %08llx ctr %016llx srr0 %016llx srr1 %016llx", c.regs.pir,
                 static_cast<u32>(c.regs.cr_value()), static_cast<unsigned long long>(c.regs.xer),
                 static_cast<unsigned long long>(c.regs.ctr), static_cast<unsigned long long>(c.regs.srr0),
                 static_cast<unsigned long long>(c.regs.srr1));
    for (u32 i = 0; i < 32; ++i) std::fprintf(stderr, " r%u %llx", i, static_cast<unsigned long long>(c.regs.gpr[i]));
    for (u32 i = 0; i < 32; ++i)
        if (c.regs.fpr[i]) std::fprintf(stderr, " f%u %llx", i, static_cast<unsigned long long>(c.regs.fpr[i]));
    std::fprintf(stderr, "\n");
}

// The frontend runs the machine again after a pause (or a menu): its next frame anchors the
// real-time clock again, so the time it stood still is not caught up. The play, not the pause:
// the GUI sends pause() just before it stops its emulation thread, which may still start one more
// frame (it would take the mark, and the real pause after it would count); play() comes while the
// thread is stopped, so its mark is for the gap just ended. Only a flag here (the frontend's thread).
void core::play() {
    pause_asked.store(false, std::memory_order_release);
    rt_resumed.store(true, std::memory_order_release);
}

// From the frontend's thread: the machine held now (threads 1-5; thread 0 and the device thread stop at the
// frame's end), and again at a frame's end while the pause lasts (run_free).
void core::pause() {
    pause_asked.store(true, std::memory_order_release);
    begin_hold();
}

// A thread that sees the hold: noted once, its timer disarmed (its decrementer counts time base ticks, which stand
// still with the machine); armed again when the hold ends (the worker loop, on this thread's own vCPU).
void core::hold_here(u32 t) {
    if (held_threads.load(std::memory_order_relaxed) >> t & 1) return;
    held_threads.fetch_or(1u << t, std::memory_order_acq_rel);
    free_where[t].store(12, std::memory_order_relaxed);
    if (g_cpu_workers.start && timer_at[t]) {
        host_clock.disarm();
        timer_at[t] = 0;
    }
    dec_armed[t] = ~0ull;
}

// Free running (xbox360_bus.h): real time, every thread started, nothing that needs the fixed
// interleaving, and not turned off (XBOX360_THREADED=0).
bool core::free_ready() const { return real_time && free_allowed && threads_may_split(); }

void core::jitter(u32 t) {
    u64 &x = jitter_state[t];
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    if (x % 1000 >= jitter_permille) return;
    ++jitter_pauses[t];
    host_clock.spin_until(host_clock.counter() + (x >> 20) % jitter_max_ticks);
}

// Threaded mode may run: allowed, every thread started (none suspended: the hypervisor's CTRL
// bring-up and anything that suspends a thread run in lockstep), and no debug switch that needs the
// fixed interleaving (traces, PC hits, state hashes, slice logs, watches, the MMU trace).
bool core::parallel_ready() const { return threads_allowed && threads_may_split(); }

// One quantum on host threads of their own: the machine's own thread runs thread 0, five workers
// threads 1-5, each `slice` instructions at once with the others (the plain interpreter in this
// phase), then all meet here again. At EL1 the workers are the host adapter's (helpers/
// cpu_workers.h: vCPUs of their own, asleep in WFI between quanta); elsewhere std::threads.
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

PPC::core *core::stopped_thread() {
    for (auto &c : threads)
        if (c.stopped) return &c;
    return nullptr;
}

const char *core::stopped_why() {
    if (!std::atomic_ref<bool>(stop_reported).load(std::memory_order_acquire)) return nullptr;
    const PPC::core *c = stopped_thread();
    return c ? c->stop_reason : nullptr;
}

// A thread spinning in the idle loop with nothing to wake it: interrupts on, the byte clear, no
// external interrupt deliverable to it and no decrementer pending. It is set at the loop's top with
// the loop's own state (r3 0, CR0 equal), which the loop would leave as it is, and runs no slice
// until something changes. The loop would see another thread's store at its next slice start, as
// the check does.
bool core::idle_parked(PPC::core &c) {
    const u64 top = idle_parking && !(c.regs.pc & 3) ? idle_top_of(c.regs.pc) : 0;
    if (!top) return false;
    if (!(c.regs.msr & PPC::MSR_EE) || std::atomic_ref<bool>(c.dec_pending).load(std::memory_order_acquire) ||
        iic.deliverable(c.regs.pir) != IIC::VECTOR_NONE)
        return false;
    if (!ram) return false;
    for (u32 i = 0; i < IDLE_WORDS.size(); ++i) {
        const u8 *w = ram + (top - 0x80000000u) + 4 * i;
        if ((u32{w[0]} << 24 | u32{w[1]} << 16 | u32{w[2]} << 8 | w[3]) != IDLE_WORDS[i]) return false;
    }
    // Translated as thread c's (free running, its host thread already names it: tls_cpu).
    PPC::core *was = running;
    if (!tls_cpu) running = &c;
    // The byte's address as the load forms it: 32 bits wide outside 64-bit mode.
    const u64 ea = c.regs.gpr[13] + 8;
    const translation t = translate(c.mode64() ? ea : ea & 0xffffffffu, access::read);
    running = was;
    if (t.what != translation::kind::ram || t.physical >= RAM_SIZE || ram[t.physical]) return false;
    c.regs.pc = top;
    c.regs.gpr[3] = 0;
    c.regs.crf[0] = static_cast<u8>(2 | (c.regs.xer >> 31)); // EQ, and SO from XER
    return true;
}

// The machine time of the next thing that can change a parked thread's lot: the next millisecond
// (the devices, the display, the SMC's clock), the next poll of a held command ring, the earliest
// decrementer to pass zero, and the debug switches' points.
u64 core::next_event() const {
    u64 next = (machine_cycles / CLOCK_PERIOD + 1) * CLOCK_PERIOD;
    // Free running with a device thread, it polls a held ring on its own timer (device_turn).
    if (xenos_gpu.cp.held() && !(device_thread && free_running.load(std::memory_order_acquire)))
        next = std::min(next, (machine_cycles / GPU::core::WAIT_POLL + 1) * GPU::core::WAIT_POLL);
    if (const u64 due = xenos_gpu.display_due.load(std::memory_order_relaxed); due > machine_cycles) next = std::min(next, due);
    if (!dec_local)
        for (const auto &c : threads)
            if (!c.suspended) next = std::min(next, ((machine_cycles >> 6) + c.regs.dec + 1) << 6);
    for (u64 at : {stop_at, hits_from, state_period ? state_next : 0, trace_at, slice_log_from, slice_log_to})
        if (at > machine_cycles) next = std::min(next, at);
    for (const sata_delay &d : sata_delays)
        if (d.due > machine_cycles && !d.released) next = std::min(next, d.due);
    for (const sata_line &l : sata_lines)
        if (l.due > machine_cycles) next = std::min(next, l.due);
    return next;
}

u64 core::rt_machine_at(u64 counter) const {
    if (counter <= rt_anchor_counter) return rt_anchor_machine;
    return rt_anchor_machine + mc_per_tick.floor(counter - rt_anchor_counter);
}

u64 core::rt_counter_at(u64 m) const {
    if (m <= rt_anchor_machine) return rt_anchor_counter;
    return rt_anchor_counter + tick_per_mc.ceil(m - rt_anchor_machine);
}

// A reboot the SMC was asked for (82h 04): the machine powered on again, as at the start, with the
// flash as this run wrote it (the image file is not written), the hard drive and the disc as they
// are. A system update writes the flash, then asks for this.
void core::reboot() {
    std::fprintf(stderr, "[xbox360] reboot (SMC 82h 04) at %llu machine cycles: powered on again with the flash as written this run\n",
                 static_cast<unsigned long long>(machine_cycles));
    // XBOX360_FLASH_DUMP=path: the flash as this run left it, written there first (with its spare
    // bytes where the image had them), to inspect what the system wrote (tools/x360_nand.py).
    if (const char *path = test_env("XBOX360_FLASH_DUMP"); path && *path) {
        const std::vector<u8> &image = nand_physical.empty() ? nand : nand_physical;
        if (FILE *f = std::fopen(path, "wb")) {
            std::fwrite(image.data(), 1, image.size(), f);
            std::fclose(f);
            std::fprintf(stderr, "[xbox360] flash written to %s (%zu bytes)\n", path, image.size());
        }
    }
    rebooting = true;
    reset();
    rebooting = false;
}

void core::run_cpu(u64 budget) {
    if (smc.reboot_asked.load(std::memory_order_acquire)) reboot();
    if (real_time && rt_unanchored) {
        rt_anchor_counter = host_clock.counter();
        rt_anchor_machine = machine_cycles;
        rt_unanchored = rt_suspended = false;
        rt_resumed.store(false, std::memory_order_relaxed);
    }
    if (real_time && rt_suspended) {
        // Back from the frontend's pause (it called play): the clock starts again from where the
        // machine stood when it stopped, as the Xbox's resume does. Any other gap between frames (a
        // slow frame, a host hitch) is time the machine catches up.
        if (rt_resumed.exchange(false, std::memory_order_acq_rel)) {
            rt_anchor_machine = std::max(machine_cycles, rt_machine_at(rt_suspend_counter));
            rt_anchor_counter = host_clock.counter();
            std::fprintf(stderr, "[xbox360] play: the clock started again at %llu machine cycles (the machine at %llu: %.2f ms ahead)\n",
                         static_cast<unsigned long long>(rt_anchor_machine), static_cast<unsigned long long>(machine_cycles),
                         static_cast<double>(rt_anchor_machine - machine_cycles) / 3.2e6);
        }
        rt_suspended = false;
    }
    // Held for the frontend's pause: ended by the first frame after its play (one before it runs held), the clock started
    // again first. A thread woken before that read the time base on the old anchor, the pause's length ahead, and each
    // thread's is never let go back (tb_seen): its time stood still for as long as the pause had been (a boot animation
    // paused 16 s then took the GPU for hung, its time not moving).
    if (free_hold.load(std::memory_order_acquire) && !pause_asked.load(std::memory_order_acquire)) end_hold();
    if (real_time && !stopped_thread() && (free_running.load(std::memory_order_acquire) || free_ready())) {
        run_free(budget);
        rt_suspend_counter = host_clock.counter();
        rt_suspended = true;
        // XBOX360_TEST_PAUSE=frame,ms,lock ms (a test switch): after that frame a pause as a frontend makes one (pause(), its
        // thread away for `ms`, play()), with the machine's lock held from its start for `lock ms` and the timeline's thread
        // rung into it, as when an inspector reads memory while the machine is paused: no display event may go out in it, and
        // the vertical blanks must come again at once after it.
        if (static const char *test = test_env("XBOX360_TEST_PAUSE"); test) {
            static const u64 at = std::strtoull(test, nullptr, 0), ms = std::strchr(test, ',') ? std::strtoull(std::strchr(test, ',') + 1, nullptr, 0) : 0,
                             lock_ms = std::strrchr(test, ',') != std::strchr(test, ',') ? std::strtoull(std::strrchr(test, ',') + 1, nullptr, 0) : 0;
            static bool done = false;
            if (!done && frames >= at && !stopped_thread()) {
                done = true;
                pause();
                const u64 from = host_clock.counter(), hz = host_clock.counter_hz;
                {
                    const machine_guard held(*this);
                    free_wake(DEVICE);
                    while (host_clock.counter() - from < hz * lock_ms / 1000) emu_cpu_relax();
                }
                while (host_clock.counter() - from < hz * ms / 1000) emu_cpu_relax();
                play();
            }
        }
        if (PPC::core *c = stopped_thread(); c && !stop_reported) {
            running = c;
            report_stop();
        }
        return;
    }
    if (free_code_left) {
        free_code_left = false;
        ci.invalidate_all();
        if (ram_in_layer) PPC::host_mmu::invalidate_all_code();
    }
    while (budget && !stopped_thread()) {
        // A round of turns: IPIs sent in the last become deliverable (IIC::thread_block::fresh).
        iic.new_round();
        if (hits_from && machine_cycles >= hits_from) {
            ci_enabled = false;
            for (auto &c : threads) c.hits_left = 10000;
            hits_from = 0;
            std::fprintf(stderr, "[xbox360] PC hits armed at %llu cycles; the plain interpreter from here\n",
                         static_cast<unsigned long long>(machine_cycles));
        }
        // The JIT's async compiles need the workers in either mode (in the reference mode they do
        // nothing else): started at the first slice.
        if (ci_enabled && ci.jit && !ci.jit_sync && !pool.started && !ensure_workers()) ci.jit_sync = true;
        const bool parallel = parallel_ready();
        u64 slice = std::min(budget, parallel ? quantum : SLICE);
        // Every thread parked in the idle loop: on to the next event at once, no thread running.
        bool all_parked = idle_parking;
        for (auto &c : threads)
            if (all_parked && !c.suspended) all_parked = idle_parked(c);
        if (all_parked) {
            slice = std::min(budget, std::max<u64>(next_event() - machine_cycles, 1));
            park_skipped += slice;
        }
        // XBOX360_STATE_PCS=from,to (cycles; a debugging aid): each slice between them, where each thread is and what it has taken.
        static const std::pair<u64, u64> told = [] {
            const char *v = test_env("XBOX360_STATE_PCS");
            char *end = nullptr;
            const u64 from = v ? std::strtoull(v, &end, 0) : ~0ull;
            return std::pair<u64, u64>{from, end && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : ~0ull};
        }();
        PPC::tell_interrupts = PPC::ci::tell_chains = machine_cycles >= told.first && machine_cycles < told.second && test_env("XBOX360_STATE_CHAINS");
        if (machine_cycles >= told.first && machine_cycles < told.second) {
            std::fprintf(stderr, "[xbox360 pcs] %llu%s", static_cast<unsigned long long>(machine_cycles), all_parked ? " parked" : "");
            for (const auto &c : threads)
                std::fprintf(stderr, " %llx:%llx:%llx:%llx", static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.lr), static_cast<unsigned long long>(c.interrupts_taken),
                             static_cast<unsigned long long>(state_hash(c) & 0xffff));
            std::fprintf(stderr, "\n");
        }
        if (state_period && machine_cycles >= state_next) {
            u64 h = 0;
            for (const auto &c : threads) h = h * 31 + state_hash(c);
            std::fprintf(stderr, "[xbox360 state] hash %llu %016llx\n", static_cast<unsigned long long>(machine_cycles),
                         static_cast<unsigned long long>(h));
            // XBOX360_STATE_HASH_RAM=1: each thread's registers and vectors, and each megabyte of memory, by itself: what two
            // runs (two tiers) first differ in.
            static const bool with_memory = test_env("XBOX360_STATE_HASH_RAM") != nullptr;
            if (with_memory) {
                std::string line;
                char text[40];
                for (const auto &c : threads)
                    std::snprintf(text, sizeof text, " %016llx/%016llx", static_cast<unsigned long long>(state_hash(c)),
                                  static_cast<unsigned long long>(vector_hash(c))),
                        line += text;
                line += " ram";
                for (size_t at = 0; at < RAM_SIZE; at += 1u << 20) std::snprintf(text, sizeof text, " %08x", memory_hash(ram + at, 1u << 20)), line += text;
                std::fprintf(stderr, "[xbox360 state] parts %llu%s\n", static_cast<unsigned long long>(machine_cycles), line.c_str());
            }
            // XBOX360_STATE_HASH_DUMP=n,path: RAM as it stands at the nth hash (XBOX360_RAM_DUMP_BYTES: its first bytes only).
            if (static const char *dump = test_env("XBOX360_STATE_HASH_DUMP"); dump && ram) {
                static u64 point = 0;
                char *path = nullptr;
                const u64 wanted = std::strtoull(dump, &path, 0);
                if (++point == wanted && *path == ',') {
                    u64 bytes = RAM_SIZE;
                    if (const char *limit = test_env("XBOX360_RAM_DUMP_BYTES")) bytes = std::min<u64>(RAM_SIZE, std::strtoull(limit, nullptr, 0));
                    if (FILE *f = std::fopen(path + 1, "wb")) {
                        const size_t written = std::fwrite(ram, 1, bytes, f);
                        std::fclose(f);
                        std::fprintf(stderr, "[xbox360 state] RAM at hash %llu written to %s (%zu bytes)\n",
                                     static_cast<unsigned long long>(point), path + 1, written);
                    }
                }
            }
            // The bench line: host time since the first hash, and the time spent compiling. A span's
            // speed is its time less its compiles, exact with compiles synchronous (XBOX360_JIT_SYNC=1):
            // compile_ms sums every thread's, so with async compiles it overlaps the run.
            static const auto first = std::chrono::steady_clock::now();
            std::fprintf(stderr, "[xbox360 bench] %llu wall_ms %.1f compile_ms %.1f\n",
                         static_cast<unsigned long long>(machine_cycles),
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - first).count(),
                         static_cast<double>(ci.compile_ns.load(std::memory_order_relaxed)) / 1e6);
            while (state_next <= machine_cycles) state_next += state_period;
        }
        bool any = all_parked;
        if (parallel && !all_parked) {
            // At the barrier, in thread order: interrupts taken, parked threads left out; then the
            // quantum on every other thread at once.
            std::array<bool, 6> runs{};
            for (u32 t = 0; t < THREADS; ++t) {
                PPC::core &c = threads[t];
                running = &c;
                take_external(c, true);
                runs[t] = !idle_parked(c);
                if (runs[t]) ++park_stats[t].ran;
                else ++park_stats[t].parked;
            }
            run_parallel(slice, runs);
            running = &threads[0];
            any = true;
        }
        for (auto &c : threads) {
            if (c.suspended || all_parked || parallel) continue;
            any = true;
            running = &c;
            if (machine_cycles >= slice_log_from && machine_cycles < slice_log_to) log_state(c, "slice");
            if (trace_at && machine_cycles >= trace_at && c.trace && c.trace_from == ~0ull) c.trace_from = c.cycles;
            // An interrupt pending at the thread when its slice starts is taken first.
            take_external(c, true);
            if (idle_parked(c)) {
                ++park_stats[c.regs.pir].parked;
                continue;
            }
            ++park_stats[c.regs.pir].ran;
            if (ci_enabled) ci.run(c, slice);
            else c.run(slice);
            if (c.stopped) break;
            if (c.stopped) break;
        }
        if (stopped_thread()) break;
        if (!any) {
            threads[0].stop("every thread is suspended, and nothing modelled can wake one");
            break;
        }
        if (!real_time) {
            if (!advance_machine(slice)) break;
            budget -= slice;
            continue;
        }
        // Real time: with every thread idle, the machine waits in real time for its next event
        // (the Xbox's park: a spin when it is near, the host's wait otherwise); then it is advanced
        // to the clock's time, event by event, within the frame's budget.
        u64 event = 0;
        if (all_parked) {
            event = next_event();
            const u64 until = rt_counter_at(event), now = host_clock.counter();
            if (until > now) {
                if (until - now < host_clock.spin_limit()) host_clock.spin_until(until);
                else host_clock.wait_until(until);
                ++rt_waits;
                rt_wait_ticks += host_clock.counter() - now;
            }
        }
        u64 target = std::max(machine_cycles, rt_machine_at(host_clock.counter()));
        if (all_parked) target = std::max(target, event);
        target = std::min(target, machine_cycles + budget);
        bool advanced = true;
        while (advanced && machine_cycles < target) {
            const u64 step = std::min(target - machine_cycles, std::max<u64>(next_event() - machine_cycles, 1));
            advanced = advance_machine(step);
            if (advanced) budget -= step;
        }
        if (!advanced) break;
    }
    if (real_time) {
        rt_suspend_counter = host_clock.counter();
        rt_suspended = true;
        const u64 clock = rt_machine_at(rt_suspend_counter);
        perf_late_cycles.store(clock > machine_cycles ? clock - machine_cycles : 0, std::memory_order_relaxed);
    }
    if (PPC::core *c = stopped_thread(); c && !stop_reported) {
        running = c;
        report_stop();
    }
}

u64 core::live_time_base(PPC::core &c) {
    const u64 timeline = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
    const u64 tb = std::atomic_ref<u64>(c.shared->tb).load(std::memory_order_acquire);
    // The machine cycles now: at native mftb's rate where it computes the time base itself
    // (jit::live_tb), so the two never disagree; else rt_machine_at's.
    const u64 counter = host_clock.counter();
    u64 now = rt_machine_at(counter);
    if (const u64 rate = PPC::jit::live_tb.mc_per_tick_q32; rate && PPC::jit::live_tb.anchor) {
        now = rt_anchor_machine;
        if (counter > rt_anchor_counter) now += static_cast<u64>((static_cast<unsigned __int128>(counter - rt_anchor_counter) * rate) >> 32);
    }
    u64 live = tb + (now > timeline ? (now >> 6) - (timeline >> 6) : 0);
    // The timeline's step between the two loads can make it read ahead or behind by that step:
    // never below what this thread read before.
    if (live < c.tb_seen) live = c.tb_seen;
    c.tb_seen = live;
    return live;
}

// The blocks the cached interpreter dropped are freed once every thread inside a block when they
// were counted has left it (its free_seq moved on); the machine thread is outside one here.
void core::free_collect() {
    // With a compile thread the freeing is that thread's, and this one never waits for the interpreter's lock: at a game's
    // start the freeing of its loader's blocks took the timeline's thread 7 to 40 ms, and vertical blanks went out up to
    // 33 ms late. Counted again only once the compile thread has done the last.
    const bool elsewhere = compile_thread && device_timeline;
    if (elsewhere && ci.collect_asked.load(std::memory_order_acquire)) return;
    if (free_dead) {
        // The device thread collects while thread 0 runs too: its blocks are checked then.
        for (u32 t = device_timeline ? 0 : 1; t < THREADS; ++t) {
            const u32 seq = free_seq[t].load(std::memory_order_acquire);
            if ((seq & 1) && seq == free_dead_seq[t]) return;
        }
        if (elsewhere) {
            ci.collect_asked.store(free_dead, std::memory_order_release);
            free_dead = 0;
            wake_compiler();
            return;
        }
        ci.collect_first(free_dead);
        free_dead = 0;
    }
    const size_t n = elsewhere ? ci.dropped_soon() : ci.dropped();
    if (!n) return;
    for (u32 t = 0; t < THREADS; ++t) free_dead_seq[t] = free_seq[t].load(std::memory_order_acquire);
    free_dead = n;
}

// A frame's `budget` of machine time, free running: thread 0's chunks on this thread, and after each
// the timeline brought to the host clock's time, event by event; with thread 0 parked, a sleep
// until its bell or the next event.
void core::run_free(u64 budget) {
    if (!free_running.load(std::memory_order_acquire)) {
        if (!ensure_workers()) {
            threads[0].stop("free running: the host could not start the CPU workers");
            return;
        }
        threaded = true;
        ci.shared = true;
        ci.free_running = true;
        iic.hold_ipis = false;
        {
            const char *poll = test_env("XBOX360_IDLE_POLL_US");
            idle_poll_ticks = poll ? std::max<u64>(1, host_clock.counter_hz * std::strtoull(poll, nullptr, 10) / 1'000'000) : 0;
            {
                const char *us = test_env("XBOX360_MICROSLEEP_US");
                microsleep_ticks = us ? host_clock.counter_hz * std::strtoull(us, nullptr, 10) / 1'000'000 : 0;
                microsleep_armed_at.fill(0);
                microsleeps.fill(0);
                spin_census = test_env("XBOX360_SPIN_CENSUS") != nullptr;
            }
            kicks_off = test_env("XBOX360_NO_KICKS") != nullptr;
            if (const char *j = test_env("XBOX360_JITTER")) {
                char *end{};
                jitter_permille = static_cast<u32>(std::strtoul(j, &end, 10));
                const u64 us = *end == ',' ? std::strtoull(end + 1, &end, 10) : 2000;
                const u64 seed = *end == ',' ? std::strtoull(end + 1, nullptr, 10) : 1;
                jitter_max_ticks = std::max<u64>(1, host_clock.counter_hz * us / 1'000'000);
                for (u32 t = 0; t < HOST_THREADS; ++t) jitter_state[t] = (seed + t) * 0x9E3779B97F4A7C15ull | 1;
                std::fprintf(stderr, "[xbox360] jitter: %u in 1000 turns paused up to %llu us (seed %llu)\n", jitter_permille,
                             static_cast<unsigned long long>(us), static_cast<unsigned long long>(seed));
            }
        }
        iic.new_round();
        for (auto &b : free_bells) b.rung.store(0, std::memory_order_relaxed);
        // The time base live: the timeline's ticks plus the host clock's time since its last step
        // (a guest's short mftb delay would otherwise wait for the timeline's next event). Native
        // code built so far reads the shared TB itself: dropped.
        PPC::jit::live_time_base = true;
        // Native mftb computes it itself where the host clock is the VM's counter (cntvct_el0), from
        // the real-time anchor (its two fields together, as its ldp reads them), the timeline and
        // the counter's rate in 32.32 fixed point, which live_time_base uses too
        // (XBOX360_JIT_MFTB_CALL=1: the call to read_tb, as before).
        if (host_clock.counter_is_cntvct && host_clock.counter_hz && &rt_anchor_machine == &rt_anchor_counter + 1 &&
            !test_env("XBOX360_JIT_MFTB_CALL"))
            PPC::jit::live_tb = {&rt_anchor_counter, &machine_cycles,
                                 static_cast<u64>((static_cast<unsigned __int128>(3'200'000'000ull) << 32) / host_clock.counter_hz)};
        ci.invalidate_all();
        if (ram_in_layer) PPC::host_mmu::invalidate_all_code();
        for (auto &c : threads) {
            c.tb_seen = 0;
            c.mem.time_base = [](void *ctx, PPC::core &c) { return static_cast<core *>(ctx)->live_time_base(c); };
        }
        // Each thread's own decrementer and timer (rule 5): at EL1, where each vCPU has its timer;
        // the default (XBOX360_LOCAL_DEC=0: the timeline's, as before). A running thread's timer is
        // armed too, its expiry taking the chain's budget (XBOX360_DEC_ARM_RUNNING=0: taken between
        // chunks). Measured level with the timeline's to the 1888 dashboard (60 and 70 s against 70
        // and 70, both at real time) once the machine lock left the threads' turns and the scan-out
        // left the machine thread; slower before that (X360_PPC_JIT_DESIGN.md, rule 5).
        {
            const char *local = test_env("XBOX360_LOCAL_DEC");
            dec_local = g_cpu_workers.start != nullptr && !(local && local[0] == '0');
            const char *running = test_env("XBOX360_DEC_ARM_RUNNING");
            arm_running = !(running && running[0] == '0');
        }
        // XBOX360_NATIVE_IRQ=0 (a test switch): external interrupts let through by native code are taken by C. So too where each
        // is to be seen (their latencies, the MMU trace), or where the machine's lock is wanted at every turn.
        if (const char *native = test_env("XBOX360_NATIVE_IRQ"); dec_local && !lock_every_turn && !irq_latency && !mmu_trace && !(native && native[0] == '0'))
            for (u32 t = 0; t < THREADS; ++t) {
                static_assert(sizeof(std::atomic<u64>) == sizeof(u64) && offsetof(IIC::thread_block, fresh) == offsetof(IIC::thread_block, pending) + 4);
                threads[t].irq_pending = reinterpret_cast<const u64 *>(&iic.blocks[t].pending);
                threads[t].irq_priority = &iic.blocks[t].task_priority;
                threads[t].irq_counts = reinterpret_cast<u64 *>(&irq_taken[t][0]);
            }
        if (dec_local) {
            dec_armed.fill(~0ull);
            for (auto &c : threads) {
                c.start_live_dec();
                if (arm_running)
                    c.mem.dec_written = [](void *ctx, PPC::core &c) { static_cast<core *>(ctx)->arm_dec(c); };
            }
            // A running thread's expiry takes its chain's budget (jit_guards::kick_budget, as a
            // kick's): no page table edited (a sleeping one's wait ends by itself).
            g_jit_guards.timer_events = arm_running;
        }
        // XBOX360_HW_WATCH: the hit handler set here, inside the VM, the host's watchpoints known; the
        // watch itself armed at its start frame (free_turn).
        if (hw_watch.bytes && !hw_watch.active.load(std::memory_order_acquire) && !hw_watch.off) {
            if (!g_host_debug.set_watchpoint || !g_host_debug.watchpoints || !g_host_debug.watchpoints()) {
                std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: this host gives no hardware watchpoints (EL1 under HVF only): nothing watched\n");
                hw_watch.bytes = 0;
            } else {
                std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: %#x bytes at physical %08x, %s%s, %llu hits; %u watchpoints\n", hw_watch.bytes,
                             hw_watch.physical, hw_watch.read ? "reads" : "", hw_watch.write ? (hw_watch.read ? " and writes" : "writes") : "",
                             static_cast<unsigned long long>(hw_watch.budget), g_host_debug.watchpoints());
                g_host_debug.set_watch_handler(&core::hw_watch_hit, this);
                // Only vCPUs a guest thread runs on arm them (free_turn adds each): the device
                // thread's own reads of the same RAM are not the guest's.
                if (g_host_debug.set_watch_vcpus) g_host_debug.set_watch_vcpus(0);
            }
        }
        const char *cores_from = "by XBOX360_HOST_CORES"; // (for the log: who chose)
        {
            // A Xenon core's two threads on one host thread (core_loop): three host cores, the default (the owner,
            // 2026-12-16: "we should default to 3. We're on a power budget"). XBOX360_HOST_CORES=6: a host thread each, the
            // default where the host says so (cpu_workers::thread_each: a Steam Deck. Far Cry 3 there 28-30 pictures a second
            // with six and 23-28 with three, at the same 15 W; Dragon's Dogma 30 with both, at 0 to 0.8 W more with six).
            const char *cores = test_env("XBOX360_HOST_CORES");
            const unsigned long asked = cores ? std::strtoul(cores, nullptr, 10) : g_cpu_workers.thread_each ? 6 : 0;
            if (!cores) cores_from = g_cpu_workers.thread_each ? "the default on a Steam Deck" : "the default";
            core_mode = false;
            if (asked != 6) {
                if (dec_local && arm_running && device_timeline && g_cpu_workers.start) core_mode = true;
                else if (asked == 3)
                    std::fprintf(stderr, "[xbox360] XBOX360_HOST_CORES=3 needs each vCPU's own timer (EL1, XBOX360_LOCAL_DEC and "
                                         "XBOX360_DEC_ARM_RUNNING on) and the device thread's timeline: six host threads as before\n");
            }
            if (!core_mode && asked != 6) cores_from = "no timer of its own for each vCPU, or no device thread, for three";
            core_split = core_mode && asked == 4 ? 1 : 0;
            // The slice: 25 us on macOS (100 until 2026-12-25), 100 elsewhere. At 100, Skyrim's rendezvous of its threads at
            // its first load was missed now and then and the game stood still (2 of 25 runs at 100, none of 18 and of three
            // 29-disc sweeps at 25); the shorter turns cost 0.2-0.8% of one host core more there (X360_SWEEP.md, 2026-12-24
            // night). Every number is the Mac's (HVF): a turn's end costs more under WHP and KVM, so the other hosts keep
            // 100 until 25 has been measured on them.
#if defined(__APPLE__)
            constexpr u64 slice_us = 25;
#else
            constexpr u64 slice_us = 100;
#endif
            const char *slice = test_env("XBOX360_CORE_SLICE_US");
            core_slice_ticks = host_clock.counter_hz * (slice ? std::strtoull(slice, nullptr, 10) : slice_us) / 1'000'000;
            core_timer_at = core_slice_end = {};
            // Every thread taken as runnable until its first turn: a core's first turn ended only at its slice. Taken
            // as idle, that turn had no end but a kick or its timer, and where free running began inside a rendezvous
            // (the kernel's time-base barrier between POST 66 and 69, each thread spinning on its byte of a word the
            // others set theirs in), a core's first thread spun for its partner, which could not run, until its
            // decrementer, up to 43 s: no picture by 15 s (a build whose timing had moved hung 1 boot in 3 so).
            core_runnable.fill(true);
            core_spun = {};
            park_until = park_began = take_wait = {};
            wait_look_at = {};
            for (auto &ask : wait_ask) ask.store(0, std::memory_order_relaxed);
            if (const u32 were = wait_parked.exchange(0, std::memory_order_seq_cst)) poll_parked.fetch_and(~were, std::memory_order_seq_cst);
        }
        for (u32 t = 0; t < THREADS; ++t) free_cycles_from[t] = threads[t].cycles;
        free_counter_from = host_clock.counter();
        free_running.store(true, std::memory_order_release);
        pool.generation.fetch_add(1, std::memory_order_release);
        pool.kick.fetch_add(1, std::memory_order_release);
        if (g_cpu_workers.start)
            for (unsigned k = 1; k < (device_thread ? HOST_THREADS : THREADS); ++k) g_cpu_workers.wake(g_cpu_workers.host, k);
        else pool.kick.notify_all();
        std::fprintf(stderr, "[xbox360] free running from %llu machine cycles: six threads on %s (%s)%s\n",
                     static_cast<unsigned long long>(machine_cycles),
                     core_split ? "four host threads, core 0's two each on one of its own" : core_mode ? "three host threads, a core's two on each" : "host threads of their own",
                     cores_from,
                     device_timeline ? ", the timeline and the GPU on a device thread" : device_thread ? ", the GPU on a device thread" : "");
    }
    PPC::core &c0 = threads[0];
    tls_cpu = &c0;
    frame_running.store(true, std::memory_order_release); // (the clock's limit past a frame's end is off: CLOCK_PAST)
    const u64 end = run_to ? run_to : machine_cycles + budget;
    static const bool debug = test_env("XBOX360_FREE_DEBUG") != nullptr;
    bool ok = true;
    if (device_timeline) {
        // The device thread advances the machine to the frame's end, and rings thread 0 there:
        // until then this host thread runs thread 0, asleep while it has nothing to run.
        // XBOX360_TEST_LATE_FRAMES=from,to,ms (a test switch): each frame from `from` to `to` begins that late, its thread held
        // here first (as a cold shader compile or a picture written can hold it), so the timeline is at the frame's end before
        // the frame's first turn.
        if (static const char *late = test_env("XBOX360_TEST_LATE_FRAMES"); late) {
            static const u64 from = std::strtoull(late, nullptr, 0), to = std::strchr(late, ',') ? std::strtoull(std::strchr(late, ',') + 1, nullptr, 0) : from,
                             ms = std::strrchr(late, ',') ? std::strtoull(std::strrchr(late, ',') + 1, nullptr, 0) : 0;
            if (frames >= from && frames <= to)
                for (const u64 until = host_clock.counter() + host_clock.counter_hz * ms / 1000; host_clock.counter() < until;) emu_cpu_relax();
        }
        free_end.store(end, std::memory_order_release);
        free_wake(DEVICE);
        if (core_mode) {
            core_loop(0, end);
            tls_cpu = &c0;
        }
        while (!core_mode && std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) < end && !stopped_thread()) {
            free_steps.fetch_add(1, std::memory_order_relaxed);
            microsleep_arm(0);
            if (free_turn(c0)) {
                microsleep_after(0);
                continue;
            }
            const u64 now = host_clock.counter();
            free_wait(0, look_again_at(0));
            ++rt_waits;
            rt_wait_ticks += host_clock.counter() - now;
        }
        ok = false;
    }
    while (ok && machine_cycles < end && !stopped_thread()) {
        free_steps.fetch_add(1, std::memory_order_relaxed);
        if (!free_turn(c0)) {
            u64 event;
            {
                const machine_guard guard(*this);
                event = std::min(next_event(), end);
            }
            const u64 now = host_clock.counter();
            u64 until = rt_counter_at(event);
            if (const u64 look = look_again_at(0)) until = std::min(until, look);
            if (until > now) {
                free_wait(0, until);
                ++rt_waits;
                rt_wait_ticks += host_clock.counter() - now;
            }
        }
        const u64 target = std::min(std::max(machine_cycles, rt_machine_at(host_clock.counter())), end);
        free_where[0].store(4, std::memory_order_relaxed);
        {
            const machine_guard guard(*this);
            while (ok && machine_cycles < target) {
                const u64 step = std::min(target - machine_cycles, std::max<u64>(next_event() - machine_cycles, 1));
                ok = advance_machine(step);
            }
            if (dec_local && arm_running) timeline_due = rt_counter_at(std::min(next_event(), end));
        }
        // The GPU's steps the timeline owes, the machine's lock let go; the audio's millisecond
        // where no idle thread took it within 2 ms.
        free_where[0].store(10, std::memory_order_relaxed);
        if (device_thread) {
            // The device thread's: woken where the timeline owes the GPU a step.
            if (gpu_tick_owed.load(std::memory_order_acquire) ||
                std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire) >= xenos_gpu.display_due)
                free_wake(DEVICE);
        } else if (ok) ok = gpu_steps();
        free_where[0].store(11, std::memory_order_relaxed);
        if (audio_queued.load(std::memory_order_acquire) && host_clock.counter() - audio_queued_at.load(std::memory_order_relaxed) > host_clock.counter_hz / 500) audio_work(AUDIO_BY_TIMELINE);
        free_where[0].store(5, std::memory_order_relaxed);
        free_collect();
        if (debug) free_debug(end);
    }
    tls_cpu = nullptr;
    if (real_time) frame_left.store(std::max(std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire), rt_machine_at(host_clock.counter())), std::memory_order_release);
    frame_running.store(false, std::memory_order_release);
    if (const u64 clock = rt_machine_at(host_clock.counter()); clock > machine_cycles)
        perf_late_cycles.store(clock - machine_cycles, std::memory_order_relaxed);
    else perf_late_cycles.store(0, std::memory_order_relaxed);
    if (stopped_thread()) free_stop();
    else if (pause_asked.load(std::memory_order_acquire)) begin_hold();
}

#include "run/workers.inc" // the host threads: what each one loops on, the jobs they share, how they are woken and stopped

#include "run/threads.inc" // the guest's threads free running: a turn, a core's two threads on one host thread, parks

#include "run/devices.inc" // the device timeline: the devices brought up to the time, the display's events, the GPU's steps, audio

#include "run/pictures.inc" // the game's pictures: flips and when they came; scan_out: a frame composed or drawn from RAM

#include "run/stalls.inc" // where each thread is: XBOX360_FREE_DEBUG, a machine that stands still, a stall's report

#include "run/stop.inc" // free running stopped and its report; the report of a machine that stopped
} // namespace XBOX360
