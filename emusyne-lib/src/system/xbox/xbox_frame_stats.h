#pragma once
#include <array>
#include <atomic>
#include <cstdio>
#include "helpers/int.h"

namespace XBOX {
struct core;

struct work_counts {
    u64 dsp_ticks{}, dsp_compile_ns{}, dsp_background_ns{}, dsp_regions{}, dsp_aside{}, dsp_revived{}, dsp_words{}, dsp_misses{};
    u64 apu_accesses{}, para_compiles{};
    u64 pipelines{}, pipeline_ns{}, generic_pipelines{}, generic_pipeline_ns{}, gpu_wait_ns{}, service_ns{};
    u64 draws{}, textures{}, texture_ns{}, texture_bytes{}, render_busy_ns{}, queue_wait_ns{};
    u64 gpu_access_ticks{}, apu_wait_ticks{}, serve_ns{};
    [[nodiscard]] work_counts since(const work_counts &earlier) const {
        const auto difference = [](u64 a, u64 b) { return a >= b ? a - b : 0; };
        return {difference(dsp_ticks, earlier.dsp_ticks), difference(dsp_compile_ns, earlier.dsp_compile_ns),
                difference(dsp_background_ns, earlier.dsp_background_ns), difference(dsp_regions, earlier.dsp_regions),
                difference(dsp_aside, earlier.dsp_aside), difference(dsp_revived, earlier.dsp_revived),
                difference(dsp_words, earlier.dsp_words), difference(dsp_misses, earlier.dsp_misses),
                difference(apu_accesses, earlier.apu_accesses), difference(para_compiles, earlier.para_compiles),
                difference(pipelines, earlier.pipelines), difference(pipeline_ns, earlier.pipeline_ns),
                difference(generic_pipelines, earlier.generic_pipelines), difference(generic_pipeline_ns, earlier.generic_pipeline_ns),
                difference(gpu_wait_ns, earlier.gpu_wait_ns), difference(service_ns, earlier.service_ns),
                difference(draws, earlier.draws), difference(textures, earlier.textures),
                difference(texture_ns, earlier.texture_ns), difference(texture_bytes, earlier.texture_bytes),
                difference(render_busy_ns, earlier.render_busy_ns), difference(queue_wait_ns, earlier.queue_wait_ns),
                difference(gpu_access_ticks, earlier.gpu_access_ticks), difference(apu_wait_ticks, earlier.apu_wait_ticks),
                difference(serve_ns, earlier.serve_ns)};
    }
};

struct frame_record {
    u64 frame{}, board_ns{}, run_ns{}, cycles{}, idle{}, wait{}, fence{}, flips{};
    u64 end_ns{};
    u64 starts{}, overlay{};
    i64 behind_code{}, behind_gaps{}, behind_at_idle{};
    work_counts work{};
    u8 mode{};
    bool counted{true};
    [[nodiscard]] f64 mhz() const { return counted && board_ns ? cycles * 1e3 / static_cast<f64>(board_ns) : 0.0; }
    [[nodiscard]] f64 idle_share() const { return cycles ? static_cast<f64>(idle) / static_cast<f64>(cycles) : 0.0; }
    [[nodiscard]] bool slow() const {
        if (!mode) return run_ns > board_ns;
        return counted ? mhz() < 733.0 * 0.995 : idle_share() < 0.005;
    }

    [[nodiscard]] bool worse_than(const frame_record &other) const {
        if (!mode) return run_ns * other.board_ns > other.run_ns * board_ns;
        if (counted) return mhz() < other.mhz();
        const f64 a = idle_share(), b = other.idle_share();
        return a != b ? a < b : run_ns > other.run_ns;
    }
};

struct frame_window {
    u64 frames{}, slow{};
    frame_record worst{};
};

struct FRAME_STATS {
    explicit FRAME_STATS(core *parent) : bus(parent) {}
    [[nodiscard]] u64 host_ns() const;
    [[nodiscard]] work_counts take_work_counts() const;
    void note_frame();
    bool open_csv(const char *path);
    void write_csv();
    void print() const;
    frame_window take_window();

    core *bus;
    static constexpr u32 ring_size = 4096;
    std::array<frame_record, ring_size> ring{};
    std::atomic<u64> recorded{};
    u64 written{};
    bool primed{};
    u8 last_mode{};
    bool last_counted{true};
    u64 run_start_ns{}, last_board{}, last_cycles{}, last_idle{}, last_wait{}, last_fence{}, last_flips{};
    u64 last_starts{}, last_overlay{};
    i64 last_behind_code{}, last_behind_gaps{};
    work_counts last_work{};
    u64 first_ticks{}, first_ns{};
    frame_window window;
    static constexpr u32 worst_kept = 8;
    struct census {
        frame_window frames;
        std::array<frame_record, worst_kept> worst{};
        u32 worst_count{};
    };
    std::array<census, 3> run{};
    std::FILE *csv{};
};
}
