#include "system/dreamcast/maple/dc_peripheral_devices.h"

#include "system/dreamcast/maple/dc_controller.h"
#include "system/dreamcast/maple/dc_gun.h"
#include "system/dreamcast/maple/dc_keyboard.h"
#include "system/dreamcast/maple/dc_mouse.h"
#include "system/dreamcast/maple/dc_purupuru.h"
#include "system/dreamcast/maple/dc_vmu.h"

namespace DREAMCAST::PERIPHERAL::DEVICE
{

namespace
{

struct controller_device {
    CONTROLLER protocol{};
    physical_io_device hid{};

    explicit controller_device(device_instance_id instance_id) {
        protocol.setup_pio(&hid, static_cast<u32>(instance_id), "Dreamcast Controller", false);
        protocol.slot_dev[0] = CONTROLLER::SLOT_EMPTY;
        protocol.slot_dev[1] = CONTROLLER::SLOT_EMPTY;
    }
};

struct keyboard_device {
    KEYBOARD protocol{};
    physical_io_device hid{};

    explicit keyboard_device(device_instance_id instance_id) {
        protocol.setup_pio(&hid, static_cast<u32>(instance_id), "Dreamcast Keyboard", false);
    }
};

struct mouse_device {
    MOUSE protocol{};
    physical_io_device hid{};

    explicit mouse_device(device_instance_id instance_id) {
        protocol.setup_pio(&hid, static_cast<u32>(instance_id), "Dreamcast Mouse", false);
    }
};

struct gun_device {
    GUN protocol{};
    physical_io_device hid{};

    explicit gun_device(device_instance_id instance_id) {
        protocol.setup_pio(&hid, static_cast<u32>(instance_id), "Dreamcast Light Gun", false);
    }
};

struct vmu_device {
    VMU protocol{};
    physical_io_device storage{};
    physical_io_device display{};
    physical_io_device rtc{};

    explicit vmu_device(device_instance_id instance_id) {
        protocol.setup_pio(&storage, static_cast<u32>(instance_id), "Visual Memory Unit", false, 0, "", true);

        display.init(HID_DISPLAY, false, false, false, true);
        display.display.kind = jsm::LCD;
        display.display.auxiliary = true;
        snprintf(display.display.label, sizeof(display.display.label), "VMU LCD");
        display.display.allocate_output(0, 48 * 32 * 4);
        display.display.clear_output(0);
        display.display.cur_output_width = 48;
        display.display.cur_output_height = 32;

        rtc.init(HID_RTC, true, true, false, false);
        rtc.rtc.present = true;
        rtc.rtc.has_date = true;
        snprintf(rtc.rtc.label, sizeof(rtc.rtc.label), "VMU RTC");

        protocol.lcd = &display;
        protocol.rtc = &rtc;
    }
};

struct rumble_device {
    PURUPURU protocol{};
};

enum expansion_kind {
    EK_vmu,
    EK_rumble,
};

struct expansion_endpoint_operations {
    expansion_kind kind{};
};

constexpr expansion_endpoint_operations vmu_expansion_operations{EK_vmu};
constexpr expansion_endpoint_operations rumble_expansion_operations{EK_rumble};

template<typename T> void set_hid_power(T &device, bool enabled) {
    device.hid.enabled = enabled && device.hid.connected;
}

bool connect_controller(void *object, MAPLE::PORT &port) {
    auto *protocol = static_cast<CONTROLLER *>(object);
    if (!protocol->connect_to_port(&port)) return false;
    protocol->pio->id = port.num;
    protocol->pio->connected = true;
    protocol->pio->enabled = true;
    return true;
}

void disconnect_controller(void *object) {
    auto *protocol = static_cast<CONTROLLER *>(object);
    protocol->reset();
    protocol->disconnect();
    protocol->pio->connected = false;
    protocol->pio->enabled = false;
}

void frame_controller(void *object) {
    static_cast<CONTROLLER *>(object)->per_frame();
}

bool connect_keyboard(void *object, MAPLE::PORT &port) {
    auto *protocol = static_cast<KEYBOARD *>(object);
    protocol->connect_to_port(&port);
    protocol->pio->id = port.num;
    protocol->pio->connected = true;
    protocol->pio->enabled = true;
    return true;
}

void disconnect_keyboard(void *object) {
    auto *protocol = static_cast<KEYBOARD *>(object);
    protocol->reset();
    protocol->pio->connected = false;
    protocol->pio->enabled = false;
}

bool connect_mouse(void *object, MAPLE::PORT &port) {
    auto *protocol = static_cast<MOUSE *>(object);
    protocol->connect_to_port(&port);
    protocol->pio->id = port.num;
    protocol->pio->connected = true;
    protocol->pio->enabled = true;
    return true;
}

void disconnect_mouse(void *object) {
    auto *protocol = static_cast<MOUSE *>(object);
    protocol->reset();
    protocol->pio->connected = false;
    protocol->pio->enabled = false;
}

bool connect_gun(void *object, MAPLE::PORT &port) {
    auto *protocol = static_cast<GUN *>(object);
    if (!protocol->connect_to_port(&port)) return false;
    protocol->pio->id = port.num;
    protocol->pio->connected = true;
    protocol->pio->enabled = true;
    return true;
}

void disconnect_gun(void *object) {
    auto *protocol = static_cast<GUN *>(object);
    protocol->reset();
    protocol->disconnect();
    protocol->pio->connected = false;
    protocol->pio->enabled = false;
}

constexpr MAPLE::endpoint_operations controller_maple_operations{
    .kind = MAPLE::DK_CONTROLLER,
    .connect = connect_controller,
    .disconnect = disconnect_controller,
    .per_frame = frame_controller,
};

constexpr MAPLE::endpoint_operations keyboard_maple_operations{
    .kind = MAPLE::DK_KEYBOARD,
    .connect = connect_keyboard,
    .disconnect = disconnect_keyboard,
};

constexpr MAPLE::endpoint_operations mouse_maple_operations{
    .kind = MAPLE::DK_MOUSE,
    .connect = connect_mouse,
    .disconnect = disconnect_mouse,
};

constexpr MAPLE::endpoint_operations gun_maple_operations{
    .kind = MAPLE::DK_GUN,
    .connect = connect_gun,
    .disconnect = disconnect_gun,
};

bool attach_expansion(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<CONTROLLER::expansion_port_state *>(port_object);
    auto *operations = static_cast<const expansion_endpoint_operations *>(endpoint.operations);
    if (!port || !port->owner || !operations || port->owner->slot_object[port->index]) return false;

    port->owner->slot_object[port->index] = endpoint.object;
    port->owner->slot_dev[port->index] =
        operations->kind == EK_vmu ? CONTROLLER::SLOT_VMU : CONTROLLER::SLOT_PURU;
    port->owner->setup_slots();
    return true;
}

void detach_expansion(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<CONTROLLER::expansion_port_state *>(port_object);
    if (!port || !port->owner || port->owner->slot_object[port->index] != endpoint.object) return;

    if (port->owner->slot_dev[port->index] == CONTROLLER::SLOT_VMU) {
        auto *vmu = static_cast<VMU *>(endpoint.object);
        vmu->pio->connected = false;
        vmu->pio->enabled = false;
        if (vmu->lcd) {
            vmu->lcd->connected = false;
            vmu->lcd->enabled = false;
        }
    } else if (port->owner->slot_dev[port->index] == CONTROLLER::SLOT_PURU) {
        static_cast<PURUPURU *>(endpoint.object)->present = false;
    }
    port->owner->slot_object[port->index] = nullptr;
    port->owner->slot_dev[port->index] = CONTROLLER::SLOT_EMPTY;
    port->owner->relay_slot = -1;
}

}

void *create_controller(void *context, device_instance_id instance_id) {
    return new controller_device(instance_id);
}

void release_controller(void *context, void *device) {
    delete static_cast<controller_device *>(device);
}

void power_on_controller(void *device) {
    auto &controller = *static_cast<controller_device *>(device);
    set_hid_power(controller, true);
}

void power_off_controller(void *device) {
    auto &controller = *static_cast<controller_device *>(device);
    controller.protocol.reset();
    set_hid_power(controller, false);
}

attachment_endpoint_binding bind_controller_endpoint(void *device) {
    return {
        .object = &static_cast<controller_device *>(device)->protocol,
        .operations = &controller_maple_operations,
    };
}

attachment_port_binding bind_controller_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_expansion,
        .detach = detach_expansion,
    };
    CONTROLLER &controller = static_cast<controller_device *>(device)->protocol;
    CONTROLLER::expansion_port_state *port = nullptr;
    if (port_id == catalog_id{"expansion.1"}) port = &controller.expansion_ports[0];
    else if (port_id == catalog_id{"expansion.2"}) port = &controller.expansion_ports[1];
    return {
        .object = port,
        .operations = port ? &operations : nullptr,
    };
}

void *bind_controller_hid(void *device) {
    return &static_cast<controller_device *>(device)->hid;
}

void *create_keyboard(void *context, device_instance_id instance_id) {
    return new keyboard_device(instance_id);
}

void release_keyboard(void *context, void *device) {
    delete static_cast<keyboard_device *>(device);
}

void power_on_keyboard(void *device) {
    auto &keyboard = *static_cast<keyboard_device *>(device);
    set_hid_power(keyboard, true);
}

void power_off_keyboard(void *device) {
    auto &keyboard = *static_cast<keyboard_device *>(device);
    keyboard.protocol.reset();
    set_hid_power(keyboard, false);
}

attachment_endpoint_binding bind_keyboard_endpoint(void *device) {
    return {
        .object = &static_cast<keyboard_device *>(device)->protocol,
        .operations = &keyboard_maple_operations,
    };
}

void *bind_keyboard_hid(void *device) {
    return &static_cast<keyboard_device *>(device)->hid;
}

void *create_mouse(void *context, device_instance_id instance_id) {
    return new mouse_device(instance_id);
}

void release_mouse(void *context, void *device) {
    delete static_cast<mouse_device *>(device);
}

void power_on_mouse(void *device) {
    auto &mouse = *static_cast<mouse_device *>(device);
    set_hid_power(mouse, true);
}

void power_off_mouse(void *device) {
    auto &mouse = *static_cast<mouse_device *>(device);
    mouse.protocol.reset();
    set_hid_power(mouse, false);
}

attachment_endpoint_binding bind_mouse_endpoint(void *device) {
    return {
        .object = &static_cast<mouse_device *>(device)->protocol,
        .operations = &mouse_maple_operations,
    };
}

void *bind_mouse_hid(void *device) {
    return &static_cast<mouse_device *>(device)->hid;
}

void *create_gun(void *context, device_instance_id instance_id) {
    return new gun_device(instance_id);
}

void release_gun(void *context, void *device) {
    delete static_cast<gun_device *>(device);
}

void power_on_gun(void *device) {
    auto &gun = *static_cast<gun_device *>(device);
    set_hid_power(gun, true);
}

void power_off_gun(void *device) {
    auto &gun = *static_cast<gun_device *>(device);
    gun.protocol.reset();
    set_hid_power(gun, false);
}

attachment_endpoint_binding bind_gun_endpoint(void *device) {
    return {
        .object = &static_cast<gun_device *>(device)->protocol,
        .operations = &gun_maple_operations,
    };
}

void *bind_gun_hid(void *device) {
    return &static_cast<gun_device *>(device)->hid;
}

void *create_vmu(void *context, device_instance_id instance_id) {
    return new vmu_device(instance_id);
}

void release_vmu(void *context, void *device) {
    delete static_cast<vmu_device *>(device);
}

void power_on_vmu(void *device) {
    auto &vmu = *static_cast<vmu_device *>(device);
    vmu.storage.enabled = vmu.storage.connected;
    vmu.display.enabled = vmu.display.connected;
    vmu.rtc.enabled = true;
}

void power_off_vmu(void *device) {
    auto &vmu = *static_cast<vmu_device *>(device);
    vmu.protocol.reset();
    vmu.storage.enabled = false;
    vmu.display.enabled = false;
    vmu.rtc.enabled = false;
}

attachment_endpoint_binding bind_vmu_endpoint(void *device) {
    return {
        .object = &static_cast<vmu_device *>(device)->protocol,
        .operations = &vmu_expansion_operations,
    };
}

void *bind_vmu_storage(void *device) {
    return &static_cast<vmu_device *>(device)->storage;
}

void *bind_vmu_display(void *device) {
    return &static_cast<vmu_device *>(device)->display;
}

void *bind_vmu_rtc(void *device) {
    return &static_cast<vmu_device *>(device)->rtc;
}

void *create_rumble(void *context, device_instance_id instance_id) {
    return new rumble_device;
}

void release_rumble(void *context, void *device) {
    delete static_cast<rumble_device *>(device);
}

void power_on_rumble(void *device) {
}

void power_off_rumble(void *device) {
    static_cast<rumble_device *>(device)->protocol.reset();
}

attachment_endpoint_binding bind_rumble_endpoint(void *device) {
    return {
        .object = &static_cast<rumble_device *>(device)->protocol,
        .operations = &rumble_expansion_operations,
    };
}

}
