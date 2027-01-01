#pragma once
#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "helpers/fatx/xbox360_content.h"
#include "xbox360_game_content.h"

struct imgui_emusyne_app;

// The drive a loaded 360 holds, through that machine; else its file.
[[nodiscard]] std::unique_ptr<xbox360_game_content::opened_drive> open_x360_drive(imgui_emusyne_app &app, const std::string &drive,
                                                                                bool writable, u64 offset, u64 length, std::string &error);

// The Xbox 360's game content, as the full GUI's Game Content window shows it (game_content.h is the plan):
// each game's folder in the library with its title updates (one on the drive, or none) and downloadable
// content (each on or off), what is on the drive now, and XboxUnity's title updates for the disc, downloaded
// into the game's folder. The choices are written in the game's folder; the drive is brought in line with
// it when the game starts, and at once while the 360 is off (it keeps its drive's files in memory while it
// runs). Nothing patches the title: the system software applies what is on the drive.
struct xbox360_title_updates_page {
    std::string drive;   // the drive image (the hard_disk resource): a raw image, or a machine's container
    u64 drive_offset{};  // where the drive is in a container's file (0 and 0: the whole file)
    u64 drive_length{};
    std::string disc;    // the disc image (the disc resource)
    std::string blocked; // why the drive cannot be read now; empty when it can
    std::string message; // the last action's outcome
    bool failed{};

    bool disc_known{};
    xbox360_content::execution disc_title{};
    std::string disc_error;

    bool listed{};
    std::vector<xbox360_content::installed_content> installed;
    std::vector<std::string> skipped;
    std::vector<xbox360_game_content::library_item> library;
    std::vector<std::string> library_skipped;

    // XboxUnity: a listing or a download runs in `worker`; the window looks in as it draws.
    enum job_state : int { JS_idle, JS_listing, JS_downloading, JS_done, JS_failed };
    std::atomic<int> job{JS_idle};
    std::atomic<bool> cancel{};
    std::thread worker;
    std::mutex results; // guards the fields below while a job runs
    u32 offers_title{};
    std::vector<xbox360_game_content::xboxunity::offer> offers;
    std::string job_error;
    std::string downloading;      // the update downloading (its number), for the window
    std::string download_partial; // the file it downloads into, whose size is the progress
    u64 download_bytes{};         // what the listing says it holds
    [[nodiscard]] u64 download_have(); // what has come of it
    std::vector<u8> downloaded;   // the package once fetched, for the window to take
    std::string downloaded_name;
    bool use_when_done{};

    ~xbox360_title_updates_page();
    void refresh(imgui_emusyne_app &app);
    void choose_drive(imgui_emusyne_app &app, const std::string &path);
    void choose_disc(imgui_emusyne_app &app, const std::string &path);
    void choose_library(imgui_emusyne_app &app, const std::string &folder);
    // A game's update chosen (by its file name; "" for none), or a download switched on or off: written in the
    // game's folder, and the drive brought in line while the 360 is off.
    void choose_update(imgui_emusyne_app &app, u32 title_id, const std::string &file_name);
    void switch_download(imgui_emusyne_app &app, const xbox360_game_content::library_item &item, bool on);
    void add_file(imgui_emusyne_app &app, const std::string &path);
    void forget(imgui_emusyne_app &app, const xbox360_game_content::library_item &item);
    // Content on the drive the library does not hold, taken off it.
    void take_off(imgui_emusyne_app &app, const xbox360_content::installed_content &content);
    void find_offers(imgui_emusyne_app &app);
    void download(imgui_emusyne_app &app, const xbox360_game_content::xboxunity::offer &offer, bool use);
    // A finished job's results taken in (the downloaded package into the game's folder, and chosen).
    void collect(imgui_emusyne_app &app);
    [[nodiscard]] std::string library_root(imgui_emusyne_app &app) const;
    void say(std::string text, bool error);

    // The disc's game as a list for a controller (console_ui.cpp): its title updates, one or none chosen; those
    // XboxUnity has for this disc; its downloads, each on or off; a file to add; and whether its disc is scanned for shaders.
    struct game_row {
        enum kind_t { heading, note, no_update, update, find, stop, offer, download, add, scan } kind{heading};
        std::string label, value;
        bool on{};                                  // the update chosen, or the download on
        std::string path;                           // the library's file: an update, a download
        xbox360_game_content::xboxunity::offer unity; // an offer
        [[nodiscard]] bool can_choose() const { return kind != heading && kind != note; }
    };
    [[nodiscard]] std::vector<game_row> game_rows(imgui_emusyne_app &app);
    void choose_row(imgui_emusyne_app &app, const game_row &row);

private:
    [[nodiscard]] bool machine_on(imgui_emusyne_app &app) const;
    [[nodiscard]] std::unique_ptr<xbox360_game_content::opened_drive> open_drive(imgui_emusyne_app &app, bool writable,
                                                                                 std::string &error) const;
    // The title's drive brought in line with its folder, when the 360 is off and a drive is chosen.
    void sync(imgui_emusyne_app &app, u32 title_id);
};
