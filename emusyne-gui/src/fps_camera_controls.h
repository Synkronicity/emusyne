#pragma once

#include "helpers/int.h"

union SDL_Event;
struct ImGuiIO;
class AppSettings;

// Keyboard, mouse and pad control of a debug view's free camera. A pose is pos[3], in the scene's
// units, and rot[2], pitch and yaw in turns: Y is up, at yaw 0 the camera looks along -Z, a positive
// yaw turns it right and a positive pitch up.
//
// While a camera's window has focus, given by a click in it, the camera takes the host keyboard and pads,
// and the machine gets neither (owns_input) until every key and pad button held for the camera has come up.
namespace fps_camera {

// Once a main-loop frame, after the window's events and before the machine's input is read.
void new_frame();
[[nodiscard]] bool owns_input();
// The mouse is in relative mode for a camera.
[[nodiscard]] bool mouse_captured();
// The window's events while the mouse is captured.
void handle_event(const SDL_Event &event);

// A camera window's frame, after its view is drawn. focused: the window has focus; view_hovered: the
// pointer is over the view, where a right click captures the mouse.
void drive(f32 (&pos)[3], f32 (&rot)[2], ImGuiIO &io, AppSettings &settings, bool focused, bool view_hovered);
void reset(f32 (&pos)[3], f32 (&rot)[2]);

// The controls' one-line help, for above the view.
void draw_help(bool focused);
// Reset, the on-screen pad and the settings, for below the view.
void draw_controls(f32 (&pos)[3], f32 (&rot)[2], ImGuiIO &io, AppSettings &settings);

}
