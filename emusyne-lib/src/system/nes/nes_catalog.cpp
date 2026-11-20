#include "system/nes/nes_catalog.h"

#include "component/controller/nes/nes_joypad.h"
#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/nes/nes_bus.h"

#define CATALOG_CORE NES::core

CT_ATTACHMENT_CONTRACT(controller_contract, "nes.controller", "NES controller port");

CT_ENDPOINTS(controller_endpoints, CT_ENDPOINT("console", "nes.controller", nes_controller_device::bind_endpoint));

CT_CONTROLS(controller_controls,
    CT_CONT_DPAD,
    CT_TWOBUTTONS(A, B),
    CT_STARTSEL);

CT_LAYOUT_DESCRIPTION(controller_layout, "NES Controller", 9.95f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_SIZED("select", "SEL", 4, 1.15f, 1.35f, .7f),
    CT_LAYOUT_SIZED("start", "STA", 5.5f, 1.15f, 1.35f, .7f),
    CT_LAYOUT_SIZED("b", "B", 7.5f, 1, 1.15f, 1.15f),
    CT_LAYOUT_SIZED("a", "A", 8.8f, 1, 1.15f, 1.15f),
    CT_LAYOUT_DOWN(2));

CT_INTERFACES(controller_interfaces,
    CT_HID_INTERFACE("controls", "NES Controller", HID_CONTROLLER,
        nes_controller_device::bind_hid, controller_controls, controller_layout));

CT_DEVICE_TYPE(nes_controller, "nes.controller", "NES Controller",
    CT_FACTORY(nes_controller_device::create, nes_controller_device::release),
    CT_POWER(nes_controller_device::power_on, nes_controller_device::power_off),
    CT_STATE(1, nes_controller_device::serialize, nes_controller_device::deserialize),
    CT_ENDPOINT_LIST(controller_endpoints), CT_INTERFACE_LIST(controller_interfaces));

CT_PORTS(console_ports,
    CT_PORT("controller.1", "Controller port 1", "nes.controller", NES::bind_controller_port),
    CT_PORT("controller.2", "Controller port 2", "nes.controller", NES::bind_controller_port));

CT_INTERFACES(console_interfaces,
    CATALOG_PIO_CHASSIS("Console controls", catalog_hid::power_reset_controls),
    CATALOG_PIO_CARTRIDGE,
    CATALOG_PIO_VIDEO_OUTPUT,
    CATALOG_PIO_AUDIO_CHANNEL(pios.audio, "audio", "Audio output"));

CT_EXTENSIONS(cartridge_extensions, ".nes", ".unf");

CT_RESOURCES(console_resources, CT_MEDIA_RESOURCE("cartridge", "Game cartridge", cartridge_extensions));

CT_DEVICE(nes_console, "nes.console", "Nintendo Entertainment System",
    console_ports, console_interfaces, console_resources);

CT_LAUNCH_RESOURCES(nes_launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "nes.console", "cartridge"));

CT_EXTENSIONS(nes_auto_detect_extensions, ".nes");

CT_MODES(nes_modes,
    CT_CORE_MODE("nes.ntsc", "NES (NTSC)", jsm::systems::NES, "nes.console",
        CT_MODE_OVERSCAN, CT_MODE_LAUNCH_RESOURCES(nes_launch_resources),
        CT_MODE_AUTO_EXTENSIONS(nes_auto_detect_extensions)),
    CT_CORE_MODE("nes.pal", "NES (PAL)", jsm::systems::NES_PAL, "nes.console",
        CT_MODE_OVERSCAN, CT_MODE_LAUNCH_RESOURCES(nes_launch_resources)));

CT_FAMILY(nes_family, "nes", "Nintendo Entertainment System", "Nintendo", nes_modes);

#undef CATALOG_CORE

REGISTER_HARDWARE(nes, nes_family, controller_contract, nes_console, nes_controller);
