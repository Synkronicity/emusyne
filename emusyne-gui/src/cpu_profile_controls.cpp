#include "application.h"
#include "el1_profile.h"
#include "imgui.h"
#include <SDL3/SDL.h>
#include <chrono>
#include <filesystem>

void imgui_emusyne_app::render_cpu_profile_controls()
{
    if (!el1_requested || !jsm::pc_system(which) || benchmark_mode) return;
    const auto status = el1::get_profile_status();
    using state = el1::profile_state;
    ImGui::Separator();
    switch (status.state) {
    case state::armed:
    case state::recording:
        if (ImGui::Button(status.state == state::armed ? "Cancel CPU profile" : "Stop CPU profile"))
            el1::stop_profile();
        if (status.state == state::armed)
            ImGui::TextDisabled("Starts when emulation resumes.");
        else
            ImGui::TextColored(ImVec4(1.f, .45f, .3f, 1.f), "Recording: %.1fs | %llu samples",
                status.elapsed_ns * 1e-9, static_cast<unsigned long long>(status.samples));
        break;
    case state::stopping:
        ImGui::TextDisabled("Stopping CPU profile...");
        break;
    case state::saving:
        ImGui::TextDisabled("Saving CPU profile...");
        break;
    default:
        if (ImGui::Button("Start CPU profile")) {
            namespace fs = std::filesystem;
            std::error_code error;
            const auto stamp = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::system_clock::now().time_since_epoch()) .count();
            auto directory = fs::absolute(fs::path(settings.ini_folder_path()) / "profiles" /
                ("pc-" + std::to_string(stamp)), error);
            if (!error) fs::create_directories(directory, error);
            cpu_profile_error.clear();
            if (error) cpu_profile_error = "Cannot create profile folder: " + error.message();
            else if (!el1::start_profile((directory / "el1-pc.csv").string()))
                cpu_profile_error = "Cannot start CPU profile while another capture is active.";
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Sample CPU execution until Stop is pressed (up to 120 seconds).\n"
                              "Saves the capture and symbols in the profiles folder beside settings.\n"
                              "Profiling affects performance; leave it off for benchmarks.");
        if (status.state == state::complete)
            ImGui::TextDisabled("Saved %llu samples (%.1fs).",
                static_cast<unsigned long long>(status.samples), status.elapsed_ns * 1e-9);
        break;
    }
    if (!cpu_profile_error.empty()) ImGui::TextWrapped("%s", cpu_profile_error.c_str());
    if (status.state == state::failed) ImGui::TextWrapped("%s", status.error.c_str());
    if ((status.state == state::complete || status.state == state::failed) && !status.path.empty()) {
        if (ImGui::Button("Open profile folder")) {
            const auto folder = std::filesystem::path(status.path).parent_path();
            SDL_OpenURL(("file://" + folder.string()).c_str());
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", status.path.c_str());
    }
}
