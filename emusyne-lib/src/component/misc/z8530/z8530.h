#pragma once

// Zilog Z8530/Z85C30 SCC (Serial Communications Controller): three prioritised sources per
// channel, Rx / Tx / External-Status, each an interrupt-pending (IP) LATCH cleared only by the
// matching reset command, with the External/Status IP behaving as an edge latch. A shared
// master-enable (WR9 D3) gates the single IRQ line. The Mac's 68k takes the SCC autovectored and
// the OS ISR polls RR3 in software, clearing each source by hand.

#include "helpers/int.h"

namespace SCC {

struct channel {
    u8 wr[16]{};

    bool rx_avail{};
    u8 rx_buf{};
    bool tx_underrun{true}; // RR0 D6 Tx underrun/EOM: set = transmitter idle/drained
    bool sync_hunt{true}; // RR0 D4: 1 while hunting
    bool dcd{}; // RR0 D3
    bool cts{}; // RR0 D5

    // Interrupt-pending latches, cleared by their reset commands, not by level.
    bool rx_ip{}, tx_ip{}, ext_ip{};
    // External/Status edge latch: while set, RR0's ext bits are frozen and no new ext interrupt
    // is generated until "reset ext/status" releases it.
    bool ext_latched{};
    u8 ext_snapshot{};
    u8 ext_prev{};
};

struct chip {
    void reset();

    u8 ctrl_read(u32 ch);
    void ctrl_write(u32 ch, u8 val);
    u8 data_read(u32 ch);
    void data_write(u32 ch, u8 val);

    bool irq() const { return irq_line; }

    void rx_push(u32 ch, u8 b);

    channel chan[2]{};
    u8 ptr{}; // shared register pointer: WR0 low bits / point-high
    bool irq_line{};

private:
    u8 read_reg(u32 ch, u8 reg);
    void write_reg(u32 ch, u8 reg, u8 val);
    void do_wr0_command(u32 ch, u8 val);
    void recompute_ext(u32 ch);
    void update_irq();
    u8 rr0(u32 ch);
    u8 rr3() const; // channel A: the IP bitmap
    u8 rr2b() const; // channel B: the status-modified vector
};

} // namespace SCC
