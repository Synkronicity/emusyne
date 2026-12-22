#pragma once
// The hotkeys. Each has one row: its name here (hotkey::pause), which is its key in the ini's [hotkeys] too, the input
// it has until one is chosen, and whether an ini without it is given that input (the others stay out of the ini until
// one is chosen, and have none while they are). In the order a new ini has them.

#include <cstddef>
#include <string_view>
#include "helpers/int.h"
#include "keybinding.h"

#define EMUSYNE_HOTKEYS(row) \
    row(fast_forward, Keyboard, ImGuiKey_GraveAccent, true) \
    row(fast_forward_toggle, None, 0, false) \
    row(fullscreen, Keyboard, ImGuiKey_F11, true) \
    row(save_state, Keyboard, ImGuiKey_F5, true) \
    row(load_state, Keyboard, ImGuiKey_F7, true) \
    row(prev_slot, Keyboard, ImGuiKey_F6, true) \
    row(next_slot, Keyboard, ImGuiKey_F8, true) \
    row(screenshot, Keyboard, ImGuiKey_F12, true) \
    row(release_mouse_capture, Keyboard, ImGuiKey_ScrollLock, true) \
    row(begin_keyboard_capture, Keyboard, ImGuiKey_Enter, true) \
    row(toggle_input_capture, MouseButton, 3, true) \
    row(toggle_mouse_capture, None, 0, true) \
    row(pause, Keyboard, ImGuiKey_Space, true) \
    row(layout_cycle, None, 0, true) \
    row(layout_fav1, None, 0, true) \
    row(layout_fav2, None, 0, true) \
    row(recenter_head_tracking, None, 0, true) \
    row(console_menu, Keyboard, ImGuiKey_Escape, true) \
    row(perf_overlay, Keyboard, ImGuiKey_F10, true) \
    row(inspector_capture_1, None, 0, false) \
    row(inspector_capture_3, None, 0, false) \
    row(mic_toggle, None, 0, false) \
    row(push_to_talk, None, 0, false) \
    row(exit, None, 0, false) \
    row(lg_trigger, None, 0, false) \
    row(lg_start, None, 0, false) \
    row(lg_b, None, 0, false) \
    row(lg_reload, None, 0, false)

enum class hotkey : u8 {
#define EMUSYNE_HOTKEY_NAME(name, source, input, in_new_ini) name,
    EMUSYNE_HOTKEYS(EMUSYNE_HOTKEY_NAME)
#undef EMUSYNE_HOTKEY_NAME
    count
};
inline constexpr size_t hotkey_count = static_cast<size_t>(hotkey::count);

struct hotkey_row {
    std::string_view key;
    BindingSource source; // Keyboard, MouseButton or None
    int input;            // its ImGuiKey, or the mouse button
    bool in_new_ini;
};
inline constexpr hotkey_row hotkey_rows[] = {
#define EMUSYNE_HOTKEY_ROW(name, source, input, in_new_ini) {#name, BindingSource::source, input, in_new_ini},
    EMUSYNE_HOTKEYS(EMUSYNE_HOTKEY_ROW)
#undef EMUSYNE_HOTKEY_ROW
};
