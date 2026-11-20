#include "system/apple2/apple2_catalog.h"

#include <cstdio>

#include "helpers/catalog_hid_common.h"
#include "system/apple2/apple2_bus.h"
#include "system/apple2/apple2_input_devices.h"

namespace
{

using apple2_disk_drive = APPLE_IWM::FDD<APPLE_IWM::apple2, apple2::core, floppy::apple2::DISC>;

CT_ATTACHMENT_CONTRACT(joystick_contract, "apple2e.game_io", "Apple II game I/O connector");
CT_ATTACHMENT_CONTRACT(slot_contract, "apple2e.slot", "Apple II expansion slot");
CT_ATTACHMENT_CONTRACT(disk_drive_contract, "apple2e.disk_drive", "Disk II drive connector");

}

CT_CHOICES(slot_choices,
    CT_CHOICE("empty", "Empty", 0),
    CT_CHOICE("disk2", "Disk II controller", 1));
CT_CONFIG_FIELDS(apple2_configuration,
    CT_CHOICE_FIELD("slot_1", "Slot 1", CT_DEFAULT("empty"), slot_choices),
    CT_CHOICE_FIELD("slot_2", "Slot 2", CT_DEFAULT("empty"), slot_choices),
    CT_CHOICE_FIELD("slot_3", "Slot 3", CT_DEFAULT("empty"), slot_choices),
    CT_CHOICE_FIELD("slot_4", "Slot 4", CT_DEFAULT("empty"), slot_choices),
    CT_CHOICE_FIELD("slot_5", "Slot 5", CT_DEFAULT("empty"), slot_choices),
    CT_CHOICE_FIELD("slot_6", "Slot 6", CT_DEFAULT("disk2"), slot_choices),
    CT_CHOICE_FIELD("slot_7", "Slot 7", CT_DEFAULT("empty"), slot_choices));

CT_ENDPOINTS(joystick_endpoints, CT_ENDPOINT("game_io", "apple2e.game_io", apple2::joystick_factory::bind_endpoint));

CT_CONTROLS(joystick_controls,
    CT_CONT_DPAD,
    CT_CONT_FIRE1("open_apple", "Open Apple"),
    CT_CONT_FIRE2("closed_apple", "Closed Apple"),
);

CT_LAYOUT_DESCRIPTION(joystick_layout, "Apple IIe Joystick", 6.2f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_DOWN(2),
    CT_LAYOUT("open_apple", "OA", 4, .5f),
    CT_LAYOUT("closed_apple", "CA", 5.2f, .5f),
);

CT_INTERFACES(joystick_interfaces,
    CT_HID_INTERFACE("controls", "Apple II game controls", HID_CONTROLLER,
        apple2::joystick_factory::bind_hid, joystick_controls, joystick_layout));

CT_DEVICE_TYPE(apple2_joystick, "apple2e.joystick", "Apple IIe Joystick",
    CT_FACTORY(apple2::joystick_factory::create, apple2::joystick_factory::release),
    CT_POWER(apple2::joystick_factory::power_on, apple2::joystick_factory::power_off),
    CT_ENDPOINT_LIST(joystick_endpoints), CT_INTERFACE_LIST(joystick_interfaces));

CT_ENDPOINTS(disk2_endpoints,
    CT_ENDPOINT("slot", "apple2e.slot", [](void *device) -> attachment_endpoint_binding { return {.object = device}; }));

CT_PORTS(disk2_ports,
    CT_REQUIRED_CONSTRUCT_PORT("drive.1", "Disk II drive 1", "apple2e.disk_drive", apple2::slot::bind_drive_port),
    CT_REQUIRED_CONSTRUCT_PORT("drive.2", "Disk II drive 2", "apple2e.disk_drive", apple2::slot::bind_drive_port));

CT_DEVICE_TYPE(disk2_controller, "apple2e.disk2_controller", "Disk II Controller Card",
    CT_ENDPOINT_LIST(disk2_endpoints), CT_PORT_LIST(disk2_ports));

CT_ENDPOINTS(disk_drive_endpoints,
    CT_ENDPOINT("controller", "apple2e.disk_drive",
        [](void *device) -> attachment_endpoint_binding { return {.object = device}; }));

CT_INTERFACES(disk_drive_interfaces,
    CT_RESOURCE_INTERFACE("media", "5.25-inch floppy drive", HID_DISC_DRIVE,
        CT_BIND(apple2_disk_drive, pio), "floppy"));

CT_EXTENSIONS(disk_drive_extensions,
    ".dsk",
    ".nib",
    ".do",
    ".po",
    ".2mg",
);

CT_BLANK_MEDIA_PROFILES(disk_drive_blank_media,
    CT_BLANK_MEDIA("dos_33_140k", "140 KB 5.25-inch floppy", ".dsk", 35 * 16 * 256, 256));
CT_RESOURCES(disk_drive_resources,
    CT_BLOCK_RESOURCE("floppy", "5.25-inch floppy", CAP_runtime,
        disk_drive_extensions, disk_drive_blank_media));
CT_DEVICE_TYPE(disk_drive, "apple2e.disk_drive", "Disk II 5.25-inch Drive",
    CT_ENDPOINT_LIST(disk_drive_endpoints), CT_INTERFACE_LIST(disk_drive_interfaces),
    CT_RESOURCE_LIST(disk_drive_resources));

CT_PORTS(machine_ports,
    CT_PORT("game_io", "Game I/O connector", "apple2e.game_io", apple2::bind_game_io_port),
    CT_CONSTRUCT_PORT("slot.1", "Slot 1", "apple2e.slot", apple2::bind_slot_port),
    CT_CONSTRUCT_PORT("slot.2", "Slot 2", "apple2e.slot", apple2::bind_slot_port),
    CT_CONSTRUCT_PORT("slot.3", "Slot 3", "apple2e.slot", apple2::bind_slot_port),
    CT_CONSTRUCT_PORT("slot.4", "Slot 4", "apple2e.slot", apple2::bind_slot_port),
    CT_CONSTRUCT_PORT("slot.5", "Slot 5", "apple2e.slot", apple2::bind_slot_port),
    CT_CONSTRUCT_PORT("slot.6", "Slot 6", "apple2e.slot", apple2::bind_slot_port),
    CT_CONSTRUCT_PORT("slot.7", "Slot 7", "apple2e.slot", apple2::bind_slot_port));

CT_CONTROLS(chassis_controls,
    CT_CHASSIS_POWER,
);

CT_CONTROLS(keyboard_controls,
    CT_KEY(escape, "Esc", JK_ESC),
    CT_KEYS_KEY_1_0,
    CT_KEY(minus, "-", JK_MINUS),
    CT_KEY(equals, "=", JK_EQUALS),
    CT_KEY(backspace, "Delete", JK_BACKSPACE),
    CT_KEY(tab, "Tab", JK_TAB),
    CT_KEYS_Q_P,
    CT_KEY(bracket_left, "[", JK_SQUARE_BRACKET_LEFT),
    CT_KEY(bracket_right, "]", JK_SQUARE_BRACKET_RIGHT),
    CT_KEY(backslash, "\\", JK_SLASH_BW),
    CT_TOGGLE_KEY(left_control, "Ctrl", JK_CTRL),
    CT_KEYS_A_L,
    CT_KEY(semicolon, ";", JK_SEMICOLON),
    CT_KEY(apostrophe, "'", JK_APOSTROPHE),
    CT_KEY(enter, "Return", JK_ENTER),
    CT_TOGGLE_KEY(left_shift, "Shift", JK_SHIFT),
    CT_KEYS_Z_M,
    CT_KEY_KIND(comma, ",", JK_COMMA, HCK_momentary_button),
    CT_KEY(period, ".", JK_DOT),
    CT_KEY(slash, "/", JK_SLASH_FW),
    CT_TOGGLE_KEY(right_shift, "Shift", JK_RSHIFT),
    CT_KEY(arrow_up, "Up", JK_UP),
    CT_TOGGLE_KEY(caps_lock, "Caps", JK_CAPS),
    CT_TOGGLE_KEY(open_apple, "Open Apple", JK_OPTION),
    CT_KEY(space, "Space", JK_SPACE),
    CT_TOGGLE_KEY(closed_apple, "Closed Apple", JK_CMD),
    CT_KEY(arrow_left, "Left", JK_LEFT),
    CT_KEY(arrow_down, "Down", JK_DOWN),
    CT_KEY(arrow_right, "Right", JK_RIGHT),
);

#define A2_KEY_ITEM(key_id, label_text, px, py, pw, toggle) \
    { \
        .control_id = {#key_id}, \
        .label = label_text, \
        .x = px, \
        .y = py, \
        .width = pw, \
        .height = 1, \
        .virtual_toggle = toggle, \
    }

#define A2_KEY_SHIFT(key_id, label_text, shifted_text, px, py) \
    { \
        .control_id = {#key_id}, .label = label_text, .shifted_label = shifted_text, \
        .x = px, .y = py, .width = 1, .height = 1, \
    }

CT_LAYOUT_DESCRIPTION(keyboard_layout, "Apple IIe Keyboard", 14.5f, 5,
    A2_KEY_ITEM(escape, "Esc", 0, 0, 1, false),
    A2_KEY_SHIFT(key_1, "1", "!", 1, 0),
    A2_KEY_SHIFT(key_2, "2", "@", 2, 0),
    A2_KEY_SHIFT(key_3, "3", "#", 3, 0),
    A2_KEY_SHIFT(key_4, "4", "$", 4, 0),
    A2_KEY_SHIFT(key_5, "5", "%", 5, 0),
    A2_KEY_SHIFT(key_6, "6", "^", 6, 0),
    A2_KEY_SHIFT(key_7, "7", "&", 7, 0),
    A2_KEY_SHIFT(key_8, "8", "*", 8, 0),
    A2_KEY_SHIFT(key_9, "9", "(", 9, 0),
    A2_KEY_SHIFT(key_0, "0", ")", 10, 0),
    A2_KEY_SHIFT(minus, "-", "_", 11, 0),
    A2_KEY_SHIFT(equals, "=", "+", 12, 0),
    A2_KEY_ITEM(backspace, "Delete", 13, 0, 1.5f, false),

    A2_KEY_ITEM(tab, "Tab", 0, 1, 1.5f, false),
    CT_KEY_LAYOUT_Q_P(1.5f, 1),
    A2_KEY_SHIFT(bracket_left, "[", "{", 11.5f, 1),
    A2_KEY_SHIFT(bracket_right, "]", "}", 12.5f, 1),
    A2_KEY_SHIFT(backslash, "\\", "|", 13.5f, 1),

    A2_KEY_ITEM(left_control, "Ctrl", 0, 2, 1.5f, true),
    CT_KEY_LAYOUT_A_L(1.5f, 2),
    A2_KEY_SHIFT(semicolon, ";", ":", 10.5f, 2),
    A2_KEY_SHIFT(apostrophe, "'", "\"", 11.5f, 2),
    A2_KEY_ITEM(enter, "Return", 12.5f, 2, 2, false),

    A2_KEY_ITEM(left_shift, "Shift", 0, 3, 1.7f, true),
    CT_KEY_LAYOUT_Z_M(1.7f, 3),
    A2_KEY_SHIFT(comma, ",", "<", 8.7f, 3),
    A2_KEY_SHIFT(period, ".", ">", 9.7f, 3),
    A2_KEY_SHIFT(slash, "/", "?", 10.7f, 3),
    A2_KEY_ITEM(right_shift, "Shift", 11.7f, 3, 1.5f, true),
    A2_KEY_ITEM(arrow_up, "Up", 13.2f, 3, 1, false),

    A2_KEY_ITEM(caps_lock, "Caps", 0, 4, 1.5f, true),
    A2_KEY_ITEM(open_apple, "OA", 1.5f, 4, 1.3f, true),
    A2_KEY_ITEM(space, "Space", 2.8f, 4, 6, false),
    A2_KEY_ITEM(closed_apple, "CA", 8.8f, 4, 1.3f, true),
    A2_KEY_ITEM(arrow_left, "Left", 10.1f, 4, 1, false),
    A2_KEY_ITEM(arrow_down, "Down", 11.1f, 4, 1, false),
    A2_KEY_ITEM(arrow_right, "Right", 12.1f, 4, 1, false),
);

#undef A2_KEY_ITEM
#undef A2_KEY_SHIFT

CT_INTERFACES(machine_interfaces,
    CT_HID_INTERFACE("keyboard", "Integrated keyboard", HID_KEYBOARD,
        CT_BIND(apple2::core, pios.keyboard), keyboard_controls, keyboard_layout),
    CT_CONTROL_INTERFACE("chassis", "Apple IIe chassis", HID_CHASSIS,
        CT_BIND(apple2::core, pios.chassis), chassis_controls),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(apple2::core, pios.display)),
    CT_INTERFACE("audio", "Speaker output", HID_AUDIO_CHANNEL, CT_BIND(apple2::core, pios.audio)));

CT_DEVICE_TYPE(apple2_machine, "apple2e.machine", "Apple IIe",
    CT_PORT_LIST(machine_ports), CT_INTERFACE_LIST(machine_interfaces));
CT_LAUNCH_RESOURCES(apple2_launch_resources,
    CT_OWNED_LAUNCH_RESOURCE("floppy.1", "Floppy drive 1",
        "apple2e.disk_drive", "floppy", "apple2e.floppy.1"),
    CT_OWNED_LAUNCH_RESOURCE("floppy.2", "Floppy drive 2",
        "apple2e.disk_drive", "floppy", "apple2e.floppy.2"));

CT_EXTENSIONS(apple2_auto_detect_extensions,
    ".dsk",
);

CT_FIRMWARE_FILES(apple2_firmware_files,
    CT_FIRMWARE_FILE("apple2e.rom", "1fb812584c6633fa16b77b20915986ed1178d1e6fc07a647f7ee8d4e6ab9d40b", "Main ROM"),
    CT_FIRMWARE_FILE("apple2e_video.rom", "52c3b87900ac939f6525402cab1ccfd8f8259290fc6df54da48fb4c98ae3ed0f", "Video ROM"),
    CT_OPTIONAL_FIRMWARE_FILE("Apple Disk II 16 Sector Interface Card ROM P5 - 341-0027.bin",
        "de1e3e035878bab43d0af8fe38f5839c527e9548647036598ee6fe7ec74d2a7d", "Disk II Boot ROM"));
CT_FIRMWARE(apple2_firmware, "apple2", apple2_firmware_files);

CT_MODES(apple2_modes,
    CT_CORE_MODE("apple2.enhanced", "Apple IIe", jsm::systems::APPLEIIe, "apple2e.machine",
        CT_MODE_CONFIGURATION(apple2_configuration), CT_MODE_FIRMWARE(apple2_firmware),
        CT_MODE_LAUNCH_RESOURCES(apple2_launch_resources), CT_MODE_DEFAULT_RESOURCE("floppy.1"),
        CT_MODE_AUTO_EXTENSIONS(apple2_auto_detect_extensions)),
);

CT_COMPUTER_FAMILY(apple2_family, "apple2", "Apple II", "Apple", apple2_modes);

REGISTER_HARDWARE(apple2, apple2_family,
    joystick_contract, slot_contract, disk_drive_contract,
    apple2_machine, apple2_joystick, disk2_controller, disk_drive);

bool apple2_system_config_from_request(const machine_construction_request &request, system_config &config,
    configuration_error &error)
{
    error.clear();
    if (!request.family || request.family->id != catalog_id{"apple2"})
        return configuration_fail(error, CFE_unknown_family, "apple2",
                    "construction request is not for the Apple II family");
    if (!request.mode
        || request.mode->id != catalog_id{"apple2.enhanced"})
        return configuration_fail(error, CFE_unknown_mode, "apple2.enhanced",
                    "construction request is not for Apple IIe");
    if (request.configuration.schema_version
        != request.mode->config_schema_version)
        return configuration_fail(error, CFE_schema_mismatch, "schema_version",
                    "resolved configuration schema does not match Apple IIe");

    config = {};
    for (i32 slot = 1; slot < 8; slot++) {
        char field_id[16];
        std::snprintf(field_id, sizeof(field_id), "slot_%d", slot);
        const resolved_configuration_entry *entry =
                request.configuration.find(field_id);
        if (!entry || entry->value.kind != CVK_choice)
            return configuration_fail(error, CFE_missing_value, field_id,
                        "Apple IIe slot configuration is missing");
        const char *card = entry->value.text == "disk2"
                ? "disk2" : entry->value.text == "empty"
                ? "empty" : nullptr;
        if (!card)
            return configuration_fail(error, CFE_unknown_choice, field_id,
                        "Apple IIe slot card is not implemented");
        std::snprintf(config.slots[slot], sizeof(config.slots[slot]), "%s", card);
    }
    return true;
}
