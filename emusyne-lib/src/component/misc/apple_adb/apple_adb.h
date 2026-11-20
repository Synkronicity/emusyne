// VIA port B bits 4/5 carry a four-state handshake: 0 = the Mac is sending a command, 1/2 =
// even/odd data byte, 3 = idle. PB3 is the transceiver's interrupt, active low, and bytes move
// through the VIA's shift register.
//
//   classic, Mac SE, Mac II: passive. The Mac initiates every transaction.
//   modem, Quadra: autonomous. It autopolls devices while the host is idle and announces
//                  results by clocking the command byte back through the SR, the "doorbell",
//                  which is what wakes the ADB Manager.

#pragma once

#include "helpers/int.h"
#include <cstdio>

namespace APPLE_ADB {
enum kind { classic, modem };

enum : u8 { ADB_CMD = 0, ADB_EVEN = 1, ADB_ODD = 2, ADB_IDLE = 3 };

struct device_operations {
    void (*attach)(void *device);
    void (*detach)(void *device);
    void (*send_reset)(void *device);
    void (*flush)(void *device);
    u8 (*address)(void *device);
    bool (*service_request)(void *device);
    u8 (*talk)(void *device, u8 reg, u8 *data, u8 capacity);
    void (*listen)(void *device, u8 reg, const u8 *data, u8 size);
    bool (*absolute_position)(void *device, i32 &x, i32 &y){};
};

struct device_connection {
    void *device{};
    const device_operations *operations{};

    explicit operator bool() const { return device && operations; }
    u8 address() const { return operations->address(device); }
    bool absolute_position(i32 &x, i32 &y) const {
        return operations && operations->absolute_position &&
            operations->absolute_position(device, x, y);
    }
};

template<kind model, typename Via>
struct ADB {
    Via *via{};

    i64 cycles_per_byte{1};
    i64 cycles_per_doorbell{1};
    i64 cycles_per_autopoll{1};

    u8 state{ADB_IDLE};
    u8 command{}, waiting_cmd{}, direction{}, irq{};
    u8 buffer[8]{}, datasize{}, listenreg{}, listenaddr{}, last_talk{}, listen_count{};
    u8 kbd_first{1}; // keyboard answers Talk R0 iff keycodes queued, or first post-reset poll
    u8 mouse_first{1}, mouse_last_btn{}; // mouse answers iff it moved / button flipped, or first poll
    u8 shift_held{}; // reflected in Talk R2 modifiers
    u8 keyb_addr{2}, mouse_addr{3};
    u8 keyb_handler{2}, mouse_handler{1};
    i64 xfer_accum{}; u8 xfer_pending{};
    u8 doorbell_pending{}, doorbell_cmd{};
    i64 doorbell_accum{}, poll_accum{};
    u8 key_buf[16]{}, key_head{}, key_tail{};
    i32 mouse_dx{}, mouse_dy{}; u8 mouse_btn{};
    device_connection keyboard_device{};
    device_connection mouse_device{};
    device_connection *listen_device{};

    // The transceiver's interrupt is a VIA port B input, PB3.
    void update_irq() {}

    void set_state(u8 st);
    void talk();
    void tick(i64 cycles);
    device_connection *find_device(u8 address);
};

template<kind model, typename Via>
device_connection *ADB<model, Via>::find_device(u8 address)
{
    if (keyboard_device && keyboard_device.address() == address) return &keyboard_device;
    if (mouse_device && mouse_device.address() == address) return &mouse_device;
    return nullptr;
}

template<kind model, typename Via>
void ADB<model, Via>::set_state(u8 st)
{
    if (st == state) return;
    state = st;
    switch (st) {
        case ADB_CMD:
            command = 0;
            direction = 1;
            waiting_cmd = 1;
            listen_device = nullptr;
            irq = 0;
            doorbell_pending = 0;
            xfer_pending = 1;
            xfer_accum = 0;
            break;
        case ADB_EVEN:
        case ADB_ODD:
            xfer_pending = 1;
            xfer_accum = 0;
            break;
        case ADB_IDLE:
            // Parking in idle ends the host's part of the transaction silently. Nothing
            // interrupts here: a Talk's data is announced by the DOORBELL, several ms later.
            irq = 0;
            xfer_pending = 0;
            poll_accum = 0;
            if (direction == 0 && datasize > 0) {
                doorbell_pending = 1;
                doorbell_cmd = command;
                doorbell_accum = 0;
            }
            break;
        default: break;
    }
    update_irq();
}

template<kind model, typename Via>
void ADB<model, Via>::talk()
{
    const u8 addr = static_cast<u8>(command >> 4);
    const u8 reg = static_cast<u8>(command & 3);
    datasize = 0;
    device_connection *external_device = find_device(addr);
    switch ((command >> 2) & 3) {
        case 0:
            if (keyboard_device) keyboard_device.operations->send_reset(keyboard_device.device);
            if (mouse_device) mouse_device.operations->send_reset(mouse_device.device);
            kbd_first = 1;
            mouse_first = 1;
            keyb_addr = 2;
            mouse_addr = 3;
            keyb_handler = 2;
            mouse_handler = 1;
            key_head = 0;
            key_tail = 0;
            mouse_dx = 0;
            mouse_dy = 0;
            direction = 0;
            return;
        case 1:
            if (external_device) external_device->operations->flush(external_device->device);
            direction = 0;
            return;
        case 2: // Listen: the Mac sends us register data
            if (external_device || addr == keyb_addr || addr == mouse_addr) {
                direction = 1;
                listenreg = reg;
                listenaddr = addr;
                listen_device = external_device;
                listen_count = 0;
                command = 0;
            } else {
                direction = 0; // nobody home: the transaction times out
            }
            return;
        case 3: // Talk: the addressed device answers
            last_talk = addr;
            direction = 0;
            if (external_device) {
                datasize = external_device->operations->talk(external_device->device, reg, buffer, static_cast<u8>(sizeof(buffer)));
                return;
            }
            if (addr == mouse_addr) {
                if (reg == 0) {
                    // Motion is reported as signed 7-bit deltas since the last poll, with
                    // the button, active low, in the high bit of the first byte. A mouse
                    // answers Talk R0 iff it has something NEW: motion since the last poll
                    // or a button flip. The FIRST post-reset poll answers even untouched,
                    // 80 80; System 7.1's ADBReInit retries Talk R0 until the mouse answers,
                    // result 0x8001, so silent-from-birth hung the boot at "Welcome".
                    i32 dx = mouse_dx, dy = mouse_dy;
                    if (dx > 63) dx = 63; if (dx < -63) dx = -63;
                    if (dy > 63) dy = 63; if (dy < -63) dy = -63;
                    if (dx || dy || mouse_btn != mouse_last_btn || mouse_first) {
                        mouse_dx -= dx; mouse_dy -= dy;
                        mouse_first = 0;
                        mouse_last_btn = mouse_btn;
                        buffer[0] = static_cast<u8>((mouse_btn ? 0x00 : 0x80) | (dy & 0x7F));
                        buffer[1] = static_cast<u8>(0x80 | (dx & 0x7F));
                        datasize = 2;
                    }
                } else if (reg == 3) {
                    buffer[0] = static_cast<u8>(0x60 | mouse_addr);
                    buffer[1] = mouse_handler;
                    datasize = 2;
                }
            } else if (addr == keyb_addr) {
                if (reg == 0) {
                    // Answers iff keycodes are queued, plus once post-reset so ADBReInit's
                    // probe completes. 0xFF pads a lone one, NOT an idle frame: 0xFF reads as
                    // a power-key-up, so an empty keyboard stays SILENT.
                    if (key_head != key_tail) {
                        kbd_first = 0;
                        buffer[0] = key_buf[key_tail];
                        key_tail = static_cast<u8>((key_tail + 1) & 15);
                        buffer[1] = 0xFF; // 0xFF = no second key
                        if (key_head != key_tail) {
                            buffer[1] = key_buf[key_tail];
                            key_tail = static_cast<u8>((key_tail + 1) & 15);
                        }
                        datasize = 2;
                    } else if (kbd_first) {
                        kbd_first = 0;
                        buffer[0] = 0xFF;
                        buffer[1] = 0xFF;
                        datasize = 2;
                    }
                } else if (reg == 2) {
                    // Modifier bits are ACTIVE LOW; bit2 of byte0 = Shift. The boot-time
                    // "skip extensions" check reads THIS register, not the keycode queue.
                    buffer[0] = shift_held ? 0xFB : 0xFF;
                    buffer[1] = 0xFF;
                    datasize = 2;
                } else if (reg == 3) {
                    buffer[0] = static_cast<u8>(0x60 | keyb_addr);
                    buffer[1] = keyb_handler;
                    datasize = 2;
                }
            }
            return;
        default: return;
    }
}

template<kind model, typename Via>
void ADB<model, Via>::tick(i64 cycles)
{
    if (!xfer_pending) {
        // A host-driven transceiver, SE/II era, does nothing on its own: the Mac initiates
        // every transaction. Only the Quadra's modem autopolls and rings the doorbell.
        if constexpr (model != modem) return;
        if (state != ADB_IDLE) return;
        if (doorbell_pending) {
            doorbell_accum += cycles;
            if (doorbell_accum < cycles_per_doorbell) return;
            doorbell_pending = 0;
            doorbell_accum = 0;
            // Announce: clock the command byte back through the SR. The host reads the echo
            // to learn WHO has data, then steps EVEN/ODD to collect it. PB3 stays deasserted
            // here; it flags error/exhausted during the data states.
            via->shift_byte_external(doorbell_cmd);
            return;
        }
        // Idle autopoll: re-run the last Talk against its device.
        if (((command >> 2) & 3) != 3) return; // only Talks are autopolled
        poll_accum += cycles;
        if (poll_accum < cycles_per_autopoll) return;
        poll_accum = 0;
        talk();
        if (datasize > 0) {
            doorbell_pending = 1;
            doorbell_cmd = command;
            doorbell_accum = 0;
        } else {
            // SRQ: a DIFFERENT device holds data the autopolled one doesn't. Ring the
            // doorbell with an empty buffer: the host reads 0xFF + PB3 asserted right
            // away, takes its service-request scan path, and Talks the other devices.
            // The scan is the driver's job, not the modem's.
            const u8 polled = static_cast<u8>(command >> 4);
            const u8 keyboard_address = keyboard_device ? keyboard_device.address() : keyb_addr;
            const u8 mouse_address = mouse_device ? mouse_device.address() : mouse_addr;
            const bool kbd_waiting = polled != keyboard_address &&
                (keyboard_device ? keyboard_device.operations->service_request(keyboard_device.device) :
                key_head != key_tail);
            const bool mouse_waiting = polled != mouse_address &&
                (mouse_device ? mouse_device.operations->service_request(mouse_device.device) :
                mouse_dx || mouse_dy || mouse_btn != mouse_last_btn);
            if (kbd_waiting || mouse_waiting) {
                doorbell_pending = 1;
                doorbell_cmd = command;
                doorbell_accum = 0;
            }
        }
        return;
    }
    // A byte costs eight ADB bit times: the transceiver clocks the first ~100us after the
    // driver steps the state and one every ~200us after that. ADB is genuinely this slow,
    // and the driver's own timeouts are scaled to it.
    xfer_accum += cycles;
    if (xfer_accum < cycles_per_byte) return;
    xfer_pending = 0;
    xfer_accum = 0;

    if (state == ADB_CMD) {
        command = via->shift_byte_external(0);
        if (waiting_cmd) { waiting_cmd = 0; talk(); }
        return;
    }
    if (state == ADB_EVEN || state == ADB_ODD) {
        if (direction == 1) {
            // Listen: the Mac shifts two register bytes at the device.
            const u8 b = via->shift_byte_external(0);
            if (listen_count < 2) buffer[listen_count++] = b;
            if (listen_count == 2 && listenreg == 3) {
                if (listen_device) {
                    listen_device->operations->listen(listen_device->device, listenreg, buffer, listen_count);
                    listen_device = nullptr;
                    listen_count = 0;
                    return;
                }
                // Listen R3 is how the Mac RELOCATES a device: it walks the bus, finds a
                // device, moves it out of the way, then re-probes the old address to see if
                // anything else answers. A device that ignores this is found forever and
                // enumeration never terminates. Byte 0 carries the new address, byte 1 the
                // command: 0xFE = move only, 0x00 = also take the handler from byte 0.
                const u8 newaddr = static_cast<u8>(buffer[0] & 0x0F);
                u8 *devaddr = (listenaddr == mouse_addr) ? &mouse_addr : &keyb_addr;
                u8 *handler = (listenaddr == mouse_addr) ? &mouse_handler : &keyb_handler;
                if (buffer[1] == 0xFE) {
                    *devaddr = newaddr;
                    *handler = static_cast<u8>((*handler & 0xF0) | newaddr);
                } else if (buffer[1] == 0x00) {
                    *handler = static_cast<u8>(buffer[0] & 0x7F);
                    *devaddr = newaddr;
                }
                listen_count = 0;
            }
            return;
        }
        if (datasize > 0) {
            const u8 b = buffer[0];
            datasize--;
            for (u32 i = 0; i < datasize; i++) buffer[i] = buffer[i + 1];
            via->shift_byte_external(b);
            irq = 0; // data present: PB3 stays deasserted
        } else {
            // Exhausted: the firmware clears its buffer to 0xFF and asserts INT when the
            // host reads past the end; PB3 low here is how the driver knows to stop.
            via->shift_byte_external(0xFF);
            irq = 1;
        }
        update_irq();
    }
}
}
