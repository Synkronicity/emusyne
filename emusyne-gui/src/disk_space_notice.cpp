// The computer's drive filling up under a running machine's hard disk. The disk's file grows as the console writes
// (qcow2: only what was written takes room), so a 120 GB disk can meet a full drive, and then the console's writes fail
// and what it was saving is lost. Said once below 2 GB free, and once more below 512 MB.
#include <atomic>
#include <filesystem>
#include <memory>
#include <thread>

#include "application.h"

namespace {
constexpr u64 low_bytes = u64(2) << 30, last_bytes = u64(512) << 20;
constexpr u64 look_every_ms = 15'000;
} // namespace

// The free bytes of the drive a file is on, asked on a thread of its own: a sleeping or lost drive can take seconds.
struct disk_space_answer {
    std::atomic<bool> done{};
    u64 free_bytes{~u64(0)};
};

void imgui_emusyne_app::watch_disk_space() {
    if (benchmark_mode) return;
    const std::string path = running_disk_path();
    if (path != disk_space_path) { // another machine, or none: its warnings start over
        disk_space_path = path;
        disk_space_question.reset();
        disk_space_looked_ms = 0;
        disk_space_told = 0;
    }
    if (path.empty()) return;
    if (disk_space_question) {
        if (!disk_space_question->done.load(std::memory_order_acquire)) return;
        const u64 free_bytes = disk_space_question->free_bytes;
        disk_space_question.reset();
        const int level = free_bytes < last_bytes ? 2 : free_bytes < low_bytes ? 1 : 0;
        if (level <= disk_space_told) return;
        disk_space_told = level;
        show_app_notice("Your drive is almost full",
                        "The drive that holds this console's hard disk has " + std::to_string(free_bytes >> 20) +
                        " MB free. The hard disk's file grows as the console saves and installs. If the drive fills up, "
                        "saves will be lost.\n\nMake some room before you save or install anything.");
        return;
    }
    const u64 now = SDL_GetTicks();
    if (disk_space_looked_ms && now - disk_space_looked_ms < look_every_ms) return;
    disk_space_looked_ms = now ? now : 1;
    disk_space_question = std::make_shared<disk_space_answer>();
    std::thread([answer = disk_space_question, path] {
        std::error_code ec;
        const std::filesystem::path file(std::u8string(path.begin(), path.end()));
        const std::filesystem::space_info space = std::filesystem::space(file.parent_path(), ec);
        if (!ec) answer->free_bytes = space.available;
        answer->done.store(true, std::memory_order_release);
    }).detach();
}
