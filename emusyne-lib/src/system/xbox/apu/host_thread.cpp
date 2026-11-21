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

void core::set_apu_thread_host(void (*wait)(const volatile u64 *word, u64 seen, u32 us), void (*setup)(),
                               bool (*nap)(u64 ticks)) {
    apu_host.thread.wait = wait;
    apu_host.thread.setup = setup;
    apu_host.thread.nap = nap;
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
    if (apu_host.thread.enabled || !dynamic.enabled || !apu_host.thread.wait) return;
    if (!apu_gets_thread(true)) return;
    const i32 cores = WorkPool::performance_cores();
    {
        const char *v = test_env("XBOX_APU_ASYNC");
        apu_host.thread.async.store(!(v && !std::strcmp(v, "0")) && !dynamic.paced && !DSP56300::core::host_logging(), std::memory_order_relaxed);
        apu.front_end.roomy = apu_host.thread.async.load(std::memory_order_relaxed);
    }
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
    const auto &k = apu_host.thread.request_kinds;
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
        static_cast<unsigned long long>(apu_host.thread.steps), static_cast<unsigned long long>(apu_host.thread.requests), static_cast<unsigned long long>(k[0]),
        static_cast<unsigned long long>(k[1]), static_cast<unsigned long long>(k[2]), static_cast<unsigned long long>(k[3]), static_cast<unsigned long long>(apu_host.thread.lost_stores),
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
    auto &t = apu_host.thread;
    if (!t.enabled) return;
    apu_set_async(false);
    const u64 horizon = t.horizon.load(std::memory_order_relaxed);
    t.urgent.store(horizon, std::memory_order_release);
    t.signal.store(t.signal.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    while (t.done.load(std::memory_order_acquire) < horizon && !t.failed.load(std::memory_order_relaxed) && !stopped.valid) {
        serve_request(*this);
        relax();
    }
    serve_apu_thread();
}

void core::rebase_apu_thread() {
    auto &t = apu_host.thread;
    if (!t.enabled) return;
    t.done.store(master_cycles, std::memory_order_relaxed);
    t.horizon.store(master_cycles, std::memory_order_relaxed);
    t.urgent.store(0, std::memory_order_relaxed);
    t.store_tail.store(t.store_head, std::memory_order_relaxed);
    t.store_published.store(t.store_head, std::memory_order_relaxed);
    apu.front_end.roomy = t.async.load(std::memory_order_relaxed);
    t.epoch.fetch_add(1, std::memory_order_release);
    t.signal.store(t.signal.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

void core::apu_thread_main() {
    apu_thread_current = true;
    if (apu_host.thread.setup) apu_host.thread.setup();
    apu_host.thread.ready.store(true, std::memory_order_release);
    auto &t = apu_host.thread;
    while (!t.quit.load(std::memory_order_acquire)) {
        const u64 seen = t.signal.load(std::memory_order_acquire);
        const u64 epoch = t.epoch.load(std::memory_order_acquire);
        u64 horizon = t.horizon.load(std::memory_order_acquire);
        const bool async = t.async.load(std::memory_order_relaxed);
        if (async && dynamic.live && dynamic.host.counter)
            horizon = std::max(horizon, std::min(board_at(dynamic.host.thread_now()), horizon + follow_ticks));
        if (async) {
            while (t.lock.test_and_set(std::memory_order_acquire)) relax();
            if (t.epoch.load(std::memory_order_relaxed) == epoch) {
                apu_state_lock state(*this);
                apu_thread_service(t.done.load(std::memory_order_relaxed));
                publish_apu_lines(true);
            }
            t.lock.clear(std::memory_order_release);
        }
        u64 done = t.done.load(std::memory_order_relaxed);
        const u64 ahead = t.urgent.load(std::memory_order_acquire) > done ? 1 : step_ticks;
        if (t.failed.load(std::memory_order_relaxed) || stopped.valid || horizon < done + ahead) {
            static const u32 sleep_us = [] { // TEMP: a real sleep, not MWAITX
                const char *v = test_env("XBOX_APU_SLEEP");
                return v ? static_cast<u32>(std::strtoul(v, nullptr, 10)) : 0u;
            }();
            if (sleep_us) std::this_thread::sleep_for(std::chrono::microseconds(sleep_us));
            else if (t.wait) {
                u32 us = 1000;
                if (async && horizon < done + ahead) us = static_cast<u32>(std::clamp<u64>((done + ahead - horizon) / (timing_hz / 1000000), 20, 1000));
                t.wait(reinterpret_cast<const volatile u64 *>(&t.signal), seen, us);
            }
            else std::this_thread::sleep_for(std::chrono::microseconds(500));
            continue;
        }
        while (done < horizon && !t.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
            const u64 until = std::min(horizon, done + hold_ticks);
            while (t.cpu_wants_lock.load(std::memory_order_relaxed)) relax();
            while (t.lock.test_and_set(std::memory_order_acquire)) relax();
            if (t.epoch.load(std::memory_order_relaxed) != epoch) {
                t.lock.clear(std::memory_order_release);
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
            done = reached_at;
            t.done.store(done, std::memory_order_release);
            t.lock.clear(std::memory_order_release);
            t.steps++;
            if (held) {
                if (t.wait) t.wait(reinterpret_cast<const volatile u64 *>(&t.signal), t.signal.load(std::memory_order_acquire), 20);
                else std::this_thread::sleep_for(std::chrono::microseconds(20));
            }
        }
    }
}

// A driver halts the front end to edit the voice lists, which holds the voices.
// On hardware that is microseconds of the CPU's time.
bool core::apu_hold_frame(u64 step) {
    auto &t = apu_host.thread;
    auto &h = t.hold;
    // Not a trap: a driver can take many milliseconds to answer one, and the voices render on through it.
    const bool halted = (__atomic_load_n(&apu.front_end.control, __ATOMIC_ACQUIRE) & APU::reg::fe_method_mode) == APU::reg::fe_halted;
    const auto end_hold = [&] {
        if (!h.began) return;
        h.holding.store(false, std::memory_order_relaxed);
        h.began = 0;
    };
    if (!halted) {
        end_hold();
        h.spent = false;
        return false;
    }
    if (!h.limit_ms || h.spent || !dynamic.enabled || apu.se_control != 0x0f) {
        end_hold();
        return false;
    }
    if (step < apu_frame_deadline()) return false;
    const u64 now = dynamic.host.counter();
    if (!h.began) {
        h.began = now;
        h.holding.store(true, std::memory_order_relaxed);
        return true;
    }
    if ((now - h.began) * 1000 >= h.limit_ms * dynamic.host.counter_hz) {
        end_hold();
        h.spent = true;
        return false;
    }
    return true;
}

void core::apu_publish_horizon(u64 now) {
    auto &t = apu_host.thread;
    if (now <= t.horizon.load(std::memory_order_relaxed)) return;
    t.horizon.store(now, std::memory_order_release);
    t.signal.store(t.signal.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

void core::apu_poll_sync() {
    auto &t = apu_host.thread;
    if (!t.enabled || !t.poll_detected || t.async.load(std::memory_order_relaxed)) return;
    const u64 target = t.horizon.load(std::memory_order_relaxed);
    if (t.done.load(std::memory_order_acquire) >= target) return;
    t.syncs++;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    t.urgent.store(target, std::memory_order_release);
    t.signal.store(t.signal.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    apu_waiter wait{*this};
    const u64 give_up = began ? began + dynamic.host.counter_hz / 500 : 0;
    while (t.done.load(std::memory_order_acquire) < target && !t.quit.load(std::memory_order_relaxed) &&
          !t.failed.load(std::memory_order_relaxed) && !stopped.valid) {
        if (give_up && dynamic.host.counter() >= give_up) break;
        if (t.hold.holding.load(std::memory_order_relaxed)) break;
        wait();
    }
    if (began) t.sync_ticks += dynamic.host.counter() - began;
}

void core::apu_poll_note(u32 key, u32 value) {
    auto &t = apu_host.thread;
    if (!t.enabled) return;
    const u64 at = now();
    t.poll_detected = false;
    const u64 window = t.lock_mode ? poll_window : ~u64{0}; // TEMP XBOX_APU_LOCK=0: no window
    for (const auto &r : t.recent) t.poll_detected |= r.offset == key && r.value == value && at - r.at < window;
    t.recent[t.recent_next++ & 3] = {key, value, at};
}

void core::lock_apu() {
    auto &t = apu_host.thread;
    if (!t.enabled) return;
    if (!t.lock.test_and_set(std::memory_order_acquire)) return;
    t.contended++;
    t.contended_dsps++;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    if (t.lock_mode) t.cpu_wants_lock.store(true, std::memory_order_relaxed); // TEMP XBOX_APU_LOCK=0: unfair
    apu_waiter wait{*this};
    do wait();
    while (t.lock.test_and_set(std::memory_order_acquire));
    t.cpu_wants_lock.store(false, std::memory_order_relaxed);
    if (began) t.lock_ticks += dynamic.host.counter() - began;
}

void core::unlock_apu() {
    if (!apu_host.thread.enabled) return;
    publish_apu_lines(false);
    apu_host.thread.lock.clear(std::memory_order_release);
}

void core::lock_apu_state() {
    auto &t = apu_host.thread;
    if (!t.enabled) return;
    const bool thread = on_apu_thread();
    if (t.lock_mode < 2) { // TEMP XBOX_APU_LOCK=0/1: the one lock
        if (!thread) lock_apu();
        return;
    }
    if (thread) {
        while (t.state_lock.test_and_set(std::memory_order_acquire)) relax();
        return;
    }
    if (!t.state_lock.test_and_set(std::memory_order_acquire)) return;
    t.contended++;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    apu_waiter wait{*this};
    do wait();
    while (t.state_lock.test_and_set(std::memory_order_acquire));
    if (began) t.lock_ticks += dynamic.host.counter() - began;
}

void core::unlock_apu_state() {
    auto &t = apu_host.thread;
    if (!t.enabled) return;
    const bool thread = on_apu_thread();
    if (t.lock_mode < 2) { // TEMP XBOX_APU_LOCK=0/1: the one lock
        if (!thread) unlock_apu();
        return;
    }
    if (!thread) {
        publish_apu_lines(true);
    }
    t.state_lock.clear(std::memory_order_release);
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
    auto &t = apu_host.thread;
    if (t.async.load(std::memory_order_relaxed)) {
        const u64 driven = lpc.device_irqs.IF;
        if (apu_line != static_cast<bool>((driven >> static_cast<u8>(irq_source::apu)) & 1) || aci_line != static_cast<bool>((driven >> static_cast<u8>(irq_source::aci)) & 1))
            t.irq_dirty.store(true, std::memory_order_release);
        return;
    }
    if (apu_line == t.apu_line.load(std::memory_order_relaxed) && aci_line == t.aci_line.load(std::memory_order_relaxed)) return;
    t.apu_line.store(apu_line, std::memory_order_relaxed);
    t.aci_line.store(aci_line, std::memory_order_relaxed);
    if (from_thread) t.irq_dirty.store(true, std::memory_order_release);
}

void core::serve_apu_thread() {
    serve_request(*this);
    auto &t = apu_host.thread;
    const u32 head = t.code_store_head.load(std::memory_order_acquire);
    for (u32 tail = t.code_store_tail.load(std::memory_order_relaxed); tail != head; ++tail) {
        const auto &s = t.code_stores[tail % t.code_stores.size()];
        cpu.device_code_was_written(s.physical, s.bytes);
        t.code_store_tail.store(tail + 1, std::memory_order_release);
    }
    if (t.async.load(std::memory_order_relaxed)) {
        if (t.irq_dirty.load(std::memory_order_relaxed) && t.irq_dirty.exchange(false, std::memory_order_acq_rel)) {
            lpc.set_device_irq(irq_source::apu, apu.irq());
            update_aci_irq();
        }
    } else if (t.irq_dirty.load(std::memory_order_relaxed) && t.irq_dirty.exchange(false, std::memory_order_acq_rel)) {
        lpc.set_device_irq(irq_source::apu, t.apu_line.load(std::memory_order_relaxed));
        lpc.set_device_irq(irq_source::aci, t.aci_line.load(std::memory_order_relaxed));
    }
    if (t.failed.load(std::memory_order_acquire) && !stopped.valid) {
        const auto &f = t.failure;
        fail(f.kind, f.address, f.value, f.width);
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
    const auto &t = apu_host.thread;
    return static_cast<i32>(t.store_effect_head - t.store_tail.load(std::memory_order_acquire)) > 0;
}

bool core::apu_read_queued(u32 offset, u8 width, u32 &value) {
    auto &t = apu_host.thread;
    // What the front end's commands leave behind them.
    if (offset == 0x1110 || offset == 0x1118 || offset == 0x1300 || offset == 0x1304 ||
       (offset >= APU::reg::voice_list_base && offset < APU::reg::voice_list_end)) apu_sync_front_end();
    const u32 head = t.store_head, tail = t.store_tail.load(std::memory_order_acquire);
    if (head == tail) return false;
    const u32 word = offset & ~3u;
    if ((width == 4 || word == APU::reg::fe_control) && apu_store_reads_back(word))
        for (u32 n = head; n != tail;) {
            const auto &s = t.stores[--n % t.stores.size()];
            if (s.kind || s.offset != word) continue;
            value = width == 4 ? s.value : (s.value >> ((offset & 3) * 8)) & ((1u << (width * 8)) - 1);
            t.reads_from_queue++;
            return true;
        }
    return false;
}

void core::apu_sync_stores() {
    auto &t = apu_host.thread;
    const u32 head = t.store_head;
    if (t.store_tail.load(std::memory_order_acquire) == head) return;
    t.store_syncs++;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    apu_kick();
    while (t.store_tail.load(std::memory_order_acquire) != head && !t.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
        serve_request(*this);
        relax();
    }
    if (began) t.store_sync_ticks += dynamic.host.counter() - began;
}

// The front end's commands: what they leave is what a driver reads next,
// a selected voice, a list's top.
void core::apu_sync_front_end() {
    auto &t = apu_host.thread;
    const auto &fe = apu.front_end;
    if (!__atomic_load_n(&fe.count, __ATOMIC_ACQUIRE)) return;
    const u32 control = __atomic_load_n(&fe.control, __ATOMIC_ACQUIRE);
    if ((control & 0xe0) || (control & 0x1007) != 0x1007) return;
    t.fe_syncs++;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    const u64 give_up = began ? began + dynamic.host.counter_hz / 200 : 0;
    apu_kick();
    while (__atomic_load_n(&fe.count, __ATOMIC_ACQUIRE) && !t.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
        if (give_up && dynamic.host.counter() >= give_up) {
            t.fe_sync_gave_up++;
            break;
        }
        serve_request(*this);
        relax();
    }
    if (began) t.fe_sync_ticks += dynamic.host.counter() - began;
}

void core::apu_kick() {
    auto &t = apu_host.thread;
    t.signal.store(t.signal.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

// The ACI's stores are its acks and buffer indices: the pin follows at once, or an ISR that
// acks and returns takes its interrupt again.
void core::aci_store_async(u32 offset, u8 width, u32 value) {
    apu_push_store(1, offset, width, value);
    apu_sync_stores();
    update_aci_irq();
}

void core::apu_push_store(u8 kind, u32 offset, u8 width, u32 value) {
    auto &t = apu_host.thread;
    t.queued_stores++;
    while (t.store_head - t.store_tail.load(std::memory_order_acquire) >= t.stores.size() &&
          !t.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
        serve_request(*this);
        relax();
    }
    t.stores[t.store_head % t.stores.size()] = {offset, value, width, kind};
    ++t.store_head;
    if (kind || !apu_store_reads_back(offset)) t.store_effect_head = t.store_head;
    t.store_published.store(t.store_head, std::memory_order_release);
    apu_kick();
}

bool core::apu_store_async(u32 offset, u8 width, u32 value) {
    auto &t = apu_host.thread;
    if (offset == APU::reg::interrupt_status || offset == APU::reg::interrupt_enable) {
        if (!apu.write(offset, width, value)) return false;
        lpc.set_device_irq(irq_source::apu, apu.irq());
        return true;
    }
    // Only the CPU reads this one back, nothing runs on it, and a driver read-modifies-writes it about 300 times a second.
    if (offset == APU::reg::boot_control_1510) return apu.write(offset, width, value);
    if (offset >= 0x20000 && offset < 0x22000) {
        if (apu_stores_with_effects_pending()) apu_sync_stores();
        if (__atomic_load_n(&apu.front_end.count, __ATOMIC_ACQUIRE) >= APU::FE::core::ring - 1) {
            const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
            const u64 give_up = began ? began + dynamic.host.counter_hz / 10 : 0;
            while (__atomic_load_n(&apu.front_end.count, __ATOMIC_ACQUIRE) >= APU::FE::core::ring - 1 && !t.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
                if (give_up && dynamic.host.counter() >= give_up) break;
                serve_request(*this);
                relax();
            }
        }
        if (!apu.write(offset, width, value)) return false;
        t.fe_deepest = std::max(t.fe_deepest, __atomic_load_n(&apu.front_end.count, __ATOMIC_RELAXED));
        apu_kick();
        return true;
    }
    // A driver halts the front end to edit the voice lists in RAM.
    if (offset == APU::reg::fe_control && (value & APU::reg::fe_method_mode) == APU::reg::fe_halted) {
        apu_sync_stores();
        apu_sync_front_end();
        if (!apu.write(offset, width, value)) return false;
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (t.walking.load(std::memory_order_seq_cst)) {
            t.halt_waits++;
            const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
            while (t.walking.load(std::memory_order_seq_cst) && !t.quit.load(std::memory_order_relaxed) && !apu_stopped()) {
                serve_request(*this);
                relax();
            }
            if (began) t.halt_wait_ticks += dynamic.host.counter() - began;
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
    auto &t = apu_host.thread;
    t.service_at = at;
    const u32 pass = __atomic_load_n(&apu.front_end.count, __ATOMIC_ACQUIRE);
    const u32 published = t.store_published.load(std::memory_order_acquire);
    for (u32 tail = t.store_tail.load(std::memory_order_relaxed); tail != published;) {
        const auto s = t.stores[tail % t.stores.size()];
        if (s.kind) {
            if (!aci.write(s.offset, s.width, s.value) || !service_aci())
                apu_fail(access_kind::memory_write, aci_pci.bars[2] + s.offset, s.value, s.width);
        } else if (!apu.write(s.offset, s.width, s.value) || !service_apu())
            apu_fail(access_kind::memory_write, apu_pci.memory_bar + s.offset, s.value, s.width);
        t.store_tail.store(++tail, std::memory_order_release);
    }
    auto &fe = apu.front_end;
    const bool walk_on = fe.idle_walk && !(__atomic_load_n(&fe.control, __ATOMIC_ACQUIRE) & APU::reg::fe_method_mode);
    if (pass || walk_on) {
        t.walking.store(true, std::memory_order_seq_cst);
        fe.drain_limit = pass;
        front_end_pass();
        fe.drain_limit = ~0u;
        t.walking.store(false, std::memory_order_release);
    }
}

void core::apu_set_async(bool on) {
    auto &t = apu_host.thread;
    if (!t.enabled || on == t.async.load(std::memory_order_relaxed)) return;
    if (!on) {
        cpu.native_device_getter(0, nullptr, 0, 0);
        apu_sync_stores();
    }
    lock_apu();
    lock_apu_state();
    t.async.store(on, std::memory_order_release);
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
    auto &t = apu_host.thread;
    const u32 head = t.code_store_head.load(std::memory_order_relaxed);
    if (head - t.code_store_tail.load(std::memory_order_acquire) >= t.code_stores.size()) return false;
    t.code_stores[head % t.code_stores.size()] = {physical, bytes};
    t.code_store_head.store(head + 1, std::memory_order_release);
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
    if (!on_apu_thread()) {
        fail(kind, address, value, width);
        return;
    }
    if (apu_host.thread.failed.load(std::memory_order_relaxed)) return;
    apu_host.thread.failure = {kind, address, value, width};
    apu_host.thread.failed.store(true, std::memory_order_release);
}
}
