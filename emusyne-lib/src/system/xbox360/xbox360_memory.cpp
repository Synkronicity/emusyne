// The guest's loads, stores and fetches once translated: RAM, the pages the GPU's writes are still to come to, the devices' windows.
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "helpers/emu_rdtsc.h"
#include "helpers/ram_write_log.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xbox360_bus.h"
#include "xbox360_internal.h"

namespace XBOX360 {
// For XBOX360_KEPT_LOG: the newest resolve kept over each page, its range and frame.
struct kept_origin { u32 begin{}, end{}; u64 frame{}; };

static std::vector<kept_origin> &kept_origins() {
    static std::vector<kept_origin> v(test_env("XBOX360_KEPT_LOG") ? static_cast<size_t>(RAM_SIZE >> 12) : 0);
    return v;
}

void core::mark_kept(u32 begin, u32 end, bool on, u64 serial, std::vector<u32> *taken) {
    if (auto &origins = kept_origins(); on && !origins.empty())
        for (u32 page = begin >> 12; page < origins.size() && u64{page} << 12 < end; ++page) origins[page] = {begin, end, frames};
    if (end <= begin || begin >= RAM_SIZE) return;
    const std::lock_guard held_pages(kept_lock);
    (on ? keeps : leaves).add({begin, end, frames, serial, false});
    const u32 first = begin >> 12, last = static_cast<u32>(std::min<u64>(u64{end} - 1, RAM_SIZE - 1) >> 12);
    u32 run = ~0u;
    bool marked = false;
    // The pages newly marked revoked from every CPU mapping, a run at a time (bits first: a fault
    // after the revoke sees them).
    const auto revoke_run = [&](u32 to) {
        if (run == ~0u) return;
        if (ram_in_layer) PPC::host_mmu::revoke_physical_range(run << 12, to << 12);
        run = ~0u;
    };
    for (u32 page = first; page <= last; ++page) {
        const u64 bit = u64{1} << (page & 63);
        if (taken_bits[page >> 6] & bit) {
            taken_bits[page >> 6] &= ~bit;
            if (on && taken) taken->push_back(page);
        }
        if (on) {
            if (serial) kept_serials[page].store(serial, std::memory_order_relaxed);
            // (Most resolves go where the last went: their pages marked already, nothing written.)
            if (!(kept_bits[page >> 6].load(std::memory_order_relaxed) & bit) &&
                !(kept_bits[page >> 6].fetch_or(bit, std::memory_order_acq_rel) & bit)) {
                kept_count.fetch_add(1, std::memory_order_acq_rel);
                marked = true;
                if (run == ~0u) run = page;
            } else {
                revoke_run(page);
            }
        } else if (kept_bits[page >> 6].fetch_and(~bit, std::memory_order_acq_rel) & bit) {
            kept_count.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
    revoke_run(last + 1);
    if (marked) xlat_epoch.fetch_add(1, std::memory_order_acq_rel); // the interpreter's cached pointers dropped
}

// What reaches a kept page now (bytes_at): 0 a CPU's read, 1 its write, 2 a device.
static thread_local int kept_direction = 2;

bool core::take_back(u32 begin, u32 end) {
    // XBOX360_TAKE_WAIT=0: only a submission in flight waited for (as to 2026-12-16); anything else, the whole copies released.
    static const bool patient = !test_env("XBOX360_TAKE_WAIT") || test_env("XBOX360_TAKE_WAIT")[0] != '0';
    using port = XENOS::renderer_port;
    // Made again after its thread gave its turn away (pass_turn): one wait still, from its beginning.
    const u32 waiter = kept_direction != 2 && tls_cpu && tls_cpu->regs.pir < THREADS ? tls_cpu->regs.pir : THREADS;
    const bool again = waiter < THREADS && take_since[waiter] && take_of[waiter] == begin && host_clock.counter() - take_since[waiter] < host_clock.counter_hz / 10;
    const u64 began = again ? take_since[waiter] : host_clock.counter();
    if (waiter < THREADS) take_since[waiter] = 0;
    bool handed = false, asked = false;
    // XBOX360_TAKE_LOG=from,to: each that waited in those frames: who, its pages, how long, and what for.
    static const std::array<u64, 2> log_frames = [] {
        const char *e = test_env("XBOX360_TAKE_LOG");
        char *end{};
        const u64 from = e ? std::strtoull(e, &end, 0) : ~0ull;
        return std::array<u64, 2>{from, e && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : from};
    }();
    struct take_note {
        core &m;
        u32 begin, end;
        u64 began;
        const bool &handed, &asked;
        u32 flights{}, rounds{};
        ~take_note() {
            if (!rounds || m.frames < log_frames[0] || m.frames > log_frames[1]) return;
            const PPC::core *c = tls_cpu;
            std::fprintf(stderr, "[take] frame %llu thread %d %08x-%08x %s: %.2f ms, %u rounds (%u in flight)%s%s\n", static_cast<unsigned long long>(m.frames),
                         c && c->regs.pir < THREADS ? static_cast<int>(c->regs.pir) : -1, begin, end, kept_direction == 0 ? "read" : kept_direction == 1 ? "write" : "device",
                         1e3 * static_cast<double>(m.host_clock.counter() - began) / static_cast<double>(m.host_clock.counter_hz), rounds, flights, handed ? ", handed over" : "", asked ? ", conversion asked" : "");
        }
    } note{*this, begin, end, began, handed, asked};
    // (A quarter of a millisecond at a time, 50 ms in all, interrupts looked for between.)
    for (;;) {
        u64 wait_for = 0;
        if (take_back_now(begin, end, wait_for)) return true;
        const auto &r = xenos_gpu.cp.renderer;
        const bool coming = wait_for == port::TAKE_UNRECORDED || wait_for == port::TAKE_PUT_OFF;
        if (!wait_for || !r.wait_finished || (coming && !patient)) {
            take_refusals[end - begin > 256u << 12 ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (host_clock.counter_hz && host_clock.counter() - began > host_clock.counter_hz / 20) {
            take_refusals[coming ? wait_for == port::TAKE_PUT_OFF ? 3 : 2 : 4].fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Its newest resolve in the batch the command processor is still recording: handed over. Its conversion put off: asked
        // for, with a batch. Each once, then the render worker's turn. (Rise of the Tomb Raider's lighting passes export a few KB
        // over memory old pictures had covered; released whole, the pictures' joined copies took 37 MB and ~15 ms a time.)
        if (bool &once = wait_for == port::TAKE_PUT_OFF ? asked : handed; coming && !once) {
            if (threaded)
                while (!gpu_mutex.try_lock()) {
                    give_way();
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                }
            else gpu_mutex.lock();
            const std::unique_lock held(gpu_mutex, std::adopt_lock);
            once = true;
            ++note.rounds;
            xenos_gpu.cp.hand_kept(begin, end, wait_for == port::TAKE_PUT_OFF);
            continue;
        }
        ++note.rounds, note.flights += !coming;
        give_way();
        if (!coming) pass_turn(begin, wait_for, began);
        if (coming) std::this_thread::sleep_for(std::chrono::microseconds(50));
        else r.wait_finished(r.context, wait_for, 250);
    }
}

void core::note_register_wait(u32 offset, bool write, u64 ticks) {
    const PPC::core *c = tls_cpu;
    if (!c || c->regs.pir >= THREADS || !host_clock.counter_hz) return;
    const std::lock_guard held(register_waits_lock);
    register_wait &w = register_waits[offset | write][c->regs.pir];
    ++w.count, w.ticks += ticks, w.worst = std::max(w.worst, ticks), w.over_1ms += ticks > host_clock.counter_hz / 1000;
}

void core::give_way() {
    static const bool off = test_env("XBOX360_GIVE_WAY") && test_env("XBOX360_GIVE_WAY")[0] == '0';
    PPC::core *const c = tls_cpu;
    // A CPU's own access to RAM only: one that reached a device is part done (a disc's transfer, started by the store).
    if (off || kept_direction == 2 || !c || !c->abandonable || !c->mem.external_check || !(c->regs.msr & PPC::MSR_EE) || !free_running.load(std::memory_order_acquire)) return;
    if (dec_local) c->check_live_dec();
    if (iic.deliverable(c->regs.pir) == IIC::VECTOR_NONE && !std::atomic_ref<bool>(c->dec_pending).load(std::memory_order_acquire)) return;
    // The interrupt's return address is the instruction itself.
    const u64 next = c->regs.pc, taken = c->interrupts_taken;
    c->regs.pc = c->cia;
    c->mem.external_check(c->mem.ctx, *c);
    if (c->interrupts_taken == taken) {
        c->regs.pc = next;
        return;
    }
    gave_way.fetch_add(1, std::memory_order_relaxed);
    throw PPC::interrupt_taken{};
}

// The core's turn to its other thread, where that has work: this one parks for a moment (as native_call::yield_now's does), its
// access abandoned, and makes it again after. Waiting here, it would hold the one host thread the two share: Far Cry 3 has three
// threads, one a core, read the same small resolve each picture and wait 10 to 14 ms for it, and nothing else of the game ran.
// It is passed by till that batch is done (free_turn). Not with interrupts off: what it holds then, the other may spin for.
// XBOX360_TAKE_PARK_US: how often the batch is asked for (250; 0: no parks).
void core::pass_turn(u32 begin, u64 submission, u64 began) {
    static const u64 us = test_env("XBOX360_TAKE_PARK_US") ? std::strtoull(test_env("XBOX360_TAKE_PARK_US"), nullptr, 0) : 250;
    PPC::core *const c = tls_cpu;
    if (!us || !core_mode || kept_direction == 2 || !c || !c->abandonable || !(c->regs.msr & PPC::MSR_EE) || !free_running.load(std::memory_order_acquire)) return;
    const u32 t = c->regs.pir;
    if (t >= THREADS || !shares_core(t) || tls_core != static_cast<int>(worker_of(t)) || park_until[t]) return;
    if (!core_runnable[t ^ 1] && !free_bells[t ^ 1].rung.load(std::memory_order_seq_cst)) return;
    const u64 now = host_clock.counter();
    park_began[t] = now;
    take_look = host_clock.counter_hz * us / 1'000'000;
    park_until[t] = now + take_look;
    take_since[t] = began, take_of[t] = begin, take_wait[t] = submission;
    yield_parked.fetch_or(1u << t, std::memory_order_seq_cst);
    ci.leave_soon();
    c->regs.pc = c->cia;
    turns_passed.fetch_add(1, std::memory_order_relaxed);
    throw PPC::interrupt_taken{};
}

void core::page_story(u32 physical, char *out, size_t size) {
    if (!size) return;
    out[0] = 0;
    if (physical >= RAM_SIZE) return;
    size_t at = 0;
    const auto say = [&](const char *format, auto... values) {
        if (at < size) at += static_cast<size_t>(std::max(0, std::snprintf(out + at, size - at, format, values...)));
    };
    const u32 page = physical & ~0xfffu;
    say("page %08x at frame %llu: %s", page, static_cast<unsigned long long>(frames), kept_page(page) ? "kept on the GPU" : "RAM's own");
    {
        const std::lock_guard held(kept_lock);
        const auto latest = [&](const kept_events &of, const char *none, const char *what) {
            for (u64 n = 0; n < std::min<u64>(of.made, of.ring.size()); ++n) {
                const kept_event &e = of.ring[(of.made - 1 - n) % of.ring.size()];
                if (e.begin >= page + 4096 || e.end <= page) continue;
                say("; %s %08x-%08x in frame %llu (resolve %llu)", what ? what : e.taken ? "last taken back" : "last released", e.begin, e.end,
                    static_cast<unsigned long long>(e.frame), static_cast<unsigned long long>(e.serial));
                return;
            }
            say("; %s of the last %llu", none, static_cast<unsigned long long>(std::min<u64>(of.made, of.ring.size())));
        };
        latest(keeps, "no resolve kept over it", "last resolve kept over it");
        latest(leaves, "in no range released or taken back", nullptr);
    }
    char audit[256]{};
    if (ram_in_layer) PPC::host_mmu::write_log_audit(page, audit, sizeof audit);
    if (jsm::g_ram_write_log.active()) {
        const auto h = jsm::g_ram_write_log.history(ram + page);
        say("; %s; writes: mark %llu, noted %llu, folded %llu (session %u of %u), armed %llu, stored %llu", audit, static_cast<unsigned long long>(h.mark),
            static_cast<unsigned long long>(h.noted), static_cast<unsigned long long>(h.folded), h.fold_session, h.session,
            static_cast<unsigned long long>(h.armed), static_cast<unsigned long long>(h.stored));
    }
}

bool core::take_back_now(u32 begin, u32 end, u64 &wait_for) {
    constexpr u32 MOST = 256; // pages at a time: a wider range is a surface's, better released whole
    static const bool off = test_env("XBOX360_TAKE_BACK") && test_env("XBOX360_TAKE_BACK")[0] == '0';
    const auto &r = xenos_gpu.cp.renderer;
    if (off || !r.take_back || end <= begin || begin >= RAM_SIZE) return false;
    const u32 first = begin >> 12, last = static_cast<u32>(std::min<u64>(u64{end} - 1, RAM_SIZE - 1) >> 12);
    if (last - first >= MOST) return false;
    std::array<u32, MOST> pages;
    std::array<u64, MOST> serials;
    std::array<bool, MOST> done{};
    const std::lock_guard held(kept_lock);
    u32 n = 0;
    for (u32 page = first; page <= last; ++page)
        if ((kept_bits[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1)
            pages[n] = page << 12, serials[n++] = kept_serials[page].load(std::memory_order_relaxed);
    if (!n) return true;
    r.take_back(r.context, ram, pages.data(), serials.data(), n, done.data(), &wait_for);
    u32 got = 0;
    for (u32 i = 0; i < n; ++i)
        if (done[i]) {
            const u32 page = pages[i] >> 12;
            const u64 bit = u64{1} << (page & 63);
            taken_bits[page >> 6] |= bit;
            // Its bytes are in RAM: seen so by whoever sees it trapped no more.
            kept_bits[page >> 6].fetch_and(~bit, std::memory_order_acq_rel);
            kept_count.fetch_sub(1, std::memory_order_acq_rel);
            ++got;
        }
    pages_taken_back.fetch_add(got, std::memory_order_relaxed);
    if (got) leaves.add({begin, end, frames, serials[0], true});
    if (got < n) takes_refused.fetch_add(1, std::memory_order_relaxed);
    return got == n;
}

// The calling thread's access at page `first` is served: where it ran on from the pages an earlier one of its took, more
// pages after it, twice as many each time (to 1 MB), so a CPU that goes through a whole surface stops a few times, not
// once a page; one that touches a page here and there takes that page alone. Each thread follows four such runs (a copy
// reads one and writes another). Only pages the GPU has finished; none waited for. XBOX360_TAKE_RUN=0: none.
void core::take_ahead(u32 first) {
    static const bool off = test_env("XBOX360_TAKE_RUN") && test_env("XBOX360_TAKE_RUN")[0] == '0';
    if (off) return;
    struct run {
        u32 next{~0u}, pages{};
        u64 used{};
    };
    static thread_local std::array<run, 4> runs;
    static thread_local u64 clock = 0;
    run *r = nullptr;
    for (auto &k : runs)
        if (k.next == first) r = &k;
    if (r) {
        r->pages = std::min(r->pages * 2, 256u);
        const u64 before = pages_taken_back.load(std::memory_order_relaxed);
        u64 wait_for = 0;
        take_back_now((first + 1) << 12, static_cast<u32>(std::min<u64>(u64{first + r->pages} << 12, RAM_SIZE)), wait_for);
        takes_run_on.fetch_add(1, std::memory_order_relaxed);
        pages_ahead.fetch_add(pages_taken_back.load(std::memory_order_relaxed) - before, std::memory_order_relaxed);
    } else {
        r = &*std::min_element(runs.begin(), runs.end(), [](const run &a, const run &b) { return a.used < b.used; });
        r->pages = 1;
    }
    r->used = ++clock;
    // Where it will stop next, if it runs on: the first page still kept.
    r->next = first + 1;
    while (r->next < first + 256 && r->next < RAM_SIZE >> 12 && !kept_page(r->next << 12)) ++r->next;
}

void core::settle_kept_now(u32 physical, u32 bytes) {
    kept_traps.fetch_add(1, std::memory_order_relaxed);
    if (const u64 f = frames; traps_frame.exchange(f, std::memory_order_relaxed) != f) traps_now.store(0, std::memory_order_relaxed);
    if (const u32 n = traps_now.fetch_add(1, std::memory_order_relaxed) + 1; n > traps_most.load(std::memory_order_relaxed))
        traps_most.store(n, std::memory_order_relaxed), traps_most_frame.store(frames, std::memory_order_relaxed);
    // Each stretch the thread stands here with no interrupt taken, one ended by an interrupt (give_way's throw) too.
    struct pause_note {
        core &m;
        u64 from;
        ~pause_note() {
            if (const PPC::core *c = tls_cpu; c && c->regs.pir < THREADS && m.host_clock.counter_hz)
                m.pause_from[c->regs.pir] = 0, m.pauses[c->regs.pir].note(m.mc_per_tick.floor(m.host_clock.counter() - from), m.frames);
        }
    } pause{*this, host_clock.counter()};
    if (const PPC::core *c = tls_cpu; c && c->regs.pir < THREADS) pause_from[c->regs.pir] = pause.from;
    // XBOX360_KEPT_LOG=from_frame (a debugging aid): each CPU or device access that reaches a resolve kept on the
    // GPU, from that frame on: what reads the GPU's output, and from where (the first 4000).
    static const u64 kept_log_from = test_env("XBOX360_KEPT_LOG") ? std::strtoull(test_env("XBOX360_KEPT_LOG"), nullptr, 0) : 0;
    static std::atomic<u32> kept_logged{0};
    // (Said as it is served or given up to an interrupt: how long it stood there.)
    struct access_note {
        core &m;
        u32 physical, bytes;
        u64 from;
        bool on;
        ~access_note() {
            if (!on) return;
            const PPC::core &c = m.cpu();
            const bool cpu_own = kept_direction != 2;
            const auto &origins = kept_origins();
            const kept_origin o = (physical >> 12) < origins.size() ? origins[physical >> 12] : kept_origin{};
            std::fprintf(stderr, "[kept access] frame %llu thread %u pc %08llx lr %08llx: %s %u bytes at %08x, %.2f ms; a resolve to %08x-%08x at frame %llu\n", static_cast<unsigned long long>(m.frames),
                         static_cast<unsigned>(&c - m.threads.data()), static_cast<unsigned long long>(c.cia), static_cast<unsigned long long>(c.regs.lr),
                         !cpu_own ? "device" : kept_direction ? "write" : "read", bytes, physical,
                         1e3 * static_cast<double>(m.host_clock.counter() - from) / static_cast<double>(std::max<u64>(m.host_clock.counter_hz, 1)), o.begin, o.end,
                         static_cast<unsigned long long>(o.frame));
        }
    } said{*this, physical, bytes, host_clock.counter(),
           kept_log_from && frames >= kept_log_from && kept_logged.fetch_add(1, std::memory_order_relaxed) < 4000};
    const u32 begin = physical & ~0xfffu;
    const u32 end = static_cast<u32>(std::min<u64>((u64{physical} + bytes + 0xfff) & ~u64{0xfff}, RAM_SIZE));
    char why[240];
    bool ok;
    // Where the time goes: its pages waited for, the GPU's lock, the release under it.
    struct stage_note {
        std::array<std::atomic<u64>, 3> &ticks;
        u64 from;
        u32 stage;
        void next() {
            const u64 now = machine_lock::ticks();
            ticks[stage].fetch_add(now - from, std::memory_order_relaxed);
            from = now, ++stage;
        }
        ~stage_note() { if (stage < 3) next(); }
    } stages{pause_stages, machine_lock::ticks(), 0};
    if (take_back(begin, end)) ok = true, take_ahead((end - 1) >> 12);
    else {
        // (Another thread may hold the GPU's lock long: interrupts taken meanwhile.)
        stages.next();
        if (threaded)
            for (u32 n = 0; n < 2000 && !gpu_mutex.try_lock(); ++n) {
                give_way();
                std::this_thread::sleep_for(std::chrono::microseconds(50));
                if (n == 1999) gpu_mutex.lock();
            }
        else gpu_mutex.lock();
        const std::unique_lock held(gpu_mutex, std::adopt_lock);
        stages.next();
        ok = xenos_gpu.cp.release_kept(begin, end, why, sizeof why);
    }
    if (!ok) {
        const machine_guard guard(*this);
        cpu().stop("%s", why);
    }
}

// The bytes of a plain-memory region, or nullptr for registers and unmapped space.
u8 *core::bytes_at(const translation &t, u32 size, bool writing) {
    if (t.what == translation::kind::ram) {
        if (!ram || t.physical + size > RAM_SIZE) return nullptr;
        const struct direction {
            direction(bool w) { kept_direction = w; }
            ~direction() { kept_direction = 2; } // (left by give_way's throw too)
        } held(writing);
        settle_kept(static_cast<u32>(t.physical), size); // a resolve kept on the GPU there: into RAM first
        return ram + t.physical;
    }
    if (t.what != translation::kind::other) return nullptr;
    const u64 physical = t.physical;
    if (physical >= SRAM_BASE && physical + size <= SRAM_BASE + SRAM_SIZE) return sram.data() + (physical - SRAM_BASE);
    if (!writing && physical >= ROM_BASE && physical + size <= ROM_BASE + rom.size()) {
        const u32 at = static_cast<u32>(physical - ROM_BASE);
        for (const span_t &k : rom_known)
            if (at >= k.begin && at + size <= k.end) return rom.data() + at;
    }
    // The flash window reads the logical bytes; writes go through the controller's registers.
    if (u32 io{}; !writing && io_window(physical, size, io) && io >= NAND_IO && io + size <= NAND_IO + nand.size())
        return nand.data() + (io - NAND_IO);
    return nullptr;
}

// The audio engines read their descriptors from RAM (little-endian words), and hand on the frames
// they play (audio_frame).
AUDIO::memory core::audio_memory() {
    return {this,
            [](void *ctx, u32 physical, u32 &value) {
                auto *m = static_cast<core *>(ctx);
                if (!m->ram || static_cast<u64>(physical) + 4 > RAM_SIZE) return false;
                std::memcpy(&value, m->ram + physical, 4); // the host is little-endian, as the word is
                return true;
            },
            [](void *ctx, u32 engine, u32 value) { static_cast<core *>(ctx)->audio_frame(engine, value); }};
}

void core::audio_publish() {
    for (u32 e = 0; e < 2; ++e) std::atomic_ref<u64>(audio_pub[e]).store(swap_lanes(audio.position(e), 4), std::memory_order_release);
}

void core::audio_note(char kind, u32 offset, u32 value, bool raised) {
    if (audio_events.empty() || audio_events_frozen) return;
    if (!audio.engines[0].waiting) {
        audio_wait_since = 0;
    } else if (!audio_wait_since) {
        audio_wait_since = machine_cycles;
    } else if (machine_cycles - audio_wait_since > 320'000'000) {
        audio_events_frozen = true;
        std::fprintf(stderr, "[xbox360] audio engine 0 waiting 100 ms since %llu: its event log stops\n",
                     static_cast<unsigned long long>(audio_wait_since));
        return;
    }
    audio_event &e = audio_events[audio_event_count++ % audio_events.size()];
    e.at = machine_cycles;
    for (u32 i = 0; i < 2; ++i) e.control[i] = audio.engines[i].control, e.position[i] = audio.position(i);
    e.value = value;
    e.pending = IIC::pending(iic.blocks[4]);
    e.priority = static_cast<u8>(IIC::priority(iic.blocks[4]));
    e.kind = static_cast<u8>(kind);
    e.offset = static_cast<u8>(offset);
    e.thread = tls_cpu ? static_cast<u8>(tls_cpu->regs.pir) : 9;
    e.line = static_cast<u8>((audio_irq ? 1 : 0) | (raised ? 2 : 0));
}

// An access to a modelled device behind a BAR: true when one took it, false with the machine stopped
// where the device refused it, false and running where no modelled device is there.
bool core::bar_access(u32 io, u32 size, bool writing, u64 &value) {
    u32 bar{}, offset{};
    const PCI::function *f = pci.nearest_bar(io, bar, offset);
    if (f && f->bus == 1 && f->fn == 0 && (f->device == 1 || f->device == 2) && bar <= 1)
        return sata_access(f->device == 1 ? sata_dvd : sata_hdd, bar, offset, io, size, writing, value);
    if (f && f->bus == 1 && f->fn == 1 && (f->device == 4 || f->device == 5) && bar == 0)
        return ehci_access(f->device - 4, offset, io, size, writing, value);
    if (f && f->bus == 1 && f->fn == 0 && (f->device == 4 || f->device == 5) && bar == 0)
        return ohci_access(f->device - 4, offset, io, size, writing, value);
    if (f && f->bus == 1 && f->device == 7 && f->fn == 0 && bar == 0) return ethernet_access(offset, io, size, writing, value);
    if (!f || bar != 0) return false;
    enum { pci_bridge_bar, bridge, gpu, flash_bar, audio_bar, smc_bar, xma_bar } device;
    if (f->bus == 0 && f->device == 0 && f->fn == 0) device = pci_bridge_bar;
    else if (f->bus == 0 && f->device == 1 && f->fn == 0) device = bridge;
    else if (f->bus == 0 && f->device == 2 && f->fn == 0) device = gpu;
    else if (f->bus == 1 && f->device == 8 && f->fn == 0) device = flash_bar;
    else if (f->bus == 1 && f->device == 9 && f->fn == 0) device = audio_bar;
    else if (f->bus == 1 && f->device == 10 && f->fn == 0) device = smc_bar;
    else if (f->bus == 1 && f->device == 0 && f->fn == 0) device = xma_bar;
    else return false;
    if (f->bus == 1) report_unmodelled("xbox360 PCI", "bus 1 reached without the host bridge's address windows");
    char why[200];
    if (size != 4) {
        cpu().stop("a %u-byte %s at I/O %08x: PCI %s BAR0 +0x%x takes 32-bit accesses only here", size,
                 writing ? "write" : "read", io, f->name, offset);
        return false;
    }
    bool ok;
    // The audio controller's: its own lock too (its reads take only that: load_translated), and its
    // BAR0 noted for them.
    std::optional<audio_guard> audio_held;
    if (device == audio_bar) {
        if (bar == 0) audio_io.store(io - offset, std::memory_order_release);
        audio_held.emplace(*this);
    }
    std::optional<xma_guard> xma_held;
    if (device == xma_bar) {
        xma_io.store(io - offset, std::memory_order_release);
        xma_held.emplace(*this);
    }
    std::optional<gpu_guard> gpu_held;
    if (device == gpu) {
        if (bar == 0) {
            gpu_io_end.store(pci.base_above(io - offset), std::memory_order_relaxed);
            gpu_io.store(io - offset, std::memory_order_release);
        }
        gpu_held.emplace(*this);
    }
    if (device == flash_bar) {
        sfcx.flash = &nand_physical;
        sfcx.window = &nand;
        sfcx.ram = ram;
        sfcx.ram_size = ram ? RAM_SIZE : 0;
        sfcx.settle_context = this;
        sfcx.settle_ram = [](void *m, u32 physical, u32 bytes) { static_cast<core *>(m)->settle_kept(physical, bytes); };
    }
    if (device == xma_bar) {
        ok = xma_access(offset, writing, value, why, sizeof why);
        if (!ok) cpu().stop("%s at I/O %08x: %s", writing ? "write" : "read", io, why);
        return ok;
    }
    if (writing) {
        const u32 reg = static_cast<u32>(swap_lanes(value, 4));
        ok = device == pci_bridge_bar ? pci_bridge.write(offset, reg, why, sizeof why)
             : device == bridge ? xenos_bridge.write(offset, reg, why, sizeof why)
             : device == gpu  ? xenos_gpu.write(offset, reg, why, sizeof why)
             : device == flash_bar ? sfcx.write(offset, reg, why, sizeof why)
             : device == audio_bar ? audio.write(offset, reg, machine_cycles, audio_memory(), why, sizeof why)
                              : smc.write(offset, reg, why, sizeof why);
        // Its clock armed again with a millisecond owed (smc.clock_tick): the next at once.
        if (smc.clock_raise) {
            smc.clock_raise = false;
            pci_interrupt(0);
        }
        // A reply the SMC queued while its SMI interrupt is enabled: routing slot 3.
        if (smc.smi_raise) {
            smc.smi_raise = false;
            pci_interrupt(3);
        }
        if (device == audio_bar) audio_note('w', offset, reg, audio_interrupt());
        // A flash command's completion with its interrupt enabled: routing slot 13.
        if (sfcx.irq_raise) {
            sfcx.irq_raise = false;
            pci_interrupt(13);
        }
    } else {
        u32 reg{};
        ok = device == pci_bridge_bar ? pci_bridge.read(offset, reg, why, sizeof why)
             : device == bridge ? xenos_bridge.read(offset, reg, why, sizeof why)
             : device == gpu  ? xenos_gpu.read(offset, reg, machine_cycles, why, sizeof why)
             : device == flash_bar ? sfcx.read(offset, reg, why, sizeof why)
             : device == audio_bar ? audio.read(offset, reg, machine_cycles, audio_memory(), why, sizeof why)
                              : smc.read(offset, reg, why, sizeof why);
        if (ok) value = swap_lanes(reg, 4);
        if (device == audio_bar) {
            const bool raised = audio_interrupt();
            if ((offset & 0xc) != 0x4) audio_note('r', offset, reg, raised);
        }
    }
    if (device == audio_bar) audio_publish();
    if (!ok) cpu().stop("%s at I/O %08x: %s", writing ? "write" : "read", io, why);
    return ok;
}

// The interrupt controller: true when it took the access; false and stopped where it refused one;
// false and running outside its range. An IPI may wake a suspended thread: by Cell's rules only if
// its core's TSCR[WEXT] is set, which power-on clears; but the 4532 hypervisor (HV+0x1EC4) starts
// cores 1 and 2 with an IPI alone, so a thread that has never run is woken by one too (inferred).
bool core::iic_access(u64 physical, u32 size, bool writing, u64 &value) {
    if (physical < IIC::BASE || physical >= IIC::BASE + IIC::END) return false;
    const u32 offset = static_cast<u32>(physical - IIC::BASE);
    const char *why = "";
    u32 targets = 0;
    const bool ok = writing ? iic.write(offset, size, value, targets, why) : iic.read(offset, size, value, why);
    if (!ok) {
        cpu().stop("%s of %u bytes at interrupt controller +0x%x (thread %u's block): %s", writing ? "write" : "read", size,
                   offset, offset / IIC::BLOCK, why);
        return false;
    }
    // An end of interrupt: its handler's work is done, which a parked thread may be waiting on.
    if (writing && offset < IIC::BLOCK * THREADS && (offset % IIC::BLOCK == 0x60 || offset % IIC::BLOCK == 0x68)) {
        park_event_sources[1].fetch_add(1, std::memory_order_relaxed);
        note_event();
    }
    interrupt_wakes(targets);
    return true;
}

// An access translation refused: a storage interrupt (Book III 5.5.3-5.5.6), raised in the middle
// of the instruction; any other refusal stops the machine. SRR0 is the instruction's address (for a
// fetch, the address fetched).
void core::fault(const translation &t, u64 ea, u32 size, const char *what) {
    PPC::core &c = cpu();
    if (t.fault_at_set) ea = t.fault_at; // a page-crossing access's second page
    const bool fetch = what[0] == 'f', store = what[0] == 'w';
    if (mmu_trace)
        std::fprintf(stderr, "[xbox360 mmu] thread %u: %s of %u bytes at %016llx (pc %016llx): %s\n", c.regs.pir, what,
                     size, static_cast<unsigned long long>(ea), static_cast<unsigned long long>(c.cia), t.why);
    switch (t.fault) {
        case translation::cause::segment:
            if (fetch) c.raise(PPC::VEC_ISEG, ea, 0);
            c.regs.dar = ea;
            c.raise(PPC::VEC_DSEG, c.cia, 0);
        case translation::cause::not_found:
            c.tlb_miss_hint(t.physical, ea, t.shift);
            if (fetch) c.raise(PPC::VEC_ISI, ea, PPC::SRR1_NOT_FOUND);
            c.regs.dar = ea;
            c.regs.dsisr = PPC::DSISR_NOT_FOUND | (store ? PPC::DSISR_STORE : 0);
            c.raise(PPC::VEC_DSI, c.cia, 0);
        case translation::cause::protection:
            if (fetch) c.raise(PPC::VEC_ISI, ea, PPC::SRR1_PROTECTION);
            c.regs.dar = ea;
            c.regs.dsisr = PPC::DSISR_PROTECTION | (store ? PPC::DSISR_STORE : 0);
            c.raise(PPC::VEC_DSI, c.cia, 0);
        case translation::cause::no_execute: c.raise(PPC::VEC_ISI, ea, PPC::SRR1_NO_EXECUTE);
        case translation::cause::none: break;
    }
    c.stop("%s of %u bytes at %016llx (VSID %llx): %s, not modelled", what, size, static_cast<unsigned long long>(ea),
           static_cast<unsigned long long>(t.physical), t.why);
}

// Native code's refused access (ci::machine::data_fault), the instruction at c.regs.pc: where its translation refuses
// it, the interrupt fault() would raise taken here with c.interrupt instead, so the CI goes on at the handler. fault()
// raises by a throw, and a throw unwinds through libunwind, whose lookup of each frame (dyld's) reads a register the VM
// traps: ~12 exits to the host a fault, ~460 faults a second in Mirror's Edge. No fault (RAM, a device, a page the GPU
// keeps): false, and the interpreter runs the instruction.
bool core::data_fault(PPC::core &c, u64 ea, bool store) {
    const translation t = translate(ea, store ? access::write : access::read);
    if (t.what != translation::kind::fault) return false;
    c.cia = c.regs.pc;
    // XBOX360_FAULT_COLLIDE_US=n (a debugging aid): two threads' storage interrupts taken at the site on one page within n us,
    // printed (the second thread's, with the first's): a collided page fault, which the interpreter's slower path seldom made.
    static const u64 collide_us = test_env("XBOX360_FAULT_COLLIDE_US") ? std::strtoull(test_env("XBOX360_FAULT_COLLIDE_US"), nullptr, 10) : 0;
    if (collide_us) {
        struct last { std::atomic<u64> page_and_thread{}, at{}, pc{}; };
        static last ring[256];
        const u64 page = (ea & 0xffffffffull) >> 12, now = host_clock.counter();
        last &l = ring[page & 255];
        const u64 was = l.page_and_thread.load(std::memory_order_relaxed), was_at = l.at.load(std::memory_order_relaxed);
        if ((was >> 8) == page && (was & 0xff) != c.regs.pir && now - was_at < collide_us * host_clock.counter_hz / 1'000'000) {
            static std::atomic<u64> n{};
            const u64 k = n.fetch_add(1, std::memory_order_relaxed);
            if (k < 200 || (k & (k - 1)) == 0)
                std::fprintf(stderr, "[xbox360 collide] %llu: page %05llx: thread %u at pc %08llx (ea %08llx, %s) %.1f us after thread %llu at pc %08llx; frame %llu\n",
                             static_cast<unsigned long long>(k + 1), static_cast<unsigned long long>(page), c.regs.pir,
                             static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(ea), store ? "write" : "read",
                             1e6 * static_cast<double>(now - was_at) / static_cast<double>(host_clock.counter_hz),
                             static_cast<unsigned long long>(was & 0xff), static_cast<unsigned long long>(l.pc.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(frames));
        }
        l.page_and_thread.store(page << 8 | c.regs.pir, std::memory_order_relaxed);
        l.at.store(now, std::memory_order_relaxed);
        l.pc.store(c.regs.pc, std::memory_order_relaxed);
    }
    if (mmu_trace)
        std::fprintf(stderr, "[xbox360 mmu] thread %u: %s at %016llx (pc %016llx, native code's): %s\n", c.regs.pir,
                     store ? "write" : "read", static_cast<unsigned long long>(ea), static_cast<unsigned long long>(c.cia), t.why);
    switch (t.fault) {
        case translation::cause::segment:
            c.regs.dar = ea;
            c.interrupt(PPC::VEC_DSEG, c.cia, 0);
            return true;
        case translation::cause::not_found:
            c.tlb_miss_hint(t.physical, ea, t.shift);
            c.regs.dar = ea;
            c.regs.dsisr = PPC::DSISR_NOT_FOUND | (store ? PPC::DSISR_STORE : 0);
            c.interrupt(PPC::VEC_DSI, c.cia, 0);
            return true;
        case translation::cause::protection:
            c.regs.dar = ea;
            c.regs.dsisr = PPC::DSISR_PROTECTION | (store ? PPC::DSISR_STORE : 0);
            c.interrupt(PPC::VEC_DSI, c.cia, 0);
            return true;
        default: return false; // no_execute (a fetch's) or none: the interpreter's, as before
    }
}

// A RAM page's translation goes in the cache (xbox360_bus.h).
void core::xlat_fill(u64 ea, access a, const translation &t) {
    if (!xlat_enabled || t.what != translation::kind::ram) return;
    if (a == access::write && !t.writable) return; // real mode's PP 11 store is reported each time
    const u64 page = t.physical & ~0xfffull;
    if (!ram || page + 0x1000 > RAM_SIZE) return;
    // A page kept on the GPU is not cached: each access goes through bytes_at. (The epoch is the one read before the translation:
    // a change by the core's other thread meanwhile, or mark_kept, which sets its bits first, leaves the entry stale from the start.)
    if (kept_page(static_cast<u32>(page))) return;
    xlat_entry &e = xlat[cpu().regs.pir][static_cast<u32>(a)][(ea >> 12) & (XLAT_ENTRIES - 1)];
    e.vpage = ea >> 12;
    e.msr = cpu().regs.msr & XLAT_MSR;
    e.epoch = t.epoch;
    e.host = ram + page;
}

u64 core::load(u64 ea, u32 size, access a) {
    u64 v{};
    translation t{};
    if (load_checked(ea, size, a, v, t)) return v;
    fault(t, ea, size, a == access::fetch ? "fetch" : "read");
    return 0;
}

// The load, all of it but raising the interrupt of a translation that faults: false then, with t.
// Nothing after the translation throws, so a cached interpreter can call this from a chain.
bool core::load_checked(u64 ea, u32 size, access a, u64 &out, translation &t) {
    if (const u8 *p = xlat_lookup(ea, size, a)) return out = load_be(p, size), true;
    if ((ea & 0xfff) + size > 0x1000) [[unlikely]] return load_split(ea, size, a, out, t);
    t = translate(ea, a);
    if (t.what == translation::kind::fault) return false;
    out = load_translated(ea, size, a, t);
    return true;
}

std::map<u64, u64> &io_hist();

// XBOX360_IO_HIST=1: the time a device access held the machine's lock (the counter's ticks), by
// physical address, marked with bit 61.
struct io_hist_timer {
    u64 key{}, t0{};
    io_hist_timer(u64 physical, bool write) {
        static const bool on = test_env("XBOX360_IO_HIST") != nullptr;
        if (!on) return;
        key = (physical & ~0xfull) | (write ? 1 : 0) | 1ull << 61;
        t0 = emu_rdtsc();
    }
    ~io_hist_timer() {
        if (!key) return;
        u64 t1;
        t1 = emu_rdtsc();
        static std::mutex m;
        const std::lock_guard held(m);
        io_hist()[key] += t1 - t0;
    }
};

// XBOX360_IO_HIST=1: the device accesses counted by physical address (16-byte granules), printed
// when free running stops.
void io_hist_note(u64 physical, bool write) {
    static const bool on = test_env("XBOX360_IO_HIST") != nullptr;
    if (!on) return;
    static std::mutex m;
    const std::lock_guard held(m);
    ++io_hist()[(physical & ~0xfull) | (write ? 1 : 0)];
}

// XBOX360_IO_HIST=1: for each device address (exact), the effective addresses and access sizes it
// was reached by, the threads, and whether data translation was on (MSR[DR]), printed beside the
// counts.
std::map<u64, std::map<std::string, u64>> &io_hist_eas() {
    static std::map<u64, std::map<std::string, u64>> h;
    return h;
}

void io_hist_where(u64 ea, u64 physical, u32 size, bool write, const PPC::core &c) {
    static const bool on = test_env("XBOX360_IO_HIST") != nullptr;
    if (!on) return;
    char text[96];
    std::snprintf(text, sizeof text, "%s%u ea %llx t%u dr%d", write ? "w" : "r", size, static_cast<unsigned long long>(ea), c.regs.pir,
                  (c.regs.msr & PPC::MSR_DR) ? 1 : 0);
    static std::mutex m;
    const std::lock_guard held(m);
    ++io_hist_eas()[physical][text];
}

std::map<u64, u64> &io_hist() {
    static std::map<u64, u64> h;
    return h;
}

u64 core::load_translated(u64 ea, u32 size, access a, const translation &t) {
    xlat_fill(ea, a, t);
    if (const u8 *p = bytes_at(t, size, false)) {
        if (size == 1 || size == 2 || size == 4 || size == 8) return load_be(p, size);
        u64 v = 0;
        for (u32 i = 0; i < size; ++i) v = (v << 8) | p[i];
        return v;
    }
    io_hist_note(t.physical, false);
    io_hist_where(ea, t.physical, size, false, cpu());
    // The interrupt controller's registers: its own lock, not the machine's (a read wakes nobody).
    if (t.physical >= IIC::BASE && t.physical < IIC::BASE + IIC::END && !iic_machine_locked)
        if (u64 v{}; iic_access(t.physical, size, false, v)) return v;
    // The audio controller's registers: its own lock (a read plays the engines up to now, and the
    // line follows), not the machine's.
    if (u32 io{}; size == 4 && !(t.physical & 3) && io_window(t.physical, 4, io)) {
        if (const u32 base = audio_io.load(std::memory_order_acquire); base && io - base < 0x20) {
            char why[8];
            u32 reg{};
            bool ok;
            {
                const audio_guard held(*this);
                ok = audio.read(io - base, reg, std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire), audio_memory(),
                                why, sizeof why);
                audio_publish();
                // The engines played on: a status they set raises the line now.
                const bool raised = audio_interrupt();
                if (ok && ((io - base) & 0xc) != 0x4) audio_note('r', io - base, reg, raised);
            }
            if (ok) return swap_lanes(reg, 4);
            // Refused: the locked path below stops the machine with its reason.
        }
        // The XMA decoder's: its own lock too.
        if (const u32 base = xma_io.load(std::memory_order_acquire); base && io - base < XMA_REGISTERS) {
            char why[200];
            u64 v{};
            const xma_guard held(*this);
            if (xma_access(io - base, false, v, why, sizeof why)) return v;
        }
        // The GPU's registers: its own lock, not the machine's. The CP's interrupt status and scratch
        // registers without it (XENOS::core::lock_free), and the display block under its own lock
        // only (GPU::core::display_hold): the kernel's graphics interrupt handler reaches them while
        // the device thread holds the GPU's lock through a wait for the renderer.
        if (const u32 base = gpu_io.load(std::memory_order_acquire); base && io >= base && io < gpu_io_end.load(std::memory_order_relaxed)) {
            if (u32 number{}; xenos_gpu.cp.lock_free((io - base) / 4, false, number)) return swap_lanes(std::byteswap(number), 4);
            char why[200];
            u32 reg{};
            bool ok;
            {
                std::optional<gpu_guard> held;
                const u64 asked = machine_lock::ticks();
                if (!GPU::core::is_display(io - base)) held.emplace(*this), note_register_wait(io - base, false, machine_lock::ticks() - asked);
                ok = xenos_gpu.read(io - base, reg, std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire), why, sizeof why);
            }
            if (ok) return swap_lanes(reg, 4);
        }
    }
    const machine_guard guard(*this);
    io_hist_note(t.physical | 1ull << 60, false); // XBOX360_IO_HIST: those taking the machine's lock, marked
    const io_hist_timer timed(t.physical, false);
    const u64 physical = t.physical;
    // The stand-in ROM's other bytes read as 0, reported with the first reader: the 17559
    // hypervisor reads all of it 64 bytes at a time into a SHA-1 (HV 0x22BD0, from 0x22CAC), which
    // no stand-in can match; CB and CD read only its keys.
    if (physical >= ROM_BASE && physical + size <= ROM_BASE + ROM_WINDOW && !rom.empty() && rom_image.empty()) {
        static bool told = false;
        if (!told) {
            told = true;
            std::fprintf(stderr, "[xbox360] stand-in boot ROM: bytes it does not know first read at +0x%llx by pc %016llx (lr %016llx)\n",
                         static_cast<unsigned long long>(physical - ROM_BASE), static_cast<unsigned long long>(cpu().cia),
                         static_cast<unsigned long long>(cpu().regs.lr));
        }
        report_unmodelled("xbox360 stand-in boot ROM", "bytes it does not know read: 0 (no 1bl.bin; the real ROM's are not given)");
        u64 v = 0;
        for (u64 i = physical - ROM_BASE; i < physical - ROM_BASE + size; ++i) v = v << 8 | (i < rom.size() ? rom[i] : 0);
        return v;
    }
    if (physical >= ROM_BASE && physical < ROM_BASE + ROM_WINDOW) {
        cpu().stop("read of %u bytes at %016llx: boot ROM +0x%llx, %s", size, static_cast<unsigned long long>(ea),
                 static_cast<unsigned long long>(physical - ROM_BASE),
                 rom.empty()          ? "with neither a boot ROM image (1bl.bin) nor its public key (pubkey_1bl.bin) "
                                        "given: CD reads the ROM's RSA public key there"
                 : rom_image.empty() ? "not among the stand-in boot ROM's known bytes (its keys and their offset)"
                                     : "past the end of the boot ROM image (1bl.bin)");
        return 0;
    }
    // Fuse lines read as whole doublewords.
    if (physical >= FUSE_BASE && physical < FUSE_BASE + FUSE_LINES * 0x200 && size == 8 &&
        ((physical - FUSE_BASE) & 0x1ff) == 0)
        return fuses[(physical - FUSE_BASE) / 0x200];
    if (u64 v{}; iic_access(physical, size, false, v)) return v;
    if (cpu().stopped) return 0;
    if (u64 v{}; fuse_access(physical, size, false, v)) return v;
    if (u64 v{}; physical >= SOC::BASE && physical < SOC::END && soc.read(physical, size, v)) return v;
    if (u32 io{}; io_window(physical, size, io)) {
        u64 v{};
        io_read(io, size, v);
        return v;
    }
    cpu().stop("read of %u bytes at %016llx (physical %011llx): unmodelled", size, static_cast<unsigned long long>(ea),
             static_cast<unsigned long long>(physical));
    return 0;
}

u64 core::read(u64 ea, u32 size) {
    return load(ea, size, access::read);
}

void core::write(u64 ea, u32 size, u64 value) {
    translation t{};
    if (!write_checked(ea, size, value, t)) fault(t, ea, size, "write");
}

// The write, all of it but raising the interrupt of a translation that faults: false then, with t.
// XBOX360_WATCH=physical,length: each CPU write landing in that RAM prints its thread, pc, address
// and value (the plain interpreter's writes all come here: run with XBOX360_NO_CI).
void core::watch_write(const u8 *p, u64 ea, u32 size, u64 value) {
    if (!watch_length || !ram || p + size <= ram + watch_physical || p >= ram + watch_physical + watch_length) return;
    if (watch_printed++ >= 200000) return;
    const PPC::core &c = cpu();
    std::printf("[watch] thread %u pc %08llx: %u bytes at %08llx (physical %08llx) = %0*llx\n",
                static_cast<unsigned>(&c - threads.data()), static_cast<unsigned long long>(c.cia), size,
                static_cast<unsigned long long>(ea), static_cast<unsigned long long>(p - ram), static_cast<int>(2 * size),
                static_cast<unsigned long long>(value));
}

bool core::write_checked(u64 ea, u32 size, u64 value, translation &t) {
    if (u8 *p = xlat_lookup(ea, size, access::write)) {
        watch_write(p, ea, size, value);
        store_be(p, size, value);
        return true;
    }
    if ((ea & 0xfff) + size > 0x1000) [[unlikely]] return write_split(ea, size, value, t);
    t = translate(ea, access::write);
    if (t.what == translation::kind::fault) return false;
    write_translated(ea, size, value, t);
    return true;
}

// An unaligned access across a 4 KB boundary: the pages either side map apart, so each byte is
// translated on its own (reading the bytes after the first page's physical address, as the
// translation of the first byte alone would, reads another page: XAM's XUI parser read an element
// header across 0x9144FFFF this way, got zero and refused the HUD's skin). A fault names the byte
// whose page faulted, so DAR and the miss hint point at that page and the handler fills it.
bool core::load_split(u64 ea, u32 size, access a, u64 &out, translation &t) {
    u64 v = 0;
    for (u32 i = 0; i < size; ++i) {
        u64 b = 0;
        if (!load_checked(ea + i, 1, a, b, t)) {
            t.fault_at = ea + i;
            t.fault_at_set = true;
            return false;
        }
        v = (v << 8) | b;
    }
    out = v;
    return true;
}

// The store's pages are checked first, so a fault on the second leaves memory as it was.
bool core::write_split(u64 ea, u32 size, u64 value, translation &t) {
    for (const u64 at : {ea, (ea + size - 1) & ~u64{0xfff}}) {
        t = translate(at, access::write);
        if (t.what == translation::kind::fault) {
            t.fault_at = at;
            t.fault_at_set = true;
            return false;
        }
    }
    for (u32 i = 0; i < size; ++i)
        if (!write_checked(ea + i, 1, (value >> (8 * (size - 1 - i))) & 0xff, t)) {
            t.fault_at = ea + i;
            t.fault_at_set = true;
            return false;
        }
    return true;
}

void core::write_translated(u64 ea, u32 size, u64 value, const translation &t) {
    xlat_fill(ea, access::write, t);
    if (!t.writable)
        report_unmodelled("xbox360 memory", "a write through a read-only (PP 11) TLB entry in real mode, allowed: "
                                            "whether real mode checks it is not known");
    if (u8 *p = bytes_at(t, size, true)) {
        watch_write(p, ea, size, value);
        store_be(p, size, value);
        return;
    }
    io_hist_note(t.physical, true);
    io_hist_where(ea, t.physical, size, true, cpu());
    // The interrupt controller's registers: its own lock, not the machine's. Its IPI register too
    // free running, where a wake of a suspended thread raised without the machine's lock waits for
    // the timeline's next step (interrupt_wakes); the fixed clock's IPIs keep the machine's lock,
    // their wakes at once, as ever.
    if (t.physical >= IIC::BASE && t.physical < IIC::BASE + IIC::END &&
        (((t.physical - IIC::BASE) % IIC::BLOCK) != 0x10 || free_running.load(std::memory_order_acquire)) && !iic_machine_locked)
    {
        const bool ipi = (t.physical - IIC::BASE) % IIC::BLOCK == 0x10;
        const u64 from = ipi ? machine_lock::ticks() : 0;
        u64 v = value;
        const bool taken = iic_access(t.physical, size, true, v);
        if (ipi) ipi_writes.fetch_add(1, std::memory_order_relaxed), ipi_ticks.fetch_add(machine_lock::ticks() - from, std::memory_order_relaxed);
        if (taken) return;
    }
    // The XMA decoder's: its own lock too (a kick decodes under it). One refused is made again below, which says why.
    if (u32 io{}; size == 4 && !(t.physical & 3) && io_window(t.physical, 4, io))
        if (const u32 base = xma_io.load(std::memory_order_acquire); base && io - base < XMA_REGISTERS) {
            // XBOX360_XMA_BESIDE=1: free running, a kick's frames decoded by a job beside the CPU (xma_decoder::leave_kicked).
            static const bool beside = test_env("XBOX360_XMA_BESIDE") && test_env("XBOX360_XMA_BESIDE")[0] == '1';
            char why[200];
            u64 v = value;
            bool job = false, taken;
            {
                const xma_guard held(*this);
                taken = xma_access(io - base, true, v, why, sizeof why, beside && free_running.load(std::memory_order_acquire) ? &job : nullptr);
            }
            if (job) queue_xma();
            if (taken) return;
        }
    // The GPU's registers: its own lock, not the machine's (a write of the ring's write pointer
    // runs the command processor; its interrupts go to the interrupt controller, its own lock).
    if (u32 io{}; size == 4 && !(t.physical & 3) && io_window(t.physical, 4, io)) {
        if (const u32 base = gpu_io.load(std::memory_order_acquire); base && io >= base && io < gpu_io_end.load(std::memory_order_relaxed)) {
            // Free running with a device thread: the ring's write pointer posted without the GPU's
            // lock and the device thread woken, whose command processor runs the ring; this thread
            // goes on at once (XENOS::core::post_wptr).
            if (io - base == XENOS::REG::CP_RB_WPTR * 4 && device_thread && free_running.load(std::memory_order_acquire)) {
                xenos_gpu.cp.post_wptr(std::byteswap(static_cast<u32>(swap_lanes(value, 4))));
                free_wake(gpu_host());
                return;
            }
            if (u32 number = std::byteswap(static_cast<u32>(swap_lanes(value, 4))); xenos_gpu.cp.lock_free((io - base) / 4, true, number))
                return;
            char why[200];
            bool ok;
            {
                const u64 t0 = machine_lock::ticks();
                std::optional<gpu_guard> held;
                if (!GPU::core::is_display(io - base)) held.emplace(*this);
                const u64 t1 = machine_lock::ticks();
                if (held) note_register_wait(io - base, true, t1 - t0);
                ok = xenos_gpu.write(io - base, static_cast<u32>(swap_lanes(value, 4)), why, sizeof why);
                gpu_write_wait_ticks.fetch_add(t1 - t0, std::memory_order_relaxed);
                gpu_write_ticks.fetch_add(machine_lock::ticks() - t1, std::memory_order_relaxed);
            }
            if (!ok) {
                const machine_guard guard(*this);
                cpu().stop("write at I/O %08x: %s", io, why);
            }
            return;
        }
    }
    const machine_guard guard(*this);
    io_hist_note(t.physical | 1ull << 60, true); // XBOX360_IO_HIST: those taking the machine's lock, marked
    const io_hist_timer timed(t.physical, true);
    const u64 physical = t.physical;
    if (physical >= ROM_BASE && physical < ROM_BASE + ROM_WINDOW) {
        cpu().stop("write of %u bytes (%016llx) at %016llx: boot ROM +0x%llx, which is read-only", size,
                 static_cast<unsigned long long>(value), static_cast<unsigned long long>(ea),
                 static_cast<unsigned long long>(physical - ROM_BASE));
        return;
    }
    if (physical == POST_REG && size == 8) {
        const u8 code = static_cast<u8>(value >> 56);
        // A code from 0x80 up is a fatal one (a panic): where it was written from is printed with it.
        if (code != post && code >= 0x80)
            std::fprintf(stderr, "[xbox360] POST %02x  thread %u pc %016llx lr %016llx\n", code,
                         static_cast<unsigned>(&cpu() - threads.data()), static_cast<unsigned long long>(cpu().cia),
                         static_cast<unsigned long long>(cpu().regs.lr));
        else if (code != post) std::fprintf(stderr, "[xbox360] POST %02x\n", code);
        post = code;
        // 58h: the boot chain done (CD's update slot is 4Eh-52h), the hypervisor next (60h-77h). The
        // guest patches go in at once, here: free running, the device thread's next millisecond can
        // come after the kernel has reached a patched spot (its EDRAM training: fatal error 9Ah).
        if (!chain_done && code >= 0x58 && code < 0x80) {
            chain_done = true;
            apply_guest_patches();
        }
        return;
    }
    if (u64 v = value; iic_access(physical, size, true, v)) return;
    if (cpu().stopped) return;
    if (u64 v = value; fuse_access(physical, size, true, v)) return;
    if (physical >= SOC::BASE && physical < SOC::END && soc.write(physical, size, value)) {
        cpu_power_settle();
        return;
    }
    if (u32 io{}; io_window(physical, size, io)) {
        io_write(io, size, value);
        return;
    }
    cpu().stop("write of %u bytes (%016llx) at %016llx (physical %011llx): unmodelled", size,
             static_cast<unsigned long long>(value), static_cast<unsigned long long>(ea),
             static_cast<unsigned long long>(physical));
}

u32 core::fetch(u64 ea) {
    return static_cast<u32>(load(ea, 4, access::fetch));
}

// stwcx./stdcx. as one atomic step on RAM: the reserved word compared and the new value stored with
// a host compare-and-swap, so a store by another host thread between the reservation and here fails
// it. Anything that is not aligned RAM goes back to the read, compare and write.
bool core::store_conditional(PPC::core &who, u64 ea, u32 size, u64 expected, u64 value, bool &stored) {
    if ((size != 4 && size != 8) || (ea & (size - 1))) return false;
    const translation t = translate(ea, access::write);
    if (t.what != translation::kind::ram || !t.writable) return false;
    u8 *p = bytes_at(t, size, true);
    if (!p) return false;
    xlat_fill(ea, access::write, t);
    if (size == 4) {
        u32 want = std::byteswap(static_cast<u32>(expected));
        stored = std::atomic_ref<u32>(*reinterpret_cast<u32 *>(p)).compare_exchange_strong(
            want, std::byteswap(static_cast<u32>(value)), std::memory_order_acq_rel);
    } else {
        u64 want = std::byteswap(expected);
        stored = std::atomic_ref<u64>(*reinterpret_cast<u64 *>(p)).compare_exchange_strong(
            want, std::byteswap(value), std::memory_order_acq_rel);
    }
    if (stored) watch_write(p, ea, size, value);
    static_cast<void>(who);
    return true;
}
} // namespace XBOX360
