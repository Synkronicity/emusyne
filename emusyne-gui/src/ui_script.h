#pragma once

#include <string>
#include <vector>
#include "helpers/int.h"

struct ImGuiIO;
struct console_ui;

bool ui_script_answer(std::string &path);

struct ui_script {
    bool load(const char *path);
    [[nodiscard]] bool active() const { return loaded; }
    void step(ImGuiIO &io, console_ui &console, bool &quit);
    [[nodiscard]] const std::string &shot() const { return shot_path; }
    void taken() { shot_path.clear(); }

private:
    struct held_key {
        i32 key;
        i32 frames;
    };
    bool loaded{};
    std::vector<std::string> lines;
    size_t next{};
    i32 waiting{};
    std::vector<held_key> held;
    i32 mouse_up{};
    // A controller of the script's own, for its button steps: SDL has it as any other.
    struct SDL_Joystick *pad{};
    bool wants_pad{};
    struct held_button {
        i32 button, axis, frames; // button or axis, the other -1
    };
    std::vector<held_button> buttons;
    void attach_pad();
    bool hold_buttons(const std::string &names, i32 frames);
    std::string shot_path;
    std::string file;
};
