#pragma once

#include <cstdio>
#include "helpers/int.h"
#include "uart8250.h"

// Microsoft-protocol serial mouse: 1200 baud 7N1, three bytes per report.
//
//   byte 0: 0 1 LB RB Y7 Y6 X7 X6
//   byte 1: 0 0 X5..X0
//   byte 2: 0 0 Y5..Y0
//
// Bit 6 is set only in the first byte, which is how a driver finds packet boundaries. Drivers
// identify the mouse by dropping and re-raising RTS (or DTR) and waiting for it to announce
// itself with 'M'; a wheel-less two-button Microsoft mouse says exactly that and nothing more.

namespace UART8250 {

struct serial_mouse {
    UART8250::core *uart{};
    i32 pend_x{}, pend_y{};
    u8 buttons{};
    u8 last_buttons{};
    bool identified{};

    void attach(UART8250::core *u) {
        uart = u;
        u->mcr_ctx = this;
        u->mcr_change = &on_mcr;
    }

    // The driver toggles the control lines to reset the mouse and read its identity byte.
    static void on_mcr(void *ctx, u8 mcr, u8 prev) {
        auto *self = static_cast<serial_mouse *>(ctx);
        bool was_up = (prev & (MCR_RTS | MCR_DTR)) == (MCR_RTS | MCR_DTR);
        bool is_up = (mcr & (MCR_RTS | MCR_DTR)) == (MCR_RTS | MCR_DTR);
        if (is_up && !was_up) {
            self->uart->receive('M');
            self->identified = true;
        }
    }

    void move(i32 dx, i32 dy, u8 btns) {
        pend_x += dx;
        pend_y += dy;
        buttons = btns;
    }

    // A real mouse only transmits when something changed; a driver that sees a stream of
    // zero-delta packets will burn time on them.
    void tick() {
        if (!uart || !identified) return;
        if (pend_x == 0 && pend_y == 0 && buttons == last_buttons) return;

        i32 dx = pend_x < -128 ? -128 : (pend_x > 127 ? 127 : pend_x);
        i32 dy = pend_y < -128 ? -128 : (pend_y > 127 ? 127 : pend_y);
        pend_x -= dx;
        pend_y -= dy;
        last_buttons = buttons;

        u8 b0 = static_cast<u8>(0x40 | ((buttons & 1) ? 0x20 : 0) | ((buttons & 2) ? 0x10 : 0) |
                                ((dy & 0xC0) >> 4) | ((dx & 0xC0) >> 6));
        uart->receive(b0);
        uart->receive(static_cast<u8>(dx & 0x3F));
        uart->receive(static_cast<u8>(dy & 0x3F));
    }
};

} // namespace UART8250
