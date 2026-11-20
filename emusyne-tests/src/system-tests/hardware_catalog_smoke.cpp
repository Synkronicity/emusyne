#include <cstdio>
#include <cstdlib>

#include "helpers/hardware_catalog.h"

struct test_controller {
    u8 data{};
};

struct test_controller_operations {
    u8 (*read)(void *object);
    void (*write)(void *object, u8 data);
};

static void require(bool condition, const char *message)
{
    if (condition) return;
    std::fprintf(stderr, "Hardware catalog smoke failed: %s\n", message);
    std::exit(1);
}

static u8 read_controller(void *object)
{
    return static_cast<test_controller *>(object)->data;
}

static void write_controller(void *object, u8 data)
{
    static_cast<test_controller *>(object)->data = data;
}

static attachment_endpoint_binding bind_direct(void *device)
{
    return {.object = device};
}

static void *bind_interface(void *device)
{
    return device;
}

static attachment_endpoint_binding bind_controller(void *device)
{
    static const test_controller_operations operations{
        .read = read_controller,
        .write = write_controller,
    };
    return {
        .object = device,
        .operations = &operations,
    };
}

static bool attach_test_port(void *, const attachment_endpoint_binding &)
{
    return true;
}

static void detach_test_port(void *, const attachment_endpoint_binding &)
{
}

static attachment_port_binding bind_test_port(void *device, catalog_id)
{
    static const attachment_port_operations operations{
        .attach = attach_test_port,
        .detach = detach_test_port,
    };
    return {
        .object = device,
        .operations = &operations,
    };
}

static bool six_button_only(const device_port_description &,
                            const device_type_description &device,
                            const device_endpoint_description &)
{
    return device.id == catalog_id{"sega.controller.6button"};
}

static bool contains_device(std::span<const attachment_compatibility> compatible,
                            const device_type_description &device)
{
    for (const attachment_compatibility &candidate : compatible)
        if (candidate.device == &device) return true;
    return false;
}

int main()
{
    const attachment_contract_description nes_controller_contract{
        .id = {"nes.controller"},
        .label = "NES controller",
    };
    const attachment_contract_description sega_controller_contract{
        .id = {"sega.de9_controller"},
        .label = "Sega DE-9 controller",
    };
    const attachment_contract_description ps2_keyboard_contract{
        .id = {"pc.ps2_keyboard"},
        .label = "PS/2 keyboard",
    };

    const device_interface_description keyboard_interfaces[]{
        {
            .id = {"keyboard.main"},
            .label = "Keyboard",
            .kind = HID_KEYBOARD,
            .bind = bind_interface,
        },
    };
    const device_interface_description controller_interfaces[]{
        {
            .id = {"controller.main"},
            .label = "Controller",
            .kind = HID_CONTROLLER,
            .bind = bind_interface,
        },
    };
    const device_endpoint_description pc_keyboard_endpoints[]{
        {
            .id = {"connection"},
            .contract_id = {"pc.ps2_keyboard"},
            .bind = bind_direct,
        },
    };
    const device_type_description pc_keyboard{
        .id = {"pc.keyboard"},
        .label = "IBM PC keyboard",
        .endpoints = pc_keyboard_endpoints,
        .interfaces = keyboard_interfaces,
    };

    const device_endpoint_description nes_gamepad_endpoints[]{
        {
            .id = {"connection"},
            .contract_id = {"nes.controller"},
            .bind = bind_controller,
        },
    };
    const device_type_description nes_gamepad{
        .id = {"nes.gamepad"},
        .label = "NES gamepad",
        .endpoints = nes_gamepad_endpoints,
        .interfaces = controller_interfaces,
    };

    const catalog_id sega_capabilities[]{
        {"sega.directional"},
    };
    const catalog_id sega_six_button_capabilities[]{
        {"sega.directional"},
        {"sega.six_button"},
    };
    const device_endpoint_description genesis_3button_endpoints[]{
        {
            .id = {"connection"},
            .contract_id = {"sega.de9_controller"},
            .capabilities = sega_capabilities,
            .bind = bind_controller,
        },
    };
    const device_type_description genesis_3button{
        .id = {"sega.controller.3button"},
        .label = "Genesis 3-button controller",
        .endpoints = genesis_3button_endpoints,
        .interfaces = controller_interfaces,
    };
    const device_endpoint_description genesis_6button_endpoints[]{
        {
            .id = {"connection"},
            .contract_id = {"sega.de9_controller"},
            .capabilities = sega_six_button_capabilities,
            .bind = bind_controller,
        },
    };
    const device_type_description genesis_6button{
        .id = {"sega.controller.6button"},
        .label = "Genesis 6-button controller",
        .endpoints = genesis_6button_endpoints,
        .interfaces = controller_interfaces,
    };
    const device_endpoint_description sms_gamepad_endpoints[]{
        {
            .id = {"connection"},
            .contract_id = {"sega.de9_controller"},
            .capabilities = sega_capabilities,
            .bind = bind_controller,
        },
    };
    const device_type_description sms_gamepad{
        .id = {"sms.gamepad"},
        .label = "Master System gamepad",
        .endpoints = sms_gamepad_endpoints,
        .interfaces = controller_interfaces,
    };

    const device_port_description adapter_ports[]{
        {
            .id = {"controller"},
            .label = "Sega controller port",
            .contract_id = {"sega.de9_controller"},
            .required_capabilities = sega_capabilities,
            .bind = bind_test_port,
        },
    };
    const device_endpoint_description adapter_endpoints[]{
        {
            .id = {"console"},
            .contract_id = {"nes.controller"},
            .bind = bind_direct,
        },
    };
    const device_type_description controller_adapter{
        .id = {"test.nes_sega_adapter"},
        .label = "NES to Sega controller adapter",
        .endpoints = adapter_endpoints,
        .ports = adapter_ports,
    };

    const device_port_description nes_ports[]{
        {
            .id = {"controller.1"},
            .label = "Controller port 1",
            .contract_id = {"nes.controller"},
            .bind = bind_test_port,
        },
        {
            .id = {"controller.2"},
            .label = "Controller port 2",
            .contract_id = {"nes.controller"},
            .bind = bind_test_port,
        },
    };
    const device_interface_description nes_interfaces[]{
        {
            .id = {"display.main"},
            .label = "Display",
            .kind = HID_DISPLAY,
            .bind = bind_interface,
        },
        {
            .id = {"audio.main"},
            .label = "Audio",
            .kind = HID_AUDIO_CHANNEL,
            .bind = bind_interface,
        },
    };
    const device_type_description nes_root{
        .id = {"nes.console"},
        .label = "Nintendo Entertainment System",
        .ports = nes_ports,
        .interfaces = nes_interfaces,
    };

    const device_port_description genesis_ports[]{
        {
            .id = {"controller.1"},
            .label = "Controller port 1",
            .contract_id = {"sega.de9_controller"},
            .required_capabilities = sega_capabilities,
            .bind = bind_test_port,
        },
        {
            .id = {"controller.six_button"},
            .label = "Six-button controller",
            .contract_id = {"sega.de9_controller"},
            .compatibility_validator = six_button_only,
            .bind = bind_test_port,
        },
    };
    const device_type_description genesis_root{
        .id = {"sega.genesis"},
        .label = "Sega Genesis",
        .ports = genesis_ports,
    };

    const core_mode_description nes_modes[]{
        {
            .id = {"nes.ntsc"},
            .label = "NES (NTSC)",
            .system = jsm::systems::NES,
            .root_device_type_id = {"nes.console"},
        },
        {
            .id = {"nes.pal"},
            .label = "NES (PAL)",
            .system = jsm::systems::NES_PAL,
            .root_device_type_id = {"nes.console"},
        },
    };
    const core_family_description nes_family{
        .id = {"nes"},
        .label = "Nintendo Entertainment System",
        .modes = nes_modes,
    };

    hardware_catalog catalog;
    catalog_error error;
    require(catalog.register_attachment_contract(nes_controller_contract, error), "register NES contract");
    require(catalog.register_attachment_contract(sega_controller_contract, error), "register Sega contract");
    require(catalog.register_attachment_contract(ps2_keyboard_contract, error), "register PS/2 contract");
    require(catalog.register_device_type(pc_keyboard, error), "register PC keyboard");
    require(catalog.register_device_type(nes_gamepad, error), "register NES gamepad");
    require(catalog.register_device_type(genesis_3button, error), "register Genesis 3-button controller");
    require(catalog.register_device_type(genesis_6button, error), "register Genesis 6-button controller");
    require(catalog.register_device_type(sms_gamepad, error), "register SMS gamepad");
    require(catalog.register_device_type(controller_adapter, error), "register controller adapter");
    require(catalog.register_device_type(nes_root, error), "register NES root");
    require(catalog.register_device_type(genesis_root, error), "register Genesis root");
    require(catalog.register_core_family(nes_family, error), "register NES family");
    require(catalog.validate(error), error.message.c_str());

    require(catalog.find_core_family({"nes"}) == &nes_family, "find NES family");
    require(catalog.find_core_mode({"nes.ntsc"}) == &nes_modes[0], "find NTSC mode");
    require(catalog.find_device_type({"pc.keyboard"}) == &pc_keyboard, "find PC keyboard");
    require(catalog.find_attachment_contract({"nes.controller"}) == &nes_controller_contract,
            "find NES controller contract");
    require(catalog.core_families().size() == 1, "family count");
    require(catalog.device_types().size() == 8, "device count");
    require(catalog.attachment_contracts().size() == 3, "contract count");

    require(nes_gamepad.interfaces[0].kind == genesis_3button.interfaces[0].kind,
            "test controllers share a frontend HID kind");
    require(catalog.find_compatible_endpoint(nes_ports[0], nes_gamepad) == &nes_gamepad_endpoints[0],
            "NES gamepad matches NES port");
    require(!catalog.find_compatible_endpoint(nes_ports[0], genesis_3button),
            "Genesis controller does not match NES port");

    std::vector<attachment_compatibility> sega_compatible
            = catalog.find_compatible_endpoints(genesis_ports[0]);
    require(contains_device(sega_compatible, genesis_3button), "Genesis 3-button compatibility");
    require(contains_device(sega_compatible, genesis_6button), "Genesis 6-button compatibility");
    require(contains_device(sega_compatible, sms_gamepad), "SMS gamepad compatibility");
    require(!contains_device(sega_compatible, nes_gamepad), "NES gamepad incompatibility");

    require(catalog.find_compatible_endpoint(nes_ports[0], controller_adapter)
                    == &adapter_endpoints[0],
            "adapter consumes NES controller contract");
    require(catalog.find_compatible_endpoint(adapter_ports[0], genesis_3button)
                    == &genesis_3button_endpoints[0],
            "adapter exposes Sega controller port");
    require(!catalog.find_compatible_endpoint(genesis_ports[1], genesis_3button),
            "port validator rejects 3-button controller");
    require(catalog.find_compatible_endpoint(genesis_ports[1], genesis_6button)
                    == &genesis_6button_endpoints[0],
            "port validator accepts 6-button controller");

    test_controller controller{.data = 0x3f};
    attachment_endpoint_binding binding;
    require(catalog.bind_attachment_endpoint(genesis_ports[0], genesis_3button,
                                             genesis_3button_endpoints[0], &controller,
                                             binding, error),
            "bind Genesis controller");
    require(binding.object == &controller, "binding returns direct protocol object");
    require(binding.description == &genesis_3button_endpoints[0], "binding retains endpoint identity");
    const auto *operations = static_cast<const test_controller_operations *>(binding.operations);
    require(operations, "binding returns protocol operations");
    operations->write(binding.object, 0x15);
    require(operations->read(binding.object) == 0x15, "bound protocol operations");

    require(!catalog.bind_attachment_endpoint(nes_ports[0], genesis_3button,
                                              genesis_3button_endpoints[0], &controller,
                                              binding, error),
            "reject incompatible binding");
    require(error.kind == CEK_incompatible, "incompatible binding error");
    require(!catalog.bind_attachment_endpoint(genesis_ports[0], genesis_3button,
                                              genesis_3button_endpoints[0], nullptr,
                                              binding, error),
            "reject null device binding");
    require(error.kind == CEK_bind_failed, "binding failure error");

    require(!catalog.register_device_type(pc_keyboard, error), "reject duplicate device");
    require(error.kind == CEK_duplicate_id, "duplicate error kind");

    const device_port_description invalid_ports[]{
        {
            .id = {"missing"},
            .label = "Missing",
            .contract_id = {"missing.contract"},
            .bind = bind_test_port,
        },
    };
    const device_type_description invalid_device{
        .id = {"test.invalid_device"},
        .label = "Invalid device",
        .ports = invalid_ports,
    };
    hardware_catalog invalid_catalog;
    require(invalid_catalog.register_device_type(invalid_device, error), "register invalid test device");
    require(!invalid_catalog.validate(error), "reject missing contract");
    require(error.kind == CEK_missing_reference, "missing-reference error kind");

    const device_type_description bad_id_device{
        .id = {"Bad ID"},
        .label = "Bad ID",
    };
    require(!invalid_catalog.register_device_type(bad_id_device, error), "reject invalid ID");
    require(error.kind == CEK_invalid_id, "invalid-ID error kind");

    std::printf("Hardware catalog smoke: families=%zu modes=%zu devices=%zu contracts=%zu"
                " sega_compatible=%zu\n",
                catalog.core_families().size(), nes_family.modes.size(),
                catalog.device_types().size(), catalog.attachment_contracts().size(),
                sega_compatible.size());
    return 0;
}
