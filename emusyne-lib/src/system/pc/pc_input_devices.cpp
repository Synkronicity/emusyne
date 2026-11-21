#include <cstdio>
#include <cstdlib>
#include <iterator>

#include "component/misc/uart8250/serial_mouse.h"
#include "helpers/physical_io.h"
#include "system/pc/pc_device_interfaces.h"

#include "system/pc/pc_input_devices.h"

namespace pc_device
{

namespace
{

struct key_description {
    JKEYS key{};
    u8 scancode{};
    bool extended{};
    bool modifier{};
};

constexpr key_description keymap[]{
    {JK_ESC, 0x01, false}, {JK_1, 0x02, false}, {JK_2, 0x03, false}, {JK_3, 0x04, false},
    {JK_4, 0x05, false}, {JK_5, 0x06, false}, {JK_6, 0x07, false}, {JK_7, 0x08, false},
    {JK_8, 0x09, false}, {JK_9, 0x0A, false}, {JK_0, 0x0B, false}, {JK_MINUS, 0x0C, false},
    {JK_EQUALS, 0x0D, false}, {JK_BACKSPACE, 0x0E, false}, {JK_TAB, 0x0F, false},
    {JK_Q, 0x10, false}, {JK_W, 0x11, false}, {JK_E, 0x12, false}, {JK_R, 0x13, false},
    {JK_T, 0x14, false}, {JK_Y, 0x15, false}, {JK_U, 0x16, false}, {JK_I, 0x17, false},
    {JK_O, 0x18, false}, {JK_P, 0x19, false}, {JK_SQUARE_BRACKET_LEFT, 0x1A, false},
    {JK_SQUARE_BRACKET_RIGHT, 0x1B, false}, {JK_ENTER, 0x1C, false}, {JK_CTRL, 0x1D, false, true},
    {JK_A, 0x1E, false}, {JK_S, 0x1F, false}, {JK_D, 0x20, false}, {JK_F, 0x21, false},
    {JK_G, 0x22, false}, {JK_H, 0x23, false}, {JK_J, 0x24, false}, {JK_K, 0x25, false},
    {JK_L, 0x26, false}, {JK_SEMICOLON, 0x27, false}, {JK_APOSTROPHE, 0x28, false},
    {JK_TILDE, 0x29, false}, {JK_SHIFT, 0x2A, false, true}, {JK_SLASH_BW, 0x2B, false},
    {JK_Z, 0x2C, false}, {JK_X, 0x2D, false}, {JK_C, 0x2E, false}, {JK_V, 0x2F, false},
    {JK_B, 0x30, false}, {JK_N, 0x31, false}, {JK_M, 0x32, false}, {JK_COMMA, 0x33, false},
    {JK_DOT, 0x34, false}, {JK_SLASH_FW, 0x35, false}, {JK_RSHIFT, 0x36, false, true},
    {JK_NUM_STAR, 0x37, false}, {JK_OPTION, 0x38, false, true}, {JK_SPACE, 0x39, false},
    {JK_CAPS, 0x3A, false}, {JK_F1, 0x3B, false}, {JK_F2, 0x3C, false},
    {JK_F3, 0x3D, false}, {JK_F4, 0x3E, false}, {JK_F5, 0x3F, false},
    {JK_F6, 0x40, false}, {JK_F7, 0x41, false},
    {JK_F8, 0x42, false}, {JK_F9, 0x43, false}, {JK_F10, 0x44, false},
    // F11/F12 are the 101-key extension and sit apart from F1-F10's run.
    {JK_F11, 0x57, false}, {JK_F12, 0x58, false},
    {JK_NUM_LOCK, 0x45, false},
    {JK_NUM7, 0x47, false}, {JK_NUM8, 0x48, false}, {JK_NUM9, 0x49, false},
    {JK_NUM_MINUS, 0x4A, false}, {JK_NUM4, 0x4B, false}, {JK_NUM5, 0x4C, false},
    {JK_NUM6, 0x4D, false}, {JK_NUM_PLUS, 0x4E, false}, {JK_NUM1, 0x4F, false},
    {JK_NUM2, 0x50, false}, {JK_NUM3, 0x51, false}, {JK_NUM0, 0x52, false},
    {JK_NUM_DOT, 0x53, false}, {JK_UP, 0x48, true}, {JK_DOWN, 0x50, true},
    {JK_LEFT, 0x4B, true}, {JK_RIGHT, 0x4D, true}, {JK_NUM_ENTER, 0x1C, true},
    {JK_NUM_DIVIDE, 0x35, true}, {JK_PGUP, 0x49, true}, {JK_PGDN, 0x51, true},
    {JK_DEL, 0x53, true},
    // 101/104-key Windows key. Windows 98 opens the Start menu on it.
    {JK_CMD, 0x5B, true, true},
};

struct at_keyboard_device {
    physical_io_device hid{};
    bool previous_state[std::size(keymap)]{};

    bool poll(void *context, byte_receiver receive) {
        bool changed = false;
        JSM_KEYBOARD &keyboard = hid.keyboard;
        // The guest decodes the stream strictly in order. A modifier has to arrive before the key
        // it qualifies and leave after it, or the guest has already translated the keystroke by
        // the time it learns the modifier was held.
        for (u32 pass = 0; pass < 2; pass++) {
            for (u32 index = 0; index < std::size(keymap); index++) {
                const bool down = keyboard.key_states[index] != 0;
                if (down == previous_state[index]) continue;
                const bool first_pass = down == keymap[index].modifier;
                if (first_pass != (pass == 0)) continue;
                previous_state[index] = down;
                if (keymap[index].extended) receive(context, 0xE0);
                receive(context, keymap[index].scancode | (down ? 0 : 0x80));
                changed = true;
            }
        }
        return changed;
    }

    void reset() {
        for (bool &state : previous_state) state = false;
    }
};

struct serial_mouse_device {
    physical_io_device hid{};
    UART8250::serial_mouse protocol{};
    i32 absolute_x{};
    i32 absolute_y{};
    bool absolute_synced{};

    void reset() {
        protocol.pend_x = 0;
        protocol.pend_y = 0;
        protocol.buttons = 0;
        protocol.last_buttons = 0;
        protocol.identified = false;
        absolute_x = 0;
        absolute_y = 0;
        absolute_synced = false;
    }

    void tick() {
        JSM_MOUSE &mouse = hid.mouse;
        i32 delta_x;
        i32 delta_y;
        i32 wheel = 0;
        u32 buttons;
        if (mouse.abs.valid) {
            delta_x = absolute_synced ? mouse.abs.x - absolute_x : 0;
            delta_y = absolute_synced ? mouse.abs.y - absolute_y : 0;
            absolute_x = mouse.abs.x;
            absolute_y = mouse.abs.y;
            absolute_synced = true;
            buttons = mouse.abs.down ? 1u : 0u;
        } else {
            absolute_synced = false;
            delta_x = mouse.new_x;
            delta_y = mouse.new_y;
            buttons = mouse.buttons;
            if (mouse.poll) mouse.poll(mouse.poll_ctx, delta_x, delta_y, wheel, buttons);
            mouse.new_x = 0;
            mouse.new_y = 0;
        }
        protocol.move(delta_x, delta_y, static_cast<u8>(buttons & 7));
        protocol.tick();
    }

    void detach() {
        if (!protocol.uart) return;
        if (protocol.uart->mcr_ctx == &protocol) {
            protocol.uart->mcr_ctx = nullptr;
            protocol.uart->mcr_change = nullptr;
        }
        protocol.uart = nullptr;
        hid.connected = false;
        absolute_synced = false;
    }
};

static void add_gameport_axis(JSM_CONTROLLER &controller, const char *name, u32 id) {
    auto &axis = controller.analog_axes.emplace_back();
    snprintf(axis.name, sizeof(axis.name), "%s", name);
    axis.id = id;
    axis.min = 0;
    axis.max = 65535;
    axis.neutral = 0x8000;
    axis.physical_value = 0x8000;
    axis.value = 0x8000;
}

struct gameport_joystick_device {
    physical_io_device hid{};

    gameport_joystick_device() {
        hid.init(HID_CONTROLLER, false, false, true, true);
        snprintf(hid.controller.name, sizeof(hid.controller.name), "PC gameport joystick");
        pio_new_button(&hid.controller, "up", DBCID_co_up);
        pio_new_button(&hid.controller, "down", DBCID_co_down);
        pio_new_button(&hid.controller, "left", DBCID_co_left);
        pio_new_button(&hid.controller, "right", DBCID_co_right);
        pio_new_button(&hid.controller, "button_1", DBCID_co_fire1);
        pio_new_button(&hid.controller, "button_2", DBCID_co_fire2);
        add_gameport_axis(hid.controller, "stick_x", 0);
        add_gameport_axis(hid.controller, "stick_y", 1);
    }

    gameport_sample sample() const {
        const JSM_CONTROLLER &controller = hid.controller;
        gameport_sample result{};
        if (!controller.analog_axes.empty()) result.x = static_cast<u16>(controller.analog_axes[0].value);
        if (controller.analog_axes.size() > 1) result.y = static_cast<u16>(controller.analog_axes[1].value);
        for (const HID_digital_button &button : controller.digital_buttons) {
            const bool down = button.state != 0;
            if (button.common_id == DBCID_co_left && down) result.x = 0;
            else if (button.common_id == DBCID_co_right && down) result.x = 0xFFFF;
            else if (button.common_id == DBCID_co_up && down) result.y = 0;
            else if (button.common_id == DBCID_co_down && down) result.y = 0xFFFF;
            else if (button.common_id == DBCID_co_fire1) result.button_1 |= down;
            else if (button.common_id == DBCID_co_fire2) result.button_2 |= down;
        }
        return result;
    }
};

void attach_keyboard(void *device) {
    static_cast<at_keyboard_device *>(device)->hid.connected = true;
}

void detach_keyboard(void *device) {
    static_cast<at_keyboard_device *>(device)->hid.connected = false;
}

bool poll_keyboard(void *device, void *context, byte_receiver receive) {
    return static_cast<at_keyboard_device *>(device)->poll(context, receive);
}

constexpr at_keyboard_operations keyboard_operations{
    .attach = attach_keyboard,
    .detach = detach_keyboard,
    .poll = poll_keyboard,
};

void attach_mouse(void *device, UART8250::core *uart) {
    auto &mouse = *static_cast<serial_mouse_device *>(device);
    mouse.protocol.attach(uart);
    mouse.hid.connected = true;
}

void detach_mouse(void *device) {
    static_cast<serial_mouse_device *>(device)->detach();
}

void tick_mouse(void *device) {
    static_cast<serial_mouse_device *>(device)->tick();
}

constexpr serial_mouse_operations mouse_operations{
    .attach = attach_mouse,
    .detach = detach_mouse,
    .tick = tick_mouse,
};


// PS/2 mouse reporting stays silent until the guest sends F4.
struct ps2_mouse_device {
    physical_io_device hid{};
    KBC8042::core *kbc{};

    void reset() {}

    void detach() {
        kbc = nullptr;
        hid.connected = false;
        hid.enabled = false;
    }

    // A PS/2 mouse has no notion of position: the guest driver integrates deltas and owns the
    // pointer.
    bool tick() {
        if (!kbc) return false;
        JSM_MOUSE &mouse = hid.mouse;
        i32 wheel = 0;
        i32 delta_x = mouse.new_x;
        i32 delta_y = mouse.new_y;
        u32 buttons = mouse.buttons;
        if (mouse.poll) mouse.poll(mouse.poll_ctx, delta_x, delta_y, wheel, buttons);
        mouse.new_x = 0;
        mouse.new_y = 0;
        const bool queued = kbc->push_aux_motion(delta_x, delta_y, wheel, static_cast<u8>(buttons & 7));
        return queued;
    }

    [[nodiscard]] bool timed() const { return kbc && hid.mouse.poll_until; }
    bool tick_until(u64 host_ns) {
        if (!kbc || !hid.mouse.poll_until) return false;
        JSM_MOUSE &mouse = hid.mouse;
        i32 delta_x = 0, delta_y = 0, wheel = 0;
        u32 buttons = mouse.buttons;
        mouse.poll_until(mouse.poll_ctx, host_ns, delta_x, delta_y, wheel, buttons);
        mouse.buttons = buttons;
        return kbc->push_aux_motion(delta_x, delta_y, wheel, static_cast<u8>(buttons & 7));
    }
};


void attach_gameport_joystick(void *device) {
    static_cast<gameport_joystick_device *>(device)->hid.connected = true;
}

void detach_gameport_joystick(void *device) {
    static_cast<gameport_joystick_device *>(device)->hid.connected = false;
}

gameport_sample sample_gameport_joystick(void *device) {
    return static_cast<gameport_joystick_device *>(device)->sample();
}

constexpr gameport_operations gameport_joystick_operations{
    .attach = attach_gameport_joystick,
    .detach = detach_gameport_joystick,
    .sample = sample_gameport_joystick,
};

}

void *create_at_keyboard(void *context, device_instance_id instance_id) {
    auto *keyboard = new at_keyboard_device;
    keyboard->hid.init(HID_KEYBOARD, false, false, true, true);
    keyboard->hid.keyboard.num_keys = static_cast<u32>(std::size(keymap));
    for (u32 index = 0; index < std::size(keymap); index++)
        keyboard->hid.keyboard.key_defs[index] = keymap[index].key;
    return keyboard;
}

void release_at_keyboard(void *context, void *device) {
    delete static_cast<at_keyboard_device *>(device);
}

void power_on_at_keyboard(void *device) {
    auto &keyboard = *static_cast<at_keyboard_device *>(device);
    keyboard.reset();
    keyboard.hid.enabled = true;
}

void power_off_at_keyboard(void *device) {
    auto &keyboard = *static_cast<at_keyboard_device *>(device);
    keyboard.hid.enabled = false;
    keyboard.reset();
}

attachment_endpoint_binding bind_at_keyboard_endpoint(void *device) {
    return {
        .object = device,
        .operations = &keyboard_operations,
    };
}

void *bind_at_keyboard_hid(void *device) {
    return &static_cast<at_keyboard_device *>(device)->hid;
}

void *create_serial_mouse(void *context, device_instance_id instance_id) {
    auto *mouse = new serial_mouse_device;
    mouse->hid.init(HID_MOUSE, false, false, true, true);
    return mouse;
}

void *create_ps2_mouse(void *, device_instance_id) {
    auto *mouse = new ps2_mouse_device;
    mouse->hid.init(HID_MOUSE, false, false, true, true);
    return mouse;
}

void release_ps2_mouse(void *, void *device) { delete static_cast<ps2_mouse_device *>(device); }

void power_on_ps2_mouse(void *device) {
    auto *mouse = static_cast<ps2_mouse_device *>(device);
    mouse->reset();
    mouse->hid.connected = true;
    mouse->hid.enabled = true;
}

void power_off_ps2_mouse(void *device) {
    auto *mouse = static_cast<ps2_mouse_device *>(device);
    mouse->hid.connected = false;
    mouse->hid.enabled = false;
}

void attach_ps2_mouse(void *device, KBC8042::core *kbc) {
    auto &mouse = *static_cast<ps2_mouse_device *>(device);
    mouse.kbc = kbc;
    mouse.hid.connected = true;
}

void detach_ps2_mouse(void *device) { static_cast<ps2_mouse_device *>(device)->detach(); }

bool tick_ps2_mouse(void *device) { return static_cast<ps2_mouse_device *>(device)->tick(); }
bool timed_ps2_mouse(void *device) { return static_cast<ps2_mouse_device *>(device)->timed(); }

bool tick_ps2_mouse_until(void *device, u64 host_ns) {
    return static_cast<ps2_mouse_device *>(device)->tick_until(host_ns);
}

constexpr ps2_mouse_operations ps2_mouse_ops{
    .attach = attach_ps2_mouse,
    .detach = detach_ps2_mouse,
    .tick = tick_ps2_mouse,
    .timed = timed_ps2_mouse,
    .tick_until = tick_ps2_mouse_until,
};

void *bind_ps2_mouse_hid(void *device) {
    return &static_cast<ps2_mouse_device *>(device)->hid;
}

attachment_endpoint_binding bind_ps2_mouse_endpoint(void *device) {
    return {.object = device, .operations = &ps2_mouse_ops};
}

void release_serial_mouse(void *context, void *device) {
    delete static_cast<serial_mouse_device *>(device);
}

void power_on_serial_mouse(void *device) {
    auto &mouse = *static_cast<serial_mouse_device *>(device);
    mouse.reset();
    mouse.hid.enabled = true;
}

void power_off_serial_mouse(void *device) {
    auto &mouse = *static_cast<serial_mouse_device *>(device);
    mouse.hid.enabled = false;
    mouse.reset();
}

attachment_endpoint_binding bind_serial_mouse_endpoint(void *device) {
    return {
        .object = device,
        .operations = &mouse_operations,
    };
}

void *bind_serial_mouse_hid(void *device) {
    return &static_cast<serial_mouse_device *>(device)->hid;
}

void *create_gameport_joystick(void *context, device_instance_id instance_id) {
    return new gameport_joystick_device;
}

void release_gameport_joystick(void *context, void *device) {
    delete static_cast<gameport_joystick_device *>(device);
}

void power_on_gameport_joystick(void *device) {
    auto &joystick = *static_cast<gameport_joystick_device *>(device);
    joystick.hid.enabled = joystick.hid.connected;
}

void power_off_gameport_joystick(void *device) {
    static_cast<gameport_joystick_device *>(device)->hid.enabled = false;
}

attachment_endpoint_binding bind_gameport_joystick_endpoint(void *device) {
    return {
        .object = device,
        .operations = &gameport_joystick_operations,
    };
}

void *bind_gameport_joystick_hid(void *device) {
    return &static_cast<gameport_joystick_device *>(device)->hid;
}

}
