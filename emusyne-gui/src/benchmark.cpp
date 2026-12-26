#include "benchmark.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <vector>

#include "app_settings.h"

#ifdef _WIN32
#include <windows.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__linux__)
#include <unistd.h>
#endif

namespace fs = std::filesystem;

static std::string basename_of(const std::string &p) {
    size_t s = p.find_last_of("/\\");
    return s == std::string::npos ? p : p.substr(s + 1);
}
static std::string stem_of(const std::string &p) {
    std::string b = basename_of(p);
    size_t d = b.find_last_of('.');
    return d == std::string::npos ? b : b.substr(0, d);
}
static bool iequals(const std::string &a, const std::string &b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) if (tolower(static_cast<u8>(a[i])) != tolower(static_cast<u8>(b[i]))) return false;
    return true;
}

static fs::path running_executable_path() {
#ifdef _WIN32
    std::vector<wchar_t> path(32768);
    const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
    if (n && n < path.size()) return fs::path(path.data(), path.data() + n);
#elif defined(__APPLE__)
    uint32_t size = 0;
    (void)_NSGetExecutablePath(nullptr, &size);
    if (size) {
        std::vector<char> path(size);
        if (_NSGetExecutablePath(path.data(), &size) == 0) return fs::path(path.data());
    }
#elif defined(__linux__)
    std::vector<char> path(4096);
    const ssize_t n = readlink("/proc/self/exe", path.data(), path.size() - 1);
    if (n > 0) {
        path[static_cast<size_t>(n)] = 0;
        return fs::path(path.data());
    }
#endif
    return {};
}

std::string running_executable_timestamp() {
    const fs::path path = running_executable_path();
    if (path.empty()) return "unavailable";
    std::error_code ec;
    const fs::file_time_type stamp = fs::last_write_time(path, ec);
    if (ec) return "unavailable";
    const auto system_stamp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
        fs::file_time_type::clock::to_sys(stamp));
    const std::time_t t = std::chrono::system_clock::to_time_t(system_stamp);
    std::tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &t);
#else
    localtime_r(&t, &lt);
#endif
    char when[64];
    if (!strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &lt)) return "unavailable";
    return std::string(when) + " (executable mtime, " + path.filename().string() + ")";
}

std::string benchmark_cpu_name() {
#ifdef _WIN32
    char name[256] = {0}; DWORD sz = sizeof(name);
    if (RegGetValueA(HKEY_LOCAL_MACHINE, "HARDWARE\\DESCRIPTION\\System\\CentralProcessor\\0",
                     "ProcessorNameString", RRF_RT_REG_SZ, nullptr, name, &sz) == ERROR_SUCCESS) {
        std::string s(name); while (!s.empty() && (s.back() == ' ' || s.back() == 0)) s.pop_back();
        return s;
    }
#endif
    return "unknown CPU";
}

std::string benchmark_find_game(const benchmark_spec &spec, AppSettings &settings) {
    if (spec.rom_name.empty()) return {};
    std::error_code ec;
    std::string dir = settings.get_last_dir(spec.system);
    if (dir.empty() || !fs::is_directory(dir, ec)) return {};
    const std::string want_base = spec.rom_name, want_stem = stem_of(spec.rom_name);
    std::string stem_hit;
    auto consider = [&](const fs::path &p) -> const char * {
        std::string fn = p.filename().string();
        if (iequals(fn, want_base)) { static thread_local std::string hit; hit = p.string(); return hit.c_str(); }
        if (stem_hit.empty() && iequals(stem_of(fn), want_stem)) stem_hit = p.string();
        return nullptr;
    };
    for (auto &e : fs::directory_iterator(dir, ec)) { std::error_code fe;
        if (e.is_regular_file(fe) && !fe) if (const char *h = consider(e.path())) return h; }
    if (!stem_hit.empty()) return stem_hit;
    for (auto it = fs::recursive_directory_iterator(dir, fs::directory_options::skip_permission_denied, ec);
         !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        std::error_code fe; if (it->is_regular_file(fe) && !fe) if (const char *h = consider(it->path())) return h;
    }
    return stem_hit;
}

std::string benchmark_write_result(const benchmark_spec &spec, const benchmark_stats &st,
                                   const std::string &cpu_name, const std::string &gpu_name,
                                   const std::vector<benchmark_stats> &segments) {
    std::time_t t = std::time(nullptr);
    std::tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &t);
#else
    localtime_r(&t, &lt);
#endif
    char ts[32]; strftime(ts, sizeof ts, "%Y%m%d-%H%M%S", &lt);
    std::string safe = spec.name.empty() ? "benchmark" : spec.name;
    for (char &c : safe) if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') c = '_';
    const std::string filename =
        "benchmark-result-" + safe + "-" + ts + ".txt";
    std::error_code path_error;
    fs::path result_dir = spec.zip_path.empty()
        ? fs::current_path(path_error)
        : fs::absolute(spec.zip_path, path_error).parent_path();
    if (path_error || result_dir.empty()) result_dir = ".";
    const std::string path = (result_dir / filename).string();

    FILE *f = fopen(path.c_str(), "w");
    if (!f) { printf("\n[benchmark] cannot write %s\n", path.c_str()); return {}; }
    char when[64]; strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", &lt);
    fprintf(f, "emusyne benchmark result\n");
    fprintf(f, "========================\n");
    const std::string binary_stamp = running_executable_timestamp();
    fprintf(f, "binary      : %s\n", binary_stamp.c_str());
    fprintf(f, "benchmark TU: %s %s (secondary; may predate an incremental relink)\n",
            __DATE__, __TIME__);
#if defined(__clang__)
    fprintf(f, "GUI compiler: Clang %s\n", __clang_version__);
#elif defined(__GNUC__)
    fprintf(f, "GUI compiler: GCC %s\n", __VERSION__);
#endif
    if (!st.core_compiler.empty())
        fprintf(f, "x86 compiler: %s (%s)\n", st.core_compiler.c_str(),
                st.core_build_configuration.c_str());
    if (!st.guest_clock_policy.empty())
        fprintf(f, "guest clock : %s\n", st.guest_clock_policy.c_str());
    if (!st.native_policy.empty()) {
        fprintf(f, "effective native policy (schema %u):\n%s",
                st.native_policy_schema, st.native_policy.c_str());
        if (st.native_policy.back() != '\n') fputc('\n', f);
    }
    fprintf(f, "benchmark   : %s\n", spec.name.c_str());
    if (!spec.notes.empty()) fprintf(f, "notes       : %s\n", spec.notes.c_str());
    fprintf(f, "date        : %s\n", when);
    fprintf(f, "zip         : %s\n", basename_of(spec.zip_path).c_str());
    fprintf(f, "zip sha256  : %s\n", spec.zip_sha256.c_str());
    if (!spec.embedded_media_path.empty()) {
        fprintf(f, "media       : embedded (%llu bytes)\n",
                spec.embedded_media_size);
        fprintf(f, "media sha256: %s\n",
                spec.embedded_media_sha256.c_str());
    } else {
        fprintf(f, "media       : external\n");
    }
    fprintf(f, "system      : %s\n", spec.core_key.c_str());
    if (!spec.core_mode_id.empty())
        fprintf(f, "core mode   : %s\n", spec.core_mode_id.c_str());
    if (spec.construction_request.hash)
        fprintf(f, "machine hash: %016llx\n",
                static_cast<unsigned long long>(
                        spec.construction_request.hash));
    const resolved_machine_configuration &configuration =
        spec.construction_request.configuration;
    if (!configuration.entries.empty()) {
        fprintf(f, "config hash : %016llx (schema %u)\n",
                static_cast<unsigned long long>(configuration.hash),
                configuration.schema_version);
        fprintf(f, "machine configuration:\n");
        for (const resolved_configuration_entry &entry :
             configuration.entries)
            fprintf(f, "  %-18s = %s\n", entry.field_id.c_str(),
                    configuration_value_text(entry.value).c_str());
    }
    if (!spec.options.empty()) {
        fprintf(f, "core options:\n");
        for (const auto &[name, value] : spec.options)
            fprintf(f, "  %-18s = %d\n", name.c_str(), value);
    }
    fprintf(f, "game        : %s\n", basename_of(spec.game_path).c_str());
    const char *render_mode = st.render_off ? "OFF (pure emulation)"
                            : st.gui_mt && st.present_skip
                                ? "ON (gui-mt, present-skipped -- emu/render pipeline ceiling)"
                            : st.gui_mt
                                ? "ON (gui-mt: emu on worker thread; GUI thread renders + presents)"
                            : st.present_skip ? "ON (present-skipped, uncapped -- render ceiling)"
                            : "ON (full GUI: emu + render + present)";
    fprintf(f, "render      : %s\n", render_mode);
    if (spec.fps_cap > 0) fprintf(f, "frame cap   : %d fps realtime-paced (%.3f ms budget; box idles between frames = thermally honest; frame time = %s)\n",
                                  spec.fps_cap, 1000.0 / spec.fps_cap,
                                  st.gui_mt && !st.present_skip
                                      ? "GUI inter-present interval" : "per-frame WORK");
    if (!st.render_off && st.render_w > 0) fprintf(f, "render tgt  : %dx%d (native 1:1 for .zip comparability)\n", st.render_w, st.render_h);
    fprintf(f, "CPU         : %s\n", cpu_name.c_str());
    fprintf(f, "GPU         : %s\n", gpu_name.c_str());
    if (st.cpu_clock_samples > 0)
        fprintf(f, "cpu clock   : mean %.0f MHz  min %.0f  (base %u MHz, %d samples @1Hz)%s\n",
                st.cpu_mhz_mean, st.cpu_mhz_min, st.cpu_mhz_base, st.cpu_clock_samples,
                st.throttled ? "  ** THROTTLED: min fell below 85% of base -- discard this run **" : "");
    if (st.native_compiles || st.native_compile_valid) {
        fprintf(f, "JIT compile : %s pipeline; total %.3f ms / %llu artifacts",
                st.native_compile_async ? "async" : "synchronous",
                st.native_compile_ms, st.native_compiles);
        if (st.native_compile_valid)
            fprintf(f, "; gameplay %.3f ms / %llu artifacts",
                    st.gameplay_native_compile_ms, st.gameplay_native_compiles);
        fputc('\n', f);
    }
    if (st.baseline_attempts) {
        fprintf(f, "copy-patch  : %.3f ms / %llu attempts; installed %llu, unsupported %llu, "
                   "publication failures %llu",
                st.baseline_attempt_ms, st.baseline_attempts, st.baseline_compiles,
                st.baseline_rejects, st.baseline_publish_failures);
        if (st.native_compile_valid)
            fprintf(f, "; gameplay %.3f ms / %llu attempts; installed %llu, unsupported %llu, "
                       "publication failures %llu",
                    st.gameplay_baseline_attempt_ms, st.gameplay_baseline_attempts,
                    st.gameplay_baseline_compiles, st.gameplay_baseline_rejects,
                    st.gameplay_baseline_publish_failures);
        fputc('\n', f);
    }
    if (st.baseline_compiles || st.quick_compiles) {
        fprintf(f, "JIT tiers   : copy-patch %llu artifacts; MIR-0 %.3f ms / %llu artifacts; "
                   "optimized %.3f ms / %llu artifacts; "
                   "upgrades adopted %llu, discarded %llu\n",
                st.baseline_compiles, st.quick_compile_ms, st.quick_compiles,
                st.upgrade_compile_ms, st.upgrade_compiles,
                st.upgrades_adopted, st.upgrades_discarded);
    }
    fprintf(f, "\n");
    fprintf(f, "frames      : %llu\n", st.frames);
    if (st.guest_cycles) {
        if (st.dynamic_guest_clock)
            fprintf(f, "guest cycles: %llu  (host-dependent dynamic-clock workload)\n",
                    st.guest_cycles);
        else
            fprintf(f, "guest cycles: %llu  (bit-exactness fingerprint -- MUST match across runs)\n",
                    st.guest_cycles);
    }
    if (st.dynamic_guest_clock)
        fprintf(f, "guest rate  : %.1f MHz average over %.3f emulated seconds\n",
                st.guest_mhz_average, st.guest_seconds);
    if (st.cpu_profile_valid) {
        fprintf(f, "guest insns : %llu  %.3f MIPS  %.3f modeled cycles/instruction\n",
                st.guest_instructions, st.guest_mips, st.guest_cpi);
        fprintf(f, "guest blocks: %llu  %.3f instructions/block\n",
                st.guest_blocks, st.instructions_per_block);
        fprintf(f, "block/frame : worst(min)=%.3f p1=%.3f p5=%.3f mean=%.3f "
                   "p95=%.3f p99=%.3f best(max)=%.3f instructions/block\n",
                st.frame_block_size_worst, st.frame_block_size_p1,
                st.frame_block_size_p5, st.frame_block_size_mean,
                st.frame_block_size_p95, st.frame_block_size_p99,
                st.frame_block_size_best);
        fprintf(f, "mode insns  : real=%llu protected-unpaged=%llu protected-paged=%llu vm86=%llu\n",
                st.cpu_mode_instructions[0], st.cpu_mode_instructions[1],
                st.cpu_mode_instructions[2], st.cpu_mode_instructions[3]);
    }
    fprintf(f, "wall time   : %.3f s\n", st.wall_s);
    fprintf(f, "throughput  : %.1f fps   %.1f eq-MHz (guest MHz emulated%s%s)\n",
            st.fps, st.eq_mhz,
            spec.system == jsm::systems::DREAMCAST
                ? "; 200 = Dreamcast realtime" : "",
            st.dynamic_guest_clock ? "; workload is host-dependent" : "");
    if (st.xbox_timing > 0) {
        fprintf(f, "xbox CPU    : %.1f MHz in real time (733 = an Xbox's; %s timing), idle %.1f%%, "
                   "%llu of %llu frames under 733 MHz",
                st.xbox_cpu_mhz, st.xbox_timing == 2 ? "uncapped" : "paced", st.xbox_idle_pct,
                st.xbox_slow_frames, st.xbox_frames);
        if (st.xbox_over_segments) fprintf(f, ", over the segments' frames");
        fputc('\n', f);
        fprintf(f, "time behind : %.1f ms over %.3f s of real time (%.2f%%), in the %llu frames behind: in code %.1f ms, "
                   "in the devices' turns %.1f ms; a frame's p99 %.2f ms, worst %.2f ms; at most %.2f ms on going idle\n",
                st.behind_ms, st.xbox_board_s, st.behind_pct, st.behind_frames, st.behind_code_ms, st.behind_gaps_ms,
                st.behind_frame_p99_ms, st.behind_frame_worst_ms, st.behind_at_idle_worst_ms);
        fprintf(f, "time ahead  : %.1f ms in the other %llu frames (the CPU faster than an Xbox's; not set "
                   "against the frames behind)\n",
                st.ahead_ms, st.xbox_frames - st.behind_frames);
    } else if (st.xbox_timing == 0) {
        fprintf(f, "xbox CPU    : %.1f MHz-equivalent (its fixed 733 MHz clock, run flat out), idle %.1f%%, "
                   "%llu of %llu frames slower than real time",
                st.xbox_cpu_mhz, st.xbox_idle_pct, st.xbox_slow_frames, st.xbox_frames);
        if (st.xbox_over_segments) fprintf(f, ", over the segments' frames");
        fputc('\n', f);
    }
    if (st.xbox_timing >= 0)
        fprintf(f, "guest flips : %llu (the GPU's flip increments; a game that shows its frames otherwise has none)\n",
                st.xbox_flips);
    if (jsm::pc_system(spec.system) && st.guest_presents) {
        const f64 triangles_per_present =
            static_cast<f64>(st.guest_triangles) /
            static_cast<f64>(st.guest_presents);
        fprintf(f, "guest Glide : %llu swaps, %.3f fps per emulated guest second; "
                   "%llu triangles (%.1f/swap)\n",
                st.guest_presents, st.guest_render_fps, st.guest_triangles,
                triangles_per_present);
    }
    if (st.present_skip && st.render_ms_mean > 0.0) {
        f64 serial = st.emu_ms_mean + st.render_ms_mean;
        f64 overlap = st.emu_ms_mean > st.render_ms_mean ? st.emu_ms_mean : st.render_ms_mean;
        fprintf(f, "\nframe decomposition (mean, ms):\n");
        fprintf(f, "  emu (CPU)    : %.3f\n", st.emu_ms_mean);
        fprintf(f, "  render       : %.3f\n", st.render_ms_mean);
        if (st.render_ms_mean > 0.0) {
            f64 path = st.render_ms_mean - st.gpu_busy_ms_mean; if (path < 0) path = 0;
            fprintf(f, "    GPU-busy   : %.3f  (actual shading; fence-wait)\n", st.gpu_busy_ms_mean);
            fprintf(f, "    path overhd: %.3f  (%.1f submit_wait/frame -- CPU-side record + per-pass fence/cmdbuf alloc + full GPU drains)\n",
                    path, st.submits_per_frame);
            if (st.decode_ms_worst > 0.0)
                fprintf(f, "    tex decode : mean %.3f  p99 %.3f  worst %.3f  (subset of render; what async decode moves off-thread)\n",
                        st.decode_ms_mean, st.decode_ms_p99, st.decode_ms_worst);
        }
        if (spec.system == jsm::systems::DREAMCAST) {
            // ~3.336M cycles/frame: eq-MHz = 3336 / ms.
            fprintf(f, "  serial sum   : %.3f  (~%.0f eq-MHz)  <- today (sync render)\n",
                    serial, serial > 0 ? 3336.0 / serial : 0.0);
            fprintf(f, "  async ceiling: %.3f  (~%.0f eq-MHz, max(emu,render))\n",
                    overlap, overlap > 0 ? 3336.0 / overlap : 0.0);
        } else {
            fprintf(f, "  serial sum   : %.3f  <- today (sync render)\n", serial);
            fprintf(f, "  async ceiling: %.3f  (max(emu,render))\n", overlap);
        }
    }
    if (st.gui_mt && st.emu_ms_mean > 0.0)
        fprintf(f, "\nemu (worker thread): %.3f ms/frame mean  (render+present cost lives in the interval stats below)\n",
                st.emu_ms_mean);
    fprintf(f, st.gui_mt && !st.present_skip
                   ? "\nframe time (GUI inter-present interval, ms -- displayed cadence):\n"
                   : st.gui_mt
                       ? "\nframe time (pipeline completion interval, ms):\n"
                       : "\nframe time (host wall, ms):\n");
    fprintf(f, "  best (min): %.3f\n", st.best_ms);
    fprintf(f, "  mean      : %.3f\n", st.mean_ms);
    fprintf(f, "  p95       : %.3f\n", st.p95_ms);
    fprintf(f, "  p99       : %.3f\n", st.p99_ms);
    fprintf(f, "  worst(max): %.3f\n", st.worst_ms);
    {
        const bool cad = st.is_cadence();
        fprintf(f, "  <=%.2fms : %.2f%%  (share of frames on time -- 60fps budget%s)\n",
                benchmark_budget_ms(cad), st.pct_le_1667,
                cad ? " +5% vsync-jitter tolerance (cadence mode)" : "");
    }

    if (!segments.empty()) {
        fprintf(f, "\n=== segments =====================================================\n");
        fprintf(f, "%-12s %7s %8s %7s %8s %8s %8s %8s %8s\n",
                "segment", "frames", "eq-MHz", "fps", "mean", "p95", "p99", "worst", "on-time");
        for (const auto &sg : segments) {
            fprintf(f, "%-12s %7llu %8.1f %7.1f %8.3f %8.3f %8.3f %8.3f %7.1f%%\n",
                    sg.label.c_str(), sg.frames, sg.eq_mhz, sg.fps,
                    sg.mean_ms, sg.p95_ms, sg.p99_ms, sg.worst_ms, sg.pct_le_1667);
        }
        if (st.cpu_profile_valid) {
            fprintf(f, "\nper-segment CPU ledger:\n");
            fprintf(f, "%-12s %12s %12s %9s %8s %9s %9s %9s %12s\n",
                    "segment", "instructions", "blocks", "MIPS", "CPI", "ins/block",
                    "frame min", "frame p95", "paged share");
            for (const auto &sg : segments) {
                const f64 paged = sg.guest_instructions
                    ? 100.0 * static_cast<f64>(sg.cpu_mode_instructions[2]) /
                          static_cast<f64>(sg.guest_instructions)
                    : 0.0;
                fprintf(f, "%-12s %12llu %12llu %9.3f %8.3f %9.3f %9.3f %9.3f %11.2f%%\n",
                        sg.label.c_str(), sg.guest_instructions, sg.guest_blocks,
                        sg.guest_mips, sg.guest_cpi, sg.instructions_per_block,
                        sg.frame_block_size_worst, sg.frame_block_size_p95, paged);
            }
        }
        fprintf(f, "\nper-segment frame range + CPU/GPU split (present-skip):\n");
        for (const auto &sg : segments)
            fprintf(f, "  %-12s frames [%llu,%llu)  CPU %.3f  GPU %.3f  render-total %.3f ms"
                       "  submits %.2f/frame\n",
                    sg.label.c_str(), sg.f_start, sg.f_end,
                    sg.emu_ms_mean, sg.gpu_busy_ms_mean,
                    sg.render_ms_mean, sg.submits_per_frame);
        if (spec.deterministic && st.native_compile_valid && !st.native_compile_async) {
            const auto gameplay = std::find_if(
                segments.begin(), segments.end(), [](const benchmark_stats &sg) {
                    return sg.label.find("game") != std::string::npos;
                });
            if (gameplay != segments.end() && gameplay->frames && gameplay->emu_ms_mean > 0.0) {
                const f64 compile_per_frame =
                    st.gameplay_native_compile_ms / static_cast<f64>(gameplay->frames);
                const f64 normalized_cpu = gameplay->emu_ms_mean - compile_per_frame;
                if (normalized_cpu > 0.0) {
                    const f64 normalized_eq =
                        static_cast<f64>(gameplay->guest_cycles) /
                        (normalized_cpu * static_cast<f64>(gameplay->frames)) / 1000.0;
                    fprintf(f,
                            "\nsynchronous JIT normalization (%s): compile %.3f ms total / "
                            "%.6f ms per frame; CPU %.6f -> %.6f ms; eq-MHz %.3f\n",
                            gameplay->label.c_str(), st.gameplay_native_compile_ms,
                            compile_per_frame, gameplay->emu_ms_mean, normalized_cpu,
                            normalized_eq);
                }
            }
        }
        if (spec.system == jsm::systems::XBOX) {
            fprintf(f, "\nxbox CPU and time behind (dynamic: MHz in real time; fixed: MHz-equivalent):\n");
            fprintf(f, "%-12s %7s %9s %7s %10s %9s %8s %9s %9s %7s\n", "segment", "timing", "CPU MHz", "idle",
                    "behind ms", "behind", "p99 ms", "worst ms", "ahead ms", "slow");
            for (const auto &sg : segments) {
                if (sg.xbox_timing < 0) continue;
                fprintf(f, "%-12s %7s %9.1f %6.1f%% %10.1f %8.2f%% %8.2f %9.2f %9.1f %6.1f%%\n", sg.label.c_str(),
                        sg.xbox_timing == 2 ? "uncap" : sg.xbox_timing == 1 ? "paced" : "fixed", sg.xbox_cpu_mhz,
                        sg.xbox_idle_pct, sg.behind_ms, sg.behind_pct, sg.behind_frame_p99_ms,
                        sg.behind_frame_worst_ms, sg.ahead_ms,
                        sg.xbox_frames ? 100.0 * static_cast<f64>(sg.xbox_slow_frames) / static_cast<f64>(sg.xbox_frames) : 0.0);
            }
        }
        if (jsm::pc_system(spec.system)) {
            fprintf(f, "\nguest Glide work (host-speed independent):\n");
            fprintf(f, "%-12s %10s %12s %14s %14s\n",
                    "segment", "swaps", "guest fps", "triangles", "tri/swap");
            for (const auto &sg : segments) {
                const f64 triangles_per_present = sg.guest_presents
                    ? static_cast<f64>(sg.guest_triangles) /
                          static_cast<f64>(sg.guest_presents)
                    : 0.0;
                fprintf(f, "%-12s %10llu %12.3f %14llu %14.1f\n",
                        sg.label.c_str(), sg.guest_presents, sg.guest_render_fps,
                        sg.guest_triangles, triangles_per_present);
            }
        }
    }
    fclose(f);
    printf("\n[benchmark] wrote %s\n", path.c_str());
    return path;
}

void benchmark_cleanup(const benchmark_spec &spec) {
    if (spec.tmp_dir.empty()) return;
    std::error_code ec; fs::remove_all(spec.tmp_dir, ec);
}

#ifdef _WIN32
namespace {
struct ppi_t { ULONG Number, MaxMhz, CurrentMhz, MhzLimit, MaxIdleState, CurrentIdleState; };
typedef LONG(WINAPI *CallNtPowerInformation_fn)(i32, PVOID, ULONG, PVOID, ULONG);
CallNtPowerInformation_fn p_cnpi = nullptr;
bool cnpi_resolve() {
    if (p_cnpi) return true;
    HMODULE m = LoadLibraryW(L"powrprof.dll");
    if (m) p_cnpi = reinterpret_cast<CallNtPowerInformation_fn>(reinterpret_cast<void *>(GetProcAddress(m, "CallNtPowerInformation")));
    return p_cnpi != nullptr;
}
// PDH "% Processor Performance": the counter that tracks boost/clamp on modern CPUs.
// PROCESSOR_POWER_INFORMATION.CurrentMhz reads a STATIC base on many AMD/Intel platforms.
typedef LONG(WINAPI *PdhOpenQueryW_fn)(const wchar_t *, ULONG_PTR, void **);
typedef LONG(WINAPI *PdhAddEnglishCounterW_fn)(void *, const wchar_t *, ULONG_PTR, void **);
typedef LONG(WINAPI *PdhCollectQueryData_fn)(void *);
struct pdh_fmt_t { DWORD CStatus; f64 value; }; // PDH_FMT_COUNTERVALUE, PDH_FMT_DOUBLE arm
typedef LONG(WINAPI *PdhGetFormattedCounterValue_fn)(void *, DWORD, DWORD *, pdh_fmt_t *);
PdhOpenQueryW_fn p_pdh_open = nullptr;
PdhAddEnglishCounterW_fn p_pdh_add = nullptr;
PdhCollectQueryData_fn p_pdh_collect = nullptr;
PdhGetFormattedCounterValue_fn p_pdh_get = nullptr;
void *pdh_query = nullptr; void *pdh_counter = nullptr; bool pdh_tried = false;
bool pdh_resolve() {
    if (p_pdh_get) return true;
    HMODULE m = LoadLibraryW(L"pdh.dll");
    if (!m) return false;
    p_pdh_open = reinterpret_cast<PdhOpenQueryW_fn>(reinterpret_cast<void *>(GetProcAddress(m, "PdhOpenQueryW")));
    p_pdh_add = reinterpret_cast<PdhAddEnglishCounterW_fn>(reinterpret_cast<void *>(GetProcAddress(m, "PdhAddEnglishCounterW")));
    p_pdh_collect = reinterpret_cast<PdhCollectQueryData_fn>(reinterpret_cast<void *>(GetProcAddress(m, "PdhCollectQueryData")));
    p_pdh_get = reinterpret_cast<PdhGetFormattedCounterValue_fn>(reinterpret_cast<void *>(GetProcAddress(m, "PdhGetFormattedCounterValue")));
    return p_pdh_open && p_pdh_add && p_pdh_collect && p_pdh_get;
}
f64 clk_sum = 0.0, clk_min = 0.0; i32 clk_n = 0; ULONG clk_base = 0; ULONGLONG clk_last_ms = 0;

ULONG base_mhz_now() { // nominal base from PROCESSOR_POWER_INFORMATION.MaxMhz
    if (!p_cnpi) return 0;
    SYSTEM_INFO si; GetSystemInfo(&si);
    DWORD ncpu = si.dwNumberOfProcessors; if (ncpu > 256) ncpu = 256;
    ppi_t ppi[256];
    if (p_cnpi(11 /* ProcessorInformation */, nullptr, 0, ppi, ncpu * sizeof(ppi_t)) != 0) return 0;
    ULONG base = 0;
    for (DWORD i = 0; i < ncpu; i++) if (ppi[i].MaxMhz > base) base = ppi[i].MaxMhz;
    return base;
}

void host_clock_open() {
    cnpi_resolve();
    if (!pdh_tried && pdh_resolve()) {
        pdh_tried = true;
        if (p_pdh_open(nullptr, 0, &pdh_query) == 0 &&
            p_pdh_add(pdh_query, L"\\Processor Information(_Total)\\% Processor Performance", 0, &pdh_counter) == 0)
            p_pdh_collect(pdh_query); // rate counter needs two collects for a value
        else { pdh_query = nullptr; pdh_counter = nullptr; }
    }
}
} // namespace

void benchmark_clock_begin() {
    clk_sum = 0.0; clk_min = 0.0; clk_n = 0; clk_last_ms = 0;
    cnpi_resolve();
    clk_base = base_mhz_now();
    host_clock_open();
}

u32 host_clock_base_mhz() {
    host_clock_open();
    if (!clk_base) clk_base = base_mhz_now();
    return clk_base;
}

f64 host_clock_mhz() {
    host_clock_open();
    if (!clk_base) clk_base = base_mhz_now();
    f64 mhz = 0.0;
    if (pdh_counter && p_pdh_collect(pdh_query) == 0) {
        pdh_fmt_t fv{};
        if (p_pdh_get(pdh_counter, 0x0200 /* PDH_FMT_DOUBLE */, nullptr, &fv) == 0 && fv.value > 0.0)
            mhz = static_cast<f64>(clk_base) * fv.value / 100.0; // % of base -> effective MHz (boost > 100%)
    }
    if (mhz <= 0.0 && p_cnpi) { // CurrentMhz: static on some platforms
        SYSTEM_INFO si; GetSystemInfo(&si);
        DWORD ncpu = si.dwNumberOfProcessors; if (ncpu > 256) ncpu = 256;
        ppi_t ppi[256];
        if (p_cnpi(11, nullptr, 0, ppi, ncpu * sizeof(ppi_t)) == 0)
            for (DWORD i = 0; i < ncpu; i++) if (ppi[i].CurrentMhz > mhz) mhz = ppi[i].CurrentMhz;
    }
    return mhz;
}

void benchmark_clock_sample() {
    ULONGLONG now = GetTickCount64();
    if (now - clk_last_ms < 1000) return;
    clk_last_ms = now;
    const f64 mhz = host_clock_mhz();
    if (mhz <= 0.0) return;
    clk_sum += mhz; clk_n++;
    if (clk_min == 0.0 || mhz < clk_min) clk_min = mhz;
}

void benchmark_clock_finalize(benchmark_stats &st) {
    if (!clk_n) return;
    st.cpu_mhz_mean = clk_sum / clk_n;
    st.cpu_mhz_min = clk_min;
    st.cpu_mhz_base = clk_base;
    st.cpu_clock_samples = clk_n;
    st.throttled = clk_base != 0 && clk_min < 0.85 * static_cast<f64>(clk_base);
}
#else
void benchmark_clock_begin() {}
void benchmark_clock_sample() {}
void benchmark_clock_finalize(benchmark_stats &) {}
u32 host_clock_base_mhz() { return 0; }
#if defined(__linux__)
// The cores' clocks as the kernel gives them, their mean (a handheld's drop when its power profile changes).
f64 host_clock_mhz() {
    f64 sum = 0.0;
    i32 known = 0;
    for (i32 cpu = 0; cpu < 64; ++cpu) {
        char path[80];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
        std::FILE *file = std::fopen(path, "r");
        if (!file) break;
        long khz = 0;
        if (std::fscanf(file, "%ld", &khz) == 1 && khz > 0) sum += static_cast<f64>(khz) / 1000.0, ++known;
        std::fclose(file);
    }
    return known ? sum / known : 0.0;
}
#else
f64 host_clock_mhz() { return 0.0; }
#endif
#endif
