#pragma once

#include <string>
#include <string_view>
#include <vector>
#include "helpers/int.h"

struct full_system;
class AppSettings;
struct emulation_session;
struct device_interface_instance;
struct device_type_description;

// The 1-based port an interface's device is attached to (its port id's number, else the port's place on its
// parent), as the virtual controller windows number it. Port N's device is player N (full_system::setup_ios).
int catalog_interface_port(const emulation_session &session, const device_interface_instance &interface);
// A port's number by that rule: its id's number ("controller.2"), else its place on its parent ("maple.b"); 0 for an
// id with no '.' part.
int catalog_port_number(const device_type_description &parent, std::string_view port_id);

// A port a player's controller or light gun plugs into, numbered as catalog_interface_port numbers it: the host's
// keyboard and pads are assigned to these (AppSettings' kbd_player and padN_player hold the number).
struct controller_port {
    int number{};                                 // 1..4
    std::string label;                            // the catalog's ("Maple port A"), or "Built-in controls"
    u64 parent{};                                 // the running machine's device with the port; 0 without one
    std::string port_id;
    const device_type_description *occupant{};    // what is plugged in now (running machine only)
    const device_type_description *standard{};    // the controller plugged in when an input is assigned to it empty
    const device_type_description *gun{};         // the light gun it takes, if any: the mouse may be assigned to it
    bool built_in{};                              // nothing plugs in: the machine's own controls, or a
                                                  // controller fixed when the machine was built
};
// A device type with a light gun interface.
bool light_gun_type(const device_type_description &type);
// The system's player ports, by number: the running machine's (a hub's ports in place of the port it is on) when
// `session` is given, else the catalog's for `core_key`.
std::vector<controller_port> controller_ports(const char *core_key, const emulation_session *session,
                                              u64 root_id);

// Renders virtual controller / keyboard windows for systems that support them.
// Called from inside update_input() so that virtual presses are ORed into
// device state before advance_time() runs.
// show=false suppresses all windows (e.g. fullscreen).
// show_controller / show_keyboard gate the respective overlay types independently.
bool render_virtual_inputs(full_system *fsys, bool show = true, bool show_controller = true, bool show_keyboard = true);

#ifndef NDEBUG
void render_controller_catalog_comparison(const AppSettings &settings);
void render_keyboard_catalog_comparison();
void render_lightgun_catalog_comparison();
#endif

// Global scale factor for all virtual controller / keyboard widgets.
// Initialise once from AppSettings at startup; updated live from the Settings page.
void  set_virtual_scale(float s);
float get_virtual_scale();

// Per-port visibility flag for a virtual controller window (1-based port). Used as ImGui::Begin's p_open
// (gives each window a close [X]) and toggled by the numbered View-menu items. Default open.
bool* vctrl_open_ptr(int port);
void sync_virtual_controller_visibility(AppSettings &settings);
