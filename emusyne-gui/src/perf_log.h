#pragma once
#include <cstdio>
#include <string>
#include <utility>
#include <vector>
#include "helpers/int.h"

struct perf_log_second {
    bool counted{};
    f64 emu_fps{-1};
    f64 game_fps{-1};
    f64 speed{-1};
    f64 guest_mhz{-1};
    f64 idle{-1};
    f64 cpu_ms{-1};
    f64 gpu_ms{-1};
    f64 wait_ms{-1};
    f64 gpu_load{-1};
    f64 scale{-1};
    f64 host_mhz{-1};
    f64 present_fps{-1};
    // The longest a picture stayed, in ms, and how busy each part of the core was, in percent (perf_report::host_part).
    f64 longest_ms{-1};
    std::vector<std::pair<const char *, f64>> parts;
};

class perf_log {
public:
    ~perf_log() { close("the program closed"); }
    bool open(const std::string &folder);
    [[nodiscard]] bool is_open() const { return file != nullptr; }
    [[nodiscard]] const std::string &file_path() const { return path; }
    void set_program(std::vector<std::string> lines) { program = std::move(lines); }
    void begin_game(const std::string &title, const std::vector<std::string> &details);
    [[nodiscard]] bool in_game() const { return game_open; }
    void add_second(const perf_log_second &second);
    void note(const std::string &what);
    void end_game(const std::string &why);
    void close(const std::string &why);

private:
    struct window {
        i32 seconds{};
        f64 sum[12]{};
        i32 known[12]{};
        f64 low_game_fps{-1}, longest_ms{-1};
        std::vector<std::pair<const char *, f64>> parts;
        i32 parts_known{};
    };
    void line(const char *format, ...);
    void flush_window();
    void write_program();
    std::string clock_now() const;

    std::FILE *file{};
    std::string path;
    std::vector<std::string> program;
    bool program_written{};
    bool game_open{};
    f64 game_start{};
    i32 played_seconds{}, other_seconds{};
    window ten;
    std::vector<perf_log_second> seconds;
};
