#include "xbox.h"
#include "component/cpu/x86/host_mmu/ram_watch.h"
#include "helpers/stall_watch.h"
#if defined(__linux__)
#include <pthread.h>
#endif
#include "helpers/render_census.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include "helpers/test_env.h"
#if defined(__x86_64__) || defined(_M_X64)
#include <immintrin.h>
#endif

namespace XBOX {
// Both configuration mechanism #1 and PBUS use the same PCI state.
// The MMIO alias is independent of CF8 and retains all normal mapping effects.
bool core::gpu_config_read(u8 offset, u32 &value) {
    switch (offset) {
        case 0x44: value = 0x00200002; return true;
        case 0x48: value = AGP::port::status(true); return true;
        case 0x4c: value = gpu_agp.command; return true;
        default: return gpu_pci.read(offset, value);
    }
}
bool core::gpu_config_write(u8 offset, u32 value, u32 mask) {
    switch (offset) {
        case 0x44: case 0x48: return true;
        case 0x4c: return gpu_agp.write(true, value, mask);
        default: {
            const u32 command = gpu_pci.command, ram = gpu_pci.ram_bar, mmio = gpu_pci.mmio_bar;
            if (!gpu_pci.write(offset, value, mask, ram_size)) return false;
            if (((command ^ gpu_pci.command) & 2) || ram != gpu_pci.ram_bar || mmio != gpu_pci.mmio_bar)
                cpu.physical_decode_changed();
            return true;
        }
    }
}
namespace {
bool config_window(u32 offset) {
    return offset >= NVxx::regs::PBUS_PCI_BASE && offset < NVxx::regs::PBUS_PCI_END;
}
bool config_lane(u32 offset, u8 width) {
    return (width == 1 || width == 2 || width == 4) && (offset & 3) + width <= 4;
}
}
void core::bind_gpu_port() {
    auto &p = gpu.port;
    p.context = this;
    p.memory = [](void *b) { return static_cast<core *>(b)->ram_data(); };
    p.host_memory = [](void *b) { return static_cast<core *>(b)->host_ram_data(); };
    p.backing_address = [](void *b, u32 address) {
        return static_cast<core *>(b)->ram_backing_address(address);
    };
    p.coherent_write = [](void *b, u32 offset, const void *data, u32 size) {
        static_cast<core *>(b)->gpu_coherent_write(offset, data, size);
    };
    // The NV2A is the Xbox's memory controller: a DMA object's PCI or AGP target addresses the
    // same shared RAM as a local one.
    p.dma_memory = [](void *b, const NVxx::dma_address &at, u32 size) -> const u8 * {
        auto &board = *static_cast<core *>(b);
        const u32 offset = board.ram_backing_address(at.address);
        return static_cast<u64>(offset) + size <= board.ram_size ? board.ram_data() + offset : nullptr;
    };
    p.dma_write = [](void *b, const NVxx::dma_address &at, const void *data, u32 size) {
        auto &board = *static_cast<core *>(b);
        const u32 offset = board.ram_backing_address(at.address);
        if (static_cast<u64>(offset) + size > board.ram_size) return false;
        board.gpu_coherent_write(offset, data, size);
        return true;
    };
    p.system_alias = [](void *b, const NVxx::dma_address &at, u32 size, u32 &offset) {
        auto &board = *static_cast<core *>(b);
        offset = board.ram_backing_address(at.address);
        return static_cast<u64>(offset) + size <= board.ram_size;
    };
    // Raster status: 525 lines and 480 shown for the SD modes and 480p, 750 and 720 for 720p. The
    // vblank latches as the beam leaves the last line shown; the lines after it are the blank.
    p.beam = [](void *b, u32 &line, bool &vblank) {
        const auto &board = *static_cast<const core *>(b);
        constexpr u64 period = timing_hz / 60;
        const auto &fp = board.gpu.fp;
        const bool programmed = fp.vdisplay_end && fp.vtotal > fp.vdisplay_end && fp.vtotal < 0x1000;
        const u32 lines = programmed ? fp.vtotal + 1 : 525, visible = programmed ? fp.vdisplay_end + 1 : 480;
        const u64 next = board.gpu_vblank_at ? board.gpu_vblank_at : period, now = board.now();
        const u64 since = now >= next ? (now - next) % period : period - std::min(period, next - now);
        line = (visible + static_cast<u32>(static_cast<unsigned __int128>(since) * lines / period)) % lines;
        vblank = line >= visible;
        return true;
    };
    p.renderer_wait = [](void *b) {
        auto &board = *static_cast<core *>(b);
        if (!board.dynamic.enabled) {
            board.gpu.finish_renderer();
            board.gpu_renderer_poll_at = board.now();
            board.schedule_deadline(board.gpu_renderer_poll_at);
            board.cpu.refresh_scheduler_deadline();
            return;
        }
        if (board.gpu_renderer_poll_at) return;
        const i32 woken = board.dynamic.host.wake ? board.gpu.request_renderer_wake(board.dynamic.host.wake) : -1;
        const u64 ns = woken > 0 ? renderer_fallback_ns : renderer_poll_ns;
        board.gpu_renderer_poll_at = board.now() + timing_hz / 1'000'000 * (ns / 1000);
        board.schedule_deadline(board.gpu_renderer_poll_at);
        board.cpu.refresh_scheduler_deadline();
    };
    p.pending_published = [](void *b) {
        auto &board = *static_cast<core *>(b);
        if (!board.recompute_pending_cpu()) return;
        board.cpu.pending_ram_changed();
        X86::host_mmu::revoke_pending_ram(board.pending_joined_begin, board.pending_joined_end, board.pending_cpu_joined,
                                        &board.pending_cpu_joined_writes);
    };
    // The Xbox's D3D waits for the GPU through fences: the reference count, semaphores, notifies;
    // never the pusher's state.
    p.wait_for_idle_holds = false;
    p.fenced_reports = true;
    // Its Direct3D patches fences it believes unmet.
    p.lapped_fences_release = true;
    p.fence_work_begin = [](void *b) -> u64 {
        const auto &board = *static_cast<const core *>(b);
        return board.dynamic.enabled && board.dynamic.live ? board.dynamic.host.counter() : 0;
    };
    p.fence_work_end = [](void *b, u64 began) { static_cast<core *>(b)->dynamic_charge(began); };
#if XBOX_BOOT_DIAG
    p.method_observed = [](void *b, u32 subchannel, u32 method, u32 parameter, bool implemented) {
        const auto &sf = static_cast<core *>(b)->gpu.pgraph.surface;
        if (method == 0x0214) {
            static std::array<u32, 32> seen_zeta{};
            bool seen = false;
            for (u32 value : seen_zeta) if (value == parameter) { seen = true; break; }
            if (!seen) for (u32 &value : seen_zeta) if (!value) { value = parameter; std::printf("PG_ZETA_BIND off=%08x color=%08x fmt=%08x pitch=%u/%u clip=%ux%u\n", parameter, sf.color_offset, sf.format, sf.pitch, sf.zeta_pitch, sf.clip_w, sf.clip_h); break; }
        }
        if (implemented) return;
        static std::array<bool, 0x2000> method_seen{};
        if (!method_seen[method & 0x1fff]) {
            method_seen[method & 0x1fff] = true;
            std::printf("PG_UNIMPL method=%04x param=%08x sub=%u\n", method, parameter, subchannel);
        }
    };
    p.command_fault = [](void *b, const NVxx::pusher_fault &f) {
        auto &fault = static_cast<core *>(b)->gpu_command_fault;
        if (!fault.valid) fault = {f.instance, f.object, f.limit, f.frame, f.address, f.get, f.put, f.word, true};
    };
#endif
}
// The kernel never points the GPU at paging structures.
void core::gpu_coherent_write(u32 offset, const void *data, u32 size) {
    if (NVxx::core::on_pull_job) { // TEMP: a settle on the job: the RAM's watchers are the CPU thread's
        auto &j = pull_job;
        j.request_bytes.assign(static_cast<const u8 *>(data), static_cast<const u8 *>(data) + size);
        j.request_slot = {offset, size};
        j.stores++;
        j.request.store(true, std::memory_order_release);
        if (dynamic.host.wake) dynamic.host.wake();
        while (j.request.load(std::memory_order_acquire) && !j.quit.load(std::memory_order_relaxed)) std::this_thread::yield();
        return;
    }
    X86::host_mmu::device_write(*this, offset, data, size, X86::host_mmu::ram_writer::gpu);
}
// TEMP XBOX_PULL_JOB: a flip's pull off the CPU's thread (docs: the census found the CPU touches little
// while one would run: PFB's write-back fence, PUT, GET, the vblank handler's registers).
void core::start_pull_job() {
    const char *v = test_env("XBOX_PULL_JOB");
    if (!v || !*v || *v == '0' || !dynamic.enabled || dynamic.paced || pull_job.on) return;
    pull_job.on = true;
    gpu.pull_job_mode = *v == '1' ? 1 : 2;
    pull_job.quit.store(false, std::memory_order_relaxed);
    pull_job.state.store(0, std::memory_order_relaxed);
    pull_job.worker = std::thread([this] { pull_job_main(); });
    std::fprintf(stderr, "[pull-job] a flip's pull runs off the CPU's thread\n");
}
void core::stop_pull_job() {
    { // TEMP
        static const char *const names[13]{"job running", "job done, not taken", "CPU pulling", "no work", "stopped job to resume", "held: flip", "held: renderer", "PGRAPH interrupt pending", "PGRAPH FIFO off", "software method", "driver stall", "DMA error", "work, nothing pulling"};
        u64 all = 0; for (u64 t : pull_stall.ticks) all += t;
        if (all) for (u32 n = 0; n < 13; ++n) if (pull_stall.ticks[n]) std::fprintf(stderr, "[pull-stall] %-26s %5.1f%% %.0f ms\n", names[n], 100.0 * static_cast<f64>(pull_stall.ticks[n]) / static_cast<f64>(all), static_cast<f64>(pull_stall.ticks[n]) * 1e3 / static_cast<f64>(timing_hz));
    }

    if (!pull_job.worker.joinable()) return;
    pull_job_wait(~0u);
    pull_job.quit.store(true, std::memory_order_release);
    { std::lock_guard hold(pull_job.lock); }
    pull_job.wake.notify_all();
    pull_job.worker.join();
    pull_job.on = false;
    gpu.pull_job_mode = 0;
    const auto &j = pull_job;
    const f64 ms = dynamic.host.counter_hz ? 1e3 / static_cast<f64>(dynamic.host.counter_hz) : 0.0;
    std::fprintf(stderr, "[pull-job] runs %llu, running %.0f ms, CPU waited %llu times %.1f ms, finishing %.1f ms, stores asked %llu, free accesses %llu\n",
                 static_cast<unsigned long long>(j.runs), static_cast<f64>(j.run_ticks) * ms, static_cast<unsigned long long>(j.waits), static_cast<f64>(j.wait_ticks) * ms, static_cast<f64>(j.finish_ticks) * ms,
                 static_cast<unsigned long long>(j.stores), static_cast<unsigned long long>(j.free_accesses));
    { // TEMP: where the GPU stood at the end, for a guest that locked up waiting on it
        const auto &f = gpu.pfifo.cache;
        std::fprintf(stderr, "[pull-job] at the end: state=%u resume=%d deferred=%d get=%08x put=%08x dma_state=%08x status=%08x pull0=%08x push0=%08x push1=%08x caches=%08x dma_push=%08x held=%d requested=%08x accepting=%d intr=%08x pmc=%08x waiting=%d poll_at=%llu now=%llu completions=%zu\n",
                     j.state.load(), static_cast<i32>(j.resume), static_cast<i32>(gpu.pull_deferred), f.dma_get, f.dma_put, f.dma_state, f.status, f.pull0, f.push0, f.push1, f.caches, f.dma_push, static_cast<i32>(gpu.pfifo.held), gpu.pfifo.requested,
                     static_cast<i32>(gpu.pgraph.accepting()), gpu.pgraph.pending, static_cast<u32>(gpu.irq()), static_cast<i32>(gpu.renderer_waiting()), static_cast<unsigned long long>(gpu_renderer_poll_at), static_cast<unsigned long long>(master_cycles), gpu.pull_job_completions());
    }
    for (u32 n = 0; n < 2; ++n) { // TEMP
        const auto &row = j.finish_pulls[n];
        std::fprintf(stderr, "[pull-job] pulls on the CPU's thread after a job that %s: %llu, %.1f ms, longest %.2f ms; over 2 ms %llu, %.1f ms\n", n ? "moved words" : "moved nothing", static_cast<unsigned long long>(row.count), static_cast<f64>(row.ticks) * ms, static_cast<f64>(row.longest) * ms, static_cast<unsigned long long>(row.over2ms), static_cast<f64>(row.over2ms_ticks) * ms);
    }
    std::fprintf(stderr, "[pull-job] fence in reach: GET %llu, PUT %llu\n", static_cast<unsigned long long>(j.get_near_fence), static_cast<unsigned long long>(j.put_near_fence));
    std::fprintf(stderr, "[pull-job] hand-overs: CPU's thread %llu, %.1f ms; job %llu, %.1f ms\n", static_cast<unsigned long long>(gpu.flush_calls[0]), static_cast<f64>(gpu.flush_ticks[0]) * ms, static_cast<unsigned long long>(gpu.flush_calls[1]), static_cast<f64>(gpu.flush_ticks[1]) * ms);
    std::fprintf(stderr, "[pull-job] stops: pgraph %llu no-progress %llu channel %llu software %llu notify %llu 2D %llu object %llu REF %llu trap %llu idle %llu flip %llu notifier %llu report %llu semaphore %llu request %llu dry %llu taken back %llu\n", static_cast<unsigned long long>(gpu.pull_job_stops[0]), static_cast<unsigned long long>(j.no_progress),
                 static_cast<unsigned long long>(gpu.pull_job_stops[1]), static_cast<unsigned long long>(gpu.pull_job_stops[2]), static_cast<unsigned long long>(gpu.pull_job_stops[3]),
                 static_cast<unsigned long long>(gpu.pull_job_stops[4]), static_cast<unsigned long long>(gpu.pull_job_stops[5]), static_cast<unsigned long long>(gpu.pull_job_stops[6]),
                 static_cast<unsigned long long>(gpu.pull_job_stops[7]), static_cast<unsigned long long>(gpu.pull_job_stops[8]), static_cast<unsigned long long>(gpu.pull_job_stops[9]),
                 static_cast<unsigned long long>(gpu.pull_job_stops[10]), static_cast<unsigned long long>(gpu.pull_job_stops[11]), static_cast<unsigned long long>(gpu.pull_job_stops[12]),
                 static_cast<unsigned long long>(gpu.pull_job_stops[13]), static_cast<unsigned long long>(gpu.pull_job_stops[14]), static_cast<unsigned long long>(gpu.pull_job_stops[15]));
}
void core::pull_job_main() {
    NVxx::core::on_pull_job = true;
#if defined(__linux__)
    pthread_setname_np(pthread_self(), "pull-job");
#endif
    auto &j = pull_job;
    for (;;) {
        const auto until = std::chrono::steady_clock::now() + std::chrono::microseconds(50);
        while (j.state.load() != 1 && !j.quit.load(std::memory_order_relaxed) && std::chrono::steady_clock::now() < until) {
#if defined(__x86_64__) || defined(_M_X64)
            _mm_pause();
#endif
        }
        if (j.state.load() != 1 && !j.quit.load(std::memory_order_relaxed)) {
            std::unique_lock hold(j.lock);
            j.asleep.store(true);
            j.wake.wait(hold, [&] { return j.quit.load(std::memory_order_relaxed) || j.state.load() == 1; });
            j.asleep.store(false);
        }
        if (j.quit.load(std::memory_order_relaxed)) return;
        j.state.store(2, std::memory_order_release);
        const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
        // TEMP XBOX_LONG_JOB_MS: a job over that long, said with what it did (words, hand-overs, renderer services, where it stopped).
        static const f64 long_job_ms = [] {const char *v=std::getenv("XBOX_LONG_JOB_MS");return v?std::strtod(v,nullptr):0.0; }();
        const u32 get0 = gpu.pfifo.cache.dma_get;
        const u64 mono0 = long_job_ms > 0 ? NVxx::job_wait_now() : 0; // TEMP: CLOCK_MONOTONIC, for perf -k mono
        const u64 hand0 = gpu.flush_calls[1], hand_ticks0 = gpu.flush_ticks[1];
        u64 svc0[8]{}; for (u32 k = 0; k < 8; ++k) svc0[k] = jsm::render_census.service_by_ns[1][k].load(std::memory_order_relaxed);
        const auto stops0 = gpu.pull_job_stops;
        const auto waits0 = std::to_array(NVxx::job_waits); // TEMP
        static const bool job_methods = std::getenv("XBOX_JOB_METHODS") != nullptr; // TEMP: its hash costs the job
        if (long_job_ms > 0 && job_methods) { NVxx::job_methods_on = true; for (auto &r : NVxx::job_methods) r = {}; }
        gpu.pull_job_running.store(true, std::memory_order_release);
        gpu.pfifo_pull();
        gpu.pull_job_running.store(false, std::memory_order_release);
        if (began) j.run_ticks += dynamic.host.counter() - began;
        if (began && long_job_ms > 0) {
            const f64 ms = static_cast<f64>(dynamic.host.counter() - began) * 1e3 / static_cast<f64>(dynamic.host.counter_hz);
            if (ms >= long_job_ms) {
                char svc[160] = ""; size_t at = 0;
                for (u32 k = 0; k < 8; ++k) { const u64 d = jsm::render_census.service_by_ns[1][k].load(std::memory_order_relaxed) - svc0[k]; if (d > 100000) at += static_cast<size_t>(std::snprintf(svc + at, sizeof svc - at, " k%u %.1f", k, d / 1e6)); }
                char stops[160] = ""; size_t st = 0;
                for (u32 k = 0; k < 16; ++k) if (gpu.pull_job_stops[k] != stops0[k]) st += static_cast<size_t>(std::snprintf(stops + st, sizeof stops - st, " s%u+%llu", k, static_cast<unsigned long long>(gpu.pull_job_stops[k] - stops0[k])));
                std::fprintf(stderr, "[long-job-span] %llu %llu\n", static_cast<unsigned long long>(mono0), static_cast<unsigned long long>(NVxx::job_wait_now()));
                std::fprintf(stderr, "[long-job] f%llu %.1f ms: words %u, hand-overs %llu %.1f ms, services ms:%s; stops:%s; get %08x put %08x\n",
                             static_cast<unsigned long long>(frames), ms, (gpu.pfifo.cache.dma_get - get0) / 4, static_cast<unsigned long long>(gpu.flush_calls[1] - hand0),
                             static_cast<f64>(gpu.flush_ticks[1] - hand_ticks0) * 1e3 / static_cast<f64>(dynamic.host.counter_hz), svc, stops, gpu.pfifo.cache.dma_get, gpu.pfifo.cache.dma_put);
                std::fprintf(stderr, "[long-job]   waits: drawn %llu %.1f ms, settle %llu %.1f ms, look %llu %.1f ms\n",
                             static_cast<unsigned long long>(NVxx::job_waits[0].n - waits0[0].n), (NVxx::job_waits[0].ns - waits0[0].ns) / 1e6,
                             static_cast<unsigned long long>(NVxx::job_waits[1].n - waits0[1].n), (NVxx::job_waits[1].ns - waits0[1].ns) / 1e6,
                             static_cast<unsigned long long>(NVxx::job_waits[2].n - waits0[2].n), (NVxx::job_waits[2].ns - waits0[2].ns) / 1e6);
                std::vector<NVxx::job_method_row> rows;
                for (const auto &r : NVxx::job_methods) if (r.words) rows.push_back(r);
                std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.words > b.words; });
                u64 all = 0; for (const auto &r : rows) all += r.words;
                std::fprintf(stderr, "[long-job]   %llu words:", static_cast<unsigned long long>(all));
                for (size_t i = 0; i < rows.size() && i < 8; ++i) std::fprintf(stderr, " %03x:%04x %llu (%llu)", rows[i].key >> 16, rows[i].key & 0xffff, static_cast<unsigned long long>(rows[i].words), static_cast<unsigned long long>(rows[i].runs));
                std::fprintf(stderr, "\n");
            }
        }
        j.runs++;
        j.state.store(3, std::memory_order_release);
        if (dynamic.host.wake) dynamic.host.wake();
    }
}
void core::pull_job_post() {
    auto &j = pull_job;
    j.put_count = 0;
    j.get_at_post = gpu.pfifo.cache.dma_get;
    j.fence_at_post = gpu.pull_job_oldest_fence();
    j.put_step = 0;
    j.state.store(1);
    if (j.asleep.load()) {
        { std::lock_guard hold(j.lock); }
        j.wake.notify_one();
    }
}
void core::pull_job_set_stop() {
    if (!pull_job.on || pull_job.state.load(std::memory_order_acquire) != 0 || gpu.pull_job_mode < 2) return;
    gpu.pull_wants_job = false;
    gpu.pull_stop_for_job = true;
}
void core::pull_job_clear_stop() {
    if (!gpu.pull_stop_for_job) return;
    gpu.pull_stop_for_job = false;
    if (gpu.pull_wants_job) { gpu.pull_wants_job = false; gpu.pull_deferred = true; }
}
void core::pull_for_cpu_then_job(bool job_moved) {
    if (!pull_job.on) { gpu.pfifo_pull(); return; }
    const u32 before = gpu.pfifo.cache.dma_get;
    gpu.pull_stop_for_job = true;
    gpu.pull_wants_job = false;
    gpu.pfifo_pull();
    gpu.pull_stop_for_job = false;
    if (gpu.pull_wants_job) {
        gpu.pull_wants_job = false;
        if (!job_moved && gpu.pfifo.cache.dma_get == before) {
            gpu.pfifo_pull();
            return;
        }
        gpu.pull_deferred = true;
        pull_job_post();
    }
}
void core::pull_job_serve() {
    auto &j = pull_job;
    if (!j.request.load(std::memory_order_acquire)) return;
    X86::host_mmu::device_write(*this, j.request_slot.offset, j.request_bytes.data(), j.request_slot.size, X86::host_mmu::ram_writer::gpu);
    j.request.store(false, std::memory_order_release);
}
void core::pull_job_finish(bool go_on) {
    auto &j = pull_job;
    if (j.state.load(std::memory_order_acquire) != 3) return;
    const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
    j.state.store(0, std::memory_order_relaxed);
    if (gpu.pfifo.cache.dma_get == j.get_at_post) j.no_progress++;
    gpu.pull_deferred = false;
    for (u32 n = 0; n < j.put_count; ++n) gpu.pull_job_guard(j.puts[n].put, j.puts[n].last);
    j.put_count = 0;
    gpu.pull_job_publish();
    gpu.pull_job_take_look();
    if (!go_on) j.resume = true;
    else {
        static const bool old_way = test_env("XBOX_JOB_NOPROGRESS_OLD") != nullptr; // TEMP: the whole backlog on the CPU's thread after a job that moved nothing
        const bool job_moved = gpu.pfifo.cache.dma_get != j.get_at_post;
        const u64 pull_began = dynamic.host.counter ? dynamic.host.counter() : 0; // TEMP
        if (!job_moved && old_way) gpu.pfifo_pull();
        else pull_for_cpu_then_job(job_moved);
        if (pull_began) { // TEMP
            const u64 ticks = dynamic.host.counter() - pull_began;
            auto &row = j.finish_pulls[job_moved];
            row.count++; row.ticks += ticks; row.longest = std::max(row.longest, ticks);
            if (ticks > dynamic.host.counter_hz / 500) { row.over2ms++; row.over2ms_ticks += ticks; }
        }
    }
    const u64 due = gpu_deadline();
    schedule_deadline(due);
    cpu.refresh_scheduler_deadline();
    if (began) j.finish_ticks += dynamic.host.counter() - began;
}
void core::pull_job_wait(u32 offset) {
    auto &j = pull_job;
    if (!j.on || j.state.load(std::memory_order_acquire) == 0) return;
    if (j.state.load(std::memory_order_acquire) != 3) {
        j.waits++;
        const u64 began = dynamic.host.counter ? dynamic.host.counter() : 0;
        gpu.pull_job_stop.store(true, std::memory_order_relaxed);
        while (j.state.load(std::memory_order_acquire) != 3) {
            pull_job_serve();
#if defined(__x86_64__) || defined(_M_X64)
            _mm_pause();
#elif defined(__aarch64__)
            __asm__ __volatile__("yield");
#endif
        }
        gpu.pull_job_stop.store(false, std::memory_order_relaxed);
        if (began) j.wait_ticks += dynamic.host.counter() - began;
    }
    pull_job_finish(false);
}
bool core::pull_job_needs_quiet(u32 offset, bool write) const {
    namespace r = NVxx::regs;
    if (offset == r::PFB_WBC) return false;
    if (offset >= 0x2000 && offset < 0x4000) return true; // PFIFO
    if (offset >= r::PGRAPH && offset < r::PGRAPH + r::pgraph_bytes) return true;
    if (offset >= r::PRAMIN && offset < r::PRAMIN + r::instance_bytes) return true;
    if (offset >= r::NV_USER) return true;
    if (write && (offset & r::block_mask) == r::PFB) return true; // protection, tiling
    if (write && (offset & r::block_mask) == r::PMC && offset != r::PMC + 0x100 && offset != r::PMC + 0x140) return true; // an engine's enable
    return false;
}
bool core::pull_job_free_get(u32 &value) {
    if (gpu.pfifo.cache.push1 & 0x1f) return false;
    if (!gpu.pull_job_fence_out_of_reach(pull_job.fence_at_post, gpu.pfifo.cache.dma_put, pull_job.put_step)) {
        pull_job.get_near_fence++;
        return false;
    }
    value = gpu.pull_job_told_get();
    pull_job.free_accesses++;
    return true;
}
bool core::pull_job_free_put(u32 value) {
    auto &j = pull_job;
    if ((gpu.pfifo.cache.push1 & 0x1f) || (value & ~0x1ffffffcu) || j.put_count >= j.puts.size()) return false;
    auto &f = gpu.pfifo.cache;
    const u32 step = std::max(j.put_step, gpu.pull_job_put_step(value, f.dma_put));
    if (!gpu.pull_job_fence_out_of_reach(j.fence_at_post, value, step)) {
        j.put_near_fence++;
        return false;
    }
    j.put_step = step;
    gpu.pull_job_note_put(value, f.dma_put);
    j.puts[j.put_count++] = {value, f.dma_put};
    __atomic_store_n(&f.dma_put, value, __ATOMIC_RELEASE);
    j.free_accesses++;
    return true;
}
void core::note_pull_stall(u64 now) { // TEMP: where the pull stood since the last look, in board time
    auto &c = pull_stall;
    const u64 dt = now > c.last ? now - c.last : 0;
    c.last = now;
    if (!c.from) { const char *v = std::getenv("XBOX_PULL_STALL_FROM"); c.from = v ? std::strtoull(v, nullptr, 10) : ~static_cast<u64>(0); }
    if (frames < c.from) return;
    const auto &f = gpu.pfifo.cache;
    u32 why;
    if (pull_job_busy()) why = pull_job.state.load(std::memory_order_relaxed) == 3 ? 1 : 0;
    else if (f.dma_get == f.dma_put) why = 3;
    else if (pull_job.resume) why = 4;
    else if (gpu.pfifo.held) why = gpu.pgraph.flip_stalled() ? 5 : 6;
    else if (gpu.pgraph.pending) why = 7;
    else if (!(gpu.pgraph.fifo_access & 1)) why = 8;
    else if (f.pull0 & 0x100) why = 9;
    else if (f.status & 0x10) why = 10;
    else if (f.dma_state & 0xe0000000u) why = 11;
    else why = 12;
    c.ticks[why] += dt;
}
void core::advance_gpu(u64 now) {
    note_pull_stall(now); // TEMP
    if (pull_job_busy()) { // TEMP
        pull_job_serve();
        { const jsm::stall::scope timed("the pull job's end, the CPU's pull after it"); pull_job_finish(); }
        if (pull_job_busy()) {
            const jsm::stall::scope timed("waiting for the pull job");
            if (!gpu_vblank_at || gpu_vblank_at <= now) pull_job_wait(~1u);
            else if (gpu_renderer_poll_at && gpu_renderer_poll_at <= now) pull_job_wait(~2u);
            else {
                gpu.ptimer.advance(now, gpu.timer_clock_hz(), timing_hz);
                set_device_irq(irq_source::gpu, gpu.irq());
                return;
            }
        }
    }
    gpu.ptimer.advance(now, gpu.timer_clock_hz(), timing_hz);
    // Free-running 60 Hz scanout: latch the vblank source every frame. Masking does not stop the latch.
    if (!gpu_vblank_at) gpu_vblank_at = timing_hz / 60;
    const bool sealed = dynamic.enabled && gpu.renderer_displays();
    bool vblanked = false;
    while (gpu_vblank_at <= now) {
        if (gpu.title_paces_flips) keep_title_flip_interval();
        gpu.vblank(!sealed);
        vblanked = true;
        gpu_vblank_at += timing_hz / 60;
    }
    if (gpu_pull_due && gpu_pull_due <= now) { gpu_pull_due = 0; deferred_at_due++; deferred_missed++; gpu.take_deferred_pull(); } // TEMP
    if (gpu.present_waiting && !gpu.present_go) {
        if (!gpu.present_interval) gpu_present_at = now;
        else if (!gpu_present_at && gpu.vblank_count() >= gpu.present_due) gpu_present_at = now + timing_hz / 960;
    }
    if (gpu_present_at && gpu_present_at <= now) {
        gpu_present_at = 0;
        if (gpu.present_waiting) {
            gpu.present_go = true;
            const jsm::stall::scope timed("the CPU's pull, a limited Present let go");
            pull_for_cpu_then_job();
        }
    }
    if (sealed && (vblanked || gpu.display_due())) { const jsm::stall::scope timed("display seal"); gpu.seal_display(scanned_geometry()); }
    if (gpu_renderer_poll_at && (gpu_renderer_poll_at <= now || gpu.renderer_wake_due())) {
        gpu_renderer_poll_at = 0;
        gpu.renderer_wake_job = 0;
        { const jsm::stall::scope timed("renderer completions"); gpu.advance_renderer(); }
        { const jsm::stall::scope timed("the CPU's pull after a renderer look"); pull_for_cpu_then_job(); } // TEMP: gpu.pfifo_pull() without a job
        if (gpu.renderer_waiting()) { const jsm::stall::scope timed("waiting for the renderer"); gpu.port.renderer_wait(this); }
    }
    if (pull_job.resume && !pull_job_busy()) { // TEMP
        pull_job.resume = false;
        const jsm::stall::scope timed("the CPU's pull, the job resumed");
        pull_for_cpu_then_job();
    }
    set_device_irq(irq_source::gpu, gpu.irq());
}
u64 core::gpu_deadline() const {
    const u64 ptimer = gpu.ptimer.deadline(gpu.timer_clock_hz(), timing_hz);
    u64 due = std::min(ptimer, gpu_vblank_at ? gpu_vblank_at : timing_hz / 60);
    if (gpu_pull_due) due = std::min(due, gpu_pull_due); // TEMP
    if (gpu_present_at) due = std::min(due, gpu_present_at);
    // TEMP: a job the CPU's access stopped goes back at once. Left to the next device event, a CPU spinning on a fence in
    // RAM (Conker's IsBusy, about 40 traps' stops a frame's worth) touched no device, and the pull it waits on sat stopped.
    if (pull_job.resume && !pull_job_busy()) return std::min(due, master_cycles);
    // TEMP: and a job that has ended is taken at once: its wake only stops the CPU if something is due. Half of Conker's
    // heavy scene went by with the job done and untaken, the CPU spinning on a fence behind it (21 flips against 30).
    if (pull_job.on && pull_job.state.load(std::memory_order_acquire) == 3) return std::min(due, master_cycles);
    if (gpu_renderer_poll_at && !pull_job_busy() && gpu.renderer_wake_due()) return std::min(due, master_cycles);
    return gpu_renderer_poll_at ? std::min(due, gpu_renderer_poll_at) : due;
}
bool core::recompute_pending_cpu() {
    const auto &h = gpu.host;
    u64 begin = ~static_cast<u64>(0), end = 0;
    const auto span = [&](u64 from, u64 to) { if (from<to){begin=std::min(begin,from);end=std::max(end,to);} };
    span(h.store_begin, h.store_end);
    span(h.recorded_writes.begin, h.recorded_writes.end);
    span(h.recorded_reads.begin, h.recorded_reads.end);
    span(h.report_pages.begin, h.report_pages.end);
    const size_t words = static_cast<size_t>((static_cast<u64>(gpu.memory_size) + (static_cast<u64>(64) << 12) - 1) >> 18);
    pending_cpu_previous = pending_cpu_pages;
    if (pending_cpu_previous.size() != words) pending_cpu_previous.assign(words, 0);
    pending_cpu_pages.assign(words, 0);
    if (begin >= end) {
        pending_cpu_begin = pending_cpu_end = 0;
        pending_read_pages.assign(words, 0);
        pending_read_begin = pending_read_end = 0;
        return false;
    }
    const auto merge = [&](const std::vector<u64> &bits, u64 from, u64 to) {
        if (from >= to) return;
        if (bits.empty()) {
            const u64 last = std::min<u64>((to - 1) >> 12, words * 64 - 1);
            for (u64 page = from >> 12; page <= last; ++page) pending_cpu_pages[page >> 6] |= static_cast<u64>(1) << (page & 63);
            return;
        }
        for (size_t n = 0; n < std::min(words, bits.size()); ++n) pending_cpu_pages[n] |= bits[n];
    };
    merge(h.store_pages, h.store_begin, h.store_end);
    merge(h.recorded_writes.bits, h.recorded_writes.begin, h.recorded_writes.end);
    merge(h.report_pages.bits, h.report_pages.begin, h.report_pages.end);
    pending_read_previous.swap(pending_read_pages);
    if (pending_read_previous.size() != words) pending_read_previous.assign(words, 0);
    pending_read_pages = pending_cpu_pages;
    {
        u64 rb = ~static_cast<u64>(0), re = 0;
        const auto read_span = [&](u64 from, u64 to) { if (from<to){rb=std::min(rb,from);re=std::max(re,to);} };
        read_span(h.store_begin, h.store_end);
        read_span(h.recorded_writes.begin, h.recorded_writes.end);
        read_span(h.report_pages.begin, h.report_pages.end);
        pending_read_begin = rb < re ? static_cast<u32>(std::min<u64>(rb, 0xffffffffu)) : 0;
        pending_read_end = rb < re ? static_cast<u32>(std::min<u64>(re, 0xffffffffu)) : 0;
    }
    merge(h.recorded_reads.bits, h.recorded_reads.begin, h.recorded_reads.end);
    pending_cpu_begin = static_cast<u32>(std::min<u64>(begin, 0xffffffffu));
    pending_cpu_end = static_cast<u32>(std::min<u64>(end, 0xffffffffu));
    pending_cpu_joined.assign(words, 0);
    pending_cpu_joined_writes.assign(words, 0);
    size_t first = words, last = 0;
    for (size_t n = begin >> 18; n < words && n <= (end - 1) >> 18; ++n) {
        const u64 reads = pending_read_pages[n] & ~pending_read_previous[n];
        const u64 writes = pending_cpu_pages[n] & ~pending_cpu_previous[n] & ~pending_read_pages[n];
        if (!(reads | writes)) continue;
        pending_cpu_joined[n] = reads;
        pending_cpu_joined_writes[n] = writes;
        first = std::min(first, n);
        last = n;
    }
    if (first == words) return false;
    pending_joined_begin = static_cast<u32>(first << 18);
    pending_joined_end = static_cast<u32>(std::min<u64>(static_cast<u64>(last + 1) << 18, 0xffffffffu));
    return true;
}
bool core::settle_pending_ram_now(u32 physical, u32 bytes, bool write, NVxx::core::report_access reports) {
    pull_job_wait(~3u); // TEMP
    const jsm::stall::scope timed("GPU hand-over (settle, page)", physical >> 12);
    if (settle_census.enabled) [[unlikely]] {
        const auto &h = gpu.host;
        settle_census_t::key_t key{physical >> 12, static_cast<u8>(write), 0, 0, 0, static_cast<u8>(h.store_pages.empty())};
        key.in_store = physical < h.store_end && physical + bytes > h.store_begin && gpu.stores_pending(physical, physical + bytes);
        key.in_rw = h.recorded_writes.overlaps(physical, static_cast<u64>(physical) + bytes);
        key.in_rr = h.recorded_reads.overlaps(physical, static_cast<u64>(physical) + bytes);
        key.rr_bytes = h.recorded_reads.touches(physical, static_cast<u64>(physical) + bytes);
        const auto t0 = std::chrono::steady_clock::now();
        gpu.hand_over_for(physical, static_cast<u64>(physical) + bytes, write);
        gpu.settle_memory(physical, physical + bytes);
        gpu.settle_reports(physical, static_cast<u64>(physical) + bytes, reports);
        const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        settle_census.pending++; settle_census.ns += ns;
        auto it = std::find_if(settle_census.rows.begin(), settle_census.rows.end(), [&](const auto &r) { return r.key == key; });
        if (it == settle_census.rows.end()) { settle_census.rows.push_back({key, 0, 0, 0, cpu.regs.EIP}); it = settle_census.rows.end() - 1; }
        it->count++; it->ns += ns; it->waited += ns > 50000;
        auto e = std::find_if(settle_census.eips.begin(), settle_census.eips.end(), [&](const auto &r) { return r.first == cpu.regs.EIP; });
        if (e == settle_census.eips.end()) settle_census.eips.push_back({cpu.regs.EIP, 1}); else e->second++;
        return true;
    }
    gpu.hand_over_for(physical, static_cast<u64>(physical) + bytes, write);
    gpu.settle_memory(physical, physical + bytes);
    gpu.settle_reports(physical, static_cast<u64>(physical) + bytes, reports);
    return true;
}
void core::report_settle_census() const {
    if (eip_census.enabled) {
        auto rows = eip_census.table;
        std::erase_if(rows, [](const auto &e) { return !e.second; });
        std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        u64 total = 0;
        for (const auto &e : rows) total += e.second;
        fprintf(stderr, "[xbox-eip] %llu samples, %zu blocks (0: board C, 1: other generated code)\n", static_cast<unsigned long long>(total), rows.size());
        size_t top = 40;
        if (const char *v = std::getenv("XBOX_EIP_CENSUS_TOP")) top = std::strtoull(v, nullptr, 10);
        if (!top) top = rows.size();
        for (size_t n = 0; n < rows.size() && n < top; ++n)
            fprintf(stderr, "[xbox-eip]   %08x %6.2f%% %llu\n", rows[n].first, 100.0 * rows[n].second / total, static_cast<unsigned long long>(rows[n].second));
        if (eip_census.started) {
            const auto now = cpu.native_debug(), &was = eip_census.start;
            const f64 s = (std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch()) .count() - eip_census.start_ns) / 1e9;
            const auto rate = [&](u64 a, u64 b) { return s > 0 ? static_cast<f64>(a - b) / s : 0.0; };
            fprintf(stderr, "[xbox-eip] x86 tier over %.1f s: entries native %.0f/s ci %.0f/s, compiles %.0f/s, "
                "ci-resumes %.0f/s, guard->sibling %.0f/s, guard->rebound %.0f/s, guard->copied %.0f/s, boundary calls %.0f/s, "
                "service calls %.0f/s, yield exits %.0f/s, fpu demotions %.0f/s\n", s,
                rate(now.entries_native, was.entries_native), rate(now.entries_ci, was.entries_ci),
                rate(now.compiles, was.compiles), rate(now.indexed_ci_resumes, was.indexed_ci_resumes),
                rate(now.guard_sibling_jumps, was.guard_sibling_jumps),
                rate(now.guard_rebound_resumes, was.guard_rebound_resumes),
                rate(now.guard_copied_resumes, was.guard_copied_resumes),
                rate(now.boundary_calls, was.boundary_calls), rate(now.service_calls, was.service_calls),
                rate(now.resolver_yield_exits, was.resolver_yield_exits),
                rate(now.fpu_demotions, was.fpu_demotions));
            fprintf(stderr, "[xbox-eip] sse over %.1f s: v128 cells compiled %llu, runs compiled %llu (%llu cells), "
                "run fallbacks %.0f/s, exact promotions %llu\n", s, static_cast<unsigned long long>(now.v128_cells - was.v128_cells),
                static_cast<unsigned long long>(now.sse_runs - was.sse_runs), static_cast<unsigned long long>(now.sse_run_cells - was.sse_run_cells),
                rate(now.sse_run_fallbacks, was.sse_run_fallbacks),
                static_cast<unsigned long long>(now.sse_exact_promotions - was.sse_exact_promotions));
        }
    }
    if (!settle_census.enabled) return;
    auto rows = settle_census.rows;
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.ns > b.ns; });
    fprintf(stderr, "[xbox-settle] calls=%llu pending=%llu total=%.1f ms distinct-pages=%zu\n",
        static_cast<unsigned long long>(settle_census.calls), static_cast<unsigned long long>(settle_census.pending), settle_census.ns / 1e6, rows.size());
    size_t n = 0;
    for (const auto &r : rows) {
        if (n++ >= 24) break;
        fprintf(stderr, "[xbox-settle]   page %05x000 %s store=%u rw=%u rr=%u rr-bytes=%u span-only=%u: %llu calls %.1f ms (waited>50us: %llu) first-eip=%08x\n",
            r.key.page, r.key.write ? "W" : "R", r.key.in_store, r.key.in_rw, r.key.in_rr, r.key.rr_bytes, r.key.span_only,
            static_cast<unsigned long long>(r.count), r.ns / 1e6, static_cast<unsigned long long>(r.waited), r.eip);
    }
    auto eips = settle_census.eips;
    std::sort(eips.begin(), eips.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    n = 0;
    for (const auto &e : eips) {
        if (n++ >= 12) break;
        fprintf(stderr, "[xbox-settle]   eip %08x: %llu settles\n", e.first, static_cast<unsigned long long>(e.second));
    }
}
void core::scan_out() {
    const auto s = scanned_geometry();
    auto &display = pios.display.display;
    u32 *out = picture_for(s);
    if (gpu.renderer_displays() && gpu.show_frame(s, exact_frame_output, out, display.pixelometry.cols.max_visible,
                                                 display.cur_output_width, display.cur_output_height)) return;
    gpu.settle_memory(s.start, static_cast<u32>(std::min<u64>(static_cast<u64>(s.start) + static_cast<u64>(s.pitch) * s.height, 0xffffffffu)));
    compose_scanout(s);
}
NVxx::scanout_geometry core::scanned_geometry() const {
    auto s = gpu.scanout();
    s.width = std::min(s.width, max_picture_width);
    s.height = std::min(s.height, max_picture_height);
    return s;
}
u32 *core::picture_for(const NVxx::scanout_geometry &s) {
    auto &display = pios.display.display;
    // A CRTC not yet programmed: its power-on registers give 8x1; the Xbox's modes are 640x480
    // and up.
    if (s.width >= 320 && s.height >= 240 && (s.width != display.cur_output_width || s.height != display.cur_output_height)) {
        display.set_visible_area(s.width, s.height);
        display.cur_output_width = s.width;
        display.cur_output_height = s.height;
        std::fprintf(stderr, "[xbox] picture now %ux%u (frame %llu)\n", s.width, s.height, static_cast<unsigned long long>(frames));
        update_display_aspect();
    }
    return static_cast<u32 *>(display.output[display.active_draw_buffer]);
}
void core::display_frame() {
    const auto s = scanned_geometry();
    auto &display = pios.display.display;
    u32 *out = picture_for(s);
    if (gpu.renderer_displays() &&
       gpu.take_display(out, display.pixelometry.cols.max_visible, display.cur_output_width, display.cur_output_height))
        return;
    compose_scanout(s);
}
void core::compose_scanout(const NVxx::scanout_geometry &s) {
    auto &display = pios.display.display;
    u32 *out = static_cast<u32 *>(display.output[display.active_draw_buffer]);
    const u32 width = display.cur_output_width, height = display.cur_output_height;
    const u32 stride = display.pixelometry.cols.max_visible;
    for (u32 y = 0; y < height; ++y) std::fill_n(out + static_cast<size_t>(y) * stride, width, 0xff000000u);
    if (!s.width || !s.height || !s.pitch) return;
    if (!gpu.host.renderer.present || !gpu.host.renderer.present(gpu.host.renderer.context, s.start, s.pitch, width, height, out, stride))
        scan_ram(s, out, stride, width, height);
    if (gpu.pvideo.shown >= 0) {
        const auto &bank = gpu.pvideo.buffers[gpu.pvideo.shown];
        const u64 source = static_cast<u64>(bank.base) + bank.offset;
        const u64 bytes = static_cast<u64>(bank.format & 0x1fff) * ((bank.size_in >> 16) & 0x7ff);
        gpu.settle_memory(static_cast<u32>(std::min<u64>(source, 0xffffffffu)), static_cast<u32>(std::min<u64>(source + bytes, 0xffffffffu)));
        gpu.pvideo.composite({ram_data(), ram_size, out, stride, width, height});
    }
    // The DAC's gamma ramp over all of it.
    std::array<u8, 768> ramp;
    if (!gpu.display_ramp(ramp)) return;
    for (u32 y = 0; y < height; ++y) {
        u32 *row = out + static_cast<size_t>(y) * stride;
        for (u32 x = 0; x < width; ++x) {
            const u32 v = row[x];
            row[x] = 0xff000000u | static_cast<u32>(ramp[(v >> 16 & 255) * 3]) << 16 | static_cast<u32>(ramp[(v >> 8 & 255) * 3 + 1]) << 8 | ramp[(v & 255) * 3 + 2];
        }
    }
}
void core::scan_ram(const NVxx::scanout_geometry &s, u32 *out, u32 stride, u32 width, u32 height) {
    for (u32 y = 0; y < height; ++y) {
        const u32 row = ram_backing_address(s.start + y * s.pitch);
        if (static_cast<u64>(row) + static_cast<u64>(width) * (s.bpp / 8) > ram_size) continue;
        const u8 *src = ram_data() + row;
        u32 *dst = out + static_cast<size_t>(y) * stride;
        for (u32 x = 0; x < width; ++x) {
            if (s.bpp == 32) { u32 v; std::memcpy(&v, src + x * 4, 4); dst[x] = 0xff000000u | v; continue; }
            const u32 v = static_cast<u32>(src[x * 2]) | static_cast<u32>(src[x * 2 + 1]) << 8;
            const auto wide = [](u32 c, u32 bits) { return (c << (8 - bits)) | (c >> (2 * bits - 8)); };
            const u32 r = s.rgb565 ? wide(v >> 11, 5) : wide((v >> 10) & 31, 5), g = s.rgb565 ? wide((v >> 5) & 63, 6) : wide((v >> 5) & 31, 5), b = wide(v & 31, 5);
            dst[x] = 0xff000000u | r << 16 | g << 8 | b;
        }
    }
}
bool core::gpu_mmio_read(u32 offset, u8 width, u32 &value) {
    gpu_access_timer timer{*this};
    advance_gpu(now());
    if (pull_job_busy()) { // TEMP
        if (offset == 0x800044 && width == 4 && pull_job_free_get(value)) return true;
        if (pull_job_needs_quiet(offset, false)) pull_job_wait(offset);
        else pull_job.free_accesses++;
    }
    if ((offset == 0x9400 || offset == 0x9410) && !gpu.timer_clock_hz()) return false;
    if (offset >= NVxx::regs::PRAMIN && offset < NVxx::regs::PRAMIN + NVxx::regs::instance_bytes)
        return gpu_instance_read(offset - NVxx::regs::PRAMIN, width, value);
    if (!config_window(offset)) {
        pull_job_set_stop(); // TEMP
        const bool ok = gpu.read(offset, width, value);
        pull_job_clear_stop(); // TEMP
        if (ok && offset == 0x800044) get_watch_record(value);
        if (pull_job.on && gpu.pull_deferred && pull_job.state.load(std::memory_order_relaxed) == 0) pull_job_post(); // TEMP
        return ok;
    }
    if (!config_lane(offset, width) || !gpu_config_read(static_cast<u8>(offset & 0xfc), value)) return false;
    value >>= (offset & 3) * 8;
    if (width < 4) value &= (1u << (width * 8)) - 1;
    return true;
}
bool core::gpu_mmio_write(u32 offset, u8 width, u32 value) {
    gpu_access_timer timer{*this};
    const u64 now = this->now();
    advance_gpu(now);
    if (pull_job_busy()) { // TEMP
        if (offset == 0x800040 && width == 4 && pull_job_free_put(value)) return true;
        if (pull_job_needs_quiet(offset, true)) pull_job_wait(offset);
        else pull_job.free_accesses++;
    }
    if (offset >= NVxx::regs::PRAMIN && offset < NVxx::regs::PRAMIN + NVxx::regs::instance_bytes)
        return gpu_instance_write(offset - NVxx::regs::PRAMIN, width, value);
    if (!config_window(offset)) {
#if XBOX_BOOT_DIAG
        if (((offset >= 0x3200 && offset < 0x3300) || offset >= NVxx::regs::NV_USER) && gpu_write_count < gpu_writes.size())
            gpu_writes[gpu_write_count++] = {offset, value, gpu.pfifo.cache.dma_get, gpu.pfifo.cache.dma_put, gpu.pfifo.cache.dma_state};
#endif
        const u32 protection = gpu.pfb.protection;
        pull_job_set_stop(); // TEMP
        const bool wrote = gpu.write(offset, width, value);
        pull_job_clear_stop(); // TEMP
        if (!wrote) return false;
        if (pull_job.on && gpu.pull_deferred && pull_job.state.load(std::memory_order_relaxed) == 0) pull_job_post(); // TEMP
        else if (!pull_job.on && gpu.pull_deferred && !gpu_pull_due) { // TEMP
            if (deferred_missed >= 2 && (++deferred_skipped & 7)) { deferred_now++; gpu.take_deferred_pull(); }
            else gpu_pull_due = now + deferred_pull_ns;
        }
        if (protection != gpu.pfb.protection) cpu.physical_decode_changed();
        advance_gpu(now);
        const u64 due = gpu_deadline();
        schedule_deadline(due);
        cpu.refresh_scheduler_deadline();
        return true;
    }
    if (!config_lane(offset, width)) return false;
    const u32 shift = (offset & 3) * 8, mask = width == 4 ? 0xffffffffu : ((1u << (width * 8)) - 1) << shift;
    return gpu_config_write(static_cast<u8>(offset & 0xfc), value << shift, mask);
}
}
