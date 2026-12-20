#include <cstdio>
#include <filesystem>
#include <map>
#include <optional>

#include "application.h"
#include "game_content.h"
#include "imgui.h"
#include "tinyfiledialogs.h"
#include "ui_script.h"
#include "xbox_content_page.h"
#include "xbox_saves_page.h"

namespace gc = xbox_game_content;

namespace {

std::filesystem::path native_path(const std::string &path) {
    return std::filesystem::path(std::u8string(reinterpret_cast<const char8_t *>(path.data()), path.size()));
}

std::string within(const std::string &root, const std::string &folder) {
    const std::filesystem::path relative = native_path(folder).lexically_relative(native_path(root));
    const std::u8string text = relative.u8string();
    return relative.empty() || relative == "." ? std::string("(the library's top folder)")
                                               : std::string(reinterpret_cast<const char *>(text.data()), text.size());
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

std::string folder_dialog(const char *title, const std::string &start) {
    std::string answer;
    if (ui_script_answer(answer)) return answer;
    const char *picked = tinyfd_selectFolderDialog(title, start.c_str());
    return picked ? picked : "";
}

std::string joined(const std::vector<std::string> &lines) {
    std::string out;
    for (const std::string &line : lines) out += (out.empty() ? "" : "; ") + line;
    if (!out.empty() && out[0] >= 'a' && out[0] <= 'z') out[0] = static_cast<char>(out[0] - 'a' + 'A');
    return out;
}

std::string label_of(const xbox_content::content_meta &m, bool update) {
    const std::string name = m.name.empty() ? std::string(update ? "Update" : "Content") : m.name;
    return name;
}

bool xbox_on(imgui_emusyne_app &app) {
    const full_system *fsys = app.fsys;
    return fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX && fsys->machine && fsys->machine->devices &&
           fsys->machine->devices->power_state() == SPS_on;
}

// The title a game is known by: its saves' TitleMeta name on this disk, else none.
std::string title_name(const xbox_saves_page &saves, u32 title_id) {
    for (const xbox_saves::title_info &t : saves.titles)
        if (std::strtoul(t.id.c_str(), nullptr, 16) == title_id) return t.name;
    return {};
}

} // namespace

std::string game_content_root(imgui_emusyne_app &app) {
    std::string saves = app.settings.get_saves_dir();
    if (saves.empty()) saves = AppSettings::default_saves_dir();
    return app.settings.get_setting_string("game_content_dir", game_content::default_root(saves));
}

void xbox_content_page::say(std::string text, bool error) {
    message = std::move(text);
    failed = error;
}

void xbox_content_page::refresh(imgui_emusyne_app &app, xbox_saves_page &saves) {
    listed = false;
    installed.clear();
    skipped.clear();
    blocked.clear();
    library.clear();
    library_skipped.clear();
    static_cast<void>(gc::list_library(game_content_root(app), library, library_skipped));
    std::shared_ptr<void> owner;
    disc_reader reader;
    std::unique_ptr<xbox_save_files::opened_disk> disk = saves.open(app, false, owner, reader);
    if (!disk) {
        blocked = saves.blocked.empty() ? "The disk cannot be read now." : saves.blocked;
        if (xbox_on(app)) blocked += " Choices made now go on the disk when the Xbox next starts.";
        return;
    }
    const xbox_save_files::signing keys = saves.keys(app);
    key_known = keys.console;
    hdd_key = keys.kernel_hdd_key;
    std::string error;
    if (!xbox_content::list_installed(disk->e, key_known ? &hdd_key : nullptr, installed, skipped, error)) {
        blocked = "The disk's content could not be read: " + error + ".";
        return;
    }
    listed = true;
}

void xbox_content_page::sync(imgui_emusyne_app &app, xbox_saves_page &saves, u32 title_id) {
    if (xbox_on(app)) {
        message += " It goes on the disk when the Xbox next starts.";
        return;
    }
    std::shared_ptr<void> owner;
    disc_reader reader;
    std::unique_ptr<xbox_save_files::opened_disk> disk = saves.open(app, true, owner, reader);
    if (!disk) {
        message += " The disk was not changed: " + (saves.blocked.empty() ? saves.message : saves.blocked);
        refresh(app, saves);
        return;
    }
    const xbox_save_files::signing keys = saves.keys(app);
    if (!keys.console) {
        say(message + " The disk was not changed: this console's key is not known (no EEPROM), so content cannot be "
                      "signed for it.",
            true);
        disk.reset();
        refresh(app, saves);
        return;
    }
    const std::string root = game_content_root(app);
    std::vector<gc::library_item> items;
    std::vector<std::string> passed_over, done;
    static_cast<void>(gc::list_library(root, items, passed_over));
    std::string error;
    const bool ok = title_id ? gc::sync_title(disk->e, keys.kernel_hdd_key, root, items, title_id, gc::now_stamps(), done, error)
                             : gc::sync_all(disk->e, keys.kernel_hdd_key, root, done, error);
    if (!ok) say(message + " The disk was not changed: " + error + ".", true);
    else if (!done.empty()) message += " " + joined(done) + ".";
    static_cast<void>(saves.finish(*disk, reader));
    disk.reset(); // its lock let go before the list is read again
    refresh(app, saves);
}

void xbox_content_page::choose_update(imgui_emusyne_app &app, xbox_saves_page &saves, u32 title_id, const std::string &choice) {
    const std::string root = game_content_root(app);
    std::string folder;
    for (const gc::library_item &item : library)
        if (item.meta.title_id == title_id) {
            folder = item.game_folder;
            break;
        }
    if (folder.empty()) return;
    game_content::choices chosen = game_content::read_choices(root, folder);
    chosen.update_chosen = true;
    chosen.update = choice;
    std::string error;
    if (!game_content::write_choices(root, folder, chosen, error)) {
        say(error + ".", true);
        return;
    }
    say(hex8(title_id) + ": " + (choice.empty() ? std::string("no update") : "update " + choice) + " chosen.", false);
    sync(app, saves, title_id);
}

void xbox_content_page::switch_content(imgui_emusyne_app &app, xbox_saves_page &saves, const gc::library_item &item, bool on) {
    const std::string root = game_content_root(app);
    game_content::choices chosen = game_content::read_choices(root, item.game_folder);
    if (on) chosen.off.erase(item.choice_name);
    else chosen.off.insert(item.choice_name);
    std::string error;
    if (!game_content::write_choices(root, item.game_folder, chosen, error)) {
        say(error + ".", true);
        return;
    }
    say("\"" + label_of(item.meta, item.update) + "\" " + (on ? "on." : "off."), false);
    sync(app, saves, item.meta.title_id);
}

void xbox_content_page::add_folder(imgui_emusyne_app &app, xbox_saves_page &saves, const std::string &folder) {
    gc::library_item kept;
    std::string error;
    std::vector<u8> meta_bytes;
    // The game's name from its saves on this disk, for a new game folder.
    xbox_content::content_meta meta;
    {
        std::FILE *f = std::fopen((native_path(folder) / "ContentMeta.xbx").string().c_str(), "rb");
        if (f) {
            u8 buf[4096];
            for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) meta_bytes.insert(meta_bytes.end(), buf, buf + n);
            std::fclose(f);
        }
    }
    std::string why;
    const std::string name = xbox_content::read_meta(meta_bytes, meta, why) ? title_name(saves, meta.title_id) : std::string();
    if (!gc::add_folder(game_content_root(app), folder, name, kept, error)) {
        say(native_path(folder).filename().string() + " was not taken: " + error + ".", true);
        return;
    }
    say("\"" + label_of(kept.meta, kept.update) + "\" is in " + within(game_content_root(app), kept.game_folder) + ".", false);
    sync(app, saves, kept.meta.title_id);
}

void xbox_content_page::keep(imgui_emusyne_app &app, xbox_saves_page &saves, const xbox_content::installed_content &content) {
    std::shared_ptr<void> owner;
    disc_reader reader;
    std::unique_ptr<xbox_save_files::opened_disk> disk = saves.open(app, false, owner, reader);
    std::string error;
    gc::library_item kept;
    if (!disk) {
        say("The disk cannot be read now.", true);
        return;
    }
    if (!gc::keep_from_disk(disk->e, content, game_content_root(app), title_name(saves, content.meta.title_id), kept, error))
        say(content.folder + " was not kept: " + error + ".", true);
    else
        say("\"" + label_of(kept.meta, kept.update) + "\" is in " + within(game_content_root(app), kept.game_folder) +
                ": copy that folder to take it to another computer.",
            false);
    disk.reset();
    refresh(app, saves);
}

void xbox_content_page::take_off(imgui_emusyne_app &app, xbox_saves_page &saves, const xbox_content::installed_content &content) {
    if (xbox_on(app)) {
        say("The Xbox is on: power it off to change its disk.", true);
        return;
    }
    std::shared_ptr<void> owner;
    disc_reader reader;
    std::unique_ptr<xbox_save_files::opened_disk> disk = saves.open(app, true, owner, reader);
    std::string error;
    if (!disk || !xbox_content::remove(disk->e, content.folder, error)) {
        say("The disk was not changed" + (error.empty() ? std::string(".") : ": " + error + "."), true);
    } else {
        say("\"" + label_of(content.meta, content.update) + "\" is off the disk.", false);
        static_cast<void>(saves.finish(*disk, reader));
    }
    disk.reset();
    refresh(app, saves);
}

void xbox_content_page::forget(imgui_emusyne_app &app, xbox_saves_page &saves, const gc::library_item &item) {
    std::string error;
    if (!gc::remove_from_library(item, error)) {
        say(error + ".", true);
        refresh(app, saves);
        return;
    }
    say("\"" + label_of(item.meta, item.update) + "\" is out of the library.", false);
    sync(app, saves, item.meta.title_id);
}

void xbox_content_page::sync_at_start(imgui_emusyne_app &app, xbox_saves_page &saves) {
    std::vector<gc::library_item> items;
    std::vector<std::string> passed_over;
    if (!gc::list_library(game_content_root(app), items, passed_over) || items.empty()) return;
    message.clear();
    sync(app, saves, 0);
    if (!message.empty()) {
        std::fprintf(stderr, "[game content] %s\n", message.c_str());
        if (!failed) message = "As the Xbox started:" + message;
    }
}

void imgui_emusyne_app::render_xbox_content_tab() {
    xbox_content_page &page = xbox_content;
    xbox_saves_page &saves = xbox_saves;
    if (!xbox_content_listed) {
        page.refresh(*this, saves);
        xbox_content_listed = true;
    }
    const ImVec4 warning(1.0f, 0.75f, 0.3f, 1.0f), dim(0.6f, 0.6f, 0.6f, 1.0f);
    const std::string root = game_content_root(*this);
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("Library: %s", root.c_str());
    ImGui::SameLine();
    const bool pick_library = ImGui::SmallButton("Choose a folder...");
    ImGui::SameLine();
    if (ImGui::SmallButton("Refresh")) page.refresh(*this, saves);
    if (page.listed && !page.key_known)
        ImGui::TextColored(warning, "This console's key is not known (no EEPROM beside its disk): content cannot be signed "
                                    "for it, so nothing is put on the disk.");
    if (!page.blocked.empty()) ImGui::TextColored(warning, "%s", page.blocked.c_str());
    if (!page.message.empty()) {
        if (page.failed) ImGui::TextColored(warning, "%s", page.message.c_str());
        else ImGui::TextUnformatted(page.message.c_str());
    }
    ImGui::PopTextWrapPos();

    std::map<u32, std::string> titles;
    for (const gc::library_item &item : page.library) titles.emplace(item.meta.title_id, "");
    for (const xbox_content::installed_content &c : page.installed) titles.emplace(c.meta.title_id, "");
    for (auto &[title, label] : titles) {
        const std::string name = title_name(saves, title);
        label = (name.empty() ? std::string("Title") : name) + " (" + hex8(title) + ")";
    }
    std::optional<std::pair<u32, std::string>> update_choice;
    std::optional<std::pair<std::string, bool>> content_switch;
    std::string forget_folder;
    std::optional<xbox_content::installed_content> keep_it, off_disk;
    if (titles.empty()) ImGui::TextDisabled("No game content in the library or on the disk yet.");
    for (const auto &[title, label] : titles) {
        ImGui::PushID(static_cast<int>(title));
        if (!ImGui::CollapsingHeader(label.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
            ImGui::PopID();
            continue;
        }
        ImGui::Indent();
        std::string folder;
        for (const gc::library_item &item : page.library)
            if (item.meta.title_id == title && folder.empty()) folder = item.game_folder;
        if (!folder.empty()) ImGui::TextDisabled("Folder: %s", within(root, folder).c_str());
        const gc::wanted want = gc::wanted_for(root, page.library, title);
        const auto drive_state = [&](const gc::library_item &item, bool wanted) {
            if (!page.listed) return;
            const xbox_content::installed_content *there = nullptr;
            for (const xbox_content::installed_content &c : page.installed)
                if (gc::is_item(c, item)) there = &c;
            const char *text = there && wanted   ? (there->signed_here ? "on the disk" : "on the disk, signed for another console: "
                                                                                          "signed again when the Xbox starts")
                               : there           ? "comes off the disk when the Xbox starts"
                               : wanted          ? "goes on the disk when the Xbox starts"
                                                 : nullptr;
            if (!text) return;
            ImGui::SameLine();
            ImGui::TextDisabled("%s", text);
        };
        bool any_update = false, any_content = false;
        for (const gc::library_item &item : page.library)
            if (item.meta.title_id == title) (item.update ? any_update : any_content) = true;
        if (any_update) {
            ImGui::TextUnformatted("Update");
            if (ImGui::RadioButton("None", want.update_none) && !want.update_none) update_choice.emplace(title, "");
            for (const gc::library_item &item : page.library) {
                if (item.meta.title_id != title || !item.update) continue;
                const bool chosen = want.update == &item;
                ImGui::PushID(item.folder.c_str());
                const std::string text = label_of(item.meta, true) + "  (" + item.choice_name + ", " + size_text(item.bytes) + ")";
                if (ImGui::RadioButton(text.c_str(), chosen) && !chosen) update_choice.emplace(title, item.choice_name);
                drive_state(item, chosen);
                ImGui::SameLine();
                if (ImGui::SmallButton("Delete from library")) forget_folder = item.folder;
                ImGui::PopID();
            }
        }
        if (any_content) {
            ImGui::TextUnformatted("Downloadable content");
            for (const gc::library_item &item : page.library) {
                if (item.meta.title_id != title || item.update) continue;
                bool on = std::find(want.content.begin(), want.content.end(), &item) != want.content.end();
                ImGui::PushID(item.folder.c_str());
                const std::string text = label_of(item.meta, false) + "  (" + item.choice_name + ", " + size_text(item.bytes) + ")";
                if (ImGui::Checkbox(text.c_str(), &on)) content_switch.emplace(item.folder, on);
                drive_state(item, on);
                ImGui::SameLine();
                if (ImGui::SmallButton("Delete from library")) forget_folder = item.folder;
                ImGui::PopID();
            }
        }
        for (const xbox_content::installed_content &c : page.installed) {
            if (c.meta.title_id != title) continue;
            bool held = false;
            for (const gc::library_item &item : page.library) held |= gc::is_item(c, item);
            if (held) continue;
            ImGui::PushID(c.folder.c_str());
            ImGui::TextColored(dim, "On the disk, not in the library: %s (%s)%s", label_of(c.meta, c.update).c_str(), c.folder.c_str(),
                               page.key_known && !c.signed_here ? ", signed for another console" : "");
            ImGui::SameLine();
            if (ImGui::SmallButton("Keep in library")) keep_it = c;
            ImGui::SameLine();
            if (ImGui::SmallButton("Take off the disk")) off_disk = c;
            ImGui::PopID();
        }
        ImGui::Unindent();
        ImGui::PopID();
    }
    for (const std::string &s : page.skipped) ImGui::TextColored(warning, "On the disk, not handled: %s", s.c_str());
    for (const std::string &s : page.library_skipped) ImGui::TextColored(dim, "In the library, not handled: %s", s.c_str());
    const bool add_wanted = ImGui::Button("Add a content or update folder...");
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextDisabled("A content folder is named for its offer ID (16 hex digits), an update folder as the game looks for "
                        "it ($u, u...); each holds ContentMeta.xbx. Each game's folder holds them and its choices (%s): copy "
                        "the folder to another computer's library to take them along. Content is signed for each console "
                        "as it goes on its disk.",
                        game_content::choices_file);
    ImGui::PopTextWrapPos();

    if (pick_library) {
        const std::string chosen = folder_dialog("Choose the game content library folder", root + "/");
        if (!chosen.empty()) {
            settings.set_setting_string("game_content_dir", chosen);
            page.say("The library is " + chosen + ".", false);
            page.refresh(*this, saves);
        }
    }
    if (add_wanted) {
        const std::string chosen = folder_dialog("Add a content or update folder (it holds ContentMeta.xbx)", root + "/");
        if (!chosen.empty()) page.add_folder(*this, saves, chosen);
    }
    // One change a frame, after the tab is drawn (each re-reads the library).
    const auto item_at = [&](const std::string &folder) -> std::optional<gc::library_item> {
        for (const gc::library_item &item : page.library)
            if (item.folder == folder) return item;
        return std::nullopt;
    };
    if (update_choice) {
        page.choose_update(*this, saves, update_choice->first, update_choice->second);
    } else if (content_switch) {
        if (const std::optional<gc::library_item> item = item_at(content_switch->first))
            page.switch_content(*this, saves, *item, content_switch->second);
    } else if (!forget_folder.empty()) {
        if (const std::optional<gc::library_item> item = item_at(forget_folder)) page.forget(*this, saves, *item);
    } else if (keep_it) {
        page.keep(*this, saves, *keep_it);
    } else if (off_disk) {
        page.take_off(*this, saves, *off_disk);
    }
}
