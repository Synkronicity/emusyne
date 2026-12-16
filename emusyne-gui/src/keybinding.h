#pragma once
#include <cstdint>
#include <string>
#include <utility>
#include <vector>
#include "imgui.h"

// -----------------------------------------------------------------------
// BindingSource — what kind of input device this binding uses
// -----------------------------------------------------------------------
enum class BindingSource : uint8_t {
    None = 0,
    Keyboard,
    GamepadButton,  // SDL button index
    GamepadAxis,    // SDL axis index + direction + threshold
    MouseButton,    // ImGui mouse button index (0=left, 1=right, 2=middle)
    JoystickButton, // a raw joystick's button (a device SDL has no gamepad mapping for: a flight stick, pedals)
    JoystickAxis,   // a raw joystick's axis + direction + threshold
    JoystickHat,    // a raw joystick's hat + direction
};

// A host controller by identity (gp::device_info): SDL's GUID for it and its place among the connected devices
// with that GUID, with its name as it was when bound (shown while it is not connected).
struct binding_device {
    std::string guid;
    int ordinal = 0;
    std::string name;
    bool named() const { return !guid.empty(); }
};

// -----------------------------------------------------------------------
// Binding — one input binding (keyboard key, pad button, axis, or mouse)
// -----------------------------------------------------------------------
struct Binding {
    BindingSource source        = BindingSource::None;

    // Keyboard
    ImGuiKey      key           = ImGuiKey_None;

    // Gamepad button (SDL GameController button index), or a raw joystick's button
    int           gamepad_btn   = -1;

    // Gamepad axis, or a raw joystick's axis. Read as a button, it is held past the threshold in its direction; read
    // in proportion, axis_positive false turns it over.
    int           gamepad_axis  = -1;
    float         axis_threshold = 0.5f;
    bool          axis_positive  = true;
    // The axis rests at one end (a pedal, a throttle, a raw joystick's trigger): in proportion, its whole travel is
    // a one-sided control's (a trigger's, a pedal's).
    bool          axis_full      = false;

    // A raw joystick's hat and its direction (SDL_HAT_UP, _RIGHT, _DOWN, _LEFT)
    int           joy_hat       = -1;
    uint8_t       hat_direction = 0;

    // Mouse button
    int           mouse_btn     = -1;

    // The device a gamepad or joystick binding reads. None: a gamepad binding reads the pad its port has (a raw
    // joystick binding always names its device).
    binding_device device;

    // ---- queries ----
    bool is_none()     const { return source == BindingSource::None; }
    bool is_held() const; // true every frame the input is held (gamepad reads pad 0)
    bool was_pressed() const; // true only on the first frame of press (gamepad reads pad 0)
    // Pad-aware variants: gamepad bindings read the given pad index; keyboard/mouse are pad-agnostic.
    bool is_held(int pad) const;
    bool was_pressed(int pad) const;
    // A gamepad's or raw joystick's input.
    bool is_device_input() const;
    bool is_axis() const { return source == BindingSource::GamepadAxis || source == BindingSource::JoystickAxis; }
    bool named() const { return device.named(); }
    // The connected device it names (gp::device's index), -1 for none or not connected: found again only when the
    // devices change.
    int device_index() const;
    // The pad a gamepad binding reads: its device's, else the port's `pad`. -1: none.
    int pad_index(int pad) const;
    // An axis binding's position, -1..1 (a gamepad's trigger 0..1), 0 with its device missing; before turning over.
    float axis_value(int pad) const;
    // Whether two bindings are the same host input (device, control and direction).
    bool same_input(const Binding &other) const;

    // ---- display & serialisation ----
    std::string   display_name() const;
    // `control` with the device it names in front ("Pedals: Axis 2+"), and " (not connected)" while it is missing.
    std::string   device_label(const std::string &control) const;
    std::string   to_ini()       const;
    static Binding from_ini(const std::string& s);

    // ---- factory helpers ----
    static Binding make_keyboard(ImGuiKey k);
    static Binding make_gamepad_button(int btn);
    static Binding make_gamepad_axis(int axis, bool positive, float threshold = 0.5f);
    static Binding make_mouse_button(int btn);
    static Binding default_fast_forward(); // keyboard: GraveAccent (~)

    // ---- capture ----
    // Returns a filled Binding if any input was pressed this frame, else None. A raw joystick's input names its
    // device; a gamepad's names it only when it is not `port_pad` while the port has one (port_pad >= 0), so a
    // binding made with the port's own pad, or for a port with none, follows whichever pad the port has.
    static Binding capture_any(int port_pad = -1);
    // Every input pressed this frame, with the pad it came from (-1: none). Ctrl, Shift, Alt and Super are among them, as
    // ImGuiMod_* keys, whichever side's. As capture_any's without a port, a gamepad's names no device.
    static std::vector<std::pair<Binding, int>> capture_all();
    // A binder called capture_any this frame or the last: it waits for an input, which no hotkey takes.
    static bool capturing();

private:
    mutable int resolved_device = -1;
    mutable uint32_t resolved_revision = 0;
};
