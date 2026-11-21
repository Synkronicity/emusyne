#include "xbox_bus.h"
#include "component/cpu/dsp56300/jit.h"
#include "helpers/render_census.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include "helpers/test_env.h"

namespace XBOX {
u64 FRAME_STATS::host_ns() const {
    if (bus->dynamic.host.counter && bus->dynamic.host.counter_hz)
        return static_cast<u64>(static_cast<unsigned __int128>(bus->dynamic.host.counter()) * 1'000'000'000u /
                                bus->dynamic.host.counter_hz);
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()) .count());
}

work_counts FRAME_STATS::take_work_counts() const {
    work_counts w;
    for (const auto *dsp : {&bus->apu.gp, &bus->apu.ep}) {
        w.dsp_ticks += dsp->run_tsc;
        w.dsp_words += dsp->program_revision;
#if defined(XBOX_DIAG)
        for (u64 n : dsp->host_accesses) w.apu_accesses += n;
#endif
        if (!dsp->jit) continue;
        const auto &stats = dsp->jit->stats;
        w.dsp_compile_ns += stats.compile_ns - stats.background_ns;
        w.dsp_background_ns += stats.background_ns;
        w.dsp_regions += stats.regions;
        w.dsp_aside += stats.invalidations;
        w.dsp_revived += stats.revived;
        w.dsp_misses += stats.misses;
    }
    w.para_compiles = bus->cpu.native_debug().para_compiles;
    const auto &r = jsm::render_census;
    w.pipelines = r.pipelines.load(std::memory_order_relaxed);
    w.pipeline_ns = r.pipeline_ns.load(std::memory_order_relaxed);
    w.generic_pipelines = r.generic_pipelines.load(std::memory_order_relaxed);
    w.generic_pipeline_ns = r.generic_pipeline_ns.load(std::memory_order_relaxed);
    w.gpu_wait_ns = r.gpu_wait_ns.load(std::memory_order_relaxed);
    w.service_ns = r.service_ns.load(std::memory_order_relaxed);
    w.draws = r.draws.load(std::memory_order_relaxed);
#if defined(XBOX_DIAG)
    w.textures = r.textures.load(std::memory_order_relaxed);
    w.texture_ns = r.texture_ns.load(std::memory_order_relaxed);
    w.texture_bytes = r.texture_bytes.load(std::memory_order_relaxed);
#endif
    w.render_busy_ns = r.render_busy_ns.load(std::memory_order_relaxed);
    w.queue_wait_ns = r.queue_wait_ns.load(std::memory_order_relaxed);
#if defined(XBOX_DIAG)
    w.gpu_access_ticks = bus->diagnostics.gpu_access_ticks;
#endif
    w.apu_wait_ticks = bus->apu_host.thread.lock_ticks + bus->apu_host.thread.sync_ticks;
    w.serve_ns = bus->dynamic.serve_total;
    return w;
}

void FRAME_STATS::note_frame() {
    const u64 now = host_ns();
    const work_counts work = take_work_counts();
    if (!first_ns) {
        first_ns = now;
        first_ticks = DSP56300::census_ticks();
    }
    const u64 cycles = (bus->dynamic.enabled ? bus->dynamic.cpu_cycles : bus->cpu.cpu_clock()) / 100;
    const u64 wait = bus->cpu.wait_idle_ticks / 100;
    const u64 idle = bus->dynamic.enabled ? bus->dynamic.idle_cycles / 100 : (bus->cpu.idle_ticks + bus->cpu.wait_idle_ticks) / 100;
    const u64 fence = bus->dynamic.charged_cycles / 100, flips = bus->gpu.guest_flips;
    const u8 mode = bus->dynamic.enabled ? (bus->dynamic.paced ? 1 : 2) : 0;
    const bool counted = !bus->dynamic.enabled || bus->dynamic.cycles_counted();
    if (primed && mode == last_mode && counted == last_counted && !bus->stopped.valid &&
        bus->master_cycles > last_board && cycles > last_cycles) {
        frame_record r;
        r.frame = bus->frames;
        r.mode = mode;
        r.counted = counted;
        r.board_ns = bus->master_cycles - last_board;
        r.run_ns = now > run_start_ns ? now - run_start_ns : 0;
        r.end_ns = now;
        r.cycles = cycles - last_cycles;
        r.idle = idle >= last_idle ? idle - last_idle : 0;
        r.wait = wait >= last_wait ? wait - last_wait : 0;
        r.fence = fence >= last_fence ? fence - last_fence : 0;
        r.flips = flips - last_flips;
        r.starts = bus->gpu.scanout_starts >= last_starts ? bus->gpu.scanout_starts - last_starts : 0;
        r.overlay = bus->gpu.pvideo.frames_shown >= last_overlay ? bus->gpu.pvideo.frames_shown - last_overlay : 0;
        r.work = work.since(last_work);
        r.behind_code = bus->dynamic.behind_code - last_behind_code;
        r.behind_gaps = bus->dynamic.behind_gaps - last_behind_gaps;
        r.behind_at_idle = bus->dynamic.behind_at_idle;
        const u64 n = recorded.load(std::memory_order_relaxed);
        if (csv && n - written >= ring_size * 3 / 4) write_csv();
        ring[n % ring_size] = r;
        recorded.store(n + 1, std::memory_order_release);
        auto &census = run[mode];
        for (auto *w : {&census.frames, &window}) {
            if (w->frames && (w->worst.mode != mode || w->worst.counted != counted)) *w = {};
            if (!w->frames || r.worse_than(w->worst)) w->worst = r;
            w->frames++;
            w->slow += r.slow();
        }
        if (census.worst_count && census.worst[0].counted != counted) census.worst_count = 0;
        u32 at = census.worst_count;
        while (at && r.worse_than(census.worst[at - 1])) --at;
        if (at < worst_kept) {
            const u32 last = std::min(census.worst_count, worst_kept - 1);
            for (u32 n = last; n > at; --n) census.worst[n] = census.worst[n - 1];
            census.worst[at] = r;
            census.worst_count = std::min(census.worst_count + 1, worst_kept);
        }
    }
    primed = true;
    last_mode = mode;
    last_counted = counted;
    last_board = bus->master_cycles;
    last_cycles = cycles;
    last_idle = idle;
    last_wait = wait;
    last_fence = fence;
    last_flips = flips;
    last_starts = bus->gpu.scanout_starts;
    last_overlay = bus->gpu.pvideo.frames_shown;
    last_work = work;
    last_behind_code = bus->dynamic.behind_code;
    last_behind_gaps = bus->dynamic.behind_gaps;
    bus->dynamic.behind_frame_base = bus->dynamic.behind_code + bus->dynamic.behind_gaps;
    bus->dynamic.behind_at_idle = 0;
}

bool FRAME_STATS::open_csv(const char *path) {
    if (const char *v = test_env("XBOX_DEFER_FLIP_PULL")) bus->deferred_pull_ns = std::strtoull(v, nullptr, 10) * 1000; // TEMP
    if (csv) {
        write_csv();
        std::fclose(csv);
        csv = nullptr;
    }
    if (!path || !*path) return true;
    csv = std::fopen(path, "w");
    if (!csv) return false;
    std::fprintf(csv, "frame,mode,board_ns,run_ns,cycles,mhz,idle_pct,wait_pct,fence_pct,flips,"
                        "dsp_ms,dsp_compile_ms,dsp_background_ms,dsp_regions,dsp_set_aside,dsp_revived,dsp_words,dsp_misses,"
                        "apu_accesses,para_compiles,pipelines,pipeline_ms,generic_pipelines,generic_pipeline_ms,"
                        "gpu_wait_ms,behind_code_ms,behind_gaps_ms,behind_at_idle_ms,service_ms,starts,overlay,"
                        "draws,textures,texture_ms,texture_kb,render_busy_ms,queue_wait_ms,"
                        "gpu_access_ms,apu_wait_ms,serve_ms,end_ns\n");
    written = recorded.load(std::memory_order_relaxed);
    return true;
}

void FRAME_STATS::write_csv() {
    if (!csv) return;
    const u64 published = recorded.load(std::memory_order_relaxed);
    if (published - written > ring_size) written = published - ring_size;
    static constexpr const char *modes[] = {"fixed", "paced", "uncapped"};
    const f64 ticks_to_ms = bus->dynamic.host.counter_hz ? 1e3 / static_cast<f64>(bus->dynamic.host.counter_hz) : 0.0;
    const u64 ns = host_ns(), ticks = DSP56300::census_ticks();
    const f64 ticks_ms = ns > first_ns && ticks > first_ticks ? static_cast<f64>(ticks - first_ticks) / (static_cast<f64>(ns - first_ns) / 1e6) : 0.0;
    for (; written < published; ++written) {
        const auto &r = ring[written % ring_size];
        const f64 cycles = r.cycles ? static_cast<f64>(r.cycles) : 1.0;
        const auto &w = r.work;
        // The APU window's accesses, the GPU's register time and the texture decodes are counted with
        // EMUSYNE_XBOX_DIAG only.
        char apu_accesses[24]{}, gpu_access[24]{}, textures[24]{}, texture_ms[24]{}, texture_kb[24]{};
#if defined(XBOX_DIAG)
        std::snprintf(apu_accesses, sizeof apu_accesses, "%llu", static_cast<unsigned long long>(w.apu_accesses));
        std::snprintf(gpu_access, sizeof gpu_access, "%.2f", w.gpu_access_ticks * ticks_to_ms);
        std::snprintf(textures, sizeof textures, "%llu", static_cast<unsigned long long>(w.textures));
        std::snprintf(texture_ms, sizeof texture_ms, "%.2f", w.texture_ns / 1e6);
        std::snprintf(texture_kb, sizeof texture_kb, "%llu", static_cast<unsigned long long>(w.texture_bytes / 1024));
#endif
        std::fprintf(csv, "%llu,%s,%llu,%llu,%llu,%.1f,%.1f,%.1f,%.1f,%llu,%.2f,%.2f,%.2f,%llu,%llu,%llu,%llu,%llu,%s,%llu,%llu,%.2f,%llu,%.2f,%.2f,%.3f,%.3f,%.3f,%.2f,%llu,%llu,%llu,%s,%s,%s,%.2f,%.2f,%s,%.2f,%.2f,%llu\n",
                     static_cast<unsigned long long>(r.frame),
                     modes[r.mode], static_cast<unsigned long long>(r.board_ns), static_cast<unsigned long long>(r.run_ns),
                     static_cast<unsigned long long>(r.cycles), r.mhz(), 100.0 * r.idle / cycles, 100.0 * r.wait / cycles, 100.0 * r.fence / cycles,
                     static_cast<unsigned long long>(r.flips), ticks_ms ? static_cast<f64>(w.dsp_ticks) / ticks_ms : 0.0, w.dsp_compile_ns / 1e6,
                     w.dsp_background_ns / 1e6,
                     static_cast<unsigned long long>(w.dsp_regions), static_cast<unsigned long long>(w.dsp_aside), static_cast<unsigned long long>(w.dsp_revived),
                     static_cast<unsigned long long>(w.dsp_words), static_cast<unsigned long long>(w.dsp_misses), apu_accesses,
                     static_cast<unsigned long long>(w.para_compiles), static_cast<unsigned long long>(w.pipelines), w.pipeline_ns / 1e6,
                     static_cast<unsigned long long>(w.generic_pipelines), w.generic_pipeline_ns / 1e6, w.gpu_wait_ns / 1e6,
                     r.behind_code * 1e3 / static_cast<f64>(core::cpu_tick_hz), r.behind_gaps * 1e3 / static_cast<f64>(core::cpu_tick_hz),
                     r.behind_at_idle * 1e3 / static_cast<f64>(core::cpu_tick_hz), w.service_ns / 1e6,
                     static_cast<unsigned long long>(r.starts), static_cast<unsigned long long>(r.overlay),
                     static_cast<unsigned long long>(w.draws), textures, texture_ms,
                     texture_kb, w.render_busy_ns / 1e6, w.queue_wait_ns / 1e6,
                     gpu_access, w.apu_wait_ticks * ticks_to_ms, w.serve_ns / 1e6,
                     static_cast<unsigned long long>(r.end_ns));
    }
    std::fflush(csv);
}

void FRAME_STATS::print() const {
    if (bus->deferred_pull_ns) // TEMP XBOX_DEFER_FLIP_PULL
        std::fprintf(stderr, "[deferred-pull] at idle %llu, at due time %llu, at once %llu\n", static_cast<unsigned long long>(bus->deferred_at_idle),
                     static_cast<unsigned long long>(bus->deferred_at_due), static_cast<unsigned long long>(bus->deferred_now));
    if (const char *v = std::getenv("XBOX_RAM_DUMP"); v && *v) { // TEMP: the guest's RAM at the end, for a look at its threads
        if (FILE *f = std::fopen(v, "wb")) {
            std::fwrite(bus->ram_data(), 1, core::ram_size, f);
            std::fclose(f);
        }
        std::fprintf(stderr, "[ram-dump] %s cr3=%08x fs=%08x eip=%08x esp=%08x\n", v, bus->cpu.regs.CR3, bus->cpu.segd[X86::SEG_FS].base, bus->cpu.regs.EIP, bus->cpu.regs.ESP);
    }
    if (!console_diagnostics) return;
    static constexpr const char *modes[] = {"fixed clock", "paced", "uncapped"};
    for (u32 mode = 0; mode < 3; ++mode) {
        const auto &census = run[mode];
        if (!census.frames.frames) continue;
        std::fprintf(stderr, "[xbox-frames] %s: %llu frames, %llu %s; the worst:", modes[mode],
                     static_cast<unsigned long long>(census.frames.frames), static_cast<unsigned long long>(census.frames.slow),
                     mode ? "under 733 MHz" : "slower than real time");
        for (u32 n = 0; n < census.worst_count; ++n) {
            const auto &r = census.worst[n];
            if (mode) std::fprintf(stderr, " f%llu %.0f MHz (idle %.0f%%)", static_cast<unsigned long long>(r.frame), r.mhz(),
                                   100.0 * r.idle_share());
            else std::fprintf(stderr, " f%llu %.2f ms (idle %.0f%%)", static_cast<unsigned long long>(r.frame), r.run_ns / 1e6,
                              100.0 * r.idle_share());
        }
        std::fprintf(stderr, "\n");
    }
}

frame_window FRAME_STATS::take_window() {
    write_csv();
    const frame_window w = window;
    window = {};
    return w;
}
}
