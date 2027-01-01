#pragma once
#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "xbox360_game_content.h"

struct imgui_emusyne_app;

// The Xbox 360's hard drive, for a player: which one its games play on, another one chosen or made, the arcade titles and
// demos on it, and packages put on it or taken off. The screen of the console interface (console_ui.cpp) and the full GUI's
// window show the same rows. All that reads or writes a drive runs in a thread of its own; while it does, no 360 starts, and
// while a 360 has the drive, nothing here touches it.
struct xbox360_drive_page {
    enum class view_t : u8 { drive, drives, packages };
    view_t view{view_t::drive};

    struct row {
        enum kind_t { heading, note, drive, title, install_games, use_drive, other_drive, make_drive, package, install_chosen, folder, files } kind{heading};
        std::string label, value;
        bool on{};       // the drive in use, a package chosen
        size_t index{};  // into the titles, the drives, the packages; make_drive: into new_sizes
        bool settled{};  // nothing to do for it: a package that is on the drive already
        [[nodiscard]] bool can_choose() const { return kind != heading && kind != note; }
    };
    struct known_drive {
        std::string path;
        u64 bytes{};
    };
    struct offered_package {
        std::string path;
        xbox360_game_content::title_package title;
        u64 bytes{};
        bool on_drive{}, chosen{};
    };
    struct new_size {
        const char *label;
        u64 sectors; // as real drives of these sizes have
    };
    static constexpr new_size new_sizes[]{{"120 GB", 234441648}, {"60 GB", 117210240}, {"20 GB", 39070080}};

    std::string drive;   // the image its games play on
    std::string blocked; // why it cannot be read or changed now
    std::string message; // the last action's outcome
    bool failed{};
    bool known{};        // `summary` is the drive's
    xbox360_game_content::drive_summary summary;
    std::vector<known_drive> drives;
    std::vector<offered_package> packages;
    std::vector<std::string> folders; // those looked in for packages
    bool looked{};

    // The thread's work. What it is at, for the window; its results wait in `finished` for collect().
    enum class job_t : u8 { none, reading, looking, installing, removing, making };
    std::atomic<job_t> job{job_t::none};
    std::atomic<bool> cancel{};
    std::atomic<u64> done_bytes{}, total_bytes{};
    std::atomic<bool> copying{};
    [[nodiscard]] bool busy() const { return job.load() != job_t::none; }
    // Installing, taking off or making: a 360 must not start, nor the page be left.
    [[nodiscard]] bool changing() const {
        const job_t at = job.load();
        return at == job_t::installing || at == job_t::removing || at == job_t::making;
    }
    // "Installing 2 of 3: NAME", its second line ("Copying, 31.0 of 48.2 MB"), and how far it is (0 to 1; below 0: not known).
    void progress(std::string &what, std::string &detail, float &part);

    ~xbox360_drive_page();
    // The drive a 360 game started now would play on, as do_play finds it; "" where there is none yet.
    [[nodiscard]] static std::string drive_in_use(const imgui_emusyne_app &app);
    // The page opened: the drive in use found and read.
    void open(imgui_emusyne_app &app, std::vector<std::string> package_folders);
    void refresh(imgui_emusyne_app &app);
    // Called as it is drawn: a finished job's results taken in.
    void collect(imgui_emusyne_app &app);
    void show(imgui_emusyne_app &app, view_t to);
    [[nodiscard]] std::vector<row> rows() const;
    void choose(imgui_emusyne_app &app, const row &r);
    void install_chosen(imgui_emusyne_app &app);
    void take_off(imgui_emusyne_app &app, size_t title);
    // One package put on a drive that is open already, before the game in it starts; `then` is told by the window (collect).
    void install_for_start(std::unique_ptr<xbox360_game_content::opened_drive> opened, std::string drive_path, std::string package,
                           std::string name, std::function<void(xbox360_content::install_result, const std::string &)> then);
    [[nodiscard]] size_t chosen_count() const;
    [[nodiscard]] u64 chosen_bytes() const;
    [[nodiscard]] static std::string title_kind(u32 content_type, const xbox360_content::license_summary &licenses);
    [[nodiscard]] static std::string size_text(u64 bytes);

private:
    std::thread worker;
    std::mutex lock;           // what the thread and the window both use, below
    std::function<void()> finished;
    std::string job_name;
    size_t job_at{}, job_of{};

    void start(job_t what, std::function<std::function<void()>()> work);
    void say(std::string text, bool error);
    void use(imgui_emusyne_app &app, const std::string &path);
    void find_drives(imgui_emusyne_app &app);
    void look(std::vector<std::string> in, std::vector<std::string> single_files);
    void mark_installed();
    [[nodiscard]] bool held_by_machine(imgui_emusyne_app &app) const;
};
