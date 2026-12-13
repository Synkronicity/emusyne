// "Notify me of updates to Emusyne": on by default, chosen on the first launch's screen, asked once of a profile
// made before the setting was, and in Settings > General. At most once a day a question to GitHub for the
// releases (update_check.h), on a thread of its own; at quit, a release newer than this build is told, as
// important when its notes have an "Urgent:" line. A question that fails is silent: only seven days without an
// answer are told, at a quit, and then not again for seven more.
#include "emusyne_build_config.h"
#include "application.h"
#include "update_check.h"

#include <chrono>
#include <string>

#include <SDL3/SDL_messagebox.h>
#include <SDL3/SDL_misc.h>
#include <SDL3/SDL_timer.h>
#include "imgui.h"

namespace {

constexpr long long day_seconds = 24 * 60 * 60;

long long unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

long long stored_time(const AppSettings &settings, const char *key) {
    try { return std::stoll(settings.get_setting_string(key, "0")); } catch (...) { return 0; }
}

void store_time(AppSettings &settings, const char *key, long long when) {
    settings.set_setting_string(key, when ? std::to_string(when) : std::string());
}

} // namespace

// Not on Android: its builds come as an APK, and its own store or sideloading tells of updates.
#if defined(__ANDROID__)
void imgui_emusyne_app::poll_update_check() {}
void imgui_emusyne_app::render_update_ask() {}
void imgui_emusyne_app::tell_update_at_quit(SDL_Window *) {}
#else
void imgui_emusyne_app::poll_update_check() {
    if (update_question && update_question->done.load(std::memory_order_acquire)) {
        if (update_question->ok) {
            store_time(settings, "update_answered_at", unix_now());
            store_time(settings, "update_failing_since", 0);
            const std::vector<update_release> &newer = update_question->newer;
            std::string urgent;
            for (const update_release &release : newer)
                if (urgent.empty()) urgent = release.urgent;
            settings.set_setting_string("update_latest", newer.empty() ? std::string() : newer.front().version);
            settings.set_setting_string("update_latest_url", newer.empty() ? std::string() : newer.front().url);
            settings.set_setting_string("update_urgent", urgent);
        } else if (!stored_time(settings, "update_failing_since")) {
            store_time(settings, "update_failing_since", unix_now());
        }
        update_question.reset();
    }
    if (update_question || !update_checks_allowed || benchmark_mode || needs_first_run) return;
    // Looked at once a minute, so a session left open for days still asks each day.
    const u64 ticks = SDL_GetTicks();
    if (update_looked_ms && ticks - update_looked_ms < 60'000) return;
    update_looked_ms = ticks ? ticks : 1;
    if (!settings.get_setting_bool("notify_updates_asked", false) || !settings.get_setting_bool("notify_updates", true))
        return;
    const long long now = unix_now(), last = stored_time(settings, "update_checked_at");
    if (last <= now && now - last < day_seconds) return;
    store_time(settings, "update_checked_at", now); // an attempt, answered or not: the next is a day away
    update_question = std::make_shared<update_answer>();
    ask_for_updates(update_question, EMUSYNE_PRODUCT_VERSION);
}

void imgui_emusyne_app::render_update_ask() {
    if (console.active || needs_first_run || !update_checks_allowed || benchmark_mode ||
        settings.get_setting_bool("notify_updates_asked", false))
        return;
    constexpr const char *title = "Updates##update_ask";
    ImGui::OpenPopup(title);
    ImGui::SetNextWindowPos(ImGui::GetMainViewport()->GetCenter(), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    if (!ImGui::BeginPopupModal(title, nullptr, ImGuiWindowFlags_AlwaysAutoResize)) return;
    ImGui::TextUnformatted("Emusyne can tell you when a newer version is out.");
    ImGui::Spacing();
    ImGui::Checkbox("Notify me of updates to Emusyne", &update_ask_notify);
    ImGui::TextDisabled("Once a day it asks GitHub for Emusyne's releases, and tells you when you quit.");
    ImGui::TextDisabled("Settings > General turns it on or off.");
    ImGui::Spacing();
    if (ImGui::Button("OK", ImVec2(120.0f, 0.0f)) || ImGui::IsKeyPressed(ImGuiKey_Enter, false) ||
        ImGui::IsKeyPressed(ImGuiKey_GamepadFaceDown, false)) {
        settings.set_setting_bool("notify_updates", update_ask_notify);
        settings.set_setting_bool("notify_updates_asked", true);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void imgui_emusyne_app::tell_update_at_quit(SDL_Window *window) {
    if (console.active || needs_first_run || !update_checks_allowed || benchmark_mode ||
        !settings.get_setting_bool("notify_updates_asked", false) || !settings.get_setting_bool("notify_updates", true))
        return;
    const auto ask = [window](Uint32 flags, const char *title, const std::string &message,
                              std::initializer_list<const char *> labels) {
        std::vector<SDL_MessageBoxButtonData> buttons;
        int id = 0;
        for (const char *label : labels) {
            Uint32 button_flags = 0;
            if (id == 0) button_flags |= SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT;
            if (id + 1 == static_cast<int>(labels.size())) button_flags |= SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;
            buttons.push_back({button_flags, id++, label});
        }
        const SDL_MessageBoxData data{flags | SDL_MESSAGEBOX_BUTTONS_LEFT_TO_RIGHT, window, title, message.c_str(),
                                      static_cast<int>(buttons.size()), buttons.data(), nullptr};
        int pressed = -1;
        return SDL_ShowMessageBox(&data, &pressed) ? pressed : -1;
    };
    const std::string current = EMUSYNE_PRODUCT_VERSION, latest = settings.get_setting_string("update_latest", "");
    if (!latest.empty() && compare_versions(latest, current) > 0) {
        const std::string urgent = settings.get_setting_string("update_urgent", "");
        std::string url = settings.get_setting_string("update_latest_url", "");
        if (url.rfind("https://github.com/", 0) != 0) url = update_releases_page;
        if (urgent.empty()) {
            if (settings.get_setting_string("update_skipped", "") == latest) return;
            const int pressed = ask(SDL_MESSAGEBOX_INFORMATION, "Emusyne update",
                                    "Emusyne " + latest + " is out. You have " + current + ".",
                                    {"Get it", "Skip this version", "Later"});
            if (pressed == 0) SDL_OpenURL(url.c_str());
            if (pressed == 1) settings.set_setting_string("update_skipped", latest);
        } else {
            // Told at each quit until it is installed: no skipping it.
            const int pressed = ask(SDL_MESSAGEBOX_WARNING, "Important Emusyne update",
                                    "Emusyne " + latest + " is out, with an important fix. You have " + current +
                                        ".\n\n" + urgent,
                                    {"Get it", "Later"});
            if (pressed == 0) SDL_OpenURL(url.c_str());
        }
        return;
    }
    const long long failing = stored_time(settings, "update_failing_since"), now = unix_now();
    if (failing && failing <= now && now - failing >= 7 * day_seconds) {
        const int pressed = ask(SDL_MESSAGEBOX_INFORMATION, "Emusyne updates",
                                "Emusyne couldn't check for updates for 7 days. A newer version may be out: look for "
                                "one on Emusyne's releases page.",
                                {"Open the releases page", "OK"});
        if (pressed == 0) SDL_OpenURL(update_releases_page);
        store_time(settings, "update_failing_since", now); // told: again after seven more days without an answer
    }
}
#endif
