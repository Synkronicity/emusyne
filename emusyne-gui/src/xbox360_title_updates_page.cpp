#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>

#include "application.h"
#include "imgui.h"
#include "tinyfiledialogs.h"
#include "ui_script.h"
#include "xbox360_title_updates_page.h"

namespace tuf = xbox360_title_update_files;
using xbox360_content::version_text;

namespace {

std::filesystem::path native_path(const std::string &path) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(path.data()), path.size()));
}

std::string file_name(const std::string &path) {
    const std::u8string name = native_path(path).filename().u8string();
    return std::string(reinterpret_cast<const char *>(name.data()), name.size());
}

std::string folder_of(const std::string &path) {
    const std::u8string folder = native_path(path).parent_path().u8string();
    return std::string(reinterpret_cast<const char *>(folder.data()), folder.size());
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

fatx::times now_stamps() {
    const std::time_t t = std::time(nullptr);
    std::tm local{};
#ifdef _WIN32
    localtime_s(&local, &t);
#else
    localtime_r(&t, &local);
#endif
    const u32 stamp = fatx::encode_time({u32(local.tm_year + 1900), u32(local.tm_mon + 1), u32(local.tm_mday),
                                         u32(local.tm_hour), u32(local.tm_min), u32(local.tm_sec)},
                                        fatx::xbox360_epoch);
    return {stamp, stamp, stamp};
}

std::string title_label(const xbox360_content::title_update &u) {
    const std::string &name = u.title_name.empty() ? u.display_name : u.title_name;
    return (name.empty() ? std::string("Title") : name) + " (" + hex8(u.title_id) + ")";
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
    return tuf::library_folder(saves);
}

bool xbox360_title_updates_page::machine_on(imgui_emusyne_app &app) const {
    const full_system *fsys = app.fsys;
    return fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX360 && fsys->machine && fsys->machine->devices &&
           fsys->machine->devices->power_state() == SPS_on;
}

void xbox360_title_updates_page::refresh(imgui_emusyne_app &app) {
    listed = false;
    installed.clear();
    skipped.clear();
    blocked.clear();
    if (drive.empty()) drive = app.settings.get_resource_binding_path(jsm::systems::XBOX360, "hard_disk");
    if (disc.empty()) disc = app.settings.get_resource_binding_path(jsm::systems::XBOX360, "disc");
    disc_known = false;
    disc_error.clear();
    if (!disc.empty()) disc_known = tuf::disc_title(disc, disc_title, disc_error);
    static_cast<void>(tuf::list_library(library_root(app), library, library_skipped));
    if (drive.empty()) {
        blocked = "No 360 hard drive image is chosen: choose one, or bind one to the 360's hard drive and play once.";
        return;
    }
    if (machine_on(app)) {
        blocked = "The 360 is on. Power it off to see or change its title updates: while it runs, it keeps its "
                  "drive's files in memory.";
        return;
    }
    std::string error;
    std::unique_ptr<tuf::opened_drive> opened = tuf::open_drive(drive, false, error);
    if (!opened) {
        blocked = file_name(drive) + ": " + error + ".";
        return;
    }
    if (!xbox360_content::list_title_updates(opened->data, installed, skipped, error)) {
        blocked = "The drive's title updates could not be read: " + error + ".";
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

void xbox360_title_updates_page::install_bytes(imgui_emusyne_app &app, const std::vector<u8> &bytes, const std::string &name) {
    if (machine_on(app)) {
        say("The 360 is on: power it off to change its title updates.", true);
        return;
    }
    std::string error;
    std::unique_ptr<tuf::opened_drive> opened = tuf::open_drive(drive, true, error);
    xbox360_content::installed_update done;
    if (!opened || !xbox360_content::install_title_update(opened->data, bytes, name, now_stamps(), done, error) ||
        !tuf::close_drive(*opened, error)) {
        say("The update was not put on the drive: " + error + ".", true);
        return;
    }
    say(title_label(done.update) + ": version " + version_text(done.update.target_version) +
            " is on the drive; the title loads it when it starts.",
        false);
}

void xbox360_title_updates_page::activate(imgui_emusyne_app &app, const tuf::library_update &update) {
    std::vector<u8> bytes;
    xbox360_content::title_update checked;
    std::string error;
    if (!tuf::read_title_update(update.path, bytes, checked, error)) {
        say(file_name(update.path) + " could not be read: " + error + ".", true);
        return;
    }
    install_bytes(app, bytes, update.update.file_name);
    refresh(app);
}

void xbox360_title_updates_page::deactivate(imgui_emusyne_app &app, u32 title_id) {
    if (machine_on(app)) {
        say("The 360 is on: power it off to change its title updates.", true);
        return;
    }
    std::string error;
    u32 removed = 0;
    std::unique_ptr<tuf::opened_drive> opened = tuf::open_drive(drive, true, error);
    if (!opened || !xbox360_content::remove_title_updates(opened->data, title_id, removed, error) ||
        !tuf::close_drive(*opened, error))
        say("The drive could not be changed: " + error + ".", true);
    else
        say(hex8(title_id) + ": no title update on the drive (the library keeps its copies).", false);
    refresh(app);
}

void xbox360_title_updates_page::add_file(imgui_emusyne_app &app, const std::string &path, bool install) {
    std::vector<u8> bytes;
    xbox360_content::title_update u;
    std::string error;
    tuf::library_update kept;
    if (!tuf::read_title_update(path, bytes, u, error) ||
        !tuf::add_to_library(library_root(app), bytes, file_name(path), kept, error)) {
        say(file_name(path) + " was not taken: " + error + ".", true);
        return;
    }
    say(title_label(u) + ": " + version_text(u.target_version) + " is in the library.", false);
    if (install) install_bytes(app, bytes, kept.update.file_name);
    refresh(app);
}

void xbox360_title_updates_page::forget(imgui_emusyne_app &app, const tuf::library_update &update) {
    std::string error;
    if (!tuf::remove_from_library(update, error))
        say(error + ".", true);
    else
        say(file_name(update.path) + " is out of the library (the drive keeps what is on it).", false);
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
        std::vector<tuf::xboxunity::offer> found;
        bool ok = tuf::xboxunity::fetch(tuf::xboxunity::list_url(title), scratch, "", &cancel, error);
        if (ok) {
            std::ifstream in(scratch);
            text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            ok = tuf::xboxunity::parse_listing(text, found, error);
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

void xbox360_title_updates_page::download(imgui_emusyne_app &app, const tuf::xboxunity::offer &offer, bool install) {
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
        install_when_done = install;
    }
    cancel.store(false);
    job.store(JS_downloading);
    const std::string url = tuf::xboxunity::download_url(offer.id), listed_id = offer.content_id;
    const u32 number = offer.number;
    worker = std::thread([this, url, partial, headers, listed_id, number]() {
        std::string error, name;
        std::vector<u8> bytes;
        bool ok = tuf::xboxunity::fetch(url, partial, headers, &cancel, error);
        if (ok) {
            name = tuf::xboxunity::file_name_from_headers(headers);
            if (name.empty()) name = "tu_" + std::to_string(number);
            xbox360_content::title_update u;
            ok = tuf::read_title_update(partial, bytes, u, error);
            // XboxUnity's hash is the package's content ID: the one it listed is the one that came.
            if (ok && !listed_id.empty() && hex_digest(u.content_id) != listed_id) {
                ok = false;
                error = "the package is not the one XboxUnity listed (content ID " + hex_digest(u.content_id) + ")";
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
    bool install = false;
    {
        std::lock_guard lock(results);
        bytes = std::move(downloaded);
        name = downloaded_name;
        error = job_error;
        what = downloading;
        install = install_when_done;
        downloaded.clear();
        downloading.clear();
    }
    job.store(JS_idle);
    if (state == JS_failed) {
        say((what.empty() ? "XboxUnity's listing" : what) + " did not come: " + error + ".", true);
        return;
    }
    if (bytes.empty()) return; // a listing: the window shows it
    tuf::library_update kept;
    if (!tuf::add_to_library(library_root(app), bytes, name, kept, error)) {
        say(what + " was not kept: " + error + ".", true);
        return;
    }
    say(what + " is in the library (" + file_name(kept.path) + ", " + size_text(bytes.size()) + ").", false);
    if (install) install_bytes(app, bytes, kept.update.file_name);
    refresh(app);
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
    ImGui::SetNextWindowSize(ImVec2(760, 520), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Xbox 360 Title Updates", &show_xbox360_updates)) {
        ImGui::End();
        return;
    }
    const ImVec4 warning(1.0f, 0.75f, 0.3f, 1.0f), dim(0.6f, 0.6f, 0.6f, 1.0f);
    ImGui::PushTextWrapPos(0.0f);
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
    if (!page.blocked.empty()) ImGui::TextColored(warning, "%s", page.blocked.c_str());
    if (!page.message.empty()) {
        if (page.failed) ImGui::TextColored(warning, "%s", page.message.c_str());
        else ImGui::TextUnformatted(page.message.c_str());
    }
    ImGui::PopTextWrapPos();

    // The library by title, each title's updates as choices (none, or one on the drive), with what is
    // on the drive that the library lacks.
    ImGui::SeparatorText("Title updates");
    std::map<u32, std::string> titles;
    for (const tuf::library_update &u : page.library) titles.emplace(u.update.title_id, title_label(u.update));
    for (const xbox360_content::installed_update &u : page.installed) titles.emplace(u.update.title_id, title_label(u.update));
    if (page.disc_known) titles.emplace(page.disc_title.title_id, hex8(page.disc_title.title_id) + " (the disc)");
    const tuf::library_update *activate = nullptr, *forget = nullptr;
    u32 deactivate = 0;
    bool deactivate_wanted = false;
    if (titles.empty()) ImGui::TextDisabled("None in the library or on the drive yet.");
    for (const auto &[title, label] : titles) {
        ImGui::PushID(static_cast<int>(title));
        ImGui::TextUnformatted(label.c_str());
        ImGui::Indent();
        const xbox360_content::installed_update *on_drive = nullptr;
        for (const xbox360_content::installed_update &u : page.installed)
            if (u.update.title_id == title) on_drive = &u;
        const bool can_write = page.listed;
        ImGui::BeginDisabled(!can_write);
        if (ImGui::RadioButton("None on the drive", page.listed && !on_drive) && on_drive) deactivate = title, deactivate_wanted = true;
        ImGui::EndDisabled();
        bool drive_in_library = false;
        for (const tuf::library_update &u : page.library) {
            if (u.update.title_id != title) continue;
            const bool active = on_drive && on_drive->update.content_id == u.update.content_id;
            drive_in_library |= active;
            ImGui::PushID(u.path.c_str());
            ImGui::BeginDisabled(!can_write);
            const std::string choice = "Version " + version_text(u.update.target_version) + "  (" + u.update.file_name + ", " +
                                       size_text(u.update.size) + ")";
            if (ImGui::RadioButton(choice.c_str(), active) && !active) activate = &u;
            ImGui::EndDisabled();
            ImGui::SameLine();
            if (ImGui::SmallButton("Delete from library")) forget = &u;
            ImGui::PopID();
        }
        if (on_drive && !drive_in_library)
            ImGui::TextColored(dim, "On the drive, not in the library: version %s (%s)",
                               version_text(on_drive->update.target_version).c_str(), on_drive->update.file_name.c_str());
        ImGui::Unindent();
        ImGui::PopID();
    }
    for (const std::string &s : page.skipped) ImGui::TextColored(warning, "Not a title update: %s", s.c_str());
    const bool add_wanted = ImGui::Button("Add an update from a file...");
    ImGui::SameLine();
    ImGui::TextDisabled("Library: %s", page.library_root(*this).c_str());

    // XboxUnity, for the disc's title.
    ImGui::SeparatorText("XboxUnity");
    const int state = page.job.load();
    const bool busy = state == xbox360_title_updates_page::JS_listing || state == xbox360_title_updates_page::JS_downloading;
    ImGui::BeginDisabled(!page.disc_known || busy);
    if (ImGui::Button("Find updates for the disc")) page.find_offers(*this);
    ImGui::EndDisabled();
    std::optional<tuf::xboxunity::offer> fetch;
    bool fetch_install = false;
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
            for (const tuf::xboxunity::offer &o : page.offers) {
                const bool ours = o.media_id == page.disc_title.media_id;
                bool have = false;
                for (const tuf::library_update &u : page.library) have |= hex_digest(u.update.content_id) == o.content_id;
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
                ImGui::BeginDisabled(busy || have || !ours || !page.listed);
                if (ImGui::SmallButton("Download and install")) fetch = o, fetch_install = true;
                ImGui::EndDisabled();
                ImGui::PopID();
            }
            ImGui::EndTable();
        } else if (page.disc_known && page.offers_title == page.disc_title.title_id && page.offers.empty() &&
                   state == xbox360_title_updates_page::JS_idle) {
            ImGui::TextDisabled("XboxUnity lists none for this title (or it has not been asked).");
        }
    }
    if (fetch) page.download(*this, *fetch, fetch_install);
    ImGui::End();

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
        const std::string chosen = open_file_dialog("Add a title update (an STFS package)", page.library_root(*this) + "/", {},
                                                    "Title update");
        if (!chosen.empty()) page.add_file(*this, chosen, false);
    }
    if (activate) {
        const tuf::library_update chosen = *activate;
        page.activate(*this, chosen);
    } else if (deactivate_wanted) {
        page.deactivate(*this, deactivate);
    } else if (forget) {
        const tuf::library_update chosen = *forget;
        page.forget(*this, chosen);
    }
}
