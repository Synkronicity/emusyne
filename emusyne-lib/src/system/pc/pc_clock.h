#pragma once

#include <algorithm>
#include "component/timing/dynamic_clock.h"
#include "component/timing/dynamic_host.h"
#include "component/timing/split_clock.h"

#include "helpers/int.h"

namespace PC {

struct DYNAMIC_CLOCK_CONTROL {
    static constexpr u64 QUANTUM_HZ = 5'000'000;
    static constexpr u64 RAISE_STEP_HZ = 25'000'000;
    static constexpr u64 RAISE_INTERVAL = 15;
    static constexpr u64 LOWER_INTERVAL = 10;

    f64 observed_capacity_hz{};
    f64 capacity_hz_ewma{};
    u64 frames{};
    u64 last_change_frame{};
    u32 severe_overload_frames{};

    void reset() { *this = {}; }

    [[nodiscard]] u64 observe(u64 current_hz, u64 min_hz, u64 max_hz,
                              f64 budget_seconds, f64 elapsed_seconds) {
        if (!current_hz || !min_hz || max_hz < min_hz || budget_seconds <= 0.0 ||
            elapsed_seconds <= 0.0)
            return current_hz;

        frames++;
        observed_capacity_hz = static_cast<f64>(current_hz) *
            budget_seconds / elapsed_seconds;
        const f64 sample = std::clamp(observed_capacity_hz,
            static_cast<f64>(min_hz) * 0.25, static_cast<f64>(max_hz) * 2.0);
        if (capacity_hz_ewma == 0.0) capacity_hz_ewma = sample;
        else capacity_hz_ewma += 0.05 * (sample - capacity_hz_ewma);

        if (elapsed_seconds > budget_seconds * 1.25)
            severe_overload_frames++;
        else
            severe_overload_frames = 0;

        const auto quantize_down = [](f64 hz) {
            return static_cast<u64>(hz) / QUANTUM_HZ * QUANTUM_HZ;
        };
        const u64 filtered_target = std::clamp(
            quantize_down(capacity_hz_ewma * 0.90), min_hz, max_hz);
        u64 selected = current_hz;

        if (severe_overload_frames >= 2) {
            selected = std::clamp(
                quantize_down(observed_capacity_hz * 0.90), min_hz, max_hz);
            severe_overload_frames = 0;
        } else if (frames - last_change_frame >= LOWER_INTERVAL &&
                   static_cast<f64>(filtered_target) <
                       static_cast<f64>(current_hz) * 0.90) {
            selected = filtered_target;
        } else if (frames - last_change_frame >= RAISE_INTERVAL &&
                   filtered_target >= current_hz + QUANTUM_HZ) {
            selected = std::min({max_hz, filtered_target, current_hz + RAISE_STEP_HZ});
        }
        if (selected != current_hz) last_change_frame = frames;
        return selected;
    }
};

// DOS text raster: VGA-standard ~70Hz
struct CLOCK {
    static constexpr u64 BOARD_HZ = TIMING::split_clock::board_hz;
    static constexpr u64 CPU_HZ_386 = 33'333'333;
    static constexpr u64 CPU_HZ_486 = 100'000'000; // 486DX4-100: the fastest part Intel shipped
    static constexpr f64 TEXT_FPS = 70.086;
    static constexpr f64 GRAPHICS_FPS = 60.0;
    static constexpr f64 DEFAULT_FPS = TEXT_FPS;

    u64 cpu_hz{CPU_HZ_386};
    u64 nominal_cpu_hz{CPU_HZ_386};
    u64 master_cycles{};
    u64 cpu_cycles{};
    u64 master_frame{};
    u64 line_start_cycle{};
    f64 fps{DEFAULT_FPS};
    u64 cycles_per_frame{static_cast<u64>(CPU_HZ_386 / DEFAULT_FPS)};
    u64 cycles_per_line{cycles_per_frame / 449};
    u32 lines_per_frame{449};
    u32 visible_lines{400};

    bool dynamic_cpu{};
    u64 dynamic_min_hz{};
    u64 dynamic_max_hz{};
    u64 dynamic_start_hz{};
    TIMING::split_clock split;
    TIMING::cpu_slice cpu_slice;

    bool dynamic{};
    bool dynamic_slice_active{};
    bool dynamic_live{};
    DYNAMIC::host_timer host;
    DYNAMIC::clock dynamic_grid;
    [[nodiscard]] u64 dynamic_board_at(u64 counter) const { return dynamic_grid.board_at(counter); }
    [[nodiscard]] u64 dynamic_board_now() const { return dynamic_board_at(host.counter()); }
    // A bus transaction's duration, which hardware takes in real time and guest code depends on:
    // BIOS delay ports, PIT readback.
    void dynamic_wait(u64 board) const { DYNAMIC::wait_board(dynamic_grid, host, board); }
    [[nodiscard]] u64 dynamic_counter_at(u64 board) const { return dynamic_grid.counter_at(board); }

    struct {
        u32 hpos{}, vpos{};
    } crt{};

    [[nodiscard]] u64 timing_hz() const { return dynamic_cpu ? BOARD_HZ : cpu_hz; }

    [[nodiscard]] u64 cpu_target_at(u64 master) const { return dynamic_cpu ? split.cpu_at(master) : master; }
    [[nodiscard]] u64 master_target_for_cpu(u64 target) const {
        return dynamic_cpu ? split.board_at(target) : target;
    }

    [[nodiscard]] u64 master_duration_for_cpu(u64 cycles) const {
        return dynamic_cpu ? split.board_duration(cycles) : cycles;
    }

    [[nodiscard]] u64 now() const {
        if (dynamic_live) return std::max(master_cycles, dynamic_board_now());
        if (!dynamic_cpu) return master_cycles;
        return cpu_slice.now(split, master_cycles, cpu_cycles);
    }

    [[nodiscard]] u64 timed_cycles(u64 numerator, u64 denominator) const {
        if (!denominator) return 0;
        const unsigned __int128 scaled =
            static_cast<unsigned __int128>(numerator) * timing_hz();
        return static_cast<u64>(scaled / denominator);
    }

    [[nodiscard]] u64 now_ns() const {
        return static_cast<u64>(static_cast<unsigned __int128>(now()) * 1'000'000'000u /
                                timing_hz());
    }

    // Device delays are durations of the hardware itself, the same at any CPU clock.
    [[nodiscard]] u64 duration_ns(u64 ns) const {
        const unsigned __int128 scaled = static_cast<unsigned __int128>(ns) * timing_hz();
        return std::max<u64>(1, static_cast<u64>((scaled + 999'999'999u) / 1'000'000'000u));
    }

    [[nodiscard]] u64 nominal_cpu_duration(u64 nominal_cycles) const {
        if (!dynamic_cpu) return nominal_cycles;
        const unsigned __int128 scaled =
            static_cast<unsigned __int128>(nominal_cycles) * BOARD_HZ;
        return std::max<u64>(1, static_cast<u64>(scaled / nominal_cpu_hz));
    }

    void set_video_timing(f64 new_fps, u32 visible, u32 total) {
        if (new_fps <= 0.0 || !visible || total <= visible) return;
        fps = new_fps;
        visible_lines = visible;
        lines_per_frame = total;
        cycles_per_frame = static_cast<u64>(static_cast<f64>(timing_hz()) / fps + 0.5);
        cycles_per_line = cycles_per_frame / lines_per_frame;
    }

    void set_cpu_hz(u64 hz) {
        if (!hz) return;
        nominal_cpu_hz = hz;
        cpu_hz = hz;
        set_video_timing(fps, visible_lines, lines_per_frame);
    }

    void enable_dynamic_cpu(u64 min_hz, u64 max_hz, u64 start_hz) {
        if (!min_hz || max_hz < min_hz) return;
        dynamic_cpu = true;
        dynamic_min_hz = min_hz;
        dynamic_max_hz = max_hz;
        nominal_cpu_hz = max_hz;
        dynamic_start_hz = std::clamp(start_hz, min_hz, max_hz);
        cpu_hz = split.cpu_hz = dynamic_start_hz;
        split.rebase(master_cycles, cpu_cycles);
        set_video_timing(fps, visible_lines, lines_per_frame);
    }

    void use_cpu_cycles_as_board_time() {
        dynamic_cpu = false;
        cpu_hz = nominal_cpu_hz;
        set_video_timing(fps, visible_lines, lines_per_frame);
    }

    void set_effective_cpu_hz(u64 hz) {
        if (!dynamic_cpu) return;
        hz = std::clamp(hz, dynamic_min_hz, dynamic_max_hz);
        if (hz == cpu_hz) return;
        split.set_rate(hz, master_cycles, cpu_cycles);
        cpu_hz = hz;
    }

    void advance_cpu(u64 cycles) {
        if (dynamic) {
            cpu_cycles += cycles;
            return;
        }
        if (!dynamic_cpu) {
            master_cycles += cycles;
            return;
        }
        cpu_cycles += cycles;
        master_cycles = std::max(master_cycles, master_target_for_cpu(cpu_cycles));
    }

    void begin_cpu_slice(u64 master_end) {
        if (!dynamic_cpu) return;
        cpu_slice.begin(split, master_cycles, master_end, cpu_cycles);
    }

    void shorten_cpu_slice(u64 master_deadline) {
        if (dynamic_cpu) cpu_slice.shorten(split, master_deadline);
    }

    void end_cpu_slice() {
        if (dynamic_cpu) master_cycles = cpu_slice.end(split, cpu_cycles);
    }

    void end_cpu_slice(u64 master_end) {
        if (!dynamic_cpu) return;
        master_cycles = master_end;
        cpu_slice.active = false;
        cpu_slice.deadline = -1;
    }

    void reset() {
        if (dynamic_cpu) cpu_hz = split.cpu_hz = dynamic_start_hz;
        set_video_timing(DEFAULT_FPS, 400, 449);
        master_cycles = 0;
        cpu_cycles = 0;
        split.rebase(0, 0);
        cpu_slice = {};
        dynamic_slice_active = false;
        dynamic_live = false;
        dynamic_grid.anchored = false;
        master_frame = 0;
        line_start_cycle = 0;
        crt.hpos = crt.vpos = 0;
    }
};

} // namespace PC
