static inline int16_t ymz_step(u8 step, i16 &history, i16 &step_size)
{
    static const i32 step_table[8] = {230, 230, 230, 230, 307, 409, 512, 614};

    i32 sign = step & 8;
    i32 delta = step & 7;
    i32 diff = ((1 + (delta << 1)) * step_size) >> 3;
    i32 newval = history;
    i32 nstep = (step_table[delta] * step_size) >> 8;
    diff = CLAMP(diff, 0, 32767);
    if (sign > 0) newval -= diff;
    else newval += diff;
    step_size = CLAMP(nstep, 127, 24576);
    history = newval = CLAMP(newval, -32768, 32767);
    return newval;
}

void audio_channel::get_next_sample() {
    sample.history = sample.current;
    // ADPCM loop seam: save the decoder state the first time we reach the loop-start sample, and
    // restore it on every later loop.
    if ((regs.PCMS == 2 || regs.PCMS == 3) && regs.LPCTL && adpcm.sample_num == regs.LSA) {
        if (!adpcm.in_loop) {
            adpcm.in_loop = true;
            adpcm.loopstart_history = adpcm.history;
            adpcm.loopstart_step_size = adpcm.step_size;
        } else {
            adpcm.history = adpcm.loopstart_history;
            adpcm.step_size = adpcm.loopstart_step_size;
        }
    }
    switch (regs.PCMS) { // sample FORMAT
        case 0: //16-bit PCM
            sample.current = static_cast<i16>(cR16(bus->RAM, adpcm.addr));
            adpcm.addr = (adpcm.addr + 2) & 0x1F'FFFE;
            break;
        case 1: //8-bit PCM
            sample.current = static_cast<i16>(static_cast<u16>(cR8(bus->RAM, adpcm.addr) << 8));
            adpcm.addr = (adpcm.addr + 1) & 0x1F'FFFF;
            break;
        case 2: // 4-bit ADPCM
        case 3: { // 4-bit ADPCM long-stream
            // AICA reads the low nibble first, then the high nibble,
            // advancing the byte after the high nibble.
            u8 byte = cR8(bus->RAM, adpcm.addr);
            u8 step = adpcm.nibble ? (byte >> 4) : (byte & 0x0F);
            if (adpcm.nibble) adpcm.addr = (adpcm.addr + 1) & 0x1F'FFFF;
            adpcm.nibble ^= 4;
            sample.current = ymz_step(step, adpcm.history, adpcm.step_size);
            break;
        }
    }
    adpcm.sample_num++;
    // LPSLNK: when set, attack->decay1 happens when playback reaches the loop start, not when the
    // attack envelope completes; independent of LPCTL.
    if (regs.LPSLNK && regs.SGC == 0 && adpcm.sample_num >= regs.LSA) regs.SGC = 1;
    if (adpcm.sample_num >= regs.LEA) {
        regs.LP = 1;
        if (!regs.LPCTL) { // Processing ends at LEA...
            end_processing();
        }
        else {
            u32 start_samples = regs.LSA;
            adpcm.sample_num = regs.LSA;
            switch (regs.PCMS) {
                case 0: start_samples <<= 1; break; // 16-bit: 2 bytes/sample
                case 1: break; // 8-bit: 1 byte/sample
                case 2: case 3: start_samples >>= 1; break; // 4-bit ADPCM: 1 nibble/sample
            }
            adpcm.addr = regs.SA + start_samples;
            if (regs.PCMS == 2 || regs.PCMS == 3) // resume on the correct nibble of the LSA byte: odd LSA = high
                adpcm.nibble = (regs.LSA & 1) ? 4 : 0;
        }
    }
}

void audio_channel::tick() {
    // TODO:
    if (!keyed_on) {
        out_l = out_r = 0;
        return;
    }
    u32 LFO = 0;
    u32 FNS = regs.FNS + 0x400;
    // TODO: LFO
    u32 pitch_advance;
    if (regs.OCT >= 8) {
        u32 shift = (regs.OCT ^ 0xF) + 1;
        pitch_advance = LFO + FNS;
        pitch_advance >>= shift;
    }
    else {
        u32 OCT = regs.OCT;
        if (regs.PCMS == 2) {
            if (OCT >= 2) {
                FNS = 0;
                OCT = 2;
            }
        }
        pitch_advance = LFO + FNS;
        pitch_advance <<= OCT;
    }

    counter += pitch_advance;
    while (counter >= 0x400) {
        get_next_sample();
        counter -= 0x400;
    }

    i32 history_mul = 0x400 - counter;
    i32 current_mul = counter;
    i32 val = (static_cast<i32>(sample.history) * history_mul + static_cast<i32>(sample.current) * current_mul) >> 10;
    val = CLAMP(val, -0x8000, 0x7FFF);

    eg_step();
    u32 atten = eg_val >> 16;
    if (atten >= 0x3FF) {
        out_l = out_r = 0;
        return;
    }
    val = static_cast<i32>(val * eg_gain(atten));

    // Amplitude LFO: a free-running 0..255 oscillator; the selected waveform, scaled by depth, is
    // added to the attenuation -> tremolo. ALFOS=0 -> no modulation.
    u32 alfo = 0;
    if (regs.ALFOS) {
        i32 N = regs.LFOF, S = N >> 2, M = (~N) & 3, G = 128 >> S;
        u32 period = static_cast<u32>((G - 1) << 2) + static_cast<u32>(G) * (M + 1);
        if (lfo_counter == 0) lfo_counter = period;
        if (--lfo_counter == 0) {
            lfo_state++;
            lfo_counter = period;
        }
        u32 lfo_wave;
        switch (regs.ALFOWS) {
            case 0: lfo_wave = lfo_state; break; // sawtooth
            case 1: lfo_wave = (lfo_state & 0x80) ? 0xFFu : 0u; break; // square
            case 2: lfo_wave = static_cast<u32>(((lfo_state & 0x7F) ^ (lfo_state & 0x80 ? 0x7F : 0)) << 1); break; // triangle
            default: lfo_wave = static_cast<u32>((lfo_state >> 3) ^ (lfo_state << 3) ^ (lfo_state & 0xE3)); break; // noise
        }
        alfo = (lfo_wave & 0xFF) >> (8 - regs.ALFOS);
    }

    u32 total_level = regs.TL + alfo;

    // Effect send: this slot's post-EG sample -> DSP input mixer MIXS[ISEL] at the IMXL level.
    bus->dsp.MIXS[regs.ISEL & 0xF] += tl_att_dsp(val, total_level + SendLevel[regs.IMXL & 0xF]);

    // Direct output: DISDL level + DIPAN pan. DIPAN 0x1x decreases the right side and 0x0x
    // decreases the left.
    u32 att_full = total_level + SendLevel[regs.DISDL & 0xF];
    u32 att_pan = att_full + SendLevel[(~regs.DIPAN) & 0xF];
    u32 l_att = (regs.DIPAN & 0x10) ? att_full : att_pan;
    u32 r_att = (regs.DIPAN & 0x10) ? att_pan : att_full;
    out_l = static_cast<i16>(CLAMP(tl_att(val, l_att), -0x8000, 0x7FFF));
    out_r = static_cast<i16>(CLAMP(tl_att(val, r_att), -0x8000, 0x7FFF));
}

void audio_channel::keyon() {
    // KEY_ON acts only on a channel that is in Release: an actively-playing channel
    // is not retriggered.
    if (keyed_on && regs.SGC != 3) return;
    adsr_load_attack();
    adpcm.reset();
    regs.LP = 0;
    adpcm.addr = regs.SA;
    keyed_on = true;
    if (regs.LFORE) { // LFO reset enable: restart the oscillator phase on key-on
        lfo_state = 0;
        lfo_counter = 0;
    }
}

// AICA envelope generator: attack is exponential toward 0; decay1/decay2/release are linear.
namespace {
constexpr i32 EG_SHIFT = 16;
const f64 AEG_Attack_Time[64] = {
    -1, -1, 8100.0, 6900.0, 6000.0, 4800.0, 4000.0, 3400.0, 3000.0, 2400.0, 2000.0, 1700.0, 1500.0,
    1200.0, 1000.0, 860.0, 760.0, 600.0, 500.0, 430.0, 380.0, 300.0, 250.0, 220.0, 190.0, 150.0, 130.0, 110.0, 95.0,
    76.0, 63.0, 55.0, 47.0, 38.0, 31.0, 27.0, 24.0, 19.0, 15.0, 13.0, 12.0, 9.4, 7.9, 6.8, 6.0, 4.7, 3.8, 3.4, 3.0, 2.4,
    2.0, 1.8, 1.6, 1.3, 1.1, 0.93, 0.85, 0.65, 0.53, 0.44, 0.40, 0.35, 0.0, 0.0};
const f64 AEG_DSR_Time[64] = {
    -1, -1, 118200.0, 101300.0, 88600.0, 70900.0, 59100.0, 50700.0, 44300.0, 35500.0, 29600.0, 25300.0, 22200.0, 17700.0,
    14800.0, 12700.0, 11100.0, 8900.0, 7400.0, 6300.0, 5500.0, 4400.0, 3700.0, 3200.0, 2800.0, 2200.0, 1800.0, 1600.0, 1400.0, 1100.0,
    920.0, 790.0, 690.0, 550.0, 460.0, 390.0, 340.0, 270.0, 230.0, 200.0, 170.0, 140.0, 110.0, 98.0, 85.0, 68.0, 57.0, 49.0, 43.0, 34.0,
    28.0, 25.0, 22.0, 18.0, 14.0, 12.0, 11.0, 8.5, 7.1, 6.1, 5.4, 4.3, 3.6, 3.1};
u32 AEG_ATT_SPS[64], AEG_DSR_SPS[64];
f32 eg_gain_lut[1024];
bool eg_tables_ready = false;
void eg_init_tables() {
    const f64 allsteps = 1024.0 * (1 << EG_SHIFT) - 1;
    for (i32 i = 0; i < 64; i++) {
        f64 attack_time = AEG_Attack_Time[i], decay_time = AEG_DSR_Time[i];
        AEG_ATT_SPS[i] = attack_time < 0 ? 0u : attack_time == 0 ? static_cast<u32>(1 << EG_SHIFT)
            : static_cast<u32>(llround((1.0 / (1.0 - 1.0 / pow(0x280, 1.0 / (44.1 * attack_time)))) * (1 << EG_SHIFT)));
        AEG_DSR_SPS[i] = decay_time < 0 ? 0u : decay_time == 0 ? static_cast<u32>(allsteps) : static_cast<u32>(llround(allsteps / (44.1 * decay_time)));
    }
    for (i32 i = 0; i < 1024; i++) eg_gain_lut[i] = static_cast<f32>(pow(2.0, -i / 64.0));
    for (i32 v = 1; v < 16; v++) volume_lut[v] = static_cast<i32>((1 << 15) / pow(2.0, (15 - v) / 2.0));
    for (i32 i = 0; i < 256; i++) tl_lut[i] = static_cast<i32>((1 << 15) / pow(2.0, i / 16.0));
    eg_tables_ready = true;
}
}

// Effective EG rate = 2*rate + key-rate scaling, minus 0xF when KRS is the "disabled" value 0xF;
// the octave/FNS terms apply even when KRS=0xF.
u32 audio_channel::aeg_eff_rate(u32 rate) const {
    s32 effective = static_cast<s32>(regs.KRS) + static_cast<s32>(regs.FNS >> 9) + static_cast<s32>(rate) * 2;
    if (regs.KRS == 0xF) effective -= 0xF;
    if (regs.OCT & 8) effective -= static_cast<s32>(16 - regs.OCT) * 2;
    else effective += static_cast<s32>(regs.OCT) * 2;
    return effective < 0 ? 0u : effective > 0x3F ? 0x3Fu : static_cast<u32>(effective);
}

void audio_channel::adsr_load_attack() {
    if (!eg_tables_ready) eg_init_tables();
    eg_attack_rate = AEG_ATT_SPS[aeg_eff_rate(regs.AR)];
    eg_decay1_rate = AEG_DSR_SPS[aeg_eff_rate(regs.D1R)];
    eg_decay2_rate = AEG_DSR_SPS[aeg_eff_rate(regs.D2R)];
    eg_release_rate = AEG_DSR_SPS[aeg_eff_rate(regs.RR)];
    eg_decay2_value = regs.DL << 5;
    regs.SGC = 0; // attack
    eg_val = 0x280u << EG_SHIFT;
    regs.EGC = eg_val >> EG_SHIFT;
}

void audio_channel::eg_step() {
    switch (regs.SGC) {
        case 0: { // attack: exponential toward 0
            if (eg_attack_rate) {
                u32 dec = static_cast<u32>((static_cast<u64>(eg_val) << EG_SHIFT) / eg_attack_rate) + 1;
                // LPSLNK holds the attack at full volume once it completes; the attack->decay1
                // transition is instead gated on the playback address reaching LSA.
                if (dec >= eg_val) {
                    eg_val = 0;
                    if (!regs.LPSLNK) regs.SGC = 1;
                } else eg_val -= dec;
            }
            break;
        }
        case 1: // decay1: linear toward DL
            eg_val += eg_decay1_rate;
            if ((eg_val >> EG_SHIFT) >= eg_decay2_value) regs.SGC = 2;
            break;
        case 2: // decay2: linear toward silent
            eg_val += eg_decay2_rate;
            if ((eg_val >> EG_SHIFT) >= 0x3FF) {
                eg_val = 0x3FFu << EG_SHIFT;
                regs.SGC = 3;
            }
            break;
        case 3: // release
            eg_val += eg_release_rate;
            if ((eg_val >> EG_SHIFT) >= 0x3FF) {
                eg_val = 0x3FFu << EG_SHIFT;
                end_processing();
            }
            break;
    }
    regs.EGC = eg_val >> EG_SHIFT;
}

f32 audio_channel::eg_gain(u32 atten) const {
    return eg_gain_lut[atten & 0x3FF];
}

void audio_channel::adsr_load_release() {
    eg_release_rate = AEG_DSR_SPS[aeg_eff_rate(regs.RR)];
    regs.SGC = 3;
    regs.KYONB = 0; // entering release clears KYONB
}

void audio_channel::keyoff() {
    // KEY_OFF acts only on an actively-playing channel.
    // A stopped or already-releasing channel is left alone.
    if (!keyed_on || regs.SGC == 3) return;
    adsr_load_release();
}

// A never-keyed channel reports SGC=3 / EGC=0x3FF, silent, to the MSLC monitor.
void audio_channel::disable() {
    keyed_on = false;
    regs.SGC = 3;
    regs.KYONB = 0;
    regs.LP = 0;
    eg_val = 0x3FFu << EG_SHIFT;
    regs.EGC = 0x3FF; // monitor 0x2810/0x2811 reads silent
    adpcm.sample_num = 0;
}

void audio_channel::end_processing() {
    // Park a finished channel: EG_Release, full attenuation, current-addr 0. A sound driver polls
    // the channel monitor to decide when a voice is free to reuse.
    keyed_on = false;
    regs.SGC = 3;
    eg_val = 0x3FFu << EG_SHIFT;
    regs.EGC = 0x3FF;
    adpcm.sample_num = 0;
    regs.KYONB = 0;
}
