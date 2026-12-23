#include "input_layers.h"

#include <algorithm>
#include <memory>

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

// The roles as the built-in layouts give them (keymap_translate.cpp dbcid_to_default): the face buttons a diamond, West Z and
// South X on the bottom row, North A and East S above; the bumpers Q and W; Start Enter, Back Tab. The owner, 2026-12-23: rows
// named by their keys read "X to X, A to A", meaningless; North, South, East and West are what they stand for.
const key_place key_places[key_place_count] = {
    {"up", "Up arrow", ImGuiKey_UpArrow, "D-pad up"},
    {"down", "Down arrow", ImGuiKey_DownArrow, "D-pad down"},
    {"left", "Left arrow", ImGuiKey_LeftArrow, "D-pad left"},
    {"right", "Right arrow", ImGuiKey_RightArrow, "D-pad right"},
    {"z", "Z", ImGuiKey_Z, "West (X, Square)"},
    {"x", "X", ImGuiKey_X, "South (A, Cross)"},
    {"c", "C", ImGuiKey_C, "Other button (C)"},
    {"a", "A", ImGuiKey_A, "North (Y, Triangle)"},
    {"s", "S", ImGuiKey_S, "East (B, Circle)"},
    {"d", "D", ImGuiKey_D, "Other button (D)"},
    {"q", "Q", ImGuiKey_Q, "Left bumper (LB, L1)"},
    {"w", "W", ImGuiKey_W, "Right bumper (RB, R1)"},
    {"1", "1", ImGuiKey_1, "Other button (1)"},
    {"2", "2", ImGuiKey_2, "Other button (2)"},
    {"enter", "Enter", ImGuiKey_Enter, "Start (Menu)"},
    {"tab", "Tab", ImGuiKey_Tab, "Back (View, Select)"},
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
    // A pad that names its device shows it in front.
    if (b.source == BindingSource::GamepadButton)
        if (const int place = pad_place_for_button(b.gamepad_btn); place >= 0) return b.device_label(pad_places[place].label);
    // A trigger pulled is its place; a stick's direction keeps its own name.
    if (b.source == BindingSource::GamepadAxis && b.axis_positive)
        if (const int place = pad_place_for_axis(b.gamepad_axis); place >= 0) return b.device_label(pad_places[place].label);
    return b.display_name();
}

std::string binding_name(const Binding &b) {
    if (b.is_none()) return "None";
    if (b.source == BindingSource::Keyboard)
        if (const int place = key_place_for(b.key); place >= 0) return key_places[place].label;
    if (b.source == BindingSource::GamepadButton || b.source == BindingSource::GamepadAxis) return pad_name(b);
    return b.display_name();
}

const char *source_label(source s, bool swapped, bool bound) {
    if (swapped) return bound ? "Swapped" : "Taken";
    return source_label(s);
}

const char *source_label(source s) {
    switch (s) {
    case source::player: return "Port";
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

// Whether two bindings are the same host input.
static bool same_input(const Binding &a, const Binding &b) { return a.same_input(b); }

// A binding the user set comes before a default. Each of n items has the user's binding (none: not set) and its
// default; an item whose default input another item's user binding took gets, in order, an input one of the set
// items gave up: its default, when no user binding and no other default still uses it. With none left it is
// unbound (taken). Set items and the defaults no one took stay as they are.
static void give_way(size_t n, const Binding *user, const Binding *fallback, Binding *out, bool *swapped) {
    const auto claimed = [&](const Binding &b) {
        for (size_t k = 0; k < n; ++k)
            if (same_input(user[k], b)) return true;
        return false;
    };
    std::vector<Binding> freed;
    for (size_t i = 0; i < n; ++i) {
        if (user[i].is_none() || fallback[i].is_none() || claimed(fallback[i])) continue;
        bool in_use = false;
        for (size_t k = 0; k < n && !in_use; ++k)
            in_use = k != i && user[k].is_none() && same_input(fallback[k], fallback[i]);
        bool listed = false;
        for (const Binding &f : freed) listed = listed || same_input(f, fallback[i]);
        if (!in_use && !listed) freed.push_back(fallback[i]);
    }
    size_t next = 0;
    for (size_t i = 0; i < n; ++i) {
        swapped[i] = false;
        if (!user[i].is_none()) {
            out[i] = user[i];
        } else if (!fallback[i].is_none() && claimed(fallback[i])) {
            out[i] = next < freed.size() ? freed[next++] : Binding{};
            swapped[i] = true;
        } else {
            out[i] = fallback[i];
        }
    }
}

// A place's own input: its button, or its trigger pulled.
static Binding place_default(bool pad, int place) {
    if (!pad) return Binding::make_keyboard(key_places[place].key);
    const pad_place &p = pad_places[place];
    return p.button >= 0 ? Binding::make_gamepad_button(p.button) : Binding::make_gamepad_axis(p.axis, true);
}

// All systems' layer with its swaps, made again when the settings change.
struct generic_layer {
    const AppSettings *settings{};
    u32 revision{};
    place_binding pad[pad_place_count], key[key_place_count];
};

static const generic_layer &generic(const AppSettings &settings) {
    thread_local generic_layer layer;
    if (layer.settings == &settings && layer.revision == settings.input_revision()) return layer;
    layer.settings = &settings;
    layer.revision = settings.input_revision();
    for (const bool pad : {true, false}) {
        constexpr int n = pad_place_count > key_place_count ? pad_place_count : key_place_count;
        const int count = pad ? pad_place_count : key_place_count;
        Binding user[n], fallback[n], out[n];
        bool swapped[n];
        for (int i = 0; i < count; ++i) {
            user[i] = pad ? settings.get_generic_pad(i) : settings.get_generic_key(i);
            fallback[i] = place_default(pad, i);
        }
        give_way(static_cast<size_t>(count), user, fallback, out, swapped);
        place_binding *places = pad ? layer.pad : layer.key;
        for (int i = 0; i < count; ++i) places[i] = {out[i], !user[i].is_none(), swapped[i]};
    }
    return layer;
}

place_binding generic_place(const AppSettings &settings, bool pad, int place) {
    if (place < 0 || place >= (pad ? pad_place_count : key_place_count)) return {};
    return pad ? generic(settings).pad[place] : generic(settings).key[place];
}

void set_generic(AppSettings &settings, bool pad, int place, const Binding &b) {
    const int count = pad ? pad_place_count : key_place_count;
    if (place < 0 || place >= count) return;
    if (same_input(b, place_default(pad, place))) {
        bool held = false;
        for (int k = 0; k < count && !held; ++k)
            held = k != place && same_input(pad ? settings.get_generic_pad(k) : settings.get_generic_key(k), b);
        if (!held) {
            pad ? settings.clear_generic_pad(place) : settings.clear_generic_key(place);
            return;
        }
    }
    pad ? settings.set_generic_pad(place, b) : settings.set_generic_key(place, b);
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
            const place_binding &p = generic(settings).key[place];
            if (p.set || p.swapped) {
                r.key = p.binding;
                r.key_from = r.key.is_none() ? source::none : source::all_systems;
                r.key_swapped = p.swapped;
            }
        }
        if (r.key_from == source::none && !r.key_swapped && !built_in.is_none()) {
            r.key = built_in;
            r.key_from = source::built_in;
        }
    }
    if (r.pad_from == source::none) {
        const int button = axis ? -1 : jk_to_sdl_gp_button_sys(system, semantic);
        const int trigger = axis ? trigger_axis_for(control) : jk_to_sdl_gp_trigger_axis(semantic);
        const int place = button >= 0 ? pad_place_for_button(button) : pad_place_for_axis(trigger);
        if (first <= source::all_systems && place >= 0) {
            const place_binding &p = generic(settings).pad[place];
            if (p.set || p.swapped) {
                r.pad = p.binding;
                r.pad_from = r.pad.is_none() ? source::none : source::all_systems;
                r.pad_swapped = p.swapped;
            }
        }
        if (r.pad_from == source::none && !r.pad_swapped && (button >= 0 || trigger >= 0)) {
            if (button >= 0) r.pad = Binding::make_gamepad_button(button);
            else r.trigger_axis = trigger;
            r.pad_from = source::built_in;
        }
    }
    return r;
}

static bool user_set(source s) { return s == source::player || s == source::controller; }

// Every mappable control of a controller, with the swaps among them: by key and by pad, a default another control's
// user binding took gives way. Made again when the settings or what is asked changes.
static const std::vector<resolved> &resolve_controller(const AppSettings &settings, const char *core_key,
                                                       jsm::systems system, int player, std::string_view device_type,
                                                       const device_interface_description &interface) {
    struct cached {
        const AppSettings *settings{};
        u32 revision{};
        std::string core, type;
        jsm::systems system{};
        int player{-1};
        const device_interface_description *interface{};
        std::vector<resolved> controls;
    };
    thread_local cached c;
    if (c.settings == &settings && c.revision == settings.input_revision() && c.core == core_key &&
        c.type == device_type && c.system == system && c.player == player && c.interface == &interface)
        return c.controls;
    c.settings = &settings;
    c.revision = settings.input_revision();
    c.core = core_key;
    c.type = device_type;
    c.system = system;
    c.player = player;
    c.interface = &interface;
    const size_t n = interface.controls.size();
    c.controls.assign(n, resolved{});
    for (size_t i = 0; i < n; ++i)
        if (mappable(interface.controls[i]))
            c.controls[i] = resolve_from(settings, core_key, system, player, device_type, interface.controls[i],
                                         player ? source::player : source::controller);
    std::vector<Binding> user(n), fallback(n), out(n);
    std::unique_ptr<bool[]> swapped(new bool[n]);
    for (const bool pad : {false, true}) {
        for (size_t i = 0; i < n; ++i) {
            const resolved &r = c.controls[i];
            const source from = pad ? r.pad_from : r.key_from;
            user[i] = user_set(from) ? (pad ? r.pad : r.key) : Binding{};
            fallback[i] = user_set(from) ? Binding{} : pad ? r.pad : r.key;
            // A built-in trigger is its axis pulled.
            if (pad && !user_set(from) && fallback[i].is_none() && r.trigger_axis >= 0)
                fallback[i] = Binding::make_gamepad_axis(r.trigger_axis, true);
            if (user_set(from)) {
                // What the control gave up: the layers below its own binding.
                resolved below = resolve_from(settings, core_key, system, player, device_type, interface.controls[i],
                                              source::all_systems);
                fallback[i] = pad ? below.pad : below.key;
                if (pad && fallback[i].is_none() && below.trigger_axis >= 0)
                    fallback[i] = Binding::make_gamepad_axis(below.trigger_axis, true);
            }
        }
        give_way(n, user.data(), fallback.data(), out.data(), swapped.get());
        for (size_t i = 0; i < n; ++i) {
            if (!swapped[i]) continue;
            resolved &r = c.controls[i];
            if (pad) {
                r.pad = out[i];
                r.trigger_axis = -1;
                r.pad_from = out[i].is_none() ? source::none : r.pad_from;
                r.pad_swapped = true;
            } else {
                r.key = out[i];
                r.key_from = out[i].is_none() ? source::none : r.key_from;
                r.key_swapped = true;
            }
        }
    }
    return c.controls;
}

resolved resolve(const AppSettings &settings, const char *core_key, jsm::systems system, int player,
                 std::string_view device_type, const hid_control_description &control) {
    const source first = player ? source::player : source::controller;
    const device_type_description *type = device_type.empty() ? nullptr : get_hardware_catalog().find_device_type({device_type});
    const device_interface_description *interface = type ? controller_interface(*type) : nullptr;
    if (!interface || !mappable(control)) return resolve_from(settings, core_key, system, player, device_type, control, first);
    for (size_t i = 0; i < interface->controls.size(); ++i)
        if (&interface->controls[i] == &control || interface->controls[i].id.value == control.id.value)
            return resolve_controller(settings, core_key, system, player, device_type, *interface)[i];
    return resolve_from(settings, core_key, system, player, device_type, control, first);
}

const device_interface_description *controller_interface(const device_type_description &type) {
    for (const device_interface_description &interface : type.interfaces)
        if (interface.kind == HID_CONTROLLER) return &interface;
    // A light gun's buttons map like a controller's.
    for (const device_interface_description &interface : type.interfaces)
        if (interface.kind == HID_LIGHTGUN) return &interface;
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

std::string axis_type_control(std::string_view control, int end) {
    return std::string(control) + (end < 0 ? "_axis" : end ? "_high" : "_low");
}

resolved_axis resolve_axis(const AppSettings &settings, const char *core_key, int player, int axis_id,
                           std::string_view device_type, std::string_view control) {
    resolved_axis r;
    // 1. The player's own, on this system.
    if (player >= 1 && player <= 4 && axis_id >= 0) {
        const Binding proportional = settings.get_input_axis(core_key, player, axis_id, true, true);
        if (proportional.is_axis()) {
            r.proportional = proportional;
            r.proportional_from = source::player;
        }
        for (int end = 0; end < 2; ++end) {
            r.key[end] = settings.get_input_axis(core_key, player, axis_id, end == 1, false);
            if (!r.key[end].is_none()) r.key_from[end] = source::player;
        }
    }
    // 2. The controller type's.
    if (device_type.empty() || control.empty()) return r;
    if (r.proportional_from == source::none) {
        const Binding proportional = settings.get_type_binding(device_type, axis_type_control(control, -1), true);
        if (proportional.is_axis()) {
            r.proportional = proportional;
            r.proportional_from = source::controller;
        }
    }
    for (int end = 0; end < 2; ++end) {
        const std::string name = axis_type_control(control, end);
        if (r.key_from[end] == source::none) {
            r.key[end] = settings.get_type_binding(device_type, name, false);
            if (!r.key[end].is_none()) r.key_from[end] = source::controller;
        }
        r.pad[end] = settings.get_type_binding(device_type, name, true);
        if (!r.pad[end].is_none()) r.pad_from[end] = source::controller;
    }
    return r;
}

void clear_player_axis_bindings(AppSettings &settings, const char *core_key, int axis_id, int end, bool pad,
                                int only_player) {
    if (pad && end >= 0) return;
    for (int player = 1; player <= 4; ++player) {
        if (only_player && player != only_player) continue;
        const bool positive = end != 0;
        if (!settings.get_input_axis(core_key, player, axis_id, positive, pad).is_none())
            settings.clear_input_axis(core_key, player, axis_id, positive, pad);
    }
}

} // namespace input_layers
