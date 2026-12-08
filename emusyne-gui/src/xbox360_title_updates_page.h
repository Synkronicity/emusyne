#pragma once
#include <atomic>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "helpers/fatx/xbox360_content.h"
#include "xbox360_title_update_files.h"

struct imgui_emusyne_app;

// The Xbox 360's title updates, as the full GUI's Title Updates window shows them: those on its drive
// (one a title, the one the system loads over the title's default.xex when it starts), the library of
// them kept on the host (any number a title: one is picked to be on the drive, or none), and XboxUnity's
// for the disc, found and downloaded into the library. The 360 keeps its drive's files in memory while
// it runs, so the drive is read and written only while it is off. Nothing patches the title: the
// system software applies the update.
struct xbox360_title_updates_page {
    std::string drive;   // the drive image (the hard_disk resource)
    std::string disc;    // the disc image (the disc resource)
    std::string blocked; // why the drive cannot be read now; empty when it can
    std::string message; // the last action's outcome
    bool failed{};

    bool disc_known{};
    xbox360_content::execution disc_title{};
    std::string disc_error;

    bool listed{};
    std::vector<xbox360_content::installed_update> installed;
    std::vector<std::string> skipped;
    std::vector<xbox360_title_update_files::library_update> library;
    std::vector<std::string> library_skipped;

    // XboxUnity: a listing or a download runs in `worker`; the window looks in as it draws.
    enum job_state : int { JS_idle, JS_listing, JS_downloading, JS_done, JS_failed };
    std::atomic<int> job{JS_idle};
    std::atomic<bool> cancel{};
    std::thread worker;
    std::mutex results; // guards the fields below while a job runs
    u32 offers_title{};
    std::vector<xbox360_title_update_files::xboxunity::offer> offers;
    std::string job_error;
    std::string downloading;      // the update downloading (its number), for the window
    std::string download_partial; // the file it downloads into, whose size is the progress
    u64 download_bytes{};         // what the listing says it holds
    std::vector<u8> downloaded;   // the package once fetched, for the window to take
    std::string downloaded_name;
    bool install_when_done{};

    ~xbox360_title_updates_page();
    void refresh(imgui_emusyne_app &app);
    void choose_drive(imgui_emusyne_app &app, const std::string &path);
    void choose_disc(imgui_emusyne_app &app, const std::string &path);
    // An update in the library made the title's one on the drive; or none on the drive for the title.
    void activate(imgui_emusyne_app &app, const xbox360_title_update_files::library_update &update);
    void deactivate(imgui_emusyne_app &app, u32 title_id);
    void add_file(imgui_emusyne_app &app, const std::string &path, bool install);
    void forget(imgui_emusyne_app &app, const xbox360_title_update_files::library_update &update);
    void find_offers(imgui_emusyne_app &app);
    void download(imgui_emusyne_app &app, const xbox360_title_update_files::xboxunity::offer &offer, bool install);
    // A finished job's results taken in (the downloaded package into the library, and onto the drive).
    void collect(imgui_emusyne_app &app);
    [[nodiscard]] std::string library_root(imgui_emusyne_app &app) const;
    void say(std::string text, bool error);

private:
    [[nodiscard]] bool machine_on(imgui_emusyne_app &app) const;
    void install_bytes(imgui_emusyne_app &app, const std::vector<u8> &bytes, const std::string &name);
};
