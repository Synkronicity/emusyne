#pragma once
#include <string>
#include <vector>

#include "xbox360_save_backups.h"

struct imgui_emusyne_app;

// "Protect my saves" (xbox360_save_backups) as a player meets it: a game's earlier saves, and whether its saves are backed up
// before each run (Emusyne's setting, or the game's own). The console interface's page and the full GUI's Game Content window
// both show it. What happens at a game's start and end is in xbox360_saves_page.cpp too (imgui_emusyne_app's part).
struct xbox360_saves_page {
    struct row {
        enum kind_t { heading, note, protect, saves } kind{heading};
        std::string label, value;
        size_t index{};
    };
    u32 title{};
    std::vector<xbox360_save_backups::backup> backups; // the game's, then the profiles', the newest first
    std::vector<u32> on_drive;                         // for each: when what it would replace was written last (0: nothing there)
    std::string blocked;                               // why none can be put back now
    std::string message;
    bool failed{};

    void open(imgui_emusyne_app &app, const std::string &disc);
    void refresh(imgui_emusyne_app &app);
    [[nodiscard]] std::vector<row> rows(imgui_emusyne_app &app) const;
    // The game's own setting stepped: Emusyne's, on, off.
    void step_protect(imgui_emusyne_app &app, int step);
    // An earlier save put back, after a question where the drive's is newer.
    void choose(imgui_emusyne_app &app, size_t index);

private:
    void put_back(imgui_emusyne_app &app, const xbox360_save_backups::backup &from);
    void say(std::string text, bool error) { message = std::move(text), failed = error; }
};
