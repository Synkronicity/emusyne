#include "mars.h"
#include "../genesis_bus.h"

namespace genesis {

static constexpr u32 IRL_VRES = 14;
static constexpr u32 IRL_V = 12;
static constexpr u32 IRL_H = 10;
static constexpr u32 IRL_CMD = 8;
static constexpr u32 IRL_PWM = 6;

void MARS::recompute_irl(u32 idx)
{
    auto &s = sys.sh[idx];
    u32 level = 0;
    if (s.pend_vres) level = IRL_VRES;
    else if (s.pend_v && s.en_v) level = IRL_V;
    else if (s.pend_h && s.en_h) level = IRL_H;
    else if (s.pend_cmd && s.en_cmd) level = IRL_CMD;
    else if (s.pend_pwm && s.en_pwm) level = IRL_PWM;
    (idx == 0 ? msh2 : ssh2).set_IRL(level);
}

void MARS::raise_vres(u32 idx)
{
    if (idx == 2) { raise_vres(0); raise_vres(1); return; }
    sys.sh[idx].pend_vres = true; recompute_irl(idx);
}
void MARS::raise_v(u32 idx)
{
    if (idx == 2) { raise_v(0); raise_v(1); return; }
    sys.sh[idx].pend_v = true; recompute_irl(idx);
}
void MARS::raise_h(u32 idx)
{
    if (idx == 2) { raise_h(0); raise_h(1); return; }
    sys.sh[idx].pend_h = true; recompute_irl(idx);
}
void MARS::raise_cmd(u32 idx)
{
    if (idx == 2) { raise_cmd(0); raise_cmd(1); return; }
    sys.sh[idx].pend_cmd = true; recompute_irl(idx);
}
void MARS::raise_pwm(u32 idx)
{
    if (idx == 2) { raise_pwm(0); raise_pwm(1); return; }
    sys.sh[idx].pend_pwm = true; recompute_irl(idx);
}

void MARS::fifo_push(u16 v)
{
    if (!sys.dreq_68s || sys.fifo_count >= 8) return;
    sys.fifo[sys.fifo_wr] = v;
    sys.fifo_wr = (sys.fifo_wr + 1) & 7;
    sys.fifo_count++;
    if (sys.dreq_len && --sys.dreq_len == 0) sys.dreq_68s = false;
    assert_dreq0();
}

u16 MARS::fifo_pop()
{
    if (sys.fifo_count == 0) return 0;
    u16 v = sys.fifo[sys.fifo_rd];
    sys.fifo_rd = (sys.fifo_rd + 1) & 7;
    sys.fifo_count--;
    return v;
}

void MARS::assert_dreq0()
{
    u32 n = sys.fifo_count;
    if (!n) return;
    msh2.dmac_dreq(0, n);
    if (sys.fifo_count) ssh2.dmac_dreq(0, sys.fifo_count);
}

u64 MARS::sh2_time_u(u32 idx) const
{
    return (idx ? ssh2 : msh2).cycle_pos() * SH7604::BUS_U;
}

u16 MARS::comm_read(u32 port, u64 t) const
{
    const comm_hist_t &h = comm_hist[port];
    for (i32 i = static_cast<i32>(h.n) - 1; i >= 0; i--)
        if (h.e[i].t <= t) return h.e[i].v;
    return h.base;
}

void MARS::comm_write(u32 port, u64 t, u16 val, u16 mask)
{
    comm_hist_t &h = comm_hist[port];
    u16 nv = static_cast<u16>((comm_read(port, t) & ~mask) | (val & mask));
    if (h.n == 8) {
        h.base = h.e[0].v;
        for (u32 i = 1; i < 8; i++) h.e[i - 1] = h.e[i];
        h.n = 7;
    }
    u32 i = h.n;
    while (i > 0 && h.e[i - 1].t > t) { h.e[i] = h.e[i - 1]; i--; }
    h.e[i] = {t, nv};
    h.n++;
    sys.comm[port] = h.e[h.n - 1].v;
}

u16 MARS::sys_word_read_shared(u32 off, u16 old, u64 t)
{
    if (off >= 0x20 && off <= 0x2E) return comm_read((off - 0x20) >> 1, t);
    return pwm.read_reg(off - 0x30, old);
}

void MARS::sys_word_write_shared(u32 off, u16 val, u16 mask, u64 t)
{
    if (off >= 0x20 && off <= 0x2E) {
        comm_write((off - 0x20) >> 1, t, val, mask);
        return;
    }
    pwm.write_reg(off - 0x30, val);
}

u16 MARS::sys_word_read_sh2(u32 off, u32 idx)
{

    const auto &s = sys.sh[idx];
    switch (off) {
        case 0x00:
            return (sys.fm ? 0x8000 : 0)
                 | (sys.aden ? 0x0200 : 0)
                 | (sys.cart_absent ? 0x0100 : 0)
                 | (sys.hen ? 0x0080 : 0)
                 | (s.en_v ? 0x0008 : 0)
                 | (s.en_h ? 0x0004 : 0)
                 | (s.en_cmd ? 0x0002 : 0)
                 | (s.en_pwm ? 0x0001 : 0);
        case 0x02: return 0;
        case 0x04: return sys.hcount;
        case 0x06:
            return (sys.fifo_count >= 8 ? 0x8000 : 0)
                 | (sys.fifo_count == 0 ? 0x4000 : 0)
                 | (sys.dreq_68s ? 0x0004 : 0)
                 | (sys.dreq_dma ? 0x0002 : 0)
                 | (sys.dreq_rv ? 0x0001 : 0);
        case 0x08: return (sys.dreq_src >> 16) & 0xFF;
        case 0x0A: return sys.dreq_src & 0xFFFE;
        case 0x0C: return (sys.dreq_dst >> 16) & 0xFF;
        case 0x0E: return sys.dreq_dst & 0xFFFF;
        case 0x10: return sys.dreq_len;
        case 0x12: return fifo_pop();
        case 0x14: case 0x16: case 0x18:
        case 0x1A: case 0x1C: return 0;
        default: break;
    }
    if (off >= 0x20) return sys_word_read_shared(off, 0, sh2_time_u(idx));
    return 0;
}

void MARS::sys_word_write_sh2(u32 off, u16 val, u32 idx)
{
    auto &s = sys.sh[idx];
    switch (off) {
        case 0x00:
            sys.fm = (val & 0x8000) != 0;
            sys.hen = (val & 0x0080) != 0;
            s.en_v = (val & 0x0008) != 0;
            s.en_h = (val & 0x0004) != 0;
            s.en_cmd = (val & 0x0002) != 0;
            s.en_pwm = (val & 0x0001) != 0;
            recompute_irl(idx);
            return;
        case 0x02: return;
        case 0x04: sys.hcount = val & 0xFF; return;
        case 0x06: sys.dreq_68s = (val & 0x0004) != 0; return;
        case 0x14: s.pend_vres = false; recompute_irl(idx); return;
        case 0x16: s.pend_v = false; recompute_irl(idx); return;
        case 0x18: s.pend_h = false; recompute_irl(idx); return;
        case 0x1A: s.pend_cmd = false; recompute_irl(idx); return;
        case 0x1C: s.pend_pwm = false; recompute_irl(idx); return;
        default: break;
    }
    if (off >= 0x20) sys_word_write_shared(off, val, 0xFFFF, sh2_time_u(idx));
}

u64 MARS::sys_read_sh2(u32 off, u8 sz, u32 idx, bool *)
{
    if (sz == 4)
        return (sys_read_sh2(off, 2, idx, nullptr) << 16) | sys_read_sh2(off + 2, 2, idx, nullptr);
    u16 w = sys_word_read_sh2(off & ~1, idx);
    if (sz == 2) return w;
    return (off & 1) ? (w & 0xFF) : (w >> 8);
}

void MARS::sys_write_sh2(u32 off, u8 sz, u64 val, u32 idx, bool *)
{
    if (sz == 4) {
        sys_write_sh2(off, 2, (val >> 16) & 0xFFFF, idx, nullptr);
        sys_write_sh2(off + 2, 2, val & 0xFFFF, idx, nullptr);
        return;
    }
    if (sz == 2) { sys_word_write_sh2(off & ~1, static_cast<u16>(val), idx); return; }
    u16 w = sys_word_read_sh2(off & ~1, idx);
    if (off & 1) w = (w & 0xFF00) | (val & 0xFF);
    else w = (w & 0x00FF) | ((val & 0xFF) << 8);
    sys_word_write_sh2(off & ~1, w, idx);
}

u16 MARS::sys_word_read_md(u32 off)
{

    switch (off) {
        case 0x00:
            return (sys.fm ? 0x8000 : 0)
                 | (sys.ren ? 0x0080 : 0)
                 | (sys.adapter_reset ? 0x0002 : 0)
                 | (sys.aden ? 0x0001 : 0);
        case 0x02:
            return (sys.sh[0].pend_cmd ? 0x0001 : 0)
                 | (sys.sh[1].pend_cmd ? 0x0002 : 0);
        case 0x04: return sys.bank & 0x3;
        case 0x06:
            return (sys.fifo_count >= 8 ? 0x0080 : 0)
                 | (sys.dreq_68s ? 0x0004 : 0)
                 | (sys.dreq_dma ? 0x0002 : 0)
                 | (sys.dreq_rv ? 0x0001 : 0);
        case 0x08: return (sys.dreq_src >> 16) & 0xFF;
        case 0x0A: return sys.dreq_src & 0xFFFE;
        case 0x0C: return (sys.dreq_dst >> 16) & 0xFF;
        case 0x0E: return sys.dreq_dst & 0xFFFF;
        case 0x10: return sys.dreq_len;
        case 0x12: return 0;
        case 0x1A: return sys.segatv_dram ? 1 : 0;
        default: break;
    }
    if (off >= 0x20) return sys_word_read_shared(off, 0, gen->scheduler.current_time() * SH7604::BUS_MCLK);
    return 0;
}

void MARS::sys_word_write_md(u32 off, u16 val)
{
    switch (off) {
        case 0x00: {
            sys.fm = (val & 0x8000) != 0;
            sys.ren = (val & 0x0080) != 0;
            sys.aden = (val & 0x0001) != 0;
            bool new_res = (val & 0x0002) != 0;
            if (sys.adapter_reset && !new_res) {
                msh2.reset();
                ssh2.reset();
            }
            sys.adapter_reset = new_res;
            return;
        }
        case 0x02:
            sys.sh[0].pend_cmd = (val & 0x0001) != 0;
            sys.sh[1].pend_cmd = (val & 0x0002) != 0;
            recompute_irl(0);
            recompute_irl(1);
            return;
        case 0x04: sys.bank = val & 0x3; return;
        case 0x06: {
            bool new_rv = (val & 0x0001) != 0;
            if (!new_rv) { msh2.rv_stall = false; ssh2.rv_stall = false; }
            sys.dreq_rv = new_rv;
            sys.dreq_dma = (val & 0x0002) != 0;
            bool new_68s = (val & 0x0004) != 0;
            if (sys.dreq_68s && !new_68s)
                sys.fifo_count = sys.fifo_rd = sys.fifo_wr = 0;
            sys.dreq_68s = new_68s;
            return;
        }
        case 0x08: sys.dreq_src = (sys.dreq_src & 0x00FFFF) | ((val & 0xFF) << 16); return;
        case 0x0A: sys.dreq_src = (sys.dreq_src & 0xFF0000) | (val & 0xFFFE); return;
        case 0x0C: sys.dreq_dst = (sys.dreq_dst & 0x00FFFF) | ((val & 0xFF) << 16); return;
        case 0x0E: sys.dreq_dst = (sys.dreq_dst & 0xFF0000) | val; return;
        case 0x10: sys.dreq_len = val & 0xFFFC; return;
        case 0x12: fifo_push(val); return;
        case 0x1A: sys.segatv_dram = (val & 1) != 0; return;
        default: break;
    }
    if (off >= 0x20) sys_word_write_shared(off, val, 0xFFFF, gen->scheduler.current_time() * SH7604::BUS_MCLK);
}

} // namespace genesis
