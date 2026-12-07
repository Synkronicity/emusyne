// MCPX APU 5.1-to-2.0 Binaural HRTF Downmixer
// Copyright (c) 2026 Will Bonnett (Synkronicity)

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include "helpers/int.h"
#include "helpers/audio_ring.h"

struct hle_binaural_downmixer {
    static constexpr size_t MAX_DELAY = 64;
    static constexpr size_t DELAY_MASK = MAX_DELAY - 1;
    static constexpr u32 ITD_FRONT = 9;  // Woodworth ITD ~187.5 us @ 48 kHz
    static constexpr u32 ITD_REAR = 17;  // Woodworth ITD ~354 us @ 48 kHz
    static constexpr f32 ALPHA_FRONT = 0.45f;
    static constexpr f32 ALPHA_REAR = 0.35f;
    static constexpr f32 G_FC = 0.70710678f; // -3.01 dB
    static constexpr f32 G_LFE = 0.316f;
    static constexpr f32 G_MASTER = 0.70f;   // -3.1 dB master gain

    void reset() noexcept {
        delay_fl_.reset();
        delay_fr_.reset();
        delay_rl_.reset();
        delay_rr_.reset();
        shadow_fl_r_.reset();
        shadow_fr_l_.reset();
        shadow_rl_r_.reset();
        shadow_rr_l_.reset();
        presence_fl_.reset();
        presence_fr_.reset();
        rl_pinna_.reset();
        rr_pinna_.reset();
        lfe_lpf_.reset();
    }

    // Input buffer uses Emusyne AC-3 order: [0]=FL, [1]=FC, [2]=FR, [3]=BL(RL), [4]=BR(RR), [5]=LFE.
    void process(const f32 *in_ac3_6ch, f32 *out_stereo, u32 frames) noexcept {
        if (!in_ac3_6ch || !out_stereo || frames == 0) return;

        for (u32 i = 0; i < frames; ++i) {
            const f32 *f = in_ac3_6ch + static_cast<size_t>(i) * 6;
            const f32 fl = f[0], fc = f[1], fr = f[2], rl = f[3], rr = f[4], lfe = f[5];

            // 1. Front Center (0 deg): equal Left and Right (-3 dB)
            const f32 fc_out = fc * G_FC;

            // 2. Front Left (-30 deg) & Front Right (+30 deg)
            delay_fl_.write(fl);
            delay_fr_.write(fr);

            const f32 fl_ipsi = presence_fl_.step(fl) * 0.85f;
            const f32 fr_ipsi = presence_fr_.step(fr) * 0.85f;

            const f32 fl_contra = shadow_fl_r_.step(delay_fl_.read(ITD_FRONT), ALPHA_FRONT) * 0.50f;
            const f32 fr_contra = shadow_fr_l_.step(delay_fr_.read(ITD_FRONT), ALPHA_FRONT) * 0.50f;

            // 3. Rear Left (-110 deg) & Rear Right (+110 deg)
            const f32 rl_notch = rl_pinna_.step(rl);
            const f32 rr_notch = rr_pinna_.step(rr);

            delay_rl_.write(rl_notch);
            delay_rr_.write(rr_notch);

            const f32 rl_ipsi = delay_rl_.read(2) * 0.72f;
            const f32 rr_ipsi = delay_rr_.read(2) * 0.72f;

            const f32 rl_contra = shadow_rl_r_.step(delay_rl_.read(ITD_REAR), ALPHA_REAR) * 0.36f;
            const f32 rr_contra = shadow_rr_l_.step(delay_rr_.read(ITD_REAR), ALPHA_REAR) * 0.36f;

            // 4. LFE: 90 Hz 2nd-order Butterworth LPF
            const f32 lfe_out = lfe_lpf_.step(lfe) * G_LFE;

            // 5. Master stereo summation + C1 soft limiter
            const f32 out_l = (fl_ipsi + fr_contra + fc_out + rl_ipsi + rr_contra + lfe_out) * G_MASTER;
            const f32 out_r = (fr_ipsi + fl_contra + fc_out + rr_ipsi + rl_contra + lfe_out) * G_MASTER;

            out_stereo[static_cast<size_t>(i) * 2 + 0] = audio_soft_limit_c1(out_l);
            out_stereo[static_cast<size_t>(i) * 2 + 1] = audio_soft_limit_c1(out_r);
        }
    }

private:
    static f32 undenormalize(f32 v) noexcept {
        return std::abs(v) < 1.0e-15f ? 0.0f : v;
    }

    struct delay_line {
        std::array<f32, MAX_DELAY> buf{};
        size_t write_pos{};

        void reset() noexcept {
            buf.fill(0.0f);
            write_pos = 0;
        }

        void write(f32 sample) noexcept {
            buf[write_pos] = undenormalize(sample);
            write_pos = (write_pos + 1) & DELAY_MASK;
        }

        f32 read(u32 delay_samples) const noexcept {
            const size_t read_pos = (write_pos + MAX_DELAY - 1 - static_cast<size_t>(delay_samples)) & DELAY_MASK;
            return buf[read_pos];
        }
    };

    struct one_pole {
        f32 state{};

        void reset() noexcept { state = 0.0f; }

        f32 step(f32 in, f32 alpha) noexcept {
            state = undenormalize(state + alpha * (in - state));
            return state;
        }
    };

    struct biquad_coeffs {
        f32 b0, b1, b2, a1, a2;
    };

    // 48 kHz, 3.2 kHz peaking notch (Q = 2.0, -6.0 dB) for anatomical rear pinna cue.
    static constexpr biquad_coeffs REAR_PINNA_COEFFS{
        0.93735242f, -1.59762039f, 0.81146082f, -1.59762039f, 0.74881324f
    };

    // 48 kHz, 4.8 kHz high shelf (S = 1.0, +3.0 dB) for front presence cue.
    static constexpr biquad_coeffs FRONT_PRESENCE_COEFFS{
        1.31170738f, -1.58269608f, 0.57957699f, -1.07539957f, 0.38398904f
    };

    struct biquad {
        f32 s1{};
        f32 s2{};

        void reset() noexcept { s1 = s2 = 0.0f; }

        f32 step(f32 in, const biquad_coeffs &c) noexcept {
            const f32 out = in * c.b0 + s1;
            s1 = undenormalize(in * c.b1 - c.a1 * out + s2);
            s2 = undenormalize(in * c.b2 - c.a2 * out);
            return out;
        }
    };

    struct pinna_biquad : biquad {
        f32 step(f32 in) noexcept { return biquad::step(in, REAR_PINNA_COEFFS); }
    };

    struct presence_biquad : biquad {
        f32 step(f32 in) noexcept { return biquad::step(in, FRONT_PRESENCE_COEFFS); }
    };

    // 48 kHz, 90 Hz 2nd-order Butterworth LPF evaluated in f64 for low-frequency pole stability.
    struct lfe_biquad {
        f64 s1{};
        f64 s2{};

        void reset() noexcept { s1 = s2 = 0.0; }

        f32 step(f32 in) noexcept {
            constexpr f64 b0 = 3.441078149246677e-5;
            constexpr f64 b1 = 6.882156298493354e-5;
            constexpr f64 b2 = 3.441078149246677e-5;
            constexpr f64 a1 = -1.9833395641471204;
            constexpr f64 a2 = 0.9834772072731144;

            const f64 x = static_cast<f64>(in);
            const f64 out = x * b0 + s1;
            const f64 next_s1 = x * b1 - a1 * out + s2;
            const f64 next_s2 = x * b2 - a2 * out;
            s1 = std::abs(next_s1) < 1.0e-15 ? 0.0 : next_s1;
            s2 = std::abs(next_s2) < 1.0e-15 ? 0.0 : next_s2;
            return static_cast<f32>(out);
        }
    };

    delay_line delay_fl_{};
    delay_line delay_fr_{};
    delay_line delay_rl_{};
    delay_line delay_rr_{};

    one_pole shadow_fl_r_{};
    one_pole shadow_fr_l_{};
    one_pole shadow_rl_r_{};
    one_pole shadow_rr_l_{};

    presence_biquad presence_fl_{};
    presence_biquad presence_fr_{};
    pinna_biquad rl_pinna_{};
    pinna_biquad rr_pinna_{};
    lfe_biquad lfe_lpf_{};
};
