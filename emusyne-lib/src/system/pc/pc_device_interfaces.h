#pragma once

#include "component/misc/uart8250/uart8250.h"
#include "component/misc/kbc8042/kbc8042.h"
#include "helpers/int.h"

namespace pc_device
{

using byte_receiver = void (*)(void *context, u8 value);

struct at_keyboard_operations {
    void (*attach)(void *device);
    void (*detach)(void *device);
    bool (*poll)(void *device, void *context, byte_receiver receive);
};

struct at_keyboard_connection {
    void *device{};
    const at_keyboard_operations *operations{};

    explicit operator bool() const { return device && operations; }
    bool poll(void *context, byte_receiver receive) const {
        return operations->poll(device, context, receive);
    }
};

struct serial_mouse_operations {
    void (*attach)(void *device, UART8250::core *uart);
    void (*detach)(void *device);
    void (*tick)(void *device);
};

struct serial_mouse_connection {
    void *device{};
    const serial_mouse_operations *operations{};

    explicit operator bool() const { return device && operations; }
    void tick() const { operations->tick(device); }
};

// PS/2 mouse: an auxiliary device on the 8042. Windows finds one without any enumeration:
// fixed ports, fixed IRQ 12; serial mice are not Plug and Play and rely on Setup probing COM
// ports for them.
struct ps2_mouse_operations {
    void (*attach)(void *device, KBC8042::core *kbc);
    void (*detach)(void *device);
    bool (*tick)(void *device);
    bool (*timed)(void *device);
    bool (*tick_until)(void *device, u64 host_ns);
};

struct ps2_mouse_connection {
    void *device{};
    const ps2_mouse_operations *operations{};

    explicit operator bool() const { return device && operations; }
    [[nodiscard]] bool tick() const { return operations->tick(device); }
    [[nodiscard]] bool timed() const { return operations->timed && operations->timed(device); }
    [[nodiscard]] bool tick_until(u64 host_ns) const { return operations->tick_until(device, host_ns); }
};

struct gameport_sample {
    u16 x{0x8000};
    u16 y{0x8000};
    bool button_1{};
    bool button_2{};
};

struct gameport_operations {
    void (*attach)(void *device);
    void (*detach)(void *device);
    gameport_sample (*sample)(void *device);
};

struct gameport_connection {
    void *device{};
    const gameport_operations *operations{};

    explicit operator bool() const { return device && operations; }
    gameport_sample sample() const { return operations->sample(device); }
};

}
