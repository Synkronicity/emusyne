#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/pv1000/pv1000_bus.h"

#include "system/pv1000/pv1000_catalog.h"
namespace
{

CT_EXTENSIONS(cartridge_extensions, ".bin");

CT_RESOURCES(resources, CT_MEDIA_RESOURCE("cartridge", "PV-1000 cartridge", cartridge_extensions));

CT_ATTACHMENT_CONTRACT(controller_contract, "pv1000.controller", "PV-1000 controller port");

CT_ENDPOINTS(controller_endpoints, CT_ENDPOINT("console", "pv1000.controller", pv1000_controller_device::bind_endpoint));

CT_CONTROLS(controller_controls,
    CT_CONT_DPAD,
    CT_TWOBUTTONS(ONE, TWO),
    CT_STARTSEL);

CT_LAYOUT_DESCRIPTION(controller_layout, "PV-1000 controller", 9.7f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_SIZED("select", "SEL", 4, 1.15f, 1.35f, .7f),
    CT_LAYOUT_SIZED("start", "STA", 5.5f, 1.15f, 1.35f, .7f),
    CT_LAYOUT("two", "2", 7.5f, 1),
    CT_LAYOUT("one", "1", 8.7f, 1),
    CT_LAYOUT_DOWN(2));

CT_INTERFACES(controller_interfaces,
    CT_HID_INTERFACE("controls", "PV-1000 controller", HID_CONTROLLER,
        pv1000_controller_device::bind_hid, controller_controls, controller_layout));

CT_DEVICE_TYPE(controller, "pv1000.controller", "PV-1000 controller",
    CT_FACTORY(pv1000_controller_device::create, pv1000_controller_device::release),
    CT_POWER(pv1000_controller_device::power_on, pv1000_controller_device::power_off),
    CT_STATE(1, pv1000_controller_device::serialize, pv1000_controller_device::deserialize),
    CT_ENDPOINT_LIST(controller_endpoints), CT_INTERFACE_LIST(controller_interfaces));

CT_PORTS(ports,
    CT_PORT("controller.1", "Controller port 1", "pv1000.controller", CASIO_PV1000::bind_controller_port),
    CT_PORT("controller.2", "Controller port 2", "pv1000.controller", CASIO_PV1000::bind_controller_port));

CT_INTERFACES(interfaces,
    CT_CONTROL_INTERFACE("chassis", "Console controls", HID_CHASSIS,
        CT_BIND(CASIO_PV1000::core, pios.chassis), catalog_hid::power_reset_controls),
    CT_RESOURCE_INTERFACE("cartridge_slot", "Cartridge slot", HID_CART_PORT,
        CT_BIND(CASIO_PV1000::core, pios.cartridge), "cartridge"),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(CASIO_PV1000::core, pios.display)),
    CT_INTERFACE("audio", "Audio", HID_AUDIO_CHANNEL, CT_BIND(CASIO_PV1000::core, pios.audio)));

DEVICE_WITH_PORTS("pv1000.console", "Casio PV-1000");

CT_LAUNCH_RESOURCES(launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "pv1000.console", "cartridge"));

MODES(
    CT_CORE_MODE("pv1000.retail", "Casio PV-1000", jsm::systems::CASIO_PV1000,
        "pv1000.console", CT_MODE_LAUNCH_RESOURCES(launch_resources)));

FAMILY("pv1000", "Casio PV-1000", "Casio");

}

REGISTER_HARDWARE(pv1000, family, controller_contract, controller, device);
