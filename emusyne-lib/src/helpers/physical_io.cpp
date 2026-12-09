#include "helpers/sys_interface.h"

#include "physical_io.h"

namespace
{

struct hid_semantic_mapping {
    std::string_view semantic;
    JKEYS key;
};

static constexpr hid_semantic_mapping hid_semantic_mappings[]{
    {"controller.up", DBCID_co_up},
    {"controller.down", DBCID_co_down},
    {"controller.left", DBCID_co_left},
    {"controller.right", DBCID_co_right},
    {"controller.fire1", DBCID_co_fire1},
    {"controller.fire2", DBCID_co_fire2},
    {"controller.fire3", DBCID_co_fire3},
    {"controller.fire4", DBCID_co_fire4},
    {"controller.fire5", DBCID_co_fire5},
    {"controller.fire6", DBCID_co_fire6},
    {"controller.face_north", DBCID_co_face_north},
    {"controller.face_east", DBCID_co_face_east},
    {"controller.face_south", DBCID_co_face_south},
    {"controller.face_west", DBCID_co_face_west},
    {"controller.shoulder_left", DBCID_co_shoulder_left},
    {"controller.shoulder_right", DBCID_co_shoulder_right},
    {"controller.shoulder_left2", DBCID_co_shoulder_left2},
    {"controller.shoulder_right2", DBCID_co_shoulder_right2},
    {"controller.start", DBCID_co_start},
    {"controller.select", DBCID_co_select},
    {"controller.stick_left_click", DBCID_co_stick_left},
    {"controller.stick_right_click", DBCID_co_stick_right},
    // A light gun's buttons take a pad's meanings, so their bindings and defaults are a controller's: its
    // d-pad and Start, the trigger on A (south), B on B (east), Reload on X (west).
    {"lightgun.up", DBCID_co_up},
    {"lightgun.down", DBCID_co_down},
    {"lightgun.left", DBCID_co_left},
    {"lightgun.right", DBCID_co_right},
    {"lightgun.start", DBCID_co_start},
    {"lightgun.trigger", DBCID_co_face_south},
    {"lightgun.b", DBCID_co_face_east},
    {"lightgun.reload", DBCID_co_face_west},
    {"chassis.power", DBCID_ch_power},
    {"chassis.reset", DBCID_ch_reset},
    {"chassis.pause", DBCID_ch_pause},
    {"chassis.difficulty.left", DBCID_ch_diff_left},
    {"chassis.difficulty.right", DBCID_ch_diff_right},
    {"chassis.television_type", DBCID_ch_color},
    {"chassis.game_select", DBCID_ch_game_select},
};

struct key_token_mapping {
    std::string_view token;
    JKEYS key;
};

static constexpr key_token_mapping key_token_mappings[]{
    {"0", JK_0},
    {"1", JK_1},
    {"2", JK_2},
    {"3", JK_3},
    {"4", JK_4},
    {"5", JK_5},
    {"6", JK_6},
    {"7", JK_7},
    {"8", JK_8},
    {"9", JK_9},
    {"a", JK_A},
    {"b", JK_B},
    {"c", JK_C},
    {"d", JK_D},
    {"e", JK_E},
    {"f", JK_F},
    {"g", JK_G},
    {"h", JK_H},
    {"i", JK_I},
    {"j", JK_J},
    {"k", JK_K},
    {"l", JK_L},
    {"m", JK_M},
    {"n", JK_N},
    {"o", JK_O},
    {"p", JK_P},
    {"q", JK_Q},
    {"r", JK_R},
    {"s", JK_S},
    {"t", JK_T},
    {"u", JK_U},
    {"v", JK_V},
    {"w", JK_W},
    {"x", JK_X},
    {"y", JK_Y},
    {"z", JK_Z},
    {"enter", JK_ENTER},
    {"escape", JK_ESC},
    {"backspace", JK_BACKSPACE},
    {"tab", JK_TAB},
    {"space", JK_SPACE},
    {"minus", JK_MINUS},
    {"equals", JK_EQUALS},
    {"bracket_left", JK_SQUARE_BRACKET_LEFT},
    {"bracket_right", JK_SQUARE_BRACKET_RIGHT},
    {"backslash", JK_SLASH_BW},
    {"semicolon", JK_SEMICOLON},
    {"apostrophe", JK_APOSTROPHE},
    {"grave", JK_TILDE},
    {"comma", JK_COMMA},
    {"period", JK_DOT},
    {"slash", JK_SLASH_FW},
    {"caps_lock", JK_CAPS},
    {"left_control", JK_CTRL},
    {"left_shift", JK_SHIFT},
    {"right_shift", JK_RSHIFT},
    {"left_alt", JK_OPTION},
    {"left_gui", JK_CMD},
    {"arrow_up", JK_UP},
    {"arrow_down", JK_DOWN},
    {"arrow_left", JK_LEFT},
    {"arrow_right", JK_RIGHT},
    {"numpad.0", JK_NUM0},
    {"numpad.1", JK_NUM1},
    {"numpad.2", JK_NUM2},
    {"numpad.3", JK_NUM3},
    {"numpad.4", JK_NUM4},
    {"numpad.5", JK_NUM5},
    {"numpad.6", JK_NUM6},
    {"numpad.7", JK_NUM7},
    {"numpad.8", JK_NUM8},
    {"numpad.9", JK_NUM9},
    {"numpad.enter", JK_NUM_ENTER},
    {"numpad.period", JK_NUM_DOT},
    {"numpad.plus", JK_NUM_PLUS},
    {"numpad.minus", JK_NUM_MINUS},
    {"numpad.divide", JK_NUM_DIVIDE},
    {"numpad.multiply", JK_NUM_STAR},
    {"numpad.clear", JK_NUM_CLEAR},
    {"num_lock", JK_NUM_LOCK},
    {"page_up", JK_PGUP},
    {"page_down", JK_PGDN},
    {"delete", JK_DEL},
    {"f1", JK_F1},
    {"f2", JK_F2},
    {"f3", JK_F3},
    {"f4", JK_F4},
    {"f5", JK_F5},
    {"f6", JK_F6},
    {"f7", JK_F7},
    {"f8", JK_F8},
    {"f9", JK_F9},
    {"f10", JK_F10},
    {"f11", JK_F11},
    {"f12", JK_F12},
};

}


JKEYS jkey_for_hid_semantic(std::string_view semantic_id) {
    for (const hid_semantic_mapping &candidate : hid_semantic_mappings)
        if (semantic_id == candidate.semantic) return candidate.key;
    return JK_NONE;
}

JKEYS jkey_for_hid_key_token(std::string_view token) {
    for (const key_token_mapping &candidate : key_token_mappings)
        if (token == candidate.token) return candidate.key;
    return JK_NONE;
}

std::string_view hid_key_token_for_jkey(JKEYS key) {
    for (const key_token_mapping &candidate : key_token_mappings)
        if (key == candidate.key) return candidate.token;
    return {};
}

void physical_io_device::move_from(physical_io_device &&other) noexcept {
    kind = other.kind;
    connected = other.connected;
    enabled = other.enabled;
    sys_ptr = other.sys_ptr;
    id = other.id;
    input = other.input;
    output = other.output;

    // Move the correct union member
    switch (kind) {
        case HID_CONTROLLER: new (&controller) JSM_CONTROLLER(std::move(other.controller)); break;
        case HID_REMOVABLE_STORAGE:
            new (&removable_storage) JSM_REMOVABLE_STORAGE(std::move(other.removable_storage));
            break;
        case HID_KEYBOARD: new (&keyboard) JSM_KEYBOARD(std::move(other.keyboard)); break;
        case HID_DISPLAY: new (&display) JSM_DISPLAY(std::move(other.display)); break;
        case HID_MOUSE: new (&mouse) JSM_MOUSE(std::move(other.mouse)); break;
        case HID_CHASSIS: new (&chassis) JSM_CHASSIS(std::move(other.chassis)); break;
        case HID_AUDIO_CHANNEL: new (&audio_channel) JSM_AUDIO_CHANNEL(std::move(other.audio_channel)); break;
        case HID_CART_PORT: new (&cartridge_port) JSM_CARTRIDGE_PORT(std::move(other.cartridge_port)); break;
        case HID_DISC_DRIVE: new (&disc_drive) JSM_DISC_DRIVE(std::move(other.disc_drive)); break;
        case HID_AUDIO_CASSETTE: new (&audio_cassette) JSM_AUDIO_CASSETTE(std::move(other.audio_cassette)); break;
        case HID_TOUCHSCREEN: new (&touchscreen) JSM_TOUCHSCREEN(std::move(other.touchscreen)); break;
        case HID_LIGHTGUN: new (&lightgun) JSM_LIGHTGUN(std::move(other.lightgun)); break;
        case HID_NVRAM: new (&nvram) JSM_NVRAM(std::move(other.nvram)); break;
        case HID_RTC: new (&rtc) JSM_RTC(std::move(other.rtc)); break;
        case HID_VOICE: new (&voice) JSM_VOICE(std::move(other.voice)); break;
        default: break;
    }

    // Reset source
    other.kind = IO_CLASSES{};
}

void physical_io_device::init(IO_CLASSES inkind, bool inenabled, bool inconnected, bool ininput, bool inoutput)
{
    kind = inkind;
    enabled = inenabled;
    connected = inconnected;
    sys_ptr = nullptr;
    input = ininput;
    output = inoutput;
    id = 0;
    switch (kind) {
        case HID_TOUCHSCREEN:
            new (&touchscreen) JSM_TOUCHSCREEN();
            break;
        case HID_LIGHTGUN:
            new (&lightgun) JSM_LIGHTGUN();
            break;
        case HID_CONTROLLER:
            new (&controller) JSM_CONTROLLER();
            break;
        case HID_REMOVABLE_STORAGE: new (&removable_storage) JSM_REMOVABLE_STORAGE(); break;
        case HID_DISPLAY:
            new (&display) JSM_DISPLAY();
            break;
        case HID_KEYBOARD:
            new (&keyboard) JSM_KEYBOARD();
            break;
        case HID_MOUSE:
            new (&mouse) JSM_MOUSE();
            break;
        case HID_CHASSIS:
            new (&chassis) JSM_CHASSIS();
            break;
        case HID_AUDIO_CHANNEL:
            new (&audio_channel) JSM_AUDIO_CHANNEL();
            break;
        case HID_CART_PORT:
            new (&cartridge_port) JSM_CARTRIDGE_PORT();
            break;
        case HID_DISC_DRIVE:
            new (&disc_drive) JSM_DISC_DRIVE();
            break;
        case HID_AUDIO_CASSETTE:
            new (&audio_cassette) JSM_AUDIO_CASSETTE();
            break;
        case HID_HEX_KEYPAD:
            new (&hex_keypad) JSM_HEX_KEYPAD();
            break;
        case HID_NVRAM:
            new (&nvram) JSM_NVRAM();
            break;
        case HID_RTC:
            new (&rtc) JSM_RTC();
            break;
        case HID_VOICE:
            new (&voice) JSM_VOICE();
            break;
        case HID_NONE:
            break;
    }
}

void physical_io_device::destroy_active_member() noexcept
{
    switch (kind) {
        case HID_TOUCHSCREEN:
            touchscreen.~JSM_TOUCHSCREEN();
            break;
        case HID_LIGHTGUN:
            lightgun.~JSM_LIGHTGUN();
            break;
        case HID_CONTROLLER:
            controller.~JSM_CONTROLLER();
            break;
        case HID_REMOVABLE_STORAGE: removable_storage.~JSM_REMOVABLE_STORAGE(); break;
        case HID_DISPLAY:
            display.~JSM_DISPLAY();
            break;
        case HID_KEYBOARD:
            keyboard.~JSM_KEYBOARD();
            break;
        case HID_MOUSE:
            mouse.~JSM_MOUSE();
            break;
        case HID_CHASSIS:
            chassis.~JSM_CHASSIS();
            break;
        case HID_AUDIO_CHANNEL:
            audio_cassette.~JSM_AUDIO_CASSETTE();
            //if (audio_channel.samples[0] != NULL) free(audio_channel.samples[0]);
            break;
        case HID_CART_PORT:
            cartridge_port.~JSM_CARTRIDGE_PORT();
            break;
        case HID_DISC_DRIVE:
            disc_drive.~JSM_DISC_DRIVE();
            break;
        case HID_AUDIO_CASSETTE:
            audio_cassette.~JSM_AUDIO_CASSETTE();
            break;
        case HID_HEX_KEYPAD:
            hex_keypad.~JSM_HEX_KEYPAD();
            break;
        case HID_NVRAM:
            nvram.~JSM_NVRAM();
            break;
        case HID_RTC:
            rtc.~JSM_RTC();
            break;
        case HID_VOICE:
            voice.~JSM_VOICE();
            break;
        case HID_NONE:
            break;
    }
}

physical_io_device::~physical_io_device()
{
    destroy_active_member();
}

void pio_new_button(JSM_CONTROLLER *cnt, const char *name, enum JKEYS common_id)
{
    HID_digital_button &b = cnt->digital_buttons.emplace_back();
    snprintf(b.name, sizeof(b.name), "%s", name);
    b.state = 0;
    b.id = 0;
    b.kind = DBK_BUTTON;
    b.common_id = common_id;
}

bool pio_bind_buttons(JSM_CONTROLLER &controller, std::vector<HID_digital_button *> &buttons,
    std::initializer_list<std::string_view> ids)
{
    buttons.clear();
    buttons.reserve(ids.size());
    for (std::string_view id : ids) {
        HID_digital_button *match{};
        for (HID_digital_button &button : controller.digital_buttons)
            if (id == button.name) {
                match = &button;
                break;
            }
        if (!match) {
            buttons.clear();
            return false;
        }
        buttons.push_back(match);
    }
    return true;
}
