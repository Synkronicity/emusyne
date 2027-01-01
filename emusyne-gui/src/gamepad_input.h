#pragma once
#include <SDL3/SDL.h>
#include <string>
#include <string_view>
#include <vector>
#include "helpers/int.h"

namespace gp {
    void init();
    void handle_event(const SDL_Event &e);
    void new_frame();
    void shutdown();

    i32 count();
    inline bool any() { return count() > 0; }
    const char *name();
    const char *name_idx(i32 pad);
    bool deck_controls_idx(i32 pad); // a Steam Deck's own controls, also behind the virtual controller Steam puts in their place
    // SDL_RumbleGamepad: the low- and high-frequency motors; a duration of 0 runs them until the
    // next call.
    void rumble(i32 pad, f32 low, f32 high, u32 duration_ms);
    // On a Steam Deck's own controller SDL's rumble is the firmware's: about as strong at a quarter
    // command as at full, starting and stopping at once. Each motor is a spinning weight: its command is
    // the speed it heads for, reached with the motor's inertia, and it kicks once a turn, more often and
    // harder the faster it turns.
    bool deck_rumble_available();
    void set_deck_rumble(bool simulated);

    bool button_idx(i32 pad, i32 sdl_button);
    bool button_pressed_idx(i32 pad, i32 sdl_button);
    bool button_for_game(i32 pad, i32 sdl_button);
    void set_menu_chord(bool on);
    bool waits_for_chord(i32 sdl_button); // Back and Start, where the two together open the menu
    SDL_Gamepad *handle(i32 pad);
    // Steam Deck under Steam Input: the virtual pad shows no rear buttons.
    bool rear_buttons_held();
    bool mark_button_held();
    bool stats_button_held();
    f32 axis_idx(i32 pad, i32 sdl_axis);

    bool button_idx(i32 sdl_button);
    bool button_pressed_idx(i32 sdl_button);
    f32 axis_idx(i32 sdl_axis);

    // Every host controller SDL sees, by an identity settings keep: a gamepad (SDL has a mapping for it: read through
    // the pads above) or a raw joystick (a flight stick, pedals, a wheel: its own axes, buttons and hats). The list is
    // made again when one comes or goes, and devices_revision() counts those changes.
    struct device_info {
        std::string guid; // SDL's joystick GUID as text
        i32 ordinal{};    // its place among the connected devices with this GUID, in the order SDL numbered them
        std::string name;
        i32 pad{-1};      // a gamepad's pad index, -1 for a raw joystick
        i32 axes{}, buttons{}, hats{};
    };
    i32 device_count();
    const device_info &device(i32 index);
    u32 devices_revision();
    i32 find_device(std::string_view guid, i32 ordinal); // -1: not connected
    i32 device_for_pad(i32 pad);
    // A raw joystick's controls, by its device index; a gamepad or a missing device reads at rest. Axes read -1..1.
    f32 joy_axis(i32 device, i32 axis);
    bool joy_button(i32 device, i32 button);
    bool joy_button_pressed(i32 device, i32 button);
    u8 joy_hat(i32 device, i32 hat); // SDL_HAT_* bits
    u8 joy_hat_pressed(i32 device, i32 hat); // the directions that came on this frame

    // An input a binder waits for: a button just pressed, a hat just pushed, or an axis moved well away from where
    // it was when the wait began (pedals and throttles rest at an end, not at 0). `fresh`: the wait begins now.
    struct captured_input {
        enum kind_t : u8 { none, pad_button, pad_axis, joy_button, joy_axis, joy_hat } kind{none};
        i32 device{-1};
        i32 pad{-1};
        i32 index{-1};     // the button, axis or hat
        bool positive{true}; // an axis's way from its rest
        f32 rest{};        // an axis's position when the wait began
        u8 hat{};          // a hat's direction (SDL_HAT_*)
    };
    captured_input capture(bool fresh);
    std::vector<captured_input> capture_all(bool fresh); // every one this frame, the buttons and hats first
}
