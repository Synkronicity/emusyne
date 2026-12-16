#pragma once

#include <atomic>
#include <filesystem>
#include <string>
#include <thread>
#include "helpers/int.h"

struct full_system;
struct imgui_emusyne_app;

class bug_report {
public:
    ~bug_report();
    // Makes a report. With a capture, an Xbox game first draws on until the Render Inspector has its next frame (a
    // paused one is paused again after), and the report is written with it, or without it after capture_seconds.
    // False while one is being made.
    static constexpr int capture_seconds = 3;
    bool make(imgui_emusyne_app &app, bool with_capture, bool open_folder);
    void poll(imgui_emusyne_app &app);
    [[nodiscard]] bool capturing() const { return capture_of != nullptr; }
    // A paused game draws on for the capture, and is paused again after: it sees the host's input released meanwhile.
    [[nodiscard]] bool pauses_after(const imgui_emusyne_app &app) const;
    [[nodiscard]] bool busy() const { return capturing() || worker.joinable(); }
    // The last one's file, or why there is none; what to do with the file; and its folder.
    [[nodiscard]] const std::string &result() const { return last; }
    [[nodiscard]] bool failed() const { return last_failed; }
    [[nodiscard]] std::string advice() const;
    static std::filesystem::path folder(imgui_emusyne_app &app);
    static void open_folder(imgui_emusyne_app &app);

private:
    void write(imgui_emusyne_app &app, bool with_capture);
    std::thread worker;
    std::atomic<bool> done{};
    std::string outcome, last;
    u64 outcome_bytes{}, last_bytes{};
    bool outcome_failed{}, last_failed{}, open_when_done{};
    full_system *capture_of{};                 // the game a capture is being taken of
    bool pause_after{}, from_menu{};
};
