#include "system/dreamcast/dc_catalog.h"

#include "helpers/catalog_hid_common.h"
#include "system/dreamcast/dc_bus.h"
#include "system/dreamcast/maple/dc_peripheral_devices.h"

namespace
{

using DREAMCAST::core;
namespace dc_device = DREAMCAST::PERIPHERAL::DEVICE;

CT_ATTACHMENT_CONTRACT(maple_contract, "dreamcast.maple", "Dreamcast Maple main device");
CT_ATTACHMENT_CONTRACT(expansion_contract, "dreamcast.maple_expansion", "Dreamcast Maple expansion device");

CT_ENDPOINTS(controller_endpoints, CT_ENDPOINT("maple", "dreamcast.maple", dc_device::bind_controller_endpoint));

CT_CONTROLS(controller_controls,
    CT_CONT_DPAD,
    CT_FACE_DIAMOND(Y, B, A, X),
    CT_START_ONLY,
    {.id = {"stick_x"}, .label = "Stick X", .kind = HCK_analog_axis, .semantic_id = {"controller.stick_x"}},
    {.id = {"stick_y"}, .label = "Stick Y", .kind = HCK_analog_axis, .semantic_id = {"controller.stick_y"}},
    {.id = {"trigger_left"}, .label = "L", .kind = HCK_analog_axis, .semantic_id = {"controller.shoulder_left"}},
    {.id = {"trigger_right"}, .label = "R", .kind = HCK_analog_axis, .semantic_id = {"controller.shoulder_right"}},
);

CT_LAYOUT_DESCRIPTION(controller_layout, "Dreamcast Controller", 9, 4,
    CT_LAYOUT_SIZED("trigger_left", "L", 0, 0, 2, .7f),
    CT_LAYOUT_SIZED("trigger_right", "R", 7, 0, 2, .7f),
    CT_LAYOUT_UP(1),
    CT_LAYOUT_LEFT(2),
    CT_LAYOUT_RIGHT(2),
    CT_LAYOUT_SIZED("start", "STA", 4, 2.15f, 1.6f, .7f),
    CT_LAYOUT("y", "Y", 7, 1),
    CT_LAYOUT("x", "X", 6, 2),
    CT_LAYOUT("b", "B", 8, 2),
    CT_LAYOUT_DOWN(3),
    CT_LAYOUT("a", "A", 7, 3),
);

CT_INTERFACES(controller_interfaces,
    CT_HID_INTERFACE("controls", "Dreamcast controller", HID_CONTROLLER,
        dc_device::bind_controller_hid, controller_controls, controller_layout));

CT_PORTS(controller_ports,
    CT_PORT("expansion.1", "Expansion socket 1", "dreamcast.maple_expansion", dc_device::bind_controller_port),
    CT_PORT("expansion.2", "Expansion socket 2", "dreamcast.maple_expansion", dc_device::bind_controller_port));

CT_DEVICE_TYPE(dreamcast_controller, "dreamcast.controller", "Dreamcast Controller",
    CT_FACTORY(dc_device::create_controller, dc_device::release_controller),
    CT_POWER(dc_device::power_on_controller, dc_device::power_off_controller),
    CT_ENDPOINT_LIST(controller_endpoints), CT_PORT_LIST(controller_ports),
    CT_INTERFACE_LIST(controller_interfaces));

CT_ENDPOINTS(keyboard_endpoints, CT_ENDPOINT("maple", "dreamcast.maple", dc_device::bind_keyboard_endpoint));

CT_CONTROLS(keyboard_controls,
    CT_KEY(escape, "Esc", JK_ESC),
    CT_KEYS_F1_F7,
    CT_KEY(grave, "`", JK_TILDE),
    CT_KEYS_1_0,
    CT_KEY(minus, "-", JK_MINUS),
    CT_KEY(equals, "=", JK_EQUALS),
    CT_KEY(backspace, "Backspace", JK_BACKSPACE),
    CT_KEY(tab, "Tab", JK_TAB),
    CT_KEYS_Q_P,
    CT_KEY(bracket_left, "[", JK_SQUARE_BRACKET_LEFT),
    CT_KEY(bracket_right, "]", JK_SQUARE_BRACKET_RIGHT),
    CT_KEY(backslash, "\\", JK_SLASH_BW),
    CT_KEY(caps_lock, "Caps", JK_CAPS),
    CT_KEYS_A_L,
    CT_KEY(semicolon, ";", JK_SEMICOLON),
    CT_KEY(apostrophe, "'", JK_APOSTROPHE),
    CT_KEY(enter, "Enter", JK_ENTER),
    CT_KEY(left_shift, "Shift", JK_SHIFT),
    CT_KEYS_Z_M,
    CT_KEY(comma, ",", JK_COMMA),
    CT_KEY(period, ".", JK_DOT),
    CT_KEY(slash, "/", JK_SLASH_FW),
    CT_KEY(right_shift, "Shift", JK_RSHIFT),
    CT_KEY(left_control, "Ctrl", JK_CTRL),
    CT_KEY(left_alt, "Alt", JK_OPTION),
    CT_KEY(space, "Space", JK_SPACE),
    CT_KEY(left_gui, "Cmd", JK_CMD),
    CT_KEYS_ARROW_KEYS,
);

#define DC_KEY_ITEM(id, label_text, px, py, pw, toggle) \
    { \
        .control_id = {#id}, \
        .label = label_text, \
        .x = px, \
        .y = py, \
        .width = pw, \
        .height = 1, \
        .virtual_toggle = toggle, \
    }

#define DC_KEY_SHIFT(id, label_text, shifted_text, px, py) \
    { \
        .control_id = {#id}, .label = label_text, .shifted_label = shifted_text, \
        .x = px, .y = py, .width = 1, .height = 1, \
    }

#define DC_KEY_SHIFT_W(id, label_text, shifted_text, px, py, pw) \
    { \
        .control_id = {#id}, .label = label_text, .shifted_label = shifted_text, \
        .x = px, .y = py, .width = pw, .height = 1, \
    }

CT_LAYOUT_DESCRIPTION(keyboard_layout, "Dreamcast Keyboard", 15, 6,
    DC_KEY_ITEM(escape, "Esc", 0, 0, 1.4f, false),
    DC_KEY_ITEM(f1, "F1", 2, 0, 1, false),
    DC_KEY_ITEM(f2, "F2", 3, 0, 1, false),
    DC_KEY_ITEM(f3, "F3", 4, 0, 1, false),
    DC_KEY_ITEM(f4, "F4", 5, 0, 1, false),
    DC_KEY_ITEM(f5, "F5", 6, 0, 1, false),
    DC_KEY_ITEM(f6, "F6", 7, 0, 1, false),
    DC_KEY_ITEM(f7, "F7", 8, 0, 1, false),

    DC_KEY_SHIFT(grave, "`", "~", 0, 1),
    DC_KEY_SHIFT(1, "1", "!", 1, 1),
    DC_KEY_SHIFT(2, "2", "@", 2, 1),
    DC_KEY_SHIFT(3, "3", "#", 3, 1),
    DC_KEY_SHIFT(4, "4", "$", 4, 1),
    DC_KEY_SHIFT(5, "5", "%", 5, 1),
    DC_KEY_SHIFT(6, "6", "^", 6, 1),
    DC_KEY_SHIFT(7, "7", "&", 7, 1),
    DC_KEY_SHIFT(8, "8", "*", 8, 1),
    DC_KEY_SHIFT(9, "9", "(", 9, 1),
    DC_KEY_SHIFT(0, "0", ")", 10, 1),
    DC_KEY_SHIFT(minus, "-", "_", 11, 1),
    DC_KEY_SHIFT(equals, "=", "+", 12, 1),
    DC_KEY_ITEM(backspace, "Backspace", 13, 1, 2, false),

    DC_KEY_ITEM(tab, "Tab", 0, 2, 1.5f, false),
    CT_KEY_LAYOUT_Q_P(1.5f, 2),
    DC_KEY_SHIFT(bracket_left, "[", "{", 11.5f, 2),
    DC_KEY_SHIFT(bracket_right, "]", "}", 12.5f, 2),
    DC_KEY_SHIFT_W(backslash, "\\", "|", 13.5f, 2, 1.5f),

    DC_KEY_ITEM(caps_lock, "Caps", 0, 3, 1.8f, true),
    CT_KEY_LAYOUT_A_L(1.8f, 3),
    DC_KEY_SHIFT(semicolon, ";", ":", 10.8f, 3),
    DC_KEY_SHIFT(apostrophe, "'", "\"", 11.8f, 3),
    DC_KEY_ITEM(enter, "Enter", 12.8f, 3, 2.2f, false),

    DC_KEY_ITEM(left_shift, "Shift", 0, 4, 2.3f, true),
    CT_KEY_LAYOUT_Z_M(2.3f, 4),
    DC_KEY_SHIFT(comma, ",", "<", 9.3f, 4),
    DC_KEY_SHIFT(period, ".", ">", 10.3f, 4),
    DC_KEY_SHIFT(slash, "/", "?", 11.3f, 4),
    DC_KEY_ITEM(right_shift, "Shift", 12.3f, 4, 2.7f, true),

    DC_KEY_ITEM(left_control, "Ctrl", 0, 5, 1.6f, true),
    DC_KEY_ITEM(left_alt, "Alt", 1.6f, 5, 1.4f, true),
    DC_KEY_ITEM(space, "Space", 3, 5, 6, false),
    DC_KEY_ITEM(left_gui, "Cmd", 9, 5, 1.4f, true),
    DC_KEY_ITEM(arrow_left, "<", 11, 5, 1, false),
    DC_KEY_ITEM(arrow_up, "^", 12, 5, 1, false),
    DC_KEY_ITEM(arrow_down, "v", 13, 5, 1, false),
    DC_KEY_ITEM(arrow_right, ">", 14, 5, 1, false),
);

#undef DC_KEY_ITEM
#undef DC_KEY_SHIFT
#undef DC_KEY_SHIFT_W

CT_INTERFACES(keyboard_interfaces,
    CT_HID_INTERFACE("keys", "Dreamcast keyboard", HID_KEYBOARD,
        dc_device::bind_keyboard_hid, keyboard_controls, keyboard_layout));

CT_DEVICE_TYPE(dreamcast_keyboard, "dreamcast.keyboard", "Dreamcast Keyboard",
    CT_FACTORY(dc_device::create_keyboard, dc_device::release_keyboard),
    CT_POWER(dc_device::power_on_keyboard, dc_device::power_off_keyboard),
    CT_ENDPOINT_LIST(keyboard_endpoints), CT_INTERFACE_LIST(keyboard_interfaces));

CT_ENDPOINTS(mouse_endpoints, CT_ENDPOINT("maple", "dreamcast.maple", dc_device::bind_mouse_endpoint));

CT_INTERFACES(mouse_interfaces,
    CT_INTERFACE("pointer", "Dreamcast mouse", HID_MOUSE, dc_device::bind_mouse_hid));

CT_DEVICE_TYPE(dreamcast_mouse, "dreamcast.mouse", "Dreamcast Mouse",
    CT_FACTORY(dc_device::create_mouse, dc_device::release_mouse),
    CT_POWER(dc_device::power_on_mouse, dc_device::power_off_mouse),
    CT_ENDPOINT_LIST(mouse_endpoints), CT_INTERFACE_LIST(mouse_interfaces));

CT_ENDPOINTS(gun_endpoints, CT_ENDPOINT("maple", "dreamcast.maple", dc_device::bind_gun_endpoint));

CT_CONTROLS(gun_controls,
    {.id = {"up"}, .label = "Up", .semantic_id = {"lightgun.up"}},
    {.id = {"down"}, .label = "Down", .semantic_id = {"lightgun.down"}},
    {.id = {"left"}, .label = "Left", .semantic_id = {"lightgun.left"}},
    {.id = {"right"}, .label = "Right", .semantic_id = {"lightgun.right"}},
    {.id = {"trigger"}, .label = "Trigger", .semantic_id = {"lightgun.trigger"}},
    {.id = {"start"}, .label = "Start", .semantic_id = {"lightgun.start"}},
    {.id = {"b"}, .label = "B", .semantic_id = {"lightgun.b"}},
    {.id = {"reload"}, .label = "Reload", .semantic_id = {"lightgun.reload"}},
);

CT_LAYOUT_DESCRIPTION(gun_layout, "Dreamcast Light Gun", 7, 3.5f,
    {.control_id = {"up"}, .label = "Up", .x = 1, .y = 0},
    {.control_id = {"left"}, .label = "Left", .x = 0, .y = 1},
    {.control_id = {"right"}, .label = "Right", .x = 2, .y = 1},
    {.control_id = {"down"}, .label = "Down", .x = 1, .y = 2},
    {.control_id = {"start"}, .label = "Start", .x = 3.5f, .y = 1, .width = 1.5f},
    {.control_id = {"b"}, .label = "B", .x = 5.5f, .y = 0.5f, .width = 1.2f, .height = 1.2f},
    {.control_id = {"trigger"}, .label = "Trigger", .x = 5.5f, .y = 1.8f, .width = 1.2f, .height = 1.2f},
    {.control_id = {"reload"}, .label = "Reload", .x = 3.5f, .y = 2.5f, .width = 2.0f},
);

CT_INTERFACES(gun_interfaces,
    CT_HID_INTERFACE("aim", "Dreamcast light gun", HID_LIGHTGUN,
        dc_device::bind_gun_hid, gun_controls, gun_layout));

CT_DEVICE_TYPE(dreamcast_gun, "dreamcast.light_gun", "Dreamcast Light Gun",
    CT_FACTORY(dc_device::create_gun, dc_device::release_gun),
    CT_POWER(dc_device::power_on_gun, dc_device::power_off_gun),
    CT_ENDPOINT_LIST(gun_endpoints), CT_INTERFACE_LIST(gun_interfaces));

CT_ENDPOINTS(vmu_endpoints, CT_ENDPOINT("maple.expansion", "dreamcast.maple_expansion", dc_device::bind_vmu_endpoint));

CT_INTERFACES(vmu_interfaces,
    CT_RESOURCE_INTERFACE("storage", "VMU storage", HID_REMOVABLE_STORAGE,
        dc_device::bind_vmu_storage, "flash"),
    CT_INTERFACE("display", "VMU LCD", HID_DISPLAY, dc_device::bind_vmu_display),
    CT_INTERFACE("rtc", "VMU real-time clock", HID_RTC, dc_device::bind_vmu_rtc));

CT_EXTENSIONS(vmu_extensions,
    ".vmu",
    ".bin",
);

CT_RESOURCES(vmu_resources,
    CT_RUNTIME_BUFFERED_RESOURCE("flash", "VMU flash", vmu_extensions));

CT_DEVICE_TYPE(dreamcast_vmu, "dreamcast.vmu", "Visual Memory Unit",
    CT_FACTORY(dc_device::create_vmu, dc_device::release_vmu),
    CT_POWER(dc_device::power_on_vmu, dc_device::power_off_vmu),
    CT_ENDPOINT_LIST(vmu_endpoints), CT_INTERFACE_LIST(vmu_interfaces),
    CT_RESOURCE_LIST(vmu_resources));

CT_ENDPOINTS(rumble_endpoints, CT_ENDPOINT("maple.expansion", "dreamcast.maple_expansion", dc_device::bind_rumble_endpoint));

CT_DEVICE_TYPE(dreamcast_rumble, "dreamcast.rumble_pack", "Puru Puru Pack",
    CT_FACTORY(dc_device::create_rumble, dc_device::release_rumble),
    CT_POWER(dc_device::power_on_rumble, dc_device::power_off_rumble),
    CT_ENDPOINT_LIST(rumble_endpoints));

CT_PORTS(console_ports,
    CT_PORT("maple.a", "Maple port A", "dreamcast.maple", DREAMCAST::MAPLE::bind_port),
    CT_PORT("maple.b", "Maple port B", "dreamcast.maple", DREAMCAST::MAPLE::bind_port),
    CT_PORT("maple.c", "Maple port C", "dreamcast.maple", DREAMCAST::MAPLE::bind_port),
    CT_PORT("maple.d", "Maple port D", "dreamcast.maple", DREAMCAST::MAPLE::bind_port));

CT_CONTROLS(chassis_controls,
    CT_CHASSIS_POWER,
    CT_CHASSIS_RESET,
);

CT_INTERFACES(console_interfaces,
    CT_CONTROL_INTERFACE("chassis", "Console controls", HID_CHASSIS,
        CT_BIND(core, pios.chassis), chassis_controls),
    CT_RESOURCE_INTERFACE("optical_drive", "GD-ROM drive", HID_DISC_DRIVE,
        CT_BIND(core, pios.optical_drive), "optical_disc"),
    CT_RESOURCE_INTERFACE("program_loader", "Executable loader", HID_CART_PORT,
        CT_BIND(core, pios.program_loader), "program"),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(core, pios.display)),
    CT_INTERFACE("flash", "System flash storage", HID_NVRAM, CT_BIND(core, pios.flash)),
    CT_INTERFACE("rtc", "Real-time clock", HID_RTC, CT_BIND(core, pios.rtc)),
    CT_INTERFACE("audio_1", "AICA audio output 1", HID_AUDIO_CHANNEL, CT_BIND(core, pios.audio)),
    CT_INTERFACE("audio_2", "AICA audio output 2", HID_AUDIO_CHANNEL, CT_BIND(core, pios.vmu_audio)));

CT_EXTENSIONS(optical_disc_extensions,
    ".cdi",
    ".gdi",
    ".chd",
    ".cue",
);

CT_EXTENSIONS(program_extensions, ".elf", ".bin");

CT_RESOURCES(console_resources,
    CT_MEDIA_RESOURCE("optical_disc", "GD-ROM disc", optical_disc_extensions),
    CT_MEDIA_RESOURCE("program", "Dreamcast executable", program_extensions));

CT_DEVICE_TYPE(dreamcast_console, "dreamcast.console", "Dreamcast console",
    CT_PORT_LIST(console_ports), CT_INTERFACE_LIST(console_interfaces),
    CT_RESOURCE_LIST(console_resources));

CT_LAUNCH_RESOURCES(dreamcast_launch_resources,
    CT_LAUNCH_RESOURCE("disc", "GD-ROM disc", "dreamcast.console", "optical_disc"),
    CT_LAUNCH_RESOURCE("program", "Executable", "dreamcast.console", "program"));

CT_EXTENSIONS(dreamcast_auto_detect_extensions,
    ".gdi",
);

CT_FIRMWARE_FILES(dreamcast_firmware_files,
    CT_FIRMWARE_FILE("dc_boot.bin", "88d6a666495ad14ab5988d8cb730533cfc94ec2cfd53a7eeda14642ab0d4abf9", "Boot ROM"),
    // The flash keeps the console's settings: date, language, sound. The BIOS saves them.
    CT_WRITABLE_FIRMWARE_FILE("dc_flash.bin", "Flash ROM"));
CT_FIRMWARE(dreamcast_firmware, "dreamcast", dreamcast_firmware_files);

CT_OPTION_CHOICES(cable_choices,
    CT_CHOICE("vga", "VGA (progressive)", 1),
    CT_CHOICE("rgb", "RGB / SCART", 2),
    CT_CHOICE("composite", "Composite (NTSC 480i)", 3));
CT_OPTION_CHOICES(sh4_mode_choices,
    CT_CHOICE("interpreter", "Interpreter", 0),
    CT_CHOICE("cached_interpreter", "Cached interpreter", 1),
    CT_CHOICE("dynarec", "Dynarec", 2));
CT_OPTION_CHOICES(sh4_clock_choices,
    CT_CHOICE("100_percent", "100% (200MHz)", 100),
    CT_CHOICE("80_percent", "80%", 80),
    CT_CHOICE("60_percent", "60%", 60),
    CT_CHOICE("50_percent", "50% (100MHz)", 50),
    CT_CHOICE("40_percent", "40%", 40));
CT_OPTION_CHOICES(aica_sync_choices,
    CT_CHOICE("accurate", "Slow (accurate)", 1),
    CT_CHOICE("batched", "Fast (batched)", 3));
CT_CHD_MODE_CHOICES(chd_mode_choices);
CT_OPTION_CHOICES(gdrom_timing_choices,
    CT_CHOICE("correct", "Correct", 0),
    CT_CHOICE("fast", "Fast", 1));
CT_OPTION_CHOICES(wince_tlb_choices,
    CT_CHOICE("off", "Off", 0),
    CT_CHOICE("on", "On (force all titles)", 1),
    CT_CHOICE("auto", "Auto (approved games)", 2));
CT_OPTION_CHOICES(ssaa_choices,
    CT_CHOICE("off", "Off", 1),
    CT_CHOICE("2x2", "2x2", 2),
    CT_CHOICE("4x4", "4x4", 4));

CT_OPTIONS(dreamcast_options,
    CT_CORE_OPTION_CHOICE("dc_cable", "Video Cable", 1, cable_choices, CT_OPTION_CATEGORY("Video")),
    CT_CORE_OPTION_CHOICE("sh4_interp_mode", "SH4 CPU Mode", 2, sh4_mode_choices, CT_OPTION_CATEGORY("CPU")),
    CT_CORE_OPTION_BOOL("sh4_jit_async", "Async JIT compile", 1, CT_OPTION_CATEGORY("CPU"),
        CT_OPTION_HELP("Compile Dynarec blocks asynchronously to avoid compile stalls.")),
    CT_CORE_OPTION_CHOICE("sh4_clock_pct", "SH4 Clock (perf)", 100, sh4_clock_choices,
        CT_OPTION_CATEGORY("CPU")),
    CT_CORE_OPTION_CHOICE("aica_audio_batch", "AICA Sync", DREAMCAST::AICA::core::default_audio_batch, aica_sync_choices,
        CT_OPTION_CATEGORY("Audio")),
    CT_CHD_MODE_OPTION(chd_mode_choices),
    CT_CORE_OPTION_CHOICE("gdrom_read_mode", "GD-ROM Read Timing", 0, gdrom_timing_choices,
        CT_OPTION_CATEGORY("Storage")),
    CT_CORE_OPTION_CHOICE("sh4_wince_tlb_hack", "WinCE TLB Assist", 2, wince_tlb_choices,
        CT_OPTION_CATEGORY("Compatibility")),
    CT_CORE_OPTION_BOOL("sh4_jit_xpage_link", "JIT cross-page link cache", 1, CT_OPTION_CATEGORY("CPU"),
        CT_OPTION_HELP("Cache cross-page indirect-branch targets to skip re-translation on epoch+ASID hits.")),
    CT_FRONTEND_OPTION_BOOL("sw_renderer", "Software renderer (debug)", 0, CT_OPTION_CATEGORY("Graphics"),
        CT_OPTION_HELP("Use the reference software rasterizer instead of the hardware renderer.")),
    CT_FRONTEND_OPTION_BOOL("force_32bit", "Force 32-bit framebuffer", 1, CT_OPTION_CATEGORY("Graphics"),
        CT_OPTION_HELP("Keep enhanced 32-bit colour output. Disable to follow the game's Dreamcast "
                       "framebuffer depth, dithering, and low-bit concatenation.")),
    CT_FRONTEND_OPTION_CHOICE("ssaa", "Supersampling", 1, ssaa_choices, CT_OPTION_CATEGORY("Graphics")),
    CT_FRONTEND_OPTION_BOOL("oit_peel", "Depth-peel OIT", 1, CT_OPTION_CATEGORY("Graphics"),
        CT_OPTION_HELP("Use order-independent transparency instead of per-polygon sorting."),
        CT_OPTION_REQUIRES("vulkan.fragment_stores_atomics")),
    CT_FRONTEND_OPTION_BOOL("allow_highres", "Allow higher-than-native resolution", 0,
        CT_OPTION_CATEGORY("Graphics")),
    CT_FRONTEND_OPTION_BOOL("full_fb", "Full framebuffer emulation", 1, CT_OPTION_CATEGORY("Graphics"),
        CT_OPTION_HELP("Copy hardware renders back into emulated VRAM for mixed software and 3D output.")),
    CT_FRONTEND_OPTION_BOOL("vmu_a1_per_game", "Per-Game A1 VMU", 0, CT_OPTION_POWER_ON,
        CT_OPTION_CATEGORY("Saves")));

CT_MODES(dreamcast_modes,
    CT_CORE_MODE("dreamcast.retail", "Dreamcast", jsm::systems::DREAMCAST, "dreamcast.console",
        CT_MODE_OPTIONS(dreamcast_options), CT_MODE_FIRMWARE(dreamcast_firmware),
        CT_MODE_LAUNCH_RESOURCES(dreamcast_launch_resources),
        CT_MODE_AUTO_EXTENSIONS(dreamcast_auto_detect_extensions)),
);

CT_FAMILY(dreamcast_family, "dreamcast", "Sega Dreamcast", "Sega", dreamcast_modes);

}

REGISTER_HARDWARE(dreamcast, dreamcast_family,
    maple_contract, expansion_contract, dreamcast_console, dreamcast_controller,
    dreamcast_keyboard, dreamcast_mouse, dreamcast_gun, dreamcast_vmu, dreamcast_rumble);
