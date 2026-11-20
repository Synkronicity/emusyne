#pragma once
// A bug report in one zip, saved in the settings folder's bug-reports: this run's console output and the last
// run's (console_log), the performance logs, the settings and the running game's newest screenshot, with a
// summary.txt, and where asked an Xbox game's newest Render Inspector capture. The text files have the user's
// home folder and user name taken out; the zip's name leaves the user name out.

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>
#include "helpers/int.h"

struct imgui_emusyne_app;

class bug_report {
public:
    ~bug_report();
    // The running Xbox game's newest Render Inspector capture: its .nvxf, that frame's .txt where kept, and
    // their size together (0: there is none).
    struct capture {
        std::filesystem::path nvxf, text;
        u64 bytes{};
    };
    static capture newest_capture(imgui_emusyne_app &app);
    // Begins a report of the app as it is now, written on a thread of its own: false while another is written.
    // `open_folder`: its folder opened once it is saved.
    bool start(imgui_emusyne_app &app, bool with_capture, bool open_folder);
    // On the GUI's thread, each frame: takes in a report finished, and opens its folder where asked.
    void poll();
    [[nodiscard]] bool writing() const { return worker.joinable(); }
    // The last report's zip (UTF-8), or why it was not saved (failed()); empty before one.
    [[nodiscard]] const std::string &result() const { return last; }
    [[nodiscard]] bool failed() const { return last_failed; }

private:
    std::thread worker;
    std::atomic<bool> done{};
    std::string outcome, last;  // outcome: the worker's, taken by poll()
    bool outcome_failed{}, last_failed{}, open_when_done{};
    std::string folder;         // the zip's folder (UTF-8)
};
