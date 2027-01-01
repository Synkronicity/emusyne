// A 360 game's first launch: may Emusyne look for a title update for its disc? Asked of the player for each game, once, and
// XboxUnity (xbox360_title_updates_page), which knows each disc's updates, is asked only after a yes: no launch contacts it by
// itself. The answer is kept whatever comes of it; the Updates and DLC page looks again when the player asks there.
#include <algorithm>
#include <cstdio>
#include <optional>

#include "application.h"
#include "helpers/hardware_session.h"
#include "xbox360_game_content.h"

namespace gc = xbox360_game_content;
using page_t = xbox360_title_updates_page;

namespace {
constexpr char never_key[] = "xbox360_look_for_updates";      // "0": the player wants no such question (a "1" of before means nothing)
constexpr char asked_key[] = "xbox360_updates_looked";        // the titles asked about, "534307E7,…"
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

void imgui_emusyne_app::start_after_x360_updates() {
    close_x360_update_wait();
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
    if (settings.get_setting_string(never_key, "") == "0") return false;
    std::string disc, error;
    for (const resource_binding_instance &binding : fsys->machine->devices->resource_bindings())
        if (binding.slot_id == "disc") disc = binding.backing_path;
    xbox360_content::execution title;
    if (disc.empty() || !gc::disc_title(disc, title, error)) return false;
    x360_update_title = title.title_id;
    if (settings.get_setting_string(asked_key, "").find(title_text(title.title_id)) != std::string::npos) return false;
    xbox360_updates.choose_disc(*this, disc);
    // A game with an update in the library has had its choice.
    if (std::any_of(xbox360_updates.library.begin(), xbox360_updates.library.end(),
                    [&](const gc::library_item &item) { return item.info.title_id == title.title_id && item.info.title_update(); }))
        return false;
    x360_update_for = fsys;
    x360_update_step = x360_update_steps::asking;
    show_app_notice(looking_title,
                    "Look for a title update for this game?\n\nUpdates fix problems in many Xbox 360 games. Emusyne asks XboxUnity.net "
                    "for this one, by the game's ID, only if you say yes.\n\nUpdates and DLC in the game's menu looks for one at any time.",
                    {"Yes, look for one", "Never ask for any game", "No"}, [this](int chosen) {
                        if (chosen == 1) settings.set_setting_string(never_key, "0");
                        else {
                            const std::string titles = settings.get_setting_string(asked_key, ""), title = title_text(x360_update_title);
                            settings.set_setting_string(asked_key, titles.empty() ? title : titles + "," + title);
                        }
                        if (chosen == 0) look_for_x360_update();
                        else start_after_x360_updates();
                    });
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
        start_after_x360_updates();
    });
}

// Looked for at the player's word, and none comes of it: said, over the game as it starts.
void imgui_emusyne_app::tell_x360_no_update(std::string why) {
    close_x360_update_wait();
    show_app_notice(looking_title, std::move(why));
    start_after_x360_updates();
}

void imgui_emusyne_app::tell_x360_no_answer() { // (no later launch looks by itself)
    tell_x360_no_update("XboxUnity did not answer. The game starts without an update; Updates and DLC in the game's menu looks again.");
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
            tell_x360_no_answer();
            return;
        }
        page.collect(*this);
        bool came; // whoever took the job's end in: the Game Content window may have, if it is open
        {
            std::lock_guard lock(page.results);
            came = page.offers_title == x360_update_title && page.job_error.empty();
        }
        if (!came) {
            tell_x360_no_answer();
            return;
        }
        std::optional<gc::xboxunity::offer> newest;
        {
            std::lock_guard lock(page.results);
            for (const gc::xboxunity::offer &o : page.offers)
                if (o.media_id == page.disc_title.media_id && (!newest || o.number > newest->number)) newest = o;
        }
        if (!newest) { // said: the player asked
            bool others;
            {
                std::lock_guard lock(page.results);
                others = !page.offers.empty();
            }
            tell_x360_no_update(others ? "No title update was found for this version of the game (XboxUnity has some for others). The game "
                                         "starts without one."
                                       : "No title update was found for this game. The game starts without one.");
            return;
        }
        close_x360_update_wait();
        x360_update_step = x360_update_steps::offering;
        char size[32];
        std::snprintf(size, sizeof size, "%.1f MB", static_cast<double>(newest->kib) / 1024.0);
        show_app_notice("Title update",
                        "There is an update for this game: number " + std::to_string(newest->number) + ", " + size +
                        ".\n\nDownload it and use it? Updates and DLC in the game's menu changes this later, or Game Content in the "
                        "full GUI.",
                        {"Download and use it", "Not now"}, [this, offer = *newest](int chosen) {
                            if (chosen != 0) {
                                start_after_x360_updates();
                                return;
                            }
                            x360_update_step = x360_update_steps::downloading;
                            xbox360_updates.download(*this, offer, true);
                            x360_update_waiting_notice = true;
                            show_app_notice(looking_title, "Downloading the update…", {"Skip"}, [this](int) {
                                x360_update_waiting_notice = false;
                                xbox360_updates.cancel.store(true);
                                start_after_x360_updates();
                            });
                        });
        return;
    }
    if (x360_update_step == x360_update_steps::downloading && busy) {
        // How far it is, by what the listing says it holds.
        const u64 have = page.download_have(), of = page.download_bytes;
        for (app_notice &n : app_notices) {
            if (n.title != looking_title || !x360_update_waiting_notice) continue;
            n.progress = of ? static_cast<float>(static_cast<f64>(have) / static_cast<f64>(of)) : -1.0f;
            n.progress_text = !have ? std::string("Waiting for XboxUnity…")
                                    : xbox360_drive_page::size_text(have) + (of ? " of " + xbox360_drive_page::size_text(std::max(have, of)) : "");
        }
        return;
    }
    if (x360_update_step == x360_update_steps::downloading && !busy) {
        const bool came = job == page_t::JS_done;
        page.collect(*this); // into the library and chosen; it goes on the drive as the game starts
        std::fprintf(stderr, "[game content] %s\n", page.message.c_str());
        if (!came) show_app_notice("Title update", page.message + "\n\nThe game starts without it.");
        start_after_x360_updates();
    }
}
