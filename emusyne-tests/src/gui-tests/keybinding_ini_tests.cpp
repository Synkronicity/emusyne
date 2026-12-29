// The GUI's input bindings as settings keep them: every earlier version's text reads back as it was written, and a
// binding that names a host device (a raw joystick's button, hat or axis, or a gamepad's) keeps its device.
#include <cstdio>
#include <string>

#include <SDL3/SDL.h>

#include "imgui.h"
#include "keybinding.h"

// gamepad_input.cpp lets go of the pads that the Linux front end reads live: none here, nor the settings they come with.
namespace live_pads { void clear() {} }

static int failures = 0;

static void expect(bool ok, const char *what, const std::string &detail = {}) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what, detail.c_str());
}

// `text` reads as a binding that writes back as `text`.
static Binding round_trip(const std::string &text) {
    const Binding b = Binding::from_ini(text);
    expect(b.to_ini() == text, "round trip", text + " -> " + b.to_ini());
    return b;
}

int main() {
    ImGui::CreateContext();

    // Earlier versions' strings.
    expect(Binding::from_ini("none").is_none(), "none");
    expect(Binding::from_ini("").is_none(), "empty");
    const Binding key = round_trip("key:Space");
    expect(key.source == BindingSource::Keyboard && key.key == ImGuiKey_Space, "key");
    expect(round_trip("key:GraveAccent").key == ImGuiKey_GraveAccent, "grave");
    const Binding mouse = round_trip("mouse:2");
    expect(mouse.source == BindingSource::MouseButton && mouse.mouse_btn == 2, "mouse");
    const Binding pad = round_trip("pad:3");
    expect(pad.source == BindingSource::GamepadButton && pad.gamepad_btn == 3 && !pad.named(), "pad");
    const Binding axis = round_trip("axis:4:+:0.50");
    expect(axis.source == BindingSource::GamepadAxis && axis.gamepad_axis == 4 && axis.axis_positive &&
           axis.axis_threshold == 0.5f && !axis.axis_full && !axis.named(), "axis");
    const Binding inverted = round_trip("axis:1:-:0.50");
    expect(!inverted.axis_positive, "axis -");
    expect(Binding::from_ini("key:NoSuchKey").is_none(), "unknown key");

    // A gamepad that names its device.
    const Binding named_pad = round_trip("pad:0@03000000de2800000512000000016800#1:Steam Deck");
    expect(named_pad.source == BindingSource::GamepadButton && named_pad.gamepad_btn == 0 && named_pad.named() &&
           named_pad.device.guid == "03000000de2800000512000000016800" && named_pad.device.ordinal == 1 &&
           named_pad.device.name == "Steam Deck", "named pad");

    // A raw joystick's controls, each naming its device (a name with ':' and '@' in it).
    const std::string dev = "@030000004f040000b604000000000000#0:T.16000M: Left @ desk";
    const Binding button = round_trip("jbutton:15" + dev);
    expect(button.source == BindingSource::JoystickButton && button.gamepad_btn == 15 &&
           button.device.name == "T.16000M: Left @ desk", "jbutton");
    const Binding hat = round_trip("jhat:0:Left" + dev);
    expect(hat.source == BindingSource::JoystickHat && hat.joy_hat == 0 && hat.hat_direction == SDL_HAT_LEFT, "jhat");
    const Binding pedal = round_trip("jaxis:2:+:0.00:full" + dev);
    expect(pedal.source == BindingSource::JoystickAxis && pedal.gamepad_axis == 2 && pedal.axis_positive &&
           pedal.axis_threshold == 0.0f && pedal.axis_full, "jaxis full");
    const Binding stick = round_trip("jaxis:0:-:0.50" + dev);
    expect(stick.source == BindingSource::JoystickAxis && !stick.axis_positive && !stick.axis_full, "jaxis");
    const Binding full_pad_axis = round_trip("axis:5:+:0.00:full");
    expect(full_pad_axis.axis_full && !full_pad_axis.named(), "axis full");

    // A raw joystick's control with no device is no binding; a bad hat direction neither.
    expect(Binding::from_ini("jbutton:3").is_none(), "jbutton without device");
    expect(Binding::from_ini("jhat:0:Sideways" + dev).is_none(), "bad hat");

    // Same input: device and control both.
    expect(button.same_input(Binding::from_ini("jbutton:15" + dev)), "same");
    expect(!button.same_input(Binding::from_ini("jbutton:15@030000004f040000b604000000000000#1:T.16000M")), "other ordinal");
    expect(!pad.same_input(named_pad), "named vs port pad");

    // Not connected: read at rest, shown with the name kept.
    expect(!button.is_held(0) && !hat.is_held(0) && !pedal.is_held(0) && pedal.axis_value(0) == 0.0f, "missing device at rest");
    expect(!named_pad.is_held(0), "missing named pad");
    expect(button.display_name() == "T.16000M: Left @ desk: Button 16 (not connected)", "display", button.display_name());
    expect(pedal.display_name() == "T.16000M: Left @ desk: Axis 3+ (not connected)", "display axis", pedal.display_name());

    ImGui::DestroyContext();
    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::printf("keybinding ini: ok\n");
    return 0;
}
