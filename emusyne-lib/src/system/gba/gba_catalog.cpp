#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/gba/gba_bus.h"

#include "system/gba/gba_catalog.h"

#define CATALOG_CORE GBA::core

namespace
{

CONTROLS(
    CT_CONT_DPAD,
    CT_TWOBUTTONS(B, A),
    CT_SHOULDERS,
    CT_STARTSEL);

LAYOUT("Game Boy Advance controls", 10, 4,
    CT_LAYOUT_SIZED("l", "L", 0, 0, 1.5f, .7f),
    CT_LAYOUT_SIZED("r", "R", 8.5f, 0, 1.5f, .7f),
    CT_LAYOUT_UP(1),
    CT_LAYOUT_LEFT(2),
    CT_LAYOUT_RIGHT(2),
    CT_LAYOUT_SIZED("select", "SEL", 4, 2.15f, 1.35f, .7f),
    CT_LAYOUT_SIZED("start", "STA", 5.5f, 2.15f, 1.35f, .7f),
    CT_LAYOUT_SIZED("b", "B", 7.5f, 2, 1.15f, 1.15f),
    CT_LAYOUT_SIZED("a", "A", 8.8f, 2, 1.15f, 1.15f),
    CT_LAYOUT_DOWN(3));

CT_EXTENSIONS(cartridge_extensions, ".gba");

CT_RESOURCES(resources, CT_MEDIA_RESOURCE("cartridge", "Game Boy Advance cartridge", cartridge_extensions));

CT_INTERFACES(interfaces,
    CATALOG_PIO_CONTROLS(pios.controller, "Game Boy Advance controls", controls, layout),
    CATALOG_PIO_POWER_CHASSIS("Game Boy Advance chassis"),
    CATALOG_PIO_CARTRIDGE,
    CATALOG_PIO_LCD,
    CATALOG_PIO_RTC("cartridge_rtc", "Cartridge RTC"),
    CATALOG_PIO_AUDIO);

DEVICE("game_boy_advance.console", "Game Boy Advance");

CT_LAUNCH_RESOURCES(launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "game_boy_advance.console", "cartridge"));

SINGLE_FIRMWARE("gba", "gba_bios.bin",
    "fd2547724b505f487e6dcb29ec2ecff3af35a841a77ab2e85fd87350abd36570", "BIOS");

CT_OPTION_CHOICES(cpu_mode_choices,
    CT_CHOICE("interpreter", "Interpreter", 0),
    CT_CHOICE("cached_interpreter", "Cached interpreter (experimental, may be worse)", 1));
CT_OPTIONS(options,
    CT_CORE_OPTION_CHOICE("cached_interp", "CPU Mode", 0, cpu_mode_choices, CT_OPTION_CATEGORY("CPU")));

MODES(
    CT_CORE_MODE("game_boy_advance.retail", "Game Boy Advance", jsm::systems::GBA,
        "game_boy_advance.console", CT_MODE_OPTIONS(options), CT_MODE_FIRMWARE(firmware),
        CT_MODE_LAUNCH_RESOURCES(launch_resources), CT_MODE_AUTO_EXTENSIONS(cartridge_extensions)));

FAMILY("game_boy_advance", "Game Boy Advance", "Nintendo");

}

#undef CATALOG_CORE

REGISTER_HARDWARE(gba, family, device);
