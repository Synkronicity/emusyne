#include "system/tg16/tg16_multitap.h"

#include "helpers/physical_io.h"
#include "helpers/serialize/serialize.h"

namespace
{

u8 read_multitap(void *device) {
    return static_cast<TG16::multitap *>(device)->read_data();
}

void write_multitap(void *device, u8 value) {
    static_cast<TG16::multitap *>(device)->write_data(value);
}

}

const tg16_controller_operations tg16_multitap_operations{
    .read = read_multitap,
    .write = write_multitap,
};

namespace TG16
{

u8 multitap::read_data() {
    if (counter >= max_controllers) return 0x0f;
    const slot &controller = controllers[counter];
    return controller.device && controller.operations && controller.operations->read
        ? controller.operations->read(controller.device) : 0x0f;
}

void multitap::write_data(u8 value) {
    const u32 select = value & 1;
    const u32 clear = value >> 1 & 1;
    if (!clear && select && !previous_select && counter < 7) counter++;
    if (select && clear && !previous_clear) counter = 0;
    previous_select = select;
    previous_clear = clear;

    if (counter >= max_controllers) return;
    const slot &controller = controllers[counter];
    if (controller.device && controller.operations && controller.operations->write)
        controller.operations->write(controller.device, static_cast<u8>(select));
}

namespace
{

bool attach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *slot = static_cast<multitap::slot *>(port_object);
    auto *operations = static_cast<const tg16_controller_operations *>(endpoint.operations);
    if (!slot || slot->device || !endpoint.object || !operations) return false;
    physical_io_device *pio = operations->physical_io ? operations->physical_io(endpoint.object) : nullptr;
    if (!pio) return false;
    if (operations->attach && !operations->attach(endpoint.object)) return false;
    slot->device = endpoint.object;
    slot->operations = operations;
    pio->connected = true;
    pio->enabled = true;
    return true;
}

void detach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *slot = static_cast<multitap::slot *>(port_object);
    auto *operations = static_cast<const tg16_controller_operations *>(endpoint.operations);
    if (!slot || slot->device != endpoint.object || slot->operations != operations) return;
    physical_io_device *pio = operations->physical_io ? operations->physical_io(endpoint.object) : nullptr;
    slot->device = nullptr;
    slot->operations = nullptr;
    if (operations->detach) operations->detach(endpoint.object);
    if (!pio) return;
    pio->connected = false;
    pio->enabled = false;
}

}

namespace multitap_device
{

void *create(void *context, device_instance_id instance_id) {
    return new multitap;
}

void release(void *context, void *device) {
    delete static_cast<multitap *>(device);
}

void power_on(void *device) {
    auto &multitap = *static_cast<TG16::multitap *>(device);
    multitap.counter = 0;
    multitap.previous_select = 0;
    multitap.previous_clear = 0;
}

void power_off(void *device) {
    power_on(device);
}

void serialize(void *device, serialized_state &state) {
    auto &multitap = *static_cast<TG16::multitap *>(device);
    Sadd(state, &multitap.counter, sizeof(multitap.counter));
    Sadd(state, &multitap.previous_select, sizeof(multitap.previous_select));
    Sadd(state, &multitap.previous_clear, sizeof(multitap.previous_clear));
}

bool deserialize(void *device, serialized_state &state, u32 version) {
    if (version != 1) return false;
    auto &multitap = *static_cast<TG16::multitap *>(device);
    Sload(state, &multitap.counter, sizeof(multitap.counter));
    Sload(state, &multitap.previous_select, sizeof(multitap.previous_select));
    Sload(state, &multitap.previous_clear, sizeof(multitap.previous_clear));
    return true;
}

attachment_endpoint_binding bind_endpoint(void *device) {
    return {
        .object = device,
        .operations = &tg16_multitap_operations,
    };
}

attachment_port_binding bind_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_controller,
        .detach = detach_controller,
    };
    auto *multitap = static_cast<TG16::multitap *>(device);
    const std::string_view id = port_id.value;
    if (!id.starts_with("controller.") || id.size() != 12 || id[11] < '1' || id[11] > '4') return {};
    return {
        .object = &multitap->controllers[id[11] - '1'],
        .operations = &operations,
    };
}

}

}
