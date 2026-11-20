#pragma once
#include "helpers/int.h"

namespace genesis {

struct M32X_PWM {
    union {
        struct {
            u16 lmd : 2;
            u16 rmd : 2;
            u16 : 3;
            u16 rtp : 1;
            u16 tm : 4;
            u16 : 4;
        };
        u16 u{};
    } ctrl{};

    u16 cycle{};

    u16 lfifo[3]{}, rfifo[3]{};
    u32 lcount{}, lrd{}, lwr{};
    u32 rcount{}, rrd{}, rwr{};
    u16 llatch{}, rlatch{};

    u16 lch{}, rch{}, mono{};
    bool mono_flag{};

    bool ext_enable{true};
    bool ext_enable_l{true};
    bool ext_enable_r{true};

    [[nodiscard]] u16 read_reg(u32 off, u16 old) const;
    void write_reg(u32 off, u16 val);

    void reset()
    {
        ctrl.u = 0;
        cycle = 0;
        for (auto &v : lfifo) v = 0;
        for (auto &v : rfifo) v = 0;
        lcount = lrd = lwr = rcount = rrd = rwr = 0;
        llatch = rlatch = 0;
        lch = rch = mono = 0;
        mono_flag = false;
    }

    [[nodiscard]] bool l_full() const { return lcount >= 3; }
    [[nodiscard]] bool r_full() const { return rcount >= 3; }
    [[nodiscard]] bool l_empty() const { return lcount == 0; }
    [[nodiscard]] bool r_empty() const { return rcount == 0; }

    void push_l(u16 w)
    {
        w &= 0x0FFF; lch = w;
        if (lcount >= 3) { lfifo[lrd] = w; lrd = (lrd + 1) % 3; }
        else { lfifo[lwr] = w; lwr = (lwr + 1) % 3; lcount++; }
    }
    void push_r(u16 w)
    {
        w &= 0x0FFF; rch = w;
        if (rcount >= 3) { rfifo[rrd] = w; rrd = (rrd + 1) % 3; }
        else { rfifo[rwr] = w; rwr = (rwr + 1) % 3; rcount++; }
    }
    void push_mono(u16 w) { mono = w & 0x0FFF; push_l(w); push_r(w); }

    // Pulse width = Sclk cycles at max amplitude within a (cycle-1)-cycle period; values are -1
    // from what was pushed, and anything at or past the period pins the wave at max.
    void step(f32 &out_l, f32 &out_r)
    {
        if (lcount) { llatch = lfifo[lrd]; lrd = (lrd + 1) % 3; lcount--; }
        if (rcount) { rlatch = rfifo[rrd]; rrd = (rrd + 1) % 3; rcount--; }
        u32 period = (cycle - 1u) & 0xFFF;
        if (period == 0) { out_l = out_r = 0.0f; return; }
        f32 half = static_cast<f32>(period) * 0.5f;
        u32 ls = (llatch - 1u) & 0xFFF; if (ls > period) ls = period;
        u32 rs = (rlatch - 1u) & 0xFFF; if (rs > period) rs = period;
        f32 lf = (static_cast<f32>(ls) - half) / half;
        f32 rf = (static_cast<f32>(rs) - half) / half;
        out_l = (ctrl.lmd == 1) ? lf : (ctrl.lmd == 2) ? rf : 0.0f;
        out_r = (ctrl.rmd == 1) ? rf : (ctrl.rmd == 2) ? lf : 0.0f;
    }
};

}
