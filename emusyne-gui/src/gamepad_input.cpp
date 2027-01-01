#include "gamepad_input.h"
#include "live_pads.h"
#include <algorithm>
#include <vector>
#if defined(__linux__)
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <fcntl.h>
#include <unistd.h>
#include <linux/hidraw.h>
#include <sys/ioctl.h>
#endif

namespace {
    constexpr i32 NB = 32;
    constexpr i32 NA = 8;
    constexpr i32 MAXPADS = 8;
    constexpr f32 CAP_THRESH = 0.6f;

    struct Pad { SDL_JoystickID id; SDL_Gamepad *h; };
    std::vector<Pad> pads;

    bool cur_btn[MAXPADS][NB] = {}, prev_btn[MAXPADS][NB] = {};
    constexpr Uint64 chord_window_ns = 100'000'000;
    struct chord_state {
        Uint64 down_at[2] = {~static_cast<Uint64>(0), ~static_cast<Uint64>(0)}, up_at[2] = {};
        bool latched = false;
    };
    chord_state chords[MAXPADS];
    bool menu_chord = false;

    SDL_Gamepad *pad_h(i32 p) { return (p >= 0 && p < static_cast<i32>(pads.size())) ? pads[p].h : nullptr; }
    SDL_Gamepad *pad0() { return pad_h(0); }

    // A joystick SDL has no gamepad mapping for, read raw: its buttons and hats as this frame and the last saw them.
    struct Joy {
        SDL_JoystickID id;
        SDL_Joystick *h;
        std::vector<u8> cur_btn, prev_btn, cur_hat, prev_hat;
    };
    std::vector<Joy> joys;

    struct device_entry {
        gp::device_info info;
        SDL_JoystickID id{};
        i32 joy{-1}; // its place in joys, -1 for a gamepad
    };
    std::vector<device_entry> devices;
    u32 devices_rev = 1;

    std::string guid_text(SDL_JoystickID id) {
        char text[64]{};
        SDL_GUIDToString(SDL_GetJoystickGUIDForID(id), text, static_cast<int>(sizeof text));
        return text;
    }

    // The device list, in the order SDL numbered the devices, each with its place among those with its GUID.
    void rebuild_devices() {
        devices.clear();
        for (size_t p = 0; p < pads.size(); ++p) {
            device_entry e;
            e.id = pads[p].id;
            const char *n = SDL_GetGamepadName(pads[p].h);
            e.info.name = n ? n : "Gamepad";
            e.info.pad = static_cast<i32>(p);
            e.info.axes = SDL_GAMEPAD_AXIS_COUNT;
            e.info.buttons = SDL_GAMEPAD_BUTTON_COUNT;
            devices.push_back(std::move(e));
        }
        for (size_t j = 0; j < joys.size(); ++j) {
            device_entry e;
            e.id = joys[j].id;
            const char *n = SDL_GetJoystickName(joys[j].h);
            e.info.name = n ? n : "Joystick";
            e.joy = static_cast<i32>(j);
            e.info.axes = std::max(SDL_GetNumJoystickAxes(joys[j].h), 0);
            e.info.buttons = std::max(SDL_GetNumJoystickButtons(joys[j].h), 0);
            e.info.hats = std::max(SDL_GetNumJoystickHats(joys[j].h), 0);
            devices.push_back(std::move(e));
        }
        std::sort(devices.begin(), devices.end(), [](const device_entry &a, const device_entry &b) { return a.id < b.id; });
        for (size_t d = 0; d < devices.size(); ++d) {
            devices[d].info.guid = guid_text(devices[d].id);
            for (size_t e = 0; e < d; ++e)
                if (devices[e].info.guid == devices[d].info.guid) ++devices[d].info.ordinal;
        }
        if (++devices_rev == 0) devices_rev = 1;
    }

    void size_joy(Joy &j) {
        j.cur_btn.assign(static_cast<size_t>(std::max(SDL_GetNumJoystickButtons(j.h), 0)), 0);
        j.prev_btn = j.cur_btn;
        j.cur_hat.assign(static_cast<size_t>(std::max(SDL_GetNumJoystickHats(j.h), 0)), 0);
        j.prev_hat = j.cur_hat;
    }
    bool close_joy_only(SDL_JoystickID id) {
        for (size_t i = 0; i < joys.size(); i++)
            if (joys[i].id == id) { SDL_CloseJoystick(joys[i].h); joys.erase(joys.begin() + static_cast<std::ptrdiff_t>(i)); return true; }
        return false;
    }
    void open_joy(SDL_JoystickID id) {
        if (SDL_IsGamepad(id)) return;
        for (auto &p : pads) if (p.id == id) return;
        for (auto &j : joys) if (j.id == id) return;
        SDL_Joystick *h = SDL_OpenJoystick(id);
        if (!h) return;
        joys.push_back({id, h, {}, {}, {}, {}});
        size_joy(joys.back());
        rebuild_devices();
    }
    void close_joy(SDL_JoystickID id) {
        if (close_joy_only(id)) rebuild_devices();
    }

    void open_pad(SDL_JoystickID id) {
        for (auto &p : pads) if (p.id == id) return;
        // A joystick SDL has just found a mapping for becomes a gamepad.
        close_joy_only(id);
        SDL_Gamepad *h = SDL_OpenGamepad(id);
        if (h) pads.push_back({id, h});
        rebuild_devices();
    }
    void close_pad(SDL_JoystickID id) {
        for (size_t i = 0; i < pads.size(); i++)
            if (pads[i].id == id) {
                live_pads::clear();
                SDL_CloseGamepad(pads[i].h);
                pads.erase(pads.begin() + static_cast<std::ptrdiff_t>(i));
                rebuild_devices();
                return;
            }
    }

    const Joy *joy_of(i32 device) {
        if (device < 0 || device >= static_cast<i32>(devices.size()) || devices[device].joy < 0) return nullptr;
        return &joys[static_cast<size_t>(devices[device].joy)];
    }
}

namespace gp {

void init() {
    i32 n = 0;
    SDL_JoystickID *ids = SDL_GetGamepads(&n);
    if (ids) { for (i32 i = 0; i < n; i++) open_pad(ids[i]); SDL_free(ids); }
    ids = SDL_GetJoysticks(&n);
    if (ids) { for (i32 i = 0; i < n; i++) open_joy(ids[i]); SDL_free(ids); }
}

void handle_event(const SDL_Event &e) {
    if (e.type == SDL_EVENT_GAMEPAD_ADDED) open_pad(e.gdevice.which);
    else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) close_pad(e.gdevice.which);
    else if (e.type == SDL_EVENT_JOYSTICK_ADDED) open_joy(e.jdevice.which);
    else if (e.type == SDL_EVENT_JOYSTICK_REMOVED) close_joy(e.jdevice.which);
}

void shutdown() {
    live_pads::clear();
    for (auto &p : pads) SDL_CloseGamepad(p.h);
    pads.clear();
    for (auto &j : joys) SDL_CloseJoystick(j.h);
    joys.clear();
    rebuild_devices();
}

i32 count() { return static_cast<i32>(pads.size()); }

const char *name() {
    SDL_Gamepad *h = pad0();
    const char *n = h ? SDL_GetGamepadName(h) : nullptr;
    return n ? n : "";
}

const char *name_idx(i32 p) {
    SDL_Gamepad *h = pad_h(p);
    const char *n = h ? SDL_GetGamepadName(h) : nullptr;
    return n ? n : "";
}

bool deck_controls_idx(i32 p) { // (SDL has the real controller's numbers from Steam)
    SDL_Gamepad *h = pad_h(p);
    return h && SDL_GetGamepadVendor(h) == 0x28DE && SDL_GetGamepadProduct(h) == 0x1205;
}

#if defined(__linux__)
// The Steam Deck's controller interface: the device's input2.
static i32 open_deck_controller(i32 flags) {
    std::error_code ec;
    for (const auto &entry : std::filesystem::directory_iterator("/sys/class/hidraw", ec)) {
        std::ifstream uevent(entry.path() / "device" / "uevent");
        const std::string text((std::istreambuf_iterator<char>(uevent)), std::istreambuf_iterator<char>());
        if (text.find("HID_ID=0003:000028DE:00001205") == std::string::npos || text.find("/input2") == std::string::npos) continue;
        return open(("/dev/" + entry.path().filename().string()).c_str(), flags | O_NONBLOCK | O_CLOEXEC);
    }
    return -1;
}

// The Deck's haptics take single pulses, ID_TRIGGER_HAPTIC_PULSE, a feature report: a pad, the
// pulse's length, and a gain in dB, which doubles the kick every 6 dB from about -12, barely felt,
// to +6, the strongest.
namespace {
struct deck_motors {
    struct motor {
        u8 pad; // the pulse command's pad: 1 left, 0 right
        f64 turns_a_second;
        f64 spin_up_s, spin_down_s;
        f64 top_db;
        f64 speed{}, turn{};
    };
    motor low{1, 42.0, 0.09, 0.20, 6.0}, high{0, 95.0, 0.05, 0.11, 4.0};
    static constexpr f64 curve = 0.75;
    static constexpr f64 stall = 0.06;
    static constexpr f64 least_db = -16.0;
    static constexpr u32 pulse_us = 2500;
    i32 fd{-1};
    std::mutex lock;
    std::condition_variable wake;
    f32 want_low{}, want_high{};
    std::chrono::steady_clock::time_point until{};
    bool running{};

    void kick(const motor &m) {
        const f64 db = m.top_db + 20.0 * curve * std::log10(std::max(m.speed, 1e-3));
        if (db < least_db) return;
        u8 report[65] = {0, 0x8f, 9, m.pad};
        const i32 gain = i32(std::lround(db));
        report[4] = pulse_us & 0xff; report[5] = pulse_us >> 8; // on, microseconds
        report[6] = 1000 & 0xff; report[7] = 1000 >> 8; // off
        report[8] = 1; // one pulse
        report[10] = static_cast<u8>(gain & 0xff); report[11] = static_cast<u8>((gain >> 8) & 0xff);
        if (ioctl(fd, HIDIOCSFEATURE(sizeof report), report) < 0 && errno == ENODEV) { close(fd); fd = -1; }
    }
    void step(motor &m, f64 command, f64 dt) {
        const f64 target = command < stall ? 0.0 : std::min(command, 1.0);
        m.speed += (target - m.speed) * (1.0 - std::exp(-dt / (target > m.speed ? m.spin_up_s : m.spin_down_s)));
        m.turn += m.turns_a_second * m.speed * dt;
        if (m.turn >= 1.0) {
            m.turn -= std::floor(m.turn);
            kick(m);
        }
    }
    void run() {
        auto last = std::chrono::steady_clock::now();
        for (;;) {
            f32 l, h;
            {
                std::unique_lock guard(lock);
                if (want_low < stall && want_high < stall && low.speed < 0.02 && high.speed < 0.02) {
                    low.speed = high.speed = low.turn = high.turn = 0.0;
                    wake.wait(guard, [&] { return want_low >= stall || want_high >= stall; });
                    last = std::chrono::steady_clock::now();
                }
                if (until != std::chrono::steady_clock::time_point{} && std::chrono::steady_clock::now() >= until)
                    want_low = want_high = 0.0f;
                l = want_low; h = want_high;
            }
            const auto now = std::chrono::steady_clock::now();
            const f64 dt = std::min(std::chrono::duration<f64>(now - last).count(), 0.05);
            last = now;
            if (fd >= 0) { step(low, l, dt); step(high, h, dt); }
            else { std::lock_guard guard(lock); want_low = want_high = 0.0f; low.speed = high.speed = 0.0; }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    void command(f32 l, f32 h, u32 duration_ms) {
        {
            std::lock_guard guard(lock);
            if (fd < 0) fd = open_deck_controller(O_RDWR);
            want_low = l; want_high = h;
            until = duration_ms ? std::chrono::steady_clock::now() + std::chrono::milliseconds(duration_ms)
                                : std::chrono::steady_clock::time_point{};
            if (!running && fd >= 0) { running = true; std::thread([this] { run(); }).detach(); }
        }
        wake.notify_one();
    }
};
deck_motors &motors() { static deck_motors *const made = new deck_motors; return *made; }
std::atomic<bool> deck_rumble_simulated{false};
}

bool deck_rumble_available() {
    static const bool here = [] { const i32 fd = open_deck_controller(O_RDWR); if (fd >= 0) close(fd); return fd >= 0; }();
    return here;
}
void set_deck_rumble(bool simulated) {
    simulated = simulated && deck_rumble_available();
    if (deck_rumble_simulated.exchange(simulated) == simulated) return;
    if (!simulated) motors().command(0, 0, 0);
    else if (SDL_Gamepad *h = pad_h(0)) SDL_RumbleGamepad(h, 0, 0, 0);
}
#else
bool deck_rumble_available() { return false; }
void set_deck_rumble(bool) {}
#endif

void rumble(i32 pad, f32 low, f32 high, u32 duration_ms) {
#if defined(__linux__)
    if (pad == 0 && deck_rumble_simulated.load(std::memory_order_relaxed)) {
        motors().command(low, high, duration_ms);
        return;
    }
#endif
    SDL_Gamepad *h = pad_h(pad);
    if (!h) return;
    const auto amplitude = [](f32 power) {
        if (power < 0.0f) power = 0.0f; else if (power > 1.0f) power = 1.0f;
        return static_cast<Uint16>(power * 65535.0f);
    };
    SDL_RumbleGamepad(h, amplitude(low), amplitude(high), duration_ms);
}

void new_frame() {
    for (Joy &j : joys) {
        j.prev_btn.swap(j.cur_btn);
        for (size_t b = 0; b < j.cur_btn.size(); ++b) j.cur_btn[b] = SDL_GetJoystickButton(j.h, static_cast<int>(b)) ? 1 : 0;
        j.prev_hat.swap(j.cur_hat);
        for (size_t h = 0; h < j.cur_hat.size(); ++h) j.cur_hat[h] = SDL_GetJoystickHat(j.h, static_cast<int>(h));
    }
    for (i32 p = 0; p < MAXPADS; p++) {
        SDL_Gamepad *h = pad_h(p);
        for (i32 b = 0; b < NB; b++) {
            prev_btn[p][b] = cur_btn[p][b];
            cur_btn[p][b] = h && SDL_GetGamepadButton(h, static_cast<SDL_GamepadButton>(b));
        }
        if (!menu_chord) continue;
        chord_state &chord = chords[p];
        const Uint64 now = SDL_GetTicksNS();
        const i32 pair[2] = {SDL_GAMEPAD_BUTTON_BACK, SDL_GAMEPAD_BUTTON_START};
        for (i32 n = 0; n < 2; n++) {
            if (cur_btn[p][pair[n]] && !prev_btn[p][pair[n]]) chord.down_at[n] = now;
            if (!cur_btn[p][pair[n]] && prev_btn[p][pair[n]]) chord.up_at[n] = now;
        }
        if (cur_btn[p][pair[0]] && cur_btn[p][pair[1]]) chord.latched = true;
        else if (!cur_btn[p][pair[0]] && !cur_btn[p][pair[1]]) chord.latched = false;
        if (chord.latched) chord.down_at[0] = chord.down_at[1] = ~static_cast<Uint64>(0);
    }
}

void set_menu_chord(bool on) { menu_chord = on; }
bool waits_for_chord(i32 b) { return menu_chord && (b == SDL_GAMEPAD_BUTTON_BACK || b == SDL_GAMEPAD_BUTTON_START); }
SDL_Gamepad *handle(i32 pad) { return pad_h(pad); }

bool button_for_game(i32 pad, i32 b) {
    if (!waits_for_chord(b)) return button_idx(pad, b);
    if (pad < 0 || pad >= MAXPADS) return false;
    const chord_state &chord = chords[pad];
    const i32 n = b == SDL_GAMEPAD_BUTTON_START;
    const Uint64 now = SDL_GetTicksNS(), seen = now > chord_window_ns ? now - chord_window_ns : 0;
    return chord.down_at[n] <= seen && (cur_btn[pad][b] || seen < chord.up_at[n]);
}

bool button_idx(i32 pad, i32 b) {
    return pad >= 0 && pad < MAXPADS && b >= 0 && b < NB && cur_btn[pad][b];
}
bool button_pressed_idx(i32 pad, i32 b) {
    return pad >= 0 && pad < MAXPADS && b >= 0 && b < NB && cur_btn[pad][b] && !prev_btn[pad][b];
}
#if defined(__linux__)
// A Steam Deck's controller reports: 64 bytes, read beside Steam, which goes on owning the device:
// the report's version and type, its packet number, then its buttons as a little-endian word from
// byte 8. L4 is bit 41, R4 bit 42, L5 bit 15 and R5 bit 16 of that word. The controller interface
// is the device's input2.
enum : u32 { deck_l4 = 1u << 0, deck_r4 = 1u << 1, deck_r5 = 1u << 2, deck_l5 = 1u << 3 };
static u32 deck_rear_buttons() {
    static i32 fd = -2;
    static u32 held = 0;
    if (fd == -2) {
        fd = open_deck_controller(O_RDONLY);
    }
    if (fd < 0) return 0;
    u8 report[64];
    for (;;) {
        const ssize_t got = read(fd, report, sizeof(report));
        if (got < 0 && errno == EAGAIN) break;
        if (got <= 0) {
            close(fd);
            fd = -1;
            return held = 0;
        }
        if (got < 16 || report[0] != 1 || report[2] != 9) continue;
        held = (report[13] & 1u << 1 ? deck_l4 : 0) | (report[13] & 1u << 2 ? deck_r4 : 0) |
               (report[10] & 1u << 0 ? deck_r5 : 0) | (report[9] & 1u << 7 ? deck_l5 : 0);
    }
    return held;
}
#else
enum : u32 { deck_l4 = 1u << 0, deck_r4 = 1u << 1, deck_r5 = 1u << 2, deck_l5 = 1u << 3 };
static u32 deck_rear_buttons() { return 0; }
#endif

bool rear_buttons_held() {
    for (i32 p = 0; p < count(); ++p)
        if (button_idx(p, SDL_GAMEPAD_BUTTON_LEFT_PADDLE1) && button_idx(p, SDL_GAMEPAD_BUTTON_RIGHT_PADDLE1)) return true;
    return (deck_rear_buttons() & (deck_l4 | deck_r4)) == (deck_l4 | deck_r4);
}

bool mark_button_held() {
    for (i32 p = 0; p < count(); ++p)
        if (button_idx(p, SDL_GAMEPAD_BUTTON_RIGHT_PADDLE2)) return true;
    return deck_rear_buttons() & deck_r5;
}

bool stats_button_held() {
    for (i32 p = 0; p < count(); ++p)
        if (button_idx(p, SDL_GAMEPAD_BUTTON_LEFT_PADDLE2)) return true;
    return deck_rear_buttons() & deck_l5;
}

f32 axis_idx(i32 pad, i32 a) {
    SDL_Gamepad *h = pad_h(pad);
    if (!h || a < 0 || a >= NA) return 0.0f;
    return SDL_GetGamepadAxis(h, static_cast<SDL_GamepadAxis>(a)) / 32767.0f; // -1..1 sticks, 0..1 triggers
}

bool button_idx(i32 b) { return button_idx(0, b); }
bool button_pressed_idx(i32 b) { return button_pressed_idx(0, b); }
f32 axis_idx(i32 a) { return axis_idx(0, a); }

i32 device_count() { return static_cast<i32>(devices.size()); }

const device_info &device(i32 index) {
    static const device_info none{};
    return index >= 0 && index < device_count() ? devices[static_cast<size_t>(index)].info : none;
}

u32 devices_revision() { return devices_rev; }

i32 find_device(std::string_view guid, i32 ordinal) {
    for (size_t d = 0; d < devices.size(); ++d)
        if (devices[d].info.ordinal == ordinal && devices[d].info.guid == guid) return static_cast<i32>(d);
    return -1;
}

i32 device_for_pad(i32 pad) {
    for (size_t d = 0; d < devices.size(); ++d)
        if (devices[d].info.pad == pad && pad >= 0) return static_cast<i32>(d);
    return -1;
}

f32 joy_axis(i32 device, i32 axis) {
    const Joy *j = joy_of(device);
    if (!j || axis < 0) return 0.0f;
    const f32 v = SDL_GetJoystickAxis(j->h, axis) / 32767.0f;
    return v < -1.0f ? -1.0f : v;
}

bool joy_button(i32 device, i32 button) {
    const Joy *j = joy_of(device);
    return j && button >= 0 && button < static_cast<i32>(j->cur_btn.size()) && j->cur_btn[static_cast<size_t>(button)];
}

bool joy_button_pressed(i32 device, i32 button) {
    const Joy *j = joy_of(device);
    if (!j || button < 0 || button >= static_cast<i32>(j->cur_btn.size())) return false;
    return j->cur_btn[static_cast<size_t>(button)] && !j->prev_btn[static_cast<size_t>(button)];
}

u8 joy_hat(i32 device, i32 hat) {
    const Joy *j = joy_of(device);
    return j && hat >= 0 && hat < static_cast<i32>(j->cur_hat.size()) ? j->cur_hat[static_cast<size_t>(hat)] : 0;
}

u8 joy_hat_pressed(i32 device, i32 hat) {
    const Joy *j = joy_of(device);
    if (!j || hat < 0 || hat >= static_cast<i32>(j->cur_hat.size())) return 0;
    return static_cast<u8>(j->cur_hat[static_cast<size_t>(hat)] & ~j->prev_hat[static_cast<size_t>(hat)]);
}

std::vector<captured_input> capture_all(bool fresh) {
    // Each device's axes where the wait began, taken again when the devices change.
    static std::vector<std::vector<f32>> rest;
    static u32 rest_rev = 0;
    const auto axis_value = [](const device_entry &e, i32 a) {
        return e.info.pad >= 0 ? axis_idx(e.info.pad, a) : joy_axis(static_cast<i32>(&e - devices.data()), a);
    };
    if (fresh || rest_rev != devices_rev) {
        rest.assign(devices.size(), {});
        for (size_t d = 0; d < devices.size(); ++d)
            for (i32 a = 0; a < devices[d].info.axes; ++a) rest[d].push_back(axis_value(devices[d], a));
        rest_rev = devices_rev;
    }
    std::vector<captured_input> all;
    for (size_t d = 0; d < devices.size(); ++d) {
        const device_entry &e = devices[d];
        captured_input got;
        got.device = static_cast<i32>(d);
        got.pad = e.info.pad;
        if (e.info.pad >= 0) {
            got.kind = captured_input::pad_button;
            for (got.index = 0; got.index < NB && e.info.pad < MAXPADS; ++got.index)
                if (cur_btn[e.info.pad][got.index] && !prev_btn[e.info.pad][got.index]) all.push_back(got);
            continue;
        }
        got.kind = captured_input::joy_button;
        for (got.index = 0; got.index < e.info.buttons; ++got.index)
            if (joy_button_pressed(got.device, got.index)) all.push_back(got);
        got.kind = captured_input::joy_hat;
        for (got.index = 0; got.index < e.info.hats; ++got.index)
            if (const u8 on = joy_hat_pressed(got.device, got.index)) {
                got.hat = on & SDL_HAT_UP ? SDL_HAT_UP : on & SDL_HAT_RIGHT ? SDL_HAT_RIGHT : on & SDL_HAT_DOWN ? SDL_HAT_DOWN : SDL_HAT_LEFT;
                all.push_back(got);
            }
    }
    for (size_t d = 0; d < devices.size() && d < rest.size(); ++d) {
        const device_entry &e = devices[d];
        for (i32 a = 0; a < e.info.axes && a < static_cast<i32>(rest[d].size()); ++a) {
            const f32 v = axis_value(e, a), from = rest[d][static_cast<size_t>(a)];
            if (v - from > CAP_THRESH || from - v > CAP_THRESH)
                all.push_back({.kind = e.info.pad >= 0 ? captured_input::pad_axis : captured_input::joy_axis,
                               .device = static_cast<i32>(d), .pad = e.info.pad, .index = a, .positive = v > from, .rest = from});
        }
    }
    return all;
}

captured_input capture(bool fresh) {
    const auto all = capture_all(fresh);
    return all.empty() ? captured_input{} : all.front();
}

} // namespace gp
