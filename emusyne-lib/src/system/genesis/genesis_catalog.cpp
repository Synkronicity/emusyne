#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "component/controller/genesis3/genesis3.h"
#include "component/controller/genesis6/genesis6.h"
#include "system/genesis/genesis_bus.h"

#include "system/genesis/genesis_catalog.h"

#define CATALOG_CORE genesis::core

namespace
{

CT_CONTROLS(three_button_controls,
    CT_CONT_DPAD,
    CT_THREEBUTTONS(A, B, C),
    CT_START_ONLY);

CT_LAYOUT_DESCRIPTION(three_button_layout, "Sega three-button controller", 9.2f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_SIZED("start", "STA", 4.2f, 1.15f, 1.7f, .7f),
    CT_LAYOUT("a", "A", 6.2f, 1.2f),
    CT_LAYOUT("b", "B", 7.2f, .6f),
    CT_LAYOUT("c", "C", 8.2f, 0),
    CT_LAYOUT_DOWN(2));

CT_ENDPOINTS(three_button_endpoints,
    CT_ENDPOINT("console", "sega.de9.controller", genesis::controller3_device::bind_endpoint));

CT_INTERFACES(three_button_interfaces,
    CT_HID_INTERFACE("controls", "Sega three-button controller", HID_CONTROLLER,
        genesis::controller3_device::bind_hid, three_button_controls, three_button_layout));

CT_DEVICE_TYPE(three_button_controller, "genesis.controller.3button", "Sega three-button controller",
    CT_FACTORY(genesis::controller3_device::create, genesis::controller3_device::release),
    CT_POWER(genesis::controller3_device::power_on, genesis::controller3_device::power_off),
    CT_STATE(1, genesis::controller3_device::serialize, genesis::controller3_device::deserialize),
    CT_ENDPOINT_LIST(three_button_endpoints), CT_INTERFACE_LIST(three_button_interfaces));

CT_CONTROLS(six_button_controls,
    CT_CONT_DPAD,
    CT_TWOBUTTONS(A, B),
    CT_CONT_FIRE3("c", "C"),
    CT_CONT_FIRE4("x", "X"),
    CT_CONT_FIRE5("y", "Y"),
    CT_CONT_FIRE6("z", "Z"),
    CT_CONT_START("start", "Start"),
    CT_CONT_SELECT("mode", "Mode"));

CT_LAYOUT_DESCRIPTION(six_button_layout, "Sega six-button controller", 11.4f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_SIZED("mode", "MODE", 4, 1.15f, 1.5f, .7f),
    CT_LAYOUT_SIZED("start", "STA", 5.7f, 1.15f, 1.7f, .7f),
    CT_LAYOUT("x", "X", 8, 0),
    CT_LAYOUT("y", "Y", 9.2f, 0),
    CT_LAYOUT("z", "Z", 10.4f, 0),
    CT_LAYOUT("a", "A", 8, 1.2f),
    CT_LAYOUT("b", "B", 9.2f, 1.2f),
    CT_LAYOUT("c", "C", 10.4f, 1.2f),
    CT_LAYOUT_DOWN(2));

CT_ENDPOINTS(six_button_endpoints,
    CT_ENDPOINT("console", "sega.de9.controller", genesis::controller_device::bind_endpoint));

CT_INTERFACES(six_button_interfaces,
    CT_HID_INTERFACE("controls", "Sega six-button controller", HID_CONTROLLER,
        genesis::controller_device::bind_hid, six_button_controls, six_button_layout));

CT_DEVICE_TYPE(six_button_controller, "genesis.controller.6button", "Sega six-button controller",
    CT_FACTORY(genesis::controller_device::create, genesis::controller_device::release),
    CT_POWER(genesis::controller_device::power_on, genesis::controller_device::power_off),
    CT_STATE(1, genesis::controller_device::serialize, genesis::controller_device::deserialize),
    CT_ENDPOINT_LIST(six_button_endpoints), CT_INTERFACE_LIST(six_button_interfaces));

CT_EXTENSIONS(cartridge_extensions, ".md", ".bin", ".gen", ".smd");
CT_EXTENSIONS(mars_cartridge_extensions, ".32x", ".bin", ".md", ".zip");
CT_EXTENSIONS(genesis_auto_extensions, ".md", ".gen", ".smd");
CT_EXTENSIONS(mars_auto_extensions, ".32x");

CT_RESOURCES(resources,
    CT_MEDIA_RESOURCE("cartridge", "Genesis cartridge", cartridge_extensions),
    CT_BUFFERED_RESOURCE("ssf_sram", "EverDrive SSF SRAM"));
CT_RESOURCES(mars_resources,
    CT_MEDIA_RESOURCE("cartridge", "32X cartridge", mars_cartridge_extensions),
    CT_BUFFERED_RESOURCE("ssf_sram", "EverDrive SSF SRAM"));

#define GENESIS_BASE_INTERFACES \
    CATALOG_PIO_CHASSIS("Console controls", catalog_hid::power_reset_controls), \
    CATALOG_PIO_CARTRIDGE, \
    CATALOG_PIO_NVRAM(pios.sram, "ssf_sram", "EverDrive SSF SRAM", "ssf_sram"), \
    CATALOG_PIO_VIDEO_OUTPUT, \
    CATALOG_PIO_AUDIO_CHANNEL(pios.ym_audio, "fm_audio", "YM2612 audio"), \
    CATALOG_PIO_AUDIO_CHANNEL(pios.psg_audio, "psg_audio", "PSG audio")

CT_INTERFACES(interfaces, GENESIS_BASE_INTERFACES);
CT_INTERFACES(mars_interfaces,
    GENESIS_BASE_INTERFACES,
    CATALOG_PIO_AUDIO_CHANNEL(pios.pwm_audio, "pwm_audio", "32X PWM audio"));

#undef GENESIS_BASE_INTERFACES

CT_PORTS(ports,
    CT_PORT("controller.1", "Controller port 1", "sega.de9.controller", genesis::bind_controller_port),
    CT_PORT("controller.2", "Controller port 2", "sega.de9.controller", genesis::bind_controller_port));

DEVICE_WITH_PORTS("genesis.console", "Sega Genesis / Mega Drive");

CT_DEVICE(mars_device, "genesis.32x_console", "Sega 32X", ports, mars_interfaces, mars_resources);

CT_LAUNCH_RESOURCES(launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "genesis.console", "cartridge"));
CT_LAUNCH_RESOURCES(mars_launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "genesis.32x_console", "cartridge"));

CT_FIRMWARE_FILES(mars_files,
    CT_FIRMWARE_FILE("32X - Genesis BIOS.bin", "a2d6b6e1544467e27d404634de6e6b0a54ed4b3babb6b71739a260e1be04ebfc", "68000 Boot ROM"),
    CT_FIRMWARE_FILE("32X - Master BIOS.bin", "4c6128229bd24dae5f11d3f569ca592665f141bef26cef937e2ce4d9b548cc3b", "Master SH-2 Boot ROM"),
    CT_FIRMWARE_FILE("32X - Slave BIOS.bin", "7bde4245ce00c51a23a1ce73a881752e7b14dc12416e175352a3807338e04745", "Slave SH-2 Boot ROM"));
CT_UNKNOWN_FIRMWARE(mars_firmware, "emu/bios/32x", mars_files);

CT_M68K_SPEED_CHOICES(m68k_speed_choices);
CT_OPTION_CHOICES(sh2_interleave_choices,
    CT_CHOICE("fast", "Fast (33 cycles)", 33),
    CT_CHOICE("fine", "Fine (3 cycles)", 3),
    CT_CHOICE("accurate", "Max accuracy (1 cycle)", 1));
CT_OPTION_CHOICES(sh2_mode_choices,
    CT_CHOICE("interpreter", "Interpreter", 0),
    CT_CHOICE("cached_interpreter", "Cached interpreter", 1));
CT_OPTIONS(genesis_options,
    CT_CORE_OPTION_BOOL("fast_vdp", "Fast VDP (whole-line)", 0, CT_OPTION_CATEGORY("Graphics")),
    CT_CORE_OPTION_BOOL("interlace_smooth", "Smooth interlaced video", 0, CT_OPTION_NOT_RECORDED,
        CT_OPTION_CATEGORY("Graphics")),
    CT_CORE_OPTION_BOOL("vdp_trace", "VDP: trace", 0, CT_OPTION_VOLATILE,
        CT_OPTION_NOT_RECORDED, CT_OPTION_CATEGORY("Debug")),
    CT_M68K_SPEED_OPTION(m68k_speed_choices));
CT_OPTIONS(mars_options,
    CT_CORE_OPTION_CHOICE("sh2_interleave", "SH-2 Interleave", 33, sh2_interleave_choices,
        CT_OPTION_CATEGORY("CPU")),
    CT_CORE_OPTION_BOOL("fast_vdp", "Fast VDP (whole-line)", 1, CT_OPTION_CATEGORY("Graphics")),
    CT_CORE_OPTION_BOOL("interlace_smooth", "Smooth interlaced video", 0, CT_OPTION_NOT_RECORDED,
        CT_OPTION_CATEGORY("Graphics")),
    CT_CORE_OPTION_CHOICE("sh2_cached", "SH-2 CPU Mode", 1, sh2_mode_choices, CT_OPTION_CATEGORY("CPU")),
    CT_M68K_SPEED_OPTION(m68k_speed_choices));

MODES(
    CT_CORE_MODE("genesis.japan", "Sega Mega Drive (Japan)", jsm::systems::GENESIS_JAP, "genesis.console",
        CT_MODE_OPTIONS(genesis_options), CT_MODE_LAUNCH_RESOURCES(launch_resources),
        CT_MODE_AUTO_EXTENSIONS(genesis_auto_extensions)),
    CT_CORE_MODE("genesis.usa", "Sega Genesis (USA)", jsm::systems::GENESIS_USA, "genesis.console",
        CT_MODE_OPTIONS(genesis_options), CT_MODE_LAUNCH_RESOURCES(launch_resources)),
    CT_CORE_MODE("genesis.pal", "Sega Mega Drive (PAL)", jsm::systems::MEGADRIVE_PAL, "genesis.console",
        CT_MODE_OPTIONS(genesis_options), CT_MODE_LAUNCH_RESOURCES(launch_resources)),
    CT_CORE_MODE("genesis.32x_ntsc", "Sega 32X (NTSC)", jsm::systems::SEGA_32X, "genesis.32x_console",
        CT_MODE_OPTIONS(mars_options), CT_MODE_FIRMWARE(mars_firmware),
        CT_MODE_LAUNCH_RESOURCES(mars_launch_resources),
        CT_MODE_AUTO_EXTENSIONS(mars_auto_extensions)),
    CT_CORE_MODE("genesis.32x_pal", "Sega 32X (PAL)", jsm::systems::MEGADRIVE_PAL_32X,
        "genesis.32x_console", CT_MODE_OPTIONS(mars_options), CT_MODE_FIRMWARE(mars_firmware),
        CT_MODE_LAUNCH_RESOURCES(mars_launch_resources)));

FAMILY("genesis", "Sega Genesis / Mega Drive", "Sega");

}

#undef CATALOG_CORE

REGISTER_HARDWARE(genesis, family, six_button_controller, three_button_controller, device, mars_device);
