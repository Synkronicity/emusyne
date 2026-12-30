#include "xbox_bus.h"
#include "component/timing/dynamic_switch.h"
#include "helpers/test_env.h"
#include <cstdio>
#include <cstring>

namespace XBOX {
void core::apply_timing_request() {
    const i32 request = timing_request.exchange(-1, std::memory_order_acq_rel);
    if (request < 0) return;
    if (lockstep && request != static_cast<i32>(timing::fixed)) {
        std::fprintf(stderr, "[xbox-clock] lockstep keeps LLE timing (frame %llu)\n",
                     static_cast<unsigned long long>(frames));
        return;
    }
    const auto wanted = static_cast<timing>(request);
    if (wanted == timing::fixed) {
        if (dynamic.enabled) leave_dynamic_timing();
        return;
    }
    const bool paced = wanted == timing::paced;
    if (!dynamic.enabled) enter_dynamic_timing(paced);
    else if (paced != dynamic.paced) set_dynamic_pacing(paced);
}

void core::set_dynamic_pacing(bool paced) {
    DYNAMIC::restart_pacer(dynamic, paced);
    cpu.set_dynamic_timing(true, paced);
    apply_fence_policy();
    apu_set_async(apu_async_wanted(paced));
    // The pull job is uncapped's (start_pull_job).
    if (host_call && apu_host.thread.enabled)
        host_call([](void *opaque) {
            auto &board = *static_cast<core *>(opaque);
            if (board.dynamic.paced) board.stop_pull_job();
            else board.start_pull_job();
            return 0;
        }, this);
    std::fprintf(stderr, "[xbox-clock] timing now HLE/%s (frame %llu)\n", paced ? "paced" : "uncapped",
                 static_cast<unsigned long long>(frames));
}

bool core::enter_dynamic_timing(bool paced) {
    if (!dynamic_host_ready) {
        std::fprintf(stderr, "[xbox-clock] HLE timing needs a resident host (EL1, WHP) with its service "
                             "timer: the machine stays LLE\n");
        return false;
    }
    dynamic.cpu_cycles = cpu.cpu_clock();
    DYNAMIC::enter_dynamic(dynamic, dynamic.clock, cpu, paced,
                           DYNAMIC::board_tsc(master_cycles, timing_hz, cpu_tick_hz / 100));
    dynamic.enabled = true;
    real_time_clock.store(true, std::memory_order_relaxed);
    dynamic.live = dynamic.slice_active = false;
    gpu.hand_over_by_progress = true;
    apply_fence_policy();
    if (host_call)
        host_call([](void *opaque) {
            auto &board = *static_cast<core *>(opaque);
            board.stop_dsp_worker();
            board.reset_dsp_code();
            board.start_apu_thread();
            return 0;
        }, this);
    // The DSP thread's pages leave the CPU's pending set with it. Left there, every access to them, the APU
    // thread's DMA through its tables included, waits on the CPU thread for a settle with nothing to settle.
    publish_pending_pages();
    timing_generation.fetch_add(1, std::memory_order_release);
    if (frames || console_diagnostics)
        std::fprintf(stderr, "[xbox-clock] LLE gives way to HLE/%s (frame %llu)\n", paced ? "paced" : "uncapped",
                     static_cast<unsigned long long>(frames));
    return true;
}

void core::leave_dynamic_timing() {
    settle_late_disk();
    if (apu_host.thread.worker.joinable()) {
        finish_apu_thread_work();
        if (host_call)
            host_call([](void *opaque) {
                auto &board = *static_cast<core *>(opaque);
                board.stop_apu_thread();
                board.reset_dsp_code();
                return 0;
            }, this);
    }
    DYNAMIC::leave_dynamic(dynamic, dynamic.host, cpu, dynamic.cpu_cycles);
    cpu_ticks = dynamic.cpu_cycles;
    cpu_clock.rebase(master_cycles, cpu_ticks);
    dynamic.enabled = dynamic.live = dynamic.slice_active = false;
    real_time_clock.store(false, std::memory_order_relaxed);
    // The scanout catcher is real time's: none of its events stays due, and no picture keeps its stamp.
    catcher_disarm();
    gpu_scanout_at = 0;
    if (gpu.host.renderer.seal_due) gpu.host.renderer.seal_due->store(0, std::memory_order_relaxed);
    if (gpu.host.renderer.field_due) gpu.host.renderer.field_due->store(0, std::memory_order_relaxed);
    frame_event_at = master_cycles + frame_cycles;
    // The dynamic frame's end, a device event; the fixed frame ends by its own count (run_frame), and an end left
    // standing stops each of its runs before it starts.
    frame_ended = false;
    gpu.hand_over_by_progress = false;
    if (host_call)
        host_call([](void *opaque) {
            static_cast<core *>(opaque)->start_dsp_worker();
            return 0;
        }, this);
    apply_fence_policy();
    timing_generation.fetch_add(1, std::memory_order_release);
    std::fprintf(stderr, "[xbox-clock] HLE timing gives way to LLE (frame %llu)\n",
                 static_cast<unsigned long long>(frames));
}

gpu_timing core::gpu_timing_now() const {
    gpu_timing timing = gpu_timing_option.load(std::memory_order_relaxed);
    if (timing == gpu_timing::automatic) timing = title_gpu_timing.load(std::memory_order_relaxed);
    if (timing == gpu_timing::automatic) timing = dynamic.enabled ? gpu_timing::host : gpu_timing::instant;
    return timing == gpu_timing::host && lockstep ? gpu_timing::instant : timing;
}

void core::apply_fence_policy() {
    const gpu_timing timing = gpu_timing_now();
    honest_fences = forced_fences ? forced_fences == 1 : timing == gpu_timing::host;
    if (gpu.host.renderer.drawn) gpu.host.renderer.finished = honest_fences ? gpu.host.renderer.drawn : nullptr;
    const u64 word_ns = timing == gpu_timing::slow ? NVxx::core::console_word_ns : 0;
    if (word_ns == gpu.command_time() && timing == gpu_timing_in_use) return;
    if (word_ns != gpu.command_time()) gpu.take_time(word_ns);
    gpu_timing_in_use = timing;
    static constexpr const char *names[] = {"", "simulated, instant", "simulated, slow", "this computer's"};
    if (frames || console_diagnostics)
        std::fprintf(stderr, "[xbox] GPU timing: %s%s (frame %llu)\n", names[static_cast<u32>(timing)],
                     !forced_fences || honest_fences == (timing == gpu_timing::host) ? ""
                         : honest_fences ? ", its fences this computer's" : ", its fences instant",
                     static_cast<unsigned long long>(frames));
}
}
