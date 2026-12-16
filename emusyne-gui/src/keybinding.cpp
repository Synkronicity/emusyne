#include "keybinding.h"
#include "gamepad_input.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// -----------------------------------------------------------------------
// devices
// -----------------------------------------------------------------------

int Binding::device_index() const
{
    if (!named()) return -1;
    if (resolved_revision != gp::devices_revision()) {
        resolved_device = gp::find_device(device.guid, device.ordinal);
        resolved_revision = gp::devices_revision();
    }
    return resolved_device;
}

int Binding::pad_index(int pad) const
{
    if (!named()) return pad;
    const int d = device_index();
    return d >= 0 ? gp::device(d).pad : -1;
}

float Binding::axis_value(int pad) const
{
    if (source == BindingSource::GamepadAxis) {
        const int p = pad_index(pad);
        return p >= 0 ? gp::axis_idx(p, gamepad_axis) : 0.0f;
    }
    if (source == BindingSource::JoystickAxis) return gp::joy_axis(device_index(), gamepad_axis);
    return 0.0f;
}

bool Binding::is_device_input() const
{
    switch (source) {
        case BindingSource::GamepadButton:
        case BindingSource::GamepadAxis:
        case BindingSource::JoystickButton:
        case BindingSource::JoystickAxis:
        case BindingSource::JoystickHat:
            return true;
        default:
            return false;
    }
}

bool Binding::same_input(const Binding &other) const
{
    if (source != other.source || is_none()) return false;
    if (device.guid != other.device.guid || device.ordinal != other.device.ordinal) return false;
    switch (source) {
        case BindingSource::Keyboard: return key == other.key;
        case BindingSource::MouseButton: return mouse_btn == other.mouse_btn;
        case BindingSource::GamepadButton:
        case BindingSource::JoystickButton: return gamepad_btn == other.gamepad_btn;
        case BindingSource::GamepadAxis:
        case BindingSource::JoystickAxis: return gamepad_axis == other.gamepad_axis && axis_positive == other.axis_positive;
        case BindingSource::JoystickHat: return joy_hat == other.joy_hat && hat_direction == other.hat_direction;
        default: return false;
    }
}

// -----------------------------------------------------------------------
// is_held / was_pressed
// -----------------------------------------------------------------------

// An axis held past its threshold, in its direction: sticks read -1..1, triggers 0..1.
static bool past_threshold(float v, bool positive, float threshold)
{
    return positive ? v >= threshold : v <= -threshold;
}

bool Binding::is_held(int pad) const
{
    switch (source) {
        case BindingSource::Keyboard:
            return key != ImGuiKey_None && ImGui::IsKeyDown(key);
        case BindingSource::MouseButton:
            return mouse_btn >= 0 && ImGui::IsMouseDown(mouse_btn);
        case BindingSource::GamepadButton:
            return gp::button_idx(pad_index(pad), gamepad_btn);
        case BindingSource::GamepadAxis: {
            const int p = pad_index(pad);
            return gamepad_axis >= 0 && p >= 0 && past_threshold(gp::axis_idx(p, gamepad_axis), axis_positive, axis_threshold);
        }
        case BindingSource::JoystickButton:
            return gp::joy_button(device_index(), gamepad_btn);
        case BindingSource::JoystickAxis: {
            const int d = device_index();
            return gamepad_axis >= 0 && d >= 0 && past_threshold(gp::joy_axis(d, gamepad_axis), axis_positive, axis_threshold);
        }
        case BindingSource::JoystickHat:
            return (gp::joy_hat(device_index(), joy_hat) & hat_direction) != 0;
        default:
            return false;
    }
}

bool Binding::was_pressed(int pad) const
{
    switch (source) {
        case BindingSource::Keyboard:
            return key != ImGuiKey_None && ImGui::IsKeyPressed(key, /*repeat=*/false);
        case BindingSource::MouseButton:
            return mouse_btn >= 0 && ImGui::IsMouseClicked(mouse_btn, /*repeat=*/false);
        case BindingSource::GamepadButton:
            return gp::button_pressed_idx(pad_index(pad), gamepad_btn);
        case BindingSource::JoystickButton:
            return gp::joy_button_pressed(device_index(), gamepad_btn);
        case BindingSource::JoystickHat:
            return (gp::joy_hat_pressed(device_index(), joy_hat) & hat_direction) != 0;
        default:
            return false;
    }
}

bool Binding::is_held() const { return is_held(0); }
bool Binding::was_pressed() const { return was_pressed(0); }

// -----------------------------------------------------------------------
// display_name
// -----------------------------------------------------------------------

static const char *hat_direction_name(uint8_t direction)
{
    switch (direction) {
        case SDL_HAT_UP: return "Up";
        case SDL_HAT_RIGHT: return "Right";
        case SDL_HAT_DOWN: return "Down";
        case SDL_HAT_LEFT: return "Left";
        default: return "?";
    }
}

std::string Binding::display_name() const
{
    char buf[64];
    std::string control;
    switch (source) {
        case BindingSource::None:
            return "(none)";
        case BindingSource::Keyboard: {
            const char* n = ImGui::GetKeyName(key);
            return n ? n : "?";
        }
        case BindingSource::MouseButton:
            snprintf(buf, sizeof(buf), "Mouse%d", mouse_btn);
            return buf;
        case BindingSource::GamepadButton: {
            const char *n = SDL_GetGamepadStringForButton((SDL_GamepadButton)gamepad_btn);
            snprintf(buf, sizeof(buf), "Pad %s", n ? n : "?");
            control = buf;
            break;
        }
        case BindingSource::GamepadAxis: {
            const char *n = SDL_GetGamepadStringForAxis((SDL_GamepadAxis)gamepad_axis);
            snprintf(buf, sizeof(buf), "Pad %s%s", n ? n : "?", axis_positive ? "+" : "-");
            control = buf;
            break;
        }
        // A raw joystick's controls count from 1, as device settings panels show them.
        case BindingSource::JoystickButton:
            snprintf(buf, sizeof(buf), "Button %d", gamepad_btn + 1);
            control = buf;
            break;
        case BindingSource::JoystickAxis:
            snprintf(buf, sizeof(buf), "Axis %d%s", gamepad_axis + 1, axis_positive ? "+" : "-");
            control = buf;
            break;
        case BindingSource::JoystickHat:
            snprintf(buf, sizeof(buf), "Hat %d %s", joy_hat + 1, hat_direction_name(hat_direction));
            control = buf;
            break;
    }
    return device_label(control);
}

std::string Binding::device_label(const std::string &control) const
{
    if (!named()) return control;
    const int d = device_index();
    const std::string &name = d >= 0 ? gp::device(d).name : device.name;
    std::string text = (name.empty() ? std::string("Device") : name) + ": " + control;
    if (d < 0) text += " (not connected)";
    return text;
}

// -----------------------------------------------------------------------
// to_ini / from_ini
// -----------------------------------------------------------------------

// A device binding's text: the control ("pad:3", "jaxis:2:+:0.00:full"), then "@{guid}#{ordinal}:{name}" when it
// names its device. Strings without '@' are the ones every earlier version wrote.
std::string Binding::to_ini() const
{
    char buf[128];
    std::string text;
    switch (source) {
        case BindingSource::None:
            return "none";
        case BindingSource::Keyboard:
            snprintf(buf, sizeof(buf), "key:%s", ImGui::GetKeyName(key));
            return buf;
        case BindingSource::MouseButton:
            snprintf(buf, sizeof(buf), "mouse:%d", mouse_btn);
            return buf;
        case BindingSource::GamepadButton:
            snprintf(buf, sizeof(buf), "pad:%d", gamepad_btn);
            text = buf;
            break;
        case BindingSource::GamepadAxis:
        case BindingSource::JoystickAxis:
            snprintf(buf, sizeof(buf), "%s:%d:%s:%.2f", source == BindingSource::GamepadAxis ? "axis" : "jaxis",
                     gamepad_axis, axis_positive ? "+" : "-", axis_threshold);
            text = buf;
            if (axis_full) text += ":full";
            break;
        case BindingSource::JoystickButton:
            snprintf(buf, sizeof(buf), "jbutton:%d", gamepad_btn);
            text = buf;
            break;
        case BindingSource::JoystickHat:
            snprintf(buf, sizeof(buf), "jhat:%d:%s", joy_hat, hat_direction_name(hat_direction));
            text = buf;
            break;
    }
    if (named()) text += "@" + device.guid + "#" + std::to_string(device.ordinal) + ":" + device.name;
    return text;
}

static int parse_int(const std::string &s, int fallback)
{
    char *end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    return end == s.c_str() ? fallback : static_cast<int>(v);
}

// "{index}:{+|-}:{threshold}[:full]" after an axis's prefix.
static void parse_axis(const std::string &rest, Binding &b)
{
    int axis = -1;
    char dir = '+';
    float thr = 0.5f;
    sscanf(rest.c_str(), "%d:%c:%f", &axis, &dir, &thr);
    b.gamepad_axis   = axis;
    b.axis_positive  = (dir == '+');
    b.axis_threshold = thr;
    b.axis_full      = rest.find(":full") != std::string::npos;
}

Binding Binding::from_ini(const std::string& s)
{
    Binding b;
    if (s.empty() || s == "none") return b;

    if (s.rfind("key:", 0) == 0) {
        std::string kname = s.substr(4);
        for (ImGuiKey k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; k = (ImGuiKey)(k + 1)) {
            const char* n = ImGui::GetKeyName(k);
            if (n && kname == n) {
                b.source = BindingSource::Keyboard;
                b.key    = k;
                return b;
            }
        }
        return b; // unknown key name → None
    }
    if (s.rfind("mouse:", 0) == 0) {
        b.source    = BindingSource::MouseButton;
        b.mouse_btn = parse_int(s.substr(6), -1);
        return b;
    }

    // The device it names, if any.
    std::string control = s;
    if (const size_t at = s.find('@'); at != std::string::npos) {
        control = s.substr(0, at);
        const std::string dev = s.substr(at + 1);
        const size_t hash = dev.find('#');
        if (hash == std::string::npos || hash == 0) return b;
        const size_t colon = dev.find(':', hash);
        b.device.guid = dev.substr(0, hash);
        b.device.ordinal = parse_int(dev.substr(hash + 1, colon == std::string::npos ? std::string::npos : colon - hash - 1), 0);
        if (colon != std::string::npos) b.device.name = dev.substr(colon + 1);
    }

    if (control.rfind("pad:", 0) == 0) {
        b.source      = BindingSource::GamepadButton;
        b.gamepad_btn = parse_int(control.substr(4), -1);
        return b;
    }
    if (control.rfind("axis:", 0) == 0) {
        b.source = BindingSource::GamepadAxis;
        parse_axis(control.substr(5), b);
        return b;
    }
    // A raw joystick's control always names its device.
    if (!b.named()) return Binding{};
    if (control.rfind("jbutton:", 0) == 0) {
        b.source      = BindingSource::JoystickButton;
        b.gamepad_btn = parse_int(control.substr(8), -1);
        return b;
    }
    if (control.rfind("jaxis:", 0) == 0) {
        b.source = BindingSource::JoystickAxis;
        parse_axis(control.substr(6), b);
        return b;
    }
    if (control.rfind("jhat:", 0) == 0) {
        const size_t colon = control.find(':', 5);
        b.source  = BindingSource::JoystickHat;
        b.joy_hat = parse_int(control.substr(5), -1);
        const std::string dir = colon == std::string::npos ? std::string() : control.substr(colon + 1);
        b.hat_direction = dir == "Up" ? SDL_HAT_UP : dir == "Right" ? SDL_HAT_RIGHT : dir == "Down" ? SDL_HAT_DOWN
                        : dir == "Left" ? SDL_HAT_LEFT : 0;
        if (!b.hat_direction) return Binding{};
        return b;
    }
    return Binding{};
}

// -----------------------------------------------------------------------
// factory helpers
// -----------------------------------------------------------------------

Binding Binding::make_keyboard(ImGuiKey k)
{
    Binding b; b.source = BindingSource::Keyboard; b.key = k; return b;
}
Binding Binding::make_gamepad_button(int btn)
{
    Binding b; b.source = BindingSource::GamepadButton; b.gamepad_btn = btn; return b;
}
Binding Binding::make_gamepad_axis(int axis, bool positive, float threshold)
{
    Binding b;
    b.source         = BindingSource::GamepadAxis;
    b.gamepad_axis   = axis;
    b.axis_positive  = positive;
    b.axis_threshold = threshold;
    return b;
}
Binding Binding::make_mouse_button(int btn)
{
    Binding b; b.source = BindingSource::MouseButton; b.mouse_btn = btn; return b;
}
Binding Binding::default_fast_forward()
{
    return make_keyboard(ImGuiKey_GraveAccent);
}

// -----------------------------------------------------------------------
// capture_any
// -----------------------------------------------------------------------

static int g_capture_frame = -2;

bool Binding::capturing() { return g_capture_frame >= ImGui::GetFrameCount() - 1; }

// A captured device input names its device.
static void name_device(Binding &b, int device)
{
    const gp::device_info &d = gp::device(device);
    b.device = {d.guid, d.ordinal, d.name};
}

// A wait for an input this frame. True as one begins: the devices' axes are where they rest from here.
static bool wait_for_input()
{
    const bool fresh = g_capture_frame < ImGui::GetFrameCount() - 1;
    g_capture_frame = ImGui::GetFrameCount();
    return fresh;
}

static bool modifier_key(ImGuiKey k)
{
    return k >= ImGuiKey_LeftCtrl && k <= ImGuiKey_RightSuper;
}

// The keyboard's and the mouse's inputs pressed this frame. Ctrl, Shift, Alt and Super, either side's, are one key each,
// ImGui's "ModCtrl" and so on; left out where `modifiers` is false.
// Mouse buttons live INSIDE the named-key range (ImGuiKey_MouseLeft..MouseWheelY) in modern ImGui.
// Exclude them from the KEYBOARD scan: otherwise a click -- especially the left-click that armed the
// bind slot, or any stray click while a slot is left armed -- gets captured as key:MouseLeft and
// silently overwrites the real binding. Mouse buttons are captured by the dedicated loop below.
// There LEFT (button 0) is skipped: it's the UI interaction button, so the very click that opens a
// "bind" slot (or clears it, or any stray click) would otherwise be captured as the binding.
// Right/middle/X1/X2 remain bindable.
template <typename F>
static void keys_and_mouse_pressed(bool modifiers, F &&take)
{
    for (ImGuiKey k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; k = (ImGuiKey)(k + 1)) {
        if (k >= ImGuiKey_GamepadStart && k <= ImGuiKey_GamepadRStickDown) continue;
        if (k >= ImGuiKey_MouseLeft && k <= ImGuiKey_MouseWheelY) continue;
        if (!modifiers && k >= ImGuiKey_ReservedForModCtrl && k <= ImGuiKey_ReservedForModSuper) continue;
        if (!modifier_key(k) && ImGui::IsKeyPressed(k, /*repeat=*/false)) take(Binding::make_keyboard(k));
    }
    for (int m = 1; m < 5; m++)
        if (ImGui::IsMouseClicked(m, /*repeat=*/false)) take(Binding::make_mouse_button(m));
}

// A controller's: a button just pressed, a hat pushed, or an axis moved well away from where it rested when the
// wait began. An axis bound as a button holds past halfway between that rest and the end it moved to.
static Binding from_captured(const gp::captured_input &in, int port_pad)
{
    Binding b;
    switch (in.kind) {
        case gp::captured_input::none:
            return b;
        case gp::captured_input::pad_button:
            b = Binding::make_gamepad_button(in.index);
            break;
        case gp::captured_input::joy_button:
            b.source = BindingSource::JoystickButton;
            b.gamepad_btn = in.index;
            break;
        case gp::captured_input::joy_hat:
            b.source = BindingSource::JoystickHat;
            b.joy_hat = in.index;
            b.hat_direction = in.hat;
            break;
        case gp::captured_input::pad_axis:
        case gp::captured_input::joy_axis: {
            const float threshold = in.positive ? (in.rest + 1.0f) * 0.5f : (1.0f - in.rest) * 0.5f;
            b = Binding::make_gamepad_axis(in.index, in.positive, std::round(threshold * 100.0f) / 100.0f);
            if (in.kind == gp::captured_input::joy_axis) b.source = BindingSource::JoystickAxis;
            b.axis_full = in.rest < -0.5f || in.rest > 0.5f;
            break;
        }
    }
    const bool gamepad = in.kind == gp::captured_input::pad_button || in.kind == gp::captured_input::pad_axis;
    if (!gamepad || (port_pad >= 0 && in.pad != port_pad)) name_device(b, in.device);
    return b;
}

Binding Binding::capture_any(int port_pad)
{
    const bool fresh = wait_for_input();
    Binding first;
    keys_and_mouse_pressed(true, [&](const Binding &b) { if (first.is_none()) first = b; });
    // The controllers are asked all the same on a fresh wait: their axes rest where it began.
    if (!first.is_none() && !fresh) return first;
    const gp::captured_input in = gp::capture(fresh);
    return first.is_none() ? from_captured(in, port_pad) : first;
}

std::vector<std::pair<Binding, int>> Binding::capture_all()
{
    const bool fresh = wait_for_input();
    std::vector<std::pair<Binding, int>> all;
    static constexpr struct { ImGuiKey left, right, either; } sides[] = {
        {ImGuiKey_LeftCtrl, ImGuiKey_RightCtrl, ImGuiMod_Ctrl}, {ImGuiKey_LeftShift, ImGuiKey_RightShift, ImGuiMod_Shift},
        {ImGuiKey_LeftAlt, ImGuiKey_RightAlt, ImGuiMod_Alt}, {ImGuiKey_LeftSuper, ImGuiKey_RightSuper, ImGuiMod_Super}};
    for (const auto &side : sides)
        if (ImGui::IsKeyPressed(side.either, false) || ImGui::IsKeyPressed(side.left, false) || ImGui::IsKeyPressed(side.right, false))
            all.emplace_back(make_keyboard(side.either), -1);
    keys_and_mouse_pressed(false, [&](const Binding &b) { all.emplace_back(b, -1); });
    for (const gp::captured_input &in : gp::capture_all(fresh)) all.emplace_back(from_captured(in, -1), in.pad);
    return all;
}
