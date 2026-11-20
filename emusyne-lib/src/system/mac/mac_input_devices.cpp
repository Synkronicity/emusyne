#include <iterator>

#include "component/misc/apple_adb/apple_adb.h"
#include "system/mac/mac_device_interfaces.h"

#include "system/mac/mac_input_devices.h"

namespace mac_device
{

namespace
{

constexpr JKEYS keyboard_keys[]{
    JK_1, JK_2, JK_3, JK_4, JK_5, JK_6, JK_7, JK_8, JK_9, JK_0,
    JK_A, JK_B, JK_C, JK_D, JK_E, JK_F, JK_G, JK_H, JK_I, JK_J,
    JK_K, JK_L, JK_M, JK_N, JK_O, JK_P, JK_Q, JK_R, JK_S, JK_T,
    JK_U, JK_V, JK_W, JK_X, JK_Y, JK_Z, JK_ENTER, JK_CAPS, JK_SHIFT,
    JK_TAB, JK_TILDE, JK_MINUS, JK_EQUALS, JK_BACKSPACE, JK_OPTION, JK_CMD, JK_RSHIFT,
    JK_DOT, JK_SLASH_FW, JK_APOSTROPHE, JK_UP, JK_DOWN, JK_LEFT, JK_RIGHT,
    JK_SQUARE_BRACKET_LEFT, JK_SQUARE_BRACKET_RIGHT, JK_COMMA, JK_SEMICOLON,
    JK_NUM1, JK_NUM2, JK_NUM3, JK_NUM4, JK_NUM5, JK_NUM6, JK_NUM7, JK_NUM8,
    JK_NUM9, JK_NUM0, JK_NUM_ENTER, JK_NUM_DOT, JK_NUM_PLUS, JK_NUM_MINUS,
    JK_NUM_DIVIDE, JK_NUM_STAR, JK_NUM_LOCK, JK_NUM_CLEAR,
};

struct m0110_keyboard_device {
    physical_io_device hid{};
    u8 queue[32]{};
    u8 head{};
    u8 tail{};
    u8 count{};
    u32 previous_state[100]{};

    void clear_protocol_state() {
        head = 0;
        tail = 0;
        count = 0;
        for (u32 &state : previous_state) state = 0;
    }

    void latch_input() {
        JSM_KEYBOARD &keyboard = hid.keyboard;
        for (u32 index = 0; index < keyboard.num_keys && index < std::size(previous_state); index++) {
            const u32 state = keyboard.key_states[index];
            if (state == previous_state[index]) continue;
            previous_state[index] = state;
            const i32 scancode = m0110_scancode(keyboard.key_defs[index]);
            if (scancode < 0 || count >= std::size(queue)) continue;
            queue[tail] = static_cast<u8>(state ? scancode : 0x80 | scancode);
            tail = static_cast<u8>((tail + 1) % std::size(queue));
            count++;
        }
    }

    u8 command(u8 value) {
        latch_input();
        switch (value) {
            case 0x10:
            case 0x14: {
                if (!count) return 0x7B;
                const u8 result = queue[head];
                head = static_cast<u8>((head + 1) % std::size(queue));
                count--;
                return result;
            }
            case 0x16: return 0x03;
            case 0x36: return 0x7D;
            default: return 0x7B;
        }
    }
};

struct classic_mouse_device {
    physical_io_device hid{};
};

struct adb_keyboard_device {
    physical_io_device hid{};
    u8 address{2};
    u8 handler{2};
    u8 queue[32]{};
    u8 head{};
    u8 tail{};
    u8 count{};
    u32 previous_state[100]{};
    bool first_poll{true};
    bool shift_held{};

    void reset() {
        address = 2;
        handler = 2;
        head = 0;
        tail = 0;
        count = 0;
        first_poll = true;
        shift_held = false;
        for (u32 &state : previous_state) state = 0;
    }

    void flush() {
        head = 0;
        tail = 0;
        count = 0;
    }

    void latch_input() {
        JSM_KEYBOARD &keyboard = hid.keyboard;
        shift_held = false;
        for (u32 index = 0; index < keyboard.num_keys && index < std::size(previous_state); index++) {
            const u32 state = keyboard.key_states[index];
            const JKEYS key = keyboard.key_defs[index];
            if ((key == JK_SHIFT || key == JK_RSHIFT) && state) shift_held = true;
            if (state == previous_state[index]) continue;
            previous_state[index] = state;
            const u8 scancode = adb_scancode(key);
            if (scancode == 0xFF || count >= std::size(queue)) continue;
            queue[tail] = static_cast<u8>(state ? scancode : scancode | 0x80);
            tail = static_cast<u8>((tail + 1) % std::size(queue));
            count++;
        }
    }

    u8 talk(u8 reg, u8 *data, u8 capacity) {
        latch_input();
        if (capacity < 2) return 0;
        if (reg == 0) {
            if (count) {
                first_poll = false;
                data[0] = queue[head];
                head = static_cast<u8>((head + 1) % std::size(queue));
                count--;
                data[1] = 0xFF;
                if (count) {
                    data[1] = queue[head];
                    head = static_cast<u8>((head + 1) % std::size(queue));
                    count--;
                }
                return 2;
            }
            if (first_poll) {
                first_poll = false;
                data[0] = 0xFF;
                data[1] = 0xFF;
                return 2;
            }
        }
        if (reg == 2) {
            data[0] = shift_held ? 0xFB : 0xFF;
            data[1] = 0xFF;
            return 2;
        }
        if (reg == 3) {
            data[0] = static_cast<u8>(0x60 | address);
            data[1] = handler;
            return 2;
        }
        return 0;
    }

    void listen(u8 reg, const u8 *data, u8 size) {
        if (reg != 3 || size < 2) return;
        const u8 new_address = static_cast<u8>(data[0] & 0x0F);
        if (data[1] == 0xFE) {
            address = new_address;
            handler = static_cast<u8>((handler & 0xF0) | new_address);
        } else if (data[1] == 0) {
            handler = static_cast<u8>(data[0] & 0x7F);
            address = new_address;
        }
    }

    static u8 adb_scancode(JKEYS key) {
        switch (key) {
            case JK_A: return 0x00; case JK_S: return 0x01; case JK_D: return 0x02; case JK_F: return 0x03;
            case JK_H: return 0x04; case JK_G: return 0x05; case JK_Z: return 0x06; case JK_X: return 0x07;
            case JK_C: return 0x08; case JK_V: return 0x09; case JK_B: return 0x0B; case JK_Q: return 0x0C;
            case JK_W: return 0x0D; case JK_E: return 0x0E; case JK_R: return 0x0F; case JK_Y: return 0x10;
            case JK_T: return 0x11; case JK_1: return 0x12; case JK_2: return 0x13; case JK_3: return 0x14;
            case JK_4: return 0x15; case JK_6: return 0x16; case JK_5: return 0x17; case JK_EQUALS: return 0x18;
            case JK_9: return 0x19; case JK_7: return 0x1A; case JK_MINUS: return 0x1B; case JK_8: return 0x1C;
            case JK_0: return 0x1D; case JK_SQUARE_BRACKET_RIGHT: return 0x1E; case JK_O: return 0x1F;
            case JK_U: return 0x20; case JK_SQUARE_BRACKET_LEFT: return 0x21; case JK_I: return 0x22;
            case JK_P: return 0x23; case JK_ENTER: return 0x24; case JK_L: return 0x25; case JK_J: return 0x26;
            case JK_APOSTROPHE: return 0x27; case JK_K: return 0x28; case JK_SEMICOLON: return 0x29;
            case JK_COMMA: return 0x2B; case JK_SLASH_FW: return 0x2C; case JK_N: return 0x2D;
            case JK_M: return 0x2E; case JK_DOT: return 0x2F; case JK_TAB: return 0x30; case JK_SPACE: return 0x31;
            case JK_TILDE: return 0x32; case JK_BACKSPACE: return 0x33; case JK_ESC: return 0x35;
            case JK_CTRL: return 0x36; case JK_CMD: return 0x37; case JK_SHIFT: return 0x38;
            case JK_RSHIFT: return 0x38; case JK_CAPS: return 0x39; case JK_OPTION: return 0x3A;
            case JK_LEFT: return 0x3B; case JK_RIGHT: return 0x3C; case JK_DOWN: return 0x3D; case JK_UP: return 0x3E;
            case JK_NUM_DOT: return 0x41; case JK_NUM_STAR: return 0x43; case JK_NUM_PLUS: return 0x45;
            case JK_NUM_CLEAR: case JK_NUM_LOCK: return 0x47; case JK_NUM_DIVIDE: return 0x4B;
            case JK_NUM_ENTER: return 0x4C; case JK_NUM_MINUS: return 0x4E; case JK_NUM0: return 0x52;
            case JK_NUM1: return 0x53; case JK_NUM2: return 0x54; case JK_NUM3: return 0x55;
            case JK_NUM4: return 0x56; case JK_NUM5: return 0x57; case JK_NUM6: return 0x58;
            case JK_NUM7: return 0x59; case JK_NUM8: return 0x5B; case JK_NUM9: return 0x5C;
            default: return 0xFF;
        }
    }
};

struct adb_mouse_device {
    physical_io_device hid{};
    u8 address{3};
    u8 handler{1};
    i32 delta_x{};
    i32 delta_y{};
    bool button_down{};
    bool last_reported_button{};
    bool first_poll{true};

    void reset() {
        address = 3;
        handler = 1;
        delta_x = 0;
        delta_y = 0;
        button_down = false;
        last_reported_button = false;
        first_poll = true;
    }

    void flush() {
        delta_x = 0;
        delta_y = 0;
    }

    void latch_input() {
        const JSM_MOUSE &mouse = hid.mouse;
        if (mouse.abs.valid) {
            button_down = mouse.abs.down;
            return;
        }
        if (mouse.poll) {
            i32 x{};
            i32 y{};
            i32 wheel{};
            u32 buttons{};
            mouse.poll(mouse.poll_ctx, x, y, wheel, buttons);
            delta_x += x;
            delta_y += y;
            button_down = buttons & 1;
        }
    }

    bool service_request() {
        latch_input();
        return delta_x || delta_y || button_down != last_reported_button || first_poll;
    }

    u8 talk(u8 reg, u8 *data, u8 capacity) {
        latch_input();
        if (capacity < 2) return 0;
        if (reg == 0) {
            i32 x = delta_x;
            i32 y = delta_y;
            if (x > 63) x = 63;
            if (x < -63) x = -63;
            if (y > 63) y = 63;
            if (y < -63) y = -63;
            if (!x && !y && button_down == last_reported_button && !first_poll) return 0;
            delta_x -= x;
            delta_y -= y;
            first_poll = false;
            last_reported_button = button_down;
            data[0] = static_cast<u8>((button_down ? 0 : 0x80) | (y & 0x7F));
            data[1] = static_cast<u8>(0x80 | (x & 0x7F));
            return 2;
        }
        if (reg == 3) {
            data[0] = static_cast<u8>(0x60 | address);
            data[1] = handler;
            return 2;
        }
        return 0;
    }

    void listen(u8 reg, const u8 *data, u8 size) {
        if (reg != 3 || size < 2) return;
        const u8 new_address = static_cast<u8>(data[0] & 0x0F);
        if (data[1] == 0xFE) {
            address = new_address;
            handler = static_cast<u8>((handler & 0xF0) | new_address);
        } else if (data[1] == 0) {
            handler = static_cast<u8>(data[0] & 0x7F);
            address = new_address;
        }
    }
};

void attach_m0110_keyboard(void *device) {
    static_cast<m0110_keyboard_device *>(device)->hid.connected = true;
}

void detach_m0110_keyboard(void *device) {
    static_cast<m0110_keyboard_device *>(device)->hid.connected = false;
}

u8 command_m0110_keyboard(void *device, u8 value) {
    return static_cast<m0110_keyboard_device *>(device)->command(value);
}

constexpr m0110_keyboard_operations m0110_operations{
    .attach = attach_m0110_keyboard,
    .detach = detach_m0110_keyboard,
    .command = command_m0110_keyboard,
};

void attach_classic_mouse(void *device) {
    static_cast<classic_mouse_device *>(device)->hid.connected = true;
}

void detach_classic_mouse(void *device) {
    static_cast<classic_mouse_device *>(device)->hid.connected = false;
}

mouse_sample sample_classic_mouse(void *device) {
    const JSM_MOUSE &mouse = static_cast<classic_mouse_device *>(device)->hid.mouse;
    return {
        .x = mouse.abs.x,
        .y = mouse.abs.y,
        .valid = mouse.abs.valid,
        .button_down = mouse.abs.down != 0,
    };
}

constexpr classic_mouse_operations classic_mouse_protocol{
    .attach = attach_classic_mouse,
    .detach = detach_classic_mouse,
    .sample = sample_classic_mouse,
};

void attach_adb_keyboard(void *device) {
    static_cast<adb_keyboard_device *>(device)->hid.connected = true;
}

void detach_adb_keyboard(void *device) {
    static_cast<adb_keyboard_device *>(device)->hid.connected = false;
}

void reset_adb_keyboard(void *device) {
    static_cast<adb_keyboard_device *>(device)->reset();
}

void flush_adb_keyboard(void *device) {
    static_cast<adb_keyboard_device *>(device)->flush();
}

u8 address_adb_keyboard(void *device) {
    return static_cast<adb_keyboard_device *>(device)->address;
}

bool service_request_adb_keyboard(void *device) {
    auto &keyboard = *static_cast<adb_keyboard_device *>(device);
    keyboard.latch_input();
    return keyboard.count || keyboard.first_poll;
}

u8 talk_adb_keyboard(void *device, u8 reg, u8 *data, u8 capacity) {
    return static_cast<adb_keyboard_device *>(device)->talk(reg, data, capacity);
}

void listen_adb_keyboard(void *device, u8 reg, const u8 *data, u8 size) {
    static_cast<adb_keyboard_device *>(device)->listen(reg, data, size);
}

constexpr APPLE_ADB::device_operations adb_keyboard_protocol{
    .attach = attach_adb_keyboard,
    .detach = detach_adb_keyboard,
    .send_reset = reset_adb_keyboard,
    .flush = flush_adb_keyboard,
    .address = address_adb_keyboard,
    .service_request = service_request_adb_keyboard,
    .talk = talk_adb_keyboard,
    .listen = listen_adb_keyboard,
};

void attach_adb_mouse(void *device) {
    static_cast<adb_mouse_device *>(device)->hid.connected = true;
}

void detach_adb_mouse(void *device) {
    static_cast<adb_mouse_device *>(device)->hid.connected = false;
}

void reset_adb_mouse(void *device) {
    static_cast<adb_mouse_device *>(device)->reset();
}

void flush_adb_mouse(void *device) {
    static_cast<adb_mouse_device *>(device)->flush();
}

u8 address_adb_mouse(void *device) {
    return static_cast<adb_mouse_device *>(device)->address;
}

bool service_request_adb_mouse(void *device) {
    return static_cast<adb_mouse_device *>(device)->service_request();
}

u8 talk_adb_mouse(void *device, u8 reg, u8 *data, u8 capacity) {
    return static_cast<adb_mouse_device *>(device)->talk(reg, data, capacity);
}

void listen_adb_mouse(void *device, u8 reg, const u8 *data, u8 size) {
    static_cast<adb_mouse_device *>(device)->listen(reg, data, size);
}

bool absolute_position_adb_mouse(void *device, i32 &x, i32 &y) {
    const JSM_MOUSE &mouse = static_cast<adb_mouse_device *>(device)->hid.mouse;
    if (!mouse.abs.valid) return false;
    x = mouse.abs.x;
    y = mouse.abs.y;
    return true;
}

constexpr APPLE_ADB::device_operations adb_mouse_protocol{
    .attach = attach_adb_mouse,
    .detach = detach_adb_mouse,
    .send_reset = reset_adb_mouse,
    .flush = flush_adb_mouse,
    .address = address_adb_mouse,
    .service_request = service_request_adb_mouse,
    .talk = talk_adb_mouse,
    .listen = listen_adb_mouse,
    .absolute_position = absolute_position_adb_mouse,
};

}

void initialize_keyboard(JSM_KEYBOARD &keyboard) {
    keyboard.num_keys = static_cast<u32>(std::size(keyboard_keys));
    for (u32 index = 0; index < keyboard.num_keys; index++) keyboard.key_defs[index] = keyboard_keys[index];
}

i32 m0110_scancode(JKEYS key) {
    switch (key) {
        case JK_1: return 0x25; case JK_2: return 0x27; case JK_3: return 0x29;
        case JK_4: return 0x2B; case JK_5: return 0x2F; case JK_6: return 0x2D;
        case JK_7: return 0x35; case JK_8: return 0x39; case JK_9: return 0x33;
        case JK_0: return 0x3B;
        case JK_A: return 0x01; case JK_B: return 0x17; case JK_C: return 0x11;
        case JK_D: return 0x05; case JK_E: return 0x1D; case JK_F: return 0x07;
        case JK_G: return 0x0B; case JK_H: return 0x09; case JK_I: return 0x45;
        case JK_J: return 0x4D; case JK_K: return 0x51; case JK_L: return 0x4B;
        case JK_M: return 0x5D; case JK_N: return 0x5B; case JK_O: return 0x3F;
        case JK_P: return 0x47; case JK_Q: return 0x19; case JK_R: return 0x1F;
        case JK_S: return 0x03; case JK_T: return 0x23; case JK_U: return 0x41;
        case JK_V: return 0x13; case JK_W: return 0x1B; case JK_X: return 0x0F;
        case JK_Y: return 0x21; case JK_Z: return 0x0D;
        case JK_ENTER: return 0x49;
        case JK_CAPS: return 0x73;
        case JK_SHIFT:
        case JK_RSHIFT: return 0x71;
        case JK_TAB: return 0x61;
        case JK_TILDE: return 0x65;
        case JK_MINUS: return 0x37;
        case JK_EQUALS: return 0x31;
        case JK_BACKSPACE: return 0x67;
        case JK_OPTION: return 0x75;
        case JK_CMD: return 0x6F;
        case JK_DOT: return 0x5F;
        case JK_SLASH_FW: return 0x59;
        case JK_APOSTROPHE: return 0x4F;
        case JK_SQUARE_BRACKET_LEFT: return 0x43;
        case JK_SQUARE_BRACKET_RIGHT: return 0x3D;
        case JK_COMMA: return 0x57;
        case JK_SEMICOLON: return 0x53;
        default: return -1;
    }
}

void *create_m0110_keyboard(void *context, device_instance_id instance_id) {
    auto *keyboard = new m0110_keyboard_device;
    keyboard->hid.init(HID_KEYBOARD, false, false, true, true);
    initialize_keyboard(keyboard->hid.keyboard);
    return keyboard;
}

void release_m0110_keyboard(void *context, void *device) {
    delete static_cast<m0110_keyboard_device *>(device);
}

void power_on_m0110_keyboard(void *device) {
    auto &keyboard = *static_cast<m0110_keyboard_device *>(device);
    keyboard.clear_protocol_state();
    keyboard.hid.enabled = true;
}

void power_off_m0110_keyboard(void *device) {
    auto &keyboard = *static_cast<m0110_keyboard_device *>(device);
    keyboard.hid.enabled = false;
    keyboard.clear_protocol_state();
}

attachment_endpoint_binding bind_m0110_keyboard_endpoint(void *device) {
    return {
        .object = device,
        .operations = &m0110_operations,
    };
}

void *bind_m0110_keyboard_hid(void *device) {
    return &static_cast<m0110_keyboard_device *>(device)->hid;
}

void *create_classic_mouse(void *context, device_instance_id instance_id) {
    auto *mouse = new classic_mouse_device;
    mouse->hid.init(HID_MOUSE, false, false, true, false);
    return mouse;
}

void release_classic_mouse(void *context, void *device) {
    delete static_cast<classic_mouse_device *>(device);
}

void power_on_classic_mouse(void *device) {
    static_cast<classic_mouse_device *>(device)->hid.enabled = true;
}

void power_off_classic_mouse(void *device) {
    static_cast<classic_mouse_device *>(device)->hid.enabled = false;
}

attachment_endpoint_binding bind_classic_mouse_endpoint(void *device) {
    return {
        .object = device,
        .operations = &classic_mouse_protocol,
    };
}

void *bind_classic_mouse_hid(void *device) {
    return &static_cast<classic_mouse_device *>(device)->hid;
}

void *create_adb_keyboard(void *context, device_instance_id instance_id) {
    auto *keyboard = new adb_keyboard_device;
    keyboard->hid.init(HID_KEYBOARD, false, false, true, true);
    initialize_keyboard(keyboard->hid.keyboard);
    return keyboard;
}

void release_adb_keyboard(void *context, void *device) {
    delete static_cast<adb_keyboard_device *>(device);
}

void power_on_adb_keyboard(void *device) {
    auto &keyboard = *static_cast<adb_keyboard_device *>(device);
    keyboard.reset();
    keyboard.hid.enabled = true;
}

void power_off_adb_keyboard(void *device) {
    auto &keyboard = *static_cast<adb_keyboard_device *>(device);
    keyboard.hid.enabled = false;
    keyboard.reset();
}

attachment_endpoint_binding bind_adb_keyboard_endpoint(void *device) {
    return {
        .object = device,
        .operations = &adb_keyboard_protocol,
    };
}

void *bind_adb_keyboard_hid(void *device) {
    return &static_cast<adb_keyboard_device *>(device)->hid;
}

void *create_adb_mouse(void *context, device_instance_id instance_id) {
    auto *mouse = new adb_mouse_device;
    mouse->hid.init(HID_MOUSE, false, false, true, false);
    return mouse;
}

void release_adb_mouse(void *context, void *device) {
    delete static_cast<adb_mouse_device *>(device);
}

void power_on_adb_mouse(void *device) {
    auto &mouse = *static_cast<adb_mouse_device *>(device);
    mouse.reset();
    mouse.hid.enabled = true;
}

void power_off_adb_mouse(void *device) {
    auto &mouse = *static_cast<adb_mouse_device *>(device);
    mouse.hid.enabled = false;
    mouse.reset();
}

attachment_endpoint_binding bind_adb_mouse_endpoint(void *device) {
    return {
        .object = device,
        .operations = &adb_mouse_protocol,
    };
}

void *bind_adb_mouse_hid(void *device) {
    return &static_cast<adb_mouse_device *>(device)->hid;
}

}
