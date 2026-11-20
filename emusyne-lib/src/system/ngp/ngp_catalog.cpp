#include "system/ngp/ngp_catalog.h"

#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/ngp/ngp_bus.h"

#define CATALOG_CORE NGP::core

namespace
{


CONTROLS(
    CT_CONT_DPAD,
    CT_TWOBUTTONS(A, B),
    CT_CONT_START("start", "Start"));

LAYOUT("Neo Geo Pocket", 8.7f, 3,
    CT_LAYOUT_UP(0),
    CT_LAYOUT_LEFT(1),
    CT_LAYOUT_RIGHT(1),
    CT_LAYOUT_SIZED("start", "STA", 4, 1.15f, 1.8f, .7f),
    CT_LAYOUT("a", "A", 6.5f, 1),
    CT_LAYOUT("b", "B", 7.7f, 1),
    CT_LAYOUT_DOWN(2));

CT_EXTENSIONS(cartridge_extensions, ".ngp", ".ngc");

CT_RESOURCES(resources,
    CT_MEDIA_RESOURCE("cartridge", "Neo Geo Pocket cartridge", cartridge_extensions),
    CT_BUFFERED_RESOURCE("work_ram", "Battery-backed work RAM"));

CT_INTERFACES(interfaces,
    CATALOG_PIO_CONTROLS(pios.controller, "Console controls", controls, layout),
    CATALOG_PIO_POWER_CHASSIS("Power switch"),
    CATALOG_PIO_CARTRIDGE,
    CATALOG_PIO_LCD,
    CATALOG_PIO_NVRAM(pios.work_ram, "work_ram", "Battery-backed work RAM", "work_ram"),
    CATALOG_PIO_RTC("rtc", "Real-time clock"),
    CATALOG_PIO_AUDIO);

DEVICE("ngp.console", "Neo Geo Pocket");

CT_LAUNCH_RESOURCES(launch_resources, CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "ngp.console", "cartridge"));

CT_SINGLE_FIRMWARE(ngp_firmware, "ngp", "bios.ngp",
    "8fb845a2f71514cec20728e2f0fecfade69444f8d50898b92c2259f1ba63e10d", "BIOS");
CT_SINGLE_FIRMWARE(ngpc_firmware, "ngp", "bios.ngc",
    "8fb845a2f71514cec20728e2f0fecfade69444f8d50898b92c2259f1ba63e10d", "BIOS");

CT_EXTENSIONS(ngp_extensions, ".ngp");
CT_EXTENSIONS(ngpc_extensions, ".ngc");

MODES(
    CT_CORE_MODE("ngp.monochrome", "Neo Geo Pocket", jsm::systems::NEOGEO_POCKET, "ngp.console",
        CT_MODE_FIRMWARE(ngp_firmware), CT_MODE_LAUNCH_RESOURCES(launch_resources),
        CT_MODE_AUTO_EXTENSIONS(ngp_extensions)),
    CT_CORE_MODE("ngp.color", "Neo Geo Pocket Color", jsm::systems::NEOGEO_POCKET_COLOR, "ngp.console",
        CT_MODE_FIRMWARE(ngpc_firmware), CT_MODE_LAUNCH_RESOURCES(launch_resources),
        CT_MODE_AUTO_EXTENSIONS(ngpc_extensions)));

FAMILY("ngp", "Neo Geo Pocket", "SNK");

}

#undef CATALOG_CORE

REGISTER_HARDWARE(ngp, family, device);
