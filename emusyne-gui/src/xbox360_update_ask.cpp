// A 360 game's first launch: is there a title update for its disc? Asked of XboxUnity (xbox360_title_updates_page),
// which knows each disc's updates, once the player has said, once, that Emusyne may. Only a game with an update that
// is not in the library asks anything; one with none, no network or no answer in time starts as it would have.
#include <algorithm>
#include <cstdio>
#include <optional>

#include "application.h"
#include "helpers/hardware_session.h"
#include "xbox360_game_content.h"

namespace gc = xbox360_game_content;
using page_t = xbox360_title_updates_page;

namespace {
constexpr char may_look_key[] = "xbox360_look_for_updates";   // "1", "0", or not asked yet
constexpr char looked_key[] = "xbox360_updates_looked";       // the titles looked up, "534307E7,…"
constexpr u64 answer_ms = 8000;                               // how long a launch waits for XboxUnity's listing
constexpr char looking_title[] = "Title updates";

std::string title_text(u32 title) {
    char text[9];
    std::snprintf(text, sizeof text, "%08X", title);
    return text;
}
} // namespace

// The launch's notice while it waits ("Checking…", "Downloading…"), taken down without an answer.
void imgui_emusyne_app::close_x360_update_wait() {
    if (!x360_update_waiting_notice) return;
    x360_update_waiting_notice = false;
    if (!app_notices.empty() && app_notices.front().title == looking_title) app_notices.pop_front();
}

void imgui_emusyne_app::start_after_x360_updates(bool looked) {
    close_x360_update_wait();
    if (looked) {
        const std::string titles = settings.get_setting_string(looked_key, ""), title = title_text(x360_update_title);
        settings.set_setting_string(looked_key, titles.empty() ? title : titles + "," + title);
    }
    x360_update_step = x360_update_steps::none;
    x360_update_answered = true; // this launch asks no more
    do_play();
}

// Whether the launch waits for a question or an answer (do_play is called again after it).
bool imgui_emusyne_app::x360_updates_hold_launch() {
    if (x360_update_answered) {
        x360_update_answered = false;
        return false;
    }
    if (x360_update_step != x360_update_steps::none) return true; // Play pressed again meanwhile
    if (benchmark_mode || replaying.load(std::memory_order_relaxed) || !fsys || !fsys->machine || !fsys->machine->devices) return false;
    const std::string may_look = settings.get_setting_string(may_look_key, "");
    if (may_look == "0") return false;
    std::string disc, error;
    for (const resource_binding_instance &binding : fsys->machine->devices->resource_bindings())
        if (binding.slot_id == "disc") disc = binding.backing_path;
    xbox360_content::execution title;
    if (disc.empty() || !gc::disc_title(disc, title, error)) return false;
    x360_update_title = title.title_id;
    if (settings.get_setting_string(looked_key, "").find(title_text(title.title_id)) != std::string::npos) return false;
    xbox360_updates.choose_disc(*this, disc);
    // A game with an update in the library has had its choice.
    if (std::any_of(xbox360_updates.library.begin(), xbox360_updates.library.end(),
                    [&](const gc::library_item &item) { return item.info.title_id == title.title_id && item.info.title_update(); }))
        return false;
    x360_update_for = fsys;
    if (may_look.empty()) {
        x360_update_step = x360_update_steps::asking;
        show_app_notice(looking_title,
                        "Many Xbox 360 games had updates that fix problems. Emusyne can look for one the first time you play "
                        "each game. It asks XboxUnity.net, by the game's ID.\n\nLook for title updates?",
                        {"Yes, look for them", "No"}, [this](int chosen) {
                            settings.set_setting_string(may_look_key, chosen == 0 ? "1" : "0");
                            if (chosen == 0) look_for_x360_update();
                            else start_after_x360_updates(false);
                        });
        return true;
    }
    look_for_x360_update();
    return true;
}

void imgui_emusyne_app::look_for_x360_update() {
    x360_update_step = x360_update_steps::looking;
    x360_update_until_ms = SDL_GetTicks() + answer_ms;
    xbox360_updates.find_offers(*this);
    x360_update_waiting_notice = true;
    show_app_notice(looking_title, "Checking for a title update for this game…", {"Skip"}, [this](int) {
        x360_update_waiting_notice = false;
        xbox360_updates.cancel.store(true);
        start_after_x360_updates(false);
    });
}

void imgui_emusyne_app::poll_x360_update() {
    if (x360_update_step == x360_update_steps::none) return;
    page_t &page = xbox360_updates;
    if (fsys != x360_update_for) { // the game was closed on the question
        close_x360_update_wait();
        page.cancel.store(true);
        x360_update_step = x360_update_steps::none;
        return;
    }
    const int job = page.job.load();
    const bool busy = job == page_t::JS_listing || job == page_t::JS_downloading;
    if (x360_update_step == x360_update_steps::looking) {
        if (busy) {
            if (SDL_GetTicks() < x360_update_until_ms) return;
            page.cancel.store(true);
            start_after_x360_updates(false);
            return;
        }
        page.collect(*this);
        bool came; // whoever took the job's end in: the Game Content window may have, if it is open
        {
            std::lock_guard lock(page.results);
            came = page.offers_title == x360_update_title && page.job_error.empty();
        }
        if (!came) { // no network: another launch looks again
            start_after_x360_updates(false);
            return;
        }
        std::optional<gc::xboxunity::offer> newest;
        {
            std::lock_guard lock(page.results);
            for (const gc::xboxunity::offer &o : page.offers)
                if (o.media_id == page.disc_title.media_id && (!newest || o.number > newest->number)) newest = o;
        }
        if (!newest) {
            start_after_x360_updates(true);
            return;
        }
        close_x360_update_wait();
        x360_update_step = x360_update_steps::offering;
        char size[32];
        std::snprintf(size, sizeof size, "%.1f MB", static_cast<double>(newest->kib) / 1024.0);
        show_app_notice("Title update",
                        "There is an update for this game: number " + std::to_string(newest->number) + ", " + size +
                        ".\n\nDownload it and use it? You can change this later: press L3 on the game in the list, or open "
                        "Game Content in the full GUI.",
                        {"Download and use it", "Not now"}, [this, offer = *newest](int chosen) {
                            if (chosen != 0) {
                                start_after_x360_updates(true);
                                return;
                            }
                            x360_update_step = x360_update_steps::downloading;
                            xbox360_updates.download(*this, offer, true);
                            x360_update_waiting_notice = true;
                            show_app_notice(looking_title, "Downloading the update…", {"Skip"}, [this](int) {
                                x360_update_waiting_notice = false;
                                xbox360_updates.cancel.store(true);
                                start_after_x360_updates(false);
                            });
                        });
        return;
    }
    if (x360_update_step == x360_update_steps::downloading && !busy) {
        const bool came = job == page_t::JS_done;
        page.collect(*this); // into the library and chosen; it goes on the drive as the game starts
        std::fprintf(stderr, "[game content] %s\n", page.message.c_str());
        if (!came) show_app_notice("Title update", page.message + "\n\nThe game starts without it.");
        start_after_x360_updates(came);
    }
}
