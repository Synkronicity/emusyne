#include "system/ps1/ps1_catalog.h"

#include "helpers/catalog_hid_common.h"
#include "system/ps1/ps1_bus.h"
#include "system/ps1/peripheral/ps1_peripheral_devices.h"

namespace
{

namespace ps1_device = PS1::SIO::peripheral_device;

CT_ATTACHMENT_CONTRACT(controller_contract, "playstation.controller", "PlayStation controller port");
CT_ATTACHMENT_CONTRACT(memory_card_contract, "playstation.memory_card", "PlayStation memory card slot");

CT_ENDPOINTS(controller_endpoints, CT_ENDPOINT("console", "playstation.controller", ps1_device::bind_controller_endpoint));

CT_CONTROLS(controller_controls,
    CT_CONT_SELECT("select", "Select"),
    CT_CONT_START("start", "Start"),
    CT_CONT_UP,
    CT_CONT_RIGHT,
    CT_CONT_DOWN,
    CT_CONT_LEFT,
    CT_CONT_LEFT_SHOULDER2("l2", "L2"),
    CT_CONT_RIGHT_SHOULDER2("r2", "R2"),
    CT_CONT_LEFT_SHOULDER("l1", "L1"),
    CT_CONT_RIGHT_SHOULDER("r1", "R1"),
    CT_FACE_DIAMOND(TRIANGLE, CIRCLE, CROSS, SQUARE),
);

CT_LAYOUT_DESCRIPTION(controller_layout, "PlayStation Controller", 10, 4.8f,
    CT_LAYOUT_SIZED("l2", "L2", 0, 0, 1.5f, .7f),
    CT_LAYOUT_SIZED("r2", "R2", 8.5f, 0, 1.5f, .7f),
    CT_LAYOUT_SIZED("l1", "L1", 0, .85f, 1.5f, .7f),
    CT_LAYOUT_SIZED("r1", "R1", 8.5f, .85f, 1.5f, .7f),
    CT_LAYOUT_UP(1.8f),
    CT_LAYOUT_LEFT(2.8f),
    CT_LAYOUT_RIGHT(2.8f),
    CT_LAYOUT_SIZED("select", "SEL", 3.6f, 3, 1.25f, .65f),
    CT_LAYOUT_SIZED("start", "STA", 5.15f, 3, 1.25f, .65f),
    CT_LAYOUT("triangle", "^", 8, 1.8f),
    CT_LAYOUT("square", "[]", 7, 2.8f),
    CT_LAYOUT("circle", "O", 9, 2.8f),
    CT_LAYOUT_DOWN(3.8f),
    CT_LAYOUT("cross", "X", 8, 3.8f),
);

CT_INTERFACES(controller_interfaces,
    CT_HID_INTERFACE("controls", "Digital controller", HID_CONTROLLER,
        ps1_device::bind_controller_hid, controller_controls, controller_layout));

CT_DEVICE_TYPE(digital_controller, "playstation.digital_controller", "PlayStation Digital Controller",
    CT_FACTORY(ps1_device::create_digital_controller, ps1_device::release_controller),
    CT_POWER(ps1_device::power_on_controller, ps1_device::power_off_controller),
    CT_STATE(1, ps1_device::serialize_controller, ps1_device::deserialize_controller),
    CT_ENDPOINT_LIST(controller_endpoints), CT_INTERFACE_LIST(controller_interfaces));

CT_DEVICE_TYPE(analog_controller, "playstation.analog_controller", "PlayStation DualShock Controller",
    CT_FACTORY(ps1_device::create_analog_controller, ps1_device::release_controller),
    CT_POWER(ps1_device::power_on_controller, ps1_device::power_off_controller),
    CT_STATE(1, ps1_device::serialize_controller, ps1_device::deserialize_controller),
    CT_ENDPOINT_LIST(controller_endpoints), CT_INTERFACE_LIST(controller_interfaces));

CT_ENDPOINTS(memory_card_endpoints, CT_ENDPOINT("console", "playstation.memory_card", ps1_device::bind_memory_card_endpoint));

CT_INTERFACES(memory_card_interfaces,
    CT_RESOURCE_INTERFACE("storage", "Memory card storage", HID_REMOVABLE_STORAGE,
        ps1_device::bind_memory_card_hid, "data"));

CT_EXTENSIONS(memory_card_extensions,
    ".mcd",
);

CT_RESOURCES(memory_card_resources,
    CT_RUNTIME_BUFFERED_RESOURCE("data", "Memory card data", memory_card_extensions));

CT_DEVICE_TYPE(memory_card, "playstation.memory_card", "PlayStation Memory Card",
    CT_FACTORY(ps1_device::create_memory_card, ps1_device::release_memory_card),
    CT_POWER(ps1_device::power_on_memory_card, ps1_device::power_off_memory_card),
    CT_STATE(1, ps1_device::serialize_memory_card, ps1_device::deserialize_memory_card),
    CT_ENDPOINT_LIST(memory_card_endpoints), CT_INTERFACE_LIST(memory_card_interfaces),
    CT_RESOURCE_LIST(memory_card_resources));

CT_PORTS(console_ports,
    CT_PORT("controller.1", "Controller port 1", "playstation.controller", PS1::SIO::bind_controller_port),
    CT_PORT("memory_card.1", "Memory card slot 1", "playstation.memory_card", PS1::SIO::bind_memory_card_port),
    CT_PORT("controller.2", "Controller port 2", "playstation.controller", PS1::SIO::bind_controller_port),
    CT_PORT("memory_card.2", "Memory card slot 2", "playstation.memory_card", PS1::SIO::bind_memory_card_port));

CT_CONTROLS(chassis_controls,
    CT_CHASSIS_POWER,
    CT_CHASSIS_RESET,
);

CT_INTERFACES(console_interfaces,
    CT_CONTROL_INTERFACE("chassis", "Console controls", HID_CHASSIS,
        CT_BIND(PS1::core, pios.chassis), chassis_controls),
    CT_RESOURCE_INTERFACE("optical_drive", "CD-ROM drive", HID_DISC_DRIVE,
        CT_BIND(PS1::core, pios.optical_drive), "optical_disc"),
    CT_RESOURCE_INTERFACE("program_loader", "Executable loader", HID_CART_PORT,
        CT_BIND(PS1::core, pios.program_loader), "program"),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(PS1::core, pios.display)),
    CT_INTERFACE("audio", "SPU audio output", HID_AUDIO_CHANNEL, CT_BIND(PS1::core, pios.audio)));

CT_EXTENSIONS(optical_disc_extensions,
    ".bin",
    ".cue",
    ".iso",
    ".chd",
    ".ccd",
);

CT_EXTENSIONS(program_extensions, ".exe");

CT_RESOURCES(console_resources,
    CT_MEDIA_RESOURCE("optical_disc", "CD-ROM disc", optical_disc_extensions),
    CT_MEDIA_RESOURCE("program", "PlayStation executable", program_extensions));

CT_DEVICE_TYPE(ps1_console, "playstation.console", "PlayStation",
    CT_PORT_LIST(console_ports), CT_INTERFACE_LIST(console_interfaces),
    CT_RESOURCE_LIST(console_resources));

CT_LAUNCH_RESOURCES(ps1_launch_resources,
    CT_LAUNCH_RESOURCE("disc", "CD-ROM disc", "playstation.console", "optical_disc"),
    CT_LAUNCH_RESOURCE("program", "Executable", "playstation.console", "program"));

CT_EXTENSIONS(ps1_auto_detect_extensions,
    ".cue",
    ".chd",
);

CT_SINGLE_FIRMWARE(ps1_firmware, "ps1", "scph1001.bin",
    "71af94d1e47a68c11e8fdb9f8368040601514a42a5a399cda48c7d3bff1e99d3",
    "BIOS (SCPH-1001 US)");

CT_CHD_MODE_CHOICES(chd_mode_choices);
CT_OPTIONS(ps1_options,
    CT_FRONTEND_OPTION_BOOL("ps1_memcard_per_game", "Per-game memory cards", 1,
        CT_OPTION_POWER_ON, CT_OPTION_CATEGORY("Saves")),
    CT_CHD_MODE_OPTION(chd_mode_choices));

CT_MODES(ps1_modes,
    CT_CORE_MODE("playstation.ntsc", "PlayStation (NTSC)", jsm::systems::PS1, "playstation.console",
        CT_MODE_OPTIONS(ps1_options), CT_MODE_FIRMWARE(ps1_firmware),
        CT_MODE_LAUNCH_RESOURCES(ps1_launch_resources),
        CT_MODE_AUTO_EXTENSIONS(ps1_auto_detect_extensions)),
    CT_CORE_MODE("playstation.pal", "PlayStation (PAL)", jsm::systems::PS1_PAL, "playstation.console",
        CT_MODE_OPTIONS(ps1_options), CT_MODE_FIRMWARE(ps1_firmware),
        CT_MODE_LAUNCH_RESOURCES(ps1_launch_resources)),
);

CT_FAMILY(ps1_family, "playstation", "Sony PlayStation", "Sony", ps1_modes);

}

REGISTER_HARDWARE(ps1, ps1_family,
    controller_contract, memory_card_contract,
    ps1_console, digital_controller, analog_controller, memory_card);
