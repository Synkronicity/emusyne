#pragma once
#include <string>
#include <vector>
#include "helpers/enums.h"
#include "helpers/hardware_configuration.h"

struct AppSettings;

struct bench_segment {
    std::string name;
    unsigned long long start = 0;
    unsigned long long end = 0;
};

struct benchmark_stats {
    std::string label;
    unsigned long long f_start = 0, f_end = 0;
    unsigned long long frames = 0;
    unsigned long long guest_cycles = 0;
    f64 guest_seconds = 0.0;
    f64 guest_mhz_average = 0.0;
    bool dynamic_guest_clock = false;
    bool cpu_profile_valid = false;
    unsigned long long guest_instructions = 0, guest_blocks = 0;
    unsigned long long cpu_mode_instructions[4]{}; // real, protected/unpaged, protected/paged, VM86
    f64 guest_mips = 0.0, guest_cpi = 0.0, instructions_per_block = 0.0;
    f64 frame_block_size_worst = 0.0, frame_block_size_p1 = 0.0;
    f64 frame_block_size_p5 = 0.0, frame_block_size_mean = 0.0;
    f64 frame_block_size_p95 = 0.0, frame_block_size_p99 = 0.0;
    f64 frame_block_size_best = 0.0;
    std::string core_compiler;
    std::string core_build_configuration;
    std::string guest_clock_policy;
    u32 native_policy_schema = 0;
    std::string native_policy;
    unsigned long long guest_presents = 0;
    unsigned long long guest_triangles = 0;
    f64 guest_render_fps = 0.0;
    f64 wall_s = 0.0, fps = 0.0, eq_mhz = 0.0;
    f64 best_ms = 0.0, worst_ms = 0.0, mean_ms = 0.0, p95_ms = 0.0, p99_ms = 0.0;
    f64 pct_le_1667 = 0.0;
    f64 emu_ms_mean = 0.0, render_ms_mean = 0.0;
    f64 gpu_busy_ms_mean = 0.0, submits_per_frame = 0.0;
    f64 decode_ms_mean = 0.0, decode_ms_worst = 0.0, decode_ms_p99 = 0.0;
    bool render_off = false;
    bool present_skip = false;
    bool gui_mt = false;
    i32 render_w = 0, render_h = 0;
    bool is_cadence() const {
        return (gui_mt && !present_skip) || (!present_skip && !render_off);
    }
    f64 cpu_mhz_mean = 0.0, cpu_mhz_min = 0.0;
    u32 cpu_mhz_base = 0; // OS-reported MaxMhz, nominal base; boost reads above this
    i32 cpu_clock_samples = 0;
    bool throttled = false;
    bool native_compile_valid = false;
    bool native_compile_async = false;
    unsigned long long native_compiles = 0, gameplay_native_compiles = 0;
    f64 native_compile_ms = 0.0, gameplay_native_compile_ms = 0.0;
    unsigned long long baseline_attempts = 0, baseline_compiles = 0;
    unsigned long long baseline_rejects = 0, baseline_publish_failures = 0;
    unsigned long long gameplay_baseline_attempts = 0, gameplay_baseline_compiles = 0;
    unsigned long long gameplay_baseline_rejects = 0;
    unsigned long long gameplay_baseline_publish_failures = 0;
    f64 baseline_attempt_ms = 0.0, gameplay_baseline_attempt_ms = 0.0;
    unsigned long long quick_compiles = 0, upgrade_compiles = 0;
    unsigned long long upgrades_adopted = 0, upgrades_discarded = 0;
    f64 quick_compile_ms = 0.0, upgrade_compile_ms = 0.0;
    i32 xbox_timing = -1;
    unsigned long long xbox_frames = 0, xbox_slow_frames = 0, xbox_flips = 0;
    f64 xbox_cpu_mhz = 0.0, xbox_idle_pct = 0.0, xbox_board_s = 0.0;
    f64 behind_ms = 0.0, behind_code_ms = 0.0, behind_gaps_ms = 0.0, behind_pct = 0.0;
    f64 behind_frame_p99_ms = 0.0, behind_frame_worst_ms = 0.0, behind_at_idle_worst_ms = 0.0;
    unsigned long long behind_frames = 0;
    f64 ahead_ms = 0.0;
    bool xbox_over_segments = false;
};

// Vsync-locked PRESENT intervals sit at the actual display period (16.68-16.70 ms at ~60 Hz) plus
// scheduler jitter.
inline f64 benchmark_budget_ms(bool cadence) { return cadence ? 16.6667 * 1.05 : 16.6667; }

struct benchmark_spec {
    bool valid = false;
    std::string name;
    std::string notes;
    bool render_off = false;
    bool present_skip = false;
    i32 fps_cap = 0;
    bool deterministic = false;
    i32 pc_cpu_mhz = 0;
    i32 pc_ram_mb = 0;
    std::string pc_cpu;
    unsigned long long tail_hold_frames = 0;
    jsm::systems system{};
    std::string core_key;
    std::string core_mode_id;
    std::string rom_name;
    std::string zip_path;
    std::string zip_sha256;
    std::string tmp_dir;
    std::string einp_path;
    std::string embedded_media_path;
    std::string embedded_media_sha256;
    unsigned long long embedded_media_size = 0;
    machine_construction_request construction_request{};
    std::vector<std::pair<std::string, i32>> options;
    std::vector<std::string> nvram_files;
    std::string game_path;
    std::vector<bench_segment> segments;
    unsigned long long switch_at = 0;
    std::vector<std::pair<std::string, i32>> switch_options;
};

bool benchmark_load_zip(const std::string &zip_path, benchmark_spec &out);
bool benchmark_create_zip(
        const std::string &einp_path,
        const std::string &zip_path,
        const std::string &media_path = {});
bool benchmark_embed_media(
        const std::string &source_zip_path,
        const std::string &zip_path,
        const std::string &media_path);
std::string benchmark_find_game(const benchmark_spec &spec, AppSettings &settings);
std::string benchmark_write_result(const benchmark_spec &spec, const benchmark_stats &st,
                                   const std::string &cpu_name, const std::string &gpu_name,
                                   const std::vector<benchmark_stats> &segments = {});
std::string benchmark_cpu_name();
void benchmark_cleanup(const benchmark_spec &spec);
void benchmark_clock_begin();
void benchmark_clock_sample();
void benchmark_clock_finalize(benchmark_stats &st);
std::string running_executable_timestamp();
// PDH ends the counter's interval at each read.
f64 host_clock_mhz();
u32 host_clock_base_mhz();
