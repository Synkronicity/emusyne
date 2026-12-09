#pragma once

struct full_system;
struct physical_io_device;
class AppSettings;

// The Steel Battalion controller's on-screen panel (full GUI): a window per controller attached to the running
// machine, drawn like the controller's three blocks and pedal unit. Called from update_input() before the
// frame's controllers resolve, every frame: draw false keeps its presses timed and its aiming lever held with
// no window (fullscreen, the console interface; that interface would draw its own panel from its in-game layer).
void steel_battalion_panels(full_system *fsys, AppSettings &settings, bool draw);
// pio is a Steel Battalion controller's controls.
bool steel_battalion_controls(const full_system *fsys, const physical_io_device *pio);
// The panel's window is open (the View menu's check), and opening or closing it (kept in the settings).
bool steel_battalion_panel_open(const AppSettings &settings);
void set_steel_battalion_panel_open(AppSettings &settings, bool open);
// The wiki's guide to a real controller, in the web browser.
void open_real_steel_battalion_guide();
