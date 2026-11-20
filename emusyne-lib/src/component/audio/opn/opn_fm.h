#pragma once

#include <cmath>
#include <cstdio>

#include "helpers/debug.h"
#include "helpers/int.h"

// The YM2612's 9-bit carrier/DAC quantisation.
namespace OPN_FM {

inline u16 sine[0x200]{};
inline u16 pow2[0x100]{};
inline bool tables_ready{};

inline constexpr i32 detune_table[32][4] = {
    {0, 0, 1, 2}, {0, 0, 1, 2}, {0, 0, 1, 2}, {0, 0, 1, 2}, {0, 1, 2, 2}, {0, 1, 2, 3}, {0, 1, 2, 3}, {0, 1, 2, 3},
    {0, 1, 2, 4}, {0, 1, 3, 4}, {0, 1, 3, 4}, {0, 1, 3, 5}, {0, 2, 4, 5}, {0, 2, 4, 6}, {0, 2, 4, 6}, {0, 2, 5, 7},
    {0, 2, 5, 8}, {0, 3, 6, 8}, {0, 3, 6, 9}, {0, 3, 7, 10}, {0, 4, 8, 11}, {0, 4, 8, 12}, {0, 4, 9, 13}, {0, 5, 10, 14},
    {0, 5, 11, 16}, {0, 6, 12, 17}, {0, 6, 13, 19}, {0, 7, 14, 20}, {0, 8, 16, 22}, {0, 8, 16, 22}, {0, 8, 16, 22}, {0, 8, 16, 22},
};

inline constexpr u8 eg_stephi[4][4] = {
    {0, 0, 0, 0}, {1, 0, 0, 0}, {1, 0, 1, 0}, {1, 1, 1, 0},
};

inline constexpr u32 pg_lfo_sh1[8][8] = {
    {7, 7, 7, 7, 7, 7, 7, 7}, {7, 7, 7, 7, 7, 7, 7, 7}, {7, 7, 7, 7, 7, 7, 1, 1}, {7, 7, 7, 7, 1, 1, 1, 1},
    {7, 7, 7, 1, 1, 1, 1, 0}, {7, 7, 1, 1, 0, 0, 0, 0}, {7, 7, 1, 1, 0, 0, 0, 0}, {7, 7, 1, 1, 0, 0, 0, 0},
};

inline constexpr u32 pg_lfo_sh2[8][8] = {
    {7, 7, 7, 7, 7, 7, 7, 7}, {7, 7, 7, 7, 2, 2, 2, 2}, {7, 7, 7, 2, 2, 2, 7, 7}, {7, 7, 2, 2, 7, 7, 2, 2},
    {7, 7, 2, 7, 7, 7, 2, 7}, {7, 7, 7, 2, 7, 7, 2, 1}, {7, 7, 7, 2, 7, 7, 2, 1}, {7, 7, 7, 2, 7, 7, 2, 1},
};

inline void ensure_tables() {
    if (tables_ready) return;
    tables_ready = true;
    for (u32 mn = 0; mn < 0x200; mn++) {
        u32 i = ((mn & 0x100) ? (~mn) : mn) & 0xFF;
        f64 n = static_cast<f64>((i << 1) | 1);
        sine[mn] = static_cast<u16>(round(-log2(sin(n / 512.0 * 3.14159265358979323846 / 2.0)) * 256.0));
    }
    for (u32 i = 0; i < 256; i++)
        pow2[i] = static_cast<u16>(round(std::pow(2.0, -static_cast<f64>(i + 1) / 256.0) * 2048.0));
}

inline u8 scale_key_code(u16 f_num, u8 block) {
    u32 f11 = (f_num >> 10) & 1, f10 = (f_num >> 9) & 1;
    u32 f9 = (f_num >> 8) & 1, f8 = (f_num >> 7) & 1;
    return (block << 2) | (f11 << 1) | ((f11 && (f10 || f9 || f8)) || (!f11 && f10 && f9 && f8));
}

inline u16 attenuation_to_amplitude(u16 attenuation) {
    ensure_tables();
    i32 int_part = (attenuation >> 8) & 0x1F;
    if (int_part > 12) return 0;
    return (pow2[attenuation & 0xFF] << 2) >> int_part;
}

template<class Lfo> inline void lfo_enable(Lfo &lfo, bool enabled) {
    lfo.enabled = enabled;
    if (!enabled) lfo.counter = 0;
}

template<class Lfo> inline void lfo_freq(Lfo &lfo, u8 val) {
    static constexpr i32 dividers[8] = {108, 77, 71, 67, 62, 44, 8, 5};
    lfo.period = dividers[val];
}

template<class Lfo> inline void lfo_run(Lfo &lfo) {
    lfo.divider++;
    if (lfo.divider >= lfo.period) {
        lfo.divider = 0;
        if (lfo.enabled) lfo.counter = (lfo.counter + 1) & 0x7F;
    }
}

inline u16 lfo_fm(u8 counter, u8 pms, u16 f_num) {
    if (pms == 0) return f_num << 1;
    u32 fnum = f_num, fnum_h = fnum >> 4;
    fnum <<= 1;
    u8 l = (counter >> 2) & 0x0F;
    if (l & 8) l ^= 0x0F;
    u32 fm = (fnum_h >> pg_lfo_sh1[pms][l]) + (fnum_h >> pg_lfo_sh2[pms][l]);
    if (pms > 5) fm <<= pms - 5;
    fm >>= 2;
    return counter & 0x40 ? (fnum - fm) & 0xFFF : (fnum + fm) & 0xFFF;
}

inline u16 lfo_am(u8 counter, u8 ams) {
    u16 a = (counter & 0x40) ? (counter & 0x3F) : (0x3F - counter);
    a <<= 1;
    switch (ams) { case 0: return 0; case 1: return a >> 3; case 2: return a >> 1; case 3: return a; default: NOGOHERE; }
}

template<class Chip, class Op> inline i32 phase_increment(const Chip &chip, const Op &op) {
    u32 mfn = lfo_fm(chip.lfo.counter, op.ch->pms, op.phase.f_num);
    u32 shifted = (mfn << op.phase.block) >> 2;
    u32 key_code = scale_key_code(op.phase.f_num, op.phase.block);
    u32 mag = detune_table[key_code][op.phase.detune & 3];
    u32 f = ((op.phase.detune & 4) ? shifted - mag : shifted + mag) & 0x1FFFF;
    return op.phase.multiple ? f * op.phase.multiple : f >> 1;
}

template<class Op> inline void key_on(Op &op, u32 val) {
    auto &e = op.envelope;
    using State = decltype(e.state);
    if (val) {
        if (!op.keyon || static_cast<i32>(e.state) == 3) {
            op.keyon = 1; op.phase.counter = 0;
            u32 rate = 2 * e.attack_rate + e.key_scale_rate;
            if (rate >= 62) { e.state = static_cast<State>(1); e.attenuation = 0; }
            else e.state = static_cast<State>(0);
            e.ssg.invert_output = 0;
        }
    } else {
        if (e.ssg.enabled && static_cast<i32>(e.state) != 3 && e.ssg.invert_output != e.ssg.attack)
            e.attenuation = (0x200 - e.attenuation) & 0x3FF;
        e.state = static_cast<State>(3); op.keyon = 0;
    }
}

template<class Op> inline void run_env_ssg(Op &op) {
    auto &e = op.envelope;
    using State = decltype(e.state);
    if (e.attenuation < 0x200) return;
    if (e.ssg.alternate) {
        if (e.ssg.hold) e.ssg.invert_output = 1; else e.ssg.invert_output ^= 1;
    } else if (!e.ssg.hold) op.phase.counter = 0;
    i32 state = static_cast<i32>(e.state);
    if (!e.ssg.hold && (state == 1 || state == 2)) {
        if (2 * e.attack_rate + e.key_scale_rate >= 62) { e.attenuation = 0; e.state = static_cast<State>(1); }
        else e.state = static_cast<State>(0);
    } else if (state == 3 || (state != 0 && e.ssg.invert_output == e.ssg.attack)) e.attenuation = 0x3FF;
}

template<class Chip, class Op> inline void run_env(Chip &chip, Op &op) {
    auto &e = op.envelope;
    using State = decltype(e.state);
    if (e.ssg.enabled) run_env_ssg(op);
    if (!chip.eg_global.tick) return;
    i32 sustain = e.prev_sustain_level == 15 ? 0x3E0 : static_cast<i32>(e.prev_sustain_level << 5);
    e.prev_sustain_level = e.sustain_level;
    i32 state = static_cast<i32>(e.state);
    if (state == 0 && e.attenuation == 0) { e.state = static_cast<State>(1); state = 1; }
    if (state == 1 && (e.attenuation & ~0xF) == sustain) { e.state = static_cast<State>(2); state = 2; }
    u32 r = state == 0 ? e.attack_rate : state == 1 ? e.decay_rate : state == 2                                ? e.sustain_rate : (e.release_rate << 1) + 1;
    i32 rate = r == 0 ? 0 : 2 * r + e.key_scale_rate;
    if (rate > 63) rate = 63;
    u8 inc = 0;
    if (rate > 0) {
        if (rate < 48) {
            u8 sum = ((rate >> 2) + chip.eg_global.shift_lock) & 0x0F;
            if (sum == 12) inc = 1; else if (sum == 13) inc = (rate >> 1) & 1; else if (sum == 14) inc = rate & 1;
        } else {
            inc = eg_stephi[rate & 3][chip.eg_global.timer_low] + (rate >> 2) - 11;
            if (inc > 4) inc = 4;
        }
    }
    if (!inc) return;
    i32 delta = 1 << (inc - 1);
    if (state == 0) e.attenuation += ((~e.attenuation) * delta) >> 4; else e.attenuation += delta;
    if (e.attenuation < 0) e.attenuation = 0;
    if (e.attenuation > 0x3FF) e.attenuation = 0x3FF;
}

template<class Op> inline u16 attenuation(const Op &op) {
    const auto &e = op.envelope;
    u16 a = e.ssg.enabled && static_cast<i32>(e.state) != 3 && e.ssg.invert_output != e.ssg.attack
              ? (0x200 - e.attenuation) & 0x3FF : e.attenuation;
    a += e.total_level << 3;
    return a > 0x3FF ? 0x3FF : a;
}

template<class Chip, class Op> inline i16 run_output(const Chip &, Op &op, i32 mod_input) {
    ensure_tables();
    u16 phase = (op.phase.output + ((mod_input & 0xFFFFFFFE) >> 1)) & 0x3FF;
    i32 env = attenuation(op);
    if (op.am_enable) {
        env += lfo_am(op.lfo_counter, op.ams);
        if (env < 0) env = 0;
        if (env > 0x3FF) env = 0x3FF;
    }
    i32 amplitude = attenuation_to_amplitude(sine[phase & 0x1FF] + (env << 2)) & 0x7FFF;
    op.output = phase & 0x200 ? -amplitude : amplitude;
    return op.output;
}

template<class Op> inline void update_key_rate(Op &op, u16 f_num, u16 block) {
    op.envelope.key_scale_rate = scale_key_code(f_num, block) >> (3 - op.envelope.key_scale);
}

template<class Channel> inline void update_phase_generators(Channel &ch) {
    if (ch.num == 2 && static_cast<i32>(ch.mode) != 0) {
        for (u32 i = 0; i < 3; i++) ch.op[i].update_freq(ch.op[i].f_num.value, ch.op[i].block.value);
        ch.op[3].update_freq(ch.f_num.value, ch.block.value);
    } else for (auto &op : ch.op) op.update_freq(ch.f_num.value, ch.block.value);
}

struct ym2612_output_traits { static i32 carrier(i32 v) { return v & ~0x1F; } static i32 clamp(i32 v) { return v < -8192 ? -8192 : v > 8160 ? 8160 : v; } };
struct ym2610_output_traits { static i32 carrier(i32 v) { return v; } static i32 clamp(i32 v) { return v < -8192 ? -8192 : v > 8191 ? 8191 : v; } };

template<class Traits, class Chip, class Channel> inline void run_channel(Chip &chip, Channel &ch) {
    for (auto &op : ch.op) { op.run_phase(); op.run_env(); op.lfo_counter = chip.lfo.counter; op.ams = ch.ams; }
    i32 input0 = ch.feedback ? (ch.op0_prior[0] + ch.op0_prior[1]) >> (9 - ch.feedback) : 0;
    auto c = [](i32 value) { return Traits::carrier(value); };
    auto &o = ch.op;
    i32 out = 0;
    switch (ch.algorithm) {
        case 0: o[0].run_output(input0); o[2].run_output(o[1].output); o[1].run_output(o[0].output); out = c(o[3].run_output(o[2].output)); break;
        case 1: o[2].run_output(o[0].output + o[1].output); o[0].run_output(input0); o[1].run_output(0); out = c(o[3].run_output(o[2].output)); break;
        case 2: o[0].run_output(input0); o[2].run_output(o[1].output); o[1].run_output(0); out = c(o[3].run_output(o[0].output + o[2].output)); break;
        case 3: o[0].run_output(input0); o[2].run_output(0); out = c(o[3].run_output(o[1].output + o[2].output)); o[1].run_output(o[0].output); break;
        case 4: o[0].run_output(input0); out = c(o[1].run_output(o[0].output)); o[2].run_output(0); out += c(o[3].run_output(o[2].output)); break;
        case 5: out = c(o[2].run_output(o[0].output)); o[0].run_output(input0); out += c(o[1].run_output(o[0].output)); out += c(o[3].run_output(o[0].output)); break;
        case 6: o[0].run_output(input0); out = c(o[1].run_output(o[0].output)); out += c(o[2].run_output(0)); out += c(o[3].run_output(0)); break;
        case 7: out = c(o[0].run_output(input0)); out += c(o[2].run_output(0)); out += c(o[1].run_output(0)); out += c(o[3].run_output(0)); break;
        default: NOGOHERE;
    }
    ch.output = Traits::clamp(out);
    ch.op0_prior[0] = ch.op0_prior[1]; ch.op0_prior[1] = o[0].output;
}

} // namespace OPN_FM
