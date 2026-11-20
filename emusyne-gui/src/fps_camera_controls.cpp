#include "fps_camera_controls.h"

#include <algorithm>
#include <cmath>

#include <SDL3/SDL.h>

#include "imgui.h"
#include "app_settings.h"
#include "gamepad_input.h"

namespace {

constexpr f32 two_pi = 6.28318530718f;
constexpr f32 max_pitch = 0.2475f; // turns, just short of straight up or down
constexpr f32 max_dt = 0.1f;
constexpr f32 mouse_radians_per_point = 0.0025f;
constexpr f32 pad_look_radians_per_second = 3.0f;
constexpr f32 key_look_radians_per_second = 1.5f;
constexpr f32 move_curve = 1.5f;
constexpr f32 look_curve = 2.0f;
constexpr f32 trigger_dead_zone = 0.1f;
constexpr f32 fast_factor = 4.0f;
constexpr f32 slow_factor = 0.25f;
constexpr f32 wheel_step = 1.25f;
constexpr f32 min_move_speed = 0.05f;
constexpr f32 max_move_speed = 1000.0f;
constexpr f32 min_look_sensitivity = 0.1f;
constexpr f32 max_look_sensitivity = 5.0f;
constexpr f32 max_pad_dead_zone = 0.5f;
// A right press that captured the mouse and is held longer than this frees it on release.
constexpr f64 hold_to_look_seconds = 0.3;

constexpr const char *look_sensitivity_key = "fps_camera_look_sensitivity";
constexpr const char *invert_y_key = "fps_camera_invert_y";
constexpr const char *move_speed_key = "fps_camera_move_speed";
constexpr const char *pad_dead_zone_key = "fps_camera_pad_dead_zone";

struct options {
    f32 look_sensitivity{1.0f};
    bool invert_y{};
    f32 move_speed{3.0f}; // scene units a second
    f32 pad_dead_zone{0.15f};
};

struct controls_state {
    // The window whose camera was clicked into: one focused some other way (when the window above it closes)
    // leaves the keyboard and pads to the game.
    ImGuiID engaged{};
    bool claimed{}; // a camera window had focus this frame
    bool owns{};
    bool captured{};
    bool capture_press_held{};
    f64 captured_at{};
    f32 mouse_dx{}, mouse_dy{};
    bool fast{};
    bool loaded{};
    options opt{};
};

controls_state cam;

options &load_options(AppSettings &settings)
{
    if (cam.loaded) return cam.opt;
    cam.loaded = true;
    options &opt = cam.opt;
    opt.look_sensitivity = std::clamp(settings.get_setting_float(look_sensitivity_key, opt.look_sensitivity),
                                      min_look_sensitivity, max_look_sensitivity);
    opt.invert_y = settings.get_setting_bool(invert_y_key, opt.invert_y);
    opt.move_speed = std::clamp(settings.get_setting_float(move_speed_key, opt.move_speed), min_move_speed, max_move_speed);
    opt.pad_dead_zone = std::clamp(settings.get_setting_float(pad_dead_zone_key, opt.pad_dead_zone), 0.0f, max_pad_dead_zone);
    return opt;
}

ImGuiID camera_id()
{
    return ImGui::GetID("##fps_camera");
}

void capture_mouse()
{
    cam.captured = true;
    cam.capture_press_held = true;
    cam.captured_at = ImGui::GetTime();
    cam.mouse_dx = cam.mouse_dy = 0.0f;
}

void release_mouse()
{
    cam.captured = false;
    cam.capture_press_held = false;
    cam.mouse_dx = cam.mouse_dy = 0.0f;
}

// Nothing on the keyboard or a pad is held: what was held for the camera can no longer reach the
// machine.
bool host_input_idle()
{
    for (i32 key = ImGuiKey_NamedKey_BEGIN; key < ImGuiKey_GamepadStart; ++key)
        if (ImGui::IsKeyDown(static_cast<ImGuiKey>(key))) return false;
    i32 count = 0;
    const bool *keys = SDL_GetKeyboardState(&count);
    for (i32 key = 0; keys && key < count; ++key)
        if (keys[key]) return false;
    for (i32 pad = 0; pad < gp::count(); ++pad) {
        for (i32 button = 0; button < SDL_GAMEPAD_BUTTON_COUNT; ++button)
            if (gp::button_idx(pad, button)) return false;
        for (i32 axis = 0; axis < SDL_GAMEPAD_AXIS_COUNT; ++axis)
            if (std::fabs(gp::axis_idx(pad, axis)) > 0.5f) return false;
    }
    return true;
}

// A radial dead zone, the rest of the throw rescaled to 0..1 and raised to curve.
void shape_stick(f32 &x, f32 &y, f32 dead_zone, f32 curve)
{
    const f32 length = std::sqrt(x * x + y * y);
    if (length <= dead_zone || length <= 0.0f) {
        x = y = 0.0f;
        return;
    }
    const f32 live = std::min((length - dead_zone) / (1.0f - dead_zone), 1.0f);
    const f32 scale = std::pow(live, curve) / length;
    x *= scale;
    y *= scale;
}

f32 shape_trigger(f32 value)
{
    if (value <= trigger_dead_zone) return 0.0f;
    return std::min((value - trigger_dead_zone) / (1.0f - trigger_dead_zone), 1.0f);
}

// Turns by yaw and pitch (radians), then moves distance along the new view: forward follows the pitch,
// right stays level and up is the world's.
void move_pose(f32 (&pos)[3], f32 (&rot)[2], f32 forward, f32 right, f32 up, f32 distance, f32 yaw, f32 pitch)
{
    rot[0] = std::clamp(rot[0] + pitch / two_pi, -max_pitch, max_pitch);
    rot[1] += yaw / two_pi;
    rot[1] -= std::floor(rot[1]);
    const f32 p = rot[0] * two_pi, y = rot[1] * two_pi;
    const f32 cp = std::cos(p), sp = std::sin(p), cy = std::cos(y), sy = std::sin(y);
    pos[0] += (cp * sy * forward + cy * right) * distance;
    pos[1] += (sp * forward + up) * distance;
    pos[2] += (-cp * cy * forward + sy * right) * distance;
}

f32 key_axis(bool positive, bool negative)
{
    return static_cast<f32>(positive) - static_cast<f32>(negative);
}

void save_move_speed(AppSettings &settings)
{
    settings.set_setting_float(move_speed_key, cam.opt.move_speed);
}

}

namespace fps_camera {

void new_frame()
{
    if (!cam.claimed && !cam.owns && !cam.captured) return;
    if (cam.claimed) {
        cam.owns = true;
    } else {
        release_mouse();
        if (cam.owns && host_input_idle()) cam.owns = false;
    }
    cam.claimed = false;
}

bool owns_input() { return cam.owns; }

bool mouse_captured() { return cam.captured; }

void handle_event(const SDL_Event &event)
{
    if (event.type == SDL_EVENT_MOUSE_MOTION) {
        cam.mouse_dx += event.motion.xrel;
        cam.mouse_dy += event.motion.yrel;
    } else if (event.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
        release_mouse();
    }
}

void reset(f32 (&pos)[3], f32 (&rot)[2])
{
    pos[0] = pos[1] = pos[2] = 0.0f;
    rot[0] = rot[1] = 0.0f;
}

void drive(f32 (&pos)[3], f32 (&rot)[2], ImGuiIO &io, AppSettings &settings, bool focused, bool view_hovered)
{
    options &opt = load_options(settings);
    const ImGuiID id = camera_id();
    const bool clicked = ImGui::IsWindowHovered(ImGuiHoveredFlags_RootAndChildWindows) &&
        (ImGui::IsMouseClicked(ImGuiMouseButton_Left) || ImGui::IsMouseClicked(ImGuiMouseButton_Right) ||
         ImGui::IsMouseClicked(ImGuiMouseButton_Middle));
    if (clicked) cam.engaged = id;
    if (!cam.captured && view_hovered && ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
        ImGui::SetWindowFocus();
        focused = true;
        capture_mouse();
    } else if (cam.captured) {
        if (ImGui::IsMouseClicked(ImGuiMouseButton_Right) || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            release_mouse();
        } else if (cam.capture_press_held && !ImGui::IsMouseDown(ImGuiMouseButton_Right)) {
            cam.capture_press_held = false;
            if (ImGui::GetTime() - cam.captured_at > hold_to_look_seconds) release_mouse();
        }
    }
    if (!focused || cam.engaged != id) {
        if (cam.engaged == id && !clicked) cam.engaged = 0;
        return;
    }
    cam.claimed = true;

    const f32 dt = std::min(io.DeltaTime, max_dt);
    const bool keys = !io.WantTextInput && !ImGui::IsKeyDown(ImGuiKey_LeftSuper) && !ImGui::IsKeyDown(ImGuiKey_RightSuper);
    const auto down = [keys](ImGuiKey key) { return keys && ImGui::IsKeyDown(key); };
    bool reset_view = keys && ImGui::IsKeyPressed(ImGuiKey_R, false);

    f32 right = key_axis(down(ImGuiKey_D), down(ImGuiKey_A));
    f32 forward = key_axis(down(ImGuiKey_W), down(ImGuiKey_S));
    f32 up = key_axis(down(ImGuiKey_Space) || down(ImGuiKey_E),
                      down(ImGuiKey_LeftCtrl) || down(ImGuiKey_RightCtrl) || down(ImGuiKey_C) || down(ImGuiKey_Q));
    f32 look_x = 0.0f, look_y = 0.0f;
    for (i32 pad = 0; pad < gp::count(); ++pad) {
        f32 lx = gp::axis_idx(pad, SDL_GAMEPAD_AXIS_LEFTX), ly = gp::axis_idx(pad, SDL_GAMEPAD_AXIS_LEFTY);
        f32 rx = gp::axis_idx(pad, SDL_GAMEPAD_AXIS_RIGHTX), ry = gp::axis_idx(pad, SDL_GAMEPAD_AXIS_RIGHTY);
        shape_stick(lx, ly, opt.pad_dead_zone, move_curve);
        shape_stick(rx, ry, opt.pad_dead_zone, look_curve);
        right += lx;
        forward -= ly;
        look_x += rx;
        look_y -= ry;
        up += shape_trigger(gp::axis_idx(pad, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER));
        up -= shape_trigger(gp::axis_idx(pad, SDL_GAMEPAD_AXIS_LEFT_TRIGGER));
        up += key_axis(gp::button_idx(pad, SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER),
                       gp::button_idx(pad, SDL_GAMEPAD_BUTTON_LEFT_SHOULDER));
        if (gp::button_pressed_idx(pad, SDL_GAMEPAD_BUTTON_NORTH)) cam.fast = !cam.fast;
        if (gp::button_pressed_idx(pad, SDL_GAMEPAD_BUTTON_WEST)) reset_view = true;
    }
    const f32 length = std::sqrt(right * right + forward * forward + up * up);
    if (length > 1.0f) {
        right /= length;
        forward /= length;
        up /= length;
    }

    const f32 wheel = cam.captured || view_hovered ? io.MouseWheel : 0.0f;
    if (wheel != 0.0f) {
        opt.move_speed = std::clamp(opt.move_speed * std::pow(wheel_step, wheel), min_move_speed, max_move_speed);
        save_move_speed(settings);
    }
    f32 speed = opt.move_speed;
    if (cam.fast || down(ImGuiKey_LeftShift) || down(ImGuiKey_RightShift)) speed *= fast_factor;
    if (down(ImGuiKey_LeftAlt) || down(ImGuiKey_RightAlt)) speed *= slow_factor;

    const f32 y_sign = opt.invert_y ? -1.0f : 1.0f;
    const f32 pad_look = pad_look_radians_per_second * opt.look_sensitivity * dt;
    const f32 key_look = key_look_radians_per_second * dt;
    f32 yaw = look_x * pad_look + key_axis(down(ImGuiKey_RightArrow), down(ImGuiKey_LeftArrow)) * key_look;
    f32 pitch = look_y * pad_look * y_sign + key_axis(down(ImGuiKey_UpArrow), down(ImGuiKey_DownArrow)) * key_look;
    if (cam.captured) {
        const f32 mouse_look = mouse_radians_per_point * opt.look_sensitivity;
        yaw += cam.mouse_dx * mouse_look;
        pitch -= cam.mouse_dy * mouse_look * y_sign;
    }
    cam.mouse_dx = cam.mouse_dy = 0.0f;

    if (reset_view) reset(pos, rot);
    else move_pose(pos, rot, forward, right, up, speed * dt, yaw, pitch);
}

void draw_help(bool focused)
{
    const ImVec4 lit = ImGui::GetStyleColorVec4(ImGuiCol_CheckMark);
    if (!focused || cam.engaged != camera_id()) ImGui::TextDisabled("Click the view to fly it; right-click it for mouse look");
    else if (cam.captured) ImGui::TextColored(lit, "Mouse captured: Esc or right-click frees it");
    else ImGui::TextColored(lit, "Flying: right-click the view for mouse look (hold to look, or click to keep it)");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
    ImGui::TextWrapped("WASD move, Space/E up, C/Ctrl/Q down, arrows turn, Shift fast, Alt slow, wheel speed, R reset");
    if (gp::any())
        ImGui::TextWrapped("Pad: left stick move, right stick look, triggers or shoulders up and down, Y fast%s, X reset",
                           cam.fast ? " (on)" : "");
    ImGui::PopStyleColor();
}

void draw_controls(f32 (&pos)[3], f32 (&rot)[2], ImGuiIO &io, AppSettings &settings)
{
    options &opt = load_options(settings);
    ImGui::PushID("fps_camera");
    const ImVec2 size(30.0f, 26.0f);
    const auto held = [&size](const char *label) {
        ImGui::Button(label, size);
        return ImGui::IsItemActive();
    };
    f32 forward = 0.0f, right = 0.0f, up = 0.0f, yaw = 0.0f, pitch = 0.0f;

    ImGui::BeginGroup();
    ImGui::Dummy(size);
    ImGui::SameLine();
    if (held("W")) forward += 1.0f;
    ImGui::SameLine();
    if (held("Up")) up += 1.0f;
    if (held("A")) right -= 1.0f;
    ImGui::SameLine();
    if (held("S")) forward -= 1.0f;
    ImGui::SameLine();
    if (held("D")) right += 1.0f;
    ImGui::SameLine();
    if (held("Dn")) up -= 1.0f;
    ImGui::EndGroup();

    ImGui::SameLine(0.0f, 24.0f);
    ImGui::BeginGroup();
    ImGui::Dummy(size);
    ImGui::SameLine();
    if (held("^")) pitch += 1.0f;
    if (held("<")) yaw -= 1.0f;
    ImGui::SameLine();
    if (held("v")) pitch -= 1.0f;
    ImGui::SameLine();
    if (held(">")) yaw += 1.0f;
    ImGui::EndGroup();

    ImGui::SameLine(0.0f, 24.0f);
    ImGui::BeginGroup();
    const bool reset_view = ImGui::Button("Reset view");
    ImGui::Text("%.2f units/s", static_cast<f64>(opt.move_speed));
    ImGui::EndGroup();

    const f32 dt = std::min(io.DeltaTime, max_dt);
    const f32 look = key_look_radians_per_second * dt;
    if (reset_view) reset(pos, rot);
    else move_pose(pos, rot, forward, right, up, opt.move_speed * dt, yaw * look, pitch * look);

    if (ImGui::TreeNode("Camera settings")) {
        const f32 width = ImGui::GetFontSize() * 10.0f;
        ImGui::SetNextItemWidth(width);
        ImGui::SliderFloat("Look sensitivity", &opt.look_sensitivity, min_look_sensitivity, max_look_sensitivity, "%.2fx",
                           ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemDeactivatedAfterEdit()) settings.set_setting_float(look_sensitivity_key, opt.look_sensitivity);
        if (ImGui::Checkbox("Invert Y", &opt.invert_y)) settings.set_setting_bool(invert_y_key, opt.invert_y);
        ImGui::SetNextItemWidth(width);
        ImGui::SliderFloat("Move speed", &opt.move_speed, min_move_speed, max_move_speed, "%.2f units/s",
                           ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemDeactivatedAfterEdit()) save_move_speed(settings);
        ImGui::SetNextItemWidth(width);
        ImGui::SliderFloat("Pad dead zone", &opt.pad_dead_zone, 0.0f, max_pad_dead_zone, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        if (ImGui::IsItemDeactivatedAfterEdit()) settings.set_setting_float(pad_dead_zone_key, opt.pad_dead_zone);
        ImGui::TreePop();
    }
    ImGui::PopID();
}

}
