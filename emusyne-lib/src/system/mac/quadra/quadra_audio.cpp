#include "quadra_bus.h"
#include "quadra_timing.h"
#include "helpers/audio_ring.h"
#include "helpers/hardware_session.h"
#include <algorithm>
#include <cstdio>
#include <cstring>

namespace macquadra {

u16 core::easc_read16(u32 offset, bool has_effect) {
            const u32 r = offset & 0x1FFF;
            // The Quadra 700's EASC (343S1036, "Batman") reports version 0xB0.
            if (r == 0x800) return 0xB0 << 8;
            if (r == 0x804) {
                if (has_effect && !(easc.status & 0x04)) via2.pins.CB1 = 1;
                return static_cast<u16>(easc.status) << 8;
            }
            if (r == 0x807) return 3 << 8;
            if (r == 0xF09) return static_cast<u16>(easc.irq_enable_a) << 8;
            if (r == 0xF29) return static_cast<u16>(easc.irq_enable_b) << 8;
            return 0;
}

void core::easc_write16(u32 offset, u16 val, u8 uds, u8 lds) {
            const u32 r = offset & 0x1FFF;
            // The ASC is byte-wide on the 16-bit IO bus; which lane(s) carry real data comes from
            // the byte strobes. A MOVE.B raises ONE strobe; a MOVE.W/MOVE.L FIFO refill raises
            // BOTH, carrying TWO DISTINCT samples per bus write, hi lane = the lower address.
            const u8 b = (r & 1) ? static_cast<u8>(val & 0xFF) : static_cast<u8>(val >> 8);
            auto push_a = [&](u8 s) {
                easc.fifo_a[easc.wr_a] = s;
                easc.wr_a = (easc.wr_a + 1) & 0x3FF;
                if (easc.cap_a < 0x400) easc.cap_a++;
                if (easc.cap_a >= 0x200) easc.status &= ~0x01;
                if (easc.cap_a >= 0x3FF) easc.status |= 0x02;
                else if (easc.cap_a) easc.status &= ~0x02;
            };
            auto push_b = [&](u8 s) {
                easc.fifo_b[easc.wr_b] = s;
                easc.wr_b = (easc.wr_b + 1) & 0x3FF;
                if (easc.cap_b < 0x400) easc.cap_b++;
                if (easc.cap_b >= 0x200) easc.status &= ~0x04;
                if (easc.cap_b >= 0x3FF) easc.status |= 0x08;
                else if (easc.cap_b) easc.status &= ~0x08;
            };
            auto write_reg = [&](u32 reg, u8 data) {
                if (reg == 0x801) {
                    if ((data & 1) != easc.mode) {
                        easc.cap_a = easc.cap_b = 0;
                        easc.rd_a = easc.wr_a = easc.rd_b = easc.wr_b = 0;
                    }
                    easc.mode = data & 1;
                    easc.status |= 0x08;
                } else if (reg == 0x803 && (data & 0x80)) {
                    easc.cap_a = easc.cap_b = 0;
                    easc.rd_a = easc.wr_a = easc.rd_b = easc.wr_b = 0;
                    easc.status |= 0x0A;
                } else if (reg == 0xF04) {
                    easc.src_step_a = ((static_cast<u32>(data) << 8) | ((easc.src_step_a - 1) & 0xFF)) + 1;
                } else if (reg == 0xF05) {
                    easc.src_step_a = (((easc.src_step_a - 1) & 0xFF00) | data) + 1;
                } else if (reg == 0xF08) {
                    easc.fifo_control_a = data;
                } else if (reg == 0xF09) {
                    easc.irq_enable_a = data & 1;
                    if (easc.irq_enable_a) via2.pins.CB1 = 1;
                    else if (easc.status & 0x01) via2.pins.CB1 = 0;
                } else if (reg >= 0xF10 && reg <= 0xF17) {
                    easc.xa_coeff[0][reg - 0xF10] = data;
                } else if (reg == 0xF24) {
                    easc.src_step_b = ((static_cast<u32>(data) << 8) | ((easc.src_step_b - 1) & 0xFF)) + 1;
                } else if (reg == 0xF25) {
                    easc.src_step_b = (((easc.src_step_b - 1) & 0xFF00) | data) + 1;
                } else if (reg == 0xF28) {
                    easc.fifo_control_b = data;
                } else if (reg == 0xF29) {
                    easc.irq_enable_b = data & 1;
                    if (easc.irq_enable_b) via2.pins.CB1 = 1;
                    else if (easc.status & 0x04) via2.pins.CB1 = 0;
                } else if (reg >= 0xF30 && reg <= 0xF37) {
                    easc.xa_coeff[1][reg - 0xF30] = data;
                }
            };
            if (r < 0x400) {
                if (uds && lds) { push_a(static_cast<u8>(val >> 8)); push_a(static_cast<u8>(val & 0xFF)); }
                else push_a(b);
            } else if (r < 0x800) {
                if (uds && lds) { push_b(static_cast<u8>(val >> 8)); push_b(static_cast<u8>(val & 0xFF)); }
                else push_b(b);
            } else if (uds && lds) {
                write_reg(r, static_cast<u8>(val >> 8));
                write_reg(r + 1, static_cast<u8>(val));
            } else {
                write_reg(r, b);
            }
            return;
}

void core::easc_drain_one()
{
    f32 l = 0.0f;
    f32 r = 0.0f;
    bool irq = false;
    auto pop = [&](u32 channel) {
        u8 *fifo = channel ? easc.fifo_b : easc.fifo_a;
        u16 &rd = channel ? easc.rd_b : easc.rd_a;
        u16 &cap = channel ? easc.cap_b : easc.cap_a;
        const u8 half_bit = channel ? 0x04 : 0x01;
        const u8 empty_bit = channel ? 0x08 : 0x02;
        const u8 irq_enable = channel ? easc.irq_enable_b : easc.irq_enable_a;
        const u16 old_cap = cap;
        const u8 sample = fifo[rd];
        if (cap) {
            rd = (rd + 1) & 0x3FF;
            cap--;
        }
        if (old_cap <= 0x1FF) {
            easc.status |= half_bit;
            if (!irq_enable) irq = true;
        } else {
            easc.status &= ~half_bit;
        }
        if (old_cap == 0) easc.status |= empty_bit;
        else easc.status &= ~empty_bit;
        return sample;
    };
    auto decode = [&](u32 channel, u8 control) {
        const u8 encoding = control & 3;
        if (!encoding) return static_cast<i8>(pop(channel) ^ 0x80) / 128.0f;
        if (!easc.xa_pos[channel]) {
            easc.xa_param[channel] = pop(channel);
            easc.xa_subpos[channel] = 0;
        }
        const u8 filter = (easc.xa_param[channel] >> 4) & 3;
        const u8 shift = std::min<u8>(easc.xa_param[channel] & 15, 12);
        const i8 k0 = static_cast<i8>(easc.xa_coeff[channel][filter * 2 + 1]);
        const i8 k1 = static_cast<i8>(easc.xa_coeff[channel][filter * 2]);
        i16 raw = 0;
        if (encoding == 1) {
            raw = static_cast<i16>(static_cast<u16>(pop(channel)) << 8);
        } else if (encoding == 2) {
            if (!easc.xa_subpos[channel]) {
                easc.xa_byte[channel] = pop(channel);
                raw = static_cast<i16>(static_cast<u16>(easc.xa_byte[channel] & 15) << 12);
                easc.xa_subpos[channel] = 1;
            } else {
                raw = static_cast<i16>(static_cast<u16>((easc.xa_byte[channel] >> 4) & 15) << 12);
                easc.xa_subpos[channel] = 0;
            }
        } else {
            if (!easc.xa_subpos[channel]) easc.xa_byte[channel] = pop(channel);
            raw = static_cast<i16>(static_cast<u16>((easc.xa_byte[channel] >> (easc.xa_subpos[channel] * 2)) & 3) << 14);
            easc.xa_subpos[channel] = (easc.xa_subpos[channel] + 1) & 3;
        }
        i32 sample = static_cast<i32>(raw) >> shift;
        sample += (static_cast<i32>(k0) * easc.xa_s0[channel] + static_cast<i32>(k1) * easc.xa_s1[channel] + 32) >> 6;
        sample = std::clamp<i32>(sample, -32768, 32767);
        easc.xa_s1[channel] = easc.xa_s0[channel];
        easc.xa_s0[channel] = static_cast<i16>(sample);
        if (++easc.xa_pos[channel] >= 28) easc.xa_pos[channel] = 0;
        return sample / 32768.0f;
    };
    auto drain_channel = [&](u32 channel, u32 &accum, u32 step, u8 control, f32 previous) {
        u32 count = 1;
        if (control & 0x80) {
            accum += step;
            count = accum >> 16;
            accum -= count << 16;
        }
        f32 sample = previous;
        const u16 &cap = channel ? easc.cap_b : easc.cap_a;
        while (count--) {
            if (cap) sample = decode(channel, control);
            else {
                pop(channel);
                sample = 0.0f;
            }
        }
        return sample;
    };
    if (easc.mode) {
        l = easc.last_left;
        r = easc.last_right;
        l = drain_channel(0, easc.src_accum_a, easc.src_step_a, easc.fifo_control_a, l);
        r = drain_channel(1, easc.src_accum_b, easc.src_step_b, easc.fifo_control_b, r);
    }
    easc.last_left = l;
    easc.last_right = r;
    if (easc.ring) easc.ring->push(l, r);
    if (irq) via2.pins.CB1 = 0; // active-low into VIA2 CB1; board inverts the ASC IRQ
}

bool core::initialize_audio(physical_io_device &pio)
{
    pio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    JSM_AUDIO_CHANNEL &chan = pio.audio_channel;
    chan.sample_rate = EASC_SAMPLE_HZ;
    chan.left = chan.right = 1;
    chan.num = 2;
    chan.low_pass_filter = 8000;
    chan.mix_volume = 1.0f;
    audio_device = &pio;
    return true;
}

void core::audio_rings_ready()
{
    easc.ring = audio_device ? audio_device->audio_channel.ring : nullptr;
}

// VIA IRQ -> IPL1, VIA2 IRQ -> IPL2, SCC -> IPL4. Autovectored.
// DAFB drives its slot line from the wire-OR of its own pending interrupts.

} // namespace macquadra
