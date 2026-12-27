#include "live_pads.h"
#include "app_settings.h"
#include <algorithm>
#include <cmath>
#include <cstdlib>
#if defined(__linux__) && !defined(__ANDROID__)
#include <condition_variable>
#include <string>
#include <thread>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <unistd.h>
#endif

namespace live_pads {
bool held(const button &b) { return b.otherwise || SDL_GetGamepadButton(b.pad, b.which); }

void apply(const axis &a) {
    const auto read = [&](int which) { return SDL_GetGamepadAxis(a.pad, static_cast<SDL_GamepadAxis>(which)) / 32767.0f; };
    float v = read(a.which);
    if (!a.one_sided && a.other >= 0 && a.skip > 0.0f) {
        const float w = read(a.other), length = std::sqrt(v * v + w * w);
        const float reach = AppSettings::dead_zone_reach(length, a.skip);
        v = reach > 0.0f ? v * reach / length : 0.0f;
    }
    if (a.inverted) v = -v;
    u32 moved;
    if (a.one_sided) {
        if (a.full) v = (v + 1.0f) * 0.5f;
        v = std::clamp(v, 0.0f, 1.0f);
        if (a.skip > 0.0f) v = AppSettings::dead_zone_reach(v, a.skip);
        moved = a.low + static_cast<u32>(v * a.span);
    } else moved = a.low + static_cast<u32>((std::clamp(v, -1.0f, 1.0f) * 0.5f + 0.5f) * a.span);
    const auto from_rest = [&](u32 value) { return std::abs(static_cast<int>(value) - static_cast<int>(a.rest)); };
    a.to->physical_value = from_rest(moved) > from_rest(a.base) ? moved : a.base;
    const u32 value = a.to->virtual_active ? a.to->virtual_value : a.to->physical_value;
    a.to->value = !a.flipped || value == 0x8000u ? value : 0xFFFFu - value;
}

namespace {
struct shared {
    std::mutex lock;
    std::vector<port> live;
    u32 changes{}; // of the pads in it
#if defined(__linux__) && !defined(__ANDROID__)
    std::condition_variable wake;
    bool running{};
#endif
};
// (Never destroyed: the thread waits at it as the program ends.)
shared &now = *new shared;
}

std::unique_lock<std::mutex> hold() { return std::unique_lock(now.lock); }

#if defined(__linux__) && !defined(__ANDROID__)
namespace {
void apply_all() {
    for (const port &p : now.live) {
        for (const button &b : p.buttons) b.to->physical_state = held(b);
        for (const button &b : p.buttons) {
            const u32 state = b.to->physical_state | b.to->virtual_state;
            b.to->state = b.opposite && (b.opposite->physical_state | b.opposite->virtual_state) ? 0 : state;
        }
        for (const axis &a : p.axes) apply(a);
    }
}

// The devices behind the pads, opened a second time: each open file gets all a device sends, so these only say when.
// They are opened after SDL's, and the kernel serves the older first: SDL's has what woke this thread.
struct device {
    SDL_Gamepad *pad;
    int fd;
};

void run() {
    pthread_setname_np(pthread_self(), "pads");
    std::vector<device> devices;
    std::vector<pollfd> waits;
    u32 seen = 0;
    bool all_there = true;
    for (;;) {
        {
            std::unique_lock guard(now.lock);
            now.wake.wait(guard, [] { return !now.live.empty(); });
            if (seen != now.changes) {
                seen = now.changes;
                for (const device &d : devices)
                    if (d.fd >= 0) close(d.fd);
                devices.clear();
                const auto add = [&](SDL_Gamepad *pad) {
                    if (std::ranges::any_of(devices, [&](const device &d) { return d.pad == pad; })) return;
                    const char *path = SDL_GetGamepadPath(pad);
                    devices.push_back({pad, path && path[0] == '/' ? open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC) : -1});
                };
                for (const port &p : now.live) {
                    for (const button &b : p.buttons) add(b.pad);
                    for (const axis &a : p.axes) add(a.pad);
                }
                waits.clear();
                all_there = true;
                for (const device &d : devices) {
                    if (d.fd >= 0) waits.push_back({d.fd, POLLIN, 0});
                    else all_there = false;
                }
            }
        }
        // A pad with no file of its own to wait at is read every 4 ms, about as often as pads send.
        const int woken = poll(waits.data(), waits.size(), all_there ? 100 : 4);
        if (woken < 0) SDL_DelayNS(4'000'000);
        bool gone = false;
        for (pollfd &w : waits) {
            char sent[4096];
            if (w.revents & POLLIN)
                while (read(w.fd, sent, sizeof sent) == static_cast<ssize_t>(sizeof sent)) {}
            gone |= (w.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
        }
        if (gone) SDL_DelayNS(4'000'000); // until the loop hears of it (close_pad)
        if (woken <= 0 && all_there) continue;
        SDL_UpdateGamepads();
        const std::lock_guard guard(now.lock);
        apply_all();
    }
}

bool same_pads(const std::vector<port> &a, const std::vector<port> &b) {
    const auto all = [](const std::vector<port> &ports) {
        std::vector<SDL_Gamepad *> pads;
        const auto add = [&](SDL_Gamepad *pad) { if (std::ranges::find(pads, pad) == pads.end()) pads.push_back(pad); };
        for (const port &p : ports) {
            for (const button &one : p.buttons) add(one.pad);
            for (const axis &one : p.axes) add(one.pad);
        }
        return pads;
    };
    return all(a) == all(b);
}
}

void publish(std::vector<port> &ports) {
    if (!same_pads(now.live, ports)) ++now.changes;
    const bool woke = now.live.empty() && !ports.empty();
    now.live.swap(ports);
    if (!woke) return;
    if (!now.running) now.running = true, std::thread(run).detach();
    now.wake.notify_one();
}

void clear() {
    const std::lock_guard guard(now.lock);
    now.live.clear();
    ++now.changes;
}
#else
void publish(std::vector<port> &) {}
void clear() {}
#endif
}
