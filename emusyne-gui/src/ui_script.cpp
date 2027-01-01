#include "ui_script.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <fstream>
#include <sstream>

#include <SDL3/SDL.h>

#include "imgui.h"
#include "console_ui.h"
#include "host_profile.h"

namespace {

std::deque<std::string> dialog_answers;

bool same_name(const char *a, const char *b) {
    for (; *a && *b; ++a, ++b)
        if (std::tolower(static_cast<u8>(*a)) != std::tolower(static_cast<u8>(*b))) return false;
    return *a == *b;
}

ImGuiKey key_named(const std::string &name) {
    // ImGui takes Cmd for its Ctrl on a Mac.
    if (same_name(name.c_str(), "Ctrl")) return ImGuiMod_Ctrl;
    if (same_name(name.c_str(), "Shift")) return ImGuiMod_Shift;
    if (same_name(name.c_str(), "Alt")) return ImGuiMod_Alt;
    if (same_name(name.c_str(), "Super") || same_name(name.c_str(), "Cmd")) return ImGuiMod_Super;
    for (i32 k = ImGuiKey_NamedKey_BEGIN; k < ImGuiKey_NamedKey_END; ++k)
        if (same_name(name.c_str(), ImGui::GetKeyName(static_cast<ImGuiKey>(k)))) return static_cast<ImGuiKey>(k);
    return ImGuiKey_None;
}

std::vector<ImGuiKey> chord(const std::string &text) {
    std::vector<ImGuiKey> keys;
    size_t at = 0;
    while (at <= text.size()) {
        const size_t plus = text.find('+', at);
        const std::string part = text.substr(at, plus == std::string::npos ? std::string::npos : plus - at);
        const ImGuiKey key = key_named(part);
        if (key == ImGuiKey_None) return {};
        keys.push_back(key);
        if (plus == std::string::npos) break;
        at = plus + 1;
    }
    return keys;
}

} // namespace

bool ui_script_answer(std::string &path) {
    if (dialog_answers.empty()) return false;
    path = std::move(dialog_answers.front());
    dialog_answers.pop_front();
    return true;
}

bool ui_script::load(const char *path) {
    std::ifstream in(path);
    if (!in) {
        std::fprintf(stderr, "[ui-script] %s cannot be read\n", path);
        return false;
    }
    file = path;
    for (std::string line; std::getline(in, line);) {
        if (const size_t hash = line.find('#'); hash != std::string::npos) line.erase(hash);
        while (!line.empty() && (line.back() == ' ' || line.back() == '\t' || line.back() == '\r')) line.pop_back();
        size_t start = line.find_first_not_of(" \t");
        if (start == std::string::npos) continue;
        lines.push_back(line.substr(start));
        wants_pad |= lines.back().rfind("button ", 0) == 0;
    }
    loaded = true;
    std::fprintf(stderr, "[ui-script] %s: %zu steps\n", path, lines.size());
    return true;
}

bool ui_script::attach_pad() {
    wants_pad = false;
    SDL_Joystick *pad = nullptr;
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.vendor_id = 0x4a53;
    desc.product_id = 0x0001;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
    desc.name = "UI script pad";
    if (const SDL_JoystickID id = SDL_AttachVirtualJoystick(&desc)) pad = SDL_OpenJoystick(id);
    if (!pad) {
        std::fprintf(stderr, "[ui-script] no pad of its own: %s\n", SDL_GetError());
        return false;
    }
    for (const SDL_GamepadAxis trigger : {SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER})
        SDL_SetJoystickVirtualAxis(pad, trigger, SDL_JOYSTICK_AXIS_MIN);
    pads.push_back(pad);
    return true;
}

void ui_script::take_pad_out(size_t n) {
    SDL_Joystick *const pad = pads[n];
    std::erase_if(buttons, [pad](const held_button &b) { return b.pad == pad; });
    const SDL_JoystickID id = SDL_GetJoystickID(pad);
    SDL_CloseJoystick(pad);
    SDL_DetachVirtualJoystick(id);
    pads.erase(pads.begin() + static_cast<std::ptrdiff_t>(n));
}

void ui_script::take_pads_out() {
    buttons.clear();
    for (SDL_Joystick *pad : pads) {
        const SDL_JoystickID id = SDL_GetJoystickID(pad);
        SDL_CloseJoystick(pad);
        SDL_DetachVirtualJoystick(id);
    }
    pads.clear();
}

// SDL's names ("back", "leftshoulder", "lefttrigger"), joined by '+': held together for `frames`. With "@N", on the script's Nth
// controller, else on its first.
bool ui_script::hold_buttons(const std::string &names_and_pad, i32 frames) {
    const size_t at = names_and_pad.find('@');
    const i32 number = at == std::string::npos ? 1 : std::atoi(names_and_pad.c_str() + at + 1);
    if (number < 1 || number > static_cast<i32>(pads.size())) return false;
    SDL_Joystick *const pad = pads[static_cast<size_t>(number - 1)];
    std::istringstream list(names_and_pad.substr(0, at));
    for (std::string name; std::getline(list, name, '+');) {
        const i32 button = SDL_GetGamepadButtonFromString(name.c_str()), axis = SDL_GetGamepadAxisFromString(name.c_str());
        if (button < 0 && axis < 0) return false;
        if (button >= 0) SDL_SetJoystickVirtualButton(pad, button, true);
        else SDL_SetJoystickVirtualAxis(pad, axis, SDL_JOYSTICK_AXIS_MAX);
        buttons.push_back({pad, button, button >= 0 ? -1 : axis, frames});
    }
    return true;
}

void ui_script::step(ImGuiIO &io, console_ui &console, bool &quit) {
    if (wants_pad && pads.empty()) attach_pad();
    for (held_button &b : buttons) {
        if (--b.frames > 0) continue;
        if (b.button >= 0) SDL_SetJoystickVirtualButton(b.pad, b.button, false);
        else SDL_SetJoystickVirtualAxis(b.pad, b.axis, b.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || b.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER
                                                         ? SDL_JOYSTICK_AXIS_MIN : 0); // (a trigger's rest, a stick's)
    }
    std::erase_if(buttons, [](const held_button &b) { return b.frames <= 0; });
    for (size_t i = 0; i < held.size();) {
        if (--held[i].frames <= 0) {
            io.AddKeyEvent(static_cast<ImGuiKey>(held[i].key), false);
            held.erase(held.begin() + static_cast<long>(i));
        } else {
            ++i;
        }
    }
    if (mouse_up) {
        io.AddMouseButtonEvent(mouse_up - 1, false);
        mouse_up = 0;
    }
    if (!shot_path.empty()) return;
    if (waiting > 0) {
        --waiting;
        return;
    }
    if (until_frame) {
        if (guest_frame && guest_frame() < until_frame) return;
        until_frame = 0;
    }
    if (next >= lines.size()) {
        if (next == lines.size()) std::fprintf(stderr, "[ui-script] done\n");
        next = lines.size() + 1;
        return;
    }
    const std::string &line = lines[next++];
    std::istringstream words(line);
    std::string verb;
    words >> verb;
    const auto bad = [&] { std::fprintf(stderr, "[ui-script] %s: step %zu not understood: %s\n", file.c_str(), next, line.c_str()); };
    const auto point = [&](bool needed) {
        f32 x = 0, y = 0;
        if (words >> x >> y) io.AddMousePosEvent(x, y);
        else if (needed) bad();
    };
    if (verb == "wait") {
        i32 frames = 0;
        if (words >> frames && frames > 0) waiting = frames - 1;
        else bad();
    } else if (verb == "until") {
        // Until the machine reaches frame N (its own frames, not the window's: a hidden window is not
        // held to the display's rate).
        u64 frame = 0;
        if (words >> frame && guest_frame) until_frame = frame;
        else bad();
    } else if (verb == "key" || verb == "hold") {
        std::string name;
        i32 frames = 1;
        words >> name;
        if (verb == "hold" && !(words >> frames)) frames = 0;
        const std::vector<ImGuiKey> keys = chord(name);
        if (keys.empty() || frames <= 0) {
            bad();
            return;
        }
        for (ImGuiKey key : keys) {
            io.AddKeyEvent(key, true);
            held.push_back({static_cast<i32>(key), frames});
        }
    } else if (verb == "text") {
        std::string rest;
        std::getline(words, rest);
        if (!rest.empty() && rest.front() == ' ') rest.erase(0, 1);
        io.AddInputCharactersUTF8(rest.c_str());
    } else if (verb == "mouse") {
        point(true);
    } else if (verb == "click" || verb == "rclick") {
        point(false);
        const i32 button = verb == "click" ? ImGuiMouseButton_Left : ImGuiMouseButton_Right;
        io.AddMouseButtonEvent(button, true);
        mouse_up = button + 1;
        SDL_Event press{};
        press.type = SDL_EVENT_MOUSE_BUTTON_DOWN;
        press.button.button = verb == "click" ? SDL_BUTTON_LEFT : SDL_BUTTON_RIGHT;
        press.button.timestamp = SDL_GetTicksNS();
        console.note_mouse(press);
    } else if (verb == "down" || verb == "up") {
        // The left button held down until an up step, for drags (mouse steps between them move it).
        point(false);
        io.AddMouseButtonEvent(ImGuiMouseButton_Left, verb == "down");
    } else if (verb == "motion") {
        SDL_Event event{};
        event.type = SDL_EVENT_MOUSE_MOTION;
        if (words >> event.motion.xrel >> event.motion.yrel) SDL_PushEvent(&event);
        else bad();
    } else if (verb == "wheel") {
        f32 dy = 0;
        if (words >> dy) io.AddMouseWheelEvent(0.0f, dy);
        else bad();
    } else if (verb == "button") {
        // button NAME[+NAME...][@PAD] [frames]: on a controller of the script's own, for the program to read as any other.
        std::string names;
        i32 frames = 1;
        words >> names;
        if (!(words >> frames)) frames = 1;
        if (!hold_buttons(names, frames)) bad();
    } else if (verb == "unplug" || verb == "plug") {
        // The script's own controllers, taken out and one put back.
        if ((verb == "plug") != pads.empty()) bad();
        else if (pads.empty()) attach_pad();
        else take_pads_out();
    } else if (verb == "pads") {
        // pads N: that many controllers of the script's own.
        i32 wanted = 0;
        if (!(words >> wanted) || wanted < 1 || wanted > 8) bad();
        else while (static_cast<i32>(pads.size()) < wanted && attach_pad()) {}
    } else if (verb == "unpad") {
        // unpad N: the script's Nth controller goes away, as one whose battery is empty; the ones after it count one less.
        i32 which = 0;
        if (!(words >> which) || which < 1 || which > static_cast<i32>(pads.size())) bad();
        else take_pad_out(static_cast<size_t>(which - 1));
    } else if (verb == "pad") {
        std::string button;
        words >> button;
        if (!console.script_pad(button)) bad();
    } else if (verb == "pick") {
        std::string rest;
        std::getline(words, rest);
        if (!rest.empty() && rest.front() == ' ') rest.erase(0, 1);
        dialog_answers.push_back(rest);
    } else if (verb == "load") {
        std::string rest;
        std::getline(words, rest);
        if (!rest.empty() && rest.front() == ' ') rest.erase(0, 1);
        if (rest.empty() || !load_game || !load_game(rest)) bad();
    } else if (verb == "sleep") {
        double seconds = 0;
        if (words >> seconds && seconds > 0) stand_in_host_sleep(seconds);
        else bad();
    } else if (verb == "shot") {
        words >> shot_path;
        if (shot_path.empty()) bad();
    } else if (verb == "quit") {
        quit = true;
    } else {
        bad();
    }
}
