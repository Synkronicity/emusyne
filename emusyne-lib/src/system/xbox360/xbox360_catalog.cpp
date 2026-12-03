#include "helpers/catalog_hid_common.h"
#include "xbox360_bus.h"
#include "xbox360_catalog.h"
namespace {
// A controller plugs into one of the console's USB connectors. Drives and storage do not attach yet.
CT_ATTACHMENT_CONTRACT(usb_contract, "xbox360.usb_port", "Xbox 360 USB port");
CT_ENDPOINTS(controller_endpoints, CT_ENDPOINT("usb", "xbox360.usb_port", XBOX360::USB::DEVICE::bind_controller_endpoint));
CT_CONTROLS(controller_controls,
    CT_CONT_DPAD, CT_FACE_DIAMOND(Y, B, A, X),
    CT_START_ONLY, CT_CONT_SELECT("back", "Back"),
    CT_CONTROL("guide", "Guide", "controller.fire1"),
    CT_CONTROL("left_bumper", "Left bumper", "controller.shoulder_left"),
    CT_CONTROL("right_bumper", "Right bumper", "controller.shoulder_right"),
    CT_CONTROL("left_stick", "Left stick", "controller.stick_left_click"),
    CT_CONTROL("right_stick", "Right stick", "controller.stick_right_click"),
    {.id = {"left_stick_x"}, .label = "Left stick X", .kind = HCK_analog_axis, .semantic_id = {"controller.stick_x"}},
    {.id = {"left_stick_y"}, .label = "Left stick Y", .kind = HCK_analog_axis, .semantic_id = {"controller.stick_y"}},
    {.id = {"right_stick_x"}, .label = "Right stick X", .kind = HCK_analog_axis, .semantic_id = {"controller.right_stick_x"}},
    {.id = {"right_stick_y"}, .label = "Right stick Y", .kind = HCK_analog_axis, .semantic_id = {"controller.right_stick_y"}},
    {.id = {"left_trigger"}, .label = "Left trigger", .kind = HCK_analog_axis, .semantic_id = {"controller.shoulder_left2"}},
    {.id = {"right_trigger"}, .label = "Right trigger", .kind = HCK_analog_axis, .semantic_id = {"controller.shoulder_right2"}});
// The controller's face: triggers and bumpers on top, the left stick above the d-pad, BACK, the
// Guide button and START across the middle, the face buttons top right, the right stick below them.
CT_LAYOUT_DESCRIPTION(controller_layout, "Xbox 360 Controller", 13, 7.4f,
    CT_LAYOUT_SIZED("left_trigger", "LT", 0, 0, 2.6f, .7f),
    CT_LAYOUT_SIZED("right_trigger", "RT", 10.4f, 0, 2.6f, .7f),
    CT_LAYOUT_SIZED("left_bumper", "LB", 0, .8f, 2.6f, .6f),
    CT_LAYOUT_SIZED("right_bumper", "RB", 10.4f, .8f, 2.6f, .6f),
    CT_LAYOUT_SIZED("left_stick_x", "", .2f, 1.6f, 2.6f, 2.6f),
    CT_LAYOUT_SIZED("left_stick", "L3", .85f, 4.3f, 1.3f, .7f),
    CT_LAYOUT_SIZED("back", "BACK", 4.2f, 2.0f, 1.4f, .7f),
    CT_LAYOUT_SIZED("guide", "GUIDE", 5.8f, 1.4f, 1.4f, .9f),
    CT_LAYOUT_SIZED("start", "START", 7.4f, 2.0f, 1.4f, .7f),
    CT_LAYOUT("y", "Y", 11, 1.6f), CT_LAYOUT("x", "X", 10, 2.6f),
    CT_LAYOUT("b", "B", 12, 2.6f), CT_LAYOUT("a", "A", 11, 3.6f),
    CT_LAYOUT("up", "Up", 3.5f, 4.2f), CT_LAYOUT("left", "Left", 2.5f, 5.2f),
    CT_LAYOUT("right", "Right", 4.5f, 5.2f), CT_LAYOUT("down", "Down", 3.5f, 6.2f),
    CT_LAYOUT_SIZED("right_stick_x", "", 7.6f, 4.0f, 2.6f, 2.6f),
    CT_LAYOUT_SIZED("right_stick", "R3", 8.25f, 6.65f, 1.3f, .7f));
CT_INTERFACES(controller_interfaces,
    CT_HID_INTERFACE("controls", "Xbox 360 controller", HID_CONTROLLER,
        XBOX360::USB::DEVICE::bind_controller_hid, controller_controls, controller_layout));
CT_DEVICE_TYPE(xbox360_controller, "xbox360.controller", "Xbox 360 Controller (wired)",
    CT_FACTORY(XBOX360::USB::DEVICE::create_controller, XBOX360::USB::DEVICE::release_controller),
    CT_POWER(XBOX360::USB::DEVICE::power_on_controller, XBOX360::USB::DEVICE::power_off_controller),
    CT_ENDPOINT_LIST(controller_endpoints), CT_INTERFACE_LIST(controller_interfaces));
CT_PORTS(ports,
    CT_PORT("usb.front.1", "Front USB port 1", "xbox360.usb_port", XBOX360::USB::bind_controller_port),
    CT_PORT("usb.front.2", "Front USB port 2", "xbox360.usb_port", XBOX360::USB::bind_controller_port),
    CT_PORT("usb.rear", "Rear USB port", "xbox360.usb_port", XBOX360::USB::bind_controller_port));
CT_RESOURCES(resources, CT_FIRMWARE_RESOURCE("firmware", "Xbox 360 firmware"));
CT_INTERFACES(interfaces,
    CT_CONTROL_INTERFACE("chassis", "Console controls", HID_CHASSIS,
        CT_BIND(XBOX360::core, pios.chassis), catalog_hid::power_reset_controls),
    CT_INTERFACE("display", "Video output (GPU pending)", HID_DISPLAY, CT_BIND(XBOX360::core, pios.display)));
DEVICE_WITH_PORTS("xbox360.console", "Xbox 360");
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
REGISTER_HARDWARE(xbox360, family, device, usb_contract, xbox360_controller);
