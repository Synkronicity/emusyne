#pragma once
// A hotkey's inputs, held together: one key or button as a rule, several for a combination (Ctrl + Q, Back + Start),
// none for no hotkey.

#include <cstddef>
#include <string>
#include <vector>
#include "keybinding.h"

struct key_combination {
    static constexpr size_t most = 4;
    std::vector<Binding> parts; // Ctrl, Shift, Alt and Super, either side's, are ImGuiMod_* keys

    key_combination() = default;
    key_combination(const Binding &b) { if (!b.is_none()) parts.push_back(b); }

    [[nodiscard]] bool is_none() const { return parts.empty(); }
    [[nodiscard]] bool is_held() const; // all of them
    [[nodiscard]] bool has(BindingSource source) const;
    // Its key that is no modifier, or ImGuiKey_None; whether it is that key alone.
    [[nodiscard]] ImGuiKey key() const;
    [[nodiscard]] bool is_key(ImGuiKey k) const { return parts.size() == 1 && key() == k; }
    // Whether it has every input of `other`, and more.
    [[nodiscard]] bool contains(const key_combination &other) const;
    // Whether an input it still wants could complete it: a modifier never does, it is held first.
    [[nodiscard]] bool can_be_completed() const;

    [[nodiscard]] std::string display_name() const; // "Ctrl + Q"
    // One input's text is the one every earlier version wrote; several's are joined: "key:Ctrl + key:Q".
    [[nodiscard]] std::string to_ini() const;
    static key_combination from_ini(const std::string &text);
};

bool is_modifier(const Binding &b);

// The wait for a hotkey's new inputs: everything pressed until the first of them is let go.
class combination_capture {
public:
    void begin();
    // Every frame of the wait. True once the inputs are let go: so_far() is the combination. A stick or a trigger alone
    // is none unless `axis_alone`.
    bool update(bool axis_alone);
    [[nodiscard]] const key_combination &so_far() const { return got; }

private:
    key_combination got;
    std::vector<int> pads; // the pad each came from
};
