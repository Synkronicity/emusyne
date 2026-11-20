#include "z8530.h"

namespace SCC {

// WR0 command field (D5-D3) and CRC-reset field (D7-D6).
static constexpr u8 WR0_CMD_MASK = 0x38;
static constexpr u8 WR0_POINT_HIGH = 0x08; // add 8 to the register pointer
static constexpr u8 WR0_RESET_EXT_STATUS = 0x10;
static constexpr u8 WR0_RESET_TX_INT = 0x28;
static constexpr u8 WR0_ERROR_RESET = 0x30;
static constexpr u8 WR0_RESET_HIGHEST_IUS = 0x38;
static constexpr u8 WR0_CRC_RESET_TX_UR = 0xC0; // D7-D6 = 11: reset Tx underrun/EOM latch

// WR1 interrupt-enable bits.
static constexpr u8 WR1_EXT_INT_ENABLE = 0x01;
static constexpr u8 WR1_TX_INT_ENABLE = 0x02;
static constexpr u8 WR1_RX_INT_MASK = 0x18; // D4-D3 rx interrupt mode (nonzero = enabled)

// WR9 (shared) master interrupt enable + resets.
static constexpr u8 WR9_MIE = 0x08;
static constexpr u8 WR9_NV = 0x02; // no-vector, autovector; Mac sets this
static constexpr u8 WR9_HW_MASK = 0xC0; // D7-D6: channel/hardware reset

// WR15 external/status interrupt-enable bits (match RR0 bit positions).
static constexpr u8 WR15_TX_UR = 0x40;
static constexpr u8 WR15_SYNC_HUNT = 0x10;
static constexpr u8 WR15_DCD = 0x08;
static constexpr u8 WR15_CTS = 0x20;

void chip::reset()
{
    for (auto &c : chan) {
        c = channel{};
        c.wr[9] = WR9_NV;
    }
    ptr = 0;
    irq_line = false;
}

static u8 ext_bits(const channel &c)
{
    return static_cast<u8>((c.tx_underrun ? WR15_TX_UR : 0) | (c.sync_hunt ? WR15_SYNC_HUNT : 0)
                         | (c.dcd ? WR15_DCD : 0) | (c.cts ? WR15_CTS : 0));
}

u8 chip::rr0(u32 ch)
{
    channel &c = chan[ch & 1];
    // Tx buffer empty (D2). Tx underrun/EOM (D6): the LocalTalk send loop,
    // 0x9fbe8: `btst #6; beq`, waits on the 0->1 EOM edge.
    const bool ur = c.tx_underrun;
    if (!c.tx_underrun) c.tx_underrun = true;
    return static_cast<u8>(0x04 | (c.rx_avail ? 0x01 : 0)
                         | (ur ? 0x40 : 0) | (c.sync_hunt ? 0x10 : 0)
                         | (c.dcd ? 0x08 : 0) | (c.cts ? 0x20 : 0));
}

// RR3 lives in channel A: the interrupt-pending bitmap (D5 A-Rx, D4 A-Tx, D3 A-Ext,
// D2 B-Rx, D1 B-Tx, D0 B-Ext).
u8 chip::rr3() const
{
    const channel &a = chan[0], &b = chan[1];
    return static_cast<u8>((a.rx_ip ? 0x20 : 0) | (a.tx_ip ? 0x10 : 0) | (a.ext_ip ? 0x08 : 0)
                         | (b.rx_ip ? 0x04 : 0) | (b.tx_ip ? 0x02 : 0) | (b.ext_ip ? 0x01 : 0));
}

// RR2 read from channel B returns WR2 with D3-D1 replaced by the highest-priority status code.
u8 chip::rr2b() const
{
    const channel &a = chan[0], &b = chan[1];
    u8 st = 0x03; // "channel B special / no interrupt"
    if (a.rx_ip) st = 0x06;
    else if (a.tx_ip) st = 0x05;
    else if (a.ext_ip) st = 0x04;
    else if (b.rx_ip) st = 0x02;
    else if (b.tx_ip) st = 0x01;
    else if (b.ext_ip) st = 0x00;
    return static_cast<u8>((chan[1].wr[2] & ~0x0Eu) | (st << 1));
}

void chip::update_irq()
{
    const bool mie = (chan[0].wr[9] | chan[1].wr[9]) & WR9_MIE;
    bool any = false;
    for (const auto &c : chan) any |= c.rx_ip || c.tx_ip || c.ext_ip;
    irq_line = mie && any;
}

// Sample the external/status sources; if one that's enabled changed and the latch is open,
// close the latch (freeze RR0) and raise the ext interrupt.
void chip::recompute_ext(u32 ch)
{
    channel &c = chan[ch & 1];
    const u8 now = ext_bits(c);
    const u8 en = c.wr[15];
    if (!c.ext_latched && ((now ^ c.ext_prev) & en)) {
        c.ext_latched = true;
        c.ext_snapshot = now;
        if (c.wr[1] & WR1_EXT_INT_ENABLE) c.ext_ip = true;
    }
    c.ext_prev = now;
}

void chip::do_wr0_command(u32 ch, u8 val)
{
    channel &c = chan[ch & 1];
    switch (val & WR0_CMD_MASK) {
        case WR0_POINT_HIGH: ptr |= 8; break;
        case WR0_RESET_EXT_STATUS:
            // Release the latch: a new ext interrupt can occur on the next change.
            c.ext_latched = false;
            c.ext_ip = false;
            c.ext_prev = ext_bits(c);
            break;
        case WR0_RESET_TX_INT: c.tx_ip = false; break;
        case WR0_RESET_HIGHEST_IUS: break; // no daisy IUS on the autovectored Mac
        case WR0_ERROR_RESET: break;
        default: break;
    }
    // D7-D6 = 11: reset the Tx underrun/EOM latch.
    if ((val & 0xC0) == WR0_CRC_RESET_TX_UR) c.tx_underrun = false;
    update_irq();
}

u8 chip::read_reg(u32 ch, u8 reg)
{
    channel &c = chan[ch & 1];
    switch (reg) {
        case 0: return rr0(ch);
        case 1: return 0x01; // RR1: all-sent, no errors
        case 2: return (ch & 1) ? rr2b() : c.wr[2];
        case 3: return (ch & 1) ? 0x00 : rr3();
        case 8: return data_read(ch);
        case 10: // RR10 DPLL/misc status. The LocalTalk send path (0x9f83e: `tst.b RR10; bmi
            return static_cast<u8>(c.wr[10] & 0x3F);
        case 12: return c.wr[12];
        case 13: return c.wr[13];
        case 15: return c.wr[15];
        default: return c.wr[reg & 0x0F];
    }
}

void chip::write_reg(u32 ch, u8 reg, u8 val)
{
    channel &c = chan[ch & 1];
    if (reg == 0) { do_wr0_command(ch, val); c.wr[0] = val; return; }
    c.wr[reg] = val;
    if (reg == 9) {
        // WR9 is one shared register; a hardware/channel reset clears interrupt state.
        chan[0].wr[9] = val; chan[1].wr[9] = val;
        if (val & WR9_HW_MASK) { for (auto &ci : chan) { ci.rx_ip = ci.tx_ip = ci.ext_ip = false; ci.ext_latched = false; } }
    }
    if (reg == 3 && (val & 0x10)) c.sync_hunt = true; // enter-hunt command
    if (reg == 15 || reg == 1) recompute_ext(ch);
    update_irq();
}

u8 chip::ctrl_read(u32 ch)
{
    const u8 reg = ptr;
    ptr = 0;
    return read_reg(ch, reg);
}

void chip::ctrl_write(u32 ch, u8 val)
{
    const u8 reg = ptr;
    if (reg == 0) { write_reg(ch, 0, val); ptr = static_cast<u8>((val & WR0_CMD_MASK) == WR0_POINT_HIGH ? ((val & 7) | 8) : (val & 7)); return; }
    ptr = 0;
    write_reg(ch, reg, val);
}

u8 chip::data_read(u32 ch)
{
    channel &c = chan[ch & 1];
    c.rx_avail = false; // reading the buffer clears Rx-available
    c.rx_ip = false; // ...and the Rx interrupt
    update_irq();
    return c.rx_buf;
}

void chip::data_write(u32 ch, u8 val)
{
    channel &c = chan[ch & 1];
    // Local loopback (WR14 D4): the byte reappears in the receiver.
    if (c.wr[14] & 0x10) rx_push(ch, val);
    // The underrun fires an External/Status interrupt: the "frame sent" signal the LocalTalk
    // .MPP ISR blocks on.
    if (c.wr[1] & WR1_TX_INT_ENABLE) c.tx_ip = true;
    if (!c.tx_underrun) {
        c.tx_underrun = true;
        if ((c.wr[15] & WR15_TX_UR) && (c.wr[1] & WR1_EXT_INT_ENABLE) && !c.ext_latched) {
            c.ext_latched = true; c.ext_snapshot = ext_bits(c); c.ext_ip = true;
        }
    }
    update_irq();
}

void chip::rx_push(u32 ch, u8 b)
{
    channel &c = chan[ch & 1];
    c.rx_buf = b;
    c.rx_avail = true;
    // The wire reads idle (RR0 D4 = 1); loopback POST bytes are not a real carrier.
    if (c.wr[1] & WR1_RX_INT_MASK) c.rx_ip = true;
    recompute_ext(ch);
    update_irq();
}

} // namespace SCC
