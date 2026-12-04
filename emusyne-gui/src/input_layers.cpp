#include "input_layers.h"

#include <algorithm>

#include <SDL3/SDL.h>

#include "app_settings.h"
#include "keymap_translate.h"
#include "helpers/hardware_catalog.h"

namespace input_layers {

const pad_place pad_places[pad_place_count] = {
    {"up", "D-pad up", SDL_GAMEPAD_BUTTON_DPAD_UP, -1},
    {"down", "D-pad down", SDL_GAMEPAD_BUTTON_DPAD_DOWN, -1},
    {"left", "D-pad left", SDL_GAMEPAD_BUTTON_DPAD_LEFT, -1},
    {"right", "D-pad right", SDL_GAMEPAD_BUTTON_DPAD_RIGHT, -1},
    {"south", "South (A, Cross)", SDL_GAMEPAD_BUTTON_SOUTH, -1},
    {"east", "East (B, Circle)", SDL_GAMEPAD_BUTTON_EAST, -1},
    {"west", "West (X, Square)", SDL_GAMEPAD_BUTTON_WEST, -1},
    {"north", "North (Y, Triangle)", SDL_GAMEPAD_BUTTON_NORTH, -1},
    {"left_shoulder", "Left bumper (LB, L1)", SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, -1},
    {"right_shoulder", "Right bumper (RB, R1)", SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, -1},
    {"left_trigger", "Left trigger (LT, L2)", -1, SDL_GAMEPAD_AXIS_LEFT_TRIGGER},
    {"right_trigger", "Right trigger (RT, R2)", -1, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER},
    {"start", "Start (Menu)", SDL_GAMEPAD_BUTTON_START, -1},
    {"back", "Back (View, Select)", SDL_GAMEPAD_BUTTON_BACK, -1},
    {"left_stick", "Left stick press (L3)", SDL_GAMEPAD_BUTTON_LEFT_STICK, -1},
    {"right_stick", "Right stick press (R3)", SDL_GAMEPAD_BUTTON_RIGHT_STICK, -1},
};

const key_place key_places[key_place_count] = {
    {"up", "Up arrow", ImGuiKey_UpArrow},
    {"down", "Down arrow", ImGuiKey_DownArrow},
    {"left", "Left arrow", ImGuiKey_LeftArrow},
    {"right", "Right arrow", ImGuiKey_RightArrow},
    {"z", "Z", ImGuiKey_Z},
    {"x", "X", ImGuiKey_X},
    {"c", "C", ImGuiKey_C},
    {"a", "A", ImGuiKey_A},
    {"s", "S", ImGuiKey_S},
    {"d", "D", ImGuiKey_D},
    {"q", "Q", ImGuiKey_Q},
    {"w", "W", ImGuiKey_W},
    {"1", "1", ImGuiKey_1},
    {"2", "2", ImGuiKey_2},
    {"enter", "Enter", ImGuiKey_Enter},
    {"tab", "Tab", ImGuiKey_Tab},
};

int pad_place_for_button(int sdl_button) {
    if (sdl_button < 0) return -1;
    for (int i = 0; i < pad_place_count; ++i)
        if (pad_places[i].button == sdl_button) return i;
    return -1;
}

int pad_place_for_axis(int sdl_axis) {
    if (sdl_axis < 0) return -1;
    for (int i = 0; i < pad_place_count; ++i)
        if (pad_places[i].axis == sdl_axis) return i;
    return -1;
}

int key_place_for(ImGuiKey key) {
    for (int i = 0; i < key_place_count; ++i)
        if (key_places[i].key == key) return i;
    return -1;
}

std::string pad_name(const Binding &b) {
    if (b.source == BindingSource::GamepadButton)
        if (const int place = pad_place_for_button(b.gamepad_btn); place >= 0) return pad_places[place].label;
    // A trigger pulled is its place; a stick's direction keeps its own name.
    if (b.source == BindingSource::GamepadAxis && b.axis_positive)
        if (const int place = pad_place_for_axis(b.gamepad_axis); place >= 0) return pad_places[place].label;
    return b.display_name();
}

std::string binding_name(const Binding &b) {
    if (b.is_none()) return "None";
    if (b.source == BindingSource::Keyboard)
        if (const int place = key_place_for(b.key); place >= 0) return key_places[place].label;
    if (b.source == BindingSource::GamepadButton || b.source == BindingSource::GamepadAxis) return pad_name(b);
    return b.display_name();
}

const char *source_label(source s) {
    switch (s) {
    case source::player: return "Player";
    case source::controller: return "This controller";
    case source::all_systems: return "All systems";
    case source::built_in: return "Default";
    default: return "";
    }
}

bool mappable(const hid_control_description &control) {
    if (control.kind != HCK_analog_axis) return true;
    return control.id.value.find("trigger") != std::string_view::npos &&
           jkey_for_hid_semantic(control.semantic_id.value) != JK_NONE;
}

// A trigger control's standard axis: the right one when its id says so.
static int trigger_axis_for(const hid_control_description &control) {
    return control.id.value.find("right") != std::string_view::npos ? SDL_GAMEPAD_AXIS_RIGHT_TRIGGER
                                                                    : SDL_GAMEPAD_AXIS_LEFT_TRIGGER;
}

// The layers from `first` down.
static resolved resolve_from(const AppSettings &settings, const char *core_key, jsm::systems system, int player,
                             std::string_view device_type, const hid_control_description &control, source first) {
    resolved r;
    const JKEYS semantic = jkey_for_hid_semantic(control.semantic_id.value);
    const bool axis = control.kind == HCK_analog_axis;
    const std::string_view id = control.id.value;

    // 1. The player's own, on this system: a common button's by its meaning, another's by its device type and id.
    if (first <= source::player && player >= 1 && player <= 4) {
        r.key = semantic != JK_NONE ? settings.get_input_kbd(core_key, player, semantic)
                                    : settings.get_input_control(core_key, player, device_type, id, false);
        if (!r.key.is_none()) r.key_from = source::player;
        // A trigger's pad binding on this layer is its axis binding, read by the axis's own number.
        if (!axis) {
            r.pad = semantic != JK_NONE ? settings.get_input_pad(core_key, player, semantic)
                                        : settings.get_input_control(core_key, player, device_type, id, true);
            if (!r.pad.is_none()) r.pad_from = source::player;
        }
    }
    // 2. The controller type's.
    if (first <= source::controller && !device_type.empty()) {
        if (r.key_from == source::none) {
            r.key = settings.get_type_binding(device_type, id, false);
            if (!r.key.is_none()) r.key_from = source::controller;
        }
        if (r.pad_from == source::none) {
            r.pad = settings.get_type_binding(device_type, id, true);
            if (!r.pad.is_none()) r.pad_from = source::controller;
        }
    }
    if (semantic == JK_NONE) return r;

    // 3 and 4. The built-in layout's places, as all systems' layer moves them. A trigger has no key of its own
    // there: the Xbox's triggers carry the shoulders' meanings with no shoulder buttons to show, and their keys
    // would be keys no setting showed.
    if (r.key_from == source::none && !axis) {
        const Binding built_in = settings.get_default_kbd(core_key, semantic);
        const int place = built_in.source == BindingSource::Keyboard ? key_place_for(built_in.key) : -1;
        if (first <= source::all_systems && place >= 0) {
            r.key = settings.get_generic_key(place);
            if (!r.key.is_none()) r.key_from = source::all_systems;
        }
        if (r.key_from == source::none && !built_in.is_none()) {
            r.key = built_in;
            r.key_from = source::built_in;
        }
    }
    if (r.pad_from == source::none) {
        const int button = axis ? -1 : jk_to_sdl_gp_button_sys(system, semantic);
        const int trigger = axis ? trigger_axis_for(control) : jk_to_sdl_gp_trigger_axis(semantic);
        const int place = button >= 0 ? pad_place_for_button(button) : pad_place_for_axis(trigger);
        if (first <= source::all_systems && place >= 0) {
            r.pad = settings.get_generic_pad(place);
            if (!r.pad.is_none()) r.pad_from = source::all_systems;
        }
        if (r.pad_from == source::none && (button >= 0 || trigger >= 0)) {
            if (button >= 0) r.pad = Binding::make_gamepad_button(button);
            else r.trigger_axis = trigger;
            r.pad_from = source::built_in;
        }
    }
    return r;
}

resolved resolve(const AppSettings &settings, const char *core_key, jsm::systems system, int player,
                 std::string_view device_type, const hid_control_description &control) {
    return resolve_from(settings, core_key, system, player, device_type, control,
                        player ? source::player : source::controller);
}

const device_interface_description *controller_interface(const device_type_description &type) {
    for (const device_interface_description &interface : type.interfaces)
        if (interface.kind == HID_CONTROLLER) return &interface;
    return nullptr;
}

std::vector<const device_type_description *> controller_types(const char *core_key) {
    std::vector<const device_type_description *> types;
    if (!core_key) return types;
    const hardware_catalog &catalog = get_hardware_catalog();
    const core_mode_description *mode = catalog.find_core_mode({core_key});
    const device_type_description *root = mode ? catalog.find_device_type(mode->root_device_type_id) : nullptr;
    if (!root) return types;
    const auto add = [&](const device_type_description *type) {
        if (type && controller_interface(*type) && std::find(types.begin(), types.end(), type) == types.end())
            types.push_back(type);
    };
    add(root);
    for (const device_port_description &port : root->ports)
        for (const attachment_compatibility &compatible : catalog.find_compatible_endpoints(port)) add(compatible.device);
    return types;
}

void clear_player_bindings(AppSettings &settings, const char *core_key, std::string_view device_type,
                           const hid_control_description &control, bool pad, int only_player) {
    const JKEYS semantic = jkey_for_hid_semantic(control.semantic_id.value);
    for (int player = 1; player <= 4; ++player) {
        if (only_player && player != only_player) continue;
        if (semantic == JK_NONE) {
            if (!settings.get_input_control(core_key, player, device_type, control.id.value, pad).is_none())
                settings.clear_input_control(core_key, player, device_type, control.id.value, pad);
        } else if (pad) {
            // A trigger's player binding is its axis's, which stays the full GUI's.
            if (control.kind != HCK_analog_axis && !settings.get_input_pad(core_key, player, semantic).is_none())
                settings.clear_input_pad(core_key, player, semantic);
        } else if (!settings.get_input_kbd(core_key, player, semantic).is_none()) {
            settings.clear_input_kbd(core_key, player, semantic);
        }
    }
}

} // namespace input_layers
