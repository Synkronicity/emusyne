#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/tg16/tg16_bus.h"
#include "system/tg16/tg16_multitap.h"

#include "system/tg16/tg16_catalog.h"
namespace
{

CT_EXTENSIONS(cartridge_extensions, ".pce", ".bin");
CT_EXTENSIONS(disc_extensions, ".cue", ".bin", ".chd", ".ccd");
CT_EXTENSIONS(auto_detect_extensions, ".pce");

CT_RESOURCES(cartridge_resources, CT_MEDIA_RESOURCE("cartridge", "HuCard", cartridge_extensions));
CT_RESOURCES(cd_resources,
    CT_MEDIA_RESOURCE("optical_disc", "CD-ROM disc", disc_extensions),
    CT_BUFFERED_RESOURCE("bram", "Backup RAM"));

CT_INTERFACES(cartridge_interfaces,
    CT_CONTROL_INTERFACE("chassis", "Console controls", HID_CHASSIS,
        CT_BIND(TG16::core, pios.chassis), catalog_hid::power_reset_controls),
    CT_RESOURCE_INTERFACE("cartridge_slot", "HuCard slot", HID_CART_PORT,
        CT_BIND(TG16::core, pios.cartridge), "cartridge"),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(TG16::core, pios.display)),
    CT_INTERFACE("psg_audio", "PSG audio", HID_AUDIO_CHANNEL, CT_BIND(TG16::core, pios.psg_audio)));

CT_INTERFACES(cd_interfaces,
    CT_CONTROL_INTERFACE("chassis", "Console controls", HID_CHASSIS,
        CT_BIND(TG16::core, pios.chassis), catalog_hid::power_reset_controls),
    CT_RESOURCE_INTERFACE("optical_drive", "CD-ROM drive", HID_DISC_DRIVE,
        CT_BIND(TG16::core, pios.optical_drive), "optical_disc"),
    CT_RESOURCE_INTERFACE("bram", "Backup RAM", HID_NVRAM,
        CT_BIND(TG16::core, pios.bram), "bram"),
    CT_INTERFACE("display", "Video output", HID_DISPLAY, CT_BIND(TG16::core, pios.display)),
    CT_INTERFACE("psg_audio", "PSG audio", HID_AUDIO_CHANNEL, CT_BIND(TG16::core, pios.psg_audio)),
    CT_INTERFACE("adpcm_audio", "ADPCM audio", HID_AUDIO_CHANNEL, CT_BIND(TG16::core, pios.adpcm_audio)),
    CT_INTERFACE("cdda_audio", "CD audio", HID_AUDIO_CHANNEL, CT_BIND(TG16::core, pios.cdda_audio)));

CT_ATTACHMENT_CONTRACT(controller_contract, "nec.pc_engine.controller", "PC Engine controller port");

constexpr catalog_id pad_capability[]{
    {"tg16.pad"},
};

constexpr catalog_id multitap_capability[]{
    {"tg16.multitap"},
};

CT_ENDPOINTS(controller_endpoints,
    CT_CAPABLE_ENDPOINT("console", "nec.pc_engine.controller", pad_capability, TG16::controller_device::bind_endpoint));

CT_CONTROLS(controller_controls,
    CT_CONT_DPAD,
    CT_TWOBUTTONS(I, II),
    CT_CONT_START("run", "Run"),
    CT_CONT_SELECT("select", "Select"));

CT_LAYOUT_DESCRIPTION(controller_layout, "PC Engine controller", 9.7f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_SIZED("select", "SEL", 4, 1.15f, 1.6f, .7f),
    CT_LAYOUT_SIZED("run", "RUN", 5.8f, 1.15f, 1.35f, .7f),
    CT_LAYOUT("ii", "II", 7.5f, 1),
    CT_LAYOUT("i", "I", 8.7f, 1),
    CT_LAYOUT_DOWN(2));

CT_INTERFACES(controller_interfaces,
    CT_HID_INTERFACE("controls", "PC Engine controller", HID_CONTROLLER,
        TG16::controller_device::bind_hid, controller_controls, controller_layout));

CT_DEVICE_TYPE(controller_device, "tg16.controller.2button", "PC Engine 2-button controller",
    CT_FACTORY(TG16::controller_device::create, TG16::controller_device::release),
    CT_POWER(TG16::controller_device::power_on, TG16::controller_device::power_off),
    CT_STATE(1, TG16::controller_device::serialize, TG16::controller_device::deserialize),
    CT_ENDPOINT_LIST(controller_endpoints), CT_INTERFACE_LIST(controller_interfaces));

CT_PORTS(multitap_ports,
    CT_CAPABLE_PORT("controller.1", "Controller port 1", "nec.pc_engine.controller", pad_capability, TG16::multitap_device::bind_port),
    CT_CAPABLE_PORT("controller.2", "Controller port 2", "nec.pc_engine.controller", pad_capability, TG16::multitap_device::bind_port),
    CT_CAPABLE_PORT("controller.3", "Controller port 3", "nec.pc_engine.controller", pad_capability, TG16::multitap_device::bind_port),
    CT_CAPABLE_PORT("controller.4", "Controller port 4", "nec.pc_engine.controller", pad_capability, TG16::multitap_device::bind_port));

CT_ENDPOINTS(multitap_endpoints,
    CT_CAPABLE_ENDPOINT("console", "nec.pc_engine.controller", multitap_capability, TG16::multitap_device::bind_endpoint));

CT_DEVICE_TYPE(multitap_device, "tg16.multitap", "TurboTap",
    CT_FACTORY(TG16::multitap_device::create, TG16::multitap_device::release),
    CT_POWER(TG16::multitap_device::power_on, TG16::multitap_device::power_off),
    CT_STATE(1, TG16::multitap_device::serialize, TG16::multitap_device::deserialize),
    CT_ENDPOINT_LIST(multitap_endpoints), CT_PORT_LIST(multitap_ports));

CT_PORTS(console_ports, CT_PORT("controller", "Controller port", "nec.pc_engine.controller", TG16::bind_console_port));

CT_DEVICE(cartridge_device, "tg16.console", "TurboGrafx-16",
    console_ports, cartridge_interfaces, cartridge_resources);
CT_DEVICE(cd_device, "tg16.cd_console", "TurboGrafx-16 CD",
    console_ports, cd_interfaces, cd_resources);

CT_LAUNCH_RESOURCES(cartridge_launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "HuCard", "tg16.console", "cartridge"));
CT_LAUNCH_RESOURCES(cd_launch_resources,
    CT_LAUNCH_RESOURCE("optical_disc", "CD-ROM disc", "tg16.cd_console", "optical_disc"));

CT_SINGLE_FIRMWARE(system_card_firmware, "tg16", "syscard3.pce",
    "df4f75feebb95e53dfef72dea0787df743e3474ba046ff5a4cb88e34dda93ff1",
    "System Card 3.0");
CT_SINGLE_UNVERIFIED_FIRMWARE(arcade_card_firmware, "tg16",
    "arcade_card_pro.pce", "Arcade Card Pro");

CT_CHD_MODE_CHOICES(chd_mode_choices);
CT_OPTIONS(cd_options,
    CT_CHD_MODE_OPTION(chd_mode_choices));

MODES(
    CT_CORE_MODE("tg16.retail", "TurboGrafx-16", jsm::systems::TURBOGRAFX16, "tg16.console",
        CT_MODE_OVERSCAN, CT_MODE_LAUNCH_RESOURCES(cartridge_launch_resources),
        CT_MODE_AUTO_EXTENSIONS(auto_detect_extensions)),
    CT_CORE_MODE("tg16.cd", "TurboGrafx-16 CD", jsm::systems::TURBOGRAFX16_CD, "tg16.cd_console",
        CT_MODE_OVERSCAN, CT_MODE_OPTIONS(cd_options), CT_MODE_FIRMWARE(system_card_firmware),
        CT_MODE_LAUNCH_RESOURCES(cd_launch_resources)),
    CT_CORE_MODE("tg16.arcade_cd", "TurboGrafx-16 Arcade CD", jsm::systems::TURBOGRAFX16_ARCADE_CD,
        "tg16.cd_console", CT_MODE_OVERSCAN, CT_MODE_OPTIONS(cd_options), CT_MODE_FIRMWARE(arcade_card_firmware),
        CT_MODE_LAUNCH_RESOURCES(cd_launch_resources)),
    CT_CORE_MODE("tg16.supergrafx", "SuperGrafx", jsm::systems::SUPERGRAFX, "tg16.console",
        CT_MODE_OVERSCAN, CT_MODE_LAUNCH_RESOURCES(cartridge_launch_resources)));

FAMILY("tg16", "PC Engine / TurboGrafx", "NEC");

}

REGISTER_HARDWARE(tg16, family, controller_contract,
    controller_device, multitap_device, cartridge_device, cd_device);
