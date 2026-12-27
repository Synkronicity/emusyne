#pragma once
#include <SDL3/SDL.h>
#include <mutex>
#include <vector>
#include "helpers/physical_io.h"

// The host's pads, read as they send. The window's loop reads them once a refresh, so a press waited up to a refresh
// for a machine that asks its controller every few milliseconds. Here a thread sleeps until a pad has sent something
// and gives the machine's buttons and axes their new state at once.
//
// The loop still reads every input its own way at each refresh (keys, other devices, the settings), and hands over
// what of it a pad alone moves: which button or axis goes where, and what else holds it.
namespace live_pads {
#if defined(__linux__) && !defined(__ANDROID__)
constexpr bool available = true;
#else
constexpr bool available = false; // SDL's own thread or run loop reads the pads there
#endif

struct button {
    HID_digital_button *to{};
    SDL_Gamepad *pad{};
    SDL_GamepadButton which{SDL_GAMEPAD_BUTTON_INVALID};
    bool otherwise{};                   // held by a key
    const HID_digital_button *opposite{}; // the d-pad's other way, where both at once are let go
};

struct axis {
    HID_analog_axis *to{};
    SDL_Gamepad *pad{};
    int which{-1}, other{-1}; // the pad's axis; a stick's other one, -1 for a trigger
    float skip{};             // the game's own dead zone, which a push lands outside of
    bool one_sided{};         // rests at its low end
    bool full{};              // a device axis that presses it over its whole travel
    bool inverted{};          // read the other way round
    bool flipped{};           // given to the game the other way round (invert X, Y)
    u32 base{}, rest{}, low{};
    float span{};
};

struct port {
    std::vector<button> buttons;
    std::vector<axis> axes;
};

bool held(const button &b);
void apply(const axis &a);

// While held, the thread changes nothing: the loop reads the pads and hands over what it found.
[[nodiscard]] std::unique_lock<std::mutex> hold();
void publish(std::vector<port> &ports); // under hold(); takes them, and gives the last ones back for their memory
// Before a controller of the machine or a host pad goes away.
void clear();
}
