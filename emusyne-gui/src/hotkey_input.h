#pragma once
// Which hotkeys are pressed and held this frame. A combination wins over a hotkey whose inputs it has: while it could
// still be completed that one waits, and is pressed as it is let go, if the combination was not. Where no hotkey is a
// combination each is its input's own.

#include <array>
#include "app_settings.h"

class hotkey_input {
public:
    // Once a frame, when ImGui and the pads have its inputs.
    void new_frame(const AppSettings &settings);
    [[nodiscard]] bool pressed(hotkey id) const;
    [[nodiscard]] bool held(hotkey id) const;
    // A combination of several inputs is held: they are no other control's until they are let go.
    [[nodiscard]] bool combination_held() const { return any_held; }

private:
    struct state {
        u32 down{};      // the inputs held, a bit each
        bool complete{}; // all of them, the last to come no modifier
        bool waiting{};  // pressed, and a combination that has it may follow
        bool taken{};    // a combination had it: nothing until it is let go
        bool pressed{};
    };
    std::array<state, hotkey_count> states{};
    const AppSettings *settings{};
    bool combinations{}, any_held{};
};
