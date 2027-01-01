// An Xbox 360 arcade game or demo started from its file: the system starts such a game from the hard drive, so it is put there
// first, once, in the drive page's thread (xbox360_drive_page), and the start waits for it. With how far it is, and a way out.
#include "application.h"
#include "helpers/hardware_session.h"
#include "xbox360_game_content.h"

namespace gc = xbox360_game_content;
using xbox360_content::install_result;

namespace {
constexpr u64 notice_after_ms = 250; // (one that is on the drive already is told in less: nothing is shown for it)
}

// True: the start waits (poll_x360_title_install goes on with it).
bool imgui_emusyne_app::x360_title_install_holds_launch() {
    if (x360_title_placed) {
        x360_title_placed = false;
        return false;
    }
    if (benchmark_mode || replaying.load(std::memory_order_relaxed) || !fsys || !fsys->machine || !fsys->machine->devices) return false;
    std::string disc, drive = x360_disk_override;
    for (const resource_binding_instance &binding : fsys->machine->devices->resource_bindings()) {
        if (binding.slot_id == "disc") disc = binding.backing_path;
        else if (binding.slot_id == "hard_disk" && !binding.backing_path.empty()) drive = binding.backing_path;
    }
    gc::title_package title;
    // (No drive yet: the question which one comes first, and this again after it.)
    if (drive.empty()) drive = xbox360_drive_page::drive_in_use(*this);
    if (disc.empty() || drive.empty() || !gc::read_title_package(disc, title)) return false;
    u64 offset = 0, length = 0;
    if (!machine_container_disk_region(drive, offset, length)) offset = length = 0;
    std::string why;
    std::unique_ptr<gc::opened_drive> opened = open_x360_drive(*this, drive, true, offset, length, why);
    if (!opened) return false; // (the start says what is wrong with the drive)
    x360_title_for = fsys;
    x360_title_name = title.name.empty() ? std::string("This game") : title.name;
    x360_title_since_ms = SDL_GetTicks();
    x360_title_waits = true;
    x360_title_off = false;
    xbox360_drives.install_for_start(std::move(opened), drive, disc, x360_title_name, [this](install_result result, const std::string &error) {
        x360_title_waits = false;
        close_x360_title_notice();
        if (fsys != x360_title_for) return; // closed meanwhile
        // (Called off as the copy ended: the game stays on the drive, and is not started all the same.)
        if (!x360_title_off && (result == install_result::installed || result == install_result::there_already)) {
            x360_title_placed = true;
            do_play();
            return;
        }
        if (result == install_result::failed)
            show_app_notice("This game could not be put on the hard drive",
                            x360_title_name + " is started from the Xbox 360's hard drive, and it could not be copied there: " + error + ".");
        if (console.active) console.leave_game(*this);
    });
    return true;
}

void imgui_emusyne_app::close_x360_title_notice() {
    if (!x360_title_notice) return;
    x360_title_notice = false;
    std::erase_if(app_notices, [&](const app_notice &n) { return n.title == x360_title_notice_title; });
}

void imgui_emusyne_app::poll_x360_title_install() {
    if (!x360_title_waits) return;
    xbox360_drives.collect(*this);
    if (!x360_title_waits) return;
    if (fsys != x360_title_for) xbox360_drives.cancel.store(true);
    if (SDL_GetTicks() - x360_title_since_ms < notice_after_ms || xbox360_drives.cancel.load()) return;
    std::string what, detail;
    float part = -1;
    xbox360_drives.progress(what, detail, part);
    char percent[16];
    std::snprintf(percent, sizeof percent, "%d%%", part > 0 ? static_cast<int>(part * 100.0f) : 0);
    const std::string text = "The Xbox 360 starts this game from its hard drive, so it goes there first. Only this once.\n\n" +
                             std::string(percent) + "  ·  " + detail;
    if (!x360_title_notice) {
        x360_title_notice = true;
        x360_title_notice_title = what;
        show_app_notice(what, text, {"Cancel"}, [this](int) {
            x360_title_notice = false;
            x360_title_off = true;
            xbox360_drives.cancel.store(true);
        });
        return;
    }
    for (app_notice &n : app_notices)
        if (n.title == x360_title_notice_title) n.text = text;
}
