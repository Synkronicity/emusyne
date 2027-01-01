#pragma once

#include <functional>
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
    // The running machine's frame (its framevars' master_frame), for `until`: 0 with none.
    std::function<u64()> guest_frame;
    // `load SYSTEM:PATH`: starts that game as the --load switch would (a game switch, scripted).
    std::function<bool(const std::string &)> load_game;

private:
    struct held_key {
        i32 key;
        i32 frames;
    };
    bool loaded{};
    std::vector<std::string> lines;
    size_t next{};
    i32 waiting{};
    u64 until_frame{}; // `until N`: steps wait for the machine's frame N
    std::vector<held_key> held;
    i32 mouse_up{};
    // Controllers of the script's own, for its button steps: SDL has them as any other. One with the first such step; `pads N`, more.
    std::vector<struct SDL_Joystick *> pads;
    bool wants_pad{};
    struct held_button {
        struct SDL_Joystick *pad;
        i32 button, axis, frames; // button or axis, the other -1
    };
    std::vector<held_button> buttons;
    bool attach_pad();
    void take_pad_out(size_t n);
    void take_pads_out();
    bool hold_buttons(const std::string &names, i32 frames);
    std::string shot_path;
    std::string file;
};
