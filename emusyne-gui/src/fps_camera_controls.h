#pragma once

#include "helpers/int.h"

union SDL_Event;
struct ImGuiIO;
class AppSettings;

namespace fps_camera {

void new_frame();
[[nodiscard]] bool owns_input();
[[nodiscard]] bool mouse_captured();
void handle_event(const SDL_Event &event);

void drive(f32 (&pos)[3], f32 (&rot)[2], ImGuiIO &io, AppSettings &settings, bool focused, bool view_hovered);
void reset(f32 (&pos)[3], f32 (&rot)[2]);

void draw_help(bool focused);
void draw_controls(f32 (&pos)[3], f32 (&rot)[2], ImGuiIO &io, AppSettings &settings);

}
