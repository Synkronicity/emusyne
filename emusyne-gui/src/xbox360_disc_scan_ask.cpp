// A 360 game's first launch: "Would you like to scan the disc for shaders?" The renderer can read a game's disc through
// for the shader programs on it and compile them before the game starts (xenos_host_renderer::scan_disc): many extra
// minutes, once, for fewer pauses in play while a shader is compiled. Asked once a game, when the other shader bars are
// through (preparing_shaders), in the bar's place; the answer is kept by the game's title ID, and the Updates and DLC
// page changes it.
#include <algorithm>
#include <cstdio>
#include <string>

#include "application.h"
#include "gamepad_input.h"
#include "helpers/hardware_session.h"
#include "xbox360_game_content.h"
#if EMUSYNE_HAS_CORE(xbox360) && defined(JSM_VULKAN)
#include "render/xenos_host_renderer_vk.h"
#endif

namespace gc = xbox360_game_content;

namespace {
constexpr char yes_key[] = "xbox360_disc_scan_yes"; // the titles whose disc is scanned, "534307E7,…"
constexpr char no_key[] = "xbox360_disc_scan_no";   // and those whose player said no
constexpr u64 settle_ms = 400;                      // the press that ended the bar before the question answers nothing

std::string title_text(u32 title) {
    char text[9];
    std::snprintf(text, sizeof text, "%08X", title);
    return text;
}

// `titles` ("534307E7,…") with `title` in it or out of it.
std::string with(const std::string &titles, const std::string &title, bool in) {
    std::string out;
    for (size_t at = 0; at < titles.size();) {
        const size_t end = std::min(titles.find(',', at), titles.size());
        if (const std::string one = titles.substr(at, end - at); !one.empty() && one != title) out += (out.empty() ? "" : ",") + one;
        at = end + 1;
    }
    if (in) out += (out.empty() ? "" : ",") + title;
    return out;
}
} // namespace

imgui_emusyne_app::x360_disc_scan_answers imgui_emusyne_app::x360_disc_scan_answer(u32 title) {
    const std::string text = title_text(title);
    if (settings.get_setting_string(yes_key, "").find(text) != std::string::npos) return x360_disc_scan_answers::yes;
    if (settings.get_setting_string(no_key, "").find(text) != std::string::npos) return x360_disc_scan_answers::no;
    return x360_disc_scan_answers::unasked;
}

void imgui_emusyne_app::set_x360_disc_scan_answer(u32 title, bool yes) {
    const std::string text = title_text(title);
    settings.set_setting_string(yes_key, with(settings.get_setting_string(yes_key, ""), text, yes));
    settings.set_setting_string(no_key, with(settings.get_setting_string(no_key, ""), text, !yes));
}

// The starting game's title, to keep its answer by: as its renderer is made.
void imgui_emusyne_app::note_x360_disc_scan_title() {
    x360_disc_scan_title = 0;
    x360_disc_scan_asking = x360_disc_scanning = false;
    if (!fsys || !fsys->machine || !fsys->machine->devices) return;
    std::string disc, error;
    for (const resource_binding_instance &binding : fsys->machine->devices->resource_bindings())
        if (binding.slot_id == "disc") disc = binding.backing_path;
    xbox360_content::execution title;
    if (!disc.empty() && gc::disc_title(disc, title, error)) x360_disc_scan_title = title.title_id;
}

// preparing_shaders', once the other bars are through: whether the machine's start still waits, for the question's answer
// or for the read that a yes has just begun (the bar shows that from the next frame).
bool imgui_emusyne_app::x360_disc_scan_holds_start() {
#if EMUSYNE_HAS_CORE(xbox360) && defined(JSM_VULKAN)
    if (!x360_host_renderer || !x360_host_renderer->disc_scan_waits()) {
        x360_disc_scan_asking = false;
        return false;
    }
    const auto decide = [&](bool scan) {
        x360_disc_scan_asking = false;
        if (scan) {
            x360_disc_scanning = true;
            shaders_from_ns = SDL_GetTicksNS(); // the bar's seconds are the scan's
            x360_host_renderer->scan_disc();
        } else
            x360_host_renderer->leave_disc();
        return scan;
    };
    // A benchmark and a replay ask nothing; a disc whose title cannot be read has nothing to keep an answer by.
    if (benchmark_mode || replaying.load(std::memory_order_relaxed) || !x360_disc_scan_title) return decide(false);
    switch (x360_disc_scan_answer(x360_disc_scan_title)) {
    case x360_disc_scan_answers::yes: return decide(true);
    case x360_disc_scan_answers::no: return decide(false);
    case x360_disc_scan_answers::unasked: break;
    }
    if (!x360_disc_scan_asking) x360_disc_scan_asking = true, x360_disc_scan_asked_ms = SDL_GetTicks();
    int answer = -1;
    const ImGuiViewport *vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowBgAlpha(0.95f);
    if (ImGui::Begin("##discscan", nullptr,
                     ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                     ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoNav)) {
        ImGui::TextUnformatted("Would you like to scan the disc for shaders?");
        ImGui::TextDisabled("This will take many extra minutes, but may reduce shader stutter.");
        ImGui::TextDisabled("Updates and DLC in the games list changes this later.");
        if (ImGui::Button("Yes, scan the disc")) answer = 1;
        ImGui::SameLine();
        if (ImGui::Button("No")) answer = 0;
        // A and B on any controller too: in a Steam Deck's Game Mode there is no pointer.
        ImGui::SameLine();
        ImGui::TextDisabled("A: Yes   B: No");
    }
    ImGui::End();
    if (SDL_GetTicks() - x360_disc_scan_asked_ms >= settle_ms) {
        for (int p = 0; p < gp::count(); ++p) {
            if (gp::button_pressed_idx(p, SDL_GAMEPAD_BUTTON_SOUTH)) answer = 1;
            if (gp::button_pressed_idx(p, SDL_GAMEPAD_BUTTON_EAST)) answer = 0;
        }
        if (ImGui::IsKeyPressed(ImGuiKey_Y, false) || ImGui::IsKeyPressed(ImGuiKey_Enter, false)) answer = 1;
        if (ImGui::IsKeyPressed(ImGuiKey_N, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) answer = 0;
    }
    if (answer < 0) return true;
    set_x360_disc_scan_answer(x360_disc_scan_title, answer == 1);
    return decide(answer == 1);
#else
    return false;
#endif
}
