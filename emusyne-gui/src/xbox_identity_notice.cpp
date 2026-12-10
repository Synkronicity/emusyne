// An Xbox console's identity (its serial number, MAC address, HDD key and online key): Settings > Options > Xbox's
// view of it, the Save Manager asked to give a console its own, and the notice when Insignia is chosen for a console
// that has the identity every Emusyne Xbox once shared, once each start of the machine (the full GUI's window, or the
// console interface's toast).
#include "emusyne_build_config.h"
#include "application.h"

#include <cstdio>
#include <string>

#include "imgui.h"
#include "component/net/link.h"
#include "xbox_save_files.h"

void imgui_emusyne_app::offer_xbox_identity(const std::string &disk) {
    xbox_save_manager.open_disk_file(*this, disk);
    xbox_save_manager.identity_wanted = true;
    show_xbox_save_manager = true;
    xbox_identity_view.read_at = -1;
}

void imgui_emusyne_app::render_xbox_identity_settings(const std::string &disk) {
    auto &view = xbox_identity_view;
    const f64 now = ImGui::GetTime();
    if (view.disk != disk || view.read_at < 0 || now - view.read_at > 2.0) {
        view.disk = disk;
        view.read_at = now;
        xbox_save_files::console_eeprom eeprom;
        std::string error;
        view.known = xbox_save_files::read_eeprom(disk + ".nvram", eeprom, error);
        view.shared = view.known && xbox_save_files::identity_shared(eeprom.bytes);
        view.serial = view.known ? xbox_save_files::serial_of(eeprom.bytes) : std::string();
    }
    if (!view.known) return;
    if (!view.shared) {
        ImGui::TextDisabled("Its console's serial number: %s", view.serial.c_str());
        return;
    }
    ImGui::PushTextWrapPos(0.0f);
    ImGui::TextColored(ImVec4(1.0f, 0.75f, 0.3f, 1.0f), "%s", xbox_identity_shared_text);
    ImGui::PopTextWrapPos();
    if (ImGui::Button(xbox_identity_action)) offer_xbox_identity(disk);
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("In the Xbox HDD Save Manager, which signs this hard disk's saves again for the new key.");
}

void imgui_emusyne_app::update_insignia_notice() {
    insignia_notice_state &n = insignia_notice;
#if EMUSYNE_HAS_CORE(xbox)
    const bool xbox = fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX;
    const void *machine = xbox ? fsys->sys : nullptr;
    if (machine != n.for_machine) {
        n = {};
        n.for_machine = machine;
    }
    if (n.checked || !xbox || !fsys->machine || !fsys->machine->devices) return;
    // The core points the console's DNS at Insignia's server while Insignia is chosen.
    const NET::link *link = fsys->sys->network_link();
    if (!link || !link->dns_server.load(std::memory_order_relaxed) || fsys->machine_disk_path.empty()) return;
    // Once the game runs, with nothing else asking.
    if (benchmark_mode || replaying.load(std::memory_order_relaxed) || fsys->is_loading() ||
        fsys->run_state != FSS_play || fsys->machine->devices->power_state() != SPS_on || show_bios_warning ||
        show_load_error || start_question_open() || console.in_menu() || microphone_notice.open ||
        steel_battalion_notice.open)
        return;
    n.checked = true;
    if (!xbox_save_files::identity_shared_of_disk(fsys->machine_disk_path)) return;
    n.disk = fsys->machine_disk_path;
    std::fprintf(stderr, "[xbox] Insignia: this console has the shared serial number and HDD key (%s.nvram)\n",
                 n.disk.c_str());
    if (console.active)
        console.notify("Insignia needs this Xbox to have its own serial number and HDD key: give it one in the Full "
                       "GUI's Xbox HDD Save Manager (File menu), with the game closed.");
    else
        n.open = true;
#else
    n = {};
#endif
}

void imgui_emusyne_app::render_insignia_notice() {
    update_insignia_notice();
    if (console.active || !insignia_notice.open) return;
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos({viewport->Pos.x + viewport->Size.x * 0.5f, viewport->Pos.y + viewport->Size.y * 0.4f},
                            ImGuiCond_Appearing, {0.5f, 0.5f});
    bool keep = true;
    if (ImGui::Begin("Insignia##insignia_notice", &keep, ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
        ImGui::TextUnformatted("Insignia will not let this Xbox online: it has the serial number and HDD key that "
                               "every new Emusyne Xbox had until now.");
        ImGui::TextUnformatted("Give it its own in the Xbox HDD Save Manager (File menu), which signs its saves again "
                               "for the new key. Close this game first (System > Close): the hard disk is changed only "
                               "while no machine plays on it.");
        ImGui::PopTextWrapPos();
        ImGui::Spacing();
        if (ImGui::Button("Open the Save Manager")) {
            offer_xbox_identity(insignia_notice.disk);
            keep = false;
        }
        ImGui::SameLine();
        if (ImGui::Button("Not now")) keep = false;
    }
    ImGui::End();
    if (!keep) insignia_notice.open = false;
}
