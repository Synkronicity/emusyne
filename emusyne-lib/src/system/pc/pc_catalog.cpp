#include "system/pc/pc_catalog.h"

#include <cstdio>
#include <string>

#include "component/cpu/x86/x86_p6_poweron.h"
#include "helpers/catalog_hid_common.h"
#include "system/pc/pc_bus.h"
#include "system/pc/pc_input_devices.h"

namespace
{

CT_ATTACHMENT_CONTRACT(pc_gameport_contract, "pc.gameport", "IBM PC gameport");
CT_ATTACHMENT_CONTRACT(pc_keyboard_contract, "pc.at_keyboard", "IBM PC AT keyboard port");
CT_ATTACHMENT_CONTRACT(pc_serial_mouse_contract, "pc.rs232_mouse", "IBM PC serial mouse port");
CT_ATTACHMENT_CONTRACT(pc_ps2_mouse_contract, "pc.ps2_mouse", "PS/2 mouse port");

CT_CONTROLS(pc_chassis_controls,
    CT_CHASSIS_POWER,
    CT_CHASSIS_RESET,
);

CT_CONTROLS(pc_keyboard_controls,
    CT_KEY(escape, "Esc", JK_ESC),
    CT_KEYS_F1_F12,
    CT_KEY(grave, "`", JK_TILDE),
    CT_KEYS_KEY_1_0,
    CT_KEY(minus, "-", JK_MINUS),
    CT_KEY(equals, "=", JK_EQUALS),
    CT_KEY(backspace, "Backspace", JK_BACKSPACE),
    CT_KEY(tab, "Tab", JK_TAB),
    CT_KEYS_Q_P,
    CT_KEY(bracket_left, "[", JK_SQUARE_BRACKET_LEFT),
    CT_KEY(bracket_right, "]", JK_SQUARE_BRACKET_RIGHT),
    CT_KEY(backslash, "\\", JK_SLASH_BW),
    CT_TOGGLE_KEY(caps_lock, "Caps", JK_CAPS),
    CT_KEYS_A_L,
    CT_KEY(semicolon, ";", JK_SEMICOLON),
    CT_KEY(apostrophe, "'", JK_APOSTROPHE),
    CT_KEY(enter, "Enter", JK_ENTER),
    CT_TOGGLE_KEY(left_shift, "Shift", JK_SHIFT),
    CT_KEYS_Z_M,
    CT_KEY_KIND(comma, ",", JK_COMMA, HCK_momentary_button),
    CT_KEY(period, ".", JK_DOT),
    CT_KEY(slash, "/", JK_SLASH_FW),
    CT_TOGGLE_KEY(right_shift, "Shift", JK_RSHIFT),
    CT_TOGGLE_KEY(left_control, "Ctrl", JK_CTRL),
    CT_TOGGLE_KEY(left_alt, "Alt", JK_OPTION),
    CT_KEY(space, "Space", JK_SPACE),
    CT_KEYS_ARROW_KEYS,
    CT_KEY(page_up, "PgUp", JK_PGUP),
    CT_KEY(page_down, "PgDn", JK_PGDN),
    CT_KEY(delete, "Del", JK_DEL),
    CT_TOGGLE_KEY(num_lock, "Num", JK_NUM_LOCK),
);

#define PC_KEY_ITEM(key_id, label_text, px, py, pw, toggle) \
    { \
        .control_id = {#key_id}, \
        .label = label_text, \
        .x = px, \
        .y = py, \
        .width = pw, \
        .height = 1, \
        .virtual_toggle = toggle, \
    }

#define PC_KEY_SHIFT(key_id, label_text, shifted_text, px, py) \
    { \
        .control_id = {#key_id}, .label = label_text, .shifted_label = shifted_text, \
        .x = px, .y = py, .width = 1, .height = 1, \
    }

#define PC_KEY_SHIFT_W(key_id, label_text, shifted_text, px, py, pw) \
    { \
        .control_id = {#key_id}, .label = label_text, .shifted_label = shifted_text, \
        .x = px, .y = py, .width = pw, .height = 1, \
    }

CT_LAYOUT_DESCRIPTION(pc_keyboard_layout, "PC/AT Keyboard", 16.3f, 6,
    PC_KEY_ITEM(escape, "Esc", 0, 0, 1.5f, false),
    // Grouped 4-4-4 as on a real board.
    PC_KEY_ITEM(f1, "F1", 2, 0, 1, false),
    PC_KEY_ITEM(f2, "F2", 3, 0, 1, false),
    PC_KEY_ITEM(f3, "F3", 4, 0, 1, false),
    PC_KEY_ITEM(f4, "F4", 5, 0, 1, false),
    PC_KEY_ITEM(f5, "F5", 6.2f, 0, 1, false),
    PC_KEY_ITEM(f6, "F6", 7.2f, 0, 1, false),
    PC_KEY_ITEM(f7, "F7", 8.2f, 0, 1, false),
    PC_KEY_ITEM(f8, "F8", 9.2f, 0, 1, false),
    PC_KEY_ITEM(f9, "F9", 10.4f, 0, 1, false),
    PC_KEY_ITEM(f10, "F10", 11.4f, 0, 1.35f, false),
    PC_KEY_ITEM(f11, "F11", 12.75f, 0, 1.35f, false),
    PC_KEY_ITEM(f12, "F12", 14.1f, 0, 1.35f, false),

    PC_KEY_SHIFT(grave, "`", "~", 0, 1),
    PC_KEY_SHIFT(key_1, "1", "!", 1, 1),
    PC_KEY_SHIFT(key_2, "2", "@", 2, 1),
    PC_KEY_SHIFT(key_3, "3", "#", 3, 1),
    PC_KEY_SHIFT(key_4, "4", "$", 4, 1),
    PC_KEY_SHIFT(key_5, "5", "%", 5, 1),
    PC_KEY_SHIFT(key_6, "6", "^", 6, 1),
    PC_KEY_SHIFT(key_7, "7", "&", 7, 1),
    PC_KEY_SHIFT(key_8, "8", "*", 8, 1),
    PC_KEY_SHIFT(key_9, "9", "(", 9, 1),
    PC_KEY_SHIFT(key_0, "0", ")", 10, 1),
    PC_KEY_SHIFT(minus, "-", "_", 11, 1),
    PC_KEY_SHIFT(equals, "=", "+", 12, 1),
    PC_KEY_ITEM(backspace, "Backspace", 13, 1, 2, false),

    PC_KEY_ITEM(tab, "Tab", 0, 2, 1.5f, false),
    CT_KEY_LAYOUT_Q_P(1.5f, 2),
    PC_KEY_SHIFT(bracket_left, "[", "{", 11.5f, 2),
    PC_KEY_SHIFT(bracket_right, "]", "}", 12.5f, 2),
    PC_KEY_SHIFT_W(backslash, "\\", "|", 13.5f, 2, 1.5f),

    PC_KEY_ITEM(caps_lock, "Caps", 0, 3, 1.8f, true),
    CT_KEY_LAYOUT_A_L(1.8f, 3),
    PC_KEY_SHIFT(semicolon, ";", ":", 10.8f, 3),
    PC_KEY_SHIFT(apostrophe, "'", "\"", 11.8f, 3),
    PC_KEY_ITEM(enter, "Enter", 12.8f, 3, 2.2f, false),
    PC_KEY_ITEM(delete, "Del", 15, 3, 1.3f, false),

    PC_KEY_ITEM(left_shift, "Shift", 0, 4, 2.2f, true),
    CT_KEY_LAYOUT_Z_M(2.2f, 4),
    PC_KEY_SHIFT(comma, ",", "<", 9.2f, 4),
    PC_KEY_SHIFT(period, ".", ">", 10.2f, 4),
    PC_KEY_SHIFT(slash, "/", "?", 11.2f, 4),
    PC_KEY_ITEM(right_shift, "Shift", 12.2f, 4, 2.8f, true),

    PC_KEY_ITEM(left_control, "Ctrl", 0, 5, 1.6f, true),
    PC_KEY_ITEM(left_alt, "Alt", 1.6f, 5, 1.4f, true),
    PC_KEY_ITEM(space, "Space", 3, 5, 5.2f, false),
    PC_KEY_ITEM(arrow_left, "<", 8.5f, 5, 1, false),
    PC_KEY_ITEM(arrow_up, "^", 9.5f, 5, 1, false),
    PC_KEY_ITEM(arrow_down, "v", 10.5f, 5, 1, false),
    PC_KEY_ITEM(arrow_right, ">", 11.5f, 5, 1, false),
    PC_KEY_ITEM(page_up, "PgUp", 12.5f, 5, 1.25f, false),
    PC_KEY_ITEM(page_down, "PgDn", 13.75f, 5, 1.25f, false),
    PC_KEY_ITEM(num_lock, "Num", 15, 5, 1.3f, true),
);

#undef PC_KEY_ITEM
#undef PC_KEY_SHIFT
#undef PC_KEY_SHIFT_W

CT_INTERFACES(pc_machine_interfaces,
    CT_CONTROL_INTERFACE("chassis", "PC chassis", HID_CHASSIS,
        CT_BIND(PC::core, pios.chassis), pc_chassis_controls),
    CT_INTERFACE("display", "VGA display", HID_DISPLAY, CT_BIND(PC::core, pios.display)),
    CT_INTERFACE("audio", "PC audio output", HID_AUDIO_CHANNEL, CT_BIND(PC::core, pios.audio)));

CT_ENDPOINTS(pc_keyboard_endpoints,
    CT_ENDPOINT("computer", "pc.at_keyboard", pc_device::bind_at_keyboard_endpoint));
CT_INTERFACES(pc_keyboard_interfaces,
    CT_HID_INTERFACE("keys", "AT keyboard", HID_KEYBOARD,
        pc_device::bind_at_keyboard_hid, pc_keyboard_controls, pc_keyboard_layout));
CT_DEVICE_TYPE(pc_at_keyboard, "pc.keyboard.at", "AT keyboard",
    CT_FACTORY(pc_device::create_at_keyboard, pc_device::release_at_keyboard),
    CT_POWER(pc_device::power_on_at_keyboard, pc_device::power_off_at_keyboard),
    CT_ENDPOINT_LIST(pc_keyboard_endpoints), CT_INTERFACE_LIST(pc_keyboard_interfaces));

CT_ENDPOINTS(pc_mouse_endpoints,
    CT_ENDPOINT("computer", "pc.rs232_mouse", pc_device::bind_serial_mouse_endpoint));
CT_INTERFACES(pc_mouse_interfaces,
    CT_INTERFACE("pointer", "Serial mouse", HID_MOUSE, pc_device::bind_serial_mouse_hid));
CT_DEVICE_TYPE(pc_serial_mouse, "pc.mouse.serial", "Microsoft-compatible serial mouse",
    CT_FACTORY(pc_device::create_serial_mouse, pc_device::release_serial_mouse),
    CT_POWER(pc_device::power_on_serial_mouse, pc_device::power_off_serial_mouse),
    CT_ENDPOINT_LIST(pc_mouse_endpoints), CT_INTERFACE_LIST(pc_mouse_interfaces));

CT_ENDPOINTS(pc_ps2_mouse_endpoints,
    CT_ENDPOINT("computer", "pc.ps2_mouse", pc_device::bind_ps2_mouse_endpoint));
CT_INTERFACES(pc_ps2_mouse_interfaces,
    CT_INTERFACE("pointer", "PS/2 mouse", HID_MOUSE, pc_device::bind_ps2_mouse_hid));
CT_DEVICE_TYPE(pc_ps2_mouse, "pc.mouse.ps2", "PS/2 mouse",
    CT_FACTORY(pc_device::create_ps2_mouse, pc_device::release_ps2_mouse),
    CT_POWER(pc_device::power_on_ps2_mouse, pc_device::power_off_ps2_mouse),
    CT_ENDPOINT_LIST(pc_ps2_mouse_endpoints), CT_INTERFACE_LIST(pc_ps2_mouse_interfaces));

CT_ENDPOINTS(pc_gameport_joystick_endpoints,
    CT_ENDPOINT("gameport", "pc.gameport", pc_device::bind_gameport_joystick_endpoint));
CT_CONTROLS(pc_gameport_joystick_controls,
    CT_CONT_DPAD,
    CT_CONT_FIRE1("button_1", "1"),
    CT_CONT_FIRE2("button_2", "2"),
    {.id = {"stick_x"}, .label = "Stick X", .kind = HCK_analog_axis,
        .semantic_id = {"controller.stick_x"}},
    {.id = {"stick_y"}, .label = "Stick Y", .kind = HCK_analog_axis,
        .semantic_id = {"controller.stick_y"}},
);
CT_LAYOUT_DESCRIPTION(pc_gameport_joystick_layout, "PC gameport joystick", 7, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT("button_1", "1", 5, 1),
    CT_LAYOUT_DOWN(2),
    CT_LAYOUT("button_2", "2", 4, 2));
CT_INTERFACES(pc_gameport_joystick_interfaces,
    CT_HID_INTERFACE("controls", "PC gameport joystick", HID_CONTROLLER,
        pc_device::bind_gameport_joystick_hid,
        pc_gameport_joystick_controls, pc_gameport_joystick_layout));
CT_DEVICE_TYPE(pc_gameport_joystick, "pc.joystick.gameport", "PC gameport joystick",
    CT_FACTORY(pc_device::create_gameport_joystick, pc_device::release_gameport_joystick),
    CT_POWER(pc_device::power_on_gameport_joystick, pc_device::power_off_gameport_joystick),
    CT_ENDPOINT_LIST(pc_gameport_joystick_endpoints),
    CT_INTERFACE_LIST(pc_gameport_joystick_interfaces));

CT_INTERFACES(chipset_interfaces,
    CT_INTERFACE("cmos", "RTC/CMOS battery storage", HID_NVRAM, CT_BIND(PC::core, pios.cmos)),
    CT_INTERFACE("rtc", "PC/AT RTC", HID_RTC, CT_BIND(PC::core, pios.rtc)));

CT_RESOURCES(chipset_resources, CT_BUFFERED_RESOURCE("cmos", "RTC/CMOS battery storage"));

CT_INTERFACES(floppy_interfaces,
    CT_RESOURCE_INTERFACE("media", "3.5-inch floppy drive", HID_DISC_DRIVE,
        CT_BIND(PC::core, pios.floppy), "floppy"));

CT_EXTENSIONS(floppy_extensions,
    ".img",
    ".ima",
    ".dsk",
);

CT_BLANK_MEDIA_PROFILES(floppy_blank_media,
    CT_BLANK_MEDIA("pc_1440k", "1.44 MB 3.5-inch floppy", ".img", 2880 * 512, 512));
CT_RESOURCES(floppy_resources,
    CT_BLOCK_RESOURCE("floppy", "Floppy disk image", CAP_runtime, floppy_extensions, floppy_blank_media));

CT_INTERFACES(cdrom_interfaces,
    CT_RESOURCE_INTERFACE("media", "ATAPI CD-ROM drive", HID_DISC_DRIVE,
        CT_BIND(PC::core, pios.cdrom), "disc"));

CT_EXTENSIONS(cdrom_extensions,
    ".cue",
    ".iso",
    ".chd",
    ".ccd",
    ".bin",
);

CT_RESOURCES(cdrom_resources, CT_MEDIA_RESOURCE("disc", "CD-ROM image", cdrom_extensions));

CT_EXTENSIONS(hard_disk_extensions,
    ".img",
    ".emachine",
);

CT_BLANK_MEDIA_PROFILES(hard_disk_blank_media,
    CT_SPARSE_BLANK_MEDIA("micronics_127m", "127.5 MB hard disk", ".img",
        1024ull * 15 * 17 * 512, 512),
    CT_SPARSE_BLANK_MEDIA("512m", "512 MB hard disk", ".img", 512ull * 1024 * 1024, 512),
    CT_SPARSE_BLANK_MEDIA("2g", "2 GB hard disk", ".img", 2ull * 1024 * 1024 * 1024, 512),
    CT_SPARSE_BLANK_MEDIA("4g", "4 GB hard disk", ".img", 4ull * 1024 * 1024 * 1024, 512));
CT_RESOURCES(hard_disk_resources,
    CT_MAPPED_BLOCK_RESOURCE("disk", "ATA hard-disk image", CAP_power_on,
        hard_disk_extensions, hard_disk_blank_media));

CT_INTERFACES(hard_disk_interfaces,
    CT_RESOURCE_INTERFACE("media", "ATA hard disk", HID_DISC_DRIVE,
        CT_BIND(PC::core, pios.hard_disk), "disk"));

CT_RESOURCES(bios_resources, CT_FIRMWARE_RESOURCE("firmware", "System BIOS"));

CT_PORTS(sb16_ports, CT_PORT("gameport", "Gameport", "pc.gameport", PC::bind_sb16_gameport));

CT_DEVICE_TYPE(pc_chipset, "pc.at_chipset", "AT-compatible chipset",
    CT_INTERFACE_LIST(chipset_interfaces), CT_RESOURCE_LIST(chipset_resources));
CT_SIMPLE_DEVICE(pc_cpu_8086, "pc.cpu.8086", "Intel 8086");
CT_SIMPLE_DEVICE(pc_cpu_80286, "pc.cpu.80286", "Intel 80286");
CT_SIMPLE_DEVICE(pc_cpu_80386, "pc.cpu.80386", "Intel 80386");
CT_SIMPLE_DEVICE(pc_cpu_80486, "pc.cpu.80486", "Intel 80486");
CT_SIMPLE_DEVICE(pc_cpu_80586, "pc.cpu.80586", "Intel Pentium");
CT_SIMPLE_DEVICE(pc_cpu_pentium_2, "pc.cpu.pentium_2", "Intel Pentium II");
CT_SIMPLE_DEVICE(pc_cpu_pentium_3, "pc.cpu.pentium_3", "Intel Pentium III (Coppermine)");
CT_SIMPLE_DEVICE(pc_ram_1mb, "pc.ram.1_mb", "1 MB RAM");
CT_SIMPLE_DEVICE(pc_ram_4mb, "pc.ram.4_mb", "4 MB RAM");
CT_SIMPLE_DEVICE(pc_ram_8mb, "pc.ram.8_mb", "8 MB RAM");
CT_SIMPLE_DEVICE(pc_ram_12mb, "pc.ram.12_mb", "12 MB RAM");
CT_SIMPLE_DEVICE(pc_ram_16mb, "pc.ram.16_mb", "16 MB RAM");
CT_SIMPLE_DEVICE(pc_ram_32mb, "pc.ram.32_mb", "32 MB RAM");
CT_SIMPLE_DEVICE(pc_ram_64mb, "pc.ram.64_mb", "64 MB RAM");
CT_SIMPLE_DEVICE(pc_ram_128mb, "pc.ram.128_mb", "128 MB RAM");
CT_SIMPLE_DEVICE(pc_sound_adlib, "pc.sound.adlib", "AdLib");
CT_SIMPLE_DEVICE(pc_video_geforce3_ti500, "pc.video.geforce3_ti500", "NVIDIA GeForce3 Ti 500 (AGP)");
CT_DEVICE_TYPE(pc_bios_micronics, "pc.bios.micronics", "Micronics BIOS",
    CT_RESOURCE_LIST(bios_resources));
CT_DEVICE_TYPE(pc_bios_bochs, "pc.bios.bochs", "Bochs BIOS (legacy)",
    CT_RESOURCE_LIST(bios_resources));
CT_DEVICE_TYPE(pc_bios_seabios, "pc.bios.seabios", "Bochs BIOS (modern rombios32)",
    CT_RESOURCE_LIST(bios_resources));
CT_DEVICE_TYPE(pc_bios_bx6, "pc.bios.bx6", "Award BIOS (Abit BX6)",
    CT_RESOURCE_LIST(bios_resources));
CT_DEVICE_TYPE(pc_sound_sb16, "pc.sound.sound_blaster_16", "Sound Blaster 16",
    CT_PORT_LIST(sb16_ports));
CT_DEVICE_TYPE(pc_floppy_drive, "pc.drive.floppy", "3.5-inch Floppy Drive",
    CT_INTERFACE_LIST(floppy_interfaces), CT_RESOURCE_LIST(floppy_resources));
CT_DEVICE_TYPE(pc_hard_disk, "pc.drive.ata_hard_disk", "ATA Hard Disk",
    CT_INTERFACE_LIST(hard_disk_interfaces), CT_RESOURCE_LIST(hard_disk_resources));
CT_DEVICE_TYPE(pc_cdrom_drive, "pc.drive.atapi_cdrom", "ATAPI CD-ROM Drive",
    CT_INTERFACE_LIST(cdrom_interfaces), CT_RESOURCE_LIST(cdrom_resources));

}

CT_CHOICES(cpu_choices,
    CT_CHOICE("pentium", "Pentium", 4),
    CT_CHOICE("pentium_2", "Pentium II", 5),
    CT_CHOICE("pentium_3", "Pentium III (Coppermine)", 6));
CT_CHOICES(early_cpu_choices,
    CT_CHOICE("8086", "8086", 0),
    CT_CHOICE("80286", "80286", 1),
    CT_CHOICE("80386", "80386", 2),
    CT_CHOICE("80486", "80486", 3));
CT_CHOICES(board_choices,
    CT_CHOICE("compatible", "Compatible PC", 0),
    CT_CHOICE("bx6", "Abit BX6 (select Award BIOS)", 1));
CT_CHOICES(early_board_choices,
    CT_CHOICE("compatible", "Compatible PC", 0));
CT_CHOICES(bios_choices,
    CT_CHOICE("bochs", "Bochs", 1),
    CT_CHOICE("bx6", "Award BX6 (requires Abit BX6)", 2));
// The Micronics BIOS is a 386 board's.
CT_CHOICES(early_bios_choices,
    CT_CHOICE("micronics", "Micronics", 0),
    CT_CHOICE("bochs", "Bochs", 1));
// The legacy Bochs ROM publishes no PnP device nodes at all, so a guest that enumerates hardware
// through the PnP BIOS, Windows 98, finds no PCI bus and therefore no display adapter. Bochs 3
// rombios32 publishes PNP0A03 and friends.
CT_CHOICES(bios_rev_choices,
    CT_CHOICE("legacy", "Legacy (no PnP nodes)", 0),
    CT_CHOICE("seabios", "Bochs 3 (modern rombios32)", 1));
CT_CHOICES(early_bios_rev_choices,
    CT_CHOICE("legacy", "Legacy (no PnP nodes)", 0));
// The GeForce3 is an AGP card, so only the BX6 takes it.
CT_CHOICES(video_choices,
    CT_CHOICE("et4000", "Tseng ET4000 (ISA)", 0),
    CT_CHOICE_IN_DEVELOPMENT("geforce3_ti500", "GeForce3 Ti 500 (AGP, requires Abit BX6)", 1));
CT_CHOICES(early_video_choices,
    CT_CHOICE("et4000", "Tseng ET4000 (ISA)", 0));
CT_CHOICES(sound_card_choices,
    CT_CHOICE("none", "None", 0),
    CT_CHOICE("adlib", "AdLib", 1),
    CT_CHOICE("sound_blaster_16", "Sound Blaster 16", 2));
CT_CHOICES(cpu_mhz_choices,
    CT_CHOICE("33_mhz", "33 MHz", 33),
    CT_CHOICE("50_mhz", "50 MHz", 50),
    CT_CHOICE("66_mhz", "66 MHz", 66),
    CT_CHOICE("100_mhz", "100 MHz", 100),
    CT_CHOICE("133_mhz", "133 MHz", 133),
    CT_CHOICE("166_mhz", "166 MHz", 166),
    CT_CHOICE("200_mhz", "200 MHz", 200),
    CT_CHOICE("233_mhz", "233 MHz", 233),
    CT_CHOICE("266_mhz", "266 MHz", 266),
    CT_CHOICE("300_mhz", "300 MHz", 300),
    CT_CHOICE("333_mhz", "333 MHz", 333),
    CT_CHOICE("400_mhz", "400 MHz", 400),
    CT_CHOICE("450_mhz", "450 MHz", 450),
    CT_CHOICE("500_mhz", "500 MHz", 500),
    CT_CHOICE("600_mhz", "600 MHz", 600),
    CT_CHOICE("733_mhz", "733 MHz", 733));
CT_CHOICES(boot_choices,
    CT_CHOICE("hard_disk", "Hard disk", 0),
    CT_CHOICE("cdrom", "CD-ROM", 1));
CT_CHOICES(disk_model_choices,
    CT_CHOICE_RETIRED("instant", "Immediate (retired: 7200 RPM)", 0),
    CT_CHOICE("5400rpm", "5400 RPM", 1),
    CT_CHOICE("7200rpm", "7200 RPM", 2));
CT_CHOICES(ram_choices,
    CT_CHOICE("1_mb", "1 MB", 1),
    CT_CHOICE("4_mb", "4 MB", 4),
    CT_CHOICE("8_mb", "8 MB", 8),
    CT_CHOICE("12_mb", "12 MB", 12),
    CT_CHOICE("16_mb", "16 MB", 16),
    CT_CHOICE("32_mb", "32 MB", 32),
    CT_CHOICE("64_mb", "64 MB", 64),
    CT_CHOICE("128_mb", "128 MB", 128));
CT_CHOICES(early_ram_choices,
    CT_CHOICE("1_mb", "1 MB", 1),
    CT_CHOICE("4_mb", "4 MB", 4),
    CT_CHOICE("8_mb", "8 MB", 8),
    CT_CHOICE("12_mb", "12 MB", 12),
    CT_CHOICE("16_mb", "16 MB", 16),
    CT_CHOICE("32_mb", "32 MB", 32),
    CT_CHOICE("64_mb", "64 MB", 64));
CT_CONFIG_FIELDS(pc_configuration,
    CT_CHOICE_FIELD("cpu", "CPU", CT_DEFAULT("pentium_2"), cpu_choices),
    CT_CHOICE_FIELD("cpu_mhz", "CPU speed", CT_DEFAULT("300_mhz"), cpu_mhz_choices),
    CT_ADDED_CHOICE_FIELD("board", "Motherboard", CT_DEFAULT("compatible"), "compatible", board_choices),
    CT_CHOICE_FIELD("bios", "System BIOS", CT_DEFAULT("bochs"), bios_choices),
    CT_CHOICE_FIELD("bios_rev", "Bochs BIOS revision (Bochs only)", CT_DEFAULT("legacy"), bios_rev_choices),
    CT_ADDED_CHOICE_FIELD("video", "Video card", CT_DEFAULT("et4000"), "et4000", video_choices),
    CT_CHOICE_FIELD("sound_card", "Sound card", CT_DEFAULT("sound_blaster_16"), sound_card_choices),
    CT_CHOICE_FIELD("ram", "RAM", CT_DEFAULT("64_mb"), ram_choices),
    CT_CHOICE_FIELD("boot", "Boot from", CT_DEFAULT("hard_disk"), boot_choices),
    CT_ADDED_CHOICE_FIELD("disk_model", "Hard drive type", CT_DEFAULT("7200rpm"), "instant",
                          disk_model_choices));
CT_CONFIG_FIELDS(pc_early_configuration,
    CT_CHOICE_FIELD("cpu", "CPU", CT_DEFAULT("80486"), early_cpu_choices),
    CT_CHOICE_FIELD("cpu_mhz", "CPU speed", CT_DEFAULT("33_mhz"), cpu_mhz_choices),
    CT_ADDED_CHOICE_FIELD("board", "Motherboard", CT_DEFAULT("compatible"), "compatible", early_board_choices),
    CT_CHOICE_FIELD("bios", "System BIOS", CT_DEFAULT("bochs"), early_bios_choices),
    CT_CHOICE_FIELD("bios_rev", "Bochs BIOS revision (Bochs only)", CT_DEFAULT("legacy"),
                    early_bios_rev_choices),
    CT_ADDED_CHOICE_FIELD("video", "Video card", CT_DEFAULT("et4000"), "et4000", early_video_choices),
    CT_CHOICE_FIELD("sound_card", "Sound card", CT_DEFAULT("sound_blaster_16"), sound_card_choices),
    CT_CHOICE_FIELD("ram", "RAM", CT_DEFAULT("16_mb"), early_ram_choices),
    CT_CHOICE_FIELD("boot", "Boot from", CT_DEFAULT("hard_disk"), boot_choices),
    CT_ADDED_CHOICE_FIELD("disk_model", "Hard drive type", CT_DEFAULT("7200rpm"), "instant",
                          disk_model_choices));

CT_PORTS(pc_machine_ports,
    CT_PORT("keyboard", "AT keyboard port", "pc.at_keyboard", PC::bind_peripheral_port),
    CT_PORT("serial_mouse", "COM1 serial mouse", "pc.rs232_mouse", PC::bind_peripheral_port),
    CT_PORT("ps2_mouse", "PS/2 mouse port", "pc.ps2_mouse", PC::bind_peripheral_port));

CT_DEVICE_TYPE(pc_machine, "pc.machine", "IBM PC compatible",
    CT_PORT_LIST(pc_machine_ports), CT_INTERFACE_LIST(pc_machine_interfaces));

CT_LAUNCH_RESOURCES(pc_launch_resources,
    CT_LAUNCH_RESOURCE("floppy", "Floppy drive A:", "pc.drive.floppy", "floppy"),
    CT_LAUNCH_RESOURCE("hard_disk", "Hard disk C:", "pc.drive.ata_hard_disk", "disk"),
    CT_LAUNCH_RESOURCE("cdrom", "CD-ROM drive", "pc.drive.atapi_cdrom", "disc"));

CT_CONFIG_DEPENDENCIES(isa_vga_firmware_dependencies,
    {.field_id = {"video"}, .comparison = CDC_not_equal, .text = "geforce3_ti500"});
CT_CONFIG_DEPENDENCIES(non_micronics_vga_firmware_dependencies,
    {.field_id = {"bios"}, .comparison = CDC_not_equal, .text = "micronics"});
CT_CONFIG_DEPENDENCIES(geforce3_firmware_dependencies,
    CT_CONFIG_DEPENDENCY("video", "geforce3_ti500"));
CT_CONFIG_DEPENDENCIES(bochs_legacy_firmware_dependencies,
    CT_CONFIG_DEPENDENCY("bios", "bochs"),
    CT_CONFIG_DEPENDENCY("bios_rev", "legacy"));
CT_CONFIG_DEPENDENCIES(seabios_firmware_dependencies,
    CT_CONFIG_DEPENDENCY("bios", "bochs"),
    CT_CONFIG_DEPENDENCY("bios_rev", "seabios"));
CT_CONFIG_DEPENDENCIES(micronics_firmware_dependencies,
    CT_CONFIG_DEPENDENCY("bios", "micronics"));
CT_CONFIG_DEPENDENCIES(bx6_firmware_dependencies,
    CT_CONFIG_DEPENDENCY("bios", "bx6"));
#define PC_BOCHS_LEGACY_FIRMWARE \
    CT_DEPENDENT_FIRMWARE_FILE("BIOS-bochs-legacy", \
        "14173b7ec1892b521a84d9c53fbc8922c8c8a6077835de88b38b951781ecb89f", \
        "Bochs system BIOS (legacy)", bochs_legacy_firmware_dependencies)
#define PC_BOCHS_VGA_FIRMWARE(dependencies) \
    CT_DEPENDENT_FIRMWARE_FILE("VGABIOS-lgpl-latest.bin", \
        "157ee2e631c429114e48a8051c029ee79f1dc5adae59dd18178a6c6673c7cf37", \
        "Bochs ISA VGA BIOS (0.9d)", dependencies)
CT_FIRMWARE_FILES(pc_firmware_files,
    PC_BOCHS_LEGACY_FIRMWARE,
    PC_BOCHS_VGA_FIRMWARE(isa_vga_firmware_dependencies),
    CT_DEPENDENT_FIRMWARE_FILE("BIOS-bochs-latest",
        "1e06b47afbf096cb9e31ded959748e1078b8300dee068b33b98fa31955d26813",
        "Bochs system BIOS (modern rombios32)", seabios_firmware_dependencies),
    CT_DEPENDENT_FIRMWARE_FILE("BX6_EG.BIN",
        "e72f4e183084b6e7de582833894be33c7ac845c2099709cbb0195cf685c713ba",
        "Award BIOS for Abit BX6", bx6_firmware_dependencies),
    CT_DEPENDENT_FIRMWARE_FILE("Leadtek.3Ti500.64.011105_AGP.bin",
        "13a89642cd7e9214eaa81fcd151f2fb719b8382ffc8830a41c6e8f4439881e60",
        "Leadtek GeForce3 Ti 500 VBIOS 3.20.00.19", geforce3_firmware_dependencies));
CT_FIRMWARE_FILES(pc_early_firmware_files,
    PC_BOCHS_LEGACY_FIRMWARE,
    PC_BOCHS_VGA_FIRMWARE(non_micronics_vga_firmware_dependencies),
    CT_DEPENDENT_FIRMWARE_FILE("micronics386-even.bin",
        "d1e540acf4dc2fe9c34d0e07bb818b363357e00e7b14544b0c2f6bdf774fce37",
        "Micronics system BIOS (even)", micronics_firmware_dependencies),
    CT_DEPENDENT_FIRMWARE_FILE("micronics386-odd.bin",
        "eabfc3373d70fbe050c1ab98eefdf351328e7df921d561fca13cf91c7fbc9d5b",
        "Micronics system BIOS (odd)", micronics_firmware_dependencies),
    CT_DEPENDENT_FIRMWARE_FILE("ibm_vga.bin",
        "51b49761f72780a696c36f3d2e74a8168c1c99b865070f7f90b8e621a8b5ae17",
        "IBM VGA BIOS for Micronics", micronics_firmware_dependencies));
#undef PC_BOCHS_LEGACY_FIRMWARE
#undef PC_BOCHS_VGA_FIRMWARE

CT_FIRMWARE(pc_firmware, "pc", pc_firmware_files);
CT_FIRMWARE(pc_early_firmware, "pc", pc_early_firmware_files);

CT_OPTION_CHOICES(x86_interp_mode_choices,
    CT_CHOICE("interpreter", "Interpreter (instruction IRQ checks)", 0),
    CT_CHOICE("cached", "Cached interpreter (virtual blocks)", 1),
    CT_CHOICE("jit", "JIT (native code over virtual blocks)", 2));
CT_OPTION_CHOICES(early_x86_interp_mode_choices,
    CT_CHOICE("interpreter", "Interpreter (instruction IRQ checks)", 0),
    CT_CHOICE("cached", "Cached interpreter (virtual blocks)", 1));

CT_OPTION_CHOICES(ci_x87_mode_choices,
    CT_CHOICE("softfloat", "Exact SoftFloat", 0),
    CT_CHOICE("host", "Guarded host floating point", 1),
    CT_CHOICE("double", "Host native (configured precision)", 2));
#define PC_CI_X87_MODE_HELP "Host native uses the configured precision: FP32 with wide-source " \
    "propagation, forced FP64, or mixed precision following the control word. SoftFloat uses " \
    "software extended precision for PC software that requires it. Guarded host accelerates " \
    "only provably-exact cases over SoftFloat."
#if defined(EMUSYNE_X64_PARA)
CT_OPTION_CHOICES(para_x87_mode_choices,
    CT_CHOICE("direct_hardware", "Direct hardware", X87::core::DIRECT_HARDWARE));
#define PC_X87_MODE_CHOICES para_x87_mode_choices
#define PC_X87_MODE_DEFAULT X87::core::DIRECT_HARDWARE
#define PC_X87_MODE_HELP "The guest's x87, MMX and SSE run on this computer's FPU under the guest's own " \
    "control word and MXCSR, as on the real CPU."
#else
#define PC_X87_MODE_CHOICES ci_x87_mode_choices
#define PC_X87_MODE_DEFAULT 2
#define PC_X87_MODE_HELP PC_CI_X87_MODE_HELP
#endif

CT_OPTION_CHOICES(x87_note_publication_choices,
    CT_CHOICE("packed", "Packed (Slower)", X87::core::NOTE_PACKED),
    CT_CHOICE("none", "None (Faster)", X87::core::NOTE_NONE));
CT_OPTION_CHOICES(pc_timing_choices,
    CT_CHOICE("lle", "LLE", 0),
    CT_CHOICE("hle_uncapped", "HLE/uncapped", 2),
    CT_CHOICE("hle_paced", "HLE/paced", 1));


#define PC_X87_OPTIONS(choices, default_mode, help) \
    CT_CORE_OPTION_CHOICE("x87_mode", "x87 FPU Mode", default_mode, choices, \
        CT_OPTION_CATEGORY("CPU"), CT_OPTION_HELP(help)), \
    CT_CORE_OPTION_CHOICE("x87_note_publication", "x87 environment pointers", \
        X87::core::NOTE_PACKED, x87_note_publication_choices, \
        CT_OPTION_CATEGORY("Compatibility"), \
        CT_OPTION_HELP("Packed preserves the guest-visible FOP/FIP/FDP fields used by FSTENV and " \
                       "FSAVE. None is faster but may break software which inspects those fields."))

CT_OPTIONS(pc_options,
    CT_CORE_OPTION_CHOICE("pc_timing", "Timing", 0, pc_timing_choices,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Timing"),
        CT_OPTION_HELP("LLE: devices run on the CPU's cycles (exact, slower). HLE: real time, the CPU "
                       "as fast as this computer allows (uncapped) or held to the configured MHz "
                       "(paced); it needs resident execution (EL1, WHP). Takes effect at the next frame.")),
    CT_CORE_OPTION_CHOICE("x86_interp_mode", "x86 CPU Mode", 2, x86_interp_mode_choices,
        CT_OPTION_CATEGORY("CPU"),
        CT_OPTION_HELP("Cached-interpreter virtual blocks check asynchronous events only at "
                       "scheduler and architectural boundaries; the JIT additionally compiles hot "
                       "blocks to native code with identical cycle accounting.")),
    CT_CORE_OPTION_BOOL("x86_jit_async", "Async JIT compile", 1, CT_OPTION_CATEGORY("CPU"),
        CT_OPTION_HELP("Compile native blocks on the worker pool to avoid compile stalls; the "
                       "shared Async workers setting sizes the pool.")),
    CT_CORE_OPTION_BOOL("pc_fast_sse", "Fast SSE", 0, CT_OPTION_NOT_RECORDED,
        CT_OPTION_CATEGORY("CPU"),
        CT_OPTION_HELP("Skip the rare SSE exception flags the CPU would set: a little faster; a "
                       "program that reads them can go wrong. Applies at the next frame.")),
    PC_X87_OPTIONS(PC_X87_MODE_CHOICES, PC_X87_MODE_DEFAULT, PC_X87_MODE_HELP),
    CT_FRONTEND_OPTION_BOOL("force_32bit", "Force 32-bit framebuffer", 1, CT_OPTION_CATEGORY("Graphics"),
        CT_OPTION_HELP("Show the GeForce 3's 3D frames at the Vulkan renderer's 32-bit colour. Disable to "
                       "show what the game's framebuffer holds: 16-bit modes band and dither.")));

CT_OPTIONS(pc_early_options,
    CT_CORE_OPTION_CHOICE("x86_interp_mode", "x86 CPU Mode", 1, early_x86_interp_mode_choices,
        CT_OPTION_CATEGORY("CPU"),
        CT_OPTION_HELP("Cached-interpreter virtual blocks check asynchronous events only at "
                       "scheduler and architectural boundaries.")),
    PC_X87_OPTIONS(ci_x87_mode_choices, 2, PC_CI_X87_MODE_HELP));
#undef PC_X87_OPTIONS
#undef PC_X87_MODE_CHOICES
#undef PC_X87_MODE_DEFAULT
#undef PC_X87_MODE_HELP
#undef PC_CI_X87_MODE_HELP

#if EMUSYNE_HAS_MODE(pc, early)
CT_MOVED_CHOICES(pc_moved_choices,
    CT_MOVED_CHOICE("cpu", "8086", "pc.early"),
    CT_MOVED_CHOICE("cpu", "80286", "pc.early"),
    CT_MOVED_CHOICE("cpu", "80386", "pc.early"),
    CT_MOVED_CHOICE("cpu", "80486", "pc.early"));
#define PC_LLE_MOVED_CHOICES , CT_MODE_MOVED_CHOICES(pc_moved_choices)
#else
#define PC_LLE_MOVED_CHOICES
#endif

#if EMUSYNE_HAS_MODE(pc, lle)
#define PC_LLE_MODE \
    CT_CORE_MODE("pc.lle", "PC (Pentium+)", jsm::systems::PC386, "pc.machine", \
        CT_MODE_IN_DEVELOPMENT, CT_MODE_UNAVAILABLE, CT_MODE_CONFIGURATION(pc_configuration), \
        CT_MODE_OPTIONS(pc_options), \
        CT_MODE_FIRMWARE(pc_firmware), CT_MODE_LAUNCH_RESOURCES(pc_launch_resources), \
        CT_MODE_DEFAULT_RESOURCE("floppy") PC_LLE_MOVED_CHOICES),
#else
#define PC_LLE_MODE
#endif
#if EMUSYNE_HAS_MODE(pc, early)
#define PC_EARLY_MODE \
    CT_CORE_MODE("pc.early", "PC (Early)", jsm::systems::PC_EARLY, "pc.machine", \
        CT_MODE_IN_DEVELOPMENT, CT_MODE_UNAVAILABLE, CT_MODE_CONFIGURATION(pc_early_configuration), \
        CT_MODE_OPTIONS(pc_early_options), \
        CT_MODE_FIRMWARE(pc_early_firmware), CT_MODE_LAUNCH_RESOURCES(pc_launch_resources), \
        CT_MODE_DEFAULT_RESOURCE("floppy")),
#else
#define PC_EARLY_MODE
#endif

CT_MODES(pc_modes, PC_LLE_MODE PC_EARLY_MODE);
#undef PC_LLE_MODE
#undef PC_EARLY_MODE
#undef PC_LLE_MOVED_CHOICES

CT_COMPUTER_FAMILY(pc_family, "pc", "IBM PC compatible", "IBM", pc_modes);

REGISTER_HARDWARE(pc, pc_family,
    pc_gameport_contract, pc_keyboard_contract, pc_serial_mouse_contract, pc_ps2_mouse_contract,
    pc_machine, pc_at_keyboard, pc_serial_mouse, pc_ps2_mouse, pc_gameport_joystick, pc_chipset,
    pc_cpu_8086, pc_cpu_80286, pc_cpu_80386, pc_cpu_80486, pc_cpu_80586,
    pc_cpu_pentium_2, pc_cpu_pentium_3,
    pc_ram_1mb, pc_ram_4mb, pc_ram_8mb, pc_ram_12mb, pc_ram_16mb, pc_ram_32mb, pc_ram_64mb,
    pc_ram_128mb,
    pc_bios_micronics, pc_bios_bochs, pc_bios_seabios, pc_bios_bx6,
    pc_sound_adlib, pc_sound_sb16, pc_video_geforce3_ti500,
    pc_floppy_drive, pc_hard_disk, pc_cdrom_drive);

bool pc_system_config_from_request(const machine_construction_request &request,
                                   system_config &config, configuration_error &error)
{
    error.clear();
    if (!request.family || request.family->id != catalog_id{"pc"})
        return configuration_fail(error, CFE_unknown_family, "pc",
                    "construction request is not for the IBM PC family");
    if (!request.mode || (request.mode->id != catalog_id{"pc.lle"} && request.mode->id != catalog_id{"pc.early"}))
        return configuration_fail(error, CFE_unknown_mode, request.mode ? request.mode->id.value : "",
                    "construction request is not for a PC (Pentium+) or PC (Early) machine");
    if (request.configuration.schema_version != request.mode->config_schema_version)
        return configuration_fail(error, CFE_invalid_value, "schema_version",
                    "resolved configuration schema version does not match its PC machine");

    i64 cpu;
    i64 cpu_mhz;
    i64 board;
    i64 bios;
    i64 sound_card;
    i64 ram;
    i64 boot;
    i64 disk_model;
    i64 video;
    i64 bios_rev = 0;
    if (!resolved_choice_numeric_value(*request.mode, request.configuration,
                                       {"bios_rev"}, bios_rev, error)
        || !resolved_choice_numeric_value(*request.mode, request.configuration,
                                       {"cpu"}, cpu, error)
        || !resolved_choice_numeric_value(*request.mode, request.configuration,
                                          {"board"}, board, error)
        || !resolved_choice_numeric_value(*request.mode, request.configuration,
                                          {"bios"}, bios, error)
        || !resolved_choice_numeric_value(*request.mode, request.configuration,
                                          {"sound_card"}, sound_card, error)
        || !resolved_choice_numeric_value(*request.mode, request.configuration,
                                          {"ram"}, ram, error)
        || !resolved_choice_numeric_value(*request.mode, request.configuration,
                                          {"boot"}, boot, error)
        || !resolved_choice_numeric_value(*request.mode, request.configuration,
                                          {"disk_model"}, disk_model, error)
        || !resolved_choice_numeric_value(*request.mode, request.configuration,
                                          {"cpu_mhz"}, cpu_mhz, error)
        || !resolved_choice_numeric_value(*request.mode, request.configuration,
                                          {"video"}, video, error))
        return false;

    if (board == 1 && bios != 2)
        return configuration_fail(error, CFE_invalid_value, "bios",
            "Abit BX6 motherboard requires the Award BX6 BIOS; select Award BX6 in System BIOS");
    if (board != 1 && bios == 2)
        return configuration_fail(error, CFE_invalid_value, "board",
            "Award BX6 BIOS requires the Abit BX6 motherboard; select Abit BX6 in Motherboard");
    if (board != 1 && video == 1)
        return configuration_fail(error, CFE_invalid_value, "video",
            "The GeForce3 Ti 500 is an AGP card; select Abit BX6 in Motherboard");
    if (board == 1 && cpu != 5 && cpu != 6)
        return configuration_fail(error, CFE_invalid_value, "cpu",
            "Abit BX6 is a Slot 1 motherboard; select Pentium II or Pentium III in CPU");
    if (board == 1 && ram != 8 && ram != 16 && ram != 32 && ram != 64 && ram != 128)
        return configuration_fail(error, CFE_invalid_value, "ram",
            "Abit BX6 requires 8, 16, 32, 64, or 128 MB RAM for its SDRAM DIMMs");
    X86::p6_poweron_state poweron;
    if (board == 1 && !poweron.configure(static_cast<u32>(cpu_mhz), 100))
        return configuration_fail(error, CFE_invalid_value, "cpu_mhz",
            "Abit BX6's modeled 100 MHz bus requires a supported Pentium II/III multiplier; select a compatible CPU speed");

    config = {};
    config.pc_cpu = static_cast<i32>(cpu);
    config.pc_cpu_mhz = static_cast<i32>(cpu_mhz);
    config.pc_board = static_cast<i32>(board);
    config.pc_bios = static_cast<i32>(bios);
    config.pc_bios_rev = static_cast<i32>(bios_rev);
    config.pc_sound = static_cast<i32>(sound_card);
    config.pc_ram_mb = static_cast<i32>(ram);
    config.pc_boot_cdrom = static_cast<i32>(boot);
    config.pc_disk_model = static_cast<i32>(disk_model);
    config.pc_video = static_cast<i32>(video);
    return true;
}
