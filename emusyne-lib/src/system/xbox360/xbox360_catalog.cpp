#include "helpers/catalog_hid_common.h"
#include "xbox360_bus.h"
#include "xbox360_catalog.h"
namespace {
// Nothing attaches yet: no controller ports, drives or storage until the southbridge is here.
CT_RESOURCES(resources, CT_FIRMWARE_RESOURCE("firmware", "Xbox 360 firmware"));
CT_INTERFACES(interfaces,
    CT_CONTROL_INTERFACE("chassis", "Console controls", HID_CHASSIS,
        CT_BIND(XBOX360::core, pios.chassis), catalog_hid::power_reset_controls),
    CT_INTERFACE("display", "Video output (GPU pending)", HID_DISPLAY, CT_BIND(XBOX360::core, pios.display)));
DEVICE("xbox360.console", "Xbox 360");
CT_FIRMWARE_FILES(firmware_files,
    // The console's flash, with or without its spare bytes; each console's own, and written to.
    CT_WRITABLE_FIRMWARE_FILE("nand.bin", "Console NAND flash image"),
    // Twelve 64-bit lines, big-endian: one console's fuses, so no hash.
    CT_UNVERIFIED_FIRMWARE_FILE("fuses.bin", "CPU fuses"),
    // The boot ROM's key: the same in every retail console.
    CT_FIRMWARE_FILE("key_1bl.bin", "d59238767d1bde5b98c35c6bb48a4f5a48fc7e0d2d187a0715b897aa86af8bc1",
        "Boot ROM (1BL) key"),
    // The boot ROM's RSA public key (XECRYPT_RSAPUB_2048), which CD reads from the ROM to check
    // CF. tools/x360_inputs.py finds it from the signatures of J-Runner's CFs.
    CT_OPTIONAL_FIRMWARE_FILE("pubkey_1bl.bin", "10d62017128adfa2dafc8b796dc5fded520480da53a55c11347af0e8dab9799a",
        "Boot ROM (1BL) public key"),
    // The boot ROM itself, if one is at hand: read in place of the stand-in's few known bytes.
    CT_OPTIONAL_FIRMWARE_FILE("1bl.bin", "", "Boot ROM (1BL) image"));
CT_FIRMWARE(firmware, "xbox360", firmware_files);
MODES(CT_CORE_MODE("xbox360.lle", "Xbox 360", jsm::systems::XBOX360, "xbox360.console",
    CT_MODE_IN_DEVELOPMENT, CT_MODE_FIRMWARE(firmware)));
FAMILY("xbox360", "Microsoft Xbox 360", "Microsoft");
}
REGISTER_HARDWARE(xbox360, family, device);
