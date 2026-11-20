#include "ymf262.h"

#include <algorithm>

#include "component/audio/opn/opn_fm.h"

namespace YMF262 {
namespace {
constexpr u8 operator_map[32] = {
    0, 1, 2, 3, 4, 5, 0xFF, 0xFF, 6, 7, 8, 9, 10, 11, 0xFF, 0xFF,
    12, 13, 14, 15, 16, 17, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
};
constexpr u8 modulator[9] = {0, 1, 2, 6, 7, 8, 12, 13, 14};
constexpr u8 carrier[9] = {3, 4, 5, 9, 10, 11, 15, 16, 17};
constexpr u8 multiple_x2[16] = {1, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20, 20, 24, 24, 30, 30};

i32 clamp_sample(i32 value) { return std::clamp(value, -32768, 32767); }
}

core::core() { reset(); }

void core::reset() {
    regs = {};
    op = {};
    channel = {};
    for (auto &slot : op) { slot.attenuation = 0x3FF; slot.ksl_tl = 0x3F; slot.state = env_state::release; }
    for (auto &ch : channel) ch.left = ch.right = true;
    timer[0] = {}; timer[1] = {};
    address[0] = address[1] = status = four_op_enable = rhythm = 0;
    opl3_mode = false;
    envelope_counter = tremolo_counter = vibrato_counter = sample_fraction = 0;
    noise = 1;
    native_left = native_right = 0;
    operators_active = false;
    OPN_FM::ensure_tables();
}

u8 core::read(u8 port) const {
    return (port & 1) ? 0xFF : status;
}

void core::write(u8 port, u8 value) {
    const u8 bank = (port >> 1) & 1;
    if (!(port & 1)) address[bank] = value;
    else write_register(bank, address[bank], value);
}

i32 core::operator_index(u8 bank, u8 offset) {
    const u8 mapped = operator_map[offset & 31];
    return mapped == 0xFF ? -1 : mapped + bank * 18;
}

void core::set_key(u8 bank, u8 number, bool key) {
    auto &ch = channel[bank * 9 + number];
    if (ch.keyed == key) return;
    ch.keyed = key;
    const u8 slots[2] = {modulator[number], carrier[number]};
    for (u8 index : slots) {
        auto &slot = op[bank * 18 + index];
        slot.keyed = key;
        if (key) operators_active = true;
        slot.state = key ? env_state::attack : env_state::release;
        if (key) slot.phase = 0;
    }
}

void core::update_channel(u8 bank, u8 number) {
    auto &ch = channel[bank * 9 + number];
    ch.f_number = regs[bank][0xA0 + number] | static_cast<u16>(regs[bank][0xB0 + number] & 3) << 8;
    ch.block = (regs[bank][0xB0 + number] >> 2) & 7;
    ch.feedback = (regs[bank][0xC0 + number] >> 1) & 7;
    ch.additive = regs[bank][0xC0 + number] & 1;
    ch.left = !opl3_mode || (regs[bank][0xC0 + number] & 0x10);
    ch.right = !opl3_mode || (regs[bank][0xC0 + number] & 0x20);
    set_key(bank, number, regs[bank][0xB0 + number] & 0x20);
}

void core::write_register(u8 bank, u8 reg, u8 value) {
    regs[bank][reg] = value;
    if (bank == 0 && reg == 2) { timer[0].value = value; return; }
    if (bank == 0 && reg == 3) { timer[1].value = value; return; }
    if (bank == 0 && reg == 4) {
        if (value & 0x80) status = 0;
        timer[0].masked = value & 0x40; timer[1].masked = value & 0x20;
        for (u8 i = 0; i < 2; ++i) {
            timer[i].enabled = value & (1 << i);
        }
        return;
    }
    if (bank == 1 && reg == 4) { four_op_enable = value & 0x3F; return; }
    if (bank == 1 && reg == 5) {
        opl3_mode = value & 1;
        for (u8 b = 0; b < 2; ++b) for (u8 ch = 0; ch < 9; ++ch) update_channel(b, ch);
        return;
    }
    if (bank == 0 && reg == 0xBD) {
        rhythm = value;
        const u8 rhythm_slots[5] = {13, 17, 14, 16, 12}; // HH, CYM, TOM, SD, bass-drum modulator
        const u8 rhythm_bits[5] = {0, 1, 2, 3, 4};
        for (u8 i = 0; i < 5; ++i) {
            auto &slot = op[rhythm_slots[i]];
            const bool key = (value & 0x20) && (value & (1 << rhythm_bits[i]));
            if (slot.keyed == key) continue;
            slot.keyed = key;
            if (key) operators_active = true;
            slot.state = key ? env_state::attack : env_state::release;
            if (key) slot.phase = 0;
        }
        auto &bass_carrier = op[15];
        const bool bass_key = (value & 0x30) == 0x30;
        bass_carrier.keyed = bass_key;
        if (bass_key) operators_active = true;
        bass_carrier.state = bass_key ? env_state::attack : env_state::release;
        if (bass_key) bass_carrier.phase = 0;
        return;
    }
    if ((reg >= 0xA0 && reg <= 0xA8) || (reg >= 0xB0 && reg <= 0xB8) || (reg >= 0xC0 && reg <= 0xC8)) {
        update_channel(bank, reg & 15); return;
    }
    const u8 group = reg & 0xE0;
    if (group != 0x20 && group != 0x40 && group != 0x60 && group != 0x80 && group != 0xE0) return;
    const i32 index = operator_index(bank, reg);
    if (index < 0) return;
    auto &slot = op[index];
    if (group == 0x20) slot.am_vib_eg_ksr_mul = value;
    else if (group == 0x40) slot.ksl_tl = value;
    else if (group == 0x60) slot.ar_dr = value;
    else if (group == 0x80) slot.sl_rr = value;
    else slot.waveform = value & (opl3_mode ? 7 : 3);
}

void core::timer_overflow(u8 timer_number) {
    const u8 i = timer_number & 1;
    if (!timer[i].enabled) return;
    status |= static_cast<u8>(i ? 0x20 : 0x40);
    if (!timer[i].masked) status |= 0x80;
}

void core::clock_envelope(op_t &slot, const channel_t &ch) {
    u8 rate = 0;
    if (slot.state == env_state::attack) rate = slot.ar_dr >> 4;
    else if (slot.state == env_state::decay) rate = slot.ar_dr & 15;
    else if (slot.state == env_state::release || !(slot.am_vib_eg_ksr_mul & 0x20)) rate = slot.sl_rr & 15;
    if (!rate) return;
    if (slot.am_vib_eg_ksr_mul & 0x10) rate = std::min<u8>(15, rate + (ch.block >> 1));
    const u32 period = 1u << (15 - rate);
    if (envelope_counter & (period - 1)) return;
    if (slot.state == env_state::attack) {
        slot.attenuation -= std::max(1, (slot.attenuation + 7) >> 3);
        if (slot.attenuation <= 0) { slot.attenuation = 0; slot.state = env_state::decay; }
    } else {
        slot.attenuation = std::min(0x3FF, slot.attenuation + 1);
        const i32 sustain = (slot.sl_rr >> 4) == 15 ? 0x3FF : (slot.sl_rr >> 4) << 5;
        if (slot.state == env_state::decay && slot.attenuation >= sustain) slot.state = env_state::sustain;
    }
}

i32 core::waveform_attenuation(u8 shape, u16 &phase) {
    shape &= 7;
    if (shape == 1 && (phase & 0x200)) return 0x7FFF;
    if (shape == 2) phase &= 0x1FF;
    if (shape == 3 && (phase & 0x100)) return 0x7FFF;
    if (shape == 4) phase = (phase << 1) & 0x3FF;
    if (shape == 5) phase = (phase << 1) & 0x1FF;
    if (shape == 6) return 0;
    if (shape == 7) return (phase & 0x1FF) << 3;
    return OPN_FM::sine[phase & 0x1FF];
}

i16 core::run_operator(op_t &slot, const channel_t &ch, i32 modulation) {
#ifdef YMF262_ACTIVE_SKIP
    // Key-off is not immediately silent.
    if (!slot.keyed && slot.attenuation >= 0x3FF) {
        slot.output = slot.prior[0] = slot.prior[1] = 0;
        return 0;
    }
#endif
    clock_envelope(slot, ch);
    u32 fnum = ch.f_number;
    if ((slot.am_vib_eg_ksr_mul & 0x40) && (vibrato_counter & 0x100))
        fnum += (vibrato_counter & 0x200) ? -(static_cast<i32>(fnum) >> 8) : (fnum >> 8);
    u32 increment = (fnum << (ch.block + 11)) * multiple_x2[slot.am_vib_eg_ksr_mul & 15] >> 1;
    slot.phase += increment;
    u16 phase = static_cast<u16>((slot.phase >> 22) + (modulation >> 1)) & 0x3FF;
    i32 attenuation = slot.attenuation + ((slot.ksl_tl & 0x3F) << 3);
    if (slot.am_vib_eg_ksr_mul & 0x80) attenuation += (tremolo_counter & 0x100) ? 24 : 0;
    const i32 wave_attenuation = waveform_attenuation(slot.waveform, phase);
    if (wave_attenuation == 0x7FFF) return slot.output = 0;
    i32 amplitude = OPN_FM::attenuation_to_amplitude(static_cast<u16>(wave_attenuation + (std::min(0x3FF, attenuation) << 2)));
    if (slot.waveform == 6) amplitude = 8191;
    return slot.output = (phase & 0x200) ? -amplitude : amplitude;
}

i32 core::run_2op(u8 number) {
    auto &ch = channel[number];
    const u8 bank = number / 9, local = number % 9;
    auto &m = op[bank * 18 + modulator[local]];
    auto &c = op[bank * 18 + carrier[local]];
    const i32 feedback = ch.feedback ? (m.prior[0] + m.prior[1]) >> (10 - ch.feedback) : 0;
    const i32 mod = run_operator(m, ch, feedback);
    m.prior[1] = m.prior[0]; m.prior[0] = mod;
    return run_operator(c, ch, ch.additive ? 0 : mod) + (ch.additive ? mod : 0);
}

i32 core::run_4op(u8 number) {
    const u8 bank = number / 9, local = number % 9, second = number + 3;
    auto &first_ch = channel[number]; auto &second_ch = channel[second];
    auto &a = op[bank * 18 + modulator[local]]; auto &b = op[bank * 18 + carrier[local]];
    auto &c = op[bank * 18 + modulator[local + 3]]; auto &d = op[bank * 18 + carrier[local + 3]];
    const i32 fb = first_ch.feedback ? (a.prior[0] + a.prior[1]) >> (10 - first_ch.feedback) : 0;
    const i32 va = run_operator(a, first_ch, fb); a.prior[1] = a.prior[0]; a.prior[0] = va;
    const i32 vb = run_operator(b, first_ch, first_ch.additive ? 0 : va);
    const i32 vc = run_operator(c, second_ch, first_ch.additive ? va + vb : vb);
    const i32 vd = run_operator(d, second_ch, second_ch.additive ? 0 : vc);
    if (!first_ch.additive && !second_ch.additive) return vd;
    if (!first_ch.additive) return vc + vd;
    if (!second_ch.additive) return va + vd;
    return va + vb + vc + vd;
}

void core::run_rhythm(i32 &left, i32 &right) {
    if (!(rhythm & 0x20)) return;
    noise = (noise >> 1) ^ (-(noise & 1u) & 0x800302u);
    i32 out[3]{};
    if (rhythm & 0x10) out[0] = run_2op(6);
    if (rhythm & 0x09) {
        const i32 hh = run_operator(op[13], channel[7], (noise & 1) ? 0x100 : 0);
        const i32 sd = run_operator(op[16], channel[7], (noise & 1) ? 0x200 : 0);
        out[1] = hh + sd;
    }
    if (rhythm & 0x06) {
        const i32 tom = run_operator(op[14], channel[8], 0);
        const i32 cymbal = run_operator(op[17], channel[8], ((op[13].phase ^ op[16].phase) >> 22) & 0x200);
        out[2] = tom + cymbal;
    }
    for (u8 n = 0; n < 3; ++n) {
        if (channel[6 + n].left) left += out[n];
        if (channel[6 + n].right) right += out[n];
    }
}

void core::generate_native(i32 &left, i32 &right) {
    left = right = 0;
    envelope_counter++; tremolo_counter = (tremolo_counter + 1) & 0x3FF; vibrato_counter = (vibrato_counter + 1) & 0x3FF;
    const u8 count = opl3_mode ? 18 : 9;
    for (u8 n = 0; n < count; ++n) {
        const u8 bank = n / 9, local = n % 9;
        const bool paired_first = local < 3 && (four_op_enable & (1 << (local + bank * 3)));
        const bool paired_second = local >= 3 && local < 6 && (four_op_enable & (1 << (local - 3 + bank * 3)));
        if (paired_second || ((rhythm & 0x20) && bank == 0 && local >= 6)) continue;
        const i32 sample = paired_first ? run_4op(n) : run_2op(n);
        const auto &route = paired_first ? channel[n + 3] : channel[n];
        if (route.left) left += sample;
        if (route.right) right += sample;
    }
    run_rhythm(left, right);
    left = clamp_sample(left); right = clamp_sample(right);
#ifdef YMF262_ACTIVE_SKIP
    operators_active = std::any_of(op.begin(), op.end(), [](const op_t &slot) {
        return slot.keyed || slot.attenuation < 0x3FF;
    });
#endif
}

void core::generate(f32 &left, f32 &right) {
#ifdef YMF262_ACTIVE_SKIP
    if (!operators_active) {
        // The chip's free-running timebase: a later key-on begins at the same LFO phase.
        const u64 total = static_cast<u64>(sample_fraction) + NATIVE_RATE;
        const u32 native_ticks = static_cast<u32>(total / HOST_RATE);
        sample_fraction = static_cast<u32>(total % HOST_RATE);
        envelope_counter += native_ticks;
        tremolo_counter = (tremolo_counter + native_ticks) & 0x3FF;
        vibrato_counter = (vibrato_counter + native_ticks) & 0x3FF;
        native_left = native_right = 0;
        left = right = 0.0f;
        return;
    }
#endif
    sample_fraction += NATIVE_RATE;
    while (sample_fraction >= HOST_RATE) {
        sample_fraction -= HOST_RATE;
        generate_native(native_left, native_right);
    }
    left = static_cast<f32>(native_left) / 32768.0f;
    right = static_cast<f32>(native_right) / 32768.0f;
}

} // namespace YMF262
