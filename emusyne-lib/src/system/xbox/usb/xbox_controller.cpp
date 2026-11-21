#include "xbox_controller.h"
#include "system/xbox/xbox_bus.h"
#include <cstdio>

namespace XBOX::USB {
controller::controller(u32 instance) {
    hid.init(HID_CONTROLLER, false, false, true, true);
    std::snprintf(hid.controller.name, sizeof hid.controller.name, "Xbox Controller");
    hid.id = instance;
    auto *c = &hid.controller;
    pio_new_button(c, "up", DBCID_co_up);
    pio_new_button(c, "down", DBCID_co_down);
    pio_new_button(c, "left", DBCID_co_left);
    pio_new_button(c, "right", DBCID_co_right);
    pio_new_button(c, "start", DBCID_co_start);
    pio_new_button(c, "back", DBCID_co_select);
    pio_new_button(c, "left_stick", DBCID_co_stick_left);
    pio_new_button(c, "right_stick", DBCID_co_stick_right);
    pio_new_button(c, "a", DBCID_co_face_south);
    pio_new_button(c, "b", DBCID_co_face_east);
    pio_new_button(c, "x", DBCID_co_face_west);
    pio_new_button(c, "y", DBCID_co_face_north);
    pio_new_button(c, "black", DBCID_co_fire6);
    pio_new_button(c, "white", DBCID_co_fire5);
    for (const char *name : {"left_stick_x", "left_stick_y", "right_stick_x", "right_stick_y", "left_trigger", "right_trigger"}) {
        auto &axis = c->analog_axes.emplace_back();
        std::snprintf(axis.name, sizeof axis.name, "%s", name);
        axis.id = static_cast<u32>(c->analog_axes.size() - 1);
        axis.max = 65535;
        axis.neutral = axis.id < 4 ? 32768 : 0;
        axis.value = axis.physical_value = axis.virtual_value = axis.neutral;
    }
    pio_bind_buttons(*c, pad.buttons, {"up", "down", "left", "right", "start", "back", "left_stick", "right_stick",
                                     "a", "b", "x", "y", "black", "white"});
    for (auto &axis : c->analog_axes) pad.axes.push_back(&axis);
    pad.host = c;
    hub.owner = this;
    hub.attach(1, &pad);
    slot_ports = {expansion_slot{this, 0}, expansion_slot{this, 1}};
}

void controller::slot_hub::start_of_frame() {
    if (owner) owner->refresh_slots();
    hub::start_of_frame();
}

void controller::refresh_slots() {
    for (u8 n = 0; n < 2; ++n) {
        ::USB::device *present = slots[n] && slots[n]->mounted() ? slots[n] : nullptr;
        if (hub.ports[n + 1].attached != present) hub.attach(static_cast<u8>(n + 2), present);
    }
}

void controller::name_slots() {
    for (u8 n = 0; n < 2; ++n) {
        if (!slots[n]) continue;
        auto &storage = slots[n]->storage.removable_storage;
        std::snprintf(storage.slot_id, sizeof storage.slot_id, "%u%c", console_port ? console_port : 1u, n ? 'B' : 'A');
        storage.per_game_capable = n == 1;
    }
}

namespace {
struct endpoint_operations {};
constexpr endpoint_operations usb_operations{};
bool attach(void *object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller_port *>(object);
    auto *plugged = static_cast<controller *>(endpoint.object);
    if (!port || !port->board || !plugged || endpoint.operations != &usb_operations) return false;
    auto &hub = port->board->internal_hub;
    if (hub.ports[port->hub_port - 1].attached) return false;
    hub.attach(port->hub_port, &plugged->hub);
    plugged->hid.connected = plugged->hid.enabled = true;
    plugged->console_port = static_cast<u8>(port - port->board->controller_ports.data() + 1);
    plugged->name_slots();
    port->plugged = plugged;
    return true;
}

void detach(void *object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controller_port *>(object);
    auto *plugged = static_cast<controller *>(endpoint.object);
    if (!port || !port->board || !plugged) return;
    auto &hub = port->board->internal_hub;
    if (hub.ports[port->hub_port - 1].attached != &plugged->hub) return;
    hub.attach(port->hub_port, nullptr);
    plugged->hid.connected = plugged->hid.enabled = false;
    plugged->console_port = 0;
    port->plugged = nullptr;
}

constexpr endpoint_operations unit_operations{};
bool attach_unit(void *object, const attachment_endpoint_binding &endpoint) {
    auto *slot = static_cast<expansion_slot *>(object);
    auto *unit = static_cast<memory_unit *>(endpoint.object);
    if (!slot || !slot->owner || !unit || endpoint.operations != &unit_operations || slot->owner->slots[slot->index]) return false;
    slot->owner->slots[slot->index] = unit;
    unit->storage.connected = unit->storage.enabled = true;
    slot->owner->name_slots();
    slot->owner->refresh_slots();
    return true;
}

void detach_unit(void *object, const attachment_endpoint_binding &endpoint) {
    auto *slot = static_cast<expansion_slot *>(object);
    auto *unit = static_cast<memory_unit *>(endpoint.object);
    if (!slot || !slot->owner || slot->owner->slots[slot->index] != unit) return;
    slot->owner->slots[slot->index] = nullptr;
    unit->storage.connected = unit->storage.enabled = false;
    slot->owner->refresh_slots();
}
}

attachment_port_binding bind_controller_port(void *console, catalog_id port_id) {
    static constexpr attachment_port_operations operations{.attach = attach, .detach = detach};
    auto *board = static_cast<XBOX::core *>(console);
    for (u32 n = 0; n < board->controller_ports.size(); ++n)
        if (port_id.value == core::controller_port_ids[n]) return {.object = &board->controller_ports[n], .operations = &operations};
    return {};
}

namespace DEVICE {
void *create_controller(void *, device_instance_id instance_id) {
    return new controller(static_cast<u32>(instance_id));
}

void release_controller(void *, void *device) {
    delete static_cast<controller *>(device);
}

void power_on_controller(void *device) {
    auto &c = *static_cast<controller *>(device);
    c.hid.enabled = c.hid.connected;
}

void power_off_controller(void *device) {
    auto &c = *static_cast<controller *>(device);
    c.hub.bus_reset();
    c.hid.enabled = false;
}

attachment_endpoint_binding bind_controller_endpoint(void *device) {
    return {.object = device, .operations = &usb_operations};
}

attachment_port_binding bind_controller_slot(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{.attach = attach_unit, .detach = detach_unit};
    auto &c = *static_cast<controller *>(device);
    expansion_slot *slot = port_id == catalog_id{"slot.1"} ? &c.slot_ports[0] : port_id == catalog_id{"slot.2"} ? &c.slot_ports[1] : nullptr;
    return {.object = slot, .operations = slot ? &operations : nullptr};
}

void *bind_controller_hid(void *device) {
    return &static_cast<controller *>(device)->hid;
}

void *create_memory_unit(void *, device_instance_id instance_id) {
    return new memory_unit(static_cast<u32>(instance_id));
}

void release_memory_unit(void *, void *device) {
    delete static_cast<memory_unit *>(device);
}

void power_on_memory_unit(void *device) {
    auto &unit = *static_cast<memory_unit *>(device);
    unit.storage.enabled = unit.storage.connected;
}

void power_off_memory_unit(void *device) {
    auto &unit = *static_cast<memory_unit *>(device);
    unit.bus_reset();
    unit.storage.enabled = false;
}

attachment_endpoint_binding bind_memory_unit_endpoint(void *device) {
    return {.object = device, .operations = &unit_operations};
}

void *bind_memory_unit_storage(void *device) {
    return &static_cast<memory_unit *>(device)->storage;
}
}
}
