#include "key_combination.h"
#include <algorithm>
#include <string_view>
#include <SDL3/SDL.h>

namespace {
struct modifier {
    ImGuiKey either, named, left, right; // named: "ModCtrl", as a binder that takes one key saves it
    const char *name, *other_name;
};
constexpr modifier modifiers[] = {
#if defined(__APPLE__)
    // ImGui's Ctrl is a Mac's Cmd, and its Super a Mac's Ctrl. The names are the Mac's keys'.
    {ImGuiMod_Super, ImGuiKey_ReservedForModSuper, ImGuiKey_LeftSuper, ImGuiKey_RightSuper, "Ctrl", nullptr},
    {ImGuiMod_Ctrl, ImGuiKey_ReservedForModCtrl, ImGuiKey_LeftCtrl, ImGuiKey_RightCtrl, "Cmd", "Super"},
#else
    {ImGuiMod_Ctrl, ImGuiKey_ReservedForModCtrl, ImGuiKey_LeftCtrl, ImGuiKey_RightCtrl, "Ctrl", nullptr},
    {ImGuiMod_Super, ImGuiKey_ReservedForModSuper, ImGuiKey_LeftSuper, ImGuiKey_RightSuper, "Super", "Cmd"},
#endif
    {ImGuiMod_Alt, ImGuiKey_ReservedForModAlt, ImGuiKey_LeftAlt, ImGuiKey_RightAlt, "Alt", nullptr},
    {ImGuiMod_Shift, ImGuiKey_ReservedForModShift, ImGuiKey_LeftShift, ImGuiKey_RightShift, "Shift", nullptr},
};

const modifier *modifier_of(const Binding &b) {
    if (b.source == BindingSource::Keyboard)
        for (const modifier &m : modifiers)
            if (b.key == m.either || b.key == m.named) return &m;
    return nullptr;
}

std::string_view trimmed(std::string_view text) {
    while (!text.empty() && text.front() == ' ') text.remove_prefix(1);
    while (!text.empty() && text.back() == ' ') text.remove_suffix(1);
    return text;
}

Binding part_from_ini(std::string_view text) {
    if (text.substr(0, 4) == "key:")
        for (const modifier &m : modifiers)
            if (text.substr(4) == m.name || (m.other_name && text.substr(4) == m.other_name)) return Binding::make_keyboard(m.either);
    return Binding::from_ini(std::string(text));
}

// Where the next input's text begins after the '+' at `plus`, or npos: an axis's own '+' joins nothing, nor does one in a
// device's name.
size_t next_part(std::string_view text, size_t plus) {
    const size_t at = text.find_first_not_of(' ', plus + 1);
    if (at == std::string_view::npos) return at;
    for (const std::string_view start : {"key:", "mouse:", "pad:", "axis:", "jbutton:", "jaxis:", "jhat:"})
        if (text.substr(at, start.size()) == start) return at;
    return std::string_view::npos;
}

// Whether the two are the same control of this computer's: a pad's named and unnamed, a modifier and either side's key.
bool same_control(const Binding &a, const Binding &b) {
    if (a.same_input(b)) return true;
    if (a.source != b.source) return false;
    if (a.source == BindingSource::Keyboard) {
        for (const modifier &m : modifiers) {
            const auto its = [&](ImGuiKey k) { return k == m.either || k == m.named || k == m.left || k == m.right; };
            if (its(a.key) && its(b.key) && (modifier_of(a) || modifier_of(b))) return true;
        }
        return false;
    }
    if ((a.source != BindingSource::GamepadButton && a.source != BindingSource::GamepadAxis) || a.named() == b.named()) return false;
    Binding x = a, y = b;
    x.device = y.device = {};
    return x.same_input(y) && a.pad_index(0) >= 0 && a.pad_index(0) == b.pad_index(0);
}
}

bool is_modifier(const Binding &b) { return modifier_of(b) != nullptr; }

bool key_combination::is_held() const {
    return !parts.empty() && std::ranges::all_of(parts, [](const Binding &b) { return b.is_held(); });
}

bool key_combination::has(BindingSource source) const {
    return std::ranges::any_of(parts, [&](const Binding &b) { return b.source == source; });
}

ImGuiKey key_combination::key() const {
    for (const Binding &b : parts)
        if (b.source == BindingSource::Keyboard && !is_modifier(b)) return b.key;
    return ImGuiKey_None;
}

bool key_combination::contains(const key_combination &other) const {
    if (other.is_none() || parts.size() <= other.parts.size()) return false;
    return std::ranges::all_of(other.parts, [&](const Binding &b) {
        return std::ranges::any_of(parts, [&](const Binding &mine) { return same_control(mine, b); });
    });
}

bool key_combination::can_be_completed() const {
    return std::ranges::any_of(parts, [](const Binding &b) { return !is_modifier(b) && !b.is_held(); });
}

std::string key_combination::display_name() const {
    if (parts.empty()) return Binding{}.display_name();
    std::string text;
    for (const Binding &b : parts) {
        const modifier *const m = modifier_of(b);
        text += (text.empty() ? "" : " + ") + (m ? std::string(m->name) : b.display_name());
    }
    return text;
}

std::string key_combination::to_ini() const {
    if (parts.empty()) return Binding{}.to_ini();
    std::string text;
    for (const Binding &b : parts) {
        const modifier *const m = modifier_of(b);
        text += (text.empty() ? "" : " + ") + (m && b.key == m->either ? std::string("key:") + m->name : b.to_ini());
    }
    return text;
}

key_combination key_combination::from_ini(const std::string &text) {
    key_combination got;
    const std::string_view all(text);
    size_t from = 0, plus = all.find('+');
    const auto add = [&](std::string_view part) {
        const Binding b = part_from_ini(part);
        if (b.is_none() || got.parts.size() == most) return false;
        if (std::ranges::none_of(got.parts, [&](const Binding &p) { return p.same_input(b); })) got.parts.push_back(b);
        return true;
    };
    for (; plus != std::string_view::npos; plus = all.find('+', plus + 1)) {
        const size_t next = next_part(all, plus);
        if (next == std::string_view::npos) continue;
        if (!add(trimmed(all.substr(from, plus - from)))) return {}; // one that is no input, and the whole is none
        from = next;
    }
    if (!add(from ? trimmed(all.substr(from)) : all)) return {};
    return got;
}

void combination_capture::begin() {
    got = {};
    pads.clear();
}

bool combination_capture::update(bool axis_alone) {
    for (const auto &[b, pad] : Binding::capture_all()) {
        if (got.parts.size() == key_combination::most ||
            std::ranges::any_of(got.parts, [&](const Binding &p) { return p.same_input(b); }))
            continue;
        got.parts.push_back(b);
        pads.push_back(pad);
    }
    bool let_go = false;
    for (size_t i = 0; i < got.parts.size(); ++i) let_go |= !got.parts[i].is_held(pads[i]);
    if (!let_go) return false;
    // With a button, a trigger may be held too; a stick pushed meanwhile is the thumb's way to the button.
    if (got.parts.size() > 1)
        std::erase_if(got.parts, [](const Binding &b) {
            return b.source == BindingSource::JoystickAxis ||
                   (b.source == BindingSource::GamepadAxis && b.gamepad_axis != SDL_GAMEPAD_AXIS_LEFT_TRIGGER &&
                    b.gamepad_axis != SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
        });
    if (got.parts.size() == 1 && got.parts[0].is_axis() && !axis_alone) {
        begin();
        return false;
    }
    std::ranges::stable_sort(got.parts, {}, [](const Binding &b) { return is_modifier(b) ? modifier_of(b) - modifiers : std::ssize(modifiers); });
    return true;
}
