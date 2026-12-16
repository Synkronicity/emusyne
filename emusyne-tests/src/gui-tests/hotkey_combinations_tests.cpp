// Hotkeys of several inputs held together: their text in the ini beside the one-input text every earlier version wrote;
// which hotkeys are pressed and held as keys and a controller's buttons go down and up; and the wait that takes a new one.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <initializer_list>
#include <string>
#include <thread>

#include <SDL3/SDL.h>

#include "app_settings.h"
#include "gamepad_input.h"
#include "hotkey_input.h"
#include "imgui.h"

namespace fs = std::filesystem;
// ImGui's own names for the Ctrl key: on a Mac it takes Ctrl for Super, and Cmd for Ctrl.
#if defined(__APPLE__)
static constexpr const char *right_ctrl_text = "key:RightSuper", *either_ctrl_text = "key:ModSuper";
#else
static constexpr const char *right_ctrl_text = "key:RightCtrl", *either_ctrl_text = "key:ModCtrl";
#endif
static int failures = 0;

static void expect(bool ok, const std::string &what, const std::string &detail = {}) {
    if (ok) return;
    ++failures;
    std::fprintf(stderr, "FAIL: %s %s\n", what.c_str(), detail.c_str());
}

static void texts() {
    // One input: as it was, also one that is no input.
    for (const char *const text : {"none", "key:Space", "key:LeftCtrl", "key:ModCtrl", "mouse:3", "pad:7", "axis:4:+:0.50", "axis:1:-:0.35:full",
                                   "pad:3@0300aa#1:Some + pad", "jbutton:5@0300aa#0:Stick", "jhat:1:Left@0300aa#0:Stick", "jaxis:2:+:0.00:full@0300aa#0:St+ick"}) {
        const key_combination c = key_combination::from_ini(text);
        expect(c.to_ini() == text && c.to_ini() == Binding::from_ini(text).to_ini(), "one input's text", std::string(text) + " -> " + c.to_ini());
        expect(c.parts.size() == (std::string_view(text) == "none" ? 0u : 1u), "one input", text);
    }
    for (const char *const text : {"", "key:NotAKey", "jbutton:3", "jhat:0:Sideways@0300aa#0:Stick"})
        expect(key_combination::from_ini(text).is_none(), "a text that is no input", text);
    // Several.
    for (const char *const text : {"key:Ctrl + key:Q", "key:Ctrl + key:Shift + key:F4", "pad:4 + pad:6", "pad:4 + axis:4:+:0.50", "key:LeftCtrl + key:Q",
                                   "pad:3@0300aa#1:A + B pad + pad:2@0300aa#1:A + B pad", "jbutton:5@0300aa#0:Stick + key:A", "key:A + mouse:4 + pad:1 + pad:2"}) {
        const key_combination c = key_combination::from_ini(text);
        expect(c.to_ini() == text, "several inputs' text", std::string(text) + " -> " + c.to_ini());
        expect(c.parts.size() >= 2, "several inputs", text);
    }
    const auto becomes = [](const char *text, const char *wanted) {
        expect(key_combination::from_ini(text).to_ini() == wanted, "a text by hand", std::string(text) + " -> " + key_combination::from_ini(text).to_ini());
    };
    becomes("key:Ctrl+key:Q", "key:Ctrl + key:Q");
    becomes("pad:4  +  pad:6 ", "pad:4 + pad:6");
    becomes("pad:4 + pad:4", "pad:4");
    becomes("key:Ctrl + key:NotAKey", "none"); // not Ctrl alone
    becomes("key:NotAKey + key:Q", "none");    // nor Q
    becomes("key:A + key:B + key:C + key:D + key:E", "none");
    expect(key_combination::from_ini("key:Ctrl + key:Q").display_name() == "Ctrl + Q", "a name", key_combination::from_ini("key:Ctrl + key:Q").display_name());
    expect(key_combination::from_ini("key:Ctrl + key:Q").key() == ImGuiKey_Q, "the key that is no modifier");
    expect(key_combination{}.display_name() == "(none)" && key_combination{}.is_none(), "none");
    expect(key_combination::from_ini("key:Ctrl + key:Q").contains(key_combination::from_ini(right_ctrl_text)), "Ctrl is either side's");
    expect(!key_combination::from_ini("key:A + key:B").contains(key_combination::from_ini("key:B + key:A")), "a combination does not contain itself");
}

static AppSettings *settings;
static hotkey_input hotkeys;
static SDL_Joystick *pad;

static void begin_frame() {
    for (SDL_Event e; SDL_PollEvent(&e);) gp::handle_event(e);
    gp::new_frame();
    ImGui::NewFrame();
    hotkeys.new_frame(*settings);
}

static std::string frame() {
    begin_frame();
    std::string now;
    for (size_t i = 0; i < hotkey_count; ++i)
        if (hotkeys.pressed(static_cast<hotkey>(i))) now += (now.empty() ? "" : " ") + std::string(hotkey_rows[i].key);
    ImGui::EndFrame();
    return now;
}

static void key(ImGuiKey k, bool down) {
    ImGuiIO &io = ImGui::GetIO();
    if (k == ImGuiKey_LeftCtrl || k == ImGuiKey_RightCtrl) io.AddKeyEvent(ImGuiMod_Ctrl, down);
    io.AddKeyEvent(k, down);
}
static void button(SDL_GamepadButton b, bool down) { SDL_SetJoystickVirtualButton(pad, b, down); SDL_UpdateJoysticks(); }

struct move {
    ImGuiKey k;
    bool down;
};
// Each step's keys go down or up, and the hotkeys pressed in that frame; and none in the frame after it.
struct step {
    std::initializer_list<move> moves;
    const char *pressed;
};
static void run(const char *what, std::initializer_list<std::pair<hotkey, const char *>> set, std::initializer_list<step> steps) {
    for (size_t i = 0; i < hotkey_count; ++i) settings->set(static_cast<hotkey>(i), key_combination{});
    for (const auto &[id, text] : set) settings->set(id, key_combination::from_ini(text));
    (void)frame();
    int n = 0;
    for (const step &s : steps) {
        ++n;
        for (const move &m : s.moves) key(m.k, m.down);
        const std::string now = frame(), next = frame();
        expect(now == s.pressed, what, "step " + std::to_string(n) + ": \"" + now + "\", not \"" + s.pressed + "\"");
        expect(next.empty(), what, "step " + std::to_string(n) + ", the frame after: \"" + next + "\"");
    }
}

static void who_wins() {
    constexpr ImGuiKey a = ImGuiKey_A, b = ImGuiKey_B, c = ImGuiKey_C, q = ImGuiKey_Q, ctrl = ImGuiKey_LeftCtrl, right_ctrl = ImGuiKey_RightCtrl;
    run("no combination: as the key goes down", {{hotkey::pause, "key:A"}, {hotkey::screenshot, "key:B"}},
        {{{{a, true}}, "pause"}, {{{b, true}}, "screenshot"}, {{{a, false}, {b, false}}, ""}});
    run("a key of a combination, let go without it", {{hotkey::exit, "key:A + key:B"}, {hotkey::pause, "key:A"}, {hotkey::screenshot, "key:C"}},
        {{{{a, true}}, ""}, {{{a, false}}, "pause"}, {{{c, true}}, "screenshot"}, {{{c, false}}, ""}});
    run("a combination, and neither of its keys", {{hotkey::exit, "key:A + key:B"}, {hotkey::pause, "key:A"}, {hotkey::screenshot, "key:B"}},
        {{{{a, true}}, ""}, {{{b, true}}, "exit"}, {{{b, false}}, ""}, {{{b, true}}, "exit"}, {{{a, false}}, ""}, {{{b, false}}, ""},
         {{{b, true}}, ""}, {{{a, true}}, "exit"}, {{{a, false}, {b, false}}, ""}, {{{a, true}, {b, true}}, "exit"}, {{{a, false}, {b, false}}, ""},
         {{{b, true}}, ""}, {{{b, false}}, "screenshot"}});
    run("a longer combination over a shorter", {{hotkey::exit, "key:A + key:B + key:C"}, {hotkey::pause, "key:A + key:B"}, {hotkey::screenshot, "key:C"}},
        {{{{a, true}}, ""}, {{{b, true}}, ""}, {{{c, true}}, "exit"}, {{{a, false}, {b, false}, {c, false}}, ""}, {{{a, true}, {b, true}}, ""}, {{{b, false}}, "pause"},
         {{{a, false}}, ""}});
    run("a modifier is held first", {{hotkey::exit, "key:Ctrl + key:Q"}, {hotkey::save_state, "key:Q"}},
        {{{{q, true}}, "save_state"}, {{{ctrl, true}}, ""}, {{{q, false}, {ctrl, false}}, ""}, {{{ctrl, true}}, ""}, {{{q, true}}, "exit"}, {{{q, false}}, ""},
         {{{q, true}}, "exit"}, {{{q, false}, {ctrl, false}}, ""}, {{{right_ctrl, true}, {q, true}}, "exit"}, {{{q, false}, {right_ctrl, false}}, ""}});
    run("two hotkeys of the same inputs", {{hotkey::exit, "key:A + key:B"}, {hotkey::pause, "key:B + key:A"}},
        {{{{a, true}}, ""}, {{{b, true}}, "pause exit"}, {{{a, false}, {b, false}}, ""}});

    // Held: a key of a combination is held until the combination is complete, and not again until it is let go.
    for (size_t i = 0; i < hotkey_count; ++i) settings->set(static_cast<hotkey>(i), key_combination{});
    settings->set(hotkey::fast_forward, key_combination::from_ini("key:A"));
    settings->set(hotkey::exit, key_combination::from_ini("key:A + key:B"));
    const auto held = [&](ImGuiKey k, bool down, bool forward, bool combination, const char *what) {
        key(k, down);
        (void)frame();
        expect(hotkeys.held(hotkey::fast_forward) == forward && hotkeys.held(hotkey::exit) == combination && hotkeys.combination_held() == combination, "held", what);
    };
    held(a, true, true, false, "its key alone");
    held(b, true, false, true, "the combination");
    held(b, false, false, false, "its key after the combination");
    held(a, false, false, false, "let go");
    held(a, true, true, false, "its key again");
    held(a, false, false, false, "let go again");
}

static void a_controller() {
    for (size_t i = 0; i < hotkey_count; ++i) settings->set(static_cast<hotkey>(i), key_combination{});
    settings->set(hotkey::exit, key_combination::from_ini("pad:4 + pad:6"));
    settings->set(hotkey::screenshot, key_combination::from_ini("pad:4@" + gp::device(0).guid + "#0:By name")); // the same button
    (void)frame();
    const auto press = [&](SDL_GamepadButton b, bool down, const char *wanted, const char *what) {
        button(b, down);
        const std::string now = frame();
        expect(now == wanted, what, "\"" + now + "\", not \"" + wanted + "\"");
    };
    press(SDL_GAMEPAD_BUTTON_BACK, true, "", "Back");
    press(SDL_GAMEPAD_BUTTON_START, true, "exit", "Back + Start");
    press(SDL_GAMEPAD_BUTTON_START, false, "", "Start up");
    press(SDL_GAMEPAD_BUTTON_BACK, false, "", "Back up after the combination");
    press(SDL_GAMEPAD_BUTTON_BACK, true, "", "Back again");
    press(SDL_GAMEPAD_BUTTON_BACK, false, "screenshot", "Back up, without the combination");
}

// What the wait takes: each step's inputs change, then a frame with the wait.
static std::string waited(std::initializer_list<std::initializer_list<std::pair<int, bool>>> steps, bool axis_alone = false) {
    combination_capture wait;
    wait.begin();
    begin_frame();
    (void)wait.update(axis_alone);
    ImGui::EndFrame();
    std::string got = "nothing";
    for (const auto &moves : steps) {
        for (const auto &[what, down] : moves) {
            if (what == ImGuiMod_Ctrl) key(ImGuiMod_Ctrl, down);
            else if (what >= 2000) SDL_SetJoystickVirtualAxis(pad, what - 2000, down ? SDL_JOYSTICK_AXIS_MAX : what - 2000 >= SDL_GAMEPAD_AXIS_LEFT_TRIGGER ? SDL_JOYSTICK_AXIS_MIN : Sint16(0)), SDL_UpdateJoysticks();
            else if (what >= 1000) button(static_cast<SDL_GamepadButton>(what - 1000), down);
            else key(static_cast<ImGuiKey>(what), down);
        }
        begin_frame();
        for (size_t i = 0; i < hotkey_count; ++i) expect(!hotkeys.pressed(static_cast<hotkey>(i)), "no hotkey while one is chosen", std::string(hotkey_rows[i].key));
        if (wait.update(axis_alone)) got = wait.so_far().to_ini();
        ImGui::EndFrame();
        if (got != "nothing") break;
    }
    for (int k = ImGuiKey_A; k <= ImGuiKey_F12; ++k) if (ImGui::IsKeyDown(static_cast<ImGuiKey>(k))) key(static_cast<ImGuiKey>(k), false);
    key(ImGuiKey_LeftCtrl, false);
    key(ImGuiKey_LeftShift, false);
    for (int b = 0; b < SDL_GAMEPAD_BUTTON_COUNT; ++b) button(static_cast<SDL_GamepadButton>(b), false);
    expect(frame().empty() && frame().empty(), "what chose a hotkey is not a press of it");
    return got;
}

static void choosing() {
    constexpr int ctrl = ImGuiKey_LeftCtrl, shift = ImGuiKey_LeftShift, q = ImGuiKey_Q, f4 = ImGuiKey_F4;
    constexpr int back = 1000 + SDL_GAMEPAD_BUTTON_BACK, start = 1000 + SDL_GAMEPAD_BUTTON_START, lt = 2000 + SDL_GAMEPAD_AXIS_LEFT_TRIGGER, stick = 2000 + SDL_GAMEPAD_AXIS_LEFTX;
    for (size_t i = 0; i < hotkey_count; ++i) settings->set(static_cast<hotkey>(i), key_combination{});
    settings->set(hotkey::exit, key_combination::from_ini("pad:4 + pad:6"));
    settings->set(hotkey::pause, key_combination::from_ini("key:F4"));
    const auto is = [](const std::string &got, const char *wanted, const char *what) { expect(got == wanted, what, "\"" + got + "\", not \"" + wanted + "\""); };
    is(waited({{{f4, true}}}), "nothing", "held: not yet");
    is(waited({{{f4, true}}, {{f4, false}}}), "key:F4", "a key");
    is(waited({{{ctrl, true}}, {{q, true}}, {{q, false}}}), "key:Ctrl + key:Q", "Ctrl + Q");
    is(waited({{{q, true}}, {{ctrl, true}}, {{shift, true}}, {{ctrl, false}}}), "key:Ctrl + key:Shift + key:Q", "in another order");
    is(waited({{{ctrl, true}}, {{ctrl, false}}}), "key:Ctrl", "Ctrl alone");
    is(waited({{{ImGuiMod_Ctrl, true}, {q, true}}, {{q, false}}}), "key:Ctrl + key:Q", "Ctrl + Q, neither side's Ctrl told");
    key(ImGuiMod_Ctrl, false);
    (void)frame();
    is(waited({{{back, true}}, {{start, true}}, {{back, false}}}), "pad:4 + pad:6", "Back + Start");
    is(waited({{{back, true}, {start, true}}, {{start, false}}}), "pad:4 + pad:6", "Back + Start at once");
    is(waited({{{back, true}}, {{lt, true}}, {{lt, false}}}), "pad:4 + axis:4:+:0.50", "Back + the left trigger");
    is(waited({{{lt, true}}, {{lt, false}}}), "nothing", "a trigger alone");
    is(waited({{{lt, true}}, {{lt, false}}}, true), "axis:4:+:0.50", "a trigger alone, where one may be");
    is(waited({{{stick, true}}, {{back, true}}, {{back, false}}}), "pad:4", "a stick pushed meanwhile");
    SDL_SetJoystickVirtualAxis(pad, SDL_GAMEPAD_AXIS_LEFTX, 0);

    // The binders that take one input still do, Ctrl as before.
    begin_frame();
    (void)Binding::capture_any();
    ImGui::EndFrame();
    key(ImGuiKey_LeftCtrl, true);
    begin_frame();
    is(Binding::capture_any().to_ini(), either_ctrl_text, "one input: Ctrl");
    ImGui::EndFrame();
    key(ImGuiKey_LeftCtrl, false);
    button(SDL_GAMEPAD_BUTTON_START, true);
    begin_frame();
    is(Binding::capture_any().to_ini(), "pad:6", "one input: a button");
    ImGui::EndFrame();
    button(SDL_GAMEPAD_BUTTON_START, false);
    (void)frame();
}

int main() {
    const fs::path folder = fs::temp_directory_path() / ("emusyne-hotkeys-test-" + std::to_string(std::hash<std::thread::id>{}(std::this_thread::get_id())));
    fs::remove_all(folder);
    fs::create_directories(folder);
#if defined(_WIN32)
    _putenv_s("APPDATA", folder.string().c_str());
#else
    setenv("HOME", folder.c_str(), 1);
    setenv("XDG_CONFIG_HOME", folder.c_str(), 1);
#endif
    if (AppSettings().ini_path().rfind(folder.string(), 0) != 0) return 1;

    ImGui::CreateContext();
    ImGuiIO &io = ImGui::GetIO();
    io.DisplaySize = {1280, 800};
    io.IniFilename = nullptr;
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;

    // One controller, the test's own: this computer's are left out.
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_IGNORE_DEVICES_EXCEPT, "0x4a53/0x0001");
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (!SDL_Init(SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "FAIL: SDL: %s\n", SDL_GetError());
        return 1;
    }
    SDL_VirtualJoystickDesc desc;
    SDL_INIT_INTERFACE(&desc);
    desc.type = SDL_JOYSTICK_TYPE_GAMEPAD;
    desc.vendor_id = 0x4a53;
    desc.product_id = 0x0001;
    desc.naxes = SDL_GAMEPAD_AXIS_COUNT;
    desc.nbuttons = SDL_GAMEPAD_BUTTON_COUNT;
    desc.button_mask = (1u << SDL_GAMEPAD_BUTTON_COUNT) - 1;
    desc.axis_mask = (1u << SDL_GAMEPAD_AXIS_COUNT) - 1;
    desc.name = "Test pad";
    pad = SDL_OpenJoystick(SDL_AttachVirtualJoystick(&desc));
    if (pad) for (const SDL_GamepadAxis t : {SDL_GAMEPAD_AXIS_LEFT_TRIGGER, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER}) SDL_SetJoystickVirtualAxis(pad, t, SDL_JOYSTICK_AXIS_MIN);
    gp::init();

    AppSettings own;
    settings = &own;
    own.load();
    for (int i = 0; i < 3; ++i) (void)frame();
    expect(pad && gp::count() == 1, "the test's own controller", std::to_string(gp::count()));

    texts();
    who_wins();
    if (pad && gp::count() == 1) {
        a_controller();
        choosing();
    }

    ImGui::DestroyContext();
    SDL_Quit();
    fs::remove_all(folder);
    std::printf("hotkey combinations: %s\n", failures ? "FAILED" : "all checks passed");
    return failures ? 1 : 0;
}
