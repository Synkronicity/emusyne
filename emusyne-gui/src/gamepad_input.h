#pragma once
#include <SDL3/SDL.h>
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
    // Steam Deck under Steam Input: the virtual pad shows no rear buttons.
    bool rear_buttons_held();
    bool mark_button_held();
    bool stats_button_held();
    bool capture_button_held(); // L4
    f32 axis_idx(i32 pad, i32 sdl_axis);

    bool button_idx(i32 sdl_button);
    bool button_pressed_idx(i32 sdl_button);
    f32 axis_idx(i32 sdl_axis);

    i32 captured_button();
    bool captured_axis(i32 &axis_out, bool &positive_out);
}
