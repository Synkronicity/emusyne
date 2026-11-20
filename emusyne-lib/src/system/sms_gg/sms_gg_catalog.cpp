#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/sms_gg/sms_gg_bus.h"

#include "system/sms_gg/sms_gg_catalog.h"

#define CATALOG_CORE SMSGG::core

namespace
{

CT_CONTROLS(controller_controls,
    CT_CONT_DPAD,
    CT_TWOBUTTONS(ONE, TWO),
    CT_START_ONLY);

CT_CONTROLS(second_controller_controls,
    CT_CONT_DPAD,
    CT_TWOBUTTONS(ONE, TWO));

CT_LAYOUT_DESCRIPTION(controller_layout, "Sega controller", 8.7f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_SIZED("start", "STA", 4, 1.15f, 1.75f, .7f),
    CT_LAYOUT("one", "1", 6.5f, 1),
    CT_LAYOUT("two", "2", 7.7f, 1),
    CT_LAYOUT_DOWN(2));

CT_LAYOUT_DESCRIPTION(second_controller_layout, "Sega controller", 6.2f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT("one", "1", 4, 1),
    CT_LAYOUT("two", "2", 5.2f, 1),
    CT_LAYOUT_DOWN(2));

CT_ENDPOINTS(controller_endpoints, CT_ENDPOINT("console", "sega.de9.controller", smsgg_controller_device::bind_endpoint));

CT_INTERFACES(controller_interfaces,
    CT_HID_INTERFACE("controls", "Sega two-button controller", HID_CONTROLLER,
        smsgg_controller_device::bind_hid, second_controller_controls, second_controller_layout));

CT_DEVICE_TYPE(controller, "sega.sms.controller", "Sega two-button controller",
    CT_FACTORY(smsgg_controller_device::create, smsgg_controller_device::release),
    CT_POWER(smsgg_controller_device::power_on, smsgg_controller_device::power_off),
    CT_ENDPOINT_LIST(controller_endpoints), CT_INTERFACE_LIST(controller_interfaces));

CT_CONTROLS(console_chassis_controls,
    CT_CHASSIS_POWER,
    CT_CHASSIS_RESET,
    CT_CHASSIS_PAUSE);

CT_EXTENSIONS(cartridge_extensions, ".sg", ".sms", ".gg", ".bin");

CT_RESOURCES(resources, CT_MEDIA_RESOURCE("cartridge", "Sega cartridge", cartridge_extensions));

CT_PORTS(console_ports,
    CT_PORT("controller.1", "Controller port 1", "sega.de9.controller", SMSGG::bind_controller_port),
    CT_PORT("controller.2", "Controller port 2", "sega.de9.controller", SMSGG::bind_controller_port));

CT_INTERFACES(console_interfaces,
    CATALOG_PIO_CHASSIS("Console controls", console_chassis_controls),
    CATALOG_PIO_CARTRIDGE,
    CATALOG_PIO_VIDEO_OUTPUT,
    CATALOG_PIO_AUDIO);

CT_INTERFACES(game_gear_interfaces,
    CATALOG_PIO_CONTROLS(io.integrated_controls.pio, "Game Gear controls", controller_controls, controller_layout),
    CATALOG_PIO_POWER_CHASSIS("Console controls"),
    CATALOG_PIO_CARTRIDGE,
    CATALOG_PIO_LCD,
    CATALOG_PIO_AUDIO);

CT_DEVICE(console, "sega_8bit.console", "Sega 8-bit console", console_ports, console_interfaces, resources);
CT_DEVICE(game_gear, "sega_8bit.game_gear", "Sega Game Gear", {}, game_gear_interfaces, resources);

CT_LAUNCH_RESOURCES(console_launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "sega_8bit.console", "cartridge"));
CT_LAUNCH_RESOURCES(game_gear_launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "sega_8bit.game_gear", "cartridge"));

CT_EXTENSIONS(sms_extensions, ".sg", ".sms");
CT_EXTENSIONS(gg_extensions, ".gg");

MODES(
    CT_CORE_MODE("sega_8bit.master_system_ntsc", "Sega Master System (NTSC)", jsm::systems::SMS2,
        "sega_8bit.console", CT_MODE_OVERSCAN, CT_MODE_LAUNCH_RESOURCES(console_launch_resources),
        CT_MODE_AUTO_EXTENSIONS(sms_extensions)),
    CT_CORE_MODE("sega_8bit.master_system_pal", "Sega Master System (PAL)", jsm::systems::SMS2_PAL,
        "sega_8bit.console", CT_MODE_OVERSCAN, CT_MODE_LAUNCH_RESOURCES(console_launch_resources)),
    CT_CORE_MODE("sega_8bit.game_gear", "Sega Game Gear", jsm::systems::GG, "sega_8bit.game_gear",
        CT_MODE_LAUNCH_RESOURCES(game_gear_launch_resources), CT_MODE_AUTO_EXTENSIONS(gg_extensions)));

FAMILY("sega_8bit", "Sega 8-bit", "Sega");

}

#undef CATALOG_CORE

REGISTER_HARDWARE(sms_gg, family, controller, console, game_gear);
