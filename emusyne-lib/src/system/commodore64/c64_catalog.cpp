#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/commodore64/c64_bus.h"

#include "system/commodore64/c64_catalog.h"
namespace
{

CT_CONTROLS(joystick_controls,
    CT_CONT_DPAD,
    CT_CONT_FIRE1("fire", "Fire"),
);

CT_LAYOUT_DESCRIPTION(joystick_layout, "Commodore joystick", 5.5f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_SIZED("fire", "FIRE", 4, 1, 1.5f, 1),
    CT_LAYOUT_DOWN(2),
);

CT_ATTACHMENT_CONTRACT(joystick_contract, "commodore.joystick", "Commodore joystick port");

CT_ENDPOINTS(joystick_endpoints, CT_ENDPOINT("computer", "commodore.joystick", C64::joystick_device::bind_endpoint));

CT_INTERFACES(joystick_interfaces,
    CT_HID_INTERFACE("controls", "Commodore joystick", HID_CONTROLLER,
        C64::joystick_device::bind_hid, joystick_controls, joystick_layout));

CT_DEVICE_TYPE(joystick, "c64.joystick", "Commodore joystick",
    CT_FACTORY(C64::joystick_device::create, C64::joystick_device::release),
    CT_POWER(C64::joystick_device::power_on, C64::joystick_device::power_off),
    CT_ENDPOINT_LIST(joystick_endpoints), CT_INTERFACE_LIST(joystick_interfaces));

CT_CONTROLS(keyboard_controls,
    CT_KEY(left_arrow, "Left arrow", JK_LEFT),
    CT_KEYS_1_0,
    CT_KEY(plus, "+", JK_NUM_PLUS),
    CT_KEY(minus, "-", JK_MINUS),
    CT_KEY(pound, "GBP", JK_SQUARE_BRACKET_RIGHT),
    CT_KEY(clear, "CLR", JK_NUM_CLEAR),
    CT_KEY(delete, "DEL", JK_BACKSPACE),
    CT_KEY_F1,
    CT_KEY(control, "CTRL", JK_CTRL),
    CT_KEYS_Q_P,
    CT_KEY(at, "@", JK_SQUARE_BRACKET_LEFT),
    CT_KEY(star, "*", JK_NUM_STAR),
    CT_KEY(up_arrow, "Up arrow", JK_UP),
    CT_KEY_F3,
    CT_KEY(run_stop, "RUN/STOP", JK_ESC),
    CT_KEYS_A_L,
    CT_KEY(colon, ":", JK_APOSTROPHE),
    CT_KEY(semicolon, ";", JK_SEMICOLON),
    CT_KEY(equals, "=", JK_EQUALS),
    CT_KEY(return, "RETURN", JK_ENTER),
    CT_KEY_F5,
    CT_KEY(commodore, "C=", JK_CMD),
    CT_KEY(left_shift, "SHIFT", JK_SHIFT),
    CT_KEYS_Z_M,
    CT_KEY(comma, ",", JK_COMMA),
    CT_KEY(period, ".", JK_DOT),
    CT_KEY(slash, "/", JK_SLASH_FW),
    CT_KEY(right_shift, "SHIFT", JK_RSHIFT),
    CT_KEY_F7,
    CT_KEY(space, "SPACE", JK_SPACE),
    CT_KEY(cursor_down, "Cursor down", JK_DOWN),
    CT_KEY(cursor_right, "Cursor right", JK_RIGHT),
);

#define C64_LAYOUT(id_value, label_value, x_value, y_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
    }

#define C64_LAYOUT_W(id_value, label_value, x_value, y_value, width_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
        .width = width_value, \
    }

#define C64_LAYOUT_T(id_value, label_value, x_value, y_value, width_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
        .width = width_value, \
        .virtual_toggle = true, \
    }

#define C64_LAYOUT_S(id_value, label_value, shifted_value, x_value, y_value) \
    { \
        .control_id = {id_value}, .label = label_value, .shifted_label = shifted_value, \
        .x = x_value, .y = y_value, \
    }

#define C64_LAYOUT_SW(id_value, label_value, shifted_value, x_value, y_value, width_value) \
    { \
        .control_id = {id_value}, .label = label_value, .shifted_label = shifted_value, \
        .x = x_value, .y = y_value, .width = width_value, \
    }

#define C64_LETTER(id_value, label_value, shifted_value, x_value, y_value) \
    C64_LAYOUT_S(#id_value, label_value, shifted_value, x_value, y_value)

CT_LAYOUT_DESCRIPTION(keyboard_layout, "Commodore 64 keyboard", 18.1f, 5,
    C64_LAYOUT("left_arrow", "<-", 0, 0),
    C64_LAYOUT_S("1", "1", "!", 1, 0),
    C64_LAYOUT_S("2", "2", "\"", 2, 0),
    C64_LAYOUT_S("3", "3", "#", 3, 0),
    C64_LAYOUT_S("4", "4", "$", 4, 0),
    C64_LAYOUT_S("5", "5", "%", 5, 0),
    C64_LAYOUT_S("6", "6", "&", 6, 0),
    C64_LAYOUT_S("7", "7", "'", 7, 0),
    C64_LAYOUT_S("8", "8", "(", 8, 0),
    C64_LAYOUT_S("9", "9", ")", 9, 0),
    C64_LAYOUT("0", "0", 10, 0),
    C64_LAYOUT("plus", "+", 11, 0),
    C64_LAYOUT("minus", "-", 12, 0),
    C64_LAYOUT("pound", "GBP", 13, 0),
    C64_LAYOUT_SW("clear", "CLR", "HOME", 14, 0, 1.3f),
    C64_LAYOUT_SW("delete", "DEL", "INST", 15.3f, 0, 1.3f),
    C64_LAYOUT_S("f1", "F1", "F2", 17.1f, 0),

    C64_LAYOUT_T("control", "CTRL", 0, 1, 1.5f),
    C64_LETTER(q, "Q", "q", 1.5f, 1),
    C64_LETTER(w, "W", "w", 2.5f, 1),
    C64_LETTER(e, "E", "e", 3.5f, 1),
    C64_LETTER(r, "R", "r", 4.5f, 1),
    C64_LETTER(t, "T", "t", 5.5f, 1),
    C64_LETTER(y, "Y", "y", 6.5f, 1),
    C64_LETTER(u, "U", "u", 7.5f, 1),
    C64_LETTER(i, "I", "i", 8.5f, 1),
    C64_LETTER(o, "O", "o", 9.5f, 1),
    C64_LETTER(p, "P", "p", 10.5f, 1),
    C64_LAYOUT_S("at", "@", "♠", 11.5f, 1),
    C64_LAYOUT("star", "*", 12.5f, 1),
    C64_LAYOUT_S("up_arrow", "^", "π", 13.5f, 1),
    C64_LAYOUT_S("f3", "F3", "F4", 17.1f, 1),

    C64_LAYOUT_W("run_stop", "STOP", 0, 2, 1.5f),
    C64_LETTER(a, "A", "a", 1.5f, 2),
    C64_LETTER(s, "S", "s", 2.5f, 2),
    C64_LETTER(d, "D", "d", 3.5f, 2),
    C64_LETTER(f, "F", "f", 4.5f, 2),
    C64_LETTER(g, "G", "g", 5.5f, 2),
    C64_LETTER(h, "H", "h", 6.5f, 2),
    C64_LETTER(j, "J", "j", 7.5f, 2),
    C64_LETTER(k, "K", "k", 8.5f, 2),
    C64_LETTER(l, "L", "l", 9.5f, 2),
    C64_LAYOUT_S("colon", ":", "[", 10.5f, 2),
    C64_LAYOUT_S("semicolon", ";", "]", 11.5f, 2),
    C64_LAYOUT("equals", "=", 12.5f, 2),
    C64_LAYOUT_W("return", "RET", 13.5f, 2, 1.8f),
    C64_LAYOUT_S("f5", "F5", "F6", 17.1f, 2),

    C64_LAYOUT_T("commodore", "C=", 0, 3, 1.3f),
    C64_LAYOUT_T("left_shift", "SHFT", 1.3f, 3, 1.5f),
    C64_LETTER(z, "Z", "z", 2.8f, 3),
    C64_LETTER(x, "X", "x", 3.8f, 3),
    C64_LETTER(c, "C", "c", 4.8f, 3),
    C64_LETTER(v, "V", "v", 5.8f, 3),
    C64_LETTER(b, "B", "b", 6.8f, 3),
    C64_LETTER(n, "N", "n", 7.8f, 3),
    C64_LETTER(m, "M", "m", 8.8f, 3),
    C64_LAYOUT_S("comma", ",", "<", 9.8f, 3),
    C64_LAYOUT_S("period", ".", ">", 10.8f, 3),
    C64_LAYOUT_S("slash", "/", "?", 11.8f, 3),
    C64_LAYOUT_T("right_shift", "SHFT", 12.8f, 3, 1.7f),
    C64_LAYOUT_S("f7", "F7", "F8", 17.1f, 3),

    C64_LAYOUT_W("space", "SPACE", 4, 4, 7),
    C64_LAYOUT_S("cursor_down", "v", "^", 13, 4),
    C64_LAYOUT_S("cursor_right", ">", "<", 14, 4),
);

#undef C64_LAYOUT
#undef C64_LAYOUT_W
#undef C64_LAYOUT_T
#undef C64_LAYOUT_S
#undef C64_LAYOUT_SW
#undef C64_LETTER

CT_CONTROLS(chassis_controls,
    CT_CHASSIS_POWER,
    CT_CHASSIS_RESET,
);

CT_EXTENSIONS(program_extensions, ".prg");

CT_RESOURCES(resources, CT_MEDIA_RESOURCE("program", "Commodore 64 PRG", program_extensions));

CT_PORTS(ports,
    CT_PORT("joystick.1", "Joystick port 1", "commodore.joystick", C64::bind_joystick_port),
    CT_PORT("joystick.2", "Joystick port 2", "commodore.joystick", C64::bind_joystick_port));

CT_INTERFACES(interfaces,
    CT_HID_INTERFACE("keyboard", "Built-in keyboard", HID_KEYBOARD,
        CT_BIND(C64::core, keyboard.pio), keyboard_controls, keyboard_layout),
    CT_CONTROL_INTERFACE("chassis", "Computer controls", HID_CHASSIS,
        CT_BIND(C64::core, pios.chassis), chassis_controls),
    CT_RESOURCE_INTERFACE("program_loader", "PRG loader", HID_CART_PORT,
        CT_BIND(C64::core, pios.program_loader), "program"),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(C64::core, pios.display)),
    CT_INTERFACE("audio", "Audio", HID_AUDIO_CHANNEL, CT_BIND(C64::core, pios.audio)));

DEVICE_WITH_PORTS("c64.computer", "Commodore 64");

CT_INTERFACES(light_pen_interfaces,
    CT_INTERFACE("touchscreen", "Light pen position/contact", HID_TOUCHSCREEN,
                 CT_BIND(C64::core, pios.light_pen)));
CT_DEVICE_TYPE(light_pen, "c64.light_pen", "Commodore 64 light pen",
    CT_INTERFACE_LIST(light_pen_interfaces));

CT_CHOICES(light_pen_choices,
    CT_CHOICE("disabled", "Disabled", 0),
    CT_CHOICE("enabled", "Enabled (pointer/touch)", 1));
CT_CONFIG_FIELDS(configuration,
    CT_CHOICE_FIELD("light_pen", "Light pen", CT_DEFAULT("disabled"), light_pen_choices));

CT_LAUNCH_RESOURCES(launch_resources,
    CT_LAUNCH_RESOURCE("program", "PRG program", "c64.computer", "program"));

CT_FIRMWARE_FILES(firmware_files,
    CT_FIRMWARE_FILE("c64 r2.u3", "89878cea0a268734696de11c4bae593eaaa506465d2029d619c0e0cbccdfa62d", "BASIC ROM"),
    CT_FIRMWARE_FILE("c64 r2.u4", "675cf19a3e04bf68e41cc7a9010b353e51845ed9069db65496c52b79f1e1385f", "Kernal ROM"),
    CT_FIRMWARE_FILE("c64 r2.u5", "fd0d53b8480e86163ac98998976c72cc58d5dd8eb824ed7b829774e74213b420", "Chargen ROM"));
CT_FIRMWARE(firmware, "commodore64", firmware_files);

CT_OPTIONS(options,
    CT_CORE_OPTION_ACTION("load_selected_file", "Load selected file", CT_OPTION_CATEGORY("Media")));

MODES(
    CT_CORE_MODE("c64.ntsc", "Commodore 64 (NTSC)", jsm::systems::COMMODORE64, "c64.computer",
        CT_MODE_CONFIGURATION(configuration),
        CT_MODE_OPTIONS(options), CT_MODE_FIRMWARE(firmware), CT_MODE_LAUNCH_RESOURCES(launch_resources),
        CT_MODE_AUTO_EXTENSIONS(program_extensions)),
    CT_CORE_MODE("c64.pal", "Commodore 64 (PAL)", jsm::systems::COMMODORE64_PAL, "c64.computer",
        CT_MODE_CONFIGURATION(configuration),
        CT_MODE_OPTIONS(options), CT_MODE_FIRMWARE(firmware), CT_MODE_LAUNCH_RESOURCES(launch_resources)),
);

COMPUTER_FAMILY("c64", "Commodore 64", "Commodore");

}

REGISTER_HARDWARE(c64, family, joystick_contract, joystick, light_pen, device);

bool c64_system_config_from_request(const machine_construction_request &request,
    system_config &config, configuration_error &error) {
    error.clear();
    if (!request.family || request.family->id != catalog_id{"c64"})
        return configuration_fail(error, CFE_unknown_family, "c64", "not a C64 construction request");
    if (!request.mode || (request.mode->id != catalog_id{"c64.pal"} && request.mode->id != catalog_id{"c64.ntsc"}))
        return configuration_fail(error, CFE_unknown_mode, "c64", "not a supported C64 mode");
    i64 enabled;
    if (!resolved_choice_numeric_value(*request.mode, request.configuration, {"light_pen"}, enabled, error)) return false;
    config = {};
    config.c64_light_pen = enabled != 0;
    return true;
}
