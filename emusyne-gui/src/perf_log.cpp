#include "perf_log.h"

#include <algorithm>
#include <chrono>
#include <cstdarg>
#include <ctime>
#include <filesystem>
#include "helpers/int.h"

namespace fs = std::filesystem;

namespace {
constexpr std::uintmax_t rotate_bytes = 1u << 20;
constexpr i32 window_seconds = 10;
enum column { emu_fps, game_fps, speed, guest_mhz, idle, cpu_ms, gpu_ms, wait_ms, gpu_load, scale, host_mhz, present_fps, columns };

std::FILE *open_file(const fs::path &path, const char *mode) {
#if defined(_WIN32)
    wchar_t wide[8]{};
    for (i32 i = 0; mode[i] && i < 7; ++i) wide[i] = wchar_t(mode[i]);
    return _wfopen(path.c_str(), wide);
#else
    return std::fopen(path.c_str(), mode);
#endif
}

f64 steady_seconds() {
    return std::chrono::duration<f64>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::string local_time(const char *format) {
    const std::time_t now = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char text[64];
    return std::strftime(text, sizeof text, format, &local) ? std::string(text) : std::string("?");
}

std::string duration(f64 seconds) {
    const long s = static_cast<long>(seconds + 0.5);
    char text[32];
    if (s >= 3600) std::snprintf(text, sizeof text, "%ld:%02ld:%02ld", s / 3600, s / 60 % 60, s % 60);
    else std::snprintf(text, sizeof text, "%ld:%02ld", s / 60, s % 60);
    return text;
}

std::string cell(f64 sum, i32 known, i32 decimals, const char *suffix = "") {
    if (!known) return "-";
    char text[32];
    std::snprintf(text, sizeof text, "%.*f%s", decimals, sum / known, suffix);
    return text;
}

f64 field(const perf_log_second &s, i32 c) {
    switch (c) {
    case emu_fps: return s.emu_fps;
    case game_fps: return s.game_fps;
    case speed: return s.speed;
    case guest_mhz: return s.guest_mhz;
    case idle: return s.idle;
    case cpu_ms: return s.cpu_ms;
    case gpu_ms: return s.gpu_ms;
    case wait_ms: return s.wait_ms;
    case gpu_load: return s.gpu_load;
    case scale: return s.scale;
    case host_mhz: return s.host_mhz;
    default: return s.present_fps;
    }
}

std::vector<f64> known_values(const std::vector<perf_log_second> &seconds, i32 c) {
    std::vector<f64> out;
    for (const perf_log_second &s : seconds)
        if (field(s, c) >= 0) out.push_back(field(s, c));
    return out;
}
f64 mean(const std::vector<f64> &v) {
    f64 sum = 0;
    for (f64 x : v) sum += x;
    return v.empty() ? 0 : sum / static_cast<f64>(v.size());
}
f64 low(std::vector<f64> v, f64 share) {
    std::sort(v.begin(), v.end());
    return v[static_cast<std::size_t>(share * static_cast<f64>(v.size() - 1))];
}

bool last_game_unended(const fs::path &path) {
    std::FILE *f = open_file(path, "rb");
    if (!f) return false;
    std::string tail(64 * 1024, '\0');
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    const long from = size > static_cast<long>(tail.size()) ? size - static_cast<long>(tail.size()) : 0;
    std::fseek(f, from, SEEK_SET);
    tail.resize(std::fread(tail.data(), 1, tail.size(), f));
    std::fclose(f);
    const auto at_line = [&](const char *mark) {
        std::size_t found = tail.rfind(std::string("\n") + mark);
        if (found != std::string::npos) return static_cast<long>(found);
        return tail.rfind(mark, 0) == 0 ? 0L : -1L;
    };
    const long begun = at_line(">>");
    return begun >= 0 && begun > at_line("<<");
}
}

bool perf_log::open(const std::string &folder) {
    if (file) return true;
    std::error_code error;
    const fs::path where = fs::path(folder) / "perf_log.txt";
    fs::create_directories(where.parent_path(), error);
    const bool unended = fs::exists(where, error) && last_game_unended(where);
    if (fs::exists(where, error) && fs::file_size(where, error) > rotate_bytes && !error) {
        const fs::path old = fs::path(folder) / "perf_log.old.txt";
        fs::remove(old, error);
        fs::rename(where, old, error);
    }
    file = open_file(where, "a");
    if (!file) return false;
    path = where.string();
    if (unended) line("<< not ended: the program crashed or was stopped");
    return true;
}

void perf_log::line(const char *format, ...) {
    if (!file) return;
    va_list args;
    va_start(args, format);
    std::vfprintf(file, format, args);
    va_end(args);
    std::fputc('\n', file);
    std::fflush(file);
}

std::string perf_log::clock_now() const { return local_time("%H:%M:%S"); }

void perf_log::write_program() {
    program_written = true;
    line("");
    line("==================================================================================================");
    line("== %s", local_time("%Y-%m-%d %H:%M:%S").c_str());
    for (const std::string &text : program) line("   %s", text.c_str());
}

void perf_log::begin_game(const std::string &title, const std::vector<std::string> &details) {
    if (!file) return;
    if (game_open) end_game("another game");
    if (!program_written) write_program();
    line("");
    line(">> %s  %s", clock_now().c_str(), title.c_str());
    for (const std::string &text : details) line("   %s", text.c_str());
    line("   %-8s  %8s %6s %6s %7s %7s %5s %7s %7s %6s %5s %5s %8s %7s", "time", "game fps", "low", "speed", "emu fps",
         "CPU MHz", "idle", "CPU ms", "GPU ms", "wait", "GPU%", "scale", "host MHz", "present");
    game_open = true;
    game_start = steady_seconds();
    played_seconds = other_seconds = 0;
    ten = {};
    seconds.clear();
}

void perf_log::add_second(const perf_log_second &second) {
    if (!game_open) return;
    if (!second.counted) {
        ++other_seconds;
        return;
    }
    ++played_seconds;
    seconds.push_back(second);
    ++ten.seconds;
    for (i32 c = 0; c < columns; ++c)
        if (field(second, c) >= 0) {
            ten.sum[c] += field(second, c);
            ++ten.known[c];
        }
    if (second.game_fps >= 0 && (ten.low_game_fps < 0 || second.game_fps < ten.low_game_fps)) ten.low_game_fps = second.game_fps;
    ten.longest_ms = std::max(ten.longest_ms, second.longest_ms);
    if (!second.parts.empty()) {
        if (ten.parts.size() != second.parts.size()) ten.parts = second.parts, ten.parts_known = 1;
        else {
            for (std::size_t i = 0; i < ten.parts.size(); ++i) ten.parts[i].second += second.parts[i].second;
            ++ten.parts_known;
        }
    }
    if (ten.seconds >= window_seconds) flush_window();
}

void perf_log::flush_window() {
    if (!ten.seconds) return;
    const auto at = [&](i32 c, i32 decimals, const char *suffix = "") { return cell(ten.sum[c], ten.known[c], decimals, suffix); };
    const std::string lowest = ten.low_game_fps >= 0 ? cell(ten.low_game_fps, 1, 1) : "-";
    std::string tail;
    char text[48];
    if (ten.longest_ms >= 0) std::snprintf(text, sizeof text, "  longest %.0f ms;", ten.longest_ms), tail += text;
    for (const auto &[name, sum] : ten.parts) std::snprintf(text, sizeof text, " %s %.0f%%", name, sum / ten.parts_known), tail += text;
    line("   %-8s  %8s %6s %6s %7s %7s %5s %7s %7s %6s %5s %5s %8s %7s%s", clock_now().c_str(), at(game_fps, 1).c_str(),
         lowest.c_str(), at(speed, 0, "%").c_str(), at(emu_fps, 1).c_str(), at(guest_mhz, 0).c_str(), at(idle, 0, "%").c_str(),
         at(cpu_ms, 1).c_str(), at(gpu_ms, 1).c_str(), at(wait_ms, 1).c_str(), at(gpu_load, 0, "%").c_str(),
         at(scale, 2, "x").c_str(), at(host_mhz, 0).c_str(), at(present_fps, 1).c_str(), tail.c_str());
    ten = {};
}

void perf_log::note(const std::string &what) {
    if (game_open) line("   %-8s  %s", clock_now().c_str(), what.c_str());
}

void perf_log::end_game(const std::string &why) {
    if (!game_open) return;
    flush_window();
    game_open = false;
    line("<< %s  %s: played %s, paused, in a menu or minimized %s", clock_now().c_str(), why.c_str(),
         duration(played_seconds).c_str(), duration(other_seconds).c_str());
    if (seconds.empty()) return;
    const std::vector<f64> fps = known_values(seconds, game_fps);
    std::vector<f64> drew;
    for (f64 v : fps)
        if (v > 0) drew.push_back(v);
    const std::size_t blank = fps.size() - drew.size();
    if (!drew.empty())
        line("   game fps  : mean %.1f, 5%% low %.1f, 1%% low %.1f, lowest second %.1f, over the %zu seconds that drew; "
             "%zu drew no frame", mean(drew), low(drew, 0.05), low(drew, 0.01), low(drew, 0.0), drew.size(), blank);
    else if (blank)
        line("   game fps  : no frame in %zu seconds", blank);
    const std::vector<f64> rate = known_values(seconds, speed), machine = known_values(seconds, emu_fps);
    if (!rate.empty()) {
        const auto slow = std::count_if(rate.begin(), rate.end(), [](f64 v) { return v < 95.0; });
        line("   speed     : mean %.0f%%, under 95%% in %.0f%% of the seconds%s", mean(rate),
             100.0 * static_cast<f64>(slow) / static_cast<f64>(rate.size()),
             machine.empty() ? "" : (", machine " + cell(mean(machine), 1, 1) + " fps").c_str());
    } else if (!machine.empty()) {
        line("   speed     : machine %.1f fps, lowest second %.1f", mean(machine), low(machine, 0.0));
    }
    const std::vector<f64> cpu = known_values(seconds, cpu_ms), gpu = known_values(seconds, gpu_ms),
                              wait = known_values(seconds, wait_ms), load = known_values(seconds, gpu_load);
    if (!cpu.empty() || !gpu.empty()) {
        std::string text = "   frame cost:";
        char part[96];
        if (!cpu.empty()) {
            std::snprintf(part, sizeof part, " CPU %.1f ms (worst second %.1f)", mean(cpu), low(cpu, 1.0));
            text += part;
        }
        if (!gpu.empty()) {
            std::snprintf(part, sizeof part, "%s GPU %.1f ms (worst %.1f)", cpu.empty() ? "" : ",", mean(gpu), low(gpu, 1.0));
            text += part;
        }
        if (!wait.empty()) {
            std::snprintf(part, sizeof part, ", wait %.1f ms", mean(wait));
            text += part;
        }
        if (!load.empty()) {
            std::snprintf(part, sizeof part, "; GPU load %.0f%%", mean(load));
            text += part;
        }
        line("%s", text.c_str());
    }
    const std::vector<f64> mhz = known_values(seconds, guest_mhz), idles = known_values(seconds, idle);
    if (!mhz.empty())
        line("   guest CPU : %.0f MHz%s", mean(mhz), idles.empty() ? "" : (", " + cell(mean(idles), 1, 0, "% idle")).c_str());
    const std::vector<f64> scales = known_values(seconds, scale), presents = known_values(seconds, present_fps);
    if (!scales.empty() && low(scales, 0.0) == low(scales, 1.0))
        line("   render    : scale %.2fx", low(scales, 0.0));
    else if (!scales.empty())
        line("   render    : scale %.2fx-%.2fx (mean %.2fx)", low(scales, 0.0), low(scales, 1.0), mean(scales));
    if (!presents.empty()) line("   window    : %.1f presents a second", mean(presents));
    const std::vector<f64> host = known_values(seconds, host_mhz);
    if (!host.empty()) line("   host CPU  : mean %.0f MHz, lowest second %.0f MHz", mean(host), low(host, 0.0));
    seconds.clear();
}

void perf_log::close(const std::string &why) {
    if (!file) return;
    end_game(why);
    if (program_written) line("== %s %s", clock_now().c_str(), why.c_str());
    std::fclose(file);
    file = nullptr;
}
