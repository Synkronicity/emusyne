#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/mac/mac_bus.h"
#include "system/mac/mac_input_devices.h"
#include "system/mac/quadra/quadra_bus.h"

#include "system/mac/mac_catalog.h"
namespace
{

CT_CONTROLS(keyboard_controls,
    CT_KEYS_1_0,
    CT_KEYS_A_Z,
    CT_KEY(enter, "Return", JK_ENTER),
    CT_KEY(escape, "Esc", JK_ESC),
    CT_KEY(caps_lock, "Caps", JK_CAPS),
    CT_KEY(left_shift, "Shift", JK_SHIFT),
    CT_KEY(right_shift, "Shift", JK_RSHIFT),
    CT_KEY(left_control, "Control", JK_CTRL),
    CT_KEY(tab, "Tab", JK_TAB),
    CT_KEY(space, "Space", JK_SPACE),
    CT_KEY(grave, "`", JK_TILDE),
    CT_KEY(minus, "-", JK_MINUS),
    CT_KEY(equals, "=", JK_EQUALS),
    CT_KEY(backspace, "Delete", JK_BACKSPACE),
    CT_KEY(option, "Option", JK_OPTION),
    CT_KEY(command, "Command", JK_CMD),
    CT_KEY(period, ".", JK_DOT),
    CT_KEY(slash, "/", JK_SLASH_FW),
    CT_KEY(apostrophe, "'", JK_APOSTROPHE),
    CT_KEYS_ARROWS,
    CT_KEY(left_bracket, "[", JK_SQUARE_BRACKET_LEFT),
    CT_KEY(right_bracket, "]", JK_SQUARE_BRACKET_RIGHT),
    CT_KEY(comma, ",", JK_COMMA),
    CT_KEY(semicolon, ";", JK_SEMICOLON),
    CT_KEY(numpad.0, "0", JK_NUM0),
    CT_KEY(numpad.1, "1", JK_NUM1),
    CT_KEY(numpad.2, "2", JK_NUM2),
    CT_KEY(numpad.3, "3", JK_NUM3),
    CT_KEY(numpad.4, "4", JK_NUM4),
    CT_KEY(numpad.5, "5", JK_NUM5),
    CT_KEY(numpad.6, "6", JK_NUM6),
    CT_KEY(numpad.7, "7", JK_NUM7),
    CT_KEY(numpad.8, "8", JK_NUM8),
    CT_KEY(numpad.9, "9", JK_NUM9),
    CT_KEY(numpad.enter, "Enter", JK_NUM_ENTER),
    CT_KEY(numpad.period, ".", JK_NUM_DOT),
    CT_KEY(numpad.plus, "+", JK_NUM_PLUS),
    CT_KEY(numpad.minus, "-", JK_NUM_MINUS),
    CT_KEY(numpad.divide, "/", JK_NUM_DIVIDE),
    CT_KEY(numpad.multiply, "*", JK_NUM_STAR),
    CT_KEY(num_lock, "Num Lock", JK_NUM_LOCK),
    CT_KEY(numpad.clear, "Clear", JK_NUM_CLEAR),
);

#define MAC_LAYOUT(id_value, label_value, x_value, y_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
    }

#define MAC_LAYOUT_W(id_value, label_value, x_value, y_value, width_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
        .width = width_value, \
    }

#define MAC_LAYOUT_T(id_value, label_value, x_value, y_value, width_value) \
    { \
        .control_id = {id_value}, \
        .label = label_value, \
        .x = x_value, \
        .y = y_value, \
        .width = width_value, \
        .virtual_toggle = true, \
    }

#define MAC_LAYOUT_S(id_value, label_value, shifted_value, x_value, y_value) \
    { \
        .control_id = {id_value}, .label = label_value, .shifted_label = shifted_value, \
        .x = x_value, .y = y_value, \
    }

CT_LAYOUT_DESCRIPTION(keyboard_layout, "Macintosh keyboard", 14.5f, 5,
    MAC_LAYOUT_S("grave", "`", "~", 0, 0),
    MAC_LAYOUT_S("1", "1", "!", 1, 0),
    MAC_LAYOUT_S("2", "2", "@", 2, 0),
    MAC_LAYOUT_S("3", "3", "#", 3, 0),
    MAC_LAYOUT_S("4", "4", "$", 4, 0),
    MAC_LAYOUT_S("5", "5", "%", 5, 0),
    MAC_LAYOUT_S("6", "6", "^", 6, 0),
    MAC_LAYOUT_S("7", "7", "&", 7, 0),
    MAC_LAYOUT_S("8", "8", "*", 8, 0),
    MAC_LAYOUT_S("9", "9", "(", 9, 0),
    MAC_LAYOUT_S("0", "0", ")", 10, 0),
    MAC_LAYOUT_S("minus", "-", "_", 11, 0),
    MAC_LAYOUT_S("equals", "=", "+", 12, 0),
    MAC_LAYOUT_W("backspace", "DEL", 13, 0, 1.5f),

    MAC_LAYOUT_W("tab", "TAB", 0, 1, 1.5f),
    CT_KEY_LAYOUT_Q_P(1.5f, 1),
    MAC_LAYOUT_S("left_bracket", "[", "{", 11.5f, 1),
    MAC_LAYOUT_S("right_bracket", "]", "}", 12.5f, 1),

    MAC_LAYOUT_T("caps_lock", "CAPS", 0, 2, 1.75f),
    CT_KEY_LAYOUT_A_L(1.75f, 2),
    MAC_LAYOUT_S("semicolon", ";", ":", 10.75f, 2),
    MAC_LAYOUT_S("apostrophe", "'", "\"", 11.75f, 2),
    MAC_LAYOUT_W("enter", "RETURN", 12.75f, 2, 1.75f),

    MAC_LAYOUT_T("left_shift", "SHIFT", 0, 3, 2),
    CT_KEY_LAYOUT_Z_M(2, 3),
    MAC_LAYOUT_S("comma", ",", "<", 9, 3),
    MAC_LAYOUT_S("period", ".", ">", 10, 3),
    MAC_LAYOUT_S("slash", "/", "?", 11, 3),
    MAC_LAYOUT_T("right_shift", "SHIFT", 12, 3, 2),

    MAC_LAYOUT_W("escape", "ESC", 0, 4, 1.5f),
    MAC_LAYOUT_T("option", "OPT", 1.5f, 4, 1.5f),
    MAC_LAYOUT_T("command", "CMD", 3, 4, 1.5f),
    MAC_LAYOUT_W("space", "SPACE", 4.5f, 4, 5),
    MAC_LAYOUT("left", "<", 10, 4),
    MAC_LAYOUT("up", "^", 11, 4),
    MAC_LAYOUT("down", "v", 12, 4),
    MAC_LAYOUT("right", ">", 13, 4),
);

#undef MAC_LAYOUT
#undef MAC_LAYOUT_W
#undef MAC_LAYOUT_T
#undef MAC_LAYOUT_S

CT_ATTACHMENT_CONTRACT(m0110_contract, "apple.m0110", "Apple M0110 keyboard port");
CT_ATTACHMENT_CONTRACT(classic_mouse_contract, "apple.classic_mouse", "Classic Macintosh mouse port");
CT_ATTACHMENT_CONTRACT(adb_contract, "apple.adb", "Apple Desktop Bus");

constexpr catalog_id keyboard_capabilities[]{
    {"hid.keyboard"},
};

constexpr catalog_id mouse_capabilities[]{
    {"hid.mouse"},
};

CT_ENDPOINTS(m0110_keyboard_endpoints,
    CT_CAPABLE_ENDPOINT("computer", "apple.m0110", keyboard_capabilities, mac_device::bind_m0110_keyboard_endpoint));
CT_ENDPOINTS(classic_mouse_endpoints,
    CT_CAPABLE_ENDPOINT("computer", "apple.classic_mouse", mouse_capabilities, mac_device::bind_classic_mouse_endpoint));
CT_ENDPOINTS(adb_keyboard_endpoints,
    CT_CAPABLE_ENDPOINT("bus", "apple.adb", keyboard_capabilities, mac_device::bind_adb_keyboard_endpoint));
CT_ENDPOINTS(adb_mouse_endpoints,
    CT_CAPABLE_ENDPOINT("bus", "apple.adb", mouse_capabilities, mac_device::bind_adb_mouse_endpoint));

CT_INTERFACES(m0110_keyboard_interfaces,
    CT_HID_INTERFACE("keys", "Macintosh keyboard", HID_KEYBOARD,
        mac_device::bind_m0110_keyboard_hid, keyboard_controls, keyboard_layout));
CT_INTERFACES(classic_mouse_interfaces,
    CT_INTERFACE("pointer", "Macintosh mouse", HID_MOUSE, mac_device::bind_classic_mouse_hid));
CT_INTERFACES(adb_keyboard_interfaces,
    CT_HID_INTERFACE("keys", "Macintosh keyboard", HID_KEYBOARD,
        mac_device::bind_adb_keyboard_hid, keyboard_controls, keyboard_layout));
CT_INTERFACES(adb_mouse_interfaces,
    CT_INTERFACE("pointer", "Macintosh mouse", HID_MOUSE, mac_device::bind_adb_mouse_hid));

CT_DEVICE_TYPE(m0110_keyboard, "mac.keyboard.m0110", "Apple M0110 keyboard",
    CT_FACTORY(mac_device::create_m0110_keyboard, mac_device::release_m0110_keyboard),
    CT_POWER(mac_device::power_on_m0110_keyboard, mac_device::power_off_m0110_keyboard),
    CT_ENDPOINT_LIST(m0110_keyboard_endpoints), CT_INTERFACE_LIST(m0110_keyboard_interfaces));
CT_DEVICE_TYPE(classic_mouse, "mac.mouse.classic", "Classic Macintosh mouse",
    CT_FACTORY(mac_device::create_classic_mouse, mac_device::release_classic_mouse),
    CT_POWER(mac_device::power_on_classic_mouse, mac_device::power_off_classic_mouse),
    CT_ENDPOINT_LIST(classic_mouse_endpoints), CT_INTERFACE_LIST(classic_mouse_interfaces));
CT_DEVICE_TYPE(adb_keyboard, "mac.keyboard.adb", "Apple Desktop Bus keyboard",
    CT_FACTORY(mac_device::create_adb_keyboard, mac_device::release_adb_keyboard),
    CT_POWER(mac_device::power_on_adb_keyboard, mac_device::power_off_adb_keyboard),
    CT_ENDPOINT_LIST(adb_keyboard_endpoints), CT_INTERFACE_LIST(adb_keyboard_interfaces));
CT_DEVICE_TYPE(adb_mouse, "mac.mouse.adb", "Apple Desktop Bus mouse",
    CT_FACTORY(mac_device::create_adb_mouse, mac_device::release_adb_mouse),
    CT_POWER(mac_device::power_on_adb_mouse, mac_device::power_off_adb_mouse),
    CT_ENDPOINT_LIST(adb_mouse_endpoints), CT_INTERFACE_LIST(adb_mouse_interfaces));

CT_EXTENSIONS(floppy_extensions,
    ".img",
    ".dsk",
    ".dc42",
);

CT_EXTENSIONS(hard_disk_extensions,
    ".hda",
    ".img",
    ".hd",
    ".dsk",
    ".emachine",
);

CT_EXTENSIONS(optical_disc_extensions,
    ".iso",
    ".toast",
    ".cue",
    ".chd",
    ".ccd",
    ".bin",
);

CT_BLANK_MEDIA_PROFILES(floppy_blank_media,
    CT_BLANK_MEDIA("mac_400k", "Macintosh 400 KiB floppy", ".dsk", 400 * 1024, 512),
    CT_BLANK_MEDIA("mac_800k", "Macintosh 800 KiB floppy", ".dsk", 800 * 1024, 512));
CT_BLANK_MEDIA_PROFILES(hard_disk_blank_media,
    CT_SPARSE_BLANK_MEDIA("scsi_100_mb", "100 MB SCSI hard disk", ".hda", 100 * 1024 * 1024, 512),
    CT_SPARSE_BLANK_MEDIA("scsi_512_mb", "512 MB SCSI hard disk", ".hda", 512 * 1024 * 1024, 512),
    CT_SPARSE_BLANK_MEDIA("scsi_2_gib", "2 GiB SCSI hard disk", ".hda", 2ULL * 1024 * 1024 * 1024, 512));

CT_RESOURCES(classic_resources,
    CT_BLOCK_RESOURCE("floppy", "Macintosh floppy", CAP_runtime, floppy_extensions, floppy_blank_media));
CT_RESOURCES(quadra_resources,
    CT_MAPPED_BLOCK_RESOURCE("hard_disk", "SCSI hard-disk image", CAP_power_on,
        hard_disk_extensions, hard_disk_blank_media),
    CT_MEDIA_RESOURCE("optical_disc", "SCSI CD-ROM disc", optical_disc_extensions),
    CT_BLOCK_RESOURCE("floppy", "Macintosh floppy", CAP_runtime, floppy_extensions, floppy_blank_media),
    CT_BUFFERED_RESOURCE("pram", "Battery-backed PRAM"));

CT_INTERFACES(classic_interfaces,
    CT_CONTROL_INTERFACE("chassis", "Computer controls", HID_CHASSIS,
        CT_BIND(mac::core, pios.chassis), catalog_hid::power_controls),
    CT_RESOURCE_INTERFACE("floppy_drive", "Internal floppy drive", HID_DISC_DRIVE,
        CT_BIND(mac::core, pios.floppy), "floppy"),
    CT_INTERFACE("display", "Built-in display", HID_DISPLAY, CT_BIND(mac::core, pios.display)),
    CT_INTERFACE("audio", "Audio", HID_AUDIO_CHANNEL, CT_BIND(mac::core, pios.audio)));

CT_INTERFACES(powerbook_interfaces,
    CT_CONTROL_INTERFACE("chassis", "Computer controls", HID_CHASSIS,
        CT_BIND(mac::core, pios.chassis), catalog_hid::power_controls),
    CT_HID_INTERFACE("keyboard", "Built-in keyboard", HID_KEYBOARD,
        CT_BIND(mac::core, pios.keyboard), keyboard_controls, keyboard_layout),
    CT_RESOURCE_INTERFACE("floppy_drive", "Internal floppy drive", HID_DISC_DRIVE,
        CT_BIND(mac::core, pios.floppy), "floppy"),
    CT_INTERFACE("display", "Built-in display", HID_DISPLAY, CT_BIND(mac::core, pios.display)),
    CT_INTERFACE("mouse", "Built-in trackball", HID_MOUSE, CT_BIND(mac::core, pios.trackball)),
    CT_INTERFACE("audio", "Audio", HID_AUDIO_CHANNEL, CT_BIND(mac::core, pios.audio)));

CT_INTERFACES(quadra_interfaces,
    CT_CONTROL_INTERFACE("chassis", "Computer controls", HID_CHASSIS,
        CT_BIND(macquadra::core, pios.chassis), catalog_hid::power_controls),
    CT_RESOURCE_INTERFACE("hard_disk", "Internal SCSI hard disk", HID_DISC_DRIVE,
        CT_BIND(macquadra::core, pios.hard_disk), "hard_disk"),
    CT_RESOURCE_INTERFACE("optical_drive", "SCSI CD-ROM drive", HID_DISC_DRIVE,
        CT_BIND(macquadra::core, pios.optical_drive), "optical_disc"),
    CT_RESOURCE_INTERFACE("floppy_drive", "Internal SWIM floppy drive", HID_DISC_DRIVE,
        CT_BIND(macquadra::core, pios.floppy), "floppy"),
    CT_INTERFACE("display", "DAFB video output", HID_DISPLAY, CT_BIND(macquadra::core, pios.display)),
    CT_INTERFACE("audio", "ASC audio", HID_AUDIO_CHANNEL, CT_BIND(macquadra::core, pios.audio)),
    CT_RESOURCE_INTERFACE("pram", "Battery-backed PRAM", HID_NVRAM,
        CT_BIND(macquadra::core, pios.pram), "pram"));

CT_PORTS(classic_ports,
    CT_CAPABLE_PORT("keyboard", "Keyboard port", "apple.m0110", keyboard_capabilities, mac::bind_input_port),
    CT_CAPABLE_PORT("mouse", "Mouse port", "apple.classic_mouse", mouse_capabilities, mac::bind_input_port));

CT_PORTS(quadra_ports,
    CT_CAPABLE_PORT("keyboard", "ADB keyboard connection", "apple.adb", keyboard_capabilities, macquadra::bind_adb_port),
    CT_CAPABLE_PORT("mouse", "ADB mouse connection", "apple.adb", mouse_capabilities, macquadra::bind_adb_port));

CT_DEVICE(classic_device, "mac.compact", "Compact Macintosh",
    classic_ports, classic_interfaces, classic_resources);
CT_DEVICE(powerbook_device, "mac.powerbook_100", "Macintosh PowerBook 100",
    {}, powerbook_interfaces, classic_resources);
CT_DEVICE(quadra_device, "mac.quadra_700", "Macintosh Quadra 700",
    quadra_ports, quadra_interfaces, quadra_resources);

CT_LAUNCH_RESOURCES(classic_launch_resources,
    CT_LAUNCH_RESOURCE("floppy", "Floppy disk", "mac.compact", "floppy"));
CT_LAUNCH_RESOURCES(powerbook_launch_resources,
    CT_LAUNCH_RESOURCE("floppy", "Floppy disk", "mac.powerbook_100", "floppy"));
CT_LAUNCH_RESOURCES(quadra_launch_resources,
    CT_LAUNCH_RESOURCE("hard_disk", "SCSI hard disk", "mac.quadra_700", "hard_disk"),
    CT_LAUNCH_RESOURCE("optical_disc", "CD-ROM disc", "mac.quadra_700", "optical_disc"),
    CT_LAUNCH_RESOURCE("floppy", "Floppy disk", "mac.quadra_700", "floppy"));

CT_CHOICES(quadra_ram_choices,
    CT_CHOICE("4_mb", "4 MB", 4),
    CT_CHOICE("8_mb", "8 MB", 8));
CT_CONFIG_FIELDS(quadra_configuration,
    CT_CHOICE_FIELD("ram", "RAM", CT_DEFAULT("8_mb"), quadra_ram_choices));

CT_SINGLE_FIRMWARE(mac128k_firmware, "mac", "mac128k.rom",
    "13fe8312f2f37022771fa9c5ab030219875b2454fe8a43734d3067fe79784c93", "Mac 128K ROM");
CT_SINGLE_FIRMWARE(mac512k_firmware, "mac", "mac512k.rom",
    "fe6a1ceff5b3eefe32f20efea967cdf8cd4cada291ede040600e7f6c9e2dfc0e", "Mac 512K ROM");
CT_SINGLE_FIRMWARE(macplus_firmware, "mac", "macplus.rom",
    "06f598ff0f64c944e7c347ba55ae60c792824c09c74f4a55a32c0141bf91b8b3", "Mac Plus ROM");
CT_SINGLE_FIRMWARE(powerbook100_firmware, "mac", "powerbook100.rom",
    "62558d5faae58e1d6642a8b046f5ec432fe99073e018ac46597ec024b773b6a8", "PowerBook 100 ROM");
CT_SINGLE_FIRMWARE(quadra700_firmware, "mac", "quadra700.rom",
    "c2093476e9c9a7d76973910a91fbfba23ca71163b84eb2623adf8608a6b03ed2", "Quadra 700 ROM");

CT_EXTENSIONS(classic_auto_extensions, ".dc42");
CT_EXTENSIONS(quadra_auto_extensions, ".hda", ".hd");

CT_PERIPHERALS(classic_default_peripherals,
    CT_PERIPHERAL("keyboard", "mac.keyboard.m0110"),
    CT_PERIPHERAL("mouse", "mac.mouse.classic"));
CT_PERIPHERAL_PROFILE(classic_default_peripheral_profile, classic_default_peripherals);
CT_PERIPHERALS(quadra_default_peripherals,
    CT_PERIPHERAL("keyboard", "mac.keyboard.adb"),
    CT_PERIPHERAL("mouse", "mac.mouse.adb"));
CT_PERIPHERAL_PROFILE(quadra_default_peripheral_profile, quadra_default_peripherals);

CT_M68K_SPEED_CHOICES(m68k_speed_choices);
CT_OPTION_CHOICES(quadra_clock_choices,
    CT_CHOICE("25_mhz", "25 MHz (stock)", 0),
    CT_CHOICE("40_mhz", "40 MHz (over-clock)", 1));
CT_OPTION_CHOICES(quadra_block_choices,
    CT_CHOICE("1_cycle", "1 cycle (per-instruction)", 1),
    CT_CHOICE("128_cycles", "128 cycles", 128),
    CT_CHOICE("512_cycles", "512 cycles", 512),
    CT_CHOICE("2048_cycles", "2048 cycles", 2048));
CT_OPTIONS(classic_options,
    CT_M68K_SPEED_OPTION(m68k_speed_choices));
CT_OPTIONS(quadra_options,
    CT_CORE_OPTION_CHOICE("quadra_clock", "CPU clock", 1, quadra_clock_choices, CT_OPTION_CATEGORY("CPU")),
    CT_CORE_OPTION_CHOICE("quadra_block", "CPU block size", 128, quadra_block_choices,
        CT_OPTION_CATEGORY("CPU")));

MODES(
    CT_CORE_MODE("mac.128k", "Macintosh 128K", jsm::systems::MAC128K, "mac.compact",
        CT_MODE_OVERSCAN, CT_MODE_OPTIONS(classic_options), CT_MODE_FIRMWARE(mac128k_firmware),
        CT_MODE_LAUNCH_RESOURCES(classic_launch_resources),
        CT_MODE_AUTO_EXTENSIONS(classic_auto_extensions),
        CT_MODE_DEFAULT_PERIPHERALS(classic_default_peripheral_profile)),
    CT_CORE_MODE("mac.512k", "Macintosh 512K", jsm::systems::MAC512K, "mac.compact",
        CT_MODE_OVERSCAN, CT_MODE_OPTIONS(classic_options), CT_MODE_FIRMWARE(mac512k_firmware),
        CT_MODE_LAUNCH_RESOURCES(classic_launch_resources),
        CT_MODE_DEFAULT_PERIPHERALS(classic_default_peripheral_profile)),
    CT_CORE_MODE("mac.plus_1mb", "Macintosh Plus (1 MB)", jsm::systems::MACPLUS_1MB, "mac.compact",
        CT_MODE_OVERSCAN, CT_MODE_OPTIONS(classic_options), CT_MODE_FIRMWARE(macplus_firmware),
        CT_MODE_LAUNCH_RESOURCES(classic_launch_resources),
        CT_MODE_DEFAULT_PERIPHERALS(classic_default_peripheral_profile)),
    CT_CORE_MODE("mac.powerbook_100", "PowerBook 100", jsm::systems::POWERBOOK100, "mac.powerbook_100",
        CT_MODE_OVERSCAN, CT_MODE_OPTIONS(classic_options), CT_MODE_FIRMWARE(powerbook100_firmware),
        CT_MODE_LAUNCH_RESOURCES(powerbook_launch_resources)),
    CT_CORE_MODE("mac.quadra_700", "Macintosh Quadra 700", jsm::systems::QUADRA700, "mac.quadra_700",
        CT_MODE_CONFIGURATION(quadra_configuration), CT_MODE_OPTIONS(quadra_options),
        CT_MODE_FIRMWARE(quadra700_firmware),
        CT_MODE_LAUNCH_RESOURCES(quadra_launch_resources), CT_MODE_DEFAULT_RESOURCE("hard_disk"),
        CT_MODE_AUTO_EXTENSIONS(quadra_auto_extensions),
        CT_MODE_DEFAULT_PERIPHERALS(quadra_default_peripheral_profile)),
);

COMPUTER_FAMILY("mac", "Apple Macintosh", "Apple");

}

REGISTER_HARDWARE(mac, family,
    m0110_contract, classic_mouse_contract, adb_contract,
    classic_device, powerbook_device, quadra_device,
    m0110_keyboard, classic_mouse, adb_keyboard, adb_mouse);

bool mac_system_config_from_request(const machine_construction_request &request, system_config &config,
    configuration_error &error) {
    error.clear();
    if (!request.family || request.family->id != catalog_id{"mac"})
        return configuration_fail(error, CFE_unknown_family, "mac",
            "construction request is not for the Macintosh family");
    if (!request.mode || request.mode->id != catalog_id{"mac.quadra_700"})
        return configuration_fail(error, CFE_unknown_mode, "mac.quadra_700",
            "construction request is not for the Quadra 700");
    i64 ram;
    if (!resolved_choice_numeric_value(*request.mode, request.configuration, {"ram"}, ram, error)) return false;
    config = {};
    config.quadra_ram_mb = static_cast<i32>(ram);
    return true;
}
