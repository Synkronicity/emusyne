#pragma once
#include <string>
#include <vector>

#include "helpers/fatx/xbox_content.h"
#include "xbox_game_content.h"

struct imgui_emusyne_app;
struct xbox_saves_page;

// The Xbox's game content, as the Xbox Saves window's Game Content tab shows it (game_content.h is the plan):
// each game's folder in the library with its updates (one on the disk, or none) and downloadable content
// (each on or off), and what E: holds now, signed for this console or not. The choices are written in the
// game's folder; the disk is brought in line when the Xbox starts, and at once while it is off (it keeps its
// disk's files in memory while it runs). The disk is reached as the Saves tab reaches it (xbox_saves_page).
struct xbox_content_page {
    std::string blocked; // why the disk cannot be read now; empty when it can
    std::string message; // the last action's outcome
    bool failed{};
    bool listed{};    // `installed` is the disk's
    bool key_known{}; // the console's HDD key is known: content can be signed for it
    xbox_saves::key16 hdd_key{};
    std::vector<xbox_content::installed_content> installed;
    std::vector<std::string> skipped;
    std::vector<xbox_game_content::library_item> library;
    std::vector<std::string> library_skipped;

    void refresh(imgui_emusyne_app &app, xbox_saves_page &saves);
    void choose_update(imgui_emusyne_app &app, xbox_saves_page &saves, u32 title_id, const std::string &choice);
    void switch_content(imgui_emusyne_app &app, xbox_saves_page &saves, const xbox_game_content::library_item &item, bool on);
    void add_folder(imgui_emusyne_app &app, xbox_saves_page &saves, const std::string &folder);
    void keep(imgui_emusyne_app &app, xbox_saves_page &saves, const xbox_content::installed_content &content);
    void take_off(imgui_emusyne_app &app, xbox_saves_page &saves, const xbox_content::installed_content &content);
    void forget(imgui_emusyne_app &app, xbox_saves_page &saves, const xbox_game_content::library_item &item);
    // Before the Xbox starts: every game the library holds brought in line on its disk.
    void sync_at_start(imgui_emusyne_app &app, xbox_saves_page &saves);
    void say(std::string text, bool error);

private:
    // The title's disk brought in line with its folder (every title: title_id 0), when the Xbox is off.
    void sync(imgui_emusyne_app &app, xbox_saves_page &saves, u32 title_id);
};

// The game content library's folder (a setting; "Game content" in the saves folder until one is chosen).
[[nodiscard]] std::string game_content_root(imgui_emusyne_app &app);
