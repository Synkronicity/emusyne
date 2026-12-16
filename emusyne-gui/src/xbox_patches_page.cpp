// The Xbox game patches pages: the full GUI's "Patches for this game" window and the helpers the console
// interface's Patches page shares. They list the patches kept for the game in the drive (xbox_patches.h), turn
// each on or off, mark it as making the game widescreen, add and remove them, and say how each one applies.
#include "emusyne_build_config.h"
#include "application.h"

#if EMUSYNE_HAS_CORE(xbox)
#include <filesystem>

#include "imgui.h"
#include "system/xbox/xbox_bus.h"
#include "tinyfiledialogs.h"
#include "ui_script.h"
#include "xbox_patches.h"

imgui_emusyne_app::xbox_patch_view imgui_emusyne_app::xbox_patch_view_now() {
    xbox_patch_view view;
    if (!fsys || !fsys->sys || fsys->sys->kind != jsm::systems::XBOX) {
        view.why = "Start an Xbox game to give it patches.";
        return view;
    }
    auto &xbox = *static_cast<XBOX::core *>(fsys->sys);
    for (const auto &status : xbox.patch_statuses(view.title, view.sha1)) view.statuses.push_back({status.name, status.result, status.ok});
    if (!view.title) {
        view.why = "Put a game disc in the drive to give it patches.";
        return view;
    }
    view.title_name = xbox.disc_title_name;
    view.entries = xbox_patches::store(settings.saves_dir_in_use()).list(view.title, view.sha1);
    view.ok = true;
    return view;
}

bool imgui_emusyne_app::xbox_patch_change(xbox_patch_change_kind kind, const std::string &file, bool value, std::string &message) {
    const xbox_patch_view view = xbox_patch_view_now();
    if (!view.ok) {
        message = view.why;
        return false;
    }
    const xbox_patches::store store(settings.saves_dir_in_use());
    bool ok = true;
    switch (kind) {
    case xbox_patch_change_kind::add: {
        std::string picked;
        if (!ui_script_answer(picked)) {
            const char *patterns[] = {"*.ips", "*.bps"};
            const char *answer = tinyfd_openFileDialog("Add a patch to this game's default.xbe", "", 2, patterns, "IPS and BPS patches", 0);
            picked = answer ? answer : "";
        }
        if (picked.empty()) return false;
        ok = store.add(view.title, view.sha1, std::filesystem::path(std::u8string(picked.begin(), picked.end())), message);
        if (ok) message = "Added. " + std::string(xbox_patches::restart_notice);
        break;
    }
    case xbox_patch_change_kind::on: ok = store.set_on(view.title, view.sha1, file, value); break;
    case xbox_patch_change_kind::widescreen: ok = store.set_widescreen(view.title, view.sha1, file, value); break;
    case xbox_patch_change_kind::remove:
        ok = store.remove(view.title, view.sha1, file, message);
        if (ok) message = "Removed. " + std::string(xbox_patches::restart_notice);
        break;
    }
    if (!ok && message.empty()) message = "The patch list cannot be written.";
    static_cast<XBOX::core *>(fsys->sys)->replan_user_patches();
    return ok;
}

// What a patch does, as its page says it: off, how it applies, or why it is left out.
std::string imgui_emusyne_app::xbox_patch_status_text(const xbox_patch_view &view, const xbox_patches::entry &entry) {
    if (!entry.on) return "Off";
    for (const auto &status : view.statuses)
        if (status.name == entry.file) return (status.ok ? "Applies: " : "Left out: ") + status.result;
    return "On";
}

void imgui_emusyne_app::render_xbox_patches_window() {
    if (!show_xbox_patches) return;
    ImGui::SetNextWindowSize(ImVec2(720, 420), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Patches for this game", &show_xbox_patches)) {
        ImGui::End();
        return;
    }
    const xbox_patch_view view = xbox_patch_view_now();
    if (!view.ok) {
        ImGui::TextWrapped("%s", view.why.c_str());
        ImGui::End();
        return;
    }
    ImGui::Text("%s (title %08X)", view.title_name.c_str(), view.title);
    ImGui::TextDisabled("default.xbe SHA-1 %s", view.sha1.c_str());
    ImGui::Separator();
    std::string change_message;
    if (view.entries.empty()) ImGui::TextDisabled("No patches for this game yet.");
    if (!view.entries.empty() && ImGui::BeginTable("patches", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingFixedFit)) {
        ImGui::TableSetupColumn("On", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("Patch", ImGuiTableColumnFlags_WidthStretch);
        ImGui::TableSetupColumn("16:9", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed);
        ImGui::TableHeadersRow();
        for (const xbox_patches::entry &entry : view.entries) {
            ImGui::PushID(entry.file.c_str());
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            bool on = entry.on;
            if (ImGui::Checkbox("##on", &on)) xbox_patch_change(xbox_patch_change_kind::on, entry.file, on, change_message);
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(entry.file.c_str());
            const std::string status = xbox_patch_status_text(view, entry);
            ImGui::PushStyleColor(ImGuiCol_Text, status.rfind("Left out", 0) == 0 ? ImVec4(1.0f, 0.55f, 0.45f, 1.0f)
                                                                                    : ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("%s", status.c_str());
            ImGui::PopStyleColor();
            ImGui::TableNextColumn();
            bool wide = entry.widescreen;
            if (ImGui::Checkbox("##wide", &wide)) xbox_patch_change(xbox_patch_change_kind::widescreen, entry.file, wide, change_message);
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Makes the game widescreen: the patch makes the game draw 16:9, so the picture is\n"
                                  "16:9 while it is on, whatever the console's video setting. Guessed from the name.");
            ImGui::TableNextColumn();
            if (ImGui::SmallButton("Remove")) xbox_patch_change(xbox_patch_change_kind::remove, entry.file, false, change_message);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (ImGui::Button("Add a patch...")) xbox_patch_change(xbox_patch_change_kind::add, {}, true, change_message);
    if (!change_message.empty()) xbox_patch_message = change_message;
    if (!xbox_patch_message.empty()) ImGui::TextWrapped("%s", xbox_patch_message.c_str());
    ImGui::Separator();
    ImGui::TextWrapped("%s", xbox_patches::release_notice);
    ImGui::TextWrapped("%s", xbox_patches::network_notice);
    ImGui::TextWrapped("%s", xbox_patches::restart_notice);
    ImGui::End();
}
#else
// Without the Xbox core there are no patches to change (the console interface's Patches page never shows).
bool imgui_emusyne_app::xbox_patch_change(xbox_patch_change_kind, const std::string &, bool, std::string &message) {
    message.clear();
    return false;
}
#endif
