#include "bug_report.h"
#include "legacy_text.h"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <vector>

#include <SDL3/SDL.h>
#include "application.h"
#include "console_log.h"
#include "helpers/build_info.h"
#include "helpers/debug.h"
#include "helpers/host_info.h"
#include "helpers/user.h"
#include "miniz.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <pwd.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;

namespace {
constexpr u64 text_limit = 32ull << 20;

struct user_spellings {
    std::vector<std::string> homes;
    std::vector<std::string> names;
};

struct report_plan {
    fs::path zip;
    fs::path old_log;
    fs::path perf_logs[2];
    fs::path ini;
    fs::path screenshot;
    std::vector<std::pair<fs::path, std::string>> captures; // .nvxf files, and what each is
    std::string no_capture;                                 // why an Xbox game's report has none
    std::vector<std::string> summary;
    user_spellings user;
};

bool separator(char c) { return c == '/' || c == '\\'; }
char ascii_lower(char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; }
bool ascii_alnum(char c) { return (c >= '0' && c <= '9') || (ascii_lower(c) >= 'a' && ascii_lower(c) <= 'z'); }
bool name_char(char c) { return ascii_alnum(c) || c == '_' || c == '-' || static_cast<u8>(c) >= 0x80; }

bool same_text(std::string_view a, std::string_view b) {
    return a.size() == b.size() &&
           std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) { return ascii_lower(x) == ascii_lower(y); });
}

std::string utf8(const fs::path &path) {
    const std::u8string text = path.u8string();
    return std::string(text.begin(), text.end());
}

size_t spelled(std::string_view text, size_t at, std::string_view needle) {
    size_t t = at, n = 0;
    while (n < needle.size()) {
        if (t >= text.size()) return 0;
        if (separator(needle[n])) {
            if (!separator(text[t])) return 0;
            while (n < needle.size() && separator(needle[n])) ++n;
            while (t < text.size() && separator(text[t])) ++t;
        } else {
            if (ascii_lower(text[t]) != ascii_lower(needle[n])) return 0;
            ++t;
            ++n;
        }
    }
    return t - at;
}

std::string scrub(std::string_view text, const user_spellings &user) {
    std::string out;
    out.reserve(text.size());
    size_t at = 0;
    const auto ends_there = [&](size_t end) { return end == text.size() || !name_char(text[end]); };
    while (at < text.size()) {
        size_t taken = 0;
        for (const std::string &home : user.homes) {
            const size_t length = spelled(text, at, home);
            if (length && ends_there(at + length)) {
                out += "<home>";
                taken = length;
                break;
            }
        }
        if (!taken && at && separator(text[at - 1]))
            for (const std::string &name : user.names) {
                const size_t length = spelled(text, at, name);
                if (length && ends_there(at + length)) {
                    out += "<user>";
                    taken = length;
                    break;
                }
            }
        if (taken) {
            at += taken;
        } else {
            out += text[at];
            ++at;
        }
    }
    return out;
}

bool has_name(std::string_view text, const user_spellings &user) {
    for (const std::string &name : user.names)
        for (size_t at = 0; at + name.size() <= text.size(); ++at)
            if (same_text(text.substr(at, name.size()), name)) return true;
    return false;
}

std::string last_component(std::string_view path) {
    const size_t cut = path.find_last_of("/\\");
    return std::string(cut == std::string_view::npos ? path : path.substr(cut + 1));
}

void add_spelling(std::vector<std::string> &to, std::string text) {
    if (text.empty()) return;
    for (const std::string &had : to)
        if (same_text(had, text)) return;
    to.push_back(std::move(text));
}

// A name of one character: Android's home, /storage/emulated/0.
void add_name(user_spellings &user, std::string name) {
    if (name.size() >= 2) add_spelling(user.names, std::move(name));
}

void add_home(user_spellings &user, std::string home) {
    while (!home.empty() && separator(home.back())) home.pop_back();
    if (home.find_first_of("/\\") == std::string::npos || last_component(home).empty()) return;
    add_name(user, last_component(home));
    add_spelling(user.homes, std::move(home));
}

#if defined(_WIN32)
std::string narrow(const std::wstring &wide, UINT code_page) {
    const i32 length = WideCharToMultiByte(code_page, 0, wide.c_str(), static_cast<i32>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (length <= 0) return {};
    std::string out(static_cast<size_t>(length), '\0');
    WideCharToMultiByte(code_page, 0, wide.c_str(), static_cast<i32>(wide.size()), out.data(), length, nullptr, nullptr);
    return out;
}
// Windows' programs write a path in the code page or in UTF-8, and a folder by its short (8.3) name as well.
std::vector<std::wstring> windows_forms(const wchar_t *variable, bool short_name) {
    std::vector<std::wstring> forms;
    const wchar_t *value = _wgetenv(variable);
    if (!value || !*value) return forms;
    forms.emplace_back(value);
    wchar_t shorter[MAX_PATH];
    const DWORD length = short_name ? GetShortPathNameW(value, shorter, MAX_PATH) : 0;
    if (length && length < MAX_PATH) forms.emplace_back(shorter, length);
    return forms;
}
#endif

user_spellings user_now() {
    user_spellings user;
    add_home(user, get_user_dir());
#if defined(_WIN32)
    // The system's ANSI code page: CP_ACP is UTF-8 under the manifest, and an older build's log used the other.
    const UINT ansi = legacy_text::system_ansi_code_page() ? legacy_text::system_ansi_code_page() : CP_ACP;
    for (const std::wstring &form : windows_forms(L"USERPROFILE", true)) {
        add_home(user, narrow(form, ansi));
        add_home(user, narrow(form, CP_UTF8));
    }
    for (const std::wstring &form : windows_forms(L"USERNAME", false)) {
        add_name(user, narrow(form, ansi));
        add_name(user, narrow(form, CP_UTF8));
    }
#else
    // A home that is a link (Fedora's /home, a link to /var/home) is written by either path.
    std::error_code error;
    const fs::path real = fs::canonical(fs::path(get_user_dir()), error);
    if (!error) add_home(user, real.string());
    std::vector<char> buffer(16384);
    passwd entry{};
    passwd *found = nullptr;
    if (getpwuid_r(getuid(), &entry, buffer.data(), buffer.size(), &found) == 0 && found && found->pw_name)
        add_name(user, found->pw_name);
#endif
    std::sort(user.homes.begin(), user.homes.end(), [](const std::string &a, const std::string &b) { return a.size() > b.size(); });
    return user;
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
    return std::strftime(text, sizeof text, format, &local) ? std::string(text) : std::string();
}

std::string name_piece(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (ascii_alnum(c)) out += c;
        else if (!out.empty() && out.back() != '-') out += '-';
        if (out.size() >= 48) break;
    }
    while (!out.empty() && out.back() == '-') out.pop_back();
    return out;
}

std::string size_text(u64 bytes) {
    char text[32];
    if (bytes < 1024) std::snprintf(text, sizeof text, "%llu bytes", static_cast<unsigned long long>(bytes));
    else if (bytes < (1ull << 20)) std::snprintf(text, sizeof text, "%.1f KB", static_cast<f64>(bytes) / 1024.0);
    else std::snprintf(text, sizeof text, "%.1f MB", static_cast<f64>(bytes) / 1048576.0);
    return text;
}

std::string row(const char *label, const std::string &value) {
    char text[24];
    std::snprintf(text, sizeof text, "%-12s: ", label);
    return text + value;
}

fs::path newest_file(const fs::path &dir, std::string_view extension) {
    fs::path newest;
    fs::file_time_type newest_time{};
    std::error_code error;
    for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
        std::error_code entry_error;
        if (!it->is_regular_file(entry_error) || !same_text(utf8(it->path().extension()), extension)) continue;
        const fs::file_time_type time = it->last_write_time(entry_error);
        if (entry_error) continue;
        if (newest.empty() || time > newest_time) {
            newest = it->path();
            newest_time = time;
        }
    }
    return newest;
}

bool read_file(const fs::path &path, u64 limit, std::string &out, u64 &left_out) {
    left_out = 0;
    std::ifstream file(path, std::ios::binary);
    if (!file) return false;
    file.seekg(0, std::ios::end);
    const std::streamoff size = file.tellg();
    if (size < 0) return false;
    const u64 total = static_cast<u64>(size);
    left_out = total > limit ? total - limit : 0;
    file.seekg(static_cast<std::streamoff>(left_out), std::ios::beg);
    out.resize(static_cast<size_t>(total - left_out));
    file.read(out.data(), static_cast<std::streamsize>(out.size()));
    out.resize(static_cast<size_t>(file.gcount()));
    return true;
}

std::FILE *open_file(const fs::path &path, const char *mode) {
#if defined(_WIN32)
    wchar_t wide[8]{};
    for (i32 i = 0; mode[i] && i < 7; ++i) wide[i] = static_cast<wchar_t>(mode[i]);
    return _wfopen(path.c_str(), wide);
#else
    return std::fopen(path.c_str(), mode);
#endif
}

std::vector<std::string> summary_lines(imgui_emusyne_app &app, full_system *f) {
    std::vector<std::string> lines;
    lines.push_back("Bug report, saved " + local_time("%Y-%m-%d %H:%M:%S"));
    lines.push_back(row("build", emusyne::build::version_line()));
    for (const std::string &line : host_info_lines()) lines.push_back(row("host", line));
    if (const std::string gpu = app.gpu_description(); !gpu.empty()) lines.push_back(row("GPU", gpu));
    if (!f) {
        lines.push_back(row("game", "none running"));
        return lines;
    }
    const std::string label = f->construction_request.mode ? std::string(f->construction_request.mode->label)
                                                           : std::string(AppSettings::sys_to_label(f->sys->kind));
    lines.push_back(row("system", label + " (" + AppSettings::sys_to_cli(f->sys->kind) + ")"));
    if (!f->machine_bundle_name.empty()) lines.push_back(row("machine", f->machine_bundle_name));
    lines.push_back(row("game", f->display_name().empty() ? std::string("(no title)") : f->display_name()));
    const std::string file = f->xbox_disc().empty() ? f->launch_path : f->xbox_disc();
    if (!file.empty()) lines.push_back(row("image file", utf8(fs::path(file).filename())));
    if (f->sys->kind == jsm::systems::XBOX) {
        const std::string game_id = f->game_settings_id();
        lines.push_back(row("render scale", xbox_render_scale_name(app.settings, game_id,
                                                                   xbox_render_scale_setting(app.settings, game_id))));
        lines.push_back(row("picture shape", xbox_picture_shape_name(xbox_picture_shape_setting(app.settings, game_id))));
        lines.push_back(row("tiny blur targets", xbox_tiny_targets_name(app.settings, xbox_tiny_targets_setting(app.settings, game_id))));
    }
    return lines;
}

bool write_report(const report_plan &p, std::string &outcome, u64 &bytes) {
    std::fprintf(stderr, "[bug-report] saving %s\n", utf8(p.zip).c_str());
    std::error_code error;
    fs::create_directories(p.zip.parent_path(), error);
    std::FILE *file = open_file(p.zip, "wb");
    if (!file) {
        outcome = "Cannot write " + utf8(p.zip);
        return false;
    }
    mz_zip_archive zip{};
    bool ok = mz_zip_writer_init_cfile(&zip, file, 0);
    std::vector<std::string> listed, left_out;
    const auto add = [&](const char *entry, const std::string &data, mz_uint level, const std::string &what) {
        if (!ok) return;
        ok = mz_zip_writer_add_mem(&zip, entry, data.data(), data.size(), level);
        listed.push_back(std::string(entry) + ": " + what + ", " + size_text(data.size()));
    };
    const auto add_text = [&](const char *entry, const fs::path &path, const std::string &what) {
        std::string text;
        u64 cut = 0;
        if (path.empty() || !read_file(path, text_limit, text, cut)) {
            left_out.push_back(std::string(entry) + ": none");
            return;
        }
        if (cut) {
            const size_t line = text.find('\n');
            text.erase(0, line == std::string::npos ? 0 : line + 1);
            text.insert(0, "[bug report] the first " + size_text(cut) + " of this file were left out\n");
        }
        add(entry, scrub(text, p.user), MZ_DEFAULT_LEVEL, what);
    };
    const auto add_binary = [&](const char *entry, const fs::path &path, mz_uint level, const std::string &what) {
        std::string data;
        u64 cut = 0;
        if (read_file(path, ~0ull, data, cut)) add(entry, data, level, what);
        else left_out.push_back(std::string(entry) + ": could not be read");
    };

    const std::string log = console_log::contents();
    if (!log.empty()) add("emusyne-log.txt", scrub(log, p.user), MZ_DEFAULT_LEVEL, "this run's console output");
    else left_out.push_back("emusyne-log.txt: this run's console output was not kept");
    add_text("emusyne-log.old.txt", p.old_log, "the last run's console output");
    add_text("perf_log.txt", p.perf_logs[0], "how each game ran");
    add_text("perf_log.old.txt", p.perf_logs[1], "how each game ran, older");
    const std::string ini_name = utf8(p.ini.filename());
    add_text(ini_name.c_str(), p.ini, "the settings");
    if (!p.screenshot.empty())
        add_binary("screenshot.png", p.screenshot, MZ_NO_COMPRESSION,
                   "the game's newest screenshot (" + scrub(utf8(p.screenshot.filename()), p.user) + ")");
    else
        left_out.push_back("screenshot.png: no screenshot of this game");
    for (size_t n = 0; n < p.captures.size(); ++n) {
        const auto &[nvxf, what] = p.captures[n];
        const std::string entry = n ? "inspector-capture-" + std::to_string(n + 1) : "inspector-capture";
        add_binary((entry + ".nvxf").c_str(), nvxf, MZ_BEST_SPEED, what + " (" + scrub(utf8(nvxf.filename()), p.user) + ")");
        add_text((entry + ".txt").c_str(), fs::path(nvxf).replace_extension(".txt"), "that capture's frame as text");
    }
    if (!p.no_capture.empty()) left_out.push_back("inspector-capture.nvxf: " + p.no_capture);

    std::string summary;
    for (const std::string &line : p.summary) summary += line + "\n";
    summary += row("files", std::to_string(listed.size() + 1) + ", with this one") + "\n";
    for (const std::string &line : listed) summary += "  " + line + "\n";
    if (!left_out.empty()) summary += row("left out", std::to_string(left_out.size())) + "\n";
    for (const std::string &line : left_out) summary += "  " + line + "\n";
    const std::string scrubbed = scrub(summary, p.user);
    ok = ok && mz_zip_writer_add_mem(&zip, "summary.txt", scrubbed.data(), scrubbed.size(), MZ_DEFAULT_LEVEL);
    ok = ok && mz_zip_writer_finalize_archive(&zip);
    ok = mz_zip_writer_end(&zip) && ok;
    ok = std::fclose(file) == 0 && ok;
    if (!ok) {
        fs::remove(p.zip, error);
        outcome = "Could not write all of " + utf8(p.zip);
        return false;
    }
    outcome = utf8(p.zip);
    bytes = fs::file_size(p.zip, error);
    if (error) bytes = 0;
    std::fprintf(stderr, "[bug-report] saved %s (%zu files)\n", outcome.c_str(), listed.size() + 1);
    return true;
}
}

bug_report::~bug_report()
{
    if (worker.joinable()) worker.join();
}

fs::path bug_report::folder(imgui_emusyne_app &app) { return fs::path(app.settings.ini_folder_path()) / "bug-reports"; }

void bug_report::open_folder(imgui_emusyne_app &app) { SDL_OpenURL(("file://" + utf8(folder(app))).c_str()); }

std::string bug_report::advice() const
{
    if (last_failed || last.empty()) return {};
    // What GitHub takes as an attachment.
    if (last_bytes > 25'000'000)
        return "It is " + size_text(last_bytes) + ", more than GitHub takes (25 MB): put it on a file sharing site, and "
               "the link in the bug report.";
    return "Add this file (" + size_text(last_bytes) + ") to the bug report: drag it onto the issue's page.";
}

// Opened from the console's menu, it stays paused only while that menu is still open.
bool bug_report::pauses_after(const imgui_emusyne_app &app) const
{
    return capturing() && pause_after && (!from_menu || app.console.in_menu());
}

bool bug_report::make(imgui_emusyne_app &app, bool with_capture, bool open_folder)
{
    if (busy()) return false;
    open_when_done = open_folder;
    full_system *const f = app.fsys;
    const bool draws = f && f->sys && f->sys->kind == jsm::systems::XBOX && app.xbox_host_renderer && !::dbg.do_break &&
                       f->machine && f->machine->devices && f->machine->devices->power_state() == SPS_on;
    app.xbox_capture.for_report.clear();
    app.xbox_capture.message.clear();
    if (!with_capture || !draws) {
        write(app, with_capture);
        return true;
    }
    capture_of = f;
    from_menu = app.console.in_menu();
    pause_after = f->run_state != FSS_play;
    if (!app.xbox_capture.wanted) app.xbox_capture.wanted = 1; // else a hotkey's is under way, and serves
    app.xbox_capture.asked_at = ImGui::GetTime();
    app.xbox_capture.flips_before.reset();
    if (pause_after) app.do_play();
    return true;
}

void bug_report::write(imgui_emusyne_app &app, bool with_capture)
{
    report_plan plan;
    full_system *const f = app.fsys && app.fsys->sys ? app.fsys : nullptr;
    plan.user = user_now();
    std::string name;
    if (f) {
        name = name_piece(AppSettings::sys_to_cli(f->sys->kind));
        const std::string game = name_piece(f->screenshot_game());
        if (!game.empty() && !has_name(game, plan.user)) name += (name.empty() ? "" : "-") + game;
    }
    if (name.empty()) name = "emusyne";
    name += "-" + local_time("%Y%m%d-%H%M%S");
    const fs::path folder_path = folder(app);
    plan.zip = folder_path / (name + ".zip");
    std::error_code error;
    for (i32 n = 2; fs::exists(plan.zip, error) && n < 100; ++n)
        plan.zip = folder_path / (name + "-" + std::to_string(n) + ".zip");
    plan.old_log = console_log::old_path();
    const fs::path perf_folder = fs::path(app.perf_log_file()).parent_path();
    plan.perf_logs[0] = perf_folder / "perf_log.txt";
    plan.perf_logs[1] = perf_folder / "perf_log.old.txt";
    plan.ini = app.settings.ini_path();
    if (f) plan.screenshot = newest_file(f->screenshot_folder(), ".png");
    if (f && f->sys->kind == jsm::systems::XBOX) {
        const auto &c = app.xbox_capture;
        const fs::path captures = f->game_folder(fs::path(app.settings.ini_folder_path()) / "inspector");
        if (!with_capture) plan.no_capture = "not asked for";
        else if (c.for_report.empty()) plan.no_capture = c.message.empty() ? "the game was not drawing" : c.message;
        else plan.captures.push_back({c.for_report, "the game's frame as the report was made, for the Render Inspector"});
        // The last one saved by hand in this run, of this game.
        if (with_capture && !c.by_hand.empty() && c.by_hand.parent_path() == captures && fs::exists(c.by_hand, error))
            plan.captures.push_back({c.by_hand, "the last Render Inspector capture made by hand"});
    }
    plan.summary = summary_lines(app, f);

    done.store(false);
    worker = std::thread([this, p = std::move(plan)] {
        outcome_bytes = 0;
        outcome_failed = !write_report(p, outcome, outcome_bytes);
        done.store(true, std::memory_order_release);
    });
}

void bug_report::poll(imgui_emusyne_app &app)
{
    if (capturing()) {
        auto &c = app.xbox_capture;
        const bool here = app.fsys == capture_of;
        // take_xbox_capture gives up after capture_seconds; this is for a game whose renderer went first.
        if (here && c.wanted && ImGui::GetTime() - c.asked_at < capture_seconds + 2.0) return;
        c.wanted = 0;
        if (here && pauses_after(app) && app.fsys->run_state == FSS_play) app.do_pause();
        capture_of = nullptr;
        write(app, true);
    }
    if (!worker.joinable() || !done.load(std::memory_order_acquire)) return;
    worker.join();
    last = outcome;
    last_bytes = outcome_bytes;
    last_failed = outcome_failed;
    if (open_when_done && !last_failed) open_folder(app);
}
