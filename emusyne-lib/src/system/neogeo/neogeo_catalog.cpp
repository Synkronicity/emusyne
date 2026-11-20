#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/neogeo/ng_bus.h"

#include "system/neogeo/neogeo_catalog.h"
namespace
{

CT_EXTENSIONS(cartridge_extensions, ".neo");

CT_RESOURCES(resources, CT_MEDIA_RESOURCE("cartridge", "Neo Geo cartridge", cartridge_extensions));

CT_ATTACHMENT_CONTRACT(controller_contract, "neogeo.controller", "Neo Geo controller port");

CT_ENDPOINTS(controller_endpoints, CT_ENDPOINT("console", "neogeo.controller", NEOGEO::controller_device::bind_endpoint));

CT_CONTROLS(controller_controls,
    CT_CONT_DPAD,
    CT_FOURBUTTONS(A, B, C, D),
    CT_STARTSEL);

CT_LAYOUT_DESCRIPTION(controller_layout, "Neo Geo controller", 12.4f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_SIZED("select", "SEL", 4, 1.15f, 1.6f, .7f),
    CT_LAYOUT_SIZED("start", "STA", 5.8f, 1.15f, 1.6f, .7f),
    CT_LAYOUT("a", "A", 7.8f, 1),
    CT_LAYOUT("b", "B", 9, 1),
    CT_LAYOUT("c", "C", 10.2f, 1),
    CT_LAYOUT("d", "D", 11.4f, 1),
    CT_LAYOUT_DOWN(2));

CT_INTERFACES(controller_interfaces,
    CT_HID_INTERFACE("controls", "Neo Geo controller", HID_CONTROLLER,
        NEOGEO::controller_device::bind_hid, controller_controls, controller_layout));

CT_DEVICE_TYPE(controller, "neogeo.controller", "Neo Geo controller",
    CT_FACTORY(NEOGEO::controller_device::create, NEOGEO::controller_device::release),
    CT_POWER(NEOGEO::controller_device::power_on, NEOGEO::controller_device::power_off),
    CT_ENDPOINT_LIST(controller_endpoints), CT_INTERFACE_LIST(controller_interfaces));

CT_PORTS(ports,
    CT_PORT("controller.1", "Controller port 1", "neogeo.controller", NEOGEO::bind_controller_port),
    CT_PORT("controller.2", "Controller port 2", "neogeo.controller", NEOGEO::bind_controller_port));

CT_INTERFACES(interfaces,
    CT_CONTROL_INTERFACE("chassis", "Console controls", HID_CHASSIS,
        CT_BIND(NEOGEO::core, pios.chassis), catalog_hid::power_reset_controls),
    CT_RESOURCE_INTERFACE("cartridge_slot", "Cartridge slot", HID_CART_PORT,
        CT_BIND(NEOGEO::core, pios.cartridge), "cartridge"),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(NEOGEO::core, pios.display)),
    CT_INTERFACE("fm_audio", "FM and ADPCM audio", HID_AUDIO_CHANNEL,
        CT_BIND(NEOGEO::core, pios.fm_audio)),
    CT_INTERFACE("ssg_audio", "SSG audio", HID_AUDIO_CHANNEL, CT_BIND(NEOGEO::core, pios.ssg_audio)));

DEVICE_WITH_PORTS("neogeo.console", "Neo Geo");

CT_LAUNCH_RESOURCES(launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "neogeo.console", "cartridge"));

CT_SINGLE_UNKNOWN_FIRMWARE(aes_firmware, "neogeo", "neo-po.bin",
    "b6e770df3f83ec559e2727357224eb8d31666402fc673f5b77586a465fdfbde3", "AES BIOS");
CT_SINGLE_UNKNOWN_FIRMWARE(mvs_firmware, "neogeo", "sp-s2.sp1",
    "e70a563e28f462f03ccf967bb717f81648b09751072355066974defbeaa2f58a", "MVS BIOS");

CT_M68K_SPEED_CHOICES(m68k_speed_choices);
CT_OPTIONS(options,
    CT_M68K_SPEED_OPTION(m68k_speed_choices));

MODES(
    CT_CORE_MODE("neogeo.aes", "Neo Geo AES", jsm::systems::NEOGEO_AES, "neogeo.console",
        CT_MODE_OPTIONS(options), CT_MODE_FIRMWARE(aes_firmware), CT_MODE_LAUNCH_RESOURCES(launch_resources),
        CT_MODE_AUTO_EXTENSIONS(cartridge_extensions)),
    CT_CORE_MODE("neogeo.mvs", "Neo Geo MVS", jsm::systems::NEOGEO_MVS, "neogeo.console",
        CT_MODE_OPTIONS(options), CT_MODE_FIRMWARE(mvs_firmware), CT_MODE_LAUNCH_RESOURCES(launch_resources)));

FAMILY("neogeo", "Neo Geo", "SNK");

}

REGISTER_HARDWARE(neogeo, family, controller_contract, controller, device);
