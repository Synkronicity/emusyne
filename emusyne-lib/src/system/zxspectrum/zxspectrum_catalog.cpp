#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/zxspectrum/zxspectrum_bus.h"

#include "system/zxspectrum/zxspectrum_catalog.h"
namespace
{

CT_CONTROLS(keyboard_controls,
    CT_KEYS_1_0,
    CT_KEYS_Q_P,
    CT_KEYS_A_L,
    CT_KEY(enter, "ENTER", JK_ENTER),
    CT_KEY(caps_shift, "CAPS SHIFT", JK_CAPS),
    CT_KEYS_Z_M,
    CT_KEY(symbol_shift, "SYMBOL SHIFT", JK_SHIFT),
    CT_KEY(space, "SPACE", JK_SPACE),
);

#define ZX_LAYOUT(id_value, label_value, x_value, y_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
    }

#define ZX_LAYOUT_W(id_value, label_value, x_value, y_value, width_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
        .width = width_value, \
    }

#define ZX_LAYOUT_T(id_value, label_value, x_value, y_value, width_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
        .width = width_value, \
        .virtual_toggle = true, \
    }

#define ZX_LAYOUT_SC(id_value, label_value, shifted_value, caps_value, x_value, y_value) \
    { \
        .control_id = {id_value}, .label = label_value, .shifted_label = shifted_value, \
        .caps_label = caps_value, .x = x_value, .y = y_value, \
    }

#define ZX_LETTER(id_value, caps_value, shifted_value, x_value, y_value) \
    ZX_LAYOUT_SC(#id_value, #id_value, shifted_value, caps_value, x_value, y_value)

CT_LAYOUT_DESCRIPTION(keyboard_layout, "ZX Spectrum keyboard", 11.3f, 4,
    ZX_LAYOUT_SC("1", "1", "!", "EDIT", 0, 0),
    ZX_LAYOUT_SC("2", "2", "@", "CAPLK", 1, 0),
    ZX_LAYOUT_SC("3", "3", "#", "TVID", 2, 0),
    ZX_LAYOUT_SC("4", "4", "$", "IVID", 3, 0),
    ZX_LAYOUT_SC("5", "5", "%", "<", 4, 0),
    ZX_LAYOUT_SC("6", "6", "&", "v", 5.4f, 0),
    ZX_LAYOUT_SC("7", "7", "'", "^", 6.4f, 0),
    ZX_LAYOUT_SC("8", "8", "(", ">", 7.4f, 0),
    ZX_LAYOUT_SC("9", "9", ")", "GFX", 8.4f, 0),
    ZX_LAYOUT_SC("0", "0", "_", "DEL", 9.4f, 0),

    ZX_LETTER(q, "Q", "<=", 0, 1),
    ZX_LETTER(w, "W", "<>", 1, 1),
    ZX_LETTER(e, "E", ">=", 2, 1),
    ZX_LETTER(r, "R", "<", 3, 1),
    ZX_LETTER(t, "T", ">", 4, 1),
    ZX_LETTER(y, "Y", "[", 5.4f, 1),
    ZX_LETTER(u, "U", "]", 6.4f, 1),
    ZX_LETTER(i, "I", "i", 7.4f, 1),
    ZX_LETTER(o, "O", ";", 8.4f, 1),
    ZX_LETTER(p, "P", "\"", 9.4f, 1),

    ZX_LETTER(a, "A", "~", 0, 2),
    ZX_LETTER(s, "S", "|", 1, 2),
    ZX_LETTER(d, "D", "\\", 2, 2),
    ZX_LETTER(f, "F", "{", 3, 2),
    ZX_LETTER(g, "G", "}", 4, 2),
    ZX_LETTER(h, "H", "^", 5.4f, 2),
    ZX_LETTER(j, "J", "-", 6.4f, 2),
    ZX_LETTER(k, "K", "+", 7.4f, 2),
    ZX_LETTER(l, "L", "=", 8.4f, 2),
    ZX_LAYOUT_W("enter", "ENT", 9.4f, 2, 1.3f),

    ZX_LAYOUT_T("caps_shift", "CAP", 0, 3, 1.3f),
    ZX_LETTER(z, "Z", ":", 1.3f, 3),
    ZX_LETTER(x, "X", "£", 2.3f, 3),
    ZX_LETTER(c, "C", "?", 3.3f, 3),
    ZX_LETTER(v, "V", "/", 4.3f, 3),
    ZX_LETTER(b, "B", "*", 5.7f, 3),
    ZX_LETTER(n, "N", ",", 6.7f, 3),
    ZX_LETTER(m, "M", ".", 7.7f, 3),
    ZX_LAYOUT_T("symbol_shift", "SYM", 8.7f, 3, 1.3f),
    {.control_id = {"space"}, .label = "SPC", .caps_label = "BRK", .x = 10, .y = 3, .width = 1.3f},
);

#undef ZX_LAYOUT
#undef ZX_LAYOUT_W
#undef ZX_LAYOUT_T
#undef ZX_LAYOUT_SC
#undef ZX_LETTER

CT_CONTROLS(chassis_controls,
    CT_CHASSIS_POWER,
);

CT_EXTENSIONS(media_extensions,
    ".pzx",
    ".tap",
    ".sna",
    ".z80",
);

CT_EXTENSIONS(auto_detect_extensions, ".pzx");

CT_RESOURCES(resources, CT_MEDIA_RESOURCE("cassette", "Tape or snapshot", media_extensions));

CT_INTERFACES(interfaces,
    CT_HID_INTERFACE("keyboard", "Built-in keyboard", HID_KEYBOARD,
        CT_BIND(ZXSpectrum::core, pios.keyboard), keyboard_controls, keyboard_layout),
    CT_CONTROL_INTERFACE("chassis", "Computer controls", HID_CHASSIS,
        CT_BIND(ZXSpectrum::core, pios.chassis), chassis_controls),
    CT_RESOURCE_INTERFACE("cassette", "Cassette deck", HID_AUDIO_CASSETTE,
        CT_BIND(ZXSpectrum::core, pios.cassette), "cassette"),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(ZXSpectrum::core, pios.display)));

DEVICE("zx_spectrum.computer", "ZX Spectrum");

CT_LAUNCH_RESOURCES(launch_resources,
    CT_LAUNCH_RESOURCE("cassette", "Tape or snapshot", "zx_spectrum.computer", "cassette"));

CT_SINGLE_FIRMWARE(zx48_firmware, "zx_spectrum", "zx48.rom",
    "d55daa439b673b0e3f5897f99ac37ecb45f974d1862b4dadb85dec34af99cb42", "ROM");
CT_SINGLE_FIRMWARE(zx128_firmware, "zx_spectrum", "zx128.rom",
    "c1ff621d7910105d4ee45c31e9fd8fd0d79a545c78b66c69a562ee1ffbae8d72", "ROM");

MODES(
    CT_CORE_MODE("zx_spectrum.48k", "ZX Spectrum 48K", jsm::systems::ZX_SPECTRUM_48K,
        "zx_spectrum.computer", CT_MODE_FIRMWARE(zx48_firmware),
        CT_MODE_LAUNCH_RESOURCES(launch_resources), CT_MODE_AUTO_EXTENSIONS(auto_detect_extensions)),
    CT_CORE_MODE("zx_spectrum.128k", "ZX Spectrum 128K", jsm::systems::ZX_SPECTRUM_128K,
        "zx_spectrum.computer", CT_MODE_FIRMWARE(zx128_firmware),
        CT_MODE_LAUNCH_RESOURCES(launch_resources)),
);

COMPUTER_FAMILY("zx_spectrum", "ZX Spectrum", "Sinclair");

}

REGISTER_HARDWARE(zxspectrum, family, device);
