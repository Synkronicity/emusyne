#pragma once
// The settings the program reads as values. Each has one row: its name here (setting::perf_log), the ini's section and
// key, the kind of its text, and the value it has where the ini has none or a text that is no value. The ini keeps the
// text; AppSettings holds the values decoded from it, so a read (AppSettings::get) is one load from an array, and a
// name or a type that is wrong does not compile.

#include <bit>
#include <cstddef>
#include <string_view>
#include <type_traits>
#include "helpers/int.h"

enum class setting_kind : u8 {
    yes_no,   // a number, 0 for no
    yes_if_1, // "1" for yes, any other text for no
    whole,    // i32
    size,     // u32
    real,     // f32
    real_4,   // f32, written with four decimals
};

#define EMUSYNE_SETTINGS(row) \
    row(async_workers, "settings", "async_workers", whole, -1) \
    row(audio_output_rate, "settings", "audio_output_rate", size, 0) \
    row(audio_prime_padding, "settings", "audio_prime_padding", whole, 1) \
    row(capture_mouse_sens_pct, "settings", "capture_mouse_sens_pct", whole, 100) \
    row(deck_rumble, "settings", "deck_rumble", whole, 1) \
    row(ff_skip_render, "settings", "ff_skip_render", yes_no, false) \
    row(ff_speed, "settings", "ff_speed", whole, 800) \
    row(fps_camera_invert_y, "settings", "fps_camera_invert_y", yes_no, false) \
    row(fps_camera_look_sensitivity, "settings", "fps_camera_look_sensitivity", real, 1.0f) \
    row(fps_camera_move_speed, "settings", "fps_camera_move_speed", real, 3.0f) \
    row(fps_camera_pad_dead_zone, "settings", "fps_camera_pad_dead_zone", real, 0.15f) \
    row(fullscreen, "settings", "fullscreen", yes_no, false) \
    row(generic_button_winding, "settings", "generic_button_winding", whole, 0) \
    row(gpu_driver, "settings", "gpu_driver", whole, 0) \
    row(impossible_dpad_inputs, "settings", "impossible_dpad_inputs", yes_no, false) \
    row(inspector_memory, "settings", "inspector_memory", whole, 1) \
    row(kbm_rel_focusloss, "settings", "kbm_rel_focusloss", yes_no, true) \
    row(kbm_rel_inputtoggle, "settings", "kbm_rel_inputtoggle", yes_no, true) \
    row(kbm_rel_scrolllock, "settings", "kbm_rel_scrolllock", yes_no, true) \
    row(keep_running_with_menus, "settings", "keep_running_with_menus", yes_no, false) \
    row(lightgun_border, "settings", "lightgun_border", whole, 0) \
    row(mt_ui_split, "settings", "mt_ui_split", yes_no, true) \
    row(notify_updates, "settings", "notify_updates", yes_no, true) \
    row(notify_updates_asked, "settings", "notify_updates_asked", yes_no, false) \
    row(on_boot, "settings", "on_boot", whole, 0) \
    row(perf_average, "settings", "perf_average", whole, 3) \
    row(perf_graph, "settings", "perf_graph", whole, 0) \
    row(perf_log, "settings", "perf_log", whole, 1) \
    row(perf_numbers, "settings", "perf_numbers", whole, 1) \
    row(perf_overlay, "settings", "perf_overlay", whole, 0) \
    row(perf_overlay_shown, "settings", "perf_overlay_shown", yes_no, false) \
    row(persistent_store_sync_interval_ms, "settings", "persistent_store_sync_interval_ms", whole, 10000) \
    row(persistent_store_sync_on_pause, "settings", "persistent_store_sync_on_pause", yes_no, true) \
    row(picture_window, "settings", "picture_window", yes_no, false) \
    row(protect_x360_saves, "settings", "xbox360_protect_saves", yes_no, true) \
    row(recent_limit, "settings", "recent_limit", whole, 20) \
    row(restore_persistent_stores_from_state, "settings", "restore_persistent_stores_from_state", yes_if_1, false) \
    row(rtc_default_user, "settings", "rtc_default_user", yes_no, false) \
    row(show_media, "settings", "show_media", yes_no, true) \
    row(show_save_manager, "settings", "show_save_manager", yes_no, false) \
    row(show_virtual_controller, "settings", "show_virtual_controller", yes_no, true) \
    row(show_virtual_keyboard, "settings", "show_virtual_keyboard", yes_no, true) \
    row(snap_refresh, "settings", "snap_refresh", yes_no, false) \
    row(sram_in_saves_dir, "settings", "sram_in_saves_dir", yes_if_1, false) \
    row(states_in_saves_dir, "settings", "states_in_saves_dir", yes_if_1, false) \
    row(steel_battalion_guide_shown, "settings", "steel_battalion_guide_shown", yes_no, false) \
    row(steel_battalion_usb_raw_log, "settings", "steel_battalion_usb_raw_log", yes_no, false) \
    row(stick_as_dpad, "settings", "stick_as_dpad", yes_no, true) \
    row(trace_log, "settings", "trace_log", whole, 0) \
    row(ui_theme, "settings", "ui_theme", whole, 1) \
    row(virtual_scale, "settings", "virtual_scale", real_4, 0.70f) \
    row(xr_convergence, "settings", "xr_convergence", whole, 100) \
    row(xr_depth, "settings", "xr_depth", whole, 350) \
    row(xr_screen, "settings", "xr_screen", whole, 220)

enum class setting : u16 {
#define EMUSYNE_SETTING_NAME(name, section, key, kind, initial) name,
    EMUSYNE_SETTINGS(EMUSYNE_SETTING_NAME)
#undef EMUSYNE_SETTING_NAME
    count
};
inline constexpr size_t setting_count = static_cast<size_t>(setting::count);

template <setting_kind kind>
using setting_kind_type = std::conditional_t<kind == setting_kind::yes_no || kind == setting_kind::yes_if_1, bool,
        std::conditional_t<kind == setting_kind::whole, i32, std::conditional_t<kind == setting_kind::size, u32, f32>>>;

// A value as the array holds it, and back.
template <typename T>
constexpr u32 setting_bits(T value)
{
    if constexpr (std::is_same_v<T, bool>) return value ? 1u : 0u;
    else return std::bit_cast<u32>(value);
}
template <typename T>
constexpr T setting_from_bits(u32 bits)
{
    if constexpr (std::is_same_v<T, bool>) return bits != 0;
    else return std::bit_cast<T>(bits);
}

struct setting_row {
    std::string_view section, key;
    setting_kind kind;
    u32 initial; // setting_bits
};
inline constexpr setting_row setting_rows[] = {
#define EMUSYNE_SETTING_ROW(name, section, key, kind, initial) \
    {section, key, setting_kind::kind, setting_bits<setting_kind_type<setting_kind::kind>>(initial)},
    EMUSYNE_SETTINGS(EMUSYNE_SETTING_ROW)
#undef EMUSYNE_SETTING_ROW
};

template <setting id>
using setting_type = setting_kind_type<setting_rows[static_cast<size_t>(id)].kind>;

// One row for each section and key. The ini's names are lower case (mINI folds them), so the table's are too.
consteval bool setting_rows_are_good()
{
    for (size_t i = 0; i < setting_count; ++i) {
        for (const std::string_view name : {setting_rows[i].section, setting_rows[i].key}) {
            if (name.empty()) return false;
            for (const char c : name)
                if ((c >= 'A' && c <= 'Z') || c == ' ') return false;
        }
        for (size_t j = 0; j < i; ++j)
            if (setting_rows[i].section == setting_rows[j].section && setting_rows[i].key == setting_rows[j].key) return false;
    }
    return true;
}
static_assert(setting_rows_are_good(), "a setting's row is repeated, or its name is not lower case");
