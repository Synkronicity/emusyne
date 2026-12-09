#pragma once

// A controller's buttons find their host inputs through layers, the most specific first:
//   1. one player's binding on one system ([input.{core}.p{N}]), as the full GUI used to set them: still read, and
//      a binding made on a later layer's page takes its place;
//   2. the controller type's ([input.type.{device_type}], "{control}_kbd" / "{control}_pad"), shared by every
//      system and player with that controller;
//   3. all systems' ([input.generic]): the user's own controller and keyboard, as places the built-in layouts use;
//   4. the built-in layout: each system's buttons on a standard controller's places (jk_to_sdl_gp_button_sys) and
//      on default keys (AppSettings::get_default_kbd).
// All systems' layer remaps places, not buttons: "South is my East" moves whatever each system puts on South (the
// NES's B, the Genesis's B, the Xbox's A), so one setup carries to every system as each system's own layout does.
// A binding the user set comes before a default: a place or button whose default input the user gave to another
// takes the input that one gave up (South set to East: East takes South), the two swapped. Bindings the user set
// are never moved.

#include <string>
#include <string_view>
#include <vector>

#include "keybinding.h"
#include "helpers/enums.h"
#include "helpers/physical_io.h"

class AppSettings;
struct device_type_description;
struct device_interface_description;
struct hid_control_description;

namespace input_layers {

// A standard controller's places, in the order the pages list them. A trigger is an axis (axis >= 0).
struct pad_place {
    const char *ini_key;
    const char *label;
    int button;
    int axis;
};
inline constexpr int pad_place_count = 16;
extern const pad_place pad_places[pad_place_count];

// The keys the built-in layouts use.
struct key_place {
    const char *ini_key;
    const char *label;
    ImGuiKey key;
};
inline constexpr int key_place_count = 16;
extern const key_place key_places[key_place_count];

int pad_place_for_button(int sdl_button); // -1: none
int pad_place_for_axis(int sdl_axis);     // the triggers' places, -1 for the others
int key_place_for(ImGuiKey key);          // -1: none

// A pad binding as the pages name it: a standard place by its label, else the binding's own name.
std::string pad_name(const Binding &b);
std::string binding_name(const Binding &b); // "None" for none

// Where a control's binding comes from.
enum class source { none, player, controller, all_systems, built_in };
const char *source_label(source s);
// A binding's source as the pages name it: a default the user's own binding moved is "Swapped", or "Taken" when
// no input was left for it.
const char *source_label(source s, bool swapped, bool bound);

// One control's bindings, resolved. A pad's built-in trigger reads its axis past 0.20 (trigger_axis), as before.
// key_swapped / pad_swapped: a default moved because the user gave its input to another place or button.
struct resolved {
    Binding key, pad;
    int trigger_axis{-1};
    source key_from{source::none}, pad_from{source::none};
    bool key_swapped{}, pad_swapped{};
};

// A place's binding on all systems' layer: the user's (set), the input a swap gave it (swapped), or its own.
struct place_binding {
    Binding binding;
    bool set{}, swapped{};
};
place_binding generic_place(const AppSettings &settings, bool pad, int place);
// All systems' page sets `place` to `b`: a place given its own input is no remap (cleared), unless another place's
// binding holds that input, where it is kept, the user's.
void set_generic(AppSettings &settings, bool pad, int place, const Binding &b);

// A control's bindings through the layers. player 1..4 reads that player's own bindings, 0 skips them. The swaps
// look at the controller's other buttons, so a control of a controller type is resolved with all of them.
resolved resolve(const AppSettings &settings, const char *core_key, jsm::systems system, int player,
                 std::string_view device_type, const hid_control_description &control);

// Whether the pages list the control: a button, or a trigger with a common meaning (the Xbox's). Sticks and the
// other analog controls keep the full GUI's per-player axis bindings.
bool mappable(const hid_control_description &control);

// The controller types a system's ports take (each device with a controller or light gun interface, in catalog
// order), and its own controls first where the console has them (a Game Boy's keypad). A type's controller
// interface is its controller's, else its light gun's.
std::vector<const device_type_description *> controller_types(const char *core_key);
const device_interface_description *controller_interface(const device_type_description &type);

// A binding a page makes on layer 2 replaces the player bindings (layer 1) of that control on that system: every
// player's, or `only_player`'s (1..4).
void clear_player_bindings(AppSettings &settings, const char *core_key, std::string_view device_type,
                           const hid_control_description &control, bool pad, int only_player = 0);

} // namespace input_layers
