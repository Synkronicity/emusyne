#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/cosmac_vip/vip_bus.h"

#include "system/cosmac_vip/cosmac_vip_catalog.h"
namespace
{

CT_CONTROLS(keypad_controls,
    {.id = {"key.1"}, .label = "1", .key_id = JK_1},
    {.id = {"key.2"}, .label = "2", .key_id = JK_2},
    {.id = {"key.3"}, .label = "3", .key_id = JK_3},
    {.id = {"key.c"}, .label = "C", .key_id = JK_4},
    {.id = {"key.4"}, .label = "4", .key_id = JK_Q},
    {.id = {"key.5"}, .label = "5", .key_id = JK_W},
    {.id = {"key.6"}, .label = "6", .key_id = JK_E},
    {.id = {"key.d"}, .label = "D", .key_id = JK_R},
    {.id = {"key.7"}, .label = "7", .key_id = JK_A},
    {.id = {"key.8"}, .label = "8", .key_id = JK_S},
    {.id = {"key.9"}, .label = "9", .key_id = JK_D},
    {.id = {"key.e"}, .label = "E", .key_id = JK_F},
    {.id = {"key.a"}, .label = "A", .key_id = JK_Z},
    {.id = {"key.0"}, .label = "0", .key_id = JK_X},
    {.id = {"key.b"}, .label = "B", .key_id = JK_C},
    {.id = {"key.f"}, .label = "F", .key_id = JK_V},
);

CT_LAYOUT_DESCRIPTION(keypad_layout, "COSMAC VIP keypad", 4, 4,
    {.control_id = {"key.1"}, .label = "1", .x = 0, .y = 0},
    {.control_id = {"key.2"}, .label = "2", .x = 1, .y = 0},
    {.control_id = {"key.3"}, .label = "3", .x = 2, .y = 0},
    {.control_id = {"key.c"}, .label = "C", .x = 3, .y = 0},
    {.control_id = {"key.4"}, .label = "4", .x = 0, .y = 1},
    {.control_id = {"key.5"}, .label = "5", .x = 1, .y = 1},
    {.control_id = {"key.6"}, .label = "6", .x = 2, .y = 1},
    {.control_id = {"key.d"}, .label = "D", .x = 3, .y = 1},
    {.control_id = {"key.7"}, .label = "7", .x = 0, .y = 2},
    {.control_id = {"key.8"}, .label = "8", .x = 1, .y = 2},
    {.control_id = {"key.9"}, .label = "9", .x = 2, .y = 2},
    {.control_id = {"key.e"}, .label = "E", .x = 3, .y = 2},
    {.control_id = {"key.a"}, .label = "A", .x = 0, .y = 3},
    {.control_id = {"key.0"}, .label = "0", .x = 1, .y = 3},
    {.control_id = {"key.b"}, .label = "B", .x = 2, .y = 3},
    {.control_id = {"key.f"}, .label = "F", .x = 3, .y = 3},
);

CT_EXTENSIONS(program_extensions, ".ch8", ".bin");
CT_EXTENSIONS(auto_detect_extensions, ".ch8");

CT_RESOURCES(resources, CT_MEDIA_RESOURCE("program", "CHIP-8 program", program_extensions));

CT_INTERFACES(interfaces,
    CT_HID_INTERFACE("keypad", "Hexadecimal keypad", HID_KEYBOARD,
        CT_BIND(VIP::core, pios.keyboard), keypad_controls, keypad_layout),
    CT_CONTROL_INTERFACE("chassis", "Computer controls", HID_CHASSIS,
        CT_BIND(VIP::core, pios.chassis), catalog_hid::power_reset_controls),
    CT_RESOURCE_INTERFACE("program_loader", "Program loader", HID_CART_PORT,
        CT_BIND(VIP::core, pios.program_loader), "program"),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(VIP::core, pios.display)),
    CT_INTERFACE("audio", "Audio", HID_AUDIO_CHANNEL, CT_BIND(VIP::core, pios.audio)));

DEVICE("cosmac_vip.computer", "COSMAC VIP");

CT_LAUNCH_RESOURCES(launch_resources,
    CT_LAUNCH_RESOURCE("program", "Program", "cosmac_vip.computer", "program"));

CT_CHOICES(ram_choices,
    CT_CHOICE("2_kib", "2 KiB", 2),
    CT_CHOICE("4_kib", "4 KiB", 4));
CT_CONFIG_FIELDS(configuration,
    CT_CHOICE_FIELD("ram", "RAM", CT_DEFAULT("2_kib"), ram_choices));

MODES(
    CT_CORE_MODE("cosmac_vip.original", "COSMAC VIP", jsm::systems::COSMAC_VIP,
        "cosmac_vip.computer", CT_MODE_CONFIGURATION(configuration),
        CT_MODE_LAUNCH_RESOURCES(launch_resources), CT_MODE_AUTO_EXTENSIONS(auto_detect_extensions)),
);

COMPUTER_FAMILY("cosmac_vip", "COSMAC VIP", "RCA");

}

REGISTER_HARDWARE(cosmac_vip, family, device);

bool cosmac_vip_system_config_from_request(const machine_construction_request &request,
    system_config &config, configuration_error &error) {
    error.clear();
    if (!request.family || request.family->id != catalog_id{"cosmac_vip"})
        return configuration_fail(error, CFE_unknown_family, "cosmac_vip",
            "construction request is not for the COSMAC VIP family");
    if (!request.mode || request.mode->id != catalog_id{"cosmac_vip.original"})
        return configuration_fail(error, CFE_unknown_mode, "cosmac_vip.original",
            "construction request is not for the COSMAC VIP");
    i64 ram;
    if (!resolved_choice_numeric_value(*request.mode, request.configuration, {"ram"}, ram, error)) return false;
    config = {};
    config.cosmac_vip_ram_kb = static_cast<i32>(ram);
    return true;
}
