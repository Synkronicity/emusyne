// A game played with a microphone (XBOX::title_quirks::microphone) started with Settings' microphone off or no
// microphone in a controller's expansion slot: a notice of what is missing, with a way to fix each and the wiki's guide.
#include "emusyne_build_config.h"
#include "application.h"
#include "microphone_notice.h"

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

#include <SDL3/SDL_misc.h>
#include "imgui.h"
#include "helpers/hardware_catalog.h"
#include "helpers/hardware_session.h"
#if EMUSYNE_HAS_CORE(xbox)
#include "system/xbox/xbox_bus.h"
#include "system/xbox/xbox_titles.h"
#endif

namespace {
constexpr const char *microphone_guide = "https://github.com/raddad772/emusyne/wiki/Microphone";
constexpr std::string_view karaoke_type = "xbox.karaoke_microphone", communicator_type = "xbox.communicator";

const device_instance *child_at(const emulation_session &session, device_instance_id parent, std::string_view port) {
    for (const device_relationship &relationship : session.relationships())
        if (relationship.relation != DR_contained && relationship.parent_id == parent && relationship.port_id == port)
            return session.find_device(relationship.child_id);
    return nullptr;
}
}

bool microphone_device_type(std::string_view device_type_id) {
    return device_type_id == karaoke_type || device_type_id == communicator_type;
}

// The running disc's title: the layout's key (xbox.title:<id>, read from the image before the machine reads the
// disc), else the machine's.
u32 running_xbox_title(const full_system &fsys) {
#if EMUSYNE_HAS_CORE(xbox)
    if (!fsys.sys || fsys.sys->kind != jsm::systems::XBOX) return 0;
    constexpr std::string_view prefix = "xbox.title:";
    if (fsys.port_layout_key.starts_with(prefix))
        return static_cast<u32>(std::strtoul(fsys.port_layout_key.c_str() + prefix.size(), nullptr, 16));
    return static_cast<const XBOX::core *>(fsys.sys)->disc_title;
#else
    (void)fsys;
    return 0;
#endif
}

const char *title_microphone_type(const full_system &fsys) {
#if EMUSYNE_HAS_CORE(xbox)
    const u32 title = running_xbox_title(fsys);
    switch (title ? XBOX::quirks_of(title).microphone : XBOX::microphone_need::none) {
    case XBOX::microphone_need::karaoke: return karaoke_type.data();
    case XBOX::microphone_need::communicator: return communicator_type.data();
    case XBOX::microphone_need::none: break;
    }
#else
    (void)fsys;
#endif
    return nullptr;
}

microphone_slots scan_microphone_slots(const emulation_session &session, device_instance_id root_id,
                                       std::string_view wanted) {
    microphone_slots scan;
    const device_instance *root = session.find_device(root_id);
    if (!root || !root->type) return scan;
    std::string free_b_port, free_b_path;
    device_instance_id free_b_parent{};
    int free_b_controller{}, number{};
    for (const device_port_description &port : root->type->ports) {
        ++number;
        const device_instance *controller = child_at(session, root_id, port.id.value);
        if (!controller || !controller->type) continue;
        for (const device_port_description &slot : controller->type->ports) {
            if (slot.contract_id.value != "xbox.expansion_slot") continue;
            const device_instance *occupant = child_at(session, controller->id, slot.id.value);
            if (occupant && occupant->type && microphone_device_type(occupant->type->id.value)) scan.microphone = true;
            if (occupant) continue;
            const bool slot_a = slot.id.value == "slot.1";
            if (!slot_a && wanted == communicator_type) continue;
            std::string &free_port = slot_a ? scan.free_port : free_b_port;
            if (!free_port.empty()) continue;
            free_port = std::string(slot.id.value);
            (slot_a ? scan.free_path : free_b_path) = std::string(port.id.value) + "/" + free_port;
            (slot_a ? scan.free_parent : free_b_parent) = controller->id;
            (slot_a ? scan.free_controller : free_b_controller) = number;
        }
    }
    if (scan.free_port.empty() && !free_b_port.empty()) {
        scan.free_port = std::move(free_b_port);
        scan.free_path = std::move(free_b_path);
        scan.free_parent = free_b_parent;
        scan.free_controller = free_b_controller;
    }
    return scan;
}

bool imgui_emusyne_app::microphone_panel_open() const { return microphone_notice.open && console.active; }

void imgui_emusyne_app::update_microphone_notice() {
    microphone_notice_state &n = microphone_notice;
#if EMUSYNE_HAS_CORE(xbox)
    const XBOX::core *xbox = fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX
                                 ? static_cast<const XBOX::core *>(fsys->sys) : nullptr;
    const u32 title = xbox ? running_xbox_title(*fsys) : 0;
    if (xbox != n.for_machine || title != n.for_title) {
        n = {};
        n.for_machine = xbox;
        n.for_title = title;
        n.device_type = xbox ? title_microphone_type(*fsys) : nullptr;
        if (n.device_type)
            n.device_label = std::string_view(n.device_type) == karaoke_type ? "a Karaoke Microphone" : "an Xbox Communicator";
        n.checked = !n.device_type;
    }
    // No Xbox (no machine, or another system's: the first state's pair matches it, unchecked).
    if (!xbox || (n.checked && !n.open)) return;
    if (!fsys->machine || !fsys->machine->devices) return;
    if (!n.open) {
        // Once the game runs, with nothing else asking.
        if (benchmark_mode || replaying.load(std::memory_order_relaxed) || fsys->is_loading() ||
            fsys->run_state != FSS_play || fsys->machine->devices->power_state() != SPS_on || show_bios_warning ||
            show_load_error || start_question_open() || console.in_menu() || steel_battalion_notice.open)
            return;
        n.checked = true;
        // The disc's name as its certificate gives it (disc_title_serial: odd while it is written).
        const u32 serial = xbox->disc_title_serial.load(std::memory_order_acquire);
        char name[sizeof xbox->disc_title_name];
        std::memcpy(name, xbox->disc_title_name, sizeof name);
        name[sizeof name - 1] = 0;
        std::atomic_thread_fence(std::memory_order_acquire);
        const bool whole = !(serial & 1) && xbox->disc_title_serial.load(std::memory_order_relaxed) == serial;
        n.game = whole && name[0] ? name : "This game";
    }
    const microphone_slots scan = scan_microphone_slots(*fsys->machine->devices, fsys->machine->root_device_id, n.device_type);
    n.mic_off = !settings.get_mic_enabled();
    n.unplugged = !scan.microphone;
    n.can_plug = n.unplugged && !scan.free_port.empty();
    n.open = n.mic_off || n.unplugged;
#else
    n = {};
#endif
}

void imgui_emusyne_app::answer_microphone_notice(microphone_answer answer) {
    microphone_notice_state &n = microphone_notice;
    switch (answer) {
    case microphone_answer::turn_on: settings.set_mic_enabled(true); break;
    case microphone_answer::plug_in:
        if (fsys && fsys->machine && fsys->machine->devices && n.device_type) {
            const microphone_slots scan = scan_microphone_slots(*fsys->machine->devices, fsys->machine->root_device_id, n.device_type);
            if (!scan.free_port.empty()) change_port_device(scan.free_parent, scan.free_port, n.device_type);
        }
        break;
    case microphone_answer::guide: SDL_OpenURL(microphone_guide); return;
    case microphone_answer::not_now: n.open = false; return;
    }
    update_microphone_notice(); // closes once nothing is missing
}

void imgui_emusyne_app::render_microphone_notice() {
    update_microphone_notice();
    console.render_microphone_notice(*this); // the console interface's panel, or its pause given back
    if (console.active || !microphone_notice.open) return;
    const microphone_notice_state &n = microphone_notice;
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos({viewport->Pos.x + viewport->Size.x * 0.5f, viewport->Pos.y + viewport->Size.y * 0.4f},
                            ImGuiCond_Appearing, {0.5f, 0.5f});
    bool keep = true;
    if (ImGui::Begin("Microphone##microphone_notice", &keep,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
        ImGui::Text("%s uses a microphone.", n.game.c_str());
        if (n.mic_off) ImGui::TextUnformatted("The microphone is off in Settings.");
        if (n.unplugged) ImGui::TextUnformatted("No microphone is plugged into a controller.");
        ImGui::Spacing();
        if (n.mic_off && ImGui::Button("Turn the microphone on")) answer_microphone_notice(microphone_answer::turn_on);
        if (n.can_plug) {
            const std::string plug = std::string("Plug in ") + n.device_label;
            if (ImGui::Button(plug.c_str())) answer_microphone_notice(microphone_answer::plug_in);
        }
        if (ImGui::Button("How to set it up")) answer_microphone_notice(microphone_answer::guide);
        ImGui::SameLine();
        if (ImGui::Button("Not now")) keep = false;
    }
    ImGui::End();
    if (!keep) answer_microphone_notice(microphone_answer::not_now);
}
