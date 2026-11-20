#pragma once

#include "helpers/int.h"

// 8250/16450 UART: no FIFOs, which is what the 8250 in an AT-class machine had.

namespace UART8250 {

enum regs {
    REG_DATA = 0, // RBR read / THR write (DLAB=0), divisor low (DLAB=1)
    REG_IER = 1, // interrupt enable (DLAB=0), divisor high (DLAB=1)
    REG_IIR = 2, // interrupt identification (read) / FIFO control (write, ignored)
    REG_LCR = 3, // line control
    REG_MCR = 4, // modem control
    REG_LSR = 5, // line status
    REG_MSR = 6, // modem status
    REG_SCR = 7, // scratch
};

enum ier_bits { IER_RX = 0x01, IER_TX = 0x02, IER_LSR = 0x04, IER_MSR = 0x08 };
enum lsr_bits { LSR_DR = 0x01, LSR_OE = 0x02, LSR_THRE = 0x20, LSR_TEMT = 0x40 };
enum mcr_bits { MCR_DTR = 0x01, MCR_RTS = 0x02, MCR_OUT1 = 0x04, MCR_OUT2 = 0x08, MCR_LOOP = 0x10 };
enum msr_bits { MSR_DCTS = 0x01, MSR_DDSR = 0x02, MSR_CTS = 0x10, MSR_DSR = 0x20, MSR_DCD = 0x80 };

struct core {
    u8 ier{}, lcr{}, mcr{}, scr{}, msr{};
    u16 divisor{12}; // 1200 baud at the 115200 base, what a serial mouse runs at
    bool thr_empty{true};

    static constexpr u32 RXQ = 64;
    u8 rxq[RXQ]{};
    u32 rx_head{}, rx_tail{};
    bool overrun{};

    void *irq_ctx{};
    void (*irq_change)(void *ctx, bool level){};

    void *tx_ctx{};
    void (*tx_byte)(void *ctx, u8 val){};

    // A serial mouse identifies itself when the driver toggles the control lines.
    void *mcr_ctx{};
    void (*mcr_change)(void *ctx, u8 mcr, u8 prev){};

    void reset() {
        ier = lcr = mcr = scr = 0;
        msr = MSR_CTS | MSR_DSR | MSR_DCD;
        divisor = 12;
        thr_empty = true;
        rx_head = rx_tail = 0;
        overrun = false;
        update_irq();
    }

    [[nodiscard]] bool rx_full() const { return (rx_tail + 1) % RXQ == rx_head; }
    [[nodiscard]] bool rx_empty() const { return rx_head == rx_tail; }

    void receive(u8 v) {
        if (rx_full()) { overrun = true; return; }
        rxq[rx_tail] = v;
        rx_tail = (rx_tail + 1) % RXQ;
        update_irq();
    }

    [[nodiscard]] u8 lsr() const {
        u8 v = LSR_THRE | LSR_TEMT;
        if (!rx_empty()) v |= LSR_DR;
        if (overrun) v |= LSR_OE;
        return v;
    }

    // IIR reports the highest-priority pending source; reading it clears a THRE interrupt.
    [[nodiscard]] u8 pending_source() const {
        if ((ier & IER_RX) && !rx_empty()) return 0x04; // received data available
        if ((ier & IER_TX) && thr_empty) return 0x02; // transmitter holding register empty
        if ((ier & IER_MSR) && (msr & 0x0F)) return 0x00; // modem status
        return 0xFF; // none
    }

    void update_irq() {
        // The card gates the interrupt line with OUT2; drivers set it so the IRQ reaches
        // the PIC, and leave it clear to silence the port without touching IER.
        bool level = pending_source() != 0xFF && (mcr & MCR_OUT2) != 0;
        if (irq_change) irq_change(irq_ctx, level);
    }

    u8 read(u8 reg) {
        switch (reg & 7) {
        case REG_DATA:
            if (lcr & 0x80) return divisor & 0xFF;
            if (rx_empty()) return 0;
            {
                u8 v = rxq[rx_head];
                rx_head = (rx_head + 1) % RXQ;
                overrun = false;
                update_irq();
                return v;
            }
        case REG_IER: return (lcr & 0x80) ? static_cast<u8>(divisor >> 8) : ier;
        case REG_IIR: {
            u8 src = pending_source();
            if (src == 0xFF) return 0x01; // bit 0 set = no interrupt pending
            if (src == 0x02) thr_empty = false; // reading IIR acknowledges the THRE source
            update_irq();
            return src;
        }
        case REG_LCR: return lcr;
        case REG_MCR: return mcr;
        case REG_LSR: {
            u8 v = lsr();
            overrun = false;
            update_irq();
            return v;
        }
        case REG_MSR: {
            u8 v = msr;
            msr &= ~0x0Fu; // the delta bits clear on read
            update_irq();
            return v;
        }
        default: return scr;
        }
    }

    void write(u8 reg, u8 val) {
        switch (reg & 7) {
        case REG_DATA:
            if (lcr & 0x80) { divisor = (divisor & 0xFF00) | val; return; }
            thr_empty = true;
            if (mcr & MCR_LOOP) receive(val); // local loopback
            else if (tx_byte) tx_byte(tx_ctx, val);
            update_irq();
            return;
        case REG_IER:
            if (lcr & 0x80) { divisor = static_cast<u16>((divisor & 0x00FF) | (val << 8)); return; }
            ier = val & 0x0F;
            update_irq();
            return;
        case REG_IIR: return; // FCR: no FIFOs to control
        case REG_LCR: lcr = val; return;
        case REG_MCR: {
            u8 prev = mcr;
            mcr = val & 0x1F;
            if (mcr_change && mcr != prev) mcr_change(mcr_ctx, mcr, prev);
            update_irq();
            return;
        }
        case REG_LSR: return; // read-only
        case REG_MSR: return;
        default: scr = val; return;
        }
    }
};

} // namespace UART8250
