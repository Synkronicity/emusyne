// "Notify me of updates to Emusyne": on by default, chosen on the first launch's screen, asked once of a profile
// made before the setting was, and in Settings (the console interface's Other settings too). At most once a day a
// question to GitHub for the releases (update_check.h), on a thread of its own; at quit, a release newer than this
// build is told, as important when its notes have an "Urgent:" line. A question that fails is silent: only seven
// days without an answer are told, and then not again for seven more.
//
// The desktop tells at quit in the system's own message box. The console interface tells with a controller's
// buttons: in its "Quit?" panel (B on its first screen), else, for a quit asked another way (the window closed,
// Cmd-Q, Steam's Exit game), as an app notice before it quits. A quit that never waits for it (Steam's force-quit)
// leaves the news for the next launch's first screen.
#include "emusyne_build_config.h"
#include "application.h"
#include "update_check.h"

#include <chrono>
#include <string>

#include <SDL3/SDL_events.h>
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

bool notify_on(const AppSettings &settings) {
    return settings.get<setting::notify_updates_asked>() && settings.get<setting::notify_updates>();
}

} // namespace

// Not on Android: its builds come as an APK, and its own store or sideloading tells of updates.
#if defined(__ANDROID__)
void imgui_emusyne_app::poll_update_check() {}
void imgui_emusyne_app::render_update_ask() {}
void imgui_emusyne_app::tell_update_at_quit(SDL_Window *) {}
imgui_emusyne_app::update_news imgui_emusyne_app::update_news_now() const { return {}; }
void imgui_emusyne_app::answer_update_news(const update_news &, int) {}
bool imgui_emusyne_app::update_before_quit() { return false; }
#else
imgui_emusyne_app::update_news imgui_emusyne_app::update_news_now() const {
    update_news news;
    if (!update_checks_allowed || benchmark_mode || needs_first_run || !notify_on(settings)) return news;
    const std::string current = EMUSYNE_PRODUCT_VERSION, latest = settings.get_setting_string("update_latest", "");
    if (!latest.empty() && compare_versions(latest, current) > 0) {
        const std::string urgent = settings.get_setting_string("update_urgent", "");
        news.latest = latest;
        news.url = settings.get_setting_string("update_latest_url", "");
        if (news.url.rfind("https://github.com/", 0) != 0) news.url = update_releases_page;
        if (urgent.empty()) {
            if (settings.get_setting_string("update_skipped", "") == latest) return news; // kind none
            news.kind = update_news::newer;
            news.title = "Emusyne update";
            news.text = "Emusyne " + latest + " is out. You have " + current + ".";
            news.answers = {"Get it", "Skip this version", "Later"};
        } else {
            // Told at each quit until it is installed: no skipping it.
            news.kind = update_news::urgent;
            news.title = "Important Emusyne update";
            news.text = "Emusyne " + latest + " is out, with an important fix. You have " + current + ".\n\n" + urgent;
            news.answers = {"Get it", "Later"};
        }
        return news;
    }
    const long long failing = stored_time(settings, "update_failing_since"), now = unix_now();
    if (failing && failing <= now && now - failing >= 7 * day_seconds) {
        news.kind = update_news::unreachable;
        news.title = "Emusyne updates";
        news.text = "Emusyne couldn't check for updates for 7 days. A newer version may be out: look for one on "
                    "Emusyne's releases page.";
        news.url = update_releases_page;
        news.answers = {"Open the releases page", "OK"};
    }
    return news;
}

void imgui_emusyne_app::answer_update_news(const update_news &news, int chosen) {
    if (news.kind == update_news::none) return;
    if (chosen == 0) SDL_OpenURL(news.url.c_str());
    if (news.kind == update_news::newer && chosen == 1) settings.set_setting_string("update_skipped", news.latest);
    if (news.kind == update_news::unreachable) store_time(settings, "update_failing_since", unix_now()); // 7 more days
    else settings.set_setting_string("update_told", news.latest);
}

bool imgui_emusyne_app::update_before_quit() {
    if (update_quit_told) return false;
    const update_news news = update_news_now();
    if (news.kind == update_news::none) return false;
    update_quit_told = true;
    show_app_notice(news.title, news.text, news.answers, [this, news](int chosen) {
        answer_update_news(news, chosen);
        SDL_Event quit{};
        quit.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&quit);
    });
    return true;
}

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
    if (!update_checks_allowed || benchmark_mode || needs_first_run) return;
    // The console interface, at its first screen once a launch: news no quit told (Steam's Exit game skips the
    // interface's "Quit?"), as an app notice a controller answers.
    if (console.active && !update_launch_looked && !fsys && !app_notice_open() && !update_ask_queued) {
        update_launch_looked = true;
        const update_news news = update_news_now();
        if ((news.kind == update_news::newer || news.kind == update_news::urgent) &&
            settings.get_setting_string("update_told", "") != news.latest)
            show_app_notice(news.title, news.text, news.answers, [this, news](int chosen) { answer_update_news(news, chosen); });
    }
    if (update_question) return;
    // Looked at once a minute, so a session left open for days still asks each day.
    const u64 ticks = SDL_GetTicks();
    if (update_looked_ms && ticks - update_looked_ms < 60'000) return;
    update_looked_ms = ticks ? ticks : 1;
    if (!notify_on(settings)) return;
    const long long now = unix_now(), last = stored_time(settings, "update_checked_at");
    if (last <= now && now - last < day_seconds) return;
    store_time(settings, "update_checked_at", now); // an attempt, answered or not: the next is a day away
    update_question = std::make_shared<update_answer>();
    ask_for_updates(update_question, EMUSYNE_PRODUCT_VERSION);
}

void imgui_emusyne_app::render_update_ask() {
    if (needs_first_run || !update_checks_allowed || benchmark_mode || settings.get<setting::notify_updates_asked>())
        return;
    if (console.active) {
        // The interface's panel, its answers a controller's: A the first, B the last.
        if (update_ask_queued) return;
        update_ask_queued = true;
        show_app_notice("Updates",
                        "Emusyne can tell you when a newer version is out. Once a day it asks GitHub for Emusyne's "
                        "releases, and tells you when you quit. Other settings turns it on or off.",
                        {"Notify me of updates to Emusyne", "Don't notify me"}, [this](int chosen) {
                            settings.set<setting::notify_updates>(chosen == 0);
                            settings.set<setting::notify_updates_asked>(true);
                            update_ask_queued = false;
                        });
        return;
    }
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
        settings.set<setting::notify_updates>(update_ask_notify);
        settings.set<setting::notify_updates_asked>(true);
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
}

void imgui_emusyne_app::tell_update_at_quit(SDL_Window *window) {
    if (console.active) return; // its "Quit?" panel told it, or the next launch's first screen will
    const update_news news = update_news_now();
    if (news.kind == update_news::none) return;
    std::vector<SDL_MessageBoxButtonData> buttons;
    for (size_t i = 0; i < news.answers.size(); ++i) {
        Uint32 flags = 0;
        if (i == 0) flags |= SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT;
        if (i + 1 == news.answers.size()) flags |= SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT;
        buttons.push_back({flags, static_cast<int>(i), news.answers[i].c_str()});
    }
    const Uint32 kind = news.kind == update_news::urgent ? SDL_MESSAGEBOX_WARNING : SDL_MESSAGEBOX_INFORMATION;
#if defined(_WIN32)
    // No owner: the window is hidden by now (vulkan_main), and a box owned by a hidden window can stay hidden.
    SDL_Window *const owner = nullptr;
    (void)window;
#else
    SDL_Window *const owner = window;
#endif
    const SDL_MessageBoxData data{kind | SDL_MESSAGEBOX_BUTTONS_LEFT_TO_RIGHT, owner, news.title.c_str(),
                                  news.text.c_str(), static_cast<int>(buttons.size()), buttons.data(), nullptr};
    int pressed = -1;
    if (!SDL_ShowMessageBox(&data, &pressed) || pressed < 0) pressed = static_cast<int>(news.answers.size()) - 1;
    answer_update_news(news, pressed);
}
#endif
