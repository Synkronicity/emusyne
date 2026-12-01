#pragma once

struct full_system;
class AppSettings;
struct emulation_session;
struct device_interface_instance;

// The 1-based port an interface's device is attached to (its port id's number, else the port's place on its
// parent), as the virtual controller windows number it.
int catalog_interface_port(const emulation_session &session, const device_interface_instance &interface);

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
