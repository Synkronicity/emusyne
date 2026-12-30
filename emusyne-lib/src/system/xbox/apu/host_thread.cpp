#include "../xbox_bus.h"
#include "helpers/ram_write_log.h"
#include "component/cpu/dsp56300/jit.h"
#include "component/cpu/x86/host_mmu/ram_watch.h"
#include "helpers/work_pool.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "helpers/test_env.h"
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace XBOX {
namespace {
thread_local bool apu_thread_current{};
constexpr u64 step_ticks = core::timing_hz / 1500, hold_ticks = step_ticks;
constexpr u64 poll_window = core::timing_hz / 10000;
constexpr u64 follow_ticks = core::timing_hz / 20;
void relax() {
#if defined(__x86_64__) || defined(_M_X64)
    _mm_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

void serve_request(core &b) {
    auto *r = b.apu_host.thread.request.load(std::memory_order_acquire);
    if (!r) return;
    if (r->data) b.apu_store_now(r->physical, r->data, r->bytes);
    else b.settle_pending_ram(r->physical, r->bytes, r->write);
    b.apu_host.thread.request.store(nullptr, std::memory_order_release);
}

void request_and_wait(core &b, APU::host_thread::request_t &r) {
    auto &t = b.apu_host.thread;
    t.requests++;
    t.request_slot = r;
    if (r.data) {
        t.request_bytes.assign(static_cast<const u8 *>(r.data), static_cast<const u8 *>(r.data) + r.bytes);
        t.request_slot.data = t.request_bytes.data();
    }
    auto *const slot = &t.request_slot;
    t.request.store(slot, std::memory_order_release);
    for (u32 spins = 0; t.request.load(std::memory_order_acquire) == slot && !t.quit.load(std::memory_order_relaxed); ++spins) {
        if (spins < 4096) relax();
        else std::this_thread::yield();
    }
}
}

bool core::on_apu_thread() { return apu_thread_current; }
void core::apu_thread_is_this() { apu_thread_current = true; }

void core::set_apu_thread_host(void (*wait)(const volatile u64 *word, u64 seen, u32 us), void (*setup)(),
                               bool (*nap)(u64 ticks), void (*sleep)(const volatile u64 *word, u64 seen, u32 us),
                               void (*wake)(const volatile u64 *word)) {
    apu_host.thread.wait = wait;
    apu_host.thread.setup = setup;
    apu_host.thread.nap = nap;
    apu_host.thread.sleep = sleep && wake ? sleep : nullptr;
    apu_host.thread.wake = sleep && wake ? wake : nullptr;
}

namespace {
struct apu_waiter {
    core &b;
    u64 began{};
    void operator()() {
        serve_request(b);
        auto &t = b.apu_host.thread;
        const auto &host = b.dynamic.host;
        if (t.nap && host.counter) {
            const u64 now = host.counter();
            if (!began) began = now;
            else if (now - began >= host.counter_hz / 1'000'000 * t.nap_after_us && t.nap(host.counter_hz / 16'667)) {
                t.naps++;
                return;
            }
        }
        relax();
    }
};
}

bool core::apu_gets_thread(bool say) {
    const i32 cores = WorkPool::performance_cores();
    if (const char *v = test_env("XBOX_APU_THREAD"); v && *v) return std::strcmp(v, "0") != 0;
    if (cores >= 4) return true;
    if (say && console_diagnostics) std::fprintf(stderr, "[xbox-apu] the APU's work runs on the CPU thread: %d performance cores "
                               "(XBOX_APU_THREAD=1: its own thread)\n", cores);
    return false;
}

void core::start_apu_thread() {
    if (!dynamic.enabled) start_dsp_worker();
    if (apu_host.thread.enabled || !dynamic.enabled || !apu_host.thread.wait) return;
    if (!apu_gets_thread(true)) return;
    const i32 cores = WorkPool::performance_cores();
    apu_host.thread.async.store(apu_async_wanted(dynamic.paced), std::memory_order_relaxed);
    apu.front_end.roomy = apu_host.thread.async.load(std::memory_order_relaxed);
    if (const char *v = test_env("XBOX_APU_HOLD_MS"); v && *v) apu_host.thread.hold.limit_ms = std::strtoull(v, nullptr, 10); // TEMP
    if (const char *v = test_env("XBOX_NATIVE_GETTER"); v && !std::strcmp(v, "0")) apu_host.thread.native_getter = false; // TEMP
    if (const char *v = test_env("XBOX_APU_LOCK"); v && *v) apu_host.thread.lock_mode = static_cast<u32>(std::strtoul(v, nullptr, 10)); // TEMP
    apu_host.thread.nap_after_us = cores < 4 ? 30 : 1000;
    apu_host.thread.quit.store(false, std::memory_order_relaxed);
    apu_host.thread.urgent.store(0, std::memory_order_relaxed);
    if (pending_cpu_pages.empty()) pending_cpu_pages.assign(static_cast<size_t>((static_cast<u64>(gpu.memory_size) + (static_cast<u64>(64) << 12) - 1) >> 18), 0);
    apu_host.thread.done.store(master_cycles, std::memory_order_release);
    apu_host.thread.horizon.store(master_cycles, std::memory_order_release);
    apu_host.thread.enabled = true;
    dynamic.holding = [](void *opaque, u64 until_board) { static_cast<core *>(opaque)->apu_publish_horizon(until_board); };
    dynamic.holding_opaque = this;
    apu_host.thread.ready.store(false, std::memory_order_relaxed);
    apu_host.thread.worker = std::thread([this] { apu_thread_main(); });
    while (!apu_host.thread.ready.load(std::memory_order_acquire)) std::this_thread::yield();
    if (console_diagnostics)
        std::fprintf(stderr, "[xbox-apu] the APU's work and the ACI's streams run on their own thread (XBOX_APU_THREAD=0: not)\n");
    start_pull_job(); // TEMP
}

void core::stop_apu_thread() {
    stop_pull_job(); // TEMP
    if (!apu_host.thread.worker.joinable()) return;
    apu_host.thread.quit.store(true, std::memory_order_release);
    apu_host.thread.signal.fetch_add(1, std::memory_order_release);
    apu_host.thread.worker.join();
    apu_host.thread.enabled = false;
    apu_host.thread.async_at_stop = apu_host.thread.async.exchange(false, std::memory_order_relaxed);
    cpu.native_device_getter(0, nullptr, 0, 0);
    dynamic.holding = nullptr;
    dynamic.holding_opaque = nullptr;
    if (!console_diagnostics) return;
    const auto &kinds = apu_host.thread.request_kinds;
    {
        const f64 ms = dynamic.host.counter_hz ? 1e3 / static_cast<f64>(dynamic.host.counter_hz) : 0.0;
        std::fprintf(stderr, "[xbox-apu] apart from the CPU: %s; stores queued %llu, loads answered from the queue %llu, waits for it %llu, %.1f ms; halts that waited for a walk %llu, %.1f ms; broken lists %llu; waits for front end %llu, %.1f ms, gave up %llu; deepest %u\n",
                     apu_host.thread.async_at_stop ? "yes" : "no", static_cast<unsigned long long>(apu_host.thread.queued_stores), static_cast<unsigned long long>(apu_host.thread.reads_from_queue),
                     static_cast<unsigned long long>(apu_host.thread.store_syncs), static_cast<f64>(apu_host.thread.store_sync_ticks) * ms,
                     static_cast<unsigned long long>(apu_host.thread.halt_waits), static_cast<f64>(apu_host.thread.halt_wait_ticks) * ms, static_cast<unsigned long long>(apu_host.thread.broken_lists),
                     static_cast<unsigned long long>(apu_host.thread.fe_syncs), static_cast<f64>(apu_host.thread.fe_sync_ticks) * ms, static_cast<unsigned long long>(apu_host.thread.fe_sync_gave_up), apu_host.thread.fe_deepest);
    }
    std::fprintf(stderr, "[xbox-apu] thread: steps=%llu requests=%llu (settle %llu, store to GPU-held %llu, "
                        "page table %llu; code stores posted %llu) superseded stores back=%llu contended=%llu (%.1f ms, "
                        "%llu on the DSPs) poll syncs=%llu (%.1f ms) naps=%llu\n",
        static_cast<unsigned long long>(apu_host.thread.steps), static_cast<unsigned long long>(apu_host.thread.requests), static_cast<unsigned long long>(kinds[0]),
        static_cast<unsigned long long>(kinds[1]), static_cast<unsigned long long>(kinds[2]), static_cast<unsigned long long>(kinds[3]), static_cast<unsigned long long>(apu_host.thread.lost_stores),
        static_cast<unsigned long long>(apu_host.thread.contended),
        dynamic.host.counter_hz ? 1e3 * static_cast<f64>(apu_host.thread.lock_ticks) / static_cast<f64>(dynamic.host.counter_hz) : 0.0,
        static_cast<unsigned long long>(apu_host.thread.contended_dsps),
        static_cast<unsigned long long>(apu_host.thread.syncs),
        dynamic.host.counter_hz ? 1e3 * static_cast<f64>(apu_host.thread.sync_ticks) / static_cast<f64>(dynamic.host.counter_hz) : 0.0,
        static_cast<unsigned long long>(apu_host.thread.naps));
}

void core::reset_dsp_code() {
    DSP56300::JIT::reset(apu.gp);
    DSP56300::JIT::reset(apu.ep);
}

void core::finish_apu_thread_work() {
    auto &apu_thread = apu_host.thread;
    if (!apu_thread.enabled) return;
    apu_set_async(false);
    const u64 horizon = apu_thread.horizon.load(std::memory_order_relaxed);
    apu_thread.urgent.store(horizon, std::memory_order_release);
    apu_thread.signal.store(apu_thread.signal.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    while (apu_thread.done.load(std::memory_order_acquire) < horizon && !apu_thread.failed.load(std::memory_order_relaxed) && !stopped.valid) {
        serve_request(*this);
        relax();
    }
    serve_apu_thread();
}

void core::rebase_apu_thread() {
    auto &apu_thread = apu_host.thread;
    if (!apu_thread.enabled) return;
    apu_thread.done.store(master_cycles, std::memory_order_relaxed);
    apu_thread.horizon.store(master_cycles, std::memory_order_relaxed);
    apu_thread.urgent.store(0, std::memory_order_relaxed);
    apu_thread.store_tail.store(apu_thread.store_head, std::memory_order_relaxed);
    apu_thread.store_published.store(apu_thread.store_head, std::memory_order_relaxed);
    apu.front_end.roomy = apu_thread.async.load(std::memory_order_relaxed);
    apu_thread.epoch.fetch_add(1, std::memory_order_release);
    apu_thread.signal.store(apu_thread.signal.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

void core::apu_thread_main() {
    apu_thread_current = true;
    if (apu_host.thread.setup) apu_host.thread.setup();
    apu_host.thread.ready.store(true, std::memory_order_release);
    auto &apu_thread = apu_host.thread;
    u64 apu_done = apu_thread.done.load(std::memory_order_relaxed), apu_epoch = apu_thread.epoch.load(std::memory_order_relaxed);
    while (!apu_thread.quit.load(std::memory_order_acquire)) {
        const u64 seen = apu_thread.signal.load(std::memory_order_acquire);
        const u64 epoch = apu_thread.epoch.load(std::memory_order_acquire);
        u64 horizon = apu_thread.horizon.load(std::memory_order_acquire);
        const bool async = apu_thread.async.load(std::memory_order_relaxed);
        // The APU keeps its own time, `done` here: what it has rendered. Following the host's clock in real time, it
        // runs ahead of the CPU's time or behind it by the lead the host's audio asks for (skew): the sound device's
        // clock runs a few tens of ppm off the host's, and the lead keeps its ring fed with frames the APU rendered,
        // never repeated or dropped ones. The game sees its sample clock run that little faster or slower. What
        // passes between the APU and the CPU is in the CPU's time: the horizon and an urgent target come in with
        // the skew added, and apu_thread.done goes out with it taken off, so a sync never waits on the skew.
        // Leading is real time's (async, dynamic): not dynamic.live, which is off between the CPU's slices. Nor while
        // the machine's clock is fast-forwarded: the ring drops what the device has no time to play.
        const bool real_time = async && dynamic.enabled && dynamic.host.counter, follows = real_time && dynamic.live;
        const bool leads = real_time && clock_speed.load(std::memory_order_relaxed) == 100;
        i64 skew = 0;
        if (audio_ring) {
            if (audio_ring->producer_leads.load(std::memory_order_relaxed) != leads) {
                audio_ring->lead_frames.store(0, std::memory_order_relaxed);
                audio_ring->producer_leads.store(leads, std::memory_order_relaxed);
            }
            if (leads) skew = static_cast<i64>(audio_ring->lead_frames.load(std::memory_order_relaxed)) * static_cast<i64>(step_ticks) / 32;
        }
        const auto apu_time = [skew](u64 cpu_time) {
            return skew >= 0 ? cpu_time + static_cast<u64>(skew) : cpu_time - std::min(cpu_time, static_cast<u64>(-skew));
        };
        if (epoch != apu_epoch) { // a reset: the APU starts again at the CPU's time
            apu_epoch = epoch;
            apu_done = apu_thread.done.load(std::memory_order_relaxed);
        }
        horizon = apu_time(horizon);
        if (follows)
            horizon = std::max(horizon, std::min(apu_time(board_at(dynamic.host.thread_now())), horizon + follow_ticks));
        const auto publish_done = [&](u64 at) {
            const u64 cpu_time = skew >= 0 ? at - std::min(at, static_cast<u64>(skew)) : at + static_cast<u64>(-skew);
            if (cpu_time > apu_thread.done.load(std::memory_order_relaxed)) apu_thread.done.store(cpu_time, std::memory_order_release);
        };
        if (async) {
            while (apu_thread.lock.test_and_set(std::memory_order_acquire)) relax();
            if (apu_thread.epoch.load(std::memory_order_relaxed) == epoch) {
                apu_state_lock state(*this);
                apu_thread_service(apu_done);
                publish_apu_lines(true);
            }
            apu_thread.lock.clear(std::memory_order_release);
        }
        publish_done(apu_done);
        u64 done = apu_done;
        const u64 ahead = apu_time(apu_thread.urgent.load(std::memory_order_acquire)) > done ? 1 : step_ticks;
        if (apu_thread.failed.load(std::memory_order_relaxed) || stopped.valid || horizon < done + ahead) {
            static const u32 sleep_us = [] { // TEMP: a real sleep, not MWAITX
                const char *v = test_env("XBOX_APU_SLEEP");
                return v ? static_cast<u32>(std::strtoul(v, nullptr, 10)) : 0u;
            }();
            if (sleep_us) std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
            else if (apu_thread.wait) {
                u32 us = 1000;
                if (async && horizon < done + ahead) us = static_cast<u32>(std::clamp<u64>((done + ahead - horizon) / (timing_hz / 1000000), 20, 1000));
                apu_thread.wait(reinterpret_cast<const volatile u64 *>(&apu_thread.signal), seen, us);
            }
            else std::this_thread::sleep_for(std::chrono::microseconds(500));
            continue;
        }
        while (done < horizon && !apu_thread.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
            const u64 until = std::min(horizon, done + hold_ticks);
            while (apu_thread.cpu_wants_lock.load(std::memory_order_relaxed)) relax();
            while (apu_thread.lock.test_and_set(std::memory_order_acquire)) relax();
            if (apu_thread.epoch.load(std::memory_order_relaxed) != epoch) {
                apu_thread.lock.clear(std::memory_order_release);
                break;
            }
            // The ACI reads what the EP's FIFO wrote.
            bool held = false;
            u64 reached_at = until;
            for (u64 reached = done; reached < until && !apu_stopped();) {
                u64 step;
                {
                    apu_state_lock state(*this);
                    if (async) apu_thread_service(reached);
                    step = std::min({until, apu_event(), aci_event()});
                    if (step <= reached) step = until;
                    if (apu_hold_frame(step)) {
                        held = true;
                        reached_at = reached;
                        break;
                    }
                }
                advance_apu_work(step);
                if (apu_stopped()) break;
                {
                    apu_state_lock state(*this);
                    advance_aci(step);
                }
                reached = step;
            }
            {
                apu_state_lock state(*this);
                publish_apu_lines(true);
            }
            done = apu_done = reached_at;
            publish_done(done);
            apu_thread.lock.clear(std::memory_order_release);
            apu_thread.steps++;
            if (held) {
                if (apu_thread.wait) apu_thread.wait(reinterpret_cast<const volatile u64 *>(&apu_thread.signal), apu_thread.signal.load(std::memory_order_acquire), 20);
                else std::this_thread::sleep_for(std::chrono::microseconds(20));
            }
        }
    }
}

// A driver halts the front end to edit the voice lists, which holds the voices.
// On hardware that is microseconds of the CPU's time.
bool core::apu_hold_frame(u64 step) {
    auto &apu_thread = apu_host.thread;
    auto &hold = apu_thread.hold;
    // Not a trap: a driver can take many milliseconds to answer one, and the voices render on through it.
    const bool halted = (__atomic_load_n(&apu.front_end.control, __ATOMIC_ACQUIRE) & APU::reg::fe_method_mode) == APU::reg::fe_halted;
    const auto end_hold = [&] {
        if (!hold.began) return;
        hold.holding.store(false, std::memory_order_relaxed);
        hold.began = 0;
    };
    if (!halted) {
        end_hold();
        hold.spent = false;
        return false;
    }
    if (!hold.limit_ms || hold.spent || !dynamic.enabled || apu.se_control != 0x0f) {
        end_hold();
        return false;
    }
    if (step < apu_frame_deadline()) return false;
    const u64 now = dynamic.host.counter();
    if (!hold.began) {
        hold.began = now;
        hold.holding.store(true, std::memory_order_relaxed);
        return true;
    }
    if ((now - hold.began) * 1000 >= hold.limit_ms * dynamic.host.counter_hz) {
        end_hold();
        hold.spent = true;
        return false;
    }
    return true;
}

void core::apu_publish_horizon(u64 now) {
    auto &apu_thread = apu_host.thread;
    if (now <= apu_thread.horizon.load(std::memory_order_relaxed)) return;
    apu_thread.horizon.store(now, std::memory_order_release);
    apu_thread.signal.store(apu_thread.signal.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

void core::apu_poll_sync() {
    auto &apu_thread = apu_host.thread;
    if (!apu_thread.enabled || !apu_thread.poll_detected || apu_thread.async.load(std::memory_order_relaxed)) return;
    const u64 target = apu_thread.horizon.load(std::memory_order_relaxed);
    if (apu_thread.done.load(std::memory_order_acquire) >= target) return;
    apu_thread.syncs++;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    apu_thread.urgent.store(target, std::memory_order_release);
    apu_thread.signal.store(apu_thread.signal.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    apu_waiter wait{*this};
    const u64 give_up = began ? began + dynamic.host.counter_hz / 500 : 0;
    while (apu_thread.done.load(std::memory_order_acquire) < target && !apu_thread.quit.load(std::memory_order_relaxed) &&
          !apu_thread.failed.load(std::memory_order_relaxed) && !stopped.valid) {
        if (give_up && dynamic.host.counter() >= give_up) break;
        if (apu_thread.hold.holding.load(std::memory_order_relaxed)) break;
        wait();
    }
    if (began) apu_thread.sync_ticks += dynamic.host.counter() - began;
}

void core::apu_poll_note(u32 key, u32 value) {
    auto &apu_thread = apu_host.thread;
    if (!apu_thread.enabled) return;
    const u64 at = now();
    apu_thread.poll_detected = false;
    const u64 window = apu_thread.lock_mode ? poll_window : ~u64{0}; // TEMP XBOX_APU_LOCK=0: no window
    for (const auto &r : apu_thread.recent) apu_thread.poll_detected |= r.offset == key && r.value == value && at - r.at < window;
    apu_thread.recent[apu_thread.recent_next++ & 3] = {key, value, at};
}

void core::lock_apu() {
    auto &apu_thread = apu_host.thread;
    if (!apu_thread.enabled) return;
    if (!apu_thread.lock.test_and_set(std::memory_order_acquire)) return;
    apu_thread.contended++;
    apu_thread.contended_dsps++;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    if (apu_thread.lock_mode) apu_thread.cpu_wants_lock.store(true, std::memory_order_relaxed); // TEMP XBOX_APU_LOCK=0: unfair
    apu_waiter wait{*this};
    do wait();
    while (apu_thread.lock.test_and_set(std::memory_order_acquire));
    apu_thread.cpu_wants_lock.store(false, std::memory_order_relaxed);
    if (began) apu_thread.lock_ticks += dynamic.host.counter() - began;
}

void core::unlock_apu() {
    if (!apu_host.thread.enabled) return;
    publish_apu_lines(false);
    apu_host.thread.lock.clear(std::memory_order_release);
}

void core::lock_apu_state() {
    auto &apu_thread = apu_host.thread;
    if (!apu_thread.enabled) return;
    const bool thread = on_apu_thread();
    if (apu_thread.lock_mode < 2) { // TEMP XBOX_APU_LOCK=0/1: the one lock
        if (!thread) lock_apu();
        return;
    }
    if (thread) {
        while (apu_thread.state_lock.test_and_set(std::memory_order_acquire)) relax();
        return;
    }
    if (!apu_thread.state_lock.test_and_set(std::memory_order_acquire)) return;
    apu_thread.contended++;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    apu_waiter wait{*this};
    do wait();
    while (apu_thread.state_lock.test_and_set(std::memory_order_acquire));
    if (began) apu_thread.lock_ticks += dynamic.host.counter() - began;
}

void core::unlock_apu_state() {
    auto &apu_thread = apu_host.thread;
    if (!apu_thread.enabled) return;
    const bool thread = on_apu_thread();
    if (apu_thread.lock_mode < 2) { // TEMP XBOX_APU_LOCK=0/1: the one lock
        if (!thread) unlock_apu();
        return;
    }
    if (!thread) {
        publish_apu_lines(true);
    }
    apu_thread.state_lock.clear(std::memory_order_release);
}

// A DSP's data words are single aligned words a running DSP changes under the CPU, as on hardware.
bool core::apu_access_free(u32 offset, bool write) const {
    if (!apu_host.thread.enabled || apu_host.thread.lock_mode < 2 || DSP56300::core::host_logging()) return false; // TEMP XBOX_APU_LOCK=0/1
    if (apu.gp.cpu.bootstrap_pending || apu.ep.cpu.bootstrap_pending) return false;
    if (offset >= 0x20000 && offset < 0x22000) return true;
    const bool dsp_window = (offset >= 0x30000 && offset < 0x40000) || (offset >= 0x50000 && offset < 0x60000);
    const u32 mode = apu_host.thread.lock_mode; // TEMP: 3 DSP memory under the whole lock, 4 only its stores, 5 only its reads
    if (mode == 3 || (mode == 4 && write) || (mode == 5 && !write)) return false;
    return dsp_window && (offset & 0xffff) < (write ? 0xa000u : 0xe000u);
}

// What the DSPs run on: their memories' other stores and resets (the window's top), their FIFOs'
// and DMA's tables and the sample clock.
bool core::apu_write_stops_dsps(u32 offset) const {
    if (apu.gp.cpu.bootstrap_pending || apu.ep.cpu.bootstrap_pending) return true;
    return (offset >= 0x30000 && offset < 0x40000) || (offset >= 0x50000 && offset < 0x60000) ||
           (offset >= 0x3024 && offset <= 0x307c) || (offset >= 0x4024 && offset <= 0x407c) ||
           (offset >= 0x2040 && offset <= 0x204c) || (offset >= 0x20d4 && offset <= 0x20e0) ||
           offset == APU::reg::se_control || offset == APU::reg::sample_count;
}

void core::publish_apu_lines(bool from_thread) {
    const bool apu_line = apu.irq(), aci_line = aci.irq(aci_pci.control4c & AUDIO::aci_pci_config::spdif_irq_enable);
    auto &apu_thread = apu_host.thread;
    if (apu_thread.async.load(std::memory_order_relaxed)) {
        const u64 driven = lpc.device_irqs.IF;
        if (apu_line != static_cast<bool>((driven >> static_cast<u8>(irq_source::apu)) & 1) || aci_line != static_cast<bool>((driven >> static_cast<u8>(irq_source::aci)) & 1))
            apu_thread.irq_dirty.store(true, std::memory_order_release);
        return;
    }
    if (apu_line == apu_thread.apu_line.load(std::memory_order_relaxed) && aci_line == apu_thread.aci_line.load(std::memory_order_relaxed)) return;
    apu_thread.apu_line.store(apu_line, std::memory_order_relaxed);
    apu_thread.aci_line.store(aci_line, std::memory_order_relaxed);
    if (from_thread) apu_thread.irq_dirty.store(true, std::memory_order_release);
}

void core::serve_apu_thread() {
    serve_request(*this);
    auto &apu_thread = apu_host.thread;
    const u32 head = apu_thread.code_store_head.load(std::memory_order_acquire);
    for (u32 tail = apu_thread.code_store_tail.load(std::memory_order_relaxed); tail != head; ++tail) {
        const auto &s = apu_thread.code_stores[tail % apu_thread.code_stores.size()];
        cpu.device_code_was_written(s.physical, s.bytes);
        apu_thread.code_store_tail.store(tail + 1, std::memory_order_release);
    }
    if (apu_thread.async.load(std::memory_order_relaxed)) {
        if (apu_thread.irq_dirty.load(std::memory_order_relaxed) && apu_thread.irq_dirty.exchange(false, std::memory_order_acq_rel)) {
            lpc.set_device_irq(irq_source::apu, apu.irq());
            update_aci_irq();
        }
    } else if (apu_thread.irq_dirty.load(std::memory_order_relaxed) && apu_thread.irq_dirty.exchange(false, std::memory_order_acq_rel)) {
        lpc.set_device_irq(irq_source::apu, apu_thread.apu_line.load(std::memory_order_relaxed));
        lpc.set_device_irq(irq_source::aci, apu_thread.aci_line.load(std::memory_order_relaxed));
    }
    if (apu_thread.failed.load(std::memory_order_acquire) && !stopped.valid) {
        const auto &failure = apu_thread.failure;
        fail(failure.kind, failure.address, failure.value, failure.width);
    }
}

bool core::apu_store_reads_back(u32 offset) {
    namespace r = APU::reg;
    if (offset == r::fe_control || offset == r::se_control || offset == r::trap_force1 || offset == 0x115c || offset == 0x1324 || offset == 0x1334) return true;
    if (offset >= 0x202c && offset <= 0x203c) return true; // voice tables
    if (offset >= 0x2040 && offset <= 0x204c) return true; // DSP tables
    if (offset >= 0x20d4 && offset <= 0x20e0) return true; // their sizes
    if (offset >= r::voice_list_base && offset < r::voice_list_end) return true;
    if ((offset >= 0x1104 && offset <= 0x1158 && offset != 0x1110 && offset != 0x1118 && offset != 0x1148) ||
       offset == 0x1508 || offset == 0x150c || (offset >= 0x2008 && offset <= 0x2028 && offset != r::sample_count)) return true; // halted setup
    return false;
}

bool core::apu_read_needs_no_sync(u32 offset) const {
    return (offset >= 0x20000 && offset < 0x22000) || offset == APU::reg::interrupt_status || offset == APU::reg::interrupt_enable ||
           (offset & ~3u) == APU::reg::fe_control || offset == APU::reg::boot_control_1510;
}

bool core::apu_stores_with_effects_pending() const {
    const auto &apu_thread = apu_host.thread;
    return static_cast<i32>(apu_thread.store_effect_head - apu_thread.store_tail.load(std::memory_order_acquire)) > 0;
}

bool core::apu_read_queued(u32 offset, u8 width, u32 &value) {
    auto &apu_thread = apu_host.thread;
    // What the front end's commands leave behind them.
    if (offset == 0x1110 || offset == 0x1118 || offset == 0x1300 || offset == 0x1304 ||
       (offset >= APU::reg::voice_list_base && offset < APU::reg::voice_list_end)) apu_sync_front_end();
    const u32 head = apu_thread.store_head, tail = apu_thread.store_tail.load(std::memory_order_acquire);
    if (head == tail) return false;
    const u32 word = offset & ~3u;
    if ((width == 4 || word == APU::reg::fe_control) && apu_store_reads_back(word))
        for (u32 n = head; n != tail;) {
            const auto &s = apu_thread.stores[--n % apu_thread.stores.size()];
            if (s.kind || s.offset != word) continue;
            value = width == 4 ? s.value : (s.value >> ((offset & 3) * 8)) & ((1u << (width * 8)) - 1);
            apu_thread.reads_from_queue++;
            return true;
        }
    return false;
}

void core::apu_sync_stores() {
    auto &apu_thread = apu_host.thread;
    const u32 head = apu_thread.store_head;
    if (apu_thread.store_tail.load(std::memory_order_acquire) == head) return;
    apu_thread.store_syncs++;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    apu_kick();
    while (apu_thread.store_tail.load(std::memory_order_acquire) != head && !apu_thread.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
        serve_request(*this);
        relax();
    }
    if (began) apu_thread.store_sync_ticks += dynamic.host.counter() - began;
}

// The front end's commands: what they leave is what a driver reads next,
// a selected voice, a list's top.
void core::apu_sync_front_end() {
    auto &apu_thread = apu_host.thread;
    const auto &front_end = apu.front_end;
    if (!__atomic_load_n(&front_end.count, __ATOMIC_ACQUIRE)) return;
    const u32 control = __atomic_load_n(&front_end.control, __ATOMIC_ACQUIRE);
    if ((control & 0xe0) || (control & 0x1007) != 0x1007) return;
    apu_thread.fe_syncs++;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    const u64 give_up = began ? began + dynamic.host.counter_hz / 200 : 0;
    apu_kick();
    while (__atomic_load_n(&front_end.count, __ATOMIC_ACQUIRE) && !apu_thread.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
        if (give_up && dynamic.host.counter() >= give_up) {
            apu_thread.fe_sync_gave_up++;
            break;
        }
        serve_request(*this);
        relax();
    }
    if (began) apu_thread.fe_sync_ticks += dynamic.host.counter() - began;
}

void core::apu_kick() {
    auto &apu_thread = apu_host.thread;
    apu_thread.signal.store(apu_thread.signal.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

// The ACI's stores are its acks and buffer indices: the pin follows at once, or an ISR that
// acks and returns takes its interrupt again.
void core::aci_store_async(u32 offset, u8 width, u32 value) {
    apu_push_store(1, offset, width, value);
    apu_sync_stores();
    update_aci_irq();
}

void core::apu_push_store(u8 kind, u32 offset, u8 width, u32 value) {
    auto &apu_thread = apu_host.thread;
    apu_thread.queued_stores++;
    while (apu_thread.store_head - apu_thread.store_tail.load(std::memory_order_acquire) >= apu_thread.stores.size() &&
          !apu_thread.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
        serve_request(*this);
        relax();
    }
    apu_thread.stores[apu_thread.store_head % apu_thread.stores.size()] = {offset, value, width, kind};
    ++apu_thread.store_head;
    if (kind || !apu_store_reads_back(offset)) apu_thread.store_effect_head = apu_thread.store_head;
    apu_thread.store_published.store(apu_thread.store_head, std::memory_order_release);
    apu_kick();
}

bool core::apu_store_async(u32 offset, u8 width, u32 value) {
    auto &apu_thread = apu_host.thread;
    if (offset == APU::reg::interrupt_status || offset == APU::reg::interrupt_enable) {
        if (!apu.write(offset, width, value)) return false;
        lpc.set_device_irq(irq_source::apu, apu.irq());
        return true;
    }
    // Only the CPU reads this one back, nothing runs on it, and a driver read-modifies-writes it.
    if (offset == APU::reg::boot_control_1510) return apu.write(offset, width, value);
    if (offset >= 0x20000 && offset < 0x22000) {
        if (apu_stores_with_effects_pending()) apu_sync_stores();
        if (__atomic_load_n(&apu.front_end.count, __ATOMIC_ACQUIRE) >= APU::FE::core::ring - 1) {
            const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
            const u64 give_up = began ? began + dynamic.host.counter_hz / 10 : 0;
            while (__atomic_load_n(&apu.front_end.count, __ATOMIC_ACQUIRE) >= APU::FE::core::ring - 1 && !apu_thread.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
                if (give_up && dynamic.host.counter() >= give_up) break;
                serve_request(*this);
                relax();
            }
        }
        if (!apu.write(offset, width, value)) return false;
        apu_thread.fe_deepest = std::max(apu_thread.fe_deepest, __atomic_load_n(&apu.front_end.count, __ATOMIC_RELAXED));
        apu_kick();
        return true;
    }
    if (offset == APU::reg::fe_control) value |= APU::FE::control_ones;
    // A driver halts the front end to edit the voice lists in RAM.
    if (offset == APU::reg::fe_control && (value & APU::reg::fe_method_mode) == APU::reg::fe_halted) {
        apu_sync_stores();
        apu_sync_front_end();
        if (!apu.write(offset, width, value)) return false;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (apu_thread.walking.load(std::memory_order_seq_cst)) {
            apu_thread.halt_waits++;
            const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
            while (apu_thread.walking.load(std::memory_order_seq_cst) && !apu_thread.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
                serve_request(*this);
                relax();
            }
            if (began) apu_thread.halt_wait_ticks += dynamic.host.counter() - began;
        }
        return true;
    }
    const bool dsp_data = ((offset >= 0x30000 && offset < 0x40000) || (offset >= 0x50000 && offset < 0x60000)) && (offset & 0xffff) < 0xa000u;
    if (dsp_data && !apu_stores_with_effects_pending() && !apu.gp.cpu.bootstrap_pending && !apu.ep.cpu.bootstrap_pending)
        return apu.write(offset, width, value);
    apu_push_store(0, offset, width, value);
    return true;
}

void core::apu_thread_service(u64 at) {
    auto &apu_thread = apu_host.thread;
    apu_thread.service_at = at;
    const u32 pass = __atomic_load_n(&apu.front_end.count, __ATOMIC_ACQUIRE);
    const u32 published = apu_thread.store_published.load(std::memory_order_acquire);
    for (u32 tail = apu_thread.store_tail.load(std::memory_order_relaxed); tail != published;) {
        const auto s = apu_thread.stores[tail % apu_thread.stores.size()];
        if (s.kind) {
            if (!aci.write(s.offset, s.width, s.value) || !service_aci())
                apu_fail(access_kind::memory_write, aci_pci.bars[2] + s.offset, s.value, s.width);
        } else if (!apu.write(s.offset, s.width, s.value) || !service_apu())
            apu_fail(access_kind::memory_write, apu_pci.memory_bar + s.offset, s.value, s.width);
        apu_thread.store_tail.store(++tail, std::memory_order_release);
    }
    auto &front_end = apu.front_end;
    const bool walk_on = front_end.idle_walk && !(__atomic_load_n(&front_end.control, __ATOMIC_ACQUIRE) & APU::reg::fe_method_mode);
    if (pass || walk_on) {
        apu_thread.walking.store(true, std::memory_order_seq_cst);
        front_end.drain_limit = pass;
        front_end_pass();
        front_end.drain_limit = ~0u;
        apu_thread.walking.store(false, std::memory_order_release);
    }
}

bool core::apu_async_wanted(bool paced) {
    const char *v = test_env("XBOX_APU_ASYNC");
    return !paced && !(v && !std::strcmp(v, "0")) && !DSP56300::core::host_logging();
}

void core::apu_set_async(bool on) {
    auto &apu_thread = apu_host.thread;
    if (!apu_thread.enabled || on == apu_thread.async.load(std::memory_order_relaxed)) return;
    if (!on) {
        cpu.native_device_getter(0, nullptr, 0, 0);
        apu_sync_stores();
    }
    lock_apu();
    lock_apu_state();
    apu_thread.async.store(on, std::memory_order_release);
    apu.front_end.roomy = on;
    if (on) apu.fe_deadline = 0;
    else if (apu.front_end.count) {
        apu.fe_deadline = master_cycles + timing_hz / 1000000;
        schedule_deadline(apu.fe_deadline);
    }
    unlock_apu_state();
    unlock_apu();
}

void core::apu_settle(u32 physical, u32 bytes, bool write) {
    if (!on_apu_thread()) {
        settle_pending_ram(physical, bytes, write);
        return;
    }
    if (!cpu.pending_ram(physical, bytes)) return;
    apu_host.thread.request_kinds[0]++;
    APU::host_thread::request_t r{physical, bytes, nullptr, write};
    request_and_wait(*this, r);
}

void core::apu_store_now(u32 physical, const void *data, u32 bytes) { device_write(physical, data, bytes); }

i32 core::apu_store_kind(u32 physical, u32 bytes) const {
    const u8 watchers = ram_watchers(physical, bytes);
    namespace fm = X86::host_mmu;
    return watchers & fm::watch_gpu ? 1 : watchers & fm::watch_table ? 2 : watchers & fm::watch_code                                  ? 3 : 0;
}

bool core::apu_post_code_store(u32 physical, u32 bytes) {
    auto &apu_thread = apu_host.thread;
    const u32 head = apu_thread.code_store_head.load(std::memory_order_relaxed);
    if (head - apu_thread.code_store_tail.load(std::memory_order_acquire) >= apu_thread.code_stores.size()) return false;
    apu_thread.code_stores[head % apu_thread.code_stores.size()] = {physical, bytes};
    apu_thread.code_store_head.store(head + 1, std::memory_order_release);
    return true;
}

void core::apu_store(u32 physical, const void *data, u32 bytes) {
    if (!on_apu_thread()) {
        apu_store_now(physical, data, bytes);
        return;
    }
    const i32 kind = apu_store_kind(physical, bytes);
    if (!kind) {
        std::memcpy(host_ram_data() + physical, data, bytes);
        jsm::g_ram_write_log.note(ram_data() + physical, bytes);
        return;
    }
    apu_host.thread.request_kinds[kind]++;
    if (kind == 3) {
        std::memcpy(host_ram_data() + physical, data, bytes);
        jsm::g_ram_write_log.note(ram_data() + physical, bytes);
        if (apu_post_code_store(physical, bytes)) return;
    }
    APU::host_thread::request_t r{physical, bytes, data, true};
    request_and_wait(*this, r);
}

void core::apu_store_back(u32 physical, u32 seen, u32 value) {
    if (seen == value) return;
    const i32 kind = apu_store_kind(physical, 4);
    if (kind == 0 || kind == 3) {
        u32 expected = seen;
        auto *word = reinterpret_cast<u32 *>(host_ram_data() + physical);
        if (__atomic_compare_exchange_n(word, &expected, value, false, __ATOMIC_SEQ_CST, __ATOMIC_RELAXED)) {
            jsm::g_ram_write_log.note(ram_data() + physical, 4);
            if (kind == 3) {
                apu_host.thread.request_kinds[3]++;
                if (!apu_post_code_store(physical, 4)) {
                    APU::host_thread::request_t r{physical, 4, &value, true};
                    request_and_wait(*this, r);
                }
            }
        } else apu_host.thread.lost_stores++;
        return;
    }
    apu_store(physical, &value, 4);
}

void core::apu_irq_changed() {
    if (on_apu_thread()) return;
    lpc.set_device_irq(irq_source::apu, apu.irq());
}

void core::apu_fail(access_kind kind, u32 address, u32 value, u8 width) {
    if (refused(kind) || !on_apu_thread()) {
        fail(kind, address, value, width);
        return;
    }
    if (apu_host.thread.failed.load(std::memory_order_relaxed)) return;
    apu_host.thread.failure = {kind, address, value, width};
    apu_host.thread.failed.store(true, std::memory_order_release);
}
}
