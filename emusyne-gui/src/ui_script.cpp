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
    }
    loaded = true;
    std::fprintf(stderr, "[ui-script] %s: %zu steps\n", path, lines.size());
    return true;
}

void ui_script::step(ImGuiIO &io, console_ui &console, bool &quit) {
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
    } else if (verb == "shot") {
        words >> shot_path;
        if (shot_path.empty()) bad();
    } else if (verb == "quit") {
        quit = true;
    } else {
        bad();
    }
}
