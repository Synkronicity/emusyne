#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/snes/snes_bus.h"

#include "system/snes/snes_catalog.h"

#define CATALOG_CORE SNES::core

namespace
{

CONTROLS(
    CT_CONT_DPAD,
    CT_FACE_DIAMOND(X, A, B, Y),
    CT_SHOULDERS,
    CT_STARTSEL);

LAYOUT("Super Nintendo controller", 11, 4,
    CT_LAYOUT_SIZED("l", "L", 0, 0, 1.5f, .7f),
    CT_LAYOUT_SIZED("r", "R", 9.5f, 0, 1.5f, .7f),
    CT_LAYOUT_UP(1),
    CT_LAYOUT_LEFT(2),
    CT_LAYOUT_RIGHT(2),
    CT_LAYOUT_SIZED("select", "SEL", 4, 2.15f, 1.35f, .7f),
    CT_LAYOUT_SIZED("start", "STA", 5.5f, 2.15f, 1.35f, .7f),
    CT_LAYOUT("x", "X", 9, 1),
    CT_LAYOUT("y", "Y", 8, 2),
    CT_LAYOUT("a", "A", 10, 2),
    CT_LAYOUT("b", "B", 9, 3),
    CT_LAYOUT_DOWN(3));

CT_ATTACHMENT_CONTRACT(controller_contract, "snes.controller", "SNES controller port");

CT_ENDPOINTS(controller_endpoints, CT_ENDPOINT("console", "snes.controller", snes_controller_device::bind_endpoint));

CT_INTERFACES(controller_interfaces,
    CT_HID_INTERFACE("controls", "Super Nintendo controller", HID_CONTROLLER,
        snes_controller_device::bind_hid, controls, layout));

CT_DEVICE_TYPE(controller, "snes.controller", "Super Nintendo Controller",
    CT_FACTORY(snes_controller_device::create, snes_controller_device::release),
    CT_POWER(snes_controller_device::power_on, snes_controller_device::power_off),
    CT_STATE(1, snes_controller_device::serialize, snes_controller_device::deserialize),
    CT_ENDPOINT_LIST(controller_endpoints), CT_INTERFACE_LIST(controller_interfaces));

CT_EXTENSIONS(cartridge_extensions, ".sfc", ".smc", ".bin", ".smw", ".fig", ".swc");
CT_EXTENSIONS(auto_detect_extensions, ".sfc", ".smc", ".smw", ".fig", ".swc");

CT_RESOURCES(resources, CT_MEDIA_RESOURCE("cartridge", "Super Nintendo cartridge", cartridge_extensions));

CT_PORTS(ports,
    CT_PORT("controller.1", "Controller port 1", "snes.controller", SNES::controller::bind_port),
    CT_PORT("controller.2", "Controller port 2", "snes.controller", SNES::controller::bind_port));

CT_INTERFACES(interfaces,
    CATALOG_PIO_CHASSIS("Console controls", catalog_hid::power_reset_controls),
    CATALOG_PIO_CARTRIDGE,
    CATALOG_PIO_VIDEO_OUTPUT,
    CATALOG_PIO_AUDIO);

DEVICE_WITH_PORTS("snes.console", "Super Nintendo");

CT_LAUNCH_RESOURCES(launch_resources, CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "snes.console", "cartridge"));

MODES(
    CT_CORE_MODE("snes.ntsc", "Super Nintendo (NTSC)", jsm::systems::SNES, "snes.console",
        CT_MODE_LAUNCH_RESOURCES(launch_resources), CT_MODE_AUTO_EXTENSIONS(auto_detect_extensions)),
    CT_CORE_MODE("snes.pal", "Super Nintendo (PAL)", jsm::systems::SNES_PAL, "snes.console",
        CT_MODE_LAUNCH_RESOURCES(launch_resources)));

FAMILY("snes", "Super Nintendo", "Nintendo");

}

#undef CATALOG_CORE

REGISTER_HARDWARE(snes, family, controller_contract, controller, device);
