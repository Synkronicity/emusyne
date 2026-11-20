#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/galaksija/galaksija_bus.h"

#include "system/galaksija/galaksija_catalog.h"
namespace
{

CT_CONTROLS(keyboard_controls,
    CT_KEYS_A_Z,
    CT_KEYS_ARROWS,
    CT_KEY(space, "Space", JK_SPACE),
    CT_KEYS_0_9,
    CT_KEY(semicolon, ";", JK_SEMICOLON),
    CT_KEY(comma, ",", JK_COMMA),
    CT_KEY(equals, "=", JK_EQUALS),
    CT_KEY(period, ".", JK_DOT),
    CT_KEY(slash, "/", JK_SLASH_FW),
    CT_KEY(enter, "Enter", JK_ENTER),
    CT_KEY(backspace, "Backspace", JK_BACKSPACE),
    CT_KEY(shift, "Shift", JK_SHIFT),
    CT_KEYS_F1_F2,
    CT_KEY(apostrophe, "'", JK_APOSTROPHE),
    CT_KEY(escape, "Esc", JK_ESC),
);

#define GAL_LAYOUT(id_value, label_value, x_value, y_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
    }

#define GAL_LAYOUT_W(id_value, label_value, x_value, y_value, width_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
        .width = width_value, \
    }

#define GAL_LAYOUT_T(id_value, label_value, x_value, y_value, width_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
        .width = width_value, \
        .virtual_toggle = true, \
    }

#define GAL_LAYOUT_S(id_value, label_value, shifted_value, x_value, y_value) \
    { \
        .control_id = {id_value}, .label = label_value, .shifted_label = shifted_value, \
        .x = x_value, .y = y_value, \
    }

CT_LAYOUT_DESCRIPTION(keyboard_layout, "Galaksija keyboard", 14, 5,
    GAL_LAYOUT("escape", "ESC", 0, 0),
    GAL_LAYOUT_S("1", "1", "!", 1, 0),
    GAL_LAYOUT_S("2", "2", "@", 2, 0),
    GAL_LAYOUT_S("3", "3", "#", 3, 0),
    GAL_LAYOUT_S("4", "4", "$", 4, 0),
    GAL_LAYOUT_S("5", "5", "%", 5, 0),
    GAL_LAYOUT_S("6", "6", "^", 6, 0),
    GAL_LAYOUT_S("7", "7", "&", 7, 0),
    GAL_LAYOUT_S("8", "8", "*", 8, 0),
    GAL_LAYOUT_S("9", "9", "(", 9, 0),
    GAL_LAYOUT_S("0", "0", ")", 10, 0),
    GAL_LAYOUT_S("equals", "=", "+", 11, 0),
    GAL_LAYOUT_W("backspace", "DEL", 12, 0, 1.5f),

    CT_KEY_LAYOUT_Q_P(.5f, 1),
    GAL_LAYOUT("f1", "F1", 11, 1),
    GAL_LAYOUT("f2", "F2", 12, 1),

    CT_KEY_LAYOUT_A_L(1, 2),
    GAL_LAYOUT_S("semicolon", ";", ":", 10, 2),
    GAL_LAYOUT_S("apostrophe", "'", "\"", 11, 2),
    GAL_LAYOUT_W("enter", "RET", 12, 2, 1.5f),

    GAL_LAYOUT_T("shift", "SHIFT", 0, 3, 1.7f),
    CT_KEY_LAYOUT_Z_M(1.7f, 3),
    GAL_LAYOUT_S("comma", ",", "<", 8.7f, 3),
    GAL_LAYOUT_S("period", ".", ">", 9.7f, 3),
    GAL_LAYOUT_S("slash", "/", "?", 10.7f, 3),
    GAL_LAYOUT("up", "^", 12, 3),

    GAL_LAYOUT_W("space", "SPACE", 3, 4, 6),
    GAL_LAYOUT("left", "<", 11, 4),
    GAL_LAYOUT("down", "v", 12, 4),
    GAL_LAYOUT("right", ">", 13, 4),
);

#undef GAL_LAYOUT
#undef GAL_LAYOUT_W
#undef GAL_LAYOUT_T
#undef GAL_LAYOUT_S

CT_CONTROLS(chassis_controls,
    CT_CHASSIS_POWER,
);

CT_INTERFACES(interfaces,
    CT_HID_INTERFACE("keyboard", "Built-in keyboard", HID_KEYBOARD,
        CT_BIND(galaksija::core, pios.keyboard), keyboard_controls, keyboard_layout),
    CT_CONTROL_INTERFACE("chassis", "Computer controls", HID_CHASSIS,
        CT_BIND(galaksija::core, pios.chassis), chassis_controls),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(galaksija::core, pios.display)),
    CT_INTERFACE("audio", "Audio", HID_AUDIO_CHANNEL, CT_BIND(galaksija::core, pios.audio)));

CT_DEVICE(device, "galaksija.computer", "Galaksija", {}, interfaces, {});

CT_FIRMWARE_FILES(firmware_files,
    CT_FIRMWARE_FILE("CHRGEN_MIPRO.bin", "9084463cf766f9082e93bfa002888b7acb102b5f29fe282386fb4bacaa4a523c", "Character generator ROM"),
    CT_FIRMWARE_FILE("ROM_A_28.bin", "a28fdb91262a7612251c8d2b216797414aa36b2f4276d613777b5aca7e35860b", "ROM A"));
CT_FIRMWARE(firmware, "galaksija", firmware_files);

MODES(
    CT_CORE_MODE("galaksija.original", "Galaksija", jsm::systems::GALAKSIJA, "galaksija.computer",
        CT_MODE_FIRMWARE(firmware)),
);

COMPUTER_FAMILY("galaksija", "Galaksija", "Voja Antonić");

}

REGISTER_HARDWARE(galaksija, family, device);
