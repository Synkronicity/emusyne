#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/gb/gb_bus.h"

#include "system/gb/gb_catalog.h"

#define CATALOG_CORE GB::core

namespace
{

CONTROLS(
    CT_CONT_DPAD,
    CT_TWOBUTTONS(A, B),
    CT_STARTSEL);

LAYOUT("Game Boy controls", 9.95f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_SIZED("select", "SEL", 4, 1.15f, 1.35f, .7f),
    CT_LAYOUT_SIZED("start", "STA", 5.5f, 1.15f, 1.35f, .7f),
    CT_LAYOUT_SIZED("b", "B", 7.5f, 1, 1.15f, 1.15f),
    CT_LAYOUT_SIZED("a", "A", 8.8f, 1, 1.15f, 1.15f),
    CT_LAYOUT_DOWN(2));

CT_EXTENSIONS(dmg_extensions, ".gb");
CT_EXTENSIONS(gbc_extensions, ".gbc");

CT_RESOURCES(dmg_resources, CT_MEDIA_RESOURCE("cartridge", "Game Boy cartridge", dmg_extensions));
CT_RESOURCES(gbc_resources, CT_MEDIA_RESOURCE("cartridge", "Game Boy Color cartridge", gbc_extensions));

CT_INTERFACES(dmg_interfaces,
    CATALOG_PIO_CONTROLS(pios.controller, "Game Boy controls", controls, layout),
    CATALOG_PIO_POWER_CHASSIS("Game Boy chassis"),
    CATALOG_PIO_CARTRIDGE,
    CATALOG_PIO_LCD,
    CATALOG_PIO_AUDIO);

CT_INTERFACES(gbc_interfaces,
    CATALOG_PIO_CONTROLS(pios.controller, "Game Boy Color controls", controls, layout),
    CATALOG_PIO_POWER_CHASSIS("Game Boy Color chassis"),
    CATALOG_PIO_CARTRIDGE,
    CATALOG_PIO_DISPLAY("Color LCD"),
    CATALOG_PIO_AUDIO);

CT_DEVICE(dmg_device, "game_boy.dmg", "Game Boy", {}, dmg_interfaces, dmg_resources);
CT_DEVICE(gbc_device, "game_boy.color", "Game Boy Color", {}, gbc_interfaces, gbc_resources);

CT_LAUNCH_RESOURCES(dmg_launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "game_boy.dmg", "cartridge"));
CT_LAUNCH_RESOURCES(gbc_launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "game_boy.color", "cartridge"));

CT_SINGLE_FIRMWARE(dmg_firmware, "gameboy", "gb_bios.bin",
    "cf053eccb4ccafff9e67339d4e78e98dce7d1ed59be819d2a1ba2232c6fce1c7", "Boot ROM");
CT_SINGLE_FIRMWARE(gbc_firmware, "gameboy", "gbc_bios.bin",
    "b4f2e416a35eef52cba161b159c7c8523a92594facb924b3ede0d722867c50c7", "Boot ROM");

CT_OPTIONS(options,
    CT_CORE_OPTION_BOOL("fast_boot", "Fast Boot", 1, CT_OPTION_CATEGORY("Boot"),
        CT_OPTION_HELP("Skip the BIOS animation and jump directly to the game on reset.")));

MODES(
    CT_CORE_MODE("game_boy.dmg", "Game Boy", jsm::systems::DMG, "game_boy.dmg",
        CT_MODE_OPTIONS(options), CT_MODE_FIRMWARE(dmg_firmware), CT_MODE_LAUNCH_RESOURCES(dmg_launch_resources),
        CT_MODE_AUTO_EXTENSIONS(dmg_extensions)),
    CT_CORE_MODE("game_boy.color", "Game Boy Color", jsm::systems::GBC, "game_boy.color",
        CT_MODE_OPTIONS(options), CT_MODE_FIRMWARE(gbc_firmware), CT_MODE_LAUNCH_RESOURCES(gbc_launch_resources),
        CT_MODE_AUTO_EXTENSIONS(gbc_extensions)));

FAMILY("game_boy", "Game Boy", "Nintendo");

}

#undef CATALOG_CORE

REGISTER_HARDWARE(gb, family, dmg_device, gbc_device);
