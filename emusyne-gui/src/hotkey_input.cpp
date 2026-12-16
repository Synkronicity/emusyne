#include "hotkey_input.h"

void hotkey_input::new_frame(const AppSettings &from) {
    settings = &from;
    const auto of = [&](size_t i) -> const key_combination & { return from.get(static_cast<hotkey>(i)); };
    const bool had = combinations;
    combinations = any_held = false;
    for (size_t i = 0; i < hotkey_count; ++i) combinations |= of(i).parts.size() > 1;
    if (!combinations) {
        if (had) states = {};
        return;
    }
    // A binder waits for an input: what is held meanwhile is the binder's, also after it.
    const bool binding = Binding::capturing();
    for (size_t i = 0; i < hotkey_count; ++i) {
        const key_combination &c = of(i);
        state &s = states[i];
        u32 down = 0, completing = 0;
        bool only_modifiers = true;
        for (size_t p = 0; p < c.parts.size(); ++p) {
            const bool modifier = is_modifier(c.parts[p]);
            only_modifiers &= modifier;
            if (!c.parts[p].is_held()) continue;
            down |= 1u << p;
            if (!modifier) completing |= 1u << p;
        }
        if (only_modifiers) completing = down;
        const bool all = !c.is_none() && down == (1u << c.parts.size()) - 1;
        const bool came = all && (c.parts.size() == 1 ? c.parts[0].was_pressed() : (completing & ~s.down) != 0);
        s.down = down;
        s.pressed = false;
        if (!all) {
            s.pressed = s.waiting && !s.taken && !binding;
            s.complete = s.waiting = s.taken = false;
        } else if (binding) {
            s.taken = true;
            s.waiting = false;
        } else if (came && !s.complete) {
            s.complete = s.pressed = true;
        }
    }
    for (size_t i = 0; i < hotkey_count; ++i) {
        if (of(i).parts.size() < 2 || !states[i].complete) continue;
        any_held = true;
        for (size_t j = 0; j < hotkey_count; ++j) {
            if (!of(i).contains(of(j))) continue;
            states[j].taken = true;
            states[j].waiting = states[j].pressed = false;
        }
    }
    for (size_t j = 0; j < hotkey_count; ++j) {
        state &s = states[j];
        if (!s.pressed || !s.complete) continue; // not now, or let go
        for (size_t i = 0; i < hotkey_count; ++i)
            if (of(i).contains(of(j)) && of(i).can_be_completed()) {
                s.pressed = false;
                s.waiting = true;
                break;
            }
    }
}

bool hotkey_input::pressed(hotkey id) const {
    if (combinations) return states[static_cast<size_t>(id)].pressed;
    return settings && !settings->get(id).is_none() && settings->get(id).parts[0].was_pressed();
}

bool hotkey_input::held(hotkey id) const {
    if (!settings) return false;
    const key_combination &c = settings->get(id);
    if (!combinations) return c.is_held();
    const state &s = states[static_cast<size_t>(id)];
    return c.is_held() && !s.taken && (c.parts.size() == 1 || s.complete);
}
