// MCPX APU High-Level Emulation (HLE) Freeverb Reverb Engine
// Copyright (c) 2026 William Bonnett (Synkronicity)

#pragma once
#include <cstddef>

#include "helpers/int.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <span>

namespace XBOX::APU {

struct hle_freeverb {
    static constexpr size_t NUM_COMBS = 8;
    static constexpr size_t NUM_ALLPASSES = 4;
    static constexpr size_t MAX_COMB = 1900;
    static constexpr size_t MAX_ALLPASS = 700;
    static constexpr size_t REAR_HAAS_DELAY = 576; // 12 ms @ 48 kHz
    static constexpr size_t ER_BUF_SIZE = 1024;
    static constexpr u32 ER_BUF_MASK = static_cast<u32>(ER_BUF_SIZE - 1);
    static constexpr u32 STEREO_SPREAD = 26;
    static constexpr f32 FIXED_GAIN = 0.015f;
    static constexpr f32 SCALE_WET = 3.0f;

    static constexpr std::array<u32, NUM_COMBS> COMB_TUNING_L{
        1262, 1340, 1433, 1514, 1590, 1665, 1732, 1776
    };
    static constexpr std::array<u32, NUM_ALLPASSES> ALLPASS_TUNING_L{
        626, 493, 381, 255
    };

    hle_freeverb() noexcept { reset(); }

    void reset() noexcept {
        for (size_t i = 0; i < NUM_COMBS; ++i) {
            comb_l_[i].len = COMB_TUNING_L[i];
            comb_r_[i].len = COMB_TUNING_L[i] + STEREO_SPREAD;
        }
        for (size_t i = 0; i < NUM_ALLPASSES; ++i) {
            allpass_l_[i].len = ALLPASS_TUNING_L[i];
            allpass_r_[i].len = ALLPASS_TUNING_L[i] + STEREO_SPREAD;
        }
        clear_state();
        set_params(0.50f, 0.50f, 0.25f, 1.0f);
    }

    void set_params(f32 roomsize, f32 damp, f32 wet, f32 width = 1.0f) noexcept {
        const f32 clamped_room = std::clamp(roomsize, 0.0f, 1.0f);
        const f32 clamped_damp = std::clamp(damp, 0.0f, 1.0f);
        const f32 clamped_wet = std::max(wet, 0.0f);
        const f32 clamped_width = std::clamp(width, 0.0f, 1.0f);

        wet_ = clamped_wet;
        scaled_wet_ = clamped_wet * SCALE_WET;
        feedback_ = std::clamp(clamped_room * 0.28f + 0.70f, 0.70f, 0.98f);
        damp1_ = clamped_damp * 0.40f;
        damp2_ = 1.0f - damp1_;
        wet1_ = scaled_wet_ * (clamped_width * 0.5f + 0.5f);
        wet2_ = scaled_wet_ * ((1.0f - clamped_width) * 0.5f);
    }

    void process_frame(const std::array<u32, 0x400> &voice_output,
                       std::span<f32, 32> wet_fl, std::span<f32, 32> wet_fr,
                       std::span<f32, 32> wet_rl, std::span<f32, 32> wet_rr) noexcept {
        bool has_input = false;
        for (u32 idx = 10 * 32; idx < 30 * 32; ++idx) {
            if ((voice_output[idx] & 0x00ffffffu) != 0) {
                has_input = true;
                break;
            }
        }
        if (!has_input && !active_) {
            std::fill(wet_fl.begin(), wet_fl.end(), 0.0f);
            std::fill(wet_fr.begin(), wet_fr.end(), 0.0f);
            std::fill(wet_rl.begin(), wet_rl.end(), 0.0f);
            std::fill(wet_rr.begin(), wet_rr.end(), 0.0f);
            return;
        }
        active_ = true;

        std::array<f32, 32> i3dl2{}, fx_l{}, fx_r{}, fx29{};
        bool any_fx_l = false;
        bool any_fx_r = false;
        if (has_input) {
            for (u32 k = 0; k < 32; ++k) {
                i3dl2[k] = decode_sample(voice_output[10 * 32 + k]);
                f32 acc_l = 0.0f;
                f32 acc_r = 0.0f;
                // Strictly mixbins 11..29; bins 30..31 are excluded.
                for (u32 b = 11; b < 29; b += 2) {
                    acc_l += decode_sample(voice_output[b * 32 + k]);
                    acc_r += decode_sample(voice_output[(b + 1) * 32 + k]);
                }
                fx_l[k] = acc_l;
                fx_r[k] = acc_r;
                any_fx_l = any_fx_l || (acc_l != 0.0f);
                any_fx_r = any_fx_r || (acc_r != 0.0f);
                fx29[k] = decode_sample(voice_output[29 * 32 + k]);
            }
            if (!any_fx_r && any_fx_l) fx_r = fx_l;
            else if (!any_fx_l && any_fx_r) fx_l = fx_r;
        }

        f32 frame_peak = 0.0f;
        for (u32 i = 0; i < 32; ++i) {
            const f32 rev_in_l = i3dl2[i] + 0.5f * (fx_l[i] + fx29[i]);
            const f32 rev_in_r = i3dl2[i] + 0.5f * (fx_r[i] + fx29[i]);

            er_buf_l_[er_pos_] = rev_in_l * 0.20f;
            er_buf_r_[er_pos_] = rev_in_r * 0.20f;

            const u32 tap0 = (er_pos_ + static_cast<u32>(ER_BUF_SIZE) - 168u) & ER_BUF_MASK;
            const u32 tap1 = (er_pos_ + static_cast<u32>(ER_BUF_SIZE) - 374u) & ER_BUF_MASK;
            const u32 tap2 = (er_pos_ + static_cast<u32>(ER_BUF_SIZE) - 595u) & ER_BUF_MASK;
            const u32 tap3 = (er_pos_ + static_cast<u32>(ER_BUF_SIZE) - 888u) & ER_BUF_MASK;
            er_pos_ = (er_pos_ + 1u) & ER_BUF_MASK;

            const f32 er_l = er_buf_l_[tap0] * 0.42f + er_buf_r_[tap1] * 0.30f + er_buf_l_[tap2] * 0.24f;
            const f32 er_r = er_buf_r_[tap0] * 0.42f + er_buf_l_[tap1] * 0.30f + er_buf_r_[tap2] * 0.24f;
            const f32 er_rear_l = er_buf_l_[tap3] * 0.18f + er_buf_r_[tap1] * 0.12f;
            const f32 er_rear_r = er_buf_r_[tap3] * 0.18f + er_buf_l_[tap1] * 0.12f;

            const f32 in_l = rev_in_l * FIXED_GAIN;
            const f32 in_r = rev_in_r * FIXED_GAIN;

            f32 out_l = 0.0f;
            f32 out_r = 0.0f;
            for (size_t k = 0; k < NUM_COMBS; ++k) {
                out_l += comb_l_[k].step(in_l, feedback_, damp1_, damp2_);
                out_r += comb_r_[k].step(in_r, feedback_, damp1_, damp2_);
            }
            for (size_t k = 0; k < NUM_ALLPASSES; ++k) {
                out_l = allpass_l_[k].step(out_l);
                out_r = allpass_r_[k].step(out_r);
            }

            const f32 rear_late_l = haas_l_[haas_idx_];
            const f32 rear_late_r = haas_r_[haas_idx_];
            haas_l_[haas_idx_] = out_l;
            haas_r_[haas_idx_] = out_r;
            if (++haas_idx_ >= REAR_HAAS_DELAY) haas_idx_ = 0;

            const f32 fl = out_l * wet1_ + out_r * wet2_ + er_l * wet_;
            const f32 fr = out_r * wet1_ + out_l * wet2_ + er_r * wet_;
            const f32 rl = (rear_late_l * wet1_ + rear_late_r * wet2_) * 0.70710678f + er_rear_l * wet_;
            const f32 rr = (rear_late_r * wet1_ + rear_late_l * wet2_) * 0.70710678f + er_rear_r * wet_;

            wet_fl[i] = fl;
            wet_fr[i] = fr;
            wet_rl[i] = rl;
            wet_rr[i] = rr;

            frame_peak = std::max({frame_peak, std::abs(fl), std::abs(fr), std::abs(rl), std::abs(rr)});
        }

        if (!has_input && frame_peak < 1.0e-7f) {
            if (++quiet_frames_ >= 128) {
                clear_state();
            }
        } else {
            quiet_frames_ = 0;
        }
    }

private:
    struct comb_filter {
        std::array<f32, MAX_COMB> buf{};
        u32 len{};
        u32 pos{};
        f32 filterstore{};

        void clear() noexcept {
            buf.fill(0.0f);
            pos = 0;
            filterstore = 0.0f;
        }

        f32 step(f32 input, f32 feedback, f32 damp1, f32 damp2) noexcept {
            const f32 output = undenormalize(buf[pos]);
            filterstore = undenormalize(output * damp2 + filterstore * damp1);
            buf[pos] = undenormalize(input + filterstore * feedback);
            if (++pos >= len) pos = 0;
            return output;
        }
    };

    struct allpass_filter {
        std::array<f32, MAX_ALLPASS> buf{};
        u32 len{};
        u32 pos{};

        void clear() noexcept {
            buf.fill(0.0f);
            pos = 0;
        }

        f32 step(f32 input) noexcept {
            const f32 bufout = undenormalize(buf[pos]);
            const f32 output = -input + bufout;
            buf[pos] = undenormalize(input + bufout * 0.5f);
            if (++pos >= len) pos = 0;
            return output;
        }
    };

    static f32 undenormalize(f32 v) noexcept {
        return std::abs(v) < 1.0e-15f ? 0.0f : v;
    }

    static f32 decode_sample(u32 raw) noexcept {
        return static_cast<f32>(static_cast<i32>(raw << 8) >> 8) * (1.0f / 8388608.0f);
    }

    void clear_state() noexcept {
        for (auto &c : comb_l_) c.clear();
        for (auto &c : comb_r_) c.clear();
        for (auto &a : allpass_l_) a.clear();
        for (auto &a : allpass_r_) a.clear();
        er_buf_l_.fill(0.0f);
        er_buf_r_.fill(0.0f);
        haas_l_.fill(0.0f);
        haas_r_.fill(0.0f);
        er_pos_ = 0;
        haas_idx_ = 0;
        quiet_frames_ = 0;
        active_ = false;
    }

    std::array<comb_filter, NUM_COMBS> comb_l_{};
    std::array<comb_filter, NUM_COMBS> comb_r_{};
    std::array<allpass_filter, NUM_ALLPASSES> allpass_l_{};
    std::array<allpass_filter, NUM_ALLPASSES> allpass_r_{};
    std::array<f32, ER_BUF_SIZE> er_buf_l_{};
    std::array<f32, ER_BUF_SIZE> er_buf_r_{};
    std::array<f32, REAR_HAAS_DELAY> haas_l_{};
    std::array<f32, REAR_HAAS_DELAY> haas_r_{};
    u32 er_pos_{};
    u32 haas_idx_{};
    u32 quiet_frames_{};
    f32 wet_{0.25f};
    f32 scaled_wet_{0.75f};
    f32 feedback_{0.84f};
    f32 damp1_{0.20f};
    f32 damp2_{0.80f};
    f32 wet1_{0.75f};
    f32 wet2_{0.0f};
    bool active_{};
};

}
