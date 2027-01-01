#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>

#include "application.h"
#include "game_content.h"
#include "imgui.h"
#include "raw_disc_source.h"
#include "tinyfiledialogs.h"
#include "ui_script.h"
#include "xbox360_title_updates_page.h"

namespace gc = xbox360_game_content;
using xbox360_content::version_text;

namespace {

std::filesystem::path native_path(const std::string &path) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(path.data()), path.size()));
}

std::string utf8(const std::filesystem::path &p) {
    const std::u8string text = p.u8string();
    return std::string(reinterpret_cast<const char *>(text.data()), text.size());
}

std::string file_name(const std::string &path) { return utf8(native_path(path).filename()); }

std::string folder_of(const std::string &path) { return utf8(native_path(path).parent_path()); }

// A game's folder as the library names it ("Skyrim [425307E6]", or "RPGs/Skyrim [425307E6]").
std::string within(const std::string &root, const std::string &folder) {
    const std::filesystem::path relative = native_path(folder).lexically_relative(native_path(root));
    return relative.empty() || relative == "." ? std::string("(the library's top folder)") : utf8(relative);
}

std::string size_text(u64 bytes) {
    char text[32];
    std::snprintf(text, sizeof text, "%.1f MB", static_cast<f64>(bytes) / (1 << 20));
    return text;
}

std::string hex8(u32 v) {
    char text[16];
    std::snprintf(text, sizeof text, "%08X", v);
    return text;
}

std::string hex_digest(const sha1::digest &d) {
    std::string out;
    char two[3];
    for (const u8 b : d) std::snprintf(two, sizeof two, "%02X", b), out += two;
    return out;
}

std::string open_file_dialog(const char *title, const std::string &start, const std::vector<const char *> &patterns,
                             const char *what) {
    std::string answer;
    if (ui_script_answer(answer)) return answer;
    const char *picked = tinyfd_openFileDialog(title, start.c_str(), static_cast<i32>(patterns.size()),
                                               patterns.empty() ? nullptr : patterns.data(), what, 0);
    return picked ? picked : "";
}

std::string folder_dialog(const char *title, const std::string &start) {
    std::string answer;
    if (ui_script_answer(answer)) return answer;
    const char *picked = tinyfd_selectFolderDialog(title, start.c_str());
    return picked ? picked : "";
}

std::string title_label(const xbox360_content::content_info &c) {
    const std::string &name = c.title_name.empty() ? (c.title_update() ? c.display_name : std::string()) : c.title_name;
    return (name.empty() ? std::string("Title") : name) + " (" + hex8(c.title_id) + ")";
}

std::string content_label(const xbox360_content::content_info &c) {
    if (c.title())
        return c.display_name + (c.content_type == xbox360_content::CT_demo ? ", a demo" : ", an arcade game") + ": " + c.licenses.text();
    if (c.title_update()) return "Version " + version_text(c.target_version);
    return c.display_name.empty() ? c.file_name : c.display_name;
}

// The sync's lines as a sentence ("On the drive: ...; off the drive: ...").
std::string joined(const std::vector<std::string> &lines) {
    std::string out;
    for (const std::string &line : lines) out += (out.empty() ? "" : "; ") + line;
    if (!out.empty() && out[0] >= 'a' && out[0] <= 'z') out[0] = static_cast<char>(out[0] - 'a' + 'A');
    return out;
}

const gc::library_item *find_item(const std::vector<gc::library_item> &items, const std::string &path) {
    for (const gc::library_item &item : items)
        if (item.path == path) return &item;
    return nullptr;
}

} // namespace

xbox360_title_updates_page::~xbox360_title_updates_page() {
    cancel.store(true);
    if (worker.joinable()) worker.join();
}

void xbox360_title_updates_page::say(std::string text, bool error) {
    message = std::move(text);
    failed = error;
}

std::string xbox360_title_updates_page::library_root(imgui_emusyne_app &app) const {
    std::string saves = app.settings.get_saves_dir();
    if (saves.empty()) saves = AppSettings::default_saves_dir();
    return app.settings.get_setting_string("game_content_dir", game_content::default_root(saves));
}

bool xbox360_title_updates_page::machine_on(imgui_emusyne_app &app) const {
    const full_system *fsys = app.fsys;
    return fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX360 && fsys->machine && fsys->machine->devices &&
           fsys->machine->devices->power_state() == SPS_on;
}

// The drive a loaded 360 holds, through that machine; else its file.
std::unique_ptr<gc::opened_drive> open_x360_drive(imgui_emusyne_app &app, const std::string &drive, bool writable,
                                                  u64 offset, u64 length, std::string &error) {
    const full_system *fsys = app.fsys;
    if (fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX360 && fsys->machine_disk_path == drive)
        if (std::shared_ptr<void> owner = fsys->machine_disk_owner.lock()) {
            if (writable && !qcow2_disk_in_place(fsys->machine_disk_reader)) {
                error = "it was opened to be read only";
                return nullptr;
            }
            return gc::open_drive(fsys->machine_disk_reader, std::move(owner), error);
        }
    return gc::open_drive(drive, writable, error, offset, length);
}

std::unique_ptr<gc::opened_drive> xbox360_title_updates_page::open_drive(imgui_emusyne_app &app, bool writable,
                                                                         std::string &error) const {
    return open_x360_drive(app, drive, writable, drive_offset, drive_length, error);
}

void xbox360_title_updates_page::refresh(imgui_emusyne_app &app) {
    listed = false;
    installed.clear();
    skipped.clear();
    blocked.clear();
    if (drive.empty()) drive = app.settings.get_resource_binding_path(jsm::systems::XBOX360, "hard_disk");
    // Else the one its games play on, or the one Emusyne made.
    std::error_code ec;
    if (drive.empty()) drive = app.settings.get_xbox360_hard_disk();
    if (drive.empty() && std::filesystem::exists(imgui_emusyne_app::own_x360_drive_path(app.settings), ec))
        drive = imgui_emusyne_app::own_x360_drive_path(app.settings);
    if (disc.empty()) disc = app.settings.get_resource_binding_path(jsm::systems::XBOX360, "disc");
    // A machine's drive is in its container's file.
    drive_offset = drive_length = 0;
    if (!drive.empty() && !machine_container_disk_region(drive, drive_offset, drive_length)) drive_offset = drive_length = 0;
    disc_known = false;
    disc_error.clear();
    if (!disc.empty()) disc_known = gc::disc_title(disc, disc_title, disc_error);
    library.clear();
    library_skipped.clear();
    static_cast<void>(gc::list_library(library_root(app), library, library_skipped));
    if (drive.empty()) {
        blocked = "No 360 hard drive image is chosen: choose one, or bind one to the 360's hard drive and play once.";
        return;
    }
    if (machine_on(app)) {
        blocked = "The 360 is on: what is on its drive shows when it is off (it keeps the drive's files in memory "
                  "while it runs). Choices made now go on the drive when the game next starts.";
        return;
    }
    std::string error;
    std::unique_ptr<gc::opened_drive> opened = open_drive(app, false, error);
    if (!opened) {
        blocked = file_name(drive) + ": " + error + ".";
        return;
    }
    if (!xbox360_content::list_content(opened->data, installed, skipped, error)) {
        blocked = "The drive's content could not be read: " + error + ".";
        return;
    }
    listed = true;
}

void xbox360_title_updates_page::choose_drive(imgui_emusyne_app &app, const std::string &path) {
    drive = path;
    message.clear();
    refresh(app);
}

void xbox360_title_updates_page::choose_disc(imgui_emusyne_app &app, const std::string &path) {
    disc = path;
    message.clear();
    {
        std::lock_guard lock(results);
        offers.clear();
    }
    refresh(app);
}

void xbox360_title_updates_page::choose_library(imgui_emusyne_app &app, const std::string &folder) {
    app.settings.set_setting_string("game_content_dir", folder);
    say("The library is " + folder + ".", false);
    refresh(app);
}

void xbox360_title_updates_page::sync(imgui_emusyne_app &app, u32 title_id) {
    if (drive.empty() || machine_on(app)) {
        message += " It goes on the drive when the game next starts.";
        refresh(app);
        return;
    }
    std::string error;
    std::vector<std::string> done;
    std::vector<gc::library_item> items;
    std::vector<std::string> passed_over;
    const std::string root = library_root(app);
    static_cast<void>(gc::list_library(root, items, passed_over));
    std::unique_ptr<gc::opened_drive> opened = open_drive(app, true, error);
    if (!opened || !gc::sync_title(opened->data, root, items, title_id, gc::now_stamps(), done, error) ||
        !gc::close_drive(*opened, error)) {
        say(message + " The drive was not changed: " + error + ".", true);
    } else if (!done.empty()) {
        message += " " + joined(done) + ".";
    }
    refresh(app);
}

void xbox360_title_updates_page::choose_update(imgui_emusyne_app &app, u32 title_id, const std::string &chosen_file) {
    const std::string root = library_root(app);
    std::string folder, label;
    for (const gc::library_item &item : library)
        if (item.info.title_id == title_id) {
            folder = item.game_folder;
            label = title_label(item.info);
            break;
        }
    if (folder.empty()) return;
    game_content::choices chosen = game_content::read_choices(root, folder);
    chosen.update_chosen = true;
    chosen.update = chosen_file;
    std::string error;
    if (!game_content::write_choices(root, folder, chosen, error)) {
        say(error + ".", true);
        return;
    }
    say(label + ": " + (chosen_file.empty() ? std::string("no title update") : chosen_file) + " chosen.", false);
    sync(app, title_id);
}

void xbox360_title_updates_page::switch_download(imgui_emusyne_app &app, const gc::library_item &item, bool on) {
    const std::string root = library_root(app);
    game_content::choices chosen = game_content::read_choices(root, item.game_folder);
    if (on) chosen.off.erase(item.info.file_name);
    else chosen.off.insert(item.info.file_name);
    std::string error;
    if (!game_content::write_choices(root, item.game_folder, chosen, error)) {
        say(error + ".", true);
        return;
    }
    say(title_label(item.info) + ": \"" + content_label(item.info) + "\" " + (on ? "on." : "off."), false);
    sync(app, item.info.title_id);
}

void xbox360_title_updates_page::add_file(imgui_emusyne_app &app, const std::string &path) {
    std::vector<u8> bytes;
    xbox360_content::content_info c;
    std::string error;
    gc::library_item kept;
    if (!gc::read_package(path, bytes, c, error) || !gc::add_to_library(library_root(app), bytes, file_name(path), kept, error)) {
        say(file_name(path) + " was not taken: " + error + ".", true);
        return;
    }
    say(title_label(c) + ": \"" + content_label(c) + "\" is in " + within(library_root(app), kept.game_folder) + ".", false);
    sync(app, c.title_id);
}

void xbox360_title_updates_page::forget(imgui_emusyne_app &app, const gc::library_item &item) {
    std::string error;
    if (!gc::remove_from_library(item, error)) {
        say(error + ".", true);
        refresh(app);
        return;
    }
    say(file_name(item.path) + " is out of the library.", false);
    sync(app, item.info.title_id);
}

void xbox360_title_updates_page::take_off(imgui_emusyne_app &app, const xbox360_content::installed_content &content) {
    if (machine_on(app)) {
        say("The 360 is on: power it off to change its drive.", true);
        return;
    }
    std::string error;
    std::unique_ptr<gc::opened_drive> opened = open_drive(app, true, error);
    if (!opened || !xbox360_content::remove_content(opened->data, content.path, error) || !gc::close_drive(*opened, error))
        say("The drive was not changed: " + error + ".", true);
    else
        say(title_label(content.info) + ": \"" + content_label(content.info) + "\" is off the drive.", false);
    refresh(app);
}

void xbox360_title_updates_page::find_offers(imgui_emusyne_app &app) {
    if (!disc_known || job.load() == JS_listing || job.load() == JS_downloading) return;
    if (worker.joinable()) worker.join();
    const u32 title = disc_title.title_id;
    const std::string scratch = (std::filesystem::temp_directory_path() / "emusyne-xboxunity-list.json").string();
    cancel.store(false);
    job.store(JS_listing);
    static_cast<void>(app);
    worker = std::thread([this, title, scratch]() {
        std::string error, text;
        std::vector<gc::xboxunity::offer> found;
        bool ok = gc::xboxunity::fetch(gc::xboxunity::list_url(title), scratch, "", &cancel, error);
        if (ok) {
            std::ifstream in(scratch);
            text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            ok = gc::xboxunity::parse_listing(text, found, error);
        }
        std::error_code ignored;
        std::filesystem::remove(scratch, ignored);
        std::lock_guard lock(results);
        offers = std::move(found);
        offers_title = title;
        job_error = error;
        job.store(ok ? JS_done : JS_failed);
    });
}

void xbox360_title_updates_page::download(imgui_emusyne_app &app, const gc::xboxunity::offer &offer, bool use) {
    if (job.load() == JS_listing || job.load() == JS_downloading) return;
    if (worker.joinable()) worker.join();
    static_cast<void>(app);
    const std::filesystem::path temp = std::filesystem::temp_directory_path();
    const std::string partial = (temp / ("emusyne-tu-" + offer.id + ".partial")).string();
    const std::string headers = (temp / ("emusyne-tu-" + offer.id + ".headers")).string();
    {
        std::lock_guard lock(results);
        downloading = "TU " + std::to_string(offer.number);
        download_partial = partial;
        download_bytes = offer.kib * 1024;
        downloaded.clear();
        downloaded_name.clear();
        use_when_done = use;
    }
    cancel.store(false);
    job.store(JS_downloading);
    const std::string url = gc::xboxunity::download_url(offer.id), listed_id = offer.content_id;
    const u32 number = offer.number;
    worker = std::thread([this, url, partial, headers, listed_id, number]() {
        std::string error, name;
        std::vector<u8> bytes;
        bool ok = gc::xboxunity::fetch(url, partial, headers, &cancel, error);
        if (ok) {
            name = gc::xboxunity::file_name_from_headers(headers);
            if (name.empty()) name = "tu_" + std::to_string(number);
            xbox360_content::content_info c;
            ok = gc::read_package(partial, bytes, c, error);
            if (ok && !c.title_update()) {
                ok = false;
                error = "the package is not a title update";
            }
            // XboxUnity's hash is the package's content ID: the one it listed is the one that came.
            if (ok && !listed_id.empty() && hex_digest(c.content_id) != listed_id) {
                ok = false;
                error = "the package is not the one XboxUnity listed (content ID " + hex_digest(c.content_id) + ")";
            }
        }
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
        std::filesystem::remove(headers, ignored);
        std::lock_guard lock(results);
        job_error = error;
        if (ok) downloaded = std::move(bytes), downloaded_name = name;
        job.store(ok ? JS_done : JS_failed);
    });
}

void xbox360_title_updates_page::collect(imgui_emusyne_app &app) {
    const int state = job.load();
    if (state != JS_done && state != JS_failed) return;
    if (worker.joinable()) worker.join();
    std::vector<u8> bytes;
    std::string name, error, what;
    bool use = false;
    {
        std::lock_guard lock(results);
        bytes = std::move(downloaded);
        name = downloaded_name;
        error = job_error;
        what = downloading;
        use = use_when_done;
        downloaded.clear();
        downloading.clear();
    }
    job.store(JS_idle);
    if (state == JS_failed) {
        say((what.empty() ? "XboxUnity's listing" : what) + " did not come: " + error + ".", true);
        return;
    }
    if (bytes.empty()) return; // a listing: the window shows it
    gc::library_item kept;
    const std::string root = library_root(app);
    if (!gc::add_to_library(root, bytes, name, kept, error)) {
        say(what + " was not kept: " + error + ".", true);
        return;
    }
    static_cast<void>(gc::list_library(root, library, library_skipped));
    if (use) {
        choose_update(app, kept.info.title_id, kept.info.file_name);
        message = what + " is in " + within(root, kept.game_folder) + ". " + message;
        return;
    }
    say(what + " is in " + within(root, kept.game_folder) + " (" + kept.info.file_name + ", " + size_text(bytes.size()) + ").",
        false);
    sync(app, kept.info.title_id);
}

u64 xbox360_title_updates_page::download_have() {
    std::string partial;
    {
        std::lock_guard lock(results);
        partial = download_partial;
    }
    std::error_code ec;
    const u64 have = std::filesystem::file_size(partial, ec);
    return ec ? 0 : have;
}

std::vector<xbox360_title_updates_page::game_row> xbox360_title_updates_page::game_rows(imgui_emusyne_app &app) {
    std::vector<game_row> rows;
    const auto add = [&](game_row::kind_t kind, std::string label, std::string value = {}, bool on = false) -> game_row & {
        game_row row;
        row.kind = kind;
        row.label = std::move(label);
        row.value = std::move(value);
        row.on = on;
        return rows.emplace_back(std::move(row));
    };
    if (!disc_known) {
        add(game_row::note, "This game's file could not be read: " + (disc_error.empty() ? std::string("no disc") : disc_error) + ".");
        return rows;
    }
    const u32 title = disc_title.title_id;
    const gc::wanted want = gc::wanted_for(library_root(app), library, title);
    add(game_row::heading, "TITLE UPDATE");
    add(game_row::no_update, "No title update", want.update ? "" : "In use", !want.update);
    for (const gc::library_item &item : library)
        if (item.info.title_id == title && item.info.title_update())
            add(game_row::update, content_label(item.info) + "  (" + size_text(item.info.size) + ")", want.update == &item ? "In use" : "",
                want.update == &item).path = item.path;
    const int state = job.load();
    if (state == JS_listing) {
        add(game_row::note, "Asking XboxUnity…");
        add(game_row::stop, "Stop");
    } else if (state == JS_downloading) {
        const u64 have = download_have();
        std::string what;
        {
            std::lock_guard lock(results);
            what = downloading;
        }
        add(game_row::note, "Downloading " + what + ": " + size_text(have) + (download_bytes ? " of " + size_text(download_bytes) : ""));
        add(game_row::stop, "Stop the download");
    } else {
        std::lock_guard lock(results);
        const bool asked = offers_title == title;
        u32 others = 0, listed_here = 0;
        if (asked)
            for (const gc::xboxunity::offer &o : offers) {
                if (o.media_id != disc_title.media_id) {
                    ++others;
                    continue;
                }
                ++listed_here;
                if (std::any_of(library.begin(), library.end(),
                                [&](const gc::library_item &item) { return hex_digest(item.info.content_id) == o.content_id; }))
                    continue;
                add(game_row::offer, "Download update " + std::to_string(o.number) + " and use it",
                    size_text(o.kib * 1024) + (o.uploaded.empty() ? "" : ", " + o.uploaded)).unity = o;
            }
        if (asked && !listed_here && others)
            add(game_row::note, "XboxUnity's updates are for other versions of this disc.");
        add(game_row::find, asked ? "Look on XboxUnity again" : "Find title updates on XboxUnity");
    }
    add(game_row::heading, "DOWNLOADABLE CONTENT");
    bool any = false;
    for (const gc::library_item &item : library) {
        if (item.info.title_id != title || !item.info.downloadable()) continue;
        any = true;
        const bool on = std::find(want.downloads.begin(), want.downloads.end(), &item) != want.downloads.end();
        add(game_row::download, content_label(item.info) + "  (" + size_text(item.info.size) + ")", on ? "On" : "Off", on).path = item.path;
    }
    if (!any) add(game_row::note, "None added for this game yet.");
    add(game_row::add, "Add a title update or DLC file…");
    if (gc::title_package packaged; gc::read_title_package(disc, packaged)) return rows; // (no disc to scan)
    // The disc's shaders (xbox360_disc_scan_ask.cpp): the first launch's question, answered here again.
    add(game_row::heading, "SHADERS");
    const bool scans = app.x360_disc_scan_answer(title) == imgui_emusyne_app::x360_disc_scan_answers::yes;
    add(game_row::scan, "Scan the disc for shaders", scans ? "On" : "Off", scans);
    add(game_row::note, "Once, when the game next starts: many extra minutes, but it may reduce shader stutter.");
    return rows;
}

void xbox360_title_updates_page::choose_row(imgui_emusyne_app &app, const game_row &row) {
    switch (row.kind) {
    case game_row::heading: case game_row::note: return;
    case game_row::no_update:
        if (!row.on) choose_update(app, disc_title.title_id, "");
        return;
    case game_row::update:
        if (const gc::library_item *item = find_item(library, row.path); item && !row.on) {
            const std::string file = item->info.file_name;
            choose_update(app, disc_title.title_id, file);
        }
        return;
    case game_row::find:
        message.clear();
        find_offers(app);
        return;
    case game_row::stop: cancel.store(true); return;
    case game_row::scan: app.set_x360_disc_scan_answer(disc_title.title_id, !row.on); return;
    case game_row::offer: download(app, row.unity, true); return;
    case game_row::download:
        if (const gc::library_item *item = find_item(library, row.path)) {
            const gc::library_item chosen = *item;
            switch_download(app, chosen, !row.on);
        }
        return;
    case game_row::add: {
        const std::string chosen = open_file_dialog("Add a title update or DLC (an Xbox 360 package file)",
                                                    library_root(app) + "/", {}, "Package");
        if (!chosen.empty()) add_file(app, chosen);
        return;
    }
    }
}

void imgui_emusyne_app::sync_xbox360_game_content() {
    if (!fsys || !fsys->machine || !fsys->machine->devices) return;
    std::string drive, disc;
    for (const resource_binding_instance &binding : fsys->machine->devices->resource_bindings()) {
        if (binding.slot_id == "hard_disk") drive = binding.backing_path;
        else if (binding.slot_id == "disc") disc = binding.backing_path;
    }
    protect_x360_saves(drive, disc);
    u64 offset = 0, length = 0;
    if (!drive.empty() && !machine_container_disk_region(drive, offset, length)) offset = length = 0;
    std::vector<std::string> done;
    std::string error;
    xbox360_title_updates_page &page = xbox360_updates;
    const auto open = [&](std::string &why) { return open_x360_drive(*this, drive, true, offset, length, why); };
    if (!drive.empty() && !gc::sync_for_disc(open, disc, page.library_root(*this), done, error)) {
        // The game plays with what the drive holds.
        std::fprintf(stderr, "[game content] the drive was not brought in line with the game's folder: %s\n", error.c_str());
        if (gc::title_package title; gc::read_title_package(disc, title))
            show_app_notice("This game could not be put on the hard drive",
                            title.name + " is started from the Xbox 360's hard drive, and it could not be copied there: " + error +
                            ".\n\nThe console starts its dashboard.");
        page.say("When the game started, its drive was not brought in line with its folder: " + error + ".", true);
        return;
    }
    if (gc::title_package title; gc::read_title_package(disc, title) && title.console_signed)
        show_app_notice("This game does not start",
                        "The file of " + title.name + " is signed by a console, not by Microsoft, and the Xbox 360 starts no such game. "
                        "The console starts its dashboard.");
    for (const std::string &line : done) std::fprintf(stderr, "[game content] %s\n", line.c_str());
    if (!done.empty()) page.say("As the game started: " + joined(done) + ".", false);
}

void imgui_emusyne_app::render_xbox360_title_updates_window() {
    if (!show_xbox360_updates) {
        xbox360_updates_was_showing = false;
        return;
    }
    xbox360_title_updates_page &page = xbox360_updates;
    const i32 power = fsys && fsys->machine && fsys->machine->devices ? static_cast<i32>(fsys->machine->devices->power_state()) : -1;
    if (!xbox360_updates_was_showing || power != xbox360_updates_power) page.refresh(*this);
    xbox360_updates_power = power;
    xbox360_updates_was_showing = true;
    page.collect(*this);
    ImGui::SetNextWindowSize(ImVec2(780, 560), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Xbox 360 Game Content", &show_xbox360_updates)) {
        ImGui::End();
        return;
    }
    const ImVec4 warning(1.0f, 0.75f, 0.3f, 1.0f), dim(0.6f, 0.6f, 0.6f, 1.0f);
    const std::string root = page.library_root(*this);
    ImGui::PushTextWrapPos(0.0f);
    if (bool on = settings.get<setting::protect_x360_saves>(); ImGui::Checkbox("Protect my saves", &on)) settings.set<setting::protect_x360_saves>(on);
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
        ImGui::SetTooltip("Backs up your saves and profile before each run of a game and each time it saves, and keeps the newest 10 of each.\nEarlier saves, in a "
                          "game's menu in the controller interface, goes back to one.");
    ImGui::TextDisabled("Library: %s", root.c_str());
    ImGui::SameLine();
    const bool pick_library = ImGui::SmallButton("Choose a folder...");
    ImGui::TextDisabled("Drive: %s", page.drive.empty() ? "(none)" : page.drive.c_str());
    ImGui::SameLine();
    const bool pick_drive = ImGui::SmallButton("Choose a drive image...");
    ImGui::TextDisabled("Disc: %s", page.disc.empty() ? "(none)" : file_name(page.disc).c_str());
    ImGui::SameLine();
    const bool pick_disc = ImGui::SmallButton("Choose a disc...");
    if (page.disc_known)
        ImGui::Text("Title %s, media ID %s, version %s", hex8(page.disc_title.title_id).c_str(),
                    hex8(page.disc_title.media_id).c_str(), version_text(page.disc_title.version).c_str());
    else if (!page.disc_error.empty())
        ImGui::TextColored(warning, "The disc's title could not be read: %s.", page.disc_error.c_str());
    if (gc::title_package packaged; page.disc_known && !gc::read_title_package(page.disc, packaged)) {
        // (The first launch's question, answered here again: xbox360_disc_scan_ask.cpp.)
        bool scans = x360_disc_scan_answer(page.disc_title.title_id) == x360_disc_scan_answers::yes;
        if (ImGui::Checkbox("Scan this disc for shaders when the game next starts", &scans)) set_x360_disc_scan_answer(page.disc_title.title_id, scans);
        ImGui::TextDisabled("Once: it takes many extra minutes, but may reduce shader stutter.");
    }
    if (!page.blocked.empty()) ImGui::TextColored(warning, "%s", page.blocked.c_str());
    if (!page.message.empty()) {
        if (page.failed) ImGui::TextColored(warning, "%s", page.message.c_str());
        else ImGui::TextUnformatted(page.message.c_str());
    }
    ImGui::PopTextWrapPos();

    // Each game in the library: its folder, its title updates as choices (none, or one), its downloads each
    // on or off, and what is on the drive for it that the library lacks.
    ImGui::SeparatorText("Games");
    std::map<u32, std::string> titles;
    for (const gc::library_item &item : page.library) titles.emplace(item.info.title_id, title_label(item.info));
    for (const xbox360_content::installed_content &c : page.installed) titles.emplace(c.info.title_id, title_label(c.info));
    if (page.disc_known) titles.emplace(page.disc_title.title_id, hex8(page.disc_title.title_id) + " (the disc)");
    std::optional<std::pair<u32, std::string>> update_choice;
    std::optional<std::pair<std::string, bool>> download_switch;
    std::string forget_path;
    std::optional<xbox360_content::installed_content> off_drive;
    if (titles.empty()) ImGui::TextDisabled("Nothing in the library or on the drive yet.");
    for (const auto &[title, label] : titles) {
        ImGui::PushID(static_cast<int>(title));
        std::string folder;
        for (const gc::library_item &item : page.library)
            if (item.info.title_id == title) {
                folder = item.game_folder;
                break;
            }
        const bool open = ImGui::CollapsingHeader(label.c_str(), page.disc_known && title == page.disc_title.title_id
                                                                     ? ImGuiTreeNodeFlags_DefaultOpen
                                                                     : 0);
        if (!open) {
            ImGui::PopID();
            continue;
        }
        ImGui::Indent();
        if (!folder.empty()) ImGui::TextDisabled("Folder: %s", within(root, folder).c_str());
        const gc::wanted want = gc::wanted_for(root, page.library, title);
        const auto on_drive = [&](const sha1::digest &id) {
            for (const xbox360_content::installed_content &c : page.installed)
                if (c.info.content_id == id) return true;
            return false;
        };
        // Where the drive is not as chosen yet (the 360 was on, or the choice was copied in), it is when the
        // game starts.
        const auto drive_state = [&](const sha1::digest &id, bool wanted) {
            if (!page.listed) return;
            const bool there = on_drive(id);
            const char *text = there == wanted ? (there ? "on the drive" : nullptr)
                               : there         ? "comes off the drive when the game starts"
                                               : "goes on the drive when the game starts";
            if (!text) return;
            ImGui::SameLine();
            ImGui::TextDisabled("%s", text);
        };
        bool any_update = false, any_download = false;
        for (const gc::library_item &item : page.library) {
            if (item.info.title_id != title) continue;
            any_update |= item.info.title_update();
            any_download |= item.info.downloadable();
        }
        if (any_update) {
            ImGui::TextUnformatted("Title update");
            if (ImGui::RadioButton("None", want.update_none) && !want.update_none) update_choice.emplace(title, "");
            for (const gc::library_item &item : page.library) {
                if (item.info.title_id != title || !item.info.title_update()) continue;
                const bool chosen = want.update == &item;
                ImGui::PushID(item.path.c_str());
                const std::string choice = content_label(item.info) + "  (" + item.info.file_name + ", " + size_text(item.info.size) + ")";
                if (ImGui::RadioButton(choice.c_str(), chosen) && !chosen) update_choice.emplace(title, item.info.file_name);
                drive_state(item.info.content_id, chosen);
                ImGui::SameLine();
                if (ImGui::SmallButton("Delete from library")) forget_path = item.path;
                ImGui::PopID();
            }
        }
        if (any_download) {
            ImGui::TextUnformatted("Downloadable content");
            for (const gc::library_item &item : page.library) {
                if (item.info.title_id != title || !item.info.downloadable()) continue;
                bool on = std::find(want.downloads.begin(), want.downloads.end(), &item) != want.downloads.end();
                ImGui::PushID(item.path.c_str());
                const std::string what = content_label(item.info) + "  (" + item.info.file_name + ", " + size_text(item.info.size) + ")";
                if (ImGui::Checkbox(what.c_str(), &on)) download_switch.emplace(item.path, on);
                drive_state(item.info.content_id, on);
                ImGui::SameLine();
                if (ImGui::SmallButton("Delete from library")) forget_path = item.path;
                ImGui::PopID();
            }
        }
        if (!any_update && !any_download) ImGui::TextDisabled("Nothing for this game in the library.");
        for (const xbox360_content::installed_content &c : page.installed) {
            if (c.info.title_id != title) continue;
            bool held = false;
            for (const gc::library_item &item : page.library) held |= item.info.content_id == c.info.content_id;
            if (held) continue;
            ImGui::PushID(c.path.c_str());
            ImGui::TextColored(dim, "%s: %s (%s)", c.info.title() ? "On the drive" : "On the drive, not in the library",
                               content_label(c.info).c_str(), c.info.file_name.c_str());
            ImGui::SameLine();
            if (ImGui::SmallButton("Take off the drive")) off_drive = c;
            ImGui::PopID();
        }
        ImGui::Unindent();
        ImGui::PopID();
    }
    for (const std::string &s : page.skipped) ImGui::TextColored(warning, "On the drive, not handled: %s", s.c_str());
    for (const std::string &s : page.library_skipped) ImGui::TextColored(dim, "In the library, not handled: %s", s.c_str());
    const bool add_wanted = ImGui::Button("Add a title update or download from a file...");
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("Each game's folder holds its files and its choices (%s): copy the folder to another computer's "
                        "library to take them along.",
                        game_content::choices_file);
    ImGui::PopTextWrapPos();

    // XboxUnity, for the disc's title.
    ImGui::SeparatorText("XboxUnity");
    const int state = page.job.load();
    const bool busy = state == xbox360_title_updates_page::JS_listing || state == xbox360_title_updates_page::JS_downloading;
    ImGui::BeginDisabled(!page.disc_known || busy);
    if (ImGui::Button("Find title updates for the disc")) page.find_offers(*this);
    ImGui::EndDisabled();
    std::optional<gc::xboxunity::offer> fetch;
    bool fetch_use = false;
    {
        std::lock_guard lock(page.results);
        if (state == xbox360_title_updates_page::JS_listing) {
            ImGui::SameLine();
            ImGui::TextDisabled("Asking XboxUnity...");
        } else if (state == xbox360_title_updates_page::JS_downloading) {
            std::error_code ec;
            const u64 have = std::filesystem::exists(page.download_partial, ec) ? std::filesystem::file_size(page.download_partial, ec) : 0;
            const f32 part = page.download_bytes ? std::min(1.0f, static_cast<f32>(have) / page.download_bytes) : 0.0f;
            ImGui::ProgressBar(part, ImVec2(-120.0f, 0.0f), (page.downloading + ", " + size_text(have)).c_str());
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) page.cancel.store(true);
        }
        if (page.disc_known && page.offers_title == page.disc_title.title_id && !page.offers.empty() &&
            ImGui::BeginTable("##offers", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Update");
            ImGui::TableSetupColumn("Media ID");
            ImGui::TableSetupColumn("Size");
            ImGui::TableSetupColumn("Uploaded");
            ImGui::TableSetupColumn("");
            ImGui::TableSetupColumn("");
            ImGui::TableHeadersRow();
            for (const gc::xboxunity::offer &o : page.offers) {
                const bool ours = o.media_id == page.disc_title.media_id;
                bool have = false;
                for (const gc::library_item &item : page.library) have |= hex_digest(item.info.content_id) == o.content_id;
                ImGui::PushID(o.id.c_str());
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::Text("TU %u", o.number);
                ImGui::TableNextColumn();
                if (ours) ImGui::Text("%s", hex8(o.media_id).c_str());
                else ImGui::TextColored(dim, "%s (another disc)", hex8(o.media_id).c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(size_text(o.kib * 1024).c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(o.uploaded.c_str());
                ImGui::TableNextColumn();
                ImGui::BeginDisabled(busy || have);
                if (ImGui::SmallButton(have ? "In the library" : "Download")) fetch = o;
                ImGui::EndDisabled();
                ImGui::TableNextColumn();
                ImGui::BeginDisabled(busy || have || !ours);
                if (ImGui::SmallButton("Download and use")) fetch = o, fetch_use = true;
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndTable();
        } else if (page.disc_known && page.offers_title == page.disc_title.title_id && page.offers.empty() &&
                   state == xbox360_title_updates_page::JS_idle) {
            ImGui::TextDisabled("XboxUnity lists none for this title (or it has not been asked).");
        }
    }
    if (fetch) page.download(*this, *fetch, fetch_use);
    ImGui::End();

    if (pick_library) {
        const std::string chosen = folder_dialog("Choose the game content library folder", root + "/");
        if (!chosen.empty()) page.choose_library(*this, chosen);
    }
    if (pick_drive) {
        const std::string chosen = open_file_dialog("Choose an Xbox 360 hard drive image", folder_of(page.drive) + "/", {"*.img", "*.bin", "*"},
                                                    "Xbox 360 hard drive image");
        if (!chosen.empty()) page.choose_drive(*this, chosen);
    }
    if (pick_disc) {
        const std::string chosen =
            open_file_dialog("Choose an Xbox 360 disc", folder_of(page.disc) + "/", {"*.iso", "*.cci", "*.cso", "*.zso"},
                             "Xbox 360 disc image");
        if (!chosen.empty()) page.choose_disc(*this, chosen);
    }
    if (add_wanted) {
        const std::string chosen = open_file_dialog("Add a title update or download (an STFS package)", root + "/", {}, "Package");
        if (!chosen.empty()) page.add_file(*this, chosen);
    }
    // One change a frame, after the window is drawn (each re-reads the library).
    if (update_choice) {
        page.choose_update(*this, update_choice->first, update_choice->second);
    } else if (download_switch) {
        if (const gc::library_item *item = find_item(page.library, download_switch->first)) {
            const gc::library_item chosen = *item;
            page.switch_download(*this, chosen, download_switch->second);
        }
    } else if (!forget_path.empty()) {
        if (const gc::library_item *item = find_item(page.library, forget_path)) {
            const gc::library_item chosen = *item;
            page.forget(*this, chosen);
        }
    } else if (off_drive) {
        page.take_off(*this, *off_drive);
    }
}
