#include "xbox360_saves_page.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>

#include "application.h"
#include "exit_signals.h"
#include "helpers/fatx/xbox360_content.h"
#include "helpers/hardware_session.h"
#include "imgui.h"
#include "qcow2_host.h"
#include "raw_disc_source.h"
#include "xbox360_game_content.h"

namespace fs = std::filesystem;
namespace gc = xbox360_game_content;
namespace sb = xbox360_save_backups;

namespace {

constexpr u64 LARGE = u64{10} << 20;                        // a copy of a game's saves that the player is asked about
constexpr char large_key[] = "xbox360_protect_saves_large"; // the titles asked about, "425307E3,..."
constexpr char own_key[] = "xbox360_protect_saves."; // and the title's ID: "1" or "0", where the game does not follow Emusyne's
constexpr const char *months[]{"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"};

std::string title_text(u32 title) {
    char text[9];
    std::snprintf(text, sizeof text, "%08X", title);
    return text;
}

std::string date_text(int year, int month, int day, int hour, int minute) {
    char text[64];
    std::snprintf(text, sizeof text, "%s %d, %d, %d:%02d %s", months[std::clamp(month, 1, 12) - 1], day, year, hour % 12 ? hour % 12 : 12, minute, hour < 12 ? "AM" : "PM");
    return text;
}

// A backup's folder name, "2027-01-01 15.26.08".
std::string date_text(const std::string &when) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0;
    return std::sscanf(when.c_str(), "%d-%d-%d %d.%d", &y, &mo, &d, &h, &mi) == 5 ? date_text(y, mo, d, h, mi) : when;
}

// A file's time on the drive: the 360 keeps UTC.
std::string date_text(u32 stamp) {
    const fatx::date_time t = fatx::decode_time(stamp, fatx::xbox360_epoch);
    std::tm utc{};
    utc.tm_year = static_cast<int>(t.year) - 1900, utc.tm_mon = static_cast<int>(t.month) - 1, utc.tm_mday = static_cast<int>(t.day);
    utc.tm_hour = static_cast<int>(t.hour), utc.tm_min = static_cast<int>(t.minute);
    std::tm local{};
#ifdef _WIN32
    const std::time_t at = _mkgmtime(&utc);
    localtime_s(&local, &at);
#else
    const std::time_t at = timegm(&utc);
    localtime_r(&at, &local);
#endif
    return date_text(local.tm_year + 1900, local.tm_mon + 1, local.tm_mday, local.tm_hour, local.tm_min);
}

std::string files_text(const sb::backup &b) {
    return std::to_string(b.files.size()) + (b.files.size() == 1 ? " file, " : " files, ") + xbox360_drive_page::size_text(b.bytes());
}

fs::path running_mark(const std::string &root, u32 title) { return fs::path(root) / (title_text(title) + ".running"); }

std::unique_ptr<gc::opened_drive> open_for(imgui_emusyne_app &app, const std::string &drive, bool writable, std::string &error) {
    u64 offset = 0, length = 0;
    if (!machine_container_disk_region(drive, offset, length)) offset = length = 0;
    return open_x360_drive(app, drive, writable, offset, length, error);
}

} // namespace

// ---- A game's earlier saves ----

void xbox360_saves_page::open(imgui_emusyne_app &app, const std::string &disc) {
    title = 0;
    message.clear();
    failed = false;
    xbox360_content::execution x;
    std::string why;
    if (gc::disc_title(disc, x, why)) title = x.title_id;
    refresh(app);
}

void xbox360_saves_page::refresh(imgui_emusyne_app &app) {
    backups.clear();
    on_drive.clear();
    blocked.clear();
    if (!title) return;
    const std::string root = app.x360_backups_root();
    backups = sb::list(root, title);
    for (sb::backup &b : sb::list(root))
        if (b.kind == xbox360_content::CT_profile) backups.push_back(std::move(b));
    on_drive.assign(backups.size(), 0);
    const std::string drive = xbox360_drive_page::drive_in_use(app);
    if (app.fsys) blocked = "Quit the game first: a running Xbox 360 has its hard drive to itself.";
    else if (drive.empty()) blocked = "There is no hard drive to put them on yet.";
    else if (app.xbox360_drives.changing()) blocked = "The hard drive is being changed: wait until that is done.";
    if (!blocked.empty() || backups.empty()) return;
    const std::unique_ptr<gc::opened_drive> opened = open_for(app, drive, false, blocked);
    if (!opened) return;
    for (size_t i = 0; i < backups.size(); ++i) on_drive[i] = sb::on_drive_written(opened->data, backups[i]);
}

std::vector<xbox360_saves_page::row> xbox360_saves_page::rows(imgui_emusyne_app &app) const {
    std::vector<row> out;
    if (!title) return {{row::note, "This game's file could not be read.", {}, 0}};
    const std::string own = app.settings.get_setting_string((own_key + title_text(title)).c_str(), "");
    const bool every = app.settings.get<setting::protect_x360_saves>();
    out.push_back({row::heading, "Protect my saves", {}, 0});
    out.push_back({row::protect, "Protect this game's saves",
                   own == "1" ? "On" : own == "0" ? "Off" : std::string("As in Settings (") + (every ? "on)" : "off)"), 0});
    out.push_back({row::heading, "Earlier saves of this game", {}, 0});
    if (!blocked.empty() && !backups.empty()) out.push_back({row::note, blocked, {}, 0});
    bool any = false, profiles = false;
    for (size_t i = 0; i < backups.size(); ++i) {
        const sb::backup &b = backups[i];
        if (b.kind == xbox360_content::CT_profile && !std::exchange(profiles, true)) {
            if (!any) out.push_back({row::note, "None yet. They are made as the game starts, once it has saved.", {}, 0});
            out.push_back({row::heading, "Earlier copies of your profile (achievements and settings of every game)", {}, 0});
        }
        any |= b.kind != xbox360_content::CT_profile;
        const bool same = on_drive[i] && on_drive[i] == b.last_written();
        out.push_back({row::saves, date_text(b.when),
                       same ? std::string("On the drive now") : files_text(b) + (!b.whole ? ", damaged" : b.made == sb::moment::while_playing ? ", while playing" : ""), i});
    }
    if (!any && !profiles) out.push_back({row::note, "None yet. They are made as the game starts, once it has saved.", {}, 0});
    return out;
}

void xbox360_saves_page::step_protect(imgui_emusyne_app &app, int step) {
    static constexpr const char *values[]{"", "1", "0"};
    const std::string key = own_key + title_text(title), own = app.settings.get_setting_string(key.c_str(), "");
    const int at = own == "1" ? 1 : own == "0" ? 2 : 0;
    app.settings.set_setting_string(key.c_str(), values[(at + 3 + step) % 3]);
}

void xbox360_saves_page::choose(imgui_emusyne_app &app, size_t index) {
    if (index >= backups.size()) return;
    if (!blocked.empty()) return say(blocked, true);
    const sb::backup from = backups[index];
    const u32 now = on_drive[index];
    if (now && now == from.last_written()) return say("These are the saves on the hard drive now.", false);
    if (now <= from.last_written()) return put_back(app, from);
    const bool profile = from.kind == xbox360_content::CT_profile;
    app.show_app_notice("Overwrite newer saves?",
                        std::string(profile ? "Your profile on the hard drive is newer: it was written " : "The saves on the hard drive are newer: they were written ") +
                            date_text(now) + ", and the backup is from " + date_text(from.when) + ".\n\nWhat is on the hard drive is backed up first.",
                        {"No, keep the newer", "Yes, overwrite the saves on disk"},
                        [this, &app, from](int chosen) {
                            if (chosen == 1) put_back(app, from);
                        },
                        0);
}

void xbox360_saves_page::put_back(imgui_emusyne_app &app, const sb::backup &from) {
    refresh(app); // (as it is now: a game may have been started on the question)
    if (!blocked.empty()) return say(blocked, true);
    std::string error, close_error;
    std::unique_ptr<gc::opened_drive> drive = open_for(app, xbox360_drive_page::drive_in_use(app), true, error);
    const bool ok = drive && sb::restore(drive->data, from, app.x360_backups_root(), std::time(nullptr), error);
    if (drive && !gc::close_drive(*drive, close_error) && ok) error = close_error;
    drive.reset(); // (let go before the page looks at it again)
    const bool done = ok && close_error.empty();
    std::fprintf(stderr, "[saves] %s %s: %s\n", from.game.c_str(), from.when.c_str(), done ? "put back" : error.c_str());
    refresh(app);
    if (done) say("The saves of " + date_text(from.when) + " are on the hard drive.", false);
    else say("They could not be put back: " + error + ".", true);
}

// ---- Before a game runs, and after ----

std::string imgui_emusyne_app::x360_backups_root() const {
    return (fs::path(own_x360_drive_path(settings)).parent_path() / "Save backups").string();
}

bool imgui_emusyne_app::x360_saves_protected(u32 title) {
    const std::string own = settings.get_setting_string((own_key + title_text(title)).c_str(), "");
    return own.empty() ? settings.get<setting::protect_x360_saves>() : own == "1";
}

// The game's last run ended badly (its mark is still there) and its saves changed in it: back to those of before it? True: the
// start waits for the answer.
bool imgui_emusyne_app::x360_saves_hold_launch() {
    if (x360_saves_asking) return true; // Play pressed again meanwhile
    if (benchmark_mode || replaying.load(std::memory_order_relaxed) || !fsys || !fsys->machine || !fsys->machine->devices) return false;
    std::string disc, drive = xbox360_drive_page::drive_in_use(*this), why;
    for (const resource_binding_instance &binding : fsys->machine->devices->resource_bindings()) {
        if (binding.slot_id == "disc") disc = binding.backing_path;
        else if (binding.slot_id == "hard_disk" && !binding.backing_path.empty()) drive = binding.backing_path;
    }
    xbox360_content::execution x;
    if (disc.empty() || drive.empty() || !gc::disc_title(disc, x, why) || !x360_saves_protected(x.title_id)) return false;
    const std::string root = x360_backups_root();
    const fs::path mark = running_mark(root, x.title_id);
    std::string started;
    if (std::ifstream in(mark); !in || !std::getline(in, started)) return x360_large_saves_hold_launch(x.title_id);
    // For each profile the newest backup that is whole, where the drive's saves are others now.
    std::vector<sb::backup> back;
    bool damaged = false;
    if (const std::unique_ptr<gc::opened_drive> opened = open_for(*this, drive, false, why)) {
        std::vector<u64> seen;
        for (sb::backup &b : sb::list(root, x.title_id)) {
            if (!b.whole || std::find(seen.begin(), seen.end(), b.profile) != seen.end()) continue;
            seen.push_back(b.profile);
            if (sb::on_drive_written(opened->data, b) == b.last_written()) continue;
            damaged |= !sb::on_drive_whole(opened->data, b, why);
            back.push_back(std::move(b));
        }
    }
    std::error_code ec;
    fs::remove(mark, ec); // asked once
    if (back.empty()) return x360_large_saves_hold_launch(x.title_id);
    x360_saves_asking = true;
    show_app_notice("This game did not close properly last time",
                    std::string(damaged ? "Its save on the hard drive is damaged." : "It was saving just before that. The save looks whole, but it may not be.") +
                        " Go back to your last good save, from " + date_text(back.front().when) +
                        "?\n\nIf you go back, what is on the hard drive now is backed up first. Earlier saves, in the game's menu, has both.",
                    {"No, keep the saves on disk", "Yes, overwrite the saves on disk"},
                    [this, back, root, drive, waiting = fsys](int chosen) {
                        x360_saves_asking = false;
                        if (fsys != waiting) return; // closed on the question
                        if (chosen == 1) {
                            std::string error, close_error;
                            const std::unique_ptr<gc::opened_drive> opened = open_for(*this, drive, true, error);
                            bool ok = opened != nullptr;
                            for (const sb::backup &b : back) ok = ok && sb::restore(opened->data, b, root, std::time(nullptr), error);
                            if (opened && !gc::close_drive(*opened, close_error) && ok) ok = false, error = close_error;
                            std::fprintf(stderr, "[saves] back to before the last run: %s\n", ok ? "done" : error.c_str());
                            if (!ok) {
                                show_app_notice("The saves could not be put back", "The game was not started: " + error + ".");
                                if (console.active) console.leave_game(*this);
                                return;
                            }
                        }
                        do_play();
                    },
                    0);
    return true;
}

// A game whose saves are large has as much copied each time: said once, at its next start, with the way out.
bool imgui_emusyne_app::x360_large_saves_hold_launch(u32 title) {
    const std::string asked = settings.get_setting_string(large_key, "");
    if (asked.find(title_text(title)) != std::string::npos) return false;
    const std::vector<sb::backup> there = sb::list(x360_backups_root(), title);
    if (there.empty() || there.front().bytes() < LARGE) return false;
    x360_saves_asking = true;
    const u64 one = there.front().bytes();
    show_app_notice("This game's saves are large",
                    "Protect my saves copies them before each run and after each save: " + xbox360_drive_page::size_text(one) + " a copy, and up to " +
                        xbox360_drive_page::size_text(one * 2 * sb::KEPT) + " for the " + std::to_string(2 * sb::KEPT) +
                        " it keeps.\n\nEarlier saves, in the game's menu, changes this at any time.",
                    {"Keep protecting them", "Turn it off for this game"},
                    [this, title, asked, waiting = fsys](int chosen) {
                        x360_saves_asking = false;
                        settings.set_setting_string(large_key, (asked.empty() ? title_text(title) : asked + "," + title_text(title)).c_str());
                        if (chosen == 1) settings.set_setting_string((own_key + title_text(title)).c_str(), "0");
                        if (fsys == waiting) do_play();
                    },
                    0);
    return true;
}

// As the machine powers on, its drive not given to it yet: every game's saves that changed are backed up, and the game's mark is set
// until it ends well.
void imgui_emusyne_app::protect_x360_saves(const std::string &drive, const std::string &disc) {
    end_x360_saves_run();
    xbox360_content::execution x;
    std::string why;
    const u32 title = !disc.empty() && gc::disc_title(disc, x, why) ? x.title_id : 0; // (0: the dashboard, any game from there)
    if (drive.empty() || benchmark_mode || replaying.load(std::memory_order_relaxed) || !x360_saves_protected(title)) return;
    const std::string root = x360_backups_root();
    const std::time_t now = std::time(nullptr);
    std::vector<std::string> done;
    std::string error;
    const std::unique_ptr<gc::opened_drive> opened = open_for(*this, drive, false, error);
    if (!opened) return; // (the start says what is wrong with the drive)
    const u64 from = SDL_GetTicks();
    const bool ok = sb::back_up(opened->data, root, now, done, error);
    for (const std::string &line : done) std::fprintf(stderr, "[saves] %s\n", line.c_str());
    std::fprintf(stderr, "[saves] looked through in %llu ms%s%s\n", static_cast<unsigned long long>(SDL_GetTicks() - from), ok ? "" : ": ", error.c_str());
    if (!ok) show_app_notice("Your saves were not backed up", "The game starts all the same. " + error + ".");
    x360_saves_on = true;
    x360_saves_for = fsys;
    if (!title) return;
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &now);
#else
    localtime_r(&now, &local);
#endif
    char started[32];
    std::strftime(started, sizeof started, "%Y-%m-%d %H.%M.%S\n", &local);
    std::error_code ec;
    fs::create_directories(root, ec);
    const std::string mark = running_mark(root, title).string();
    if (qcow2_host::save_file(mark, {reinterpret_cast<const u8 *>(started), std::char_traits<char>::length(started)}, error)) x360_saves_mark = mark;
    exit_signals::remove_once_saved(x360_saves_mark);
}

// While the machine runs: once its drive's games partition was written and has been left alone for a moment, what changed is copied,
// if it is whole. Read through the running drive's own reader, which has what is still on its way to the file.
void imgui_emusyne_app::watch_x360_saves() {
    if (x360_saves_watcher.joinable() || !fsys || fsys->machine_disk_owner.expired() || !qcow2_disk_in_place(fsys->machine_disk_reader)) return;
    x360_saves_watch_ends.store(false);
    x360_saves_watcher = std::thread([this, reader = fsys->machine_disk_reader, drive = fsys->machine_disk_owner, root = x360_backups_root()] {
        using clock = std::chrono::steady_clock;
        constexpr f64 QUIET_SECONDS = 3.0;                       // a save is a burst of writes
        constexpr auto LONGEST = std::chrono::seconds(60);       // of waiting for that, where a game writes all the time
        constexpr auto AGAIN = std::chrono::seconds(5);          // after one was not whole
        constexpr u32 TRIES = 12;
        const u64 from = fatx::find_xbox360_partition("data")->offset;
        u64 seen = 0;
        u32 tries = 0;
        clock::time_point changed{}, next{};
        bool first = true;
        while (!x360_saves_watch_ends.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            std::shared_ptr<void> held = drive.lock();
            if (!held) return;
            const disk_writes w = qcow2_disk_writes(reader, from);
            const clock::time_point now = clock::now();
            if (std::exchange(first, false)) seen = w.count;
            if (w.count == seen) {
                changed = {};
                continue;
            }
            if (changed == clock::time_point{}) changed = now, tries = 0;
            if ((w.quiet_seconds < QUIET_SECONDS && now - changed < LONGEST) || now < next) continue;
            std::string error;
            std::vector<std::string> done;
            u32 unsettled = 0;
            const std::unique_ptr<gc::opened_drive> opened = gc::open_drive(reader, std::move(held), error);
            const bool ok = opened && sb::back_up(opened->data, root, std::time(nullptr), done, error, sb::moment::while_playing, &unsettled);
            for (const std::string &line : done) std::fprintf(stderr, "[saves] while playing: %s\n", line.c_str());
            if (!ok) std::fprintf(stderr, "[saves] while playing, not backed up: %s\n", error.c_str());
            if (unsettled && ++tries < TRIES) {
                next = now + AGAIN;
                continue;
            }
            if (unsettled) std::fprintf(stderr, "[saves] while playing: %u not whole yet, left for the next write\n", unsettled);
            seen = w.count;
            changed = {};
        }
    });
}

// The game's machine closed, or the program ends in order. A crash never comes here, and one that stopped by itself has no mark left.
void imgui_emusyne_app::end_x360_saves_run() {
    x360_saves_watch_ends.store(true, std::memory_order_release);
    if (x360_saves_watcher.joinable()) x360_saves_watcher.join();
    x360_saves_on = false;
    x360_saves_for = nullptr;
    if (x360_saves_mark.empty()) return;
    exit_signals::remove_once_saved({});
    std::error_code ec;
    fs::remove(x360_saves_mark, ec);
    x360_saves_mark.clear();
}

void imgui_emusyne_app::poll_x360_saves() {
    if (!x360_saves_on) return;
    if (fsys != x360_saves_for) end_x360_saves_run();
    else if (machine_stopped_reported) x360_saves_mark.clear(), exit_signals::remove_once_saved({}); // stopped by itself: its mark stays
    else watch_x360_saves();
}
