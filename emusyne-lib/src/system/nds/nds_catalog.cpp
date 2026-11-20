#include "helpers/catalog_hid_common.h"
#include "helpers/physical_io.h"
#include "system/nds/nds_bus.h"

#include "system/nds/nds_catalog.h"
namespace
{

CONTROLS(
    CT_CONT_DPAD,
    CT_FACE_DIAMOND(X, A, B, Y),
    CT_SHOULDERS,
    CT_STARTSEL);

LAYOUT("Nintendo DS controls", 11, 4,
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

CT_CONTROLS(chassis_controls, CT_CHASSIS_POWER);

CT_EXTENSIONS(cartridge_extensions, ".nds");

CT_RESOURCES(resources, CT_MEDIA_RESOURCE("cartridge", "Nintendo DS cartridge", cartridge_extensions));

CT_INTERFACES(interfaces,
    CT_HID_INTERFACE("controls", "Nintendo DS controls", HID_CONTROLLER,
        CT_BIND(NDS::core, pios.controller), controls, layout),
    CT_CONTROL_INTERFACE("chassis", "Nintendo DS chassis", HID_CHASSIS,
        CT_BIND(NDS::core, pios.chassis), chassis_controls),
    CT_RESOURCE_INTERFACE("cartridge_slot", "DS cartridge slot", HID_CART_PORT,
        CT_BIND(NDS::core, pios.cartridge), "cartridge"),
    CT_INTERFACE("display.top", "Top LCD", HID_DISPLAY, CT_BIND(NDS::core, pios.top_display)),
    CT_INTERFACE("display.bottom", "Bottom LCD", HID_DISPLAY, CT_BIND(NDS::core, pios.bottom_display)),
    CT_INTERFACE("touchscreen", "Bottom touchscreen", HID_TOUCHSCREEN, CT_BIND(NDS::core, pios.touchscreen)),
    CT_INTERFACE("rtc", "RTC", HID_RTC, CT_BIND(NDS::core, pios.rtc)),
    CT_INTERFACE("audio", "Audio", HID_AUDIO_CHANNEL, CT_BIND(NDS::core, pios.audio)));

DEVICE("nintendo_ds.console", "Nintendo DS");

CT_LAUNCH_RESOURCES(launch_resources,
    CT_LAUNCH_RESOURCE("cartridge", "Cartridge", "nintendo_ds.console", "cartridge"));

CT_FIRMWARE_FILES(firmware_files,
    CT_FIRMWARE_FILE("bios7.bin", "ba65f690eb04ec92db67c0e299e21ad71de087d6d5de8a9cb17a62eaab563c17", "ARM7 BIOS"),
    CT_FIRMWARE_FILE("bios9.bin", "1693983a7707ae394786fa526c0552457888a51d4e410d715ef07acd5a540555", "ARM9 BIOS"),
    CT_WRITABLE_FIRMWARE_FILE("firmware.bin", "Firmware"));
CT_FIRMWARE(firmware, "nds", firmware_files);

CT_OPTION_CHOICES(cpu_mode_choices,
    CT_CHOICE("interpreter", "Interpreter", 0),
    CT_CHOICE("cached_interpreter", "Cached interpreter", 1));
CT_OPTIONS(options,
    CT_CORE_OPTION_CHOICE("arm7_mode", "ARM7 CPU Mode", 1, cpu_mode_choices, CT_OPTION_CATEGORY("CPU")),
    CT_CORE_OPTION_CHOICE("arm9_mode", "ARM9 CPU Mode", 1, cpu_mode_choices, CT_OPTION_CATEGORY("CPU")),
    CT_CORE_OPTION_BOOL("sm64ds_analog", "SM64DS Analog Stick", 1, CT_OPTION_CATEGORY("Compatibility")),
    CT_CORE_OPTION_BOOL("nds_fixed_rtc", "Fixed RTC (deterministic)", 0, CT_OPTION_CATEGORY("Timing")),
    CT_CORE_OPTION_BOOL("fast_boot", "Fast Boot", 1, CT_OPTION_CATEGORY("Boot"),
        CT_OPTION_HELP("Skip the BIOS animation and jump directly to the game on reset.")));

MODES(
    CT_CORE_MODE("nintendo_ds.retail", "Nintendo DS", jsm::systems::NDS, "nintendo_ds.console",
        CT_MODE_OPTIONS(options), CT_MODE_FIRMWARE(firmware), CT_MODE_LAUNCH_RESOURCES(launch_resources),
        CT_MODE_AUTO_EXTENSIONS(cartridge_extensions)));

FAMILY("nintendo_ds", "Nintendo DS", "Nintendo");

}

REGISTER_HARDWARE(nds, family, device);
