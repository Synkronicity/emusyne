// The first Steel Battalion game shown: a real controller can play it, and the wiki's guide (the full GUI's window,
// windowed or full screen, or the console interface's panel).
#include "emusyne_build_config.h"
#include "application.h"
#include "microphone_notice.h"
#include "steel_battalion_panel.h"

#include <array>
#include <atomic>
#include <string>

#include "imgui.h"

namespace {
// Kept once the notice has shown (steel_battalion_guide_offered was kept as it was raised, also where nothing drew it).
constexpr const char *shown_key = "steel_battalion_guide_shown";
#if EMUSYNE_HAS_CORE(xbox)
// Steel Battalion and Steel Battalion: Line of Contact (xbox_titles.cpp).
constexpr std::array<u32, 2> steel_battalion_titles{0x43430002, 0x43430009};
#endif
}

bool imgui_emusyne_app::steel_battalion_notice_panel_open() const {
    return steel_battalion_notice.open && console.active;
}

void imgui_emusyne_app::update_steel_battalion_notice() {
    steel_battalion_notice_state &n = steel_battalion_notice;
#if EMUSYNE_HAS_CORE(xbox)
    const bool xbox = fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX;
    const void *machine = xbox ? fsys->sys : nullptr;
    const u32 title = xbox ? running_xbox_title(*fsys) : 0;
    if (machine != n.for_machine || title != n.for_title) {
        n = {};
        n.for_machine = machine;
        n.for_title = title;
        n.checked = xbox && settings.get_setting_bool(shown_key, false);
    }
    if (n.checked || !xbox) return;
    if (!fsys->machine || !fsys->machine->devices) return;
    // Once the game runs, with nothing else asking.
    if (benchmark_mode || replaying.load(std::memory_order_relaxed) || fsys->is_loading() ||
        fsys->run_state != FSS_play || fsys->machine->devices->power_state() != SPS_on || show_bios_warning ||
        show_load_error || start_question_open() || console.in_menu() || microphone_notice.open)
        return;
    n.checked = true;
    bool known = false;
    for (const u32 id : steel_battalion_titles) known = known || id == title;
    // Another region's disc: its name.
    n.open = known || fsys->display_name().find("Steel Battalion") != std::string::npos;
#else
    n = {};
#endif
}

void imgui_emusyne_app::answer_steel_battalion_notice(steel_battalion_answer answer) {
    switch (answer) {
    case steel_battalion_answer::guide:
        open_real_steel_battalion_guide();
        // The full GUI's window closes; the console's panel stays to say where the guide went.
        if (!console.active) steel_battalion_notice.open = false;
        break;
    case steel_battalion_answer::not_now: steel_battalion_notice.open = false; break;
    }
}

void imgui_emusyne_app::render_steel_battalion_notice() {
    update_steel_battalion_notice();
    if (steel_battalion_notice.open && !settings.get_setting_bool(shown_key, false))
        settings.set_setting_bool(shown_key, true); // shown this frame: a window or the console's panel
    console.render_steel_battalion_notice(*this); // the console interface's panel, or its pause given back
    if (console.active || !steel_battalion_notice.open) return;
    const ImGuiViewport *viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos({viewport->Pos.x + viewport->Size.x * 0.5f, viewport->Pos.y + viewport->Size.y * 0.4f},
                            ImGuiCond_Appearing, {0.5f, 0.5f});
    bool keep = true;
    if (ImGui::Begin("A real Steel Battalion controller##steel_battalion_notice", &keep,
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
        ImGui::TextUnformatted("Emusyne can use a real Steel Battalion controller, plugged in through an Xbox-to-USB adapter.");
        if (ImGui::Button("How to plug in a real controller")) answer_steel_battalion_notice(steel_battalion_answer::guide);
        ImGui::SameLine();
        if (ImGui::Button("Not now")) keep = false;
    }
    ImGui::End();
    if (!keep) answer_steel_battalion_notice(steel_battalion_answer::not_now);
}
