#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>
#include "helpers/int.h"

struct imgui_emusyne_app;

class bug_report {
public:
    ~bug_report();
    struct capture {
        std::filesystem::path nvxf, text;
        u64 bytes{};
    };
    static capture newest_capture(imgui_emusyne_app &app);
    bool start(imgui_emusyne_app &app, bool with_capture, bool open_folder);
    void poll();
    [[nodiscard]] bool writing() const { return worker.joinable(); }
    [[nodiscard]] const std::string &result() const { return last; }
    [[nodiscard]] bool failed() const { return last_failed; }

private:
    std::thread worker;
    std::atomic<bool> done{};
    std::string outcome, last;
    bool outcome_failed{}, last_failed{}, open_when_done{};
    std::string folder;
};
