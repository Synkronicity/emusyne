#pragma once

#include "helpers/int.h"

namespace mac_device
{

struct m0110_keyboard_operations {
    void (*attach)(void *device);
    void (*detach)(void *device);
    u8 (*command)(void *device, u8 command);
};

struct m0110_keyboard_connection {
    void *device{};
    const m0110_keyboard_operations *operations{};

    explicit operator bool() const {
        return device && operations && operations->attach && operations->detach && operations->command;
    }
    u8 command(u8 value) const { return operations->command(device, value); }
};

struct mouse_sample {
    i32 x{};
    i32 y{};
    bool valid{};
    bool button_down{};
};

struct classic_mouse_operations {
    void (*attach)(void *device);
    void (*detach)(void *device);
    mouse_sample (*sample)(void *device);
};

struct classic_mouse_connection {
    void *device{};
    const classic_mouse_operations *operations{};

    explicit operator bool() const {
        return device && operations && operations->attach && operations->detach && operations->sample;
    }
    mouse_sample sample() const { return operations->sample(device); }
};

}
