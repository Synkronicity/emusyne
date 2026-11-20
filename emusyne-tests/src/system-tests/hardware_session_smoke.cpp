#include <cstdio>
#include <cstdlib>
#include <vector>

#include "helpers/hardware_session.h"

struct test_port {
    void *attached{};
    u32 attach_calls{};
    u32 detach_calls{};
    bool reject{};
};

struct test_root {
    test_port controller_1{};
    test_port controller_2{};
    test_port media{};
    physical_io_device display{};
};

struct test_device {
    int *destructions{};
    u32 value{};
    physical_io_device pio{};
};

static void require(bool condition, const char *message)
{
    if (condition) return;
    std::fprintf(stderr, "Hardware session smoke failed: %s\n", message);
    std::exit(1);
}

static attachment_endpoint_binding bind_direct(void *device)
{
    return {.object = device};
}

static void *bind_root_display(void *device)
{
    return &static_cast<test_root *>(device)->display;
}

static void *bind_device_interface(void *device)
{
    return &static_cast<test_device *>(device)->pio;
}

static bool attach_port(void *object, const attachment_endpoint_binding &endpoint)
{
    auto *port = static_cast<test_port *>(object);
    port->attach_calls++;
    if (port->reject) return false;
    port->attached = endpoint.object;
    return true;
}

static void detach_port(void *object, const attachment_endpoint_binding &endpoint)
{
    auto *port = static_cast<test_port *>(object);
    port->detach_calls++;
    if (port->attached == endpoint.object) port->attached = nullptr;
}

static attachment_port_binding bind_root_port(void *device, catalog_id port_id)
{
    static const attachment_port_operations operations{
        .attach = attach_port,
        .detach = detach_port,
    };
    auto *root = static_cast<test_root *>(device);
    test_port *port = nullptr;
    if (port_id == catalog_id{"controller.1"}) port = &root->controller_1;
    if (port_id == catalog_id{"controller.2"}) port = &root->controller_2;
    if (port_id == catalog_id{"media"}) port = &root->media;
    return {
        .object = port,
        .operations = &operations,
    };
}

static void destroy_test_device(void *device)
{
    auto *test = static_cast<test_device *>(device);
    (*test->destructions)++;
    delete test;
}

static test_device *new_test_device(int &destructions, u32 value, IO_CLASSES kind = HID_NONE)
{
    auto *device = new test_device{
        .destructions = &destructions,
        .value = value,
    };
    if (kind != HID_NONE) device->pio.init(kind, false, false, true, true);
    return device;
}

int main()
{
    const attachment_contract_description controller_contract{
        .id = {"test.controller"},
        .label = "Test controller",
    };
    const attachment_contract_description media_contract{
        .id = {"test.media"},
        .label = "Test media",
    };

    const device_interface_description root_interfaces[]{
        {
            .id = {"display.main"},
            .label = "Display",
            .kind = HID_DISPLAY,
            .bind = bind_root_display,
        },
    };
    const device_port_description root_ports[]{
        {
            .id = {"controller.1"},
            .label = "Controller port 1",
            .contract_id = {"test.controller"},
            .bind = bind_root_port,
        },
        {
            .id = {"controller.2"},
            .label = "Controller port 2",
            .contract_id = {"test.controller"},
            .bind = bind_root_port,
        },
        {
            .id = {"media"},
            .label = "Media bay",
            .contract_id = {"test.media"},
            .bind = bind_root_port,
        },
    };
    const device_type_description root_type{
        .id = {"test.root"},
        .label = "Test root",
        .ports = root_ports,
        .interfaces = root_interfaces,
    };

    const device_interface_description installed_interfaces[]{
        {
            .id = {"audio.main"},
            .label = "Audio",
            .kind = HID_AUDIO_CHANNEL,
            .bind = bind_device_interface,
        },
    };
    const device_type_description installed_type{
        .id = {"test.installed"},
        .label = "Installed device",
        .interfaces = installed_interfaces,
    };

    const device_endpoint_description controller_endpoints[]{
        {
            .id = {"connection"},
            .contract_id = {"test.controller"},
            .bind = bind_direct,
        },
    };
    const device_interface_description controller_interfaces[]{
        {
            .id = {"controller.main"},
            .label = "Controller",
            .kind = HID_CONTROLLER,
            .bind = bind_device_interface,
        },
    };
    const device_type_description controller_type{
        .id = {"test.gamepad"},
        .label = "Test gamepad",
        .endpoints = controller_endpoints,
        .interfaces = controller_interfaces,
    };

    const device_endpoint_description media_endpoints[]{
        {
            .id = {"connection"},
            .contract_id = {"test.media"},
            .bind = bind_direct,
        },
    };
    const device_type_description media_type{
        .id = {"test.medium"},
        .label = "Test medium",
        .endpoints = media_endpoints,
    };

    hardware_catalog catalog;
    catalog_error catalog_error;
    require(catalog.register_attachment_contract(controller_contract, catalog_error),
            "register controller contract");
    require(catalog.register_attachment_contract(media_contract, catalog_error),
            "register media contract");
    require(catalog.register_device_type(root_type, catalog_error), "register root type");
    require(catalog.register_device_type(installed_type, catalog_error), "register installed type");
    require(catalog.register_device_type(controller_type, catalog_error), "register controller type");
    require(catalog.register_device_type(media_type, catalog_error), "register media type");
    require(catalog.validate(catalog_error), catalog_error.message.c_str());

    int destructions = 0;
    test_root root_object;
    root_object.display.init(HID_DISPLAY, true, true, false, true);
    {
        emulation_session session(catalog);
        session_error error;

        device_instance *root = session.add_root(root_type, &root_object, nullptr, error);
        require(root && root->id == 1 && root->root, "add root device");
        require(root->path == "/devices/1", "root path");
        require(root->interfaces.size() == 1, "root static interface");
        require(root->interfaces[0].object == &root_object.display, "interface binder");

        device_instance *installed = session.add_owned_device(
                root->id, installed_type, DO_installed,
                new_test_device(destructions, 10, HID_AUDIO_CHANNEL), destroy_test_device, error);
        require(installed && installed->id == 2 && installed->owner_id == root->id,
                "add installed device");
        require(session.contain(root->id, installed->id, error), "contain installed device");
        require(!session.contain(installed->id, root->id, error), "reject containment cycle");
        require(error.kind == SEK_invalid_topology, "containment cycle error");

        device_instance *controller = session.add_independent_device(
                controller_type, new_test_device(destructions, 20, HID_CONTROLLER),
                destroy_test_device, error);
        require(controller && controller->id == 3 && !controller->owner_id,
                "add independent controller");
        require(session.roots().size() == 1 && session.devices().size() == 3,
                "device enumeration");
        require(session.interfaces(HID_CONTROLLER).size() == 1,
                "device-owned interface enumeration");

        require(session.attach(root->id, {"controller.1"}, controller->id, {},
                               DR_attached, error),
                "attach controller");
        require(root_object.controller_1.attached == controller->object,
                "port receives direct endpoint object");
        require(session.relationships().size() == 2, "containment and attachment relationships");
        const device_relationship *controller_relationship
                = session.find_relationship(root->id, "controller.1", controller->id);
        require(controller_relationship
                && controller_relationship->path == "/devices/1/ports/controller.1/3",
                "stable attachment path");
        require(session.validate(error), error.message.c_str());
        require(!session.remove_device(controller->id, error), "reject removal while attached");
        require(error.kind == SEK_device_in_use, "attached removal error");

        device_instance *rejected_controller = session.add_independent_device(
                controller_type, new_test_device(destructions, 30, HID_CONTROLLER),
                destroy_test_device, error);
        require(rejected_controller && rejected_controller->id == 4,
                "add rollback controller");
        root_object.controller_2.reject = true;
        size_t relationships_before = session.relationships().size();
        require(!session.attach(root->id, {"controller.2"}, rejected_controller->id, {},
                                DR_attached, error),
                "reject port attachment");
        require(error.kind == SEK_attach_failed, "port rejection error");
        require(session.relationships().size() == relationships_before,
                "attachment rollback");
        require(!root_object.controller_2.attached, "rejected port remains disconnected");

        device_instance *medium = session.add_independent_device(
                media_type, new_test_device(destructions, 40),
                destroy_test_device, error);
        require(medium && medium->id == 5, "add removable medium");
        require(session.attach(root->id, {"media"}, medium->id, {"connection"},
                               DR_inserted, error),
                "insert medium");
        const device_relationship *media_relationship
                = session.find_relationship(root->id, "media", medium->id);
        require(media_relationship && media_relationship->relation == DR_inserted,
                "inserted relationship");
        require(session.detach(root->id, {"media"}, medium->id, error), "eject medium");
        require(session.remove_device(medium->id, error), "remove ejected medium");
        require(destructions == 1, "removed medium destroyed once");

        require(session.detach(root->id, {"controller.1"}, controller->id, error),
                "detach controller");
        require(!root_object.controller_1.attached, "port disconnect");
        require(session.remove_device(controller->id, error), "remove detached controller");
        require(destructions == 2, "removed controller destroyed once");

        device_instance *replacement = session.add_independent_device(
                controller_type, new_test_device(destructions, 50, HID_CONTROLLER),
                destroy_test_device, error);
        require(replacement && replacement->id == 6, "device IDs are not reused");
        require(session.attach(root->id, {"controller.1"}, replacement->id, {},
                               DR_attached, error),
                "attach replacement controller");
        // Port 2's controller was made before port 1's, but players follow the ports.
        root_object.controller_2.reject = false;
        require(session.attach(root->id, {"controller.2"}, rejected_controller->id, {},
                               DR_attached, error),
                "attach controller to port 2");
        const std::vector<const device_interface_instance *> pads = session.interfaces(HID_CONTROLLER);
        require(pads.size() == 2 && pads[0]->owner_id == replacement->id
                && pads[1]->owner_id == rejected_controller->id,
                "controllers enumerate in port order");
        require(session.physical_io_devices(HID_CONTROLLER).front()
                == &static_cast<test_device *>(replacement->object)->pio,
                "physical devices enumerate in port order");
        require(session.port_position(rejected_controller->id) == std::vector<u32>{1}
                && session.port_position(installed->id).empty(),
                "port positions");

        require(session.uncontain(root->id, installed->id, error), "remove containment");
        require(session.remove_device(installed->id, error), "remove installed device");
        require(destructions == 3, "installed device destroyed once");
        require(session.validate(error), error.message.c_str());
    }

    require(destructions == 5, "session destroys remaining independent devices");
    require(!root_object.controller_1.attached, "session detaches ports before destruction");
    require(root_object.controller_1.detach_calls == 2, "port detach count");
    require(root_object.controller_2.attach_calls == 2
            && root_object.controller_2.detach_calls == 2,
            "failed attachment rollback callback");

    std::printf("Hardware session smoke: devices=6 destroyed=%d controller_detaches=%u"
                " rollback=%u/%u\n",
                destructions, root_object.controller_1.detach_calls,
                root_object.controller_2.attach_calls, root_object.controller_2.detach_calls);
    return 0;
}
