#include "system/ps1/peripheral/ps1_peripheral_devices.h"

#include "system/ps1/peripheral/ps1_digital_pad.h"
#include "system/ps1/peripheral/ps1_memcard.h"
#include "helpers/serialize/serialize.h"

namespace PS1::SIO::peripheral_device
{

namespace
{

struct controller_device {
    digital_gamepad protocol{};
    physical_io_device hid{};

    controller_device(device_instance_id instance_id, bool analog) {
        initialize_gamepad_pio(hid, static_cast<u32>(instance_id), analog ? "DualShock Controller" : "Digital Controller");
        protocol.pio = &hid;
        protocol.scheduler_device_id = instance_id;
        protocol.set_dualshock(analog);
    }
};

struct memory_card_device {
    memcard protocol{};
    physical_io_device hid{};

    explicit memory_card_device(device_instance_id instance_id) {
        initialize_memcard_pio(hid, static_cast<u32>(instance_id), "PlayStation Memory Card");
        protocol.pio = &hid;
        protocol.scheduler_device_id = instance_id;
    }
};

}

void *create_digital_controller(void *context, device_instance_id instance_id) {
    return new controller_device(instance_id, false);
}

void *create_analog_controller(void *context, device_instance_id instance_id) {
    return new controller_device(instance_id, true);
}

void release_controller(void *context, void *device) {
    delete static_cast<controller_device *>(device);
}

void power_on_controller(void *device) {
    auto &controller = *static_cast<controller_device *>(device);
    controller.hid.enabled = controller.hid.connected;
}

void power_off_controller(void *device) {
    auto &controller = *static_cast<controller_device *>(device);
    controller.protocol.reset_protocol();
    controller.hid.enabled = false;
}

void serialize_controller(void *device, serialized_state &state) {
    auto &controller = static_cast<controller_device *>(device)->protocol;
    Sadd(state, &controller.protocol_step, sizeof(controller.protocol_step));
    Sadd(state, &controller.selected, sizeof(controller.selected));
    Sadd(state, &controller.cmd, sizeof(controller.cmd));
    Sadd(state, &controller.sio_port, sizeof(controller.sio_port));
    Sadd(state, controller.buttons, sizeof(controller.buttons));
    Sadd(state, &controller.analog, sizeof(controller.analog));
    Sadd(state, controller.analog_vals, sizeof(controller.analog_vals));
    Sadd(state, &controller.interface.CS, sizeof(controller.interface.CS));
    Sadd(state, &controller.interface.ACK, sizeof(controller.interface.ACK));
}

bool deserialize_controller(void *device, serialized_state &state, u32 version) {
    if (version != 1) return false;
    auto &controller = static_cast<controller_device *>(device)->protocol;
    Sload(state, &controller.protocol_step, sizeof(controller.protocol_step));
    Sload(state, &controller.selected, sizeof(controller.selected));
    Sload(state, &controller.cmd, sizeof(controller.cmd));
    Sload(state, &controller.sio_port, sizeof(controller.sio_port));
    Sload(state, controller.buttons, sizeof(controller.buttons));
    Sload(state, &controller.analog, sizeof(controller.analog));
    Sload(state, controller.analog_vals, sizeof(controller.analog_vals));
    Sload(state, &controller.interface.CS, sizeof(controller.interface.CS));
    Sload(state, &controller.interface.ACK, sizeof(controller.interface.ACK));
    return true;
}

attachment_endpoint_binding bind_controller_endpoint(void *device) {
    return {
        .object = &static_cast<controller_device *>(device)->protocol,
    };
}

void *bind_controller_hid(void *device) {
    return &static_cast<controller_device *>(device)->hid;
}

void *create_memory_card(void *context, device_instance_id instance_id) {
    return new memory_card_device(instance_id);
}

void release_memory_card(void *context, void *device) {
    delete static_cast<memory_card_device *>(device);
}

void power_on_memory_card(void *device) {
    auto &memory_card = *static_cast<memory_card_device *>(device);
    memory_card.hid.enabled = memory_card.hid.connected;
}

void power_off_memory_card(void *device) {
    auto &memory_card = *static_cast<memory_card_device *>(device);
    memory_card.protocol.reset_protocol();
    memory_card.hid.enabled = false;
}

void serialize_memory_card(void *device, serialized_state &state) {
    auto &memory_card = static_cast<memory_card_device *>(device)->protocol;
    Sadd(state, &memory_card.do_ack, sizeof(memory_card.do_ack));
    Sadd(state, &memory_card.io.addr, sizeof(memory_card.io.addr));
    Sadd(state, &memory_card.io.last_byte, sizeof(memory_card.io.last_byte));
    Sadd(state, &memory_card.io.CKSUM, sizeof(memory_card.io.CKSUM));
    Sadd(state, &memory_card.FLAG, sizeof(memory_card.FLAG));
    Sadd(state, &memory_card.protocol_step, sizeof(memory_card.protocol_step));
    Sadd(state, &memory_card.selected, sizeof(memory_card.selected));
    Sadd(state, &memory_card.cmd, sizeof(memory_card.cmd));
    Sadd(state, memory_card.buttons, sizeof(memory_card.buttons));
    Sadd(state, &memory_card.interface.CS, sizeof(memory_card.interface.CS));
    Sadd(state, &memory_card.interface.ACK, sizeof(memory_card.interface.ACK));
}

bool deserialize_memory_card(void *device, serialized_state &state, u32 version) {
    if (version != 1) return false;
    auto &memory_card = static_cast<memory_card_device *>(device)->protocol;
    Sload(state, &memory_card.do_ack, sizeof(memory_card.do_ack));
    Sload(state, &memory_card.io.addr, sizeof(memory_card.io.addr));
    Sload(state, &memory_card.io.last_byte, sizeof(memory_card.io.last_byte));
    Sload(state, &memory_card.io.CKSUM, sizeof(memory_card.io.CKSUM));
    Sload(state, &memory_card.FLAG, sizeof(memory_card.FLAG));
    Sload(state, &memory_card.protocol_step, sizeof(memory_card.protocol_step));
    Sload(state, &memory_card.selected, sizeof(memory_card.selected));
    Sload(state, &memory_card.cmd, sizeof(memory_card.cmd));
    Sload(state, memory_card.buttons, sizeof(memory_card.buttons));
    Sload(state, &memory_card.interface.CS, sizeof(memory_card.interface.CS));
    Sload(state, &memory_card.interface.ACK, sizeof(memory_card.interface.ACK));
    return true;
}

attachment_endpoint_binding bind_memory_card_endpoint(void *device) {
    return {
        .object = &static_cast<memory_card_device *>(device)->protocol,
    };
}

void *bind_memory_card_hid(void *device) {
    return &static_cast<memory_card_device *>(device)->hid;
}

}
