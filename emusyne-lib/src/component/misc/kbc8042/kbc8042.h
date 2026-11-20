#pragma once

#include "helpers/int.h"

namespace KBC8042 {

// AT keyboard controller, ports 60h/64h.
struct core {
    // A PS/2 device clocks each byte's 11 bits (start, 8 data, parity, stop) at 10-16.7 kHz; at
    // 11 kHz a byte takes 1 ms, whatever the CPU's clock. A byte written to a device answers
    // after two: the command's trip out and the reply's trip back.
    static constexpr u64 PS2_CLOCK_HZ = 11'000;
    static constexpr u64 PS2_BYTE_NS = 11 * 1'000'000'000ull / PS2_CLOCK_HZ;

    u8 obuf{};
    bool obuf_full{};
    bool obuf_aux{}; // status bit 5: output byte came from the auxiliary (PS/2 mouse) port
    u8 command{};
    bool want_param{};
    bool aux_next{}; // D4: next port-60 byte goes to the auxiliary device
    bool wrote_device{};
    bool aux_expect_param{};
    u8 aux_command{};
    u8 aux_rates[3]{};
    bool aux_wheel_mode{}; // ID 3, four-byte packets with a Z delta
    bool aux_enabled{};
    bool last_pump_aux{};
    u8 last_aux_buttons{};
    bool keyboard_enabled{true};
    bool keyboard_expect_param{};
    bool host_extended{};
    u8 keyboard_command{};
    u8 keyboard_scancode_set{2};
    u8 ccb{0x45}; // controller command byte: xlat on, kbd irq on
    u8 controller_mode{1}; // CA/CB bit 0: PS/2 interface (keyboard plus auxiliary port)
    bool a20{true};
    bool cpu_reset_request{};
    u8 queue[64]{};
    bool queue_aux[64]{};
    u32 q_head{}, q_tail{};
    bool power_on_bat_pending{true};
    bool power_on_bat_cancelled{};
    bool queue_power_on_bat[64]{};

    void reset() {
        obuf_full = false;
        obuf_aux = false;
        want_param = false;
        aux_next = false;
        wrote_device = false;
        aux_expect_param = false;
        aux_command = 0;
        aux_rates[0] = aux_rates[1] = aux_rates[2] = 0;
        aux_wheel_mode = false;
        aux_enabled = false;
        last_pump_aux = false;
        last_aux_buttons = 0;
        keyboard_enabled = true;
        keyboard_expect_param = false;
        host_extended = false;
        keyboard_command = 0;
        keyboard_scancode_set = 2;
        ccb = 0x45;
        controller_mode = 1;
        a20 = true;
        cpu_reset_request = false;
        q_head = q_tail = 0;
        power_on_bat_pending = true;
        power_on_bat_cancelled = false;
    }

    bool deliver_power_on_bat() {
        if (!power_on_bat_pending) return false;
        power_on_bat_pending = false;
        const u32 old_tail = q_tail;
        push_scancode(0xAA);
        if (q_tail == old_tail) return false;
        queue_power_on_bat[old_tail] = true;
        return true;
    }

    void push_scancode(u8 code) {
        u32 next = (q_tail + 1) & 63;
        if (next != q_head) {
            queue[q_tail] = code;
            queue_aux[q_tail] = false;
            queue_power_on_bat[q_tail] = false;
            q_tail = next;
        }
    }

    static u8 set2_scancode(u8 set1, bool extended) {
        if (extended) {
            switch (set1) {
                case 0x1C: return 0x5A; // keypad Enter
                case 0x35: return 0x4A; // keypad /
                case 0x48: return 0x75; // up
                case 0x50: return 0x72; // down
                case 0x4B: return 0x6B; // left
                case 0x4D: return 0x74; // right
                case 0x49: return 0x7D; // page up
                case 0x51: return 0x7A; // page down
                case 0x53: return 0x71; // delete
                default: return 0;
            }
        }
        static constexpr u8 map[]{
            0x00, 0x76, 0x16, 0x1E, 0x26, 0x25, 0x2E, 0x36,
            0x3D, 0x3E, 0x46, 0x45, 0x4E, 0x55, 0x66, 0x0D,
            0x15, 0x1D, 0x24, 0x2D, 0x2C, 0x35, 0x3C, 0x43,
            0x44, 0x4D, 0x54, 0x5B, 0x5A, 0x14, 0x1C, 0x1B,
            0x23, 0x2B, 0x34, 0x33, 0x3B, 0x42, 0x4B, 0x4C,
            0x52, 0x0E, 0x12, 0x5D, 0x1A, 0x22, 0x21, 0x2A,
            0x32, 0x31, 0x3A, 0x41, 0x49, 0x4A, 0x59, 0x7C,
            0x11, 0x29, 0x58, 0x05, 0x06, 0x04, 0x0C, 0x03,
            0x0B, 0x83, 0x0A, 0x01, 0x09, 0x77, 0x7E, 0x6C,
            0x75, 0x7D, 0x7B, 0x6B, 0x73, 0x74, 0x79, 0x69,
            0x72, 0x7A, 0x70, 0x71,
        };
        return set1 < sizeof map ? map[set1] : 0;
    }

    // The 8042 translation bit converts the keyboard's native set 2 to set 1. Protected-mode
    // keyboard drivers can disable translation.
    void push_host_scancode(u8 code) {
        if (!keyboard_enabled || (ccb & 0x10)) return;
        if (code == 0xE0) {
            host_extended = true;
            return;
        }
        if ((ccb & 0x40) || keyboard_scancode_set == 1) {
            if (host_extended) push_scancode(0xE0);
            push_scancode(code);
        } else {
            const bool released = (code & 0x80) != 0;
            const u8 translated = set2_scancode(code & 0x7F, host_extended);
            if (translated) {
                if (host_extended) push_scancode(0xE0);
                if (released) push_scancode(0xF0);
                push_scancode(translated);
            }
        }
        host_extended = false;
    }

    void push_reply(u8 val) {
        obuf = val;
        obuf_full = true;
        obuf_aux = false;
    }

    // Report movement as a standard 3-byte PS/2 packet.
    //
    //   byte 0: YV XV YS XS 1 M R L     (V = overflow, S = sign)
    //   byte 1: X delta, two's complement, sign carried in byte 0
    //   byte 2: Y delta, same, but positive is up
    //
    // Silent until the guest enables reporting with F4, which is what a real mouse does: the
    // driver identifies the device first and only then asks it to start streaming.
    bool push_aux_motion(i32 dx, i32 dy, i32 wheel, u8 buttons) {
        // CCB bit 5 inhibits the auxiliary clock line: a disabled port can't deliver, no matter
        // what streaming mode the mouse itself is in. POST disables the port in its command byte
        // before testing the keyboard, expecting the stream to stop.
        if (!aux_enabled || (ccb & 0x20)) return false;
        if (!aux_wheel_mode) wheel = 0; // a plain mouse has no Z axis to report
        if (dx == 0 && dy == 0 && wheel == 0 && buttons == last_aux_buttons) return false;
        last_aux_buttons = buttons;

        const bool ox = dx > 255 || dx < -256;
        const bool oy = dy > 255 || dy < -256;
        i32 sx = dx < -256 ? -256 : (dx > 255 ? 255 : dx);
        i32 sy = dy < -256 ? -256 : (dy > 255 ? 255 : dy);
        sy = -sy; // screen-down is negative on the wire

        u8 b0 = static_cast<u8>(0x08 | (buttons & 7));
        if (sx < 0) b0 |= 0x10;
        if (sy < 0) b0 |= 0x20;
        if (ox) b0 |= 0x40;
        if (oy) b0 |= 0x80;
        push_aux_reply(b0);
        push_aux_reply(static_cast<u8>(sx & 0xFF));
        push_aux_reply(static_cast<u8>(sy & 0xFF));
        if (aux_wheel_mode) {
            // Fourth byte: Z delta, two's complement, positive = wheel rolled toward the user.
            i32 z = -wheel;
            if (z < -8) z = -8; else if (z > 7) z = 7;
            push_aux_reply(static_cast<u8>(z & 0xFF));
        }
        return true;
    }

    void push_aux_reply(u8 val) {
        u32 next = (q_tail + 1) & 63;
        if (next != q_head) {
            queue[q_tail] = val;
            queue_aux[q_tail] = true;
            queue_power_on_bat[q_tail] = false;
            q_tail = next;
        }
    }

    bool pump() {
        if (obuf_full || q_head == q_tail) return false;
        while (q_head != q_tail && queue_power_on_bat[q_head] && power_on_bat_cancelled)
            q_head = (q_head + 1) & 63;
        if (q_head == q_tail) return false;
        obuf = queue[q_head];
        obuf_aux = queue_aux[q_head];
        q_head = (q_head + 1) & 63;
        obuf_full = true;
        last_pump_aux = obuf_aux;
        return (ccb & (obuf_aux ? 2 : 1)) != 0;
    }

    [[nodiscard]] u8 status() const {
        // bit0 obuf full, bit1 ibuf full, bit2 sys flag, bit4 unlocked, bit5 auxiliary-byte source
        return (obuf_full ? 1 : 0) | (obuf_full && obuf_aux ? 0x20 : 0) |
               0x14 | ((ccb & 4) ? 4 : 0);
    }

    u8 read_data() {
        obuf_full = false;
        obuf_aux = false;
        return obuf;
    }

    void write_command(u8 val) { // port 64h
        want_param = false;
        // A command byte cancels any pending D4: the redirect applies to the very next data byte.
        if (val != 0xD4) aux_next = false;
        switch (val) {
            case 0x20: push_reply(ccb); break;
            case 0x60: command = val; want_param = true; break;
            case 0xA1: push_reply(0x00); break; // MultiKey: firmware version query
            case 0xA7: ccb |= 0x20; break; // disable auxiliary port
            case 0xA8: ccb &= ~0x20; break; // enable auxiliary port
            case 0xA9: push_reply(0x00); break; // auxiliary interface test: ok
            case 0xAA: // self-test reinitializes the controller: without dropping the queue here, a
                       // mouse packets ahead of its expected replies: the BIOS gives up on the
                       // keyboard. Device-level state, a20 and the mouse's F4 mode, is not the
                       // controller's and survives, as on the real part.
                q_head = q_tail = 0;
                want_param = false;
                aux_next = false;
                aux_expect_param = false;
                keyboard_expect_param = false;
                host_extended = false;
                push_reply(0x55);
                break;
            case 0xAB: push_reply(0x00); break; // interface test: ok
            case 0xAD: ccb |= 0x10; break; // disable kbd
            case 0xAE: ccb &= ~0x10; break; // enable kbd
            case 0xC0: push_reply(0xFF); break; // read input port
            case 0xCA: push_reply(controller_mode); break; // read AT/PS/2 controller mode
            case 0xCB: command = val; want_param = true; break; // write controller mode
            case 0xD0: push_reply(a20 ? 0x02 : 0x00); break; // read output port
            case 0xD1: command = val; want_param = true; break;
            case 0xD2: command = val; want_param = true; break; // inject keyboard output byte
            case 0xD3: command = val; want_param = true; break; // write auxiliary output buffer
            case 0xD4: aux_next = true; break; // write auxiliary device
            case 0xF0: // FE-FF pulse output lines: bit0 low = CPU reset
            case 0xFE:
                cpu_reset_request = true;
                break;
            default:
                if (val >= 0xF0) cpu_reset_request = (val & 1) == 0;
                break;
        }
    }

    void write_data(u8 val) { // port 60h
        wrote_device = !want_param;
        if (want_param) {
            want_param = false;
            if (command == 0x60) ccb = val;
            else if (command == 0xCB) controller_mode = val;
            else if (command == 0xD1) {
                a20 = (val & 2) != 0;
                if (!(val & 1)) cpu_reset_request = true;
            } else if (command == 0xD2) push_scancode(val);
            else if (command == 0xD3) push_aux_reply(val);
            return;
        }
        if (aux_next) {
            aux_next = false;
            if (aux_expect_param) {
                aux_expect_param = false;
                // The IntelliMouse knock: sample rates 200, 100, 80 in a row. A wheel mouse
                // remembers the sequence and answers the next identify with ID 3.
                if (aux_command == 0xF3) {
                    aux_rates[0] = aux_rates[1];
                    aux_rates[1] = aux_rates[2];
                    aux_rates[2] = val;
                    if (aux_rates[0] == 200 && aux_rates[1] == 100 && aux_rates[2] == 80)
                        aux_wheel_mode = true;
                }
                push_aux_reply(0xFA);
                return;
            }
            switch (val) {
                case 0xFF: // reset: ACK, BAT success, standard two-button mouse ID
                    aux_enabled = false;
                    aux_wheel_mode = false;
                    aux_rates[0] = aux_rates[1] = aux_rates[2] = 0;
                    push_aux_reply(0xFA); push_aux_reply(0xAA); push_aux_reply(0x00);
                    break;
                case 0xF2: // identify: 3 once the knock has been played, plain mouse otherwise
                    push_aux_reply(0xFA);
                    push_aux_reply(aux_wheel_mode ? 0x03 : 0x00);
                    break;
                case 0xF3: case 0xE8: // sample rate / resolution; one parameter follows
                    push_aux_reply(0xFA);
                    aux_command = val;
                    aux_expect_param = true;
                    break;
                case 0xF4: aux_enabled = true; push_aux_reply(0xFA); break;
                case 0xF5: case 0xF6: aux_enabled = false; push_aux_reply(0xFA); break;
                case 0xE9: // status: ACK, buttons/scaling, resolution, sample rate
                    push_aux_reply(0xFA); push_aux_reply(aux_enabled ? 0x20 : 0x00);
                    push_aux_reply(0x02); push_aux_reply(100);
                    break;
                case 0xEB: // read one zero-motion packet
                    push_aux_reply(0xFA); push_aux_reply(0x08);
                    push_aux_reply(0x00); push_aux_reply(0x00);
                    break;
                default: push_aux_reply(0xFA); break;
            }
            return;
        }
        // device-sourced bytes, ACK/ID/BAT, arrive with IRQ1: the BIOS waits for them interrupt-driven.
        if (keyboard_expect_param) {
            keyboard_expect_param = false;
            if (keyboard_command == 0xF0) {
                push_scancode(0xFA);
                if (val == 0)
                    push_scancode(keyboard_scancode_set);
                else if (val <= 3)
                    keyboard_scancode_set = val;
            } else
                push_scancode(0xFA); // LED and typematic parameters
            return;
        }
        switch (val) {
            case 0xFF:
                power_on_bat_pending = false;
                power_on_bat_cancelled = true;
                keyboard_enabled = true;
                keyboard_scancode_set = 2;
                push_scancode(0xFA); push_scancode(0xAA);
                break;
            case 0xED: case 0xF0: case 0xF3:
                keyboard_command = val;
                keyboard_expect_param = true;
                push_scancode(0xFA);
                break;
            case 0xF2: push_scancode(0xFA); push_scancode(0xAB); push_scancode(0x83); break; // ID
            case 0xF4: keyboard_enabled = true; push_scancode(0xFA); break;
            case 0xF5: keyboard_enabled = false; push_scancode(0xFA); break;
            case 0xF6:
                keyboard_enabled = true;
                keyboard_scancode_set = 2;
                push_scancode(0xFA);
                break;
            case 0xEE: push_scancode(0xEE); break;
            default: push_scancode(0xFA); break;
        }
    }
};

} // namespace KBC8042
