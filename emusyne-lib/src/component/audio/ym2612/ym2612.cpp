//
// Created by . on 10/25/24.
//

#include <cstdlib>
#include <cstdio>

#ifdef _MSC_VER
#define _USE_MATH_DEFINES // for M_PI
#endif
#include <cmath>

#include <cassert>

#include "helpers/debug.h"
#include "helpers/serialize/serialize.h"
#include "component/audio/opn/opn_fm.h"
#include "ym2612.h"

namespace YM2612 {

#define SIGNe14to32(x) (((((x) >> 13) & 1) * 0xFFFFC000) | ((x) & 0x3FFF))

#ifndef MIN
#define MIN(a,b) ((a) < (b) ? (a) : (b))
#endif

#ifndef MAX
#define MAX(a,b) ((a) > (b) ? (a) : (b))
#endif

core::core(YM2612::VARIANT in_variant, u64 *master_cycle_count_in, u64 master_wait_cycles_in) :
    variant(in_variant),
    channel{CHANNEL(this), CHANNEL(this), CHANNEL(this), CHANNEL(this), CHANNEL(this), CHANNEL(this)},
    master_cycle_count(master_cycle_count_in),
    master_wait_cycles(master_wait_cycles_in) {
    OPN_FM::ensure_tables();

    for (u32 i = 0; i < 6; i++) {
        CHANNEL *ch = &channel[i];
        ch->num = i;
        ch->left_enable = ch->right_enable = 1;
        ch->block.value = i < 3 ? 0 : 1;
        for (u32 j = 0; j < 4; j++) {
            OPERATOR *op = &ch->op[j];
            op->num = j;
            op->ch = ch;
            op->envelope.attenuation = 0x3FF;
        }
    }
    dac.sample = 0;
}


void OPERATOR::key_on(u32 val) {
    OPN_FM::key_on(*this, val);
}

void core::reset() {
    io = {};
    lfo = {};
    dac = {};
    envelope = {};
    timer_a = {};
    timer_b = {};
}

void LFO::enable(bool enabled_in)
{
    OPN_FM::lfo_enable(*this, enabled_in);
}

void LFO::freq(u8 val)
{
    OPN_FM::lfo_freq(*this, val);
}

void LFO::run()
{
    OPN_FM::lfo_run(*this);
}

u16 LFO::fm(const u8 lfo_counter, const u8 pms, const u16 f_num)
{
    return OPN_FM::lfo_fm(lfo_counter, pms, f_num);
}

u16 LFO::am(const u8 lfo_counter, const u8 ams)
{
    return OPN_FM::lfo_am(lfo_counter, ams);
}

void core::mix_sample()
{
    static constexpr i32 DAC_STEP = 0x20;
    auto ladder = [](i32 v) -> i32 {
        return v >= 0 ? v + 4 * DAC_STEP
                      : (v + DAC_STEP) - 4 * DAC_STEP;
    };

    i64 left = 0, right = 0;
    for (u32 i = 0; i < 6; i++) {
        CHANNEL &ch = channel[i];
        if (!ch.ext_enable) continue;
        const i32 smp = ladder(ch.output);
        if (ch.left_enable) left += smp;
        if (ch.right_enable) right += smp;
    }

    const i32 xl = static_cast<i32>(left);
    const i32 yl = xl - mix.dcblock.in_l + mix.dcblock.out_l - (mix.dcblock.out_l >> 9);
    mix.dcblock.in_l = xl;
    mix.dcblock.out_l = yl;

    const i32 xr = static_cast<i32>(right);
    const i32 yr = xr - mix.dcblock.in_r + mix.dcblock.out_r - (mix.dcblock.out_r >> 9);
    mix.dcblock.in_r = xr;
    mix.dcblock.out_r = yr;

    mix.left_output = static_cast<i32>((static_cast<i64>(yl + mix.filter.sample.left) * 0x250C
                                        + static_cast<i64>(mix.filter.output.left) * 0xB5E8) >> 16);
    mix.filter.sample.left = yl;
    mix.filter.output.left = mix.left_output;

    mix.right_output = static_cast<i32>((static_cast<i64>(yr + mix.filter.sample.right) * 0x250C
                                         + static_cast<i64>(mix.filter.output.right) * 0xB5E8) >> 16);
    mix.filter.sample.right = yr;
    mix.filter.output.right = mix.right_output;

    mix.mono_output = (yl + yr) >> 2;
}

i32 core::phase_compute_increment(const OPERATOR &op) const {
    return OPN_FM::phase_increment(*this, op);
}

void OPERATOR::run_phase()
{
    i32 inc = OPN_FM::phase_increment(*ch->ym2612, *this);
    phase.counter = (phase.counter + inc) & 0xFFFFF;
    phase.output = phase.counter >> 10;
}

void OPERATOR::run_env_ssg()
{
    OPN_FM::run_env_ssg(*this);
}

void OPERATOR::run_env()
{
    OPN_FM::run_env(*ch->ym2612, *this);
}

u16 OPERATOR::attenuation() const {
    return OPN_FM::attenuation(*this);
}

i16 OPERATOR::run_output(i32 mod_input)
{
    return OPN_FM::run_output(*ch->ym2612, *this, mod_input);
}

void CHANNEL::run()
{
    OPN_FM::run_channel<OPN_FM::ym2612_output_traits>(*ym2612, *this);
    return;
    for (u32 opn = 0; opn < 4; opn++) {
        OPERATOR &mop = op[opn];
        mop.run_phase();
        mop.run_env();

        mop.lfo_counter = ym2612->lfo.counter;
        mop.ams = ams;
    }
    // Update phases
    i32 input0 = 0;
    if (feedback) {
        input0 = (op0_prior[0] + op0_prior[1]) >> (9 - feedback);
    }

    auto carrier = [](i32 v) -> i32 { return v & ~0x1F; };

    // Apply algorithm
    i32 out=0;
    switch(algorithm) {
        case 0: // S0 -> S1 -> S2 -> S3. // but they calculate 0-2-1-3
            op[0].run_output(input0); // run 0
            op[2].run_output(op[1].output); // run 2 with OLD 1
            op[1].run_output(op[0].output); // run 1 with new 1
            out = carrier(op[3].run_output(op[2].output));
            break;
        case 1: // (S0 + S1) -> S2 -> S3.   1 3 2 4
            op[2].run_output(op[0].output + op[1].output);
            op[0].run_output(input0);
            op[1].run_output(0);
            out = carrier(op[3].run_output(op[2].output));
            break;
        case 2: // S0 + (S1 -> S2) -> S3
            op[0].run_output(input0); // S1
            op[2].run_output(op[1].output);
            op[1].run_output(0);
            out = carrier(op[3].run_output(op[0].output + op[2].output));
            break;
        case 3: // (S0 -> S1) + S2 -> S3
            op[0].run_output(input0);
            op[2].run_output(0);
            out = carrier(op[3].run_output(op[1].output + op[2].output));
            op[1].run_output(op[0].output);
            break;
        case 4: // (S0->S1) + (S2->S3)
            op[0].run_output(input0);
            out = carrier(op[1].run_output(op[0].output));
            op[2].run_output(0);
            out += carrier(op[3].run_output(op[2].output));
            break;
        case 5: // S0 -> all(S1 + S2 + S3)
            out = carrier(op[2].run_output(op[0].output));
            op[0].run_output(input0);
            out += carrier(op[1].run_output(op[0].output));
            out += carrier(op[3].run_output(op[0].output));
            break;
        case 6: // (S0->S1) + S2 + S3
            op[0].run_output(input0);
            out = carrier(op[1].run_output(op[0].output));
            out += carrier(op[2].run_output(0));
            out += carrier(op[3].run_output(0));
            break;
        case 7: // add all 4
            out = carrier(op[0].run_output(input0));
            out += carrier(op[2].run_output(0));
            out += carrier(op[1].run_output(0));
            out += carrier(op[3].run_output(0));
            break;
        default:
            NOGOHERE;
    }
    if (out < -8192) out = -8192;
    if (out > 8160) out = 8160; // 9-bit signed DAC range (-256..255) scaled by 0x20
    output = out;
    op0_prior[0] = op0_prior[1];
    op0_prior[1] = op[0].output;
}

u32 core::cycle_timers()
{
    u32 retval = 0;
    if (timer_a.enable) {
        timer_a.counter = (timer_a.counter + 1) & 0x3FF; // 10 bits
        if (!timer_a.counter) {
            retval = 1;
            timer_a.counter = timer_a.period;
            timer_a.line |= timer_a.irq;
        }
    }

    timer_b.divider = (timer_b.divider + 1) & 15;
    if (!timer_b.divider) {
        if (timer_b.enable) {
            timer_b.counter = (timer_b.counter + 1) & 0xFF;
            if (!timer_b.counter) {
                timer_b.counter = timer_b.period;
                timer_b.line |= timer_b.irq;
            }
        }
    }
    return retval;
}

void core::cycle()
{
    // Advance global EG timer -- matches Nuked's quotient/shift_lock mechanism.
    // Ticks once every 3 calls; shift_lock encodes the lowest set bit of the timer
    // so each operator can determine its update rate exactly as the hardware does.
    eg_global.quotient = (eg_global.quotient + 1) % 3;
    eg_global.tick = (eg_global.quotient == 0);
    if (eg_global.tick) {
        eg_global.timer_low = eg_global.timer & 3;
        eg_global.timer = (eg_global.timer + 1) & 0xFFF;
        if (eg_global.timer == 0) {
            eg_global.shift_lock = 0;
        } else {
            u16 t = eg_global.timer;
            eg_global.shift_lock = 1;
            while (!(t & 1)) { eg_global.shift_lock++; t >>= 1; }
        }
    }

    lfo.run();
    u32 a_overflowed = cycle_timers();

    if (io.csm_enabled && a_overflowed && false) {
        // Man this chip is odd at times
        printf("\nCSM WHAT?");
        CHANNEL &ch = channel[2];
        for (u32 opn = 0; opn < 4; opn++) {
            OPERATOR &op = ch.op[opn];
            if (op.envelope.state == EP_release) {
                op.key_on(1);
                op.key_on(0);
            }
        }
    }

    channel[0].run();
    channel[1].run();
    channel[2].run();
    channel[3].run();
    channel[4].run();
    channel[5].run();
    if (dac.enable) channel[5].output = dac.sample;
    mix_sample();
}

i16 core::sample_channel(const u32 ch) const {
    // Return an i16
    return channel[ch].output;
}

void core::serialize(serialized_state &m_state)
{
#define S(x) Sadd(m_state, &(x), sizeof(x))
    S(lfo);
    for (auto &ch : channel) {
        S(ch.mode);
        S(ch.op0_prior);
        S(ch.left_enable);
        S(ch.right_enable);
        S(ch.output);
        S(ch.algorithm);
        S(ch.feedback);
        S(ch.pms);
        S(ch.ams);
        S(ch.f_num);
        S(ch.block);
        for (auto &op : ch.op) {
            S(op.am_enable);
            S(op.lfo_counter);
            S(op.ams);
            S(op.output);
            S(op.f_num);
            S(op.block);
            S(op.phase);
            S(op.envelope);
            S(op.keyon);
        }
    }
    S(eg_global);
    S(io);
    S(status);
    S(dac);
    S(clock);
    S(envelope);
    S(timer_a);
    S(timer_b);
    S(mix.filter);
    S(mix.dcblock);
#undef S
}

void core::deserialize(serialized_state &m_state)
{
#define L(x) Sload(m_state, &(x), sizeof(x))
    L(lfo);
    for (auto &ch : channel) {
        L(ch.mode);
        L(ch.op0_prior);
        L(ch.left_enable);
        L(ch.right_enable);
        L(ch.output);
        L(ch.algorithm);
        L(ch.feedback);
        L(ch.pms);
        L(ch.ams);
        L(ch.f_num);
        L(ch.block);
        for (auto &op : ch.op) {
            L(op.am_enable);
            L(op.lfo_counter);
            L(op.ams);
            L(op.output);
            L(op.f_num);
            L(op.block);
            L(op.phase);
            L(op.envelope);
            L(op.keyon);
        }
    }
    L(eg_global);
    L(io);
    L(status);
    L(dac);
    L(clock);
    L(envelope);
    L(timer_a);
    L(timer_b);
    L(mix.filter);
    L(mix.dcblock);
#undef L
}

void OPERATOR::update_env_key_scale_rate(u16 f_num_in, u16 block_in)
{
    OPN_FM::update_key_rate(*this, f_num_in, block_in);
}

void OPERATOR::update_freq(u16 f_num_in, u16 block_in)
{
    phase.f_num = f_num_in;
    phase.block = block_in;
    update_env_key_scale_rate(f_num_in, block_in);
}

void CHANNEL::update_phase_generators()
{
    OPN_FM::update_phase_generators(*this);
    return;
    if ((num == 2) && (mode == YFM_multiple)) {
        for (u32 opn = 0; opn < 3; opn++) {
            OPERATOR &mop = op[opn];
            mop.update_freq(mop.f_num.value, mop.block.value);
        }
        OPERATOR &mop = op[3];
        mop.update_freq(f_num.value, block.value);
        return;
    }
    for (u32 opn = 0; opn < 4; opn++) {
        OPERATOR &mop = op[opn];
        mop.update_freq(f_num.value, block.value);
    }
}

void OPERATOR::update_key_scale(u8 val)
{
    envelope.key_scale = val;
    update_env_key_scale_rate(phase.f_num, phase.block);
}

void core::write_ch_reg(u8 val, u32 bch)
{
    u32 chn = bch + (io.addr & 3);
    CHANNEL &ch = channel[chn];
    switch(io.addr) {
        case 0xA0:
        case 0xA1:
        case 0xA2: {
            ch.f_num.value = ch.f_num.latch | val;
            ch.block.value = ch.block.latch;
            ch.update_phase_generators();
            return; }
        case 0xA4:
        case 0xA5:
        case 0xA6:
            ch.f_num.latch = (val & 7) << 8;
            ch.block.latch = (val >> 3) & 7;
            return;

        case 0xA8:
        case 0xA9:
        case 0xAA: {
            u32 chi = bch + 2;
            u32 oi = 0;
            switch(io.addr) {
                case 0xA8:
                    oi = 2;
                    break;
                case 0xA9:
                    oi = 0;
                    break;
                case 0xAA:
                    oi = 1;
                    break;
                default: break;
            }
            CHANNEL &che = channel[chi];
            OPERATOR &op = che.op[oi];
            op.f_num.value = op.f_num.latch | val;
            op.block.value = op.block.latch;
            if (che.mode == CHANNEL::YFM_multiple)
                che.update_phase_generators();
            return; }
        case 0xAC:
        case 0xAD:
        case 0xAE: {
            u32 chi = bch + 2;
            u32 oi = 0;
            switch(io.addr) {
                case 0xAC:
                    oi = 2;
                    break;
                case 0xAD:
                    oi = 0;
                    break;
                case 0xAE:
                    oi = 1;
                    break;
                default: break;
            }
            CHANNEL &che = channel[chi];
            OPERATOR &op = che.op[oi];
            op.f_num.latch = (val & 7) << 8;
            op.block.latch = (val >> 3) & 7;

            return; }

        case 0xB0:
        case 0xB1:
        case 0xB2: {
            ch.algorithm = val & 7;
            ch.feedback = (val >> 3) & 7;
            return; }

        case 0xB4:
        case 0xB5:
        case 0xB6:
            ch.pms = val & 7;
            ch.ams = (val >> 4) & 3;
            ch.right_enable = (val >> 6) & 1;
            ch.left_enable = (val >> 7) & 1;
            return;
        default: break;
    }
}

void core::write_op_reg(u8 val, u32 bch)
{
    u32 offset = io.addr & 3;
    if (offset == 3) return;

    u32 chn = bch + offset;
    u32 opn = ((io.addr & 8) >> 3) | ((io.addr & 4) >> 1);
    CHANNEL &ch = channel[chn];
    OPERATOR &op = ch.op[opn];
    switch(io.addr >> 4) {
        case 3:
            op.phase.multiple = val & 15;
            op.phase.detune = (val >> 4) & 7;
            return;
        case 4:
            op.envelope.total_level = val & 0x7F;
            return;
        case 5:
            op.envelope.attack_rate = val & 0x1F;
            op.update_key_scale(val >> 6);
            return;
        case 6:
            op.envelope.decay_rate = val & 0x1F;
            op.am_enable = (val >> 7) & 1;
            return;
        case 7:
            op.envelope.sustain_rate = val & 0x1F;
            return;
        case 8:
            op.envelope.release_rate = val & 15;
            op.envelope.sustain_level = val >> 4;
            return;
        case 9:
            op.envelope.ssg.hold = val & 1;
            op.envelope.ssg.alternate = (val >> 1) & 1;
            op.envelope.ssg.attack = (val >> 2) & 1;
            op.envelope.ssg.enabled = (val >> 3) & 1;
            return;
        default: break;
    }
}

void core::write_group1(u8 val)
{
    status.busy_until = (*master_cycle_count) + master_wait_cycles;
    switch(io.addr) {
        case 0x22:
            lfo.enable((val >> 3) & 1);
            lfo.freq(val & 7);
            return;
        case 0x24: // TMRA upper 8
            timer_a.period = (timer_a.period & 3) | (val << 2);
            return;
        case 0x25: // //TMRA lower 2
            timer_a.period = (timer_a.period & 0x3FC) | (val & 3);
            return;
        case 0x26:
            timer_b.period = val;
            return;
        case 0x27: {
            if (!timer_a.enable && (val & 1)) timer_a.counter = timer_a.period;
            if (!timer_b.enable && (val & 2)) {
                timer_b.counter = timer_b.period;
                timer_b.divider = 0;
            }

            timer_a.enable = (val & 1);
            timer_b.enable = (val >> 1) & 1;
            timer_a.irq = (val >> 2) & 1;
            timer_b.irq = (val >> 3) & 1;

            if (val & 0x10) timer_a.line = 0;
            if (val & 0x20) timer_b.line = 0;

            io.csm_enabled = (val >> 6) == 2;

            CHANNEL &ch = channel[2];
            ch.mode = (val & 0xC0) ? CHANNEL::YFM_multiple : CHANNEL::YFM_single;
            ch.update_phase_generators();
            return; }
        case 0x28: {
            const u32 bchn = (val & 4) ? 3 : 0;
            const u32 offset = val & 3;
            if (offset < 3) {
                const u32 chn = bchn + offset;
                CHANNEL &ch = channel[chn];
                ch.op[0].key_on((val >> 4) & 1);
                ch.op[1].key_on((val >> 5) & 1);
                ch.op[2].key_on((val >> 6) & 1);
                ch.op[3].key_on((val >> 7) & 1);
            }
            return; }
        case 0x2A:
            dac.sample = (static_cast<i32>(val) - 128) << 6;
            return;
        case 0x2B:
            dac.enable = (val >> 7) & 1;
            return;
    }
    if ((io.addr >= 0x30) && (io.addr < 0xA0)) {
        write_op_reg(val, 0);
        return;
    }
    else if ((io.addr >= 0xA0) && (io.addr < 0xC0)) {
        write_ch_reg(val, 0);
        return;
    }

    printf("\nWRITE UNKNOWN YM2612 REG grp:0 addr:%d val:%02x", io.addr, val);
}

void core::write_group2(u8 val)
{
    status.busy_until = (*master_cycle_count) + master_wait_cycles;

    if ((io.addr >= 0x30) && (io.addr < 0xA0)) {
        write_op_reg(val, 3);
        return;
    }
    else if ((io.addr >= 0xA0) && (io.addr < 0xC0)) {
        write_ch_reg(val, 3);
        return;
    }

    printf("\nWRITE UNKNOWN YM2612 REG grp:1 addr:%d val:%02x", io.addr, val);
}

void core::write(u32 addr, u8 val)
{
    /*$4000: Address port + Set group 1 flag
    $4002: Address port + Set group 2 flag
    $4001 / $4003: Data port*/
    switch(addr & 3) {
        case 1:
        case 3:
            if (io.group == 1) write_group2(val);
            else write_group1(val);
            return;
        case 0:
            io.group = 0;
            io.addr = val;
            return;
        case 2:
            io.group = 1;
            io.addr = val;
            return;
        default: break;
    }
}

u8 core::read(u32 addr, u32 old, bool has_effect) const {
    addr &= 3;
    u32 v = 0;
    if (addr == 0) {
        v = ((*master_cycle_count) < status.busy_until) << 7;
        v |= timer_b.line << 1;
        v |= timer_a.line;
    }
    return v;
}

}
