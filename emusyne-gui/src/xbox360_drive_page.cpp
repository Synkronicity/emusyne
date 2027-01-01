#include "xbox360_drive_page.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <utility>

#include "application.h"
#include "folder_dialog.h"
#include "imgui.h"
#include "tinyfiledialogs.h"
#include "ui_script.h"

namespace gc = xbox360_game_content;
namespace fs = std::filesystem;
using xbox360_content::install_result;
using xbox360_content::install_step;

namespace {

fs::path native_path(const std::string &path) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t *>(path.data()), path.size()));
}
std::string utf8(const fs::path &p) {
    const std::u8string text = p.u8string();
    return std::string(reinterpret_cast<const char *>(text.data()), text.size());
}
std::string file_name(const std::string &path) { return utf8(native_path(path).filename()); }

bool same_file(const std::string &a, const std::string &b) {
    std::error_code ec;
    return !a.empty() && !b.empty() && (a == b || fs::equivalent(native_path(a), native_path(b), ec));
}

// A drive's size as it is sold: in billions of bytes, and "120 GB" for what is a little over.
std::string drive_size_text(u64 bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%llu GB", static_cast<unsigned long long>(bytes / 1'000'000'000ull));
    return text;
}

std::string games_text(size_t n) { return n == 1 ? std::string("1 game") : std::to_string(n) + " games"; }

// The packages in a folder and the folders in it, five deep (a drive's own Content folder, copied whole, is that deep).
void packages_in(const std::string &folder, const std::atomic<bool> &cancel, std::vector<std::string> &out) {
    std::error_code ec;
    for (fs::recursive_directory_iterator it(native_path(folder), fs::directory_options::skip_permission_denied, ec), end;
         !ec && it != end && !cancel.load(); it.increment(ec)) {
        if (it.depth() >= 5) it.disable_recursion_pending();
        std::error_code not_file;
        if (it->is_regular_file(not_file)) out.push_back(utf8(it->path()));
    }
}

} // namespace

std::string xbox360_drive_page::size_text(u64 bytes) {
    char text[32];
    constexpr f64 MB = 1 << 20, GB = 1 << 30;
    const f64 n = static_cast<f64>(bytes);
    if (n >= 10 * GB) std::snprintf(text, sizeof text, "%.0f GB", n / GB);
    else if (n >= GB) std::snprintf(text, sizeof text, "%.1f GB", n / GB);
    else if (n >= 100 * MB) std::snprintf(text, sizeof text, "%.0f MB", n / MB);
    else std::snprintf(text, sizeof text, "%.1f MB", n / MB);
    return text;
}

std::string xbox360_drive_page::title_kind(u32 content_type, const xbox360_content::license_summary &licenses) {
    if (content_type == xbox360_content::CT_demo) return std::string("Demo, ") + licenses.short_text();
    std::string kind = licenses.short_text();
    if (!kind.empty() && kind[0] >= 'a' && kind[0] <= 'z') kind[0] = static_cast<char>(kind[0] - 'a' + 'A');
    return kind;
}

xbox360_drive_page::~xbox360_drive_page() {
    cancel.store(true);
    if (worker.joinable()) worker.join();
}

void xbox360_drive_page::say(std::string text, bool error) {
    message = std::move(text);
    failed = error;
}

// `work` in the thread; what it returns is done by the window (collect).
void xbox360_drive_page::start(job_t what, std::function<std::function<void()>()> work) {
    if (worker.joinable()) worker.join();
    cancel.store(false);
    copying.store(false);
    done_bytes.store(0);
    total_bytes.store(0);
    job.store(what);
    worker = std::thread([this, work = std::move(work)]() mutable {
        std::function<void()> then = std::exchange(work, nullptr)(); // (what the work held, a drive, goes with it)
        const std::lock_guard held(lock);
        finished = std::move(then);
    });
}

void xbox360_drive_page::collect(imgui_emusyne_app &app) {
    std::function<void()> then;
    {
        const std::lock_guard held(lock);
        then = std::exchange(finished, nullptr);
    }
    if (then) {
        worker.join();
        job.store(job_t::none);
        then();
    }
    // A game started or left under it.
    if (!busy() && held_by_machine(app) != !blocked.empty() && (held_by_machine(app) || !known)) refresh(app);
}

bool xbox360_drive_page::held_by_machine(imgui_emusyne_app &app) const {
    const full_system *fsys = app.fsys;
    return fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX360 && !fsys->machine_disk_owner.expired() &&
           same_file(fsys->machine_disk_path, drive);
}

void xbox360_drive_page::progress(std::string &what, std::string &detail, float &part) {
    std::string name;
    size_t at, of;
    {
        const std::lock_guard held(lock);
        name = job_name, at = job_at, of = job_of;
    }
    const u64 done = done_bytes.load(), total = total_bytes.load();
    part = total ? static_cast<float>(static_cast<f64>(done) / static_cast<f64>(total)) : -1.0f;
    detail.clear();
    switch (job.load()) {
    case job_t::none: what.clear(); break;
    case job_t::reading: what = "Reading the hard drive…"; break;
    case job_t::looking: what = "Looking for games…"; break;
    case job_t::making: what = "Making the hard drive…"; break;
    case job_t::removing: what = "Taking " + name + " off the hard drive…"; break;
    case job_t::installing:
        what = of > 1 ? "Installing " + std::to_string(at) + " of " + std::to_string(of) + ": " + name : "Installing " + name;
        // (One bar for a game: its check, then its copy.)
        part = total ? (static_cast<float>(copying.load()) + part) * 0.5f : 0.0f;
        detail = (copying.load() ? "Copying, " : "Checking the file, ") + size_text(done) + " of " + size_text(total);
        break;
    }
}

void xbox360_drive_page::open(imgui_emusyne_app &app, std::vector<std::string> package_folders) {
    if (busy()) return;
    message.clear();
    failed = false;
    view = view_t::drive;
    folders = std::move(package_folders);
    if (const std::string last = app.settings.get_setting_string("xbox360_packages_folder", "");
        !last.empty() && std::find(folders.begin(), folders.end(), last) == folders.end())
        folders.push_back(last);
    packages.clear();
    looked = false;
    drive.clear();
    refresh(app);
}

std::string xbox360_drive_page::drive_in_use(const imgui_emusyne_app &app) {
    // The slot's, the one games last played on, Emusyne's own.
    for (const std::string &path : {app.settings.get_resource_binding_path(jsm::systems::XBOX360, "hard_disk"),
                                    app.settings.get_xbox360_hard_disk(), imgui_emusyne_app::own_x360_drive_path(app.settings)}) {
        std::error_code ec;
        if (!path.empty() && fs::exists(native_path(path), ec)) return path;
    }
    return {};
}

void xbox360_drive_page::refresh(imgui_emusyne_app &app) {
    if (busy()) return;
    known = false;
    summary = {};
    blocked.clear();
    drive = drive_in_use(app);
    find_drives(app);
    if (drive.empty()) return;
    if (held_by_machine(app)) {
        blocked = "The Xbox 360 is using this hard drive. Quit the game first, then come back.";
        return;
    }
    start(job_t::reading, [this, path = drive]() -> std::function<void()> {
        u64 offset = 0, length = 0;
        if (!machine_container_disk_region(path, offset, length)) offset = length = 0;
        std::string why;
        gc::drive_summary found;
        const std::unique_ptr<gc::opened_drive> opened = gc::open_drive_for_titles(path, false, why, offset, length);
        const bool read = opened && gc::summarize_drive(*opened, found, why);
        return [this, read, found = std::move(found), why] {
            known = read;
            summary = found;
            if (!read) blocked = "This hard drive could not be read: " + why + ".";
            mark_installed();
        };
    });
}

void xbox360_drive_page::find_drives(imgui_emusyne_app &app) {
    drives.clear();
    const auto add = [&](const std::string &path) {
        if (path.empty() || std::any_of(drives.begin(), drives.end(), [&](const known_drive &d) { return same_file(d.path, path); })) return;
        if (const u64 bytes = gc::drive_image_bytes(path)) drives.push_back({path, bytes});
    };
    add(drive);
    add(app.settings.get_xbox360_hard_disk());
    std::error_code ec;
    std::vector<std::string> beside;
    for (const fs::directory_entry &e : fs::directory_iterator(native_path(imgui_emusyne_app::own_x360_drive_path(app.settings)).parent_path(), ec))
        if (e.path().extension() == ".qcow2") beside.push_back(utf8(e.path()));
    std::sort(beside.begin(), beside.end());
    for (const std::string &path : beside) add(path);
}

void xbox360_drive_page::use(imgui_emusyne_app &app, const std::string &path) {
    app.settings.choose_resource_binding_path(jsm::systems::XBOX360, "hard_disk", path.c_str());
    app.settings.set_xbox360_hard_disk(path);
    drive = path;
    view = view_t::drive;
    refresh(app);
}

void xbox360_drive_page::show(imgui_emusyne_app &app, view_t to) {
    if (busy()) return;
    view = to;
    message.clear();
    failed = false;
    if (to == view_t::drives) find_drives(app);
    if (to == view_t::packages && !looked) look(folders, {});
}

// Packages looked for in folders, and files named one by one; those found before stay, with their choice.
void xbox360_drive_page::look(std::vector<std::string> in, std::vector<std::string> single_files) {
    looked = true;
    start(job_t::looking, [this, in = std::move(in), single_files = std::move(single_files)]() -> std::function<void()> {
        std::vector<std::string> paths;
        for (const std::string &folder : in) packages_in(folder, cancel, paths);
        const size_t from_folders = paths.size();
        paths.insert(paths.end(), single_files.begin(), single_files.end());
        std::vector<offered_package> found;
        size_t not_games = 0;
        for (size_t i = 0; i < paths.size() && !cancel.load(); ++i) {
            offered_package p;
            if (!gc::read_title_package(paths[i], p.title)) {
                not_games += i >= from_folders;
                continue;
            }
            std::error_code ec;
            p.path = paths[i];
            p.bytes = fs::file_size(native_path(paths[i]), ec);
            p.chosen = i >= from_folders;
            if (p.title.name.empty()) p.title.name = file_name(p.path);
            found.push_back(std::move(p));
        }
        return [this, found = std::move(found), not_games, named = single_files.size()]() mutable {
            for (offered_package &p : found) {
                const auto had = std::find_if(packages.begin(), packages.end(), [&](const offered_package &o) { return same_file(o.path, p.path); });
                if (had == packages.end()) packages.push_back(std::move(p));
                else had->chosen |= p.chosen;
            }
            std::sort(packages.begin(), packages.end(), [](const offered_package &a, const offered_package &b) {
                return std::lexicographical_compare(a.title.name.begin(), a.title.name.end(), b.title.name.begin(), b.title.name.end(),
                                                    [](u8 x, u8 y) { return std::tolower(x) < std::tolower(y); });
            });
            mark_installed();
            if (not_games)
                say(named == 1 ? std::string("That file is not an Xbox 360 arcade game or demo.")
                               : std::to_string(not_games) + " of those files are not Xbox 360 arcade games or demos.", true);
        };
    });
}

void xbox360_drive_page::mark_installed() {
    for (offered_package &p : packages) {
        p.on_drive = std::any_of(summary.titles.begin(), summary.titles.end(), [&](const xbox360_content::installed_content &c) {
            return c.info.title_id == p.title.title_id && c.info.content_type == p.title.content_type && c.info.size == p.bytes;
        });
        if (p.on_drive) p.chosen = false;
    }
}

size_t xbox360_drive_page::chosen_count() const {
    return static_cast<size_t>(std::count_if(packages.begin(), packages.end(), [](const offered_package &p) { return p.chosen; }));
}

u64 xbox360_drive_page::chosen_bytes() const {
    u64 bytes = 0;
    for (const offered_package &p : packages) bytes += p.chosen ? p.bytes : 0;
    return bytes;
}

std::vector<xbox360_drive_page::row> xbox360_drive_page::rows() const {
    std::vector<row> out;
    const auto add = [&](row::kind_t kind, std::string label, std::string value = {}, bool on = false, size_t index = 0) {
        out.push_back({kind, std::move(label), std::move(value), on, index, false});
    };
    if (view == view_t::drives) {
        add(row::heading, "YOUR HARD DRIVES");
        if (drives.empty()) add(row::note, "None yet.");
        for (size_t i = 0; i < drives.size(); ++i) {
            const bool in_use = same_file(drives[i].path, drive);
            add(row::use_drive, file_name(drives[i].path), drive_size_text(drives[i].bytes) + (in_use ? "  ·  In use" : ""), in_use, i);
        }
        add(row::other_drive, drives.empty() ? "Choose a file (.qcow2)…" : "Choose another file (.qcow2)…");
        add(row::heading, "MAKE A NEW ONE");
        add(row::note, "It takes up little space on this computer until games are on it.");
        for (size_t i = 0; i < std::size(new_sizes); ++i) add(row::make_drive, std::string("New ") + new_sizes[i].label + " hard drive", {}, false, i);
        return out;
    }
    if (view == view_t::packages) {
        if (const size_t n = chosen_count())
            add(row::install_chosen, "Install " + games_text(n), size_text(chosen_bytes()) + " of " + size_text(summary.free_bytes) + " free");
        add(row::heading, "GAMES FOUND");
        if (packages.empty())
            add(row::note, folders.empty() ? "Choose the folder your arcade games are in." : "No arcade games or demos in your games folders.");
        for (size_t i = 0; i < packages.size(); ++i) {
            const offered_package &p = packages[i];
            const std::string kind = title_kind(p.title.content_type, p.title.licenses);
            add(row::package, p.title.name,
                p.on_drive ? std::string("On the hard drive") : kind + "  ·  " + size_text(p.bytes) + (p.chosen ? "  ·  Added" : ""), p.chosen, i);
            out.back().settled = p.on_drive;
        }
        add(row::heading, "LOOK SOMEWHERE ELSE");
        add(row::folder, "Choose a folder…");
        add(row::files, "Choose files…");
        return out;
    }
    add(row::heading, "HARD DRIVE");
    if (drive.empty()) add(row::note, "This Xbox 360 has no hard drive yet.");
    add(row::drive, drive.empty() ? std::string("Choose or make a hard drive…") : file_name(drive),
        known ? drive_size_text(summary.bytes) + "  ·  " + size_text(summary.free_bytes) + " free" : std::string());
    if (!blocked.empty()) add(row::note, blocked);
    if (!known) return out;
    add(row::heading, "GAMES ON IT");
    if (summary.titles.empty()) add(row::note, "No arcade games or demos yet.");
    for (size_t i = 0; i < summary.titles.size(); ++i) {
        const xbox360_content::content_info &info = summary.titles[i].info;
        add(row::title, info.display_name.empty() ? info.file_name : info.display_name, title_kind(info.content_type, info.licenses) + "  ·  " + size_text(info.size), false, i);
    }
    add(row::install_games, "Install games…");
    return out;
}

static std::string one_file(const char *title, const std::string &start, std::initializer_list<const char *> patterns, const char *what) {
    std::string answer;
    if (ui_script_answer(answer)) return answer;
    const char *picked = tinyfd_openFileDialog(title, start.c_str(), static_cast<int>(patterns.size()), patterns.size() ? patterns.begin() : nullptr, what, 0);
    return picked ? picked : "";
}

void xbox360_drive_page::choose(imgui_emusyne_app &app, const row &r) {
    if (busy()) return;
    message.clear();
    failed = false;
    switch (r.kind) {
    case row::heading: case row::note: case row::title: return; // (a title's question is the interface's to ask: take_off)
    case row::drive: show(app, view_t::drives); return;
    case row::install_games: show(app, view_t::packages); return;
    case row::use_drive:
        if (r.index >= drives.size()) return;
        if (r.on) {
            view = view_t::drive;
            return;
        }
        use(app, std::string(drives[r.index].path));
        say("Your Xbox 360 games play on this hard drive now.", false);
        return;
    case row::other_drive: {
        const std::string start = (native_path(drive.empty() ? imgui_emusyne_app::own_x360_drive_path(app.settings) : drive).parent_path() / "").string();
        const std::string picked = one_file("Choose the Xbox 360 hard drive", start, {"*.qcow2"}, "Xbox 360 hard drive (.qcow2)");
        if (picked.empty()) return;
        if (!gc::drive_image_bytes(picked)) {
            say("That file is not an Xbox 360 hard drive (a .qcow2).", true);
            return;
        }
        use(app, picked);
        say("Your Xbox 360 games play on this hard drive now.", false);
        return;
    }
    case row::make_drive: {
        if (r.index >= std::size(new_sizes)) return;
        const fs::path own = native_path(imgui_emusyne_app::own_x360_drive_path(app.settings));
        std::error_code ec;
        fs::create_directories(own.parent_path(), ec);
        fs::path path = own;
        for (u32 n = 2; fs::exists(path, ec) && n < 1000; ++n) path = own.parent_path() / ("Xbox360 " + std::to_string(n) + ".qcow2");
        const new_size size = new_sizes[r.index];
        imgui_emusyne_app *const gui = &app;
        start(job_t::making, [this, gui, path = utf8(path), size]() -> std::function<void()> {
            std::string why;
            const bool made = gc::create_drive(path, size.sectors * 512, why);
            return [this, gui, made, path, size, why] {
                if (!made) {
                    say("The hard drive could not be made: " + why + ".", true);
                    return;
                }
                use(*gui, path);
                say(std::string("The new ") + size.label + " hard drive is in use. It has no gamer profile yet: make one on the console's "
                    "dashboard, and your games can save.", false);
            };
        });
        return;
    }
    case row::package:
        if (r.index < packages.size() && !packages[r.index].on_drive) packages[r.index].chosen = !packages[r.index].chosen;
        else if (r.index < packages.size()) say(packages[r.index].title.name + " is on the hard drive already.", false);
        return;
    case row::install_chosen: install_chosen(app); return;
    case row::folder: {
        std::string picked;
        if (!ui_script_answer(picked)) {
            const char *chosen = select_folder_dialog("Choose the folder your arcade games are in", folders.empty() ? nullptr : folders.back().c_str());
            picked = chosen ? chosen : "";
        }
        if (picked.empty()) return;
        app.settings.set_setting_string("xbox360_packages_folder", picked);
        if (std::find(folders.begin(), folders.end(), picked) == folders.end()) folders.push_back(picked);
        look({picked}, {});
        return;
    }
    case row::files: {
        std::string picked;
        if (!ui_script_answer(picked)) {
            const char *chosen = tinyfd_openFileDialog("Choose arcade games", folders.empty() ? "" : (folders.back() + "/").c_str(), 0, nullptr, nullptr, 1);
            picked = chosen ? chosen : "";
        }
        std::vector<std::string> files;
        for (size_t at = 0; at < picked.size();) {
            const size_t bar = std::min(picked.find('|', at), picked.size());
            if (bar > at) files.push_back(picked.substr(at, bar - at));
            at = bar + 1;
        }
        if (!files.empty()) look({}, std::move(files));
        return;
    }
    }
}

void xbox360_drive_page::install_chosen(imgui_emusyne_app &app) {
    if (busy() || !known || !chosen_count()) return;
    if (held_by_machine(app)) {
        refresh(app);
        return;
    }
    message.clear();
    struct wanted {
        std::string path, name;
        u64 bytes;
    };
    std::vector<wanted> list;
    for (const offered_package &p : packages)
        if (p.chosen) list.push_back({p.path, p.title.name, p.bytes});
    start(job_t::installing, [this, path = drive, list = std::move(list)]() -> std::function<void()> {
        u64 offset = 0, length = 0;
        if (!machine_container_disk_region(path, offset, length)) offset = length = 0;
        std::string why, problems;
        size_t put = 0;
        bool off = false, left_over = false;
        gc::drive_summary found;
        std::unique_ptr<gc::opened_drive> opened = gc::open_drive_for_titles(path, true, why, offset, length);
        for (size_t i = 0; opened && i < list.size() && !off; ++i) {
            {
                const std::lock_guard held(lock);
                job_name = list[i].name, job_at = i + 1, job_of = list.size();
            }
            copying.store(false);
            done_bytes.store(0);
            total_bytes.store(list[i].bytes);
            xbox360_content::installed_title placed;
            const install_result result = gc::install_title_package(*opened, path, list[i].path, [this](install_step step, u64 done, u64 total) {
                copying.store(step == install_step::copying);
                done_bytes.store(done);
                total_bytes.store(total);
                return !cancel.load();
            }, placed, why);
            put += result == install_result::installed || result == install_result::there_already;
            off = result == install_result::called_off;
            left_over |= off || result == install_result::failed;
            if (result == install_result::failed) problems += (problems.empty() ? "" : " ") + list[i].name + " was not installed: " + why + ".";
        }
        bool read = false;
        if (!opened) problems = "Nothing was installed: " + why + ".";
        else if (!(left_over ? gc::close_and_shrink(*opened, why) : gc::close_drive(*opened, why)))
            problems += (problems.empty() ? "" : " ") + std::string("The hard drive could not be written to its end: ") + why + ".";
        else read = gc::summarize_drive(*opened, found, why);
        opened.reset();
        return [this, read, found = std::move(found), put, off, problems, of = list.size()] {
            if (read) summary = found;
            mark_installed();
            std::string text;
            if (put) text = put == of && of > 1 ? "All " + games_text(put) + " are on the hard drive." : games_text(put) + (put == 1 ? " is" : " are") + " on the hard drive.";
            if (off) text += (text.empty() ? "" : " ") + std::string(of > 1 ? "You stopped it: the rest was not installed." : "You stopped it: nothing was installed.");
            if (!problems.empty()) text += (text.empty() ? "" : " ") + problems;
            say(text, !problems.empty());
            if (!off && problems.empty()) view = view_t::drive;
        };
    });
}

void xbox360_drive_page::install_for_start(std::unique_ptr<gc::opened_drive> opened, std::string drive_path, std::string package, std::string name,
                                           std::function<void(install_result, const std::string &)> then) {
    // (A reading or a looking of the page's: done in a moment, or given up.)
    cancel.store(true);
    if (worker.joinable()) worker.join();
    {
        const std::lock_guard held(lock);
        finished = nullptr;
        job_name = std::move(name), job_at = job_of = 1;
    }
    known = false;
    start(job_t::installing, [this, drive = std::shared_ptr<gc::opened_drive>(std::move(opened)), drive_path = std::move(drive_path),
                              package = std::move(package), then = std::move(then)]() -> std::function<void()> {
        std::string why, close_error;
        xbox360_content::installed_title placed;
        install_result result = gc::install_title_package(*drive, drive_path, package, [this](install_step step, u64 done, u64 total) {
            copying.store(step == install_step::copying);
            done_bytes.store(done);
            total_bytes.store(total);
            return !cancel.load();
        }, placed, why);
        const bool whole = result == install_result::installed || result == install_result::there_already;
        if (!(whole ? gc::close_drive(*drive, close_error) : gc::close_and_shrink(*drive, close_error)) && whole)
            result = install_result::failed, why = close_error;
        return [then, result, why] { then(result, why); };
    });
}

void xbox360_drive_page::take_off(imgui_emusyne_app &app, size_t title) {
    if (busy() || !known || title >= summary.titles.size()) return;
    if (held_by_machine(app)) {
        refresh(app);
        return;
    }
    const xbox360_content::installed_content content = summary.titles[title];
    {
        const std::lock_guard held(lock);
        job_name = content.info.display_name;
    }
    message.clear();
    start(job_t::removing, [this, path = drive, content]() -> std::function<void()> {
        u64 offset = 0, length = 0;
        if (!machine_container_disk_region(path, offset, length)) offset = length = 0;
        std::string why;
        gc::drive_summary found;
        std::unique_ptr<gc::opened_drive> opened = gc::open_drive_for_titles(path, true, why, offset, length);
        const bool gone = opened && xbox360_content::remove_content(opened->data, content.path, why) && gc::close_and_shrink(*opened, why);
        const bool read = opened && gc::summarize_drive(*opened, found, why);
        opened.reset();
        return [this, gone, read, found = std::move(found), why, name = content.info.display_name] {
            if (read) summary = found;
            mark_installed();
            if (gone) say(name + " is off the hard drive. Any saves it had are still there.", false);
            else say(name + " was not taken off: " + why + ".", true);
        };
    });
}

// The full GUI's window over the same rows.
void imgui_emusyne_app::render_xbox360_drive_window() {
    using page_t = xbox360_drive_page;
    page_t &page = xbox360_drives;
    if (!show_xbox360_drives) {
        // (Closed while it installs: that goes on, and its end is taken in.)
        if (xbox360_drives_was_showing && page.busy()) page.collect(*this);
        else xbox360_drives_was_showing = false;
        return;
    }
    if (!xbox360_drives_was_showing) page.open(*this, {});
    xbox360_drives_was_showing = true;
    page.collect(*this);
    ImGui::SetNextWindowSize(ImVec2(720, 520), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Xbox 360 Hard Drive", &show_xbox360_drives)) {
        ImGui::End();
        return;
    }
    const ImVec4 warning(1.0f, 0.75f, 0.3f, 1.0f);
    if (page.busy()) {
        std::string what, detail;
        float part = -1;
        page.progress(what, detail, part);
        ImGui::TextWrapped("%s", page.cancel.load() ? "Stopping…" : what.c_str());
        if (page.changing()) ImGui::ProgressBar(std::max(part, 0.0f), ImVec2(-1, 0), part < 0 ? "" : nullptr);
        if (!detail.empty()) ImGui::TextDisabled("%s", detail.c_str());
        if (page.job.load() == page_t::job_t::installing && !page.cancel.load() && ImGui::Button("Stop")) page.cancel.store(true);
        ImGui::End();
        return;
    }
    if (page.view != page_t::view_t::drive) {
        if (ImGui::Button("Back")) page.show(*this, page_t::view_t::drive);
        ImGui::SameLine();
        ImGui::TextUnformatted(page.view == page_t::view_t::drives ? "Choose a hard drive" : "Install games");
    }
    if (!page.message.empty()) {
        ImGui::PushTextWrapPos(0.0f);
        if (page.failed) ImGui::TextColored(warning, "%s", page.message.c_str());
        else ImGui::TextUnformatted(page.message.c_str());
        ImGui::PopTextWrapPos();
    }
    const std::vector<page_t::row> rows = page.rows();
    int chosen = -1;
    for (size_t i = 0; i < rows.size(); ++i) {
        const page_t::row &row = rows[i];
        ImGui::PushID(static_cast<int>(i));
        if (row.kind == page_t::row::heading) ImGui::SeparatorText(row.label.c_str());
        else if (row.kind == page_t::row::note) ImGui::TextWrapped("%s", row.label.c_str());
        else if (row.kind == page_t::row::package && !row.settled) {
            bool on = row.on;
            if (ImGui::Checkbox(row.label.c_str(), &on)) chosen = static_cast<int>(i);
        } else if (row.kind == page_t::row::title || row.settled) {
            ImGui::TextUnformatted(row.label.c_str());
        } else if (ImGui::Button(row.label.c_str())) chosen = static_cast<int>(i);
        if (!row.value.empty()) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", row.value.c_str());
        }
        if (row.kind == page_t::row::title) {
            ImGui::SameLine();
            if (ImGui::SmallButton("Take off…")) xbox360_drives_take_off = static_cast<int>(row.index);
        }
        ImGui::PopID();
    }
    if (xbox360_drives_take_off >= 0) ImGui::OpenPopup("Take a game off");
    if (ImGui::BeginPopupModal("Take a game off", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const size_t at = static_cast<size_t>(std::max(xbox360_drives_take_off, 0));
        const bool there = xbox360_drives_take_off >= 0 && at < page.summary.titles.size();
        if (there) {
            ImGui::Text("Take %s off the hard drive?", page.summary.titles[at].info.display_name.c_str());
            ImGui::TextUnformatted("Its saves stay on the hard drive. You can install it again from its file.");
        }
        const bool take = there && ImGui::Button("Take it off");
        if (there) ImGui::SameLine();
        if (ImGui::Button("Keep it") || take || !there) {
            if (take) page.take_off(*this, at);
            xbox360_drives_take_off = -1;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    ImGui::End();
    if (chosen >= 0) page.choose(*this, rows[static_cast<size_t>(chosen)]);
}
