#include "exit_signals.h"
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <thread>
#include <utility>
#include <SDL3/SDL.h>
#include "helpers/int.h"
#include "raw_disc_source.h"
#if !defined(_WIN32) && !defined(__ANDROID__)
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>
#endif

namespace exit_signals {
std::atomic<bool> leaving_in_order{false};
std::atomic<bool> told_to_end{false};

namespace {
// Held until the disks are let go too: the last holder closes a disk.
std::mutex saving;
std::mutex marking;
std::string mark;
void save_disks(const char *why) {
    const std::lock_guard<std::mutex> alone(saving);
    const auto began = std::chrono::steady_clock::now();
    const disks_saved saved = save_open_disks();
    if (!saved.disks) return;
    std::fprintf(stderr, "[gui] %s: %u of %u disks saved in %.0f ms\n", why, saved.disks - saved.failed, saved.disks,
                 std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - began).count());
    std::fflush(stderr);
    if (saved.failed) return;
    const std::lock_guard<std::mutex> hold(marking);
    std::error_code ignored;
    if (!mark.empty()) std::filesystem::remove(mark, ignored);
}
}

void remove_once_saved(std::string path) {
    const std::lock_guard<std::mutex> hold(marking);
    mark = std::move(path);
}

void wait_for_saving() { const std::lock_guard<std::mutex> done(saving); }

void save_disks_within(unsigned ms, const char *why) {
    struct waited {
        std::mutex lock;
        std::condition_variable done;
        bool saved{};
    };
    const auto w = std::make_shared<waited>();
    std::thread([w, why] {
        save_disks(why);
        const std::lock_guard<std::mutex> hold(w->lock);
        w->saved = true;
        w->done.notify_all();
    }).detach();
    std::unique_lock<std::mutex> hold(w->lock);
    if (!w->done.wait_for(hold, std::chrono::milliseconds(ms), [&] { return w->saved; }))
        std::fprintf(stderr, "[gui] %s: the disks were not saved within %u ms\n", why, ms);
}

#if defined(_WIN32) || defined(__ANDROID__)
void start() {}
#else
namespace {
// A window that has not left its loop by then stands still: a core opening, or a display gone under it (Gamescope's Vulkan layer
// never came back from a present). What the app keeps is written as it changes, the disks saved again here, and leaving Steam's
// Game Mode altogether kills what is left after 5 s: so it ends before that.
constexpr auto save_again = std::chrono::seconds(2);
constexpr u32 rounds_to_leave = 2;
int wake[2]{-1, -1};

// Only what a handler may do: a byte to the thread below.
void on_signal(int number) {
    const int kept = errno;
    const char byte = static_cast<char>(number);
    [[maybe_unused]] const ssize_t put = ::write(wake[1], &byte, 1);
    errno = kept;
}

void watch() {
    char number{};
    for (;;) {
        const ssize_t got = ::read(wake[0], &number, 1);
        if (got < 0 && errno == EINTR) continue;
        if (got != 1) return;
        char why[64];
        std::snprintf(why, sizeof why, "told to end (signal %d)", number);
        save_disks(why);
        told_to_end.store(true, std::memory_order_release);
        SDL_Event quit{};
        quit.type = SDL_EVENT_QUIT;
        SDL_PushEvent(&quit);
        // Its window's loop may be stuck for ever, too (the compositor gone before the signal).
        for (u32 round = 0; round < rounds_to_leave && !leaving_in_order.load(std::memory_order_acquire); ++round) {
            const auto until = std::chrono::steady_clock::now() + save_again;
            while (!leaving_in_order.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < until)
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            if (!leaving_in_order.load(std::memory_order_acquire)) save_disks("the window has not ended yet");
        }
        if (leaving_in_order.load(std::memory_order_acquire)) continue;
        std::fprintf(stderr, "[gui] the window did not end in 4 s: leaving at once\n");
        std::fflush(stdout);
        std::fflush(stderr);
        ::_exit(1);
    }
}
}

void start() {
    if (wake[0] >= 0 || ::pipe(wake)) return;
    for (const int fd : wake) ::fcntl(fd, F_SETFD, FD_CLOEXEC);
    ::fcntl(wake[1], F_SETFL, O_NONBLOCK);
    std::thread(watch).detach();
    struct sigaction action{};
    action.sa_handler = on_signal;
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    for (const int number : {SIGTERM, SIGHUP, SIGINT}) {
        struct sigaction had{};
        // (Ignored stays ignored: nohup's SIGHUP.)
        if (!::sigaction(number, nullptr, &had) && had.sa_handler == SIG_DFL) ::sigaction(number, &action, nullptr);
    }
}
#endif
}
