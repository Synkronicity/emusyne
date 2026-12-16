#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <filesystem>
#include <optional>
#include <set>

#include "qcow2_host.h"
#include "application.h"
#include "helpers/machine_container.h"
#include "imgui.h"
#include "raw_disc_source.h"
#include "render/vk_context.h"
#include "tinyfiledialogs.h"
#include "folder_dialog.h"
#include "ui_script.h"
#include "xbox_saves_page.h"

namespace {

std::filesystem::path native_path(const std::string &path) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(path.data()), path.size()));
}

std::string file_name(const std::string &path) {
    const std::u8string name = native_path(path).filename().u8string();
    return std::string(reinterpret_cast<const char *>(name.data()), name.size());
}

std::string size_text(u64 bytes) {
    char text[32];
    if (bytes >= (static_cast<u64>(1) << 20)) std::snprintf(text, sizeof text, "%.1f MB", static_cast<f64>(bytes) / (1 << 20));
    else std::snprintf(text, sizeof text, "%llu KB", static_cast<unsigned long long>((bytes + 1023) / 1024));
    return text;
}

std::string folder_of(const std::string &path) {
    const std::u8string folder = native_path(path).parent_path().u8string();
    return std::string(reinterpret_cast<const char *>(folder.data()), folder.size());
}

std::string when_text(i64 seconds) {
    const std::time_t when = static_cast<std::time_t>(seconds);
    std::tm t{};
#if defined(_WIN32)
    localtime_s(&t, &when);
#else
    localtime_r(&when, &t);
#endif
    char text[32];
    std::strftime(text, sizeof text, "%Y-%m-%d %H:%M", &t);
    return text;
}

std::string save_label(const xbox_saves::save_info &save) { return save.name.empty() ? save.id : save.name; }

std::string title_label(const xbox_saves::title_info &title) { return title.name.empty() ? title.id : title.name; }

std::vector<std::string> disc_places(imgui_emusyne_app &app) {
    std::vector<std::string> places;
    const auto add = [&](const std::string &place) {
        if (!place.empty() && std::find(places.begin(), places.end(), place) == places.end()) places.push_back(place);
    };
    for (const RecentEntry &entry : app.settings.get_recent()) {
        if (entry.system != jsm::systems::XBOX || !app.xbox_game_media(entry.path.c_str())) continue;
        add(entry.path);
        const std::u8string folder = native_path(entry.path).parent_path().u8string();
        add(std::string(reinterpret_cast<const char *>(folder.data()), folder.size()));
    }
    add(app.settings.get_console_value("folder.xbox"));
    add(app.settings.get_last_dir(jsm::systems::XBOX));
    return places;
}

std::string set_label(const xbox_saves::save_set &set) {
    if (set.saves.empty()) return "Title data";
    if (set.saves.size() > 1) return std::to_string(set.saves.size()) + " saves";
    return set.saves[0].name.empty() ? set.saves[0].id : set.saves[0].name;
}

const char *where_text(xbox_save_files::eeprom_where where) {
    switch (where) {
    case xbox_save_files::EW_none: break;
    case xbox_save_files::EW_nvram: return "the disk's NVRAM file";
    case xbox_save_files::EW_beside_disk: return "beside the disk";
    case xbox_save_files::EW_xemu_settings: return "named in xemu's settings";
    case xbox_save_files::EW_chosen: return "chosen by hand";
    }
    return "";
}

std::string open_file_dialog(const char *title, const std::string &start, const std::vector<const char *> &patterns,
                             const char *what) {
    std::string answer;
    if (ui_script_answer(answer)) return answer;
    const char *picked = tinyfd_openFileDialog(title, start.c_str(), static_cast<i32>(patterns.size()),
                                               patterns.data(), what, 0);
    return picked ? picked : "";
}

// Any number of files: the dialog names them with '|' between them (as a script's answer does).
std::vector<std::string> open_files_dialog(const char *title, const std::string &start,
                                           const std::vector<const char *> &patterns, const char *what) {
    std::string answer;
    if (!ui_script_answer(answer)) {
        const char *picked = tinyfd_openFileDialog(title, start.c_str(), static_cast<i32>(patterns.size()),
                                                   patterns.data(), what, 1);
        answer = picked ? picked : "";
    }
    std::vector<std::string> out;
    size_t at = 0;
    while (at < answer.size()) {
        size_t end = answer.find('|', at);
        if (end == std::string::npos) end = answer.size();
        if (end > at) out.push_back(answer.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

std::string folder_dialog(const char *title, const std::string &start) {
    std::string answer;
    if (ui_script_answer(answer)) return answer;
    const char *picked = select_folder_dialog(title, start.c_str());
    return picked ? picked : "";
}

std::string save_file_dialog(const char *title, const std::string &start, const std::vector<const char *> &patterns,
                             const char *what) {
    std::string answer;
    if (ui_script_answer(answer)) return answer;
    const char *picked = tinyfd_saveFileDialog(title, start.c_str(), static_cast<i32>(patterns.size()),
                                               patterns.data(), what);
    return picked ? picked : "";
}

} // namespace

std::vector<std::string> xbox_saves_page::game_places(imgui_emusyne_app &app) { return disc_places(app); }

std::vector<std::string> xbox_saves_page::xemu_folders() {
    std::vector<std::string> folders;
#if defined(_WIN32)
    if (const char *appdata = std::getenv("APPDATA"); appdata && appdata[0])
        folders.push_back(std::string(appdata) + "\\xemu\\xemu");
#else
    const char *home_text = std::getenv("HOME");
    const std::string home = home_text && home_text[0] ? home_text : "";
#if defined(__APPLE__)
    if (!home.empty()) folders.push_back(home + "/Library/Application Support/xemu/xemu");
#else
    if (const char *data = std::getenv("XDG_DATA_HOME"); data && data[0])
        folders.push_back(std::string(data) + "/xemu/xemu");
    else if (!home.empty())
        folders.push_back(home + "/.local/share/xemu/xemu");
    // Flathub's xemu (app.xemu.xemu) keeps its data in its sandbox.
    if (!home.empty()) folders.push_back(home + "/.var/app/app.xemu.xemu/data/xemu/xemu");
#endif
#endif
    return folders;
}

void xbox_saves_page::say(std::string text, bool error) {
    message = std::move(text);
    failed = error;
}

std::unique_ptr<xbox_save_files::opened_disk> xbox_saves_page::open(imgui_emusyne_app &app, bool writable,
                                                                    std::shared_ptr<void> &owner,
                                                                    disc_reader &reader) {
    blocked.clear();
    owner.reset();
    reader = {};
    full_system *fsys = app.fsys;
    if (manager) {
        disk = picked;
        if (disk.empty()) return nullptr;
        const std::string machine_disk =
            fsys && !fsys->machine_disk_owner.expired() ? fsys->machine_disk_path : std::string();
        xbox_save_files::disk_holder holder = xbox_save_files::DH_none;
        std::string error;
        std::unique_ptr<xbox_save_files::opened_disk> opened =
            xbox_save_files::open_unheld_disk(disk, machine_disk, writable, holder, error);
        if (holder == xbox_save_files::DH_machine)
            blocked = "Emusyne has this hard disk open: the machine loaded now plays on it. Close the machine first "
                      "(System > Close).";
        else if (holder == xbox_save_files::DH_other_program)
            blocked = "Another program has this hard disk open (xemu, or QEMU). Close it first, then choose Refresh.";
        else if (!opened)
            blocked = file_name(disk) + ": " + error + ".";
        return opened;
    }
    const bool xbox_loaded = fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX;
    if (xbox_loaded && fsys->machine && fsys->machine->devices && fsys->machine->devices->power_state() == SPS_on) {
        blocked = "The Xbox is on. Power it off to see or change its saves: while it runs, it keeps its disk's "
                  "files in memory.";
        return nullptr;
    }
    std::string error;
    std::unique_ptr<xbox_save_files::opened_disk> opened;
    if (xbox_loaded && (owner = fsys->machine_disk_owner.lock())) {
        // The machine holds its disk (and its lock): through its reader.
        disk = fsys->machine_disk_path;
        reader = fsys->machine_disk_reader;
        if (writable && !qcow2_disk_in_place(reader)) {
            say("The disk was opened to be read only, so its saves cannot be changed.", true);
            return nullptr;
        }
        opened = xbox_save_files::open_reader(reader, disk, error);
    } else {
        std::error_code exists_error;
        disk = app.settings.get_xbox_hard_disk();
        if (disk.empty() || !std::filesystem::exists(native_path(disk), exists_error))
            disk = imgui_emusyne_app::own_xbox_machine_path(app.settings);
        if (!std::filesystem::exists(native_path(disk), exists_error)) {
            blocked = "This Xbox has no hard disk yet: play a game once and Emusyne makes one.";
            disk.clear();
            return nullptr;
        }
        opened = xbox_save_files::open_disk(disk, writable, error);
    }
    if (!opened) blocked = file_name(disk) + ": " + error + ".";
    return opened;
}

bool xbox_saves_page::finish(xbox_save_files::opened_disk &disk_open, const disc_reader &reader) {
    std::string error;
    if (xbox_save_files::close_disk(disk_open, reader.flush ? &reader : nullptr, error)) return true;
    say("The disk could not be written: " + error + ".", true);
    return false;
}

xbox_save_files::signing xbox_saves_page::keys(imgui_emusyne_app &app) const {
    return manager ? xbox_save_files::signing_for(eeprom, disc_places(app))
                   : xbox_save_files::signing_for_disk(disk, disc_places(app));
}

my_texture *xbox_saves_page::icon_texture(imgui_emusyne_app &app, const std::string &key, const xbox_saves::icon &image) {
    if (texture_generation != list_generation) {
        // A frame in flight may still sample the last list's textures.
        if (!textures.empty() && app.device) vkDeviceWaitIdle(app.device->device);
        textures.clear();
        texture_generation = list_generation;
    }
    if (!image.valid() || !app.device) return nullptr;
    std::unique_ptr<my_texture> &texture = textures[key];
    if (!texture) {
        texture = std::make_unique<my_texture>();
        texture->setup(app.device, ("xbox_save_icon " + key).c_str(), image.width, image.height);
        texture->upload_data(const_cast<u8 *>(image.rgba.data()), image.rgba.size(), image.width, image.height);
    }
    return texture->is_good ? texture.get() : nullptr;
}

my_texture *xbox_saves_page::title_icon(imgui_emusyne_app &app, const xbox_saves::title_info &title) {
    return icon_texture(app, "t:" + title.id, title.image);
}

my_texture *xbox_saves_page::save_icon(imgui_emusyne_app &app, const xbox_saves::title_info &title,
                                       const xbox_saves::save_info &save) {
    return icon_texture(app, "s:" + title.id + "/" + save.id, save.image);
}

void xbox_saves_page::refresh(imgui_emusyne_app &app) {
    listed = false;
    identity_shared = false;
    titles.clear();
    ++list_generation;
    std::shared_ptr<void> owner;
    disc_reader reader;
    // A running machine is not parked just to be told it runs.
    const full_system *fsys = app.fsys;
    if (!manager && fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX && fsys->machine &&
        fsys->machine->devices && fsys->machine->devices->power_state() == SPS_on) {
        static_cast<void>(open(app, false, owner, reader));
        return;
    }
    std::optional<EmuThread::Guard> guard;
    if (!manager) guard.emplace(app.emu_thread);
    std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, false, owner, reader);
    if (!opened) return;
    std::string error;
    if (!xbox_saves::list_titles(opened->e, titles, error, true)) {
        blocked = "The disk's saves could not be read: " + error + ".";
        return;
    }
    if (!xbox_soundtracks::read(opened->e, soundtracks, error)) soundtracks = {};
    if (!manager) {
        console = xbox_save_files::console_of_disk(disk);
    } else {
        eeprom = {};
        if (!chosen_eeprom.empty() && xbox_save_files::read_eeprom(chosen_eeprom, eeprom, error)) {
            eeprom.where = xbox_save_files::EW_chosen;
        } else {
            chosen_eeprom.clear();
            eeprom = xbox_save_files::find_eeprom(disk, xemu_folders());
        }
        console = xbox_save_files::console_of(eeprom);
        identity_shared = eeprom.where == xbox_save_files::EW_nvram && xbox_save_files::identity_shared(eeprom.bytes);
    }
    listed = true;
    // A selected save no longer on the disk is no longer selected.
    std::set<std::pair<std::string, std::string>> kept;
    for (const xbox_saves::title_info &title : titles)
        for (const xbox_saves::save_info &save : title.saves)
            if (selected.count({title.id, save.id})) kept.insert({title.id, save.id});
    selected = std::move(kept);
}

void xbox_saves_page::open_disk_file(imgui_emusyne_app &app, const std::string &path) {
    if (!qcow2_host::is_xbox_hard_disk(path)) {
        say(file_name(path) + " is not an Xbox hard disk (a .qcow2, or a raw image xemu keeps as .bin or .img).", true);
        return;
    }
    picked = path;
    chosen_eeprom.clear();
    message.clear();
    refresh(app);
}

void xbox_saves_page::choose_eeprom(imgui_emusyne_app &app, const std::string &path) {
    xbox_save_files::console_eeprom chosen;
    std::string error;
    if (!xbox_save_files::read_eeprom(path, chosen, error)) {
        say(file_name(path) + " was not taken: " + error + ".", true);
        return;
    }
    chosen_eeprom = path;
    message.clear();
    refresh(app);
}

std::string xbox_saves_page::export_folder(imgui_emusyne_app &app) const {
    const std::string saves = app.settings.saves_dir_in_use();
    return xbox_save_files::export_folder(saves);
}

std::string xbox_saves_page::archive_folder(imgui_emusyne_app &app) const {
    const std::string saves = app.settings.saves_dir_in_use();
    return xbox_save_files::archive_folder(saves);
}

std::string xbox_saves_page::export_path(imgui_emusyne_app &app, const std::string &title_id,
                                         const std::string &save_id) const {
    xbox_saves::save_set named;
    named.title_id = title_id;
    for (const xbox_saves::title_info &title : titles) {
        if (title.id != title_id) continue;
        named.title_name = title.name;
        for (const xbox_saves::save_info &save : title.saves)
            if (save_id.empty() || save.id == save_id) named.saves.push_back({save.id, save.name});
    }
    return xbox_save_files::export_path(export_folder(app), named);
}

bool xbox_saves_page::export_saves(imgui_emusyne_app &app, const std::string &title_id, const std::string &save_id,
                                   bool title_data, const std::string &zip_path) {
    std::shared_ptr<void> owner;
    disc_reader reader;
    std::optional<EmuThread::Guard> guard;
    if (!manager) guard.emplace(app.emu_thread);
    std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, false, owner, reader);
    if (!opened) {
        if (!blocked.empty()) say(blocked, true);
        return false;
    }
    xbox_saves::gather_request request;
    request.title_id = title_id;
    if (!save_id.empty()) request.save_ids = {save_id};
    request.title_data = title_data;
    xbox_saves::save_set set;
    std::string error;
    const xbox_save_files::signing found = keys(app);
    if (!xbox_save_files::export_zip(opened->e, request, zip_path, disk, console, std::time(nullptr), &found, set,
                                     error)) {
        say("The saves could not be exported: " + error + ".", true);
        return false;
    }
    const std::string what = set.saves.size() == 1
        ? "\"" + (set.saves[0].name.empty() ? set.saves[0].id : set.saves[0].name) + "\""
        : std::to_string(set.saves.size()) + " saves";
    const std::string game = set.title_name.empty() ? set.title_id : set.title_name;
    std::string text = "Exported " + what + " of " + game + " to " + zip_path + ".";
    if (!set.signatures_title)
        text += " No disc of " + game + " was found among your Xbox games, so how its saves are signed is not "
                "recorded: another Xbox may call them damaged.";
    say(text, false);
    return true;
}

void xbox_saves_page::import(imgui_emusyne_app &app, const std::string &path) {
    import(app, std::vector<std::string>{path});
}

void xbox_saves_page::import(imgui_emusyne_app &app, const std::vector<std::string> &paths) {
    pending.clear();
    pending_manifest.clear();
    pending_names.clear();
    confirm_wanted = false;
    if (paths.empty()) return;
    // Every file is read before any is written: one that cannot be read stops them all.
    std::vector<std::unique_ptr<xbox_save_files::import_package>> packages;
    std::string error;
    for (const std::string &path : paths) {
        auto package = std::make_unique<xbox_save_files::import_package>();
        if (!xbox_save_files::open_import(path, std::time(nullptr), *package, error)) {
            say(file_name(path) + " was not imported: " + error + "." +
                    (paths.size() > 1 ? " Nothing was imported." : ""),
                true);
            return;
        }
        packages.push_back(std::move(package));
    }
    std::shared_ptr<void> owner;
    disc_reader reader;
    {
        std::optional<EmuThread::Guard> guard;
        if (!manager) guard.emplace(app.emu_thread);
        std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, false, owner, reader);
        if (!opened) {
            say(blocked.empty() ? message : blocked, true);
            return;
        }
        for (const std::unique_ptr<xbox_save_files::import_package> &package : packages)
            for (const xbox_saves::save_set &set : package->sets) {
                std::vector<std::string> there;
                if (!xbox_saves::existing_saves_of(opened->e, set, there, error)) {
                    say(file_name(package->path) + " was not imported: " + error + ".", true);
                    return;
                }
                for (const std::string &id : there) {
                    std::string name = id;
                    for (const xbox_saves::set_save &s : set.saves)
                        if (fatx::same_name(s.id, id) && !s.name.empty()) name = s.name;
                    pending_names.push_back((set.title_name.empty() ? set.title_id : set.title_name) + ": " + name);
                }
            }
    }
    pending = std::move(packages);
    if (!pending_names.empty()) {
        confirm_wanted = true;
        return;
    }
    answer(app, xbox_saves::ES_refuse);
}

void xbox_saves_page::answer(imgui_emusyne_app &app, xbox_saves::existing_saves mode) {
    confirm_wanted = false;
    if (!pending_manifest.empty()) {
        const std::string manifest = std::move(pending_manifest);
        pending_manifest.clear();
        const bool cancelled = mode == xbox_saves::ES_refuse && !pending_names.empty();
        pending_names.clear();
        if (cancelled) say("Nothing was restored.", false);
        else write_version(app, manifest, mode);
        return;
    }
    if (pending.empty()) return;
    std::vector<std::unique_ptr<xbox_save_files::import_package>> packages = std::move(pending);
    pending.clear();
    const bool cancelled = mode == xbox_saves::ES_refuse && !pending_names.empty();
    pending_names.clear();
    if (cancelled) {
        say("Nothing was imported.", false);
        return;
    }
    {
        // The machine stays parked while its disk is written, and is let go before the list is read again.
        std::shared_ptr<void> owner;
        disc_reader reader;
        std::optional<EmuThread::Guard> guard;
        if (!manager) guard.emplace(app.emu_thread);
        std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, true, owner, reader);
        if (!opened) {
            if (!blocked.empty()) say(blocked, true);
            return;
        }
        u32 saves = 0, resigned_games = 0, unsigned_games = 0;
        bool clean = true;
        std::vector<std::string> games, notes;
        std::string error, failed_file;
        size_t sets = 0;
        for (const std::unique_ptr<xbox_save_files::import_package> &package : packages) sets += package->sets.size();
        const xbox_save_files::signing found = keys(app);
        for (size_t p = 0; p < packages.size() && failed_file.empty(); ++p) {
            xbox_save_files::import_package &package = *packages[p];
            for (const xbox_saves::save_set &set : package.sets) {
                xbox_saves::apply_result result;
                xbox_save_files::resign_outcome outcome;
                if (!xbox_save_files::import_set(opened->e, package, set, mode, std::time(nullptr), console, &found,
                                                 result, outcome, error)) {
                    failed_file = package.path;
                    break;
                }
                saves += static_cast<u32>(result.saves_written.size());
                clean &= result.check.clean();
                games.push_back(set.title_name.empty() ? set.title_id : set.title_name);
                const std::string note = xbox_save_files::resign_text(outcome);
                if (!note.empty()) notes.push_back((sets > 1 ? outcome.title + ": " : std::string()) + note);
                // Re-signed whole, or not (or with files whose signature was not found).
                if (outcome.state == xbox_save_files::RS_resigned && outcome.unmatched.empty()) ++resigned_games;
                else if (!note.empty()) ++unsigned_games;
            }
        }
        const bool flushed = finish(*opened, reader);
        // Every game's signing note goes to the log. One game's is said here; several games' are counted.
        for (const std::string &note : notes) std::printf("Xbox saves import: %s\n", note.c_str());
        std::string said_notes;
        if (sets == 1 && !notes.empty()) {
            said_notes = " " + notes.front();
        } else {
            const auto games_text = [](u32 n) { return std::to_string(n) + (n == 1 ? " game" : " games"); };
            if (resigned_games) said_notes += " The saves of " + games_text(resigned_games) + " were re-signed for this console.";
            if (unsigned_games)
                said_notes += " The saves of " + games_text(unsigned_games) +
                              " may not be signed for this console: if a game says a save is damaged, that is why. The "
                              "log says why for each.";
        }
        std::string game_list;
        for (const std::string &game : games) game_list += (game_list.empty() ? "" : ", ") + game;
        if (games.size() > 4) game_list = std::to_string(games.size()) + " games";
        const std::string imported = std::to_string(saves) + (saves == 1 ? " save" : " saves") + " for " + game_list;
        if (!failed_file.empty()) {
            std::string text = file_name(failed_file) + " was not imported whole: " + error + ".";
            if (saves) text += " Before it, " + imported + (saves == 1 ? " was" : " were") + " imported." + said_notes;
            say(text, true);
        } else if (flushed) {
            std::string text = "Imported " + imported + "." + said_notes;
            if (!clean) text += " The disk's check found problems; see the log.";
            say(text, !clean);
        }
    }
    const std::string kept = message;
    const bool kept_failed = failed;
    refresh(app);
    say(kept, kept_failed);
}

bool xbox_saves_page::remove(imgui_emusyne_app &app, const std::string &title_id, const std::string &save_id) {
    return remove(app, std::vector<std::pair<std::string, std::string>>{{title_id, save_id}});
}

bool xbox_saves_page::remove(imgui_emusyne_app &app, const std::vector<std::pair<std::string, std::string>> &saves) {
    if (saves.empty()) return false;
    size_t deleted = 0;
    std::string failure;
    {
        std::shared_ptr<void> owner;
        disc_reader reader;
        std::optional<EmuThread::Guard> guard;
        if (!manager) guard.emplace(app.emu_thread);
        std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, true, owner, reader);
        if (!opened) {
            if (!blocked.empty()) say(blocked, true);
            return false;
        }
        for (const auto &[title_id, save_id] : saves) {
            if (!opened->e.remove_tree("UDATA/" + title_id + "/" + save_id)) {
                failure = opened->e.error();
                break;
            }
            ++deleted;
            selected.erase({title_id, save_id});
        }
        // Those deleted before a failure are written too.
        if (!finish(*opened, reader)) return false;
    }
    refresh(app);
    const std::string count = std::to_string(deleted) + (deleted == 1 ? " save was" : " saves were");
    if (!failure.empty()) {
        say((deleted ? count + " deleted, then a" : std::string("A")) + " save could not be deleted: " + failure + ".",
            true);
        return false;
    }
    say(saves.size() == 1 ? "The save was deleted." : count + " deleted.", false);
    return true;
}

bool xbox_saves_page::import_soundtrack(imgui_emusyne_app &app, const std::string &name, const std::vector<std::string> &files) {
    if (files.empty()) return false;
    std::vector<xbox_soundtracks::new_song> songs;
    for (const std::string &file : files) {
        xbox_soundtracks::new_song song;
        const std::filesystem::path path(std::u8string(file.begin(), file.end()));
        std::FILE *f = nullptr;
#if defined(_WIN32)
        f = _wfopen(path.c_str(), L"rb");
#else
        f = std::fopen(path.c_str(), "rb");
#endif
        if (f) {
            u8 chunk[65536];
            for (size_t got; (got = std::fread(chunk, 1, sizeof chunk, f)) > 0;) song.bytes.insert(song.bytes.end(), chunk, chunk + got);
            std::fclose(f);
        }
        const std::u8string stem = path.stem().u8string();
        song.name = std::string(stem.begin(), stem.end());
        const xbox_soundtracks::wma_info info = xbox_soundtracks::read_wma(song.bytes);
        if (info.ok && !info.title.empty()) song.name = info.title;
        if (const std::string why = xbox_soundtracks::unplayable(info); !why.empty()) {
            say(file_name(file) + " was not taken: " + why, true);
            return false;
        }
        songs.push_back(std::move(song));
    }
    std::string error;
    u32 id = 0;
    {
        std::shared_ptr<void> owner;
        disc_reader reader;
        std::optional<EmuThread::Guard> guard;
        if (!manager) guard.emplace(app.emu_thread);
        std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, true, owner, reader);
        if (!opened) {
            if (!blocked.empty()) say(blocked, true);
            return false;
        }
        const std::time_t now = std::time(nullptr);
        const std::tm local = *std::localtime(&now);
        const u32 stamp = fatx::encode_time({static_cast<u32>(local.tm_year + 1900), static_cast<u32>(local.tm_mon + 1),
                                             static_cast<u32>(local.tm_mday), static_cast<u32>(local.tm_hour),
                                             static_cast<u32>(local.tm_min), static_cast<u32>(local.tm_sec)});
        const bool added = xbox_soundtracks::add(opened->e, name, songs, {stamp, stamp, stamp}, id, error);
        if (!finish(*opened, reader)) return false;
        if (!added) {
            say("The soundtrack was not added: " + error, true);
            refresh(app);
            return false;
        }
    }
    refresh(app);
    say("The soundtrack \"" + name + "\" was added with " + std::to_string(songs.size()) +
            (songs.size() == 1 ? " song" : " songs") + ". The dashboard's Music and the games that offer custom "
            "soundtracks list it.",
        false);
    return true;
}

bool xbox_saves_page::export_soundtrack(imgui_emusyne_app &app, u32 id, const std::string &folder) {
    std::string error;
    u32 files = 0;
    std::shared_ptr<void> owner;
    disc_reader reader;
    std::optional<EmuThread::Guard> guard;
    if (!manager) guard.emplace(app.emu_thread);
    std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, false, owner, reader);
    if (!opened) {
        if (!blocked.empty()) say(blocked, true);
        return false;
    }
    const std::filesystem::path to(std::u8string(folder.begin(), folder.end()));
    std::error_code ec;
    std::filesystem::create_directories(to, ec);
    const bool ok = xbox_soundtracks::export_songs(opened->e, id, [&](const std::string &name, std::span<const u8> bytes) {
        const std::filesystem::path out = to / std::filesystem::path(std::u8string(name.begin(), name.end()));
        std::FILE *f = nullptr;
#if defined(_WIN32)
        f = _wfopen(out.c_str(), L"wb");
#else
        f = std::fopen(out.c_str(), "wb");
#endif
        const bool wrote = f && std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
        if (f) std::fclose(f);
        files += wrote;
        return wrote;
    }, error);
    static_cast<void>(finish(*opened, reader));
    if (!ok) {
        say("The soundtrack was not exported: " + error, true);
        return false;
    }
    say(std::to_string(files) + (files == 1 ? " song" : " songs") + " exported to " + folder + ".", false);
    return true;
}

bool xbox_saves_page::remove_soundtrack(imgui_emusyne_app &app, u32 id) {
    std::string error;
    {
        std::shared_ptr<void> owner;
        disc_reader reader;
        std::optional<EmuThread::Guard> guard;
        if (!manager) guard.emplace(app.emu_thread);
        std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, true, owner, reader);
        if (!opened) {
            if (!blocked.empty()) say(blocked, true);
            return false;
        }
        const bool removed = xbox_soundtracks::remove(opened->e, id, error);
        if (!finish(*opened, reader)) return false;
        if (!removed) {
            say("The soundtrack was not deleted: " + error, true);
            return false;
        }
    }
    refresh(app);
    say("The soundtrack was deleted.", false);
    return true;
}

std::vector<std::pair<std::string, std::string>> xbox_saves_page::selected_saves() const {
    std::vector<std::pair<std::string, std::string>> out;
    for (const xbox_saves::title_info &title : titles)
        for (const xbox_saves::save_info &save : title.saves)
            if (selected.count({title.id, save.id})) out.emplace_back(title.id, save.id);
    return out;
}

size_t xbox_saves_page::selected_games() const {
    size_t games = 0;
    for (const xbox_saves::title_info &title : titles)
        games += std::any_of(title.saves.begin(), title.saves.end(),
                             [&](const xbox_saves::save_info &save) { return selected.count({title.id, save.id}) > 0; });
    return games;
}

bool xbox_saves_page::is_selected(const std::string &title_id, const std::string &save_id) const {
    return selected.count({title_id, save_id}) > 0;
}

void xbox_saves_page::select(const std::string &title_id, const std::string &save_id, bool on) {
    if (on) selected.insert({title_id, save_id});
    else selected.erase({title_id, save_id});
}

void xbox_saves_page::select_all(bool on) {
    selected.clear();
    if (!on) return;
    for (const xbox_saves::title_info &title : titles)
        for (const xbox_saves::save_info &save : title.saves) selected.insert({title.id, save.id});
}

std::string xbox_saves_page::selected_export_path(imgui_emusyne_app &app) const {
    const std::vector<std::pair<std::string, std::string>> saves = selected_saves();
    if (selected_games() == 1) return export_path(app, saves.front().first, saves.size() == 1 ? saves.front().second : "");
    // Several games' saves: named for the day.
    char day[32] = "";
    const std::time_t now = std::time(nullptr);
    if (const std::tm *local = std::localtime(&now)) std::strftime(day, sizeof day, "%Y-%m-%d", local);
    xbox_saves::save_set named;
    named.title_name = std::string("Xbox saves ") + day;
    return xbox_save_files::export_path(export_folder(app), named);
}

bool xbox_saves_page::export_selected(imgui_emusyne_app &app, bool title_data, const std::string &zip_path) {
    const std::vector<std::pair<std::string, std::string>> saves = selected_saves();
    if (saves.empty()) return false;
    // One request per game, in the list's order.
    std::vector<xbox_saves::gather_request> requests;
    for (const auto &[title_id, save_id] : saves) {
        if (requests.empty() || requests.back().title_id != title_id) {
            requests.emplace_back();
            requests.back().title_id = title_id;
            requests.back().title_data = title_data;
        }
        requests.back().save_ids.push_back(save_id);
    }
    std::shared_ptr<void> owner;
    disc_reader reader;
    std::optional<EmuThread::Guard> guard;
    if (!manager) guard.emplace(app.emu_thread);
    std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, false, owner, reader);
    if (!opened) {
        if (!blocked.empty()) say(blocked, true);
        return false;
    }
    std::vector<xbox_saves::save_set> sets;
    std::string error;
    const xbox_save_files::signing found = keys(app);
    if (!xbox_save_files::export_zip(opened->e, requests, zip_path, disk, console, std::time(nullptr), &found, sets,
                                     error)) {
        say("The saves could not be exported: " + error + ".", true);
        return false;
    }
    size_t count = 0;
    std::vector<std::string> unknown;
    for (const xbox_saves::save_set &set : sets) {
        count += set.saves.size();
        if (!set.signatures_title) unknown.push_back(set.title_name.empty() ? set.title_id : set.title_name);
    }
    std::string text = "Exported " + std::to_string(count) + (count == 1 ? " save" : " saves") + " of " +
                       std::to_string(sets.size()) + (sets.size() == 1 ? " game" : " games") + " to " + zip_path + ".";
    if (!unknown.empty()) {
        std::string list;
        for (size_t n = 0; n < unknown.size() && n < 4; ++n) list += (n ? ", " : "") + unknown[n];
        if (unknown.size() > 4) list += " and " + std::to_string(unknown.size() - 4) + " more";
        text += " No disc of " + list + " was found among your Xbox games, so how " +
                (unknown.size() == 1 ? "its" : "their") + " saves are signed is not recorded: another Xbox may call "
                "them damaged.";
    }
    say(text, false);
    return true;
}

void xbox_saves_page::back_up(imgui_emusyne_app &app) {
    std::shared_ptr<void> owner;
    disc_reader reader;
    std::optional<EmuThread::Guard> guard;
    if (!manager) guard.emplace(app.emu_thread);
    std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, false, owner, reader);
    if (!opened) {
        if (!blocked.empty()) say(blocked, true);
        return;
    }
    const std::string folder = archive_folder(app);
    const xbox_save_files::signing found = keys(app);
    xbox_save_files::backup_result result;
    std::string error;
    if (!xbox_save_files::archive_backup(opened->e, folder, disk, console, std::time(nullptr), "manual", &found, result,
                                         error)) {
        say("The saves were not backed up: " + error + ".", true);
        return;
    }
    if (!result.versions) {
        say("There are no saves on this disk to back up.", false);
    } else if (!result.written) {
        say("Nothing new to back up: the archive has this disk's saves and title data as they are now (" + folder +
                ").",
            false);
    } else {
        const u32 kept = result.versions - result.written;
        say("Backed up " + std::to_string(result.written) + (result.written == 1 ? " new version" : " new versions") +
                " of this disk's saves and title data to " + folder + "." +
                (kept ? " " + std::to_string(kept) + (kept == 1 ? " was" : " were") + " there already." : ""),
            false);
    }
}

void xbox_saves_page::give_identity(imgui_emusyne_app &app, bool missing_discs_ok) {
    identity_no_disc.clear();
    if (!manager) return;
    {
        std::shared_ptr<void> owner;
        disc_reader reader;
        std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, true, owner, reader);
        if (!opened) {
            say(blocked.empty() ? message : blocked, true);
            return;
        }
        xbox_save_files::identity_change change;
        std::string error;
        const std::vector<std::string> places = disc_places(app);
        const auto title_key = [&places](const std::string &id, xbox_saves::key16 &key, std::string &disc) {
            return xbox_save_files::find_title_key(places, id, key, disc);
        };
        const bool ok = xbox_save_files::give_console_identity(opened->e, disk, title_key, archive_folder(app),
                                                               std::time(nullptr), missing_discs_ok, change, error);
        const bool flushed = finish(*opened, reader);
        if (!ok && error.empty()) {
            identity_no_disc = change.no_disc;
            return;
        }
        if (!ok) {
            say("This Xbox keeps its serial number and HDD key: " + error + ".", true);
        } else if (flushed) {
            std::string text = "This Xbox has its own serial number now, " + change.serial + ", and its own HDD key.";
            if (change.files)
                text += " " + std::to_string(change.files) + (change.files == 1 ? " file" : " files") +
                        " of saves and title data of " + std::to_string(change.games) +
                        (change.games == 1 ? " game" : " games") + " were signed again for the new key.";
            else
                text += " None of its saves or title data were signed for the old key.";
            if (!change.no_disc.empty()) {
                std::string list;
                for (size_t n = 0; n < change.no_disc.size() && n < 4; ++n) list += (n ? ", " : "") + change.no_disc[n];
                if (change.no_disc.size() > 4) list += " and " + std::to_string(change.no_disc.size() - 4) + " more";
                text += " The saves and title data of " + list + " were left as they were (no disc found): if a "
                        "game calls them damaged, that is why.";
            }
            if (change.backup.versions)
                text += " The saves and title data were backed up to " + archive_folder(app) + " first.";
            text += " The old EEPROM is kept in " + change.old_nvram + ". Insignia's Setup Assistant can register "
                    "this Xbox now.";
            say(text, false);
        }
    }
    const std::string kept = message;
    const bool kept_failed = failed;
    refresh(app);
    say(kept, kept_failed);
}

bool xbox_saves_page::list_versions(imgui_emusyne_app &app) {
    versions.clear();
    std::string error;
    if (xbox_save_files::archive_list(archive_folder(app), versions, error)) return true;
    say("The archive cannot be read: " + error + ".", true);
    return false;
}

void xbox_saves_page::restore(imgui_emusyne_app &app, const xbox_save_files::archived_version &version) {
    pending.clear();
    pending_manifest.clear();
    pending_names.clear();
    confirm_wanted = false;
    {
        std::shared_ptr<void> owner;
        disc_reader reader;
        std::optional<EmuThread::Guard> guard;
        if (!manager) guard.emplace(app.emu_thread);
        std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, false, owner, reader);
        if (!opened) {
            say(blocked.empty() ? message : blocked, true);
            return;
        }
        std::vector<std::string> there;
        std::string error;
        if (!xbox_saves::existing_saves_of(opened->e, version.set, there, error)) {
            say("The backup was not restored: " + error + ".", true);
            return;
        }
        const std::string game = version.set.title_name.empty() ? version.set.title_id : version.set.title_name;
        for (const std::string &id : there) {
            std::string name = id;
            for (const xbox_saves::set_save &s : version.set.saves)
                if (fatx::same_name(s.id, id) && !s.name.empty()) name = s.name;
            pending_names.push_back(game + ": " + name);
        }
    }
    pending_manifest = version.manifest;
    if (!pending_names.empty()) {
        confirm_wanted = true;
        return;
    }
    answer(app, xbox_saves::ES_refuse);
}

void xbox_saves_page::write_version(imgui_emusyne_app &app, const std::string &manifest,
                                    xbox_saves::existing_saves mode) {
    {
        std::shared_ptr<void> owner;
        disc_reader reader;
        std::optional<EmuThread::Guard> guard;
        if (!manager) guard.emplace(app.emu_thread);
        std::unique_ptr<xbox_save_files::opened_disk> opened = open(app, true, owner, reader);
        if (!opened) {
            if (!blocked.empty()) say(blocked, true);
            return;
        }
        const xbox_save_files::signing found = keys(app);
        xbox_saves::apply_result result;
        xbox_save_files::resign_outcome outcome;
        std::string error;
        const bool ok = xbox_save_files::archive_restore(opened->e, archive_folder(app), manifest, mode,
                                                         std::time(nullptr), console, &found, result, outcome, error);
        const bool flushed = finish(*opened, reader);
        if (!ok) say("The backup was not restored: " + error + ".", true);
        else if (flushed) {
            const u32 saves = static_cast<u32>(result.saves_written.size());
            std::string text = "Restored " + std::to_string(saves) + (saves == 1 ? " save" : " saves") + " of " +
                               outcome.title + ".";
            if (const std::string note = xbox_save_files::resign_text(outcome); !note.empty()) text += " " + note;
            if (!result.check.clean()) text += " The disk's check found problems; see the log.";
            say(text, !result.check.clean());
        }
    }
    const std::string kept = message;
    const bool kept_failed = failed;
    refresh(app);
    say(kept, kept_failed);
}

void imgui_emusyne_app::render_xbox_saves_window() {
    if (!show_xbox_saves) {
        xbox_saves_was_showing = false;
        return;
    }
    xbox_saves_page &page = xbox_saves;
    // Listed again as the window opens and as the Xbox powers on or off.
    const i32 power = fsys && fsys->machine && fsys->machine->devices ? static_cast<i32>(fsys->machine->devices->power_state()) : -1;
    if (!xbox_saves_was_showing || power != xbox_saves_power) page.refresh(*this), xbox_content_listed = false;
    xbox_saves_power = power;
    xbox_saves_was_showing = true;
    ImGui::SetNextWindowSize(ImVec2(720, 460), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Xbox Saves", &show_xbox_saves)) {
        ImGui::End();
        return;
    }
    if (ImGui::BeginTabBar("##xbox_saves_tabs")) {
        if (ImGui::BeginTabItem("Saves")) {
            render_xbox_saves_page(page);
            ImGui::EndTabItem();
        }
        if (ImGui::BeginTabItem("Game Content")) {
            render_xbox_content_tab();
            ImGui::EndTabItem();
        }
        ImGui::EndTabBar();
    }
    ImGui::End();
}

void imgui_emusyne_app::render_xbox_save_manager() {
    if (!show_xbox_save_manager) {
        xbox_save_manager_was_showing = false;
        return;
    }
    xbox_saves_page &page = xbox_save_manager;
    const i32 power = fsys && fsys->machine && fsys->machine->devices ? static_cast<i32>(fsys->machine->devices->power_state()) : -1;
    if (!xbox_save_manager_was_showing || power != xbox_save_manager_power) page.refresh(*this);
    xbox_save_manager_power = power;
    xbox_save_manager_was_showing = true;
    ImGui::SetNextWindowSize(ImVec2(760, 500), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Xbox HDD Save Manager", &show_xbox_save_manager)) {
        ImGui::End();
        return;
    }
    render_xbox_saves_page(page);
    ImGui::End();
}

void imgui_emusyne_app::render_xbox_saves_page(xbox_saves_page &page) {
    const f32 wrap = ImGui::GetContentRegionAvail().x;
    const ImVec4 warning(1.0f, 0.75f, 0.3f, 1.0f);
    bool choose_disk = false, choose_eeprom = false, restore_wanted = false;
    ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + wrap);
    if (!page.disk.empty()) ImGui::TextDisabled("Hard disk: %s", page.disk.c_str());
    else if (page.manager)
        ImGui::TextDisabled("Choose an Xbox hard disk (.qcow2, or xemu's raw .bin), Emusyne's or xemu's, to see its saves. It is opened "
                            "only while no machine and no other program has it open.");
    if (page.manager && page.listed) {
        const xbox_save_files::console_eeprom &eeprom = page.eeprom;
        if (eeprom.where != xbox_save_files::EW_none)
            ImGui::TextDisabled("Console EEPROM: %s (%s)", eeprom.path.c_str(), where_text(eeprom.where));
        else
            ImGui::TextColored(warning, "No EEPROM of this hard disk's console was found%s, so saves from another "
                                        "Xbox are imported without being re-signed.",
                               eeprom.xemu_other_disk.empty() ? "" : " (xemu's settings name another hard disk)");
        if (page.identity_shared) {
            ImGui::TextColored(warning, "%s", imgui_emusyne_app::xbox_identity_shared_text);
            if (ImGui::Button(imgui_emusyne_app::xbox_identity_action)) page.identity_wanted = true;
        }
    }
    if (page.manager) {
        choose_disk = ImGui::Button("Choose a hard disk...");
        if (page.listed && page.eeprom.where != xbox_save_files::EW_nvram) {
            ImGui::SameLine();
            choose_eeprom = ImGui::Button(page.eeprom.where == xbox_save_files::EW_none ? "Choose the EEPROM..."
                                                                                         : "Choose another EEPROM...");
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("The console's eeprom.bin (xemu's), or an Emusyne disk's .nvram file.");
        }
        ImGui::SameLine();
        if (page.disk.empty()) ImGui::BeginDisabled();
        if (ImGui::Button("Refresh")) page.refresh(*this);
        if (page.disk.empty()) ImGui::EndDisabled();
    }
    if (!page.blocked.empty()) ImGui::TextColored(warning, "%s", page.blocked.c_str());
    if (!page.message.empty())
        ImGui::TextColored(page.failed ? ImVec4(1.0f, 0.45f, 0.3f, 1.0f) : ImVec4(0.55f, 0.9f, 0.55f, 1.0f), "%s",
                           page.message.c_str());
    ImGui::PopTextWrapPos();
    if (choose_disk) {
        std::string start = page.picked.empty() ? settings.get_xbox_hard_disk() : page.picked;
        if (start.empty()) start = own_xbox_machine_path(settings);
        const std::string disk = open_file_dialog("Choose an Xbox hard disk", folder_of(start) + "/",
                                                  {"*.qcow2", "*.bin", "*.img", "*.raw"},
                                                  "Xbox hard disk (.qcow2, or xemu's raw .bin, .img)");
        if (!disk.empty()) page.open_disk_file(*this, disk);
    }
    if (choose_eeprom) {
        std::string start = page.eeprom.xemu_other_disk;
        std::error_code ignored;
        for (const std::string &folder : xbox_saves_page::xemu_folders())
            if (start.empty() && std::filesystem::is_directory(native_path(folder), ignored)) start = folder + "/";
        if (start.empty()) start = folder_of(page.disk) + "/";
        const std::string chosen = open_file_dialog("Choose the console's EEPROM", start, {"*.bin", "*.nvram"},
                                                    "Xbox EEPROM (eeprom.bin, .nvram)");
        if (!chosen.empty()) page.choose_eeprom(*this, chosen);
    }
    const bool usable = page.listed && page.blocked.empty();
    if (!usable) ImGui::BeginDisabled();
    if (ImGui::Button("Import .zip files...")) {
        std::string start = settings.get_console_value("folder.xbox");
        if (start.empty()) start = page.export_folder(*this);
        const std::vector<std::string> zips =
            open_files_dialog("Import Xbox saves", start + "/", {"*.zip"}, "Xbox saves (.zip)");
        if (!zips.empty()) page.import(*this, zips);
    }
    if (ImGui::IsItemHovered()) ImGui::SetTooltip("One .zip of saves, or many at once.");
    ImGui::SameLine();
    if (ImGui::Button("Import a folder...")) {
        const std::string folder = folder_dialog("Import Xbox saves from a folder", page.export_folder(*this));
        if (!folder.empty()) page.import(*this, folder);
    }
    if (page.manager) {
        ImGui::SameLine();
        if (ImGui::Button("Back up")) page.back_up(*this);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Every save on this disk into the save archive, where each version is kept: %s",
                              page.archive_folder(*this).c_str());
        ImGui::SameLine();
        if (ImGui::Button("Restore...")) restore_wanted = page.list_versions(*this);
    }
    if (!usable) ImGui::EndDisabled();
    if (!page.manager) {
        ImGui::SameLine();
        if (ImGui::Button("Refresh")) page.refresh(*this);
    }
    ImGui::SameLine();
    ImGui::Checkbox("Exports include title data", &xbox_saves_title_data);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("A game's own files in TDATA (caches, settings), apart from its saves.");
    // Many saves at once: those checked in the list.
    bool export_selected = false, delete_selected = false;
    if (usable && !page.titles.empty()) {
        const std::vector<std::pair<std::string, std::string>> chosen = page.selected_saves();
        if (ImGui::Button("Select all")) page.select_all(true);
        ImGui::SameLine();
        if (ImGui::Button("Select none")) page.select_all(false);
        ImGui::SameLine();
        ImGui::BeginDisabled(chosen.empty());
        export_selected = ImGui::Button("Export selected...");
        ImGui::SameLine();
        delete_selected = ImGui::Button("Delete selected...");
        ImGui::EndDisabled();
        ImGui::SameLine();
        const size_t games = page.selected_games();
        if (chosen.empty()) ImGui::TextDisabled("No saves selected");
        else
            ImGui::TextDisabled("%zu %s of %zu %s selected", chosen.size(), chosen.size() == 1 ? "save" : "saves", games,
                                games == 1 ? "game" : "games");
    }
    ImGui::Separator();

    if (usable && page.titles.empty()) ImGui::TextDisabled("There are no saves on this disk.");
    std::string export_title, export_save, delete_title, delete_save, delete_name;
    if (usable && ImGui::BeginChild("##xbox_saves_list")) {
        for (const xbox_saves::title_info &title : page.titles) {
            ImGui::PushID(title.id.c_str());
            const std::string header = title_label(title) + "  (" + std::to_string(title.saves.size()) +
                                       (title.saves.size() == 1 ? " save)" : " saves)") + "###title";
            const f32 icon_side = ImGui::GetFrameHeight() * 1.6f;
            if (my_texture *icon = page.title_icon(*this, title)) {
                ImGui::Image(icon->for_image(false), ImVec2(icon_side, icon_side));
                ImGui::SameLine();
            }
            const bool open = ImGui::CollapsingHeader(header.c_str(), ImGuiTreeNodeFlags_DefaultOpen);
            if (open) {
                ImGui::TextDisabled("Title %s%s", title.id.c_str(),
                                    title.title_data ? ("; title data " + size_text(title.title_data_bytes)).c_str() : "");
                if (!title.saves.empty()) {
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Export all...")) export_title = title.id;
                    ImGui::SameLine();
                    bool all = std::all_of(title.saves.begin(), title.saves.end(), [&](const xbox_saves::save_info &save) {
                        return page.is_selected(title.id, save.id);
                    });
                    if (ImGui::Checkbox("Select the game's", &all))
                        for (const xbox_saves::save_info &save : title.saves) page.select(title.id, save.id, all);
                }
                if (ImGui::BeginTable("##saves", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
                    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, ImGui::GetFrameHeight());
                    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, icon_side);
                    ImGui::TableSetupColumn("Save", ImGuiTableColumnFlags_WidthStretch, 3.0f);
                    ImGui::TableSetupColumn("Last written", ImGuiTableColumnFlags_WidthStretch, 2.0f);
                    ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                    ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 140.0f);
                    for (const xbox_saves::save_info &save : title.saves) {
                        ImGui::PushID(save.id.c_str());
                        ImGui::TableNextRow();
                        ImGui::TableNextColumn();
                        bool on = page.is_selected(title.id, save.id);
                        if (ImGui::Checkbox("##selected", &on)) page.select(title.id, save.id, on);
                        ImGui::TableNextColumn();
                        if (my_texture *icon = page.save_icon(*this, title, save))
                            ImGui::Image(icon->for_image(false), ImVec2(icon_side, icon_side));
                        ImGui::TableNextColumn();
                        ImGui::AlignTextToFramePadding();
                        ImGui::TextUnformatted(save_label(save).c_str());
                        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Save %s, %u files", save.id.c_str(), save.files);
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(fatx::time_text(save.newest).c_str());
                        if (ImGui::IsItemHovered())
                            ImGui::SetTooltip("The Xbox's clock when the game last wrote it");
                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(size_text(save.bytes).c_str());
                        ImGui::TableNextColumn();
                        if (ImGui::SmallButton("Export...")) {
                            export_title = title.id;
                            export_save = save.id;
                        }
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Delete")) {
                            delete_title = title.id;
                            delete_save = save.id;
                            delete_name = save_label(save) + " (" + title_label(title) + ")";
                        }
                        ImGui::PopID();
                    }
                    ImGui::EndTable();
                }
            }
            ImGui::PopID();
        }
    }
    // The custom soundtracks (the dashboard's Music): WMA files in, a soundtrack's songs out, one deleted.
    i64 soundtrack_export = -1, soundtrack_delete = -1;
    bool soundtrack_add = false;
    if (usable) {
        const std::string header = "Custom soundtracks  (" + std::to_string(page.soundtracks.soundtracks.size()) + ")###soundtracks";
        if (ImGui::CollapsingHeader(header.c_str())) {
            ImGui::TextDisabled("The dashboard's Music, and the games that let you choose your own music, play these.");
            if (!page.soundtracks.soundtracks.empty() && ImGui::BeginTable("soundtracks", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
                ImGui::TableSetupColumn("Soundtrack", ImGuiTableColumnFlags_WidthStretch);
                ImGui::TableSetupColumn("Songs");
                ImGui::TableSetupColumn("Length");
                ImGui::TableSetupColumn("");
                ImGui::TableHeadersRow();
                for (const xbox_soundtracks::soundtrack &st : page.soundtracks.soundtracks) {
                    ImGui::PushID(static_cast<int>(st.id));
                    ImGui::TableNextRow();
                    ImGui::TableNextColumn();
                    ImGui::TextUnformatted(st.name.c_str());
                    ImGui::TableNextColumn();
                    ImGui::Text("%zu", st.songs.size());
                    ImGui::TableNextColumn();
                    ImGui::Text("%u:%02u", st.milliseconds / 60000, st.milliseconds / 1000 % 60);
                    ImGui::TableNextColumn();
                    if (ImGui::SmallButton("Export...")) soundtrack_export = st.id;
                    ImGui::SameLine();
                    if (ImGui::SmallButton("Delete")) soundtrack_delete = st.id;
                    ImGui::PopID();
                }
                ImGui::EndTable();
            }
            static char name[64] = "My soundtrack";
            ImGui::SetNextItemWidth(ImGui::GetFontSize() * 14);
            ImGui::InputText("##soundtrack_name", name, sizeof name);
            ImGui::SameLine();
            if (ImGui::Button("Add WMA files as this soundtrack...")) soundtrack_add = true;
            if (soundtrack_add) page.pending_soundtrack_name = name;
            ImGui::TextDisabled("WMA 1 or 2 files, as the Xbox's games play. Other music: copy an audio CD in the dashboard.");
        }
    }
    if (usable) ImGui::EndChild();
    if (soundtrack_add) {
        const std::vector<std::string> files = open_files_dialog("WMA songs for the soundtrack", "", {"*.wma"}, "WMA songs");
        if (!files.empty()) page.import_soundtrack(*this, page.pending_soundtrack_name, files);
    }
    if (soundtrack_export >= 0) {
        const std::string folder = folder_dialog("Export the soundtrack's songs to a folder", "");
        if (!folder.empty()) page.export_soundtrack(*this, static_cast<u32>(soundtrack_export), folder);
    }
    if (soundtrack_delete >= 0) page.remove_soundtrack(*this, static_cast<u32>(soundtrack_delete));

    if (!export_title.empty()) {
        const std::string suggested = page.export_path(*this, export_title, export_save);
        std::error_code ignored;
        std::filesystem::create_directories(native_path(page.export_folder(*this)), ignored);
        const std::string picked = save_file_dialog("Export Xbox saves", suggested, {"*.zip"}, "Xbox saves (.zip)");
        if (!picked.empty()) {
            std::filesystem::path chosen = native_path(picked);
            if (chosen.extension() != ".zip") chosen += ".zip";
            const std::u8string text = chosen.u8string();
            page.export_saves(*this, export_title, export_save, xbox_saves_title_data,
                              std::string(reinterpret_cast<const char *>(text.data()), text.size()));
        }
    }
    if (export_selected) {
        std::error_code ignored;
        std::filesystem::create_directories(native_path(page.export_folder(*this)), ignored);
        const std::string picked =
            save_file_dialog("Export Xbox saves", page.selected_export_path(*this), {"*.zip"}, "Xbox saves (.zip)");
        if (!picked.empty()) {
            std::filesystem::path chosen = native_path(picked);
            if (chosen.extension() != ".zip") chosen += ".zip";
            const std::u8string text = chosen.u8string();
            page.export_selected(*this, xbox_saves_title_data,
                                 std::string(reinterpret_cast<const char *>(text.data()), text.size()));
        }
    }
    if (!delete_save.empty()) {
        xbox_saves_delete = {delete_title, delete_save, delete_name, {}, {}};
        ImGui::OpenPopup("Delete this save?");
    }
    if (delete_selected) {
        xbox_saves_delete = {};
        xbox_saves_delete.saves = page.selected_saves();
        for (const xbox_saves::title_info &title : page.titles)
            for (const xbox_saves::save_info &save : title.saves)
                if (page.is_selected(title.id, save.id))
                    xbox_saves_delete.names.push_back(save_label(save) + " (" + title_label(title) + ")");
        ImGui::OpenPopup("Delete these saves?");
    }
    if (ImGui::BeginPopupModal("Delete this save?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Delete %s from the Xbox hard disk?", xbox_saves_delete.name.c_str());
        ImGui::TextDisabled("It cannot be brought back. Export it first to keep a copy.");
        if (ImGui::Button("Delete")) {
            page.remove(*this, xbox_saves_delete.title, xbox_saves_delete.save);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (ImGui::BeginPopupModal("Delete these saves?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const size_t count = xbox_saves_delete.saves.size();
        ImGui::Text("Delete %zu %s from the Xbox hard disk?", count, count == 1 ? "save" : "saves");
        for (size_t n = 0; n < xbox_saves_delete.names.size() && n < 10; ++n)
            ImGui::BulletText("%s", xbox_saves_delete.names[n].c_str());
        if (xbox_saves_delete.names.size() > 10) ImGui::TextDisabled("and %zu more", xbox_saves_delete.names.size() - 10);
        ImGui::TextDisabled("They cannot be brought back. Export them first to keep a copy.");
        if (ImGui::Button(count == 1 ? "Delete it" : "Delete them")) {
            page.remove(*this, xbox_saves_delete.saves);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (page.identity_wanted && page.listed && page.blocked.empty()) {
        page.identity_wanted = false;
        if (page.identity_shared) ImGui::OpenPopup("Give this Xbox its own identity?");
    }
    if (ImGui::BeginPopupModal("Give this Xbox its own identity?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        ImGui::TextUnformatted(xbox_identity_change_text);
        ImGui::Spacing();
        ImGui::TextDisabled("Every save and the games' title data are backed up to the save archive first (%s), and "
                            "the old EEPROM is kept as %s.nvram.old.", page.archive_folder(*this).c_str(),
                            file_name(page.disk).c_str());
        ImGui::PopTextWrapPos();
        bool asked = false;
        if (ImGui::Button("Give it its own identity")) {
            page.give_identity(*this, false);
            asked = !page.identity_no_disc.empty();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        if (asked) ImGui::OpenPopup("Some games' discs were not found");
    }
    if (ImGui::BeginPopupModal("Some games' discs were not found", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 32.0f);
        ImGui::TextUnformatted("No disc of these games was found among your Xbox games, so Emusyne cannot tell "
                               "whether their saves and title data are signed for this console:");
        for (size_t n = 0; n < page.identity_no_disc.size() && n < 10; ++n)
            ImGui::BulletText("%s", page.identity_no_disc[n].c_str());
        if (page.identity_no_disc.size() > 10) ImGui::TextDisabled("and %zu more", page.identity_no_disc.size() - 10);
        ImGui::TextUnformatted("If they are, those games will call them damaged after the change. To keep them, put "
                               "the games in your Xbox games folder (or start each once), then try again.");
        ImGui::PopTextWrapPos();
        if (ImGui::Button("Go on anyway")) {
            page.give_identity(*this, true);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            page.identity_no_disc.clear();
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }
    if (restore_wanted) ImGui::OpenPopup("Restore a backup");
    const xbox_save_files::archived_version *restore_version = nullptr;
    if (ImGui::BeginPopupModal("Restore a backup", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::TextDisabled("The save archive: %s", page.archive_folder(*this).c_str());
        if (page.versions.empty())
            ImGui::TextUnformatted("It has no backups yet: Back up keeps a copy of every save on the disk.");
        const f32 row = ImGui::GetFrameHeightWithSpacing();
        const f32 rows = static_cast<f32>(std::min<size_t>(page.versions.size(), 12) + 1);
        if (!page.versions.empty() &&
            ImGui::BeginTable("##versions", 6, ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                                                   ImGuiTableFlags_SizingFixedFit,
                              ImVec2(ImGui::GetFontSize() * 48.0f, row * rows))) {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("Game", ImGuiTableColumnFlags_WidthStretch, 2.0f);
            ImGui::TableSetupColumn("Save", ImGuiTableColumnFlags_WidthStretch, 2.0f);
            ImGui::TableSetupColumn("Last written");
            ImGui::TableSetupColumn("Backed up");
            ImGui::TableSetupColumn("From", ImGuiTableColumnFlags_WidthStretch, 1.5f);
            ImGui::TableSetupColumn("");
            ImGui::TableHeadersRow();
            for (const xbox_save_files::archived_version &version : page.versions) {
                const xbox_saves::save_set &set = version.set;
                ImGui::PushID(version.manifest.c_str());
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::AlignTextToFramePadding();
                ImGui::TextUnformatted((set.title_name.empty() ? set.title_id : set.title_name).c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(set_label(set).c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(fatx::time_text(set.newest()).substr(0, 16).c_str());
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("The Xbox's clock when the game last wrote it");
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(when_text(set.captured).c_str());
                ImGui::TableNextColumn();
                ImGui::TextUnformatted(file_name(set.source).c_str());
                if (ImGui::IsItemHovered() && !set.source.empty()) ImGui::SetTooltip("%s", set.source.c_str());
                ImGui::TableNextColumn();
                if (ImGui::SmallButton("Restore")) restore_version = &version;
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        if (ImGui::Button("Close") || restore_version) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    if (restore_version) {
        const xbox_save_files::archived_version version = *restore_version;
        page.restore(*this, version);
    }
    if (page.confirm_wanted) ImGui::OpenPopup("Saves already on the disk");
    if (ImGui::BeginPopupModal("Saves already on the disk", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        const char *which = page.pending_manifest.empty() ? "imported" : "restored";
        ImGui::TextUnformatted("The hard disk has these saves already:");
        for (size_t n = 0; n < page.pending_names.size() && n < 12; ++n)
            ImGui::BulletText("%s", page.pending_names[n].c_str());
        if (page.pending_names.size() > 12) ImGui::TextDisabled("and %zu more", page.pending_names.size() - 12);
        ImGui::TextDisabled("Replace them with the %s ones, or keep both (the %s ones as new saves)?", which, which);
        bool closed = false;
        if (ImGui::Button("Replace")) {
            page.answer(*this, xbox_saves::ES_replace);
            closed = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Keep both")) {
            page.answer(*this, xbox_saves::ES_keep_both);
            closed = true;
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            page.answer(*this, xbox_saves::ES_refuse);
            closed = true;
        }
        if (closed) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
}
