#include "quadra_bus.h"
#include "quadra_timing.h"
#include "helpers/audio_ring.h"
#include "helpers/hardware_session.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace macquadra {

void core::rtc_port_write(u8 portb, u8 ddrb)
{
    // The RTC's three lines are PB0 (data), PB1 (clock), PB2 (/enable). Only bits the VIA has
    // configured as OUTPUTS are driven by this write: a bit set in the data byte while its pin
    // is an INPUT does NOT change the line. The ROM reads RTC data with PB0 and PB2 as inputs.
    const u8 enb = (ddrb & 0x04) ? ((portb >> 2) & 1) : rtc.enb;
    const u8 clk = (ddrb & 0x02) ? ((portb >> 1) & 1) : rtc.clk;
    if (ddrb & 0x01) rtc.data_latch = portb & 1;
    if (enb != rtc.enb) {
        // 343-0042: EITHER edge of /enable aborts and resets the state machine.
        rtc.data_byte = rtc.bit_count = rtc.data_dir = rtc.data_out = 0;
        rtc.state = 0;
    }
    rtc.enb = enb;
    if (!clk && rtc.clk && !rtc.enb) rtc_shift(rtc.data_latch); // falling clock edge, chip enabled
    rtc.clk = clk;
}

void core::rtc_shift(u8 bit)
{
    if (rtc.data_dir) {
        if (rtc.bit_count) rtc.data_out = (rtc.data_byte >> --rtc.bit_count) & 1;
        return;
    }
    rtc.data_byte = static_cast<u8>((rtc.data_byte << 1) | bit);
    if (++rtc.bit_count == 8) rtc_command(rtc.data_byte);
}

void core::rtc_command(u8 byte)
{
    switch (rtc.state) {
        case 1: { // extended-command address byte
            rtc.xpaddr = static_cast<u8>(((rtc.cmd & 7) << 5) | ((byte & 0x7C) >> 2));
            if (rtc.cmd & 0x80) {
                rtc.data_dir = 1;
                rtc.data_byte = rtc.pram[rtc.xpaddr];
                rtc.bit_count = 8;
                rtc.state = 0;
            } else {
                rtc.state = 2;
                rtc.data_byte = 0;
                rtc.bit_count = 0;
            }
            return;
        }
        case 2: // extended write data
            rtc.pram[rtc.xpaddr] = byte;
            pram_write_through(rtc.xpaddr, byte);
            rtc.state = 0;
            return;
        case 3: { // register write data
            rtc.state = 0;
            const u32 i = (rtc.cmd >> 2) & 0x1F;
            if (rtc.write_protect && i != 13) return;
            if (i < 8) rtc.seconds[i & 3] = byte;
            else if ((i >= 8 && i <= 11) || i >= 16) { rtc.pram[i] = byte; pram_write_through(i, byte); }
            else if (i == 13) rtc.write_protect = (byte >> 7) & 1;
            return;
        }
        default: break;
    }
    rtc.cmd = byte;
    if ((rtc.cmd & 0x78) == 0x38) { // extended (XPRAM) command: address byte follows
        rtc.state = 1;
        rtc.data_byte = 0;
        rtc.bit_count = 0;
        return;
    }
    if (rtc.cmd & 0x80) { // register read
        const u32 i = (rtc.cmd >> 2) & 0x1F;
        rtc.data_dir = 1;
        rtc.bit_count = 8;
        if (i < 8) rtc.data_byte = rtc.seconds[i & 3];
        else if ((i >= 8 && i <= 11) || i >= 16) rtc.data_byte = rtc.pram[i];
        else rtc.data_byte = 0;
        return;
    }
    rtc.state = 3; // register write: data byte follows
    rtc.data_byte = 0;
    rtc.bit_count = 0;
}


} // namespace macquadra
