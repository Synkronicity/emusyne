#include "system/atari2600/atari2600_catalog.h"

#include "helpers/catalog_hid_common.h"
#include "system/atari2600/atari2600_bus.h"

#define CATALOG_CORE atari2600::core

namespace atari_controller = atari2600::controller_device;

CT_ATTACHMENT_CONTRACT(atari2600_controller_contract, "atari_2600.controller", "Atari 2600 controller port");

CT_ENDPOINTS(joystick_endpoints, CT_ENDPOINT("console", "atari_2600.controller", atari_controller::bind_endpoint));

CT_CONTROLS(joystick_controls,
    CT_CONT_DPAD,
    CT_CONT_FIRE1("fire", "Fire"));

CT_LAYOUT_DESCRIPTION(joystick_layout, "Atari Joystick", 5.25f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_SIZED("fire", "FIRE", 4, 1, 1.25f, 1.25f),
    CT_LAYOUT_DOWN(2));

CT_INTERFACES(joystick_interfaces,
    CT_HID_INTERFACE("controls", "Joystick", HID_CONTROLLER,
        atari_controller::bind_hid, joystick_controls, joystick_layout));

CT_DEVICE_TYPE(atari2600_joystick, "atari_2600.joystick", "Atari CX10 Joystick",
    CT_FACTORY(atari_controller::create, atari_controller::release),
    CT_POWER(atari_controller::power_on, atari_controller::power_off),
    CT_STATE(1, atari_controller::serialize, atari_controller::deserialize),
    CT_ENDPOINT_LIST(joystick_endpoints), CT_INTERFACE_LIST(joystick_interfaces));

CT_PORTS(console_ports,
    CT_PORT("controller.1", "Left controller port", "atari_2600.controller", atari2600::bind_controller_port),
    CT_PORT("controller.2", "Right controller port", "atari_2600.controller", atari2600::bind_controller_port));

CT_CONTROLS(chassis_controls,
    CT_CHASSIS_POWER,
    CT_CHASSIS_RESET,
    CT_LATCHING_CONTROL("difficulty.left", "Left Difficulty", "chassis.difficulty.left"),
    CT_LATCHING_CONTROL("difficulty.right", "Right Difficulty", "chassis.difficulty.right"),
    CT_LATCHING_CONTROL("television_type", "Color / B&W", "chassis.television_type"),
    CT_CONTROL("game_select", "Game Select", "chassis.game_select"));

CT_INTERFACES(console_interfaces,
    CATALOG_PIO_CHASSIS("Console switches", chassis_controls),
    CATALOG_PIO_CARTRIDGE,
    CATALOG_PIO_VIDEO_OUTPUT);

CT_EXTENSIONS(cartridge_extensions, ".a26", ".bin", ".rom");

CT_RESOURCES(console_resources, CT_MEDIA_RESOURCE("cartridge", "Game cartridge", cartridge_extensions));

CT_DEVICE(atari2600_console, "atari_2600.console", "Atari 2600",
    console_ports, console_interfaces, console_resources);

CT_LAUNCH_RESOURCES(atari2600_launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "atari_2600.console", "cartridge"));

CT_EXTENSIONS(atari2600_auto_detect_extensions, ".a26");

CT_MODES(atari2600_modes,
    CT_CORE_MODE("atari_2600.ntsc", "Atari 2600 (NTSC)", jsm::systems::ATARI2600,
        "atari_2600.console", CT_MODE_OVERSCAN, CT_MODE_LAUNCH_RESOURCES(atari2600_launch_resources),
        CT_MODE_AUTO_EXTENSIONS(atari2600_auto_detect_extensions)),
    CT_CORE_MODE("atari_2600.pal", "Atari 2600 (PAL)", jsm::systems::ATARI2600_PAL,
        "atari_2600.console", CT_MODE_OVERSCAN, CT_MODE_LAUNCH_RESOURCES(atari2600_launch_resources)));

CT_FAMILY(atari2600_family, "atari_2600", "Atari 2600", "Atari", atari2600_modes);

#undef CATALOG_CORE

REGISTER_HARDWARE(atari2600, atari2600_family,
    atari2600_controller_contract, atari2600_console, atari2600_joystick);
