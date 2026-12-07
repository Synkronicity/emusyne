#pragma once

// Copyright (c) 2026 Will Bonnett (Synkronicity)
// PolyForm Noncommercial License 1.0.0 — see LICENSE for terms.

#include <algorithm>
#include <array>
#include <cfloat>
#include <cstdint>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

#include "imgui.h"
#include "helpers/hardware_catalog.h"
#include "audiowrap.h"
#include "app_settings.h"
#include "full_sys.h"
#include "audio_ui_strings.h"

struct audio_diagram_style {
    bool night_theme = false;
    float alpha = 1.0f;
    float scale = 1.0f;
};

struct audio_preset_result {
    bool applied{false};
    bool restart_required{false};
};

inline u32 audio_route_signature(const xbox_audio_route &route) noexcept {
    u32 sig = 0x80000000u; // non-zero sentinel distinguishes initialized routes from 0
    if (route.dsp_accurate) sig |= (1u << 0);
    sig |= (route.ring_channels & 0xFu) << 1;
    if (route.sensaura_xtc) sig |= (1u << 5);
    if (route.eeprom_stereo) sig |= (1u << 6);
    sig |= (static_cast<u32>(route.endpoint) & 0x3u) << 7;
    sig |= (static_cast<u32>(route.headphones) & 0x7u) << 9;
    sig |= (static_cast<u32>(route.speakers) & 0x3u) << 12;
    if (route.mac_spatial) sig |= (1u << 14);
    sig |= (static_cast<u32>(route.sink_preference) & 0xFu) << 15;
    sig |= (route.host_channels & 0xFu) << 19;
    sig |= (static_cast<u32>(route.downmix) & 0x7u) << 23;
    if (route.force_stereo_output) sig |= (1u << 26);
    sig |= (static_cast<u32>(route.dsp_mode) & 0x3u) << 27;
    return sig;
}

inline void step_audio_route_alpha(u32 sig, u32 &last_sig, float &alpha, float dt) noexcept {
    if (last_sig == 0) {
        last_sig = sig;
        alpha = 1.0f;
        return;
    }
    if (last_sig != sig) {
        last_sig = sig;
        alpha = 0.25f;
        return;
    }
    if (alpha < 1.0f) {
        const float clamped_dt = std::clamp(dt, 0.0f, 0.05f);
        alpha = std::min(1.0f, alpha + clamped_dt * (0.75f / 0.22f));
    }
}

inline std::pair<const char *, const char *> xbox_audio_processor_title(
    const xbox_audio_route &route, const audio_ui_strings &s) noexcept {
    if (route.ring_channels == 2) {
        return {s.proc_direct_2ch, route.sensaura_xtc ? s.proc_direct_2ch_sub : s.bus_2ch_game_sub};
    }
    if (route.mac_spatial) return {s.proc_apple_spatial, s.proc_apple_spatial_sub};
    if (route.endpoint == xbox_audio_route::endpoint_kind::headphones) {
        switch (route.headphones) {
            case xbox_audio_route::hp_mode::binaural:
                return {s.proc_binaural, s.proc_binaural_sub};
            case xbox_audio_route::hp_mode::os_spatial:
                return route.mac_spatial
                    ? std::pair<const char *, const char *>{s.proc_apple_spatial, s.proc_apple_spatial_sub}
                    : std::pair<const char *, const char *>{s.proc_win_spatial, s.proc_win_spatial_sub};
            case xbox_audio_route::hp_mode::discrete_51:
                return {s.proc_direct_51, s.proc_direct_51_sub};
            case xbox_audio_route::hp_mode::game_stereo:
                break;
        }
    }
    if (route.speakers == xbox_audio_route::spk_mode::surround_51) {
        return {s.proc_direct_51, s.proc_direct_51_sub};
    }
    return {s.proc_bs775, s.proc_bs775_sub};
}

inline bool is_xbox_audio_or_advanced_key(std::string_view category, std::string_view key) noexcept {
    if (category == "Audio") return true;
    return category == "Advanced" && (key == "xbox_av_pack" || key == "xbox_symphony_ep");
}

inline bool is_xbox_audio_managed_option(const jsm_core_option &opt) noexcept {
    const std::string_view cat = opt.description ? opt.description->category : std::string_view{};
    const std::string_view key(opt.key);
    return is_xbox_audio_or_advanced_key(cat, key);
}

inline bool is_xbox_audio_core_available(const AppSettings &settings) {
    const char *ck = AppSettings::sys_to_core_key(jsm::systems::XBOX);
    if (!ck) return false;
    const core_mode_description *mode = get_hardware_catalog().find_core_mode({ck});
    return mode != nullptr && gui_mode_available(settings, *mode);
}

inline const std::vector<u32> &host_audio_rates(const full_system *fsys) {
    if (fsys && !fsys->available_audio_rates.empty()) {
        return fsys->available_audio_rates;
    }
    static const std::vector<u32> probed = audiowrap::probe_available_rates();
    return probed;
}

inline i32 xbox_audio_option_val(const AppSettings &settings, const char *ck, const full_system *fsys,
                                 const char *key, i32 fallback) {
    if (fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX) {
        for (const jsm_core_option &opt : fsys->sys->options) {
            if (opt.key[0] && std::strcmp(opt.key, key) == 0) return opt.value;
        }
    }
    if (!ck) return fallback;
    const i32 implied = implied_option_default(settings, ck, jsm::systems::XBOX, key, fallback);
    return settings.get_core_option(ck, key, implied);
}

// A preset's or Reset's value that clears the setting: the option's default (implied_option_default's) applies.
constexpr i32 xbox_audio_default_value = INT32_MIN;

inline bool xbox_audio_option_set(const AppSettings &settings, const char *ck, const char *key) {
    return settings.get_core_option(ck, key, xbox_audio_default_value) != xbox_audio_default_value;
}

inline int detect_xbox_audio_preset(const AppSettings &settings, const full_system *fsys) {
    const char *ck = AppSettings::sys_to_core_key(jsm::systems::XBOX);
    if (!ck) return -1;

    const i32 endpoint = xbox_audio_option_val(settings, ck, fsys, "audio_endpoint", 0);
    const i32 hp_spatial = xbox_audio_option_val(settings, ck, fsys, "headphones_spatial", 0);
    const i32 spk_layout = xbox_audio_option_val(settings, ck, fsys, "speakers_layout", 0);
    const i32 xtc = xbox_audio_option_val(settings, ck, fsys, "xbox_sensaura_xtc", 0);
    // Unset is Automatic: the low-power default (Symphony) is no choice of the user's.
    const i32 dsp = settings.get_core_option(ck, "xbox_dsp_emulation", -1);

    if (dsp == 2) return 4;
    if (dsp != -1 || xtc != 0 || xbox_audio_option_set(settings, ck, "xbox_av_pack")) return -1;
    if (endpoint == 0 && hp_spatial == 0 && spk_layout == 0) return 0;
    if (endpoint == 1 && hp_spatial == 2) return 1;
    if (endpoint == 2 && spk_layout == 2) return 2;
    if (endpoint == 2 && spk_layout == 1) return 3;
    return -1;
}

inline audio_preset_result commit_xbox_audio_updates(
    AppSettings &settings, full_system *fsys, const char *ck,
    const std::vector<std::pair<const char *, i32>> &updates) {
    audio_preset_result res{};
    if (!ck) return res;

    const bool xbox_live = (fsys && fsys->sys && fsys->sys->kind == jsm::systems::XBOX);
    const xbox_audio_route prev_route = resolve_xbox_audio_route(settings, ck);

    for (const auto &[key, value] : updates) {
        if (value == xbox_audio_default_value) settings.clear_core_option(ck, key);
        else settings.set_core_option(ck, key, value);
    }

    // The values the options now have, defaults resolved after every update (they follow the route).
    auto effective = [&](const char *key, i32 value) -> i32 {
        if (value != xbox_audio_default_value) return value;
        return settings.get_core_option(ck, key, implied_option_default(settings, ck, jsm::systems::XBOX, key,
                                                                         core_option_default(jsm::systems::XBOX, key)));
    };

    if (xbox_live) {
        const u32 active_ch = fsys->active_audio_ring_channels;
        for (const auto &[key, value] : updates) {
            const i32 now = effective(key, value);
            for (jsm_core_option &live_opt : fsys->sys->options) {
                if (!live_opt.key[0] || std::strcmp(live_opt.key, key) != 0) continue;
                live_opt.value = now;
                const bool is_live_opt = !live_opt.construct_only &&
                    xbox_audio_option_live(key, settings, ck, active_ch);
                if (live_opt.consumer == COC_core && is_live_opt) {
                    if (std::strcmp(key, "xbox_dsp_emulation") == 0)
                        sync_xbox_audio_option_change(settings, ck, key, now, fsys->sys);
                    else
                        fsys->sys->option_changed(key, now);
                }
                break;
            }
        }
        fsys->apply_live_xbox_audio(settings);
    }

    const xbox_audio_route new_route = resolve_xbox_audio_route(settings, ck);
    res.applied = true;
    // The console's audio settings follow the route (implied_option_default): they take a restart.
    res.restart_required = xbox_live && (prev_route.eeprom_stereo != new_route.eeprom_stereo ||
                                         prev_route.ring_channels != new_route.ring_channels);
    return res;
}

inline audio_preset_result apply_xbox_audio_preset(
    AppSettings &settings, full_system *fsys, int preset_index) {
    const char *ck = AppSettings::sys_to_core_key(jsm::systems::XBOX);
    if (!ck || preset_index < 0 || preset_index > 4) return {};

    std::vector<std::pair<const char *, i32>> updates;
    if (preset_index == 4) {
        updates.push_back({"xbox_dsp_emulation", 2}); // Symphony
    } else {
        updates.push_back({"xbox_dsp_emulation", xbox_audio_default_value});
        updates.push_back({"xbox_sensaura_xtc", xbox_audio_default_value});
        updates.push_back({"xbox_av_pack", xbox_audio_default_value});
        switch (preset_index) {
            case 0:
                updates.push_back({"audio_endpoint", xbox_audio_default_value});
                updates.push_back({"headphones_spatial", xbox_audio_default_value});
                updates.push_back({"speakers_layout", xbox_audio_default_value});
                break;
            case 1:
                updates.push_back({"audio_endpoint", 1});
                updates.push_back({"headphones_spatial", 2}); // OS Spatial Audio, else Built-in Binaural
                break;
            case 2:
                updates.push_back({"audio_endpoint", 2});
                updates.push_back({"speakers_layout", 2});
                break;
            case 3:
                updates.push_back({"audio_endpoint", 2});
                updates.push_back({"speakers_layout", 1});
                break;
            default:
                break;
        }
    }
    return commit_xbox_audio_updates(settings, fsys, ck, updates);
}

inline audio_preset_result reset_xbox_audio_defaults(AppSettings &settings, full_system *fsys) {
    settings.set_audio_output_rate(0);
    settings.set_audio_prime_padding(1);

    const char *ck = AppSettings::sys_to_core_key(jsm::systems::XBOX);
    if (!ck) return {true, false};

    std::vector<jsm_core_option> defs;
    populate_core_options(jsm::systems::XBOX, defs);
    if (defs.empty()) return {true, false};

    // Every Audio option back to its default: unset, so the defaults that follow the computer apply.
    std::vector<std::pair<const char *, i32>> updates;
    updates.reserve(defs.size());
    for (const jsm_core_option &opt : defs) {
        if (opt.key[0] && !opt.runtime_only && is_xbox_audio_managed_option(opt)) {
            updates.push_back({opt.key, xbox_audio_default_value});
        }
    }
    return commit_xbox_audio_updates(settings, fsys, ck, updates);
}

namespace audio_diagram_detail {

inline ImU32 mul_alpha(ImU32 col, float a) noexcept {
    const float clamped = std::clamp(a, 0.0f, 1.0f);
    const auto cur = static_cast<float>((col >> IM_COL32_A_SHIFT) & 0xFFu);
    const auto next = static_cast<ImU32>(std::clamp(cur * clamped, 0.0f, 255.0f));
    return (col & ~(0xFFu << IM_COL32_A_SHIFT)) | (next << IM_COL32_A_SHIFT);
}

inline ImU32 imgui_col_with_alpha(ImGuiCol idx, float alpha_override) noexcept {
    ImVec4 c = ImGui::GetStyleColorVec4(idx);
    c.w = std::clamp(alpha_override, 0.0f, 1.0f);
    return ImGui::ColorConvertFloat4ToU32(c);
}

inline void draw_centered_fit_text(ImDrawList *dl, ImFont *font, float font_size, float min_font_size,
                                   float center_x, float top_y, float max_w, ImU32 col,
                                   const char *text) {
    if (!dl || !font || !text || !text[0] || max_w <= 2.0f) return;
    float fs = font_size;
    ImVec2 sz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text);
    if (sz.x > max_w && sz.x > 1.0f) {
        fs = std::max(min_font_size, fs * (max_w / sz.x));
        sz = font->CalcTextSizeA(fs, FLT_MAX, 0.0f, text);
    }
    const bool clip = sz.x > max_w;
    if (clip) {
        dl->PushClipRect(ImVec2(center_x - max_w * 0.5f, top_y - 2.0f),
                         ImVec2(center_x + max_w * 0.5f, top_y + sz.y + 4.0f), true);
    }
    dl->AddText(font, fs, ImVec2(center_x - sz.x * 0.5f, top_y), col, text);
    if (clip) dl->PopClipRect();
}

inline void draw_endpoint_glyph(ImDrawList *dl, ImVec2 center, float s, bool headphones, ImU32 col) {
    if (headphones) {
        constexpr float kPi = 3.14159265f;
        dl->PathArcTo(ImVec2(center.x, center.y + 1.5f * s), 4.6f * s, kPi, kPi * 2.0f, 12);
        dl->PathStroke(col, ImDrawFlags_None, 1.4f * s);
        dl->AddRectFilled(ImVec2(center.x - 5.8f * s, center.y + 0.8f * s),
                          ImVec2(center.x - 3.6f * s, center.y + 5.2f * s), col, 1.1f * s);
        dl->AddRectFilled(ImVec2(center.x + 3.6f * s, center.y + 0.8f * s),
                          ImVec2(center.x + 5.8f * s, center.y + 5.2f * s), col, 1.1f * s);
    } else {
        dl->AddRectFilled(ImVec2(center.x - 5.4f * s, center.y - 1.2f * s),
                          ImVec2(center.x - 3.2f * s, center.y + 2.6f * s), col, 0.5f * s);
        dl->AddQuadFilled(ImVec2(center.x - 3.2f * s, center.y - 1.2f * s),
                          ImVec2(center.x - 0.6f * s, center.y - 3.4f * s),
                          ImVec2(center.x - 0.6f * s, center.y + 4.8f * s),
                          ImVec2(center.x - 3.2f * s, center.y + 2.6f * s), col);
        dl->PathArcTo(ImVec2(center.x - 0.4f * s, center.y + 0.7f * s), 3.4f * s, -0.60f, 0.60f, 6);
        dl->PathStroke(col, ImDrawFlags_None, 1.2f * s);
        dl->PathArcTo(ImVec2(center.x - 0.4f * s, center.y + 0.7f * s), 5.6f * s, -0.55f, 0.55f, 6);
        dl->PathStroke(col, ImDrawFlags_None, 1.1f * s);
    }
}

} // namespace audio_diagram_detail

inline float audio_signal_path_height(float scale = 1.0f) noexcept {
    return 78.0f * scale;
}

inline void draw_audio_signal_path(ImDrawList *dl, ImVec2 origin, float avail_w,
                                   const xbox_audio_route &route,
                                   const audio_diagram_style &style = {}) {
    if (!dl || avail_w <= 60.0f) return;

    const float s = std::max(0.5f, style.scale);
    const float a = std::clamp(style.alpha, 0.0f, 1.0f);
    ImFont *font = ImGui::GetFont();
    const audio_ui_strings &str = get_audio_ui_strings();

    const float pad_x = 4.0f * s;
    const float inner_w = std::max(220.0f * s, avail_w - pad_x * 2.0f);
    const float gap_w = std::clamp(inner_w * 0.06f, 14.0f * s, 38.0f * s);
    const float box_w = (inner_w - 3.0f * gap_w) * 0.25f;
    const float box_h = 66.0f * s;
    const float box_y = origin.y + 6.0f * s;
    const float bar_h = std::max(2.5f, 3.0f * s);
    const float mid_y = box_y + box_h * 0.5f;
    const float rounding = 7.0f * s;

    const bool hp = route.endpoint == xbox_audio_route::endpoint_kind::headphones;
    const auto proc = xbox_audio_processor_title(route, str);

    const char *src_title = route.dsp_mode == 1 ? str.src_gp_jit : route.dsp_mode == 2 ? str.src_gp_hle : str.src_gp_off;
    const char *src_sub = route.dsp_mode == 1 ? str.src_sub_jit : route.dsp_mode == 2 ? str.src_sub_hle : str.src_sub_off;

    const char *bus_title = route.ring_channels == 2
        ? (route.sensaura_xtc ? str.bus_2ch_xtc : str.bus_2ch_game)
        : str.bus_6ch;
    const char *bus_sub = route.ring_channels == 2
        ? (route.sensaura_xtc ? str.bus_2ch_sub : str.bus_2ch_game_sub)
        : str.bus_6ch_sub;

    const char *ep_title = hp ? str.ep_headphones : str.ep_speakers;
    const char *ep_sub = "2.0 Stereo";
    if (route.ring_channels == 2) {
        ep_sub = "2.0 Stereo";
    } else if (route.mac_spatial) {
        ep_sub = "Apple Spatial";
    } else if (hp && route.headphones == xbox_audio_route::hp_mode::os_spatial) {
        ep_sub = route.mac_spatial ? "Apple Spatial" : "Spatial 6ch Bed";
    } else if (hp && route.headphones == xbox_audio_route::hp_mode::binaural) {
        ep_sub = "3D Binaural";
    } else if ((hp && route.headphones == xbox_audio_route::hp_mode::discrete_51) ||
               (!hp && route.speakers == xbox_audio_route::spk_mode::surround_51)) {
        ep_sub = "5.1 Surround";
    }

    const char *proc_to_ep_badge = "2ch";
    if (route.ring_channels != 2) {
        if (route.mac_spatial) {
            proc_to_ep_badge = "Spatial";
        } else if (hp) {
            switch (route.headphones) {
                case xbox_audio_route::hp_mode::os_spatial: proc_to_ep_badge = "Spatial"; break;
                case xbox_audio_route::hp_mode::binaural: proc_to_ep_badge = "Binaural"; break;
                case xbox_audio_route::hp_mode::discrete_51: proc_to_ep_badge = "5.1"; break;
                case xbox_audio_route::hp_mode::game_stereo: break;
            }
        } else if (route.speakers == xbox_audio_route::spk_mode::surround_51) {
            proc_to_ep_badge = "5.1";
        }
    }

    enum class stage_tone : u8 { source_green, active_blue, warm_amber };
    struct node_spec {
        const char *eyebrow;
        const char *title;
        const char *sub;
        stage_tone tone;
        bool is_endpoint;
    };

    const std::array<node_spec, 4> nodes = {{
        {"DSP SOURCE", src_title, src_sub, route.dsp_mode == 1 ? stage_tone::source_green : stage_tone::warm_amber, false},
        {"MIX BUS", bus_title, bus_sub, route.ring_channels == 6 ? stage_tone::active_blue : stage_tone::warm_amber, false},
        {"PROCESSOR", proc.first, proc.second, stage_tone::active_blue, false},
        {nullptr, ep_title, ep_sub, stage_tone::active_blue, true},
    }};

    const ImU32 card_fill_dark = style.night_theme
        ? IM_COL32(28, 33, 43, 245)
        : IM_COL32(34, 39, 49, 245);
    const ImU32 card_fill_endpoint = style.night_theme
        ? IM_COL32(32, 39, 52, 248)
        : IM_COL32(38, 44, 56, 248);

    const ImU32 col_eyebrow = IM_COL32(158, 168, 184, 255);
    const ImU32 col_title = IM_COL32(238, 241, 246, 255);
    const ImU32 col_sub = IM_COL32(182, 190, 204, 255);

    const ImU32 col_source = IM_COL32(72, 188, 92, 245);
    const ImU32 col_blue = IM_COL32(84, 172, 244, 248);
    const ImU32 col_warm = IM_COL32(226, 170, 68, 245);

    bool dark_bg = style.night_theme;
    if (!style.night_theme) {
        const ImVec4 bg = ImGui::GetStyleColorVec4(ImGuiCol_WindowBg);
        const float luma = 0.2126f * bg.x + 0.7152f * bg.y + 0.0722f * bg.z;
        dark_bg = (luma < 0.5f);
    }
    const ImU32 col_arrow = style.night_theme
        ? IM_COL32(152, 164, 184, 230)
        : audio_diagram_detail::imgui_col_with_alpha(ImGuiCol_TextDisabled, 0.90f);
    const ImU32 col_badge = dark_bg
        ? IM_COL32(114, 190, 252, 255)
        : IM_COL32(28, 102, 186, 255);

    const float fs_eye = 9.5f * s;
    const float fs_title = 13.0f * s;
    const float fs_sub = 11.0f * s;
    const float fs_badge = 9.5f * s;
    const float text_pad = 7.0f * s;

    for (size_t i = 0; i < nodes.size(); ++i) {
        const float x0 = origin.x + pad_x + static_cast<float>(i) * (box_w + gap_w);
        const float x1 = x0 + box_w;
        const float cx = (x0 + x1) * 0.5f;
        const float node_alpha = (i == 0) ? 1.0f : a;

        ImU32 accent = col_blue;
        switch (nodes[i].tone) {
            case stage_tone::source_green: accent = col_source; break;
            case stage_tone::active_blue: accent = col_blue; break;
            case stage_tone::warm_amber: accent = col_warm; break;
        }
        const ImU32 fill = audio_diagram_detail::mul_alpha(
            nodes[i].is_endpoint ? card_fill_endpoint : card_fill_dark, node_alpha);
        const ImU32 bar_col = audio_diagram_detail::mul_alpha(accent, node_alpha);
        const ImU32 border = audio_diagram_detail::mul_alpha(accent, node_alpha * (nodes[i].is_endpoint ? 0.62f : 0.45f));

        dl->AddRectFilled(ImVec2(x0, box_y), ImVec2(x1, box_y + box_h), fill, rounding);
        dl->PushClipRect(ImVec2(x0, box_y), ImVec2(x1, box_y + bar_h), true);
        dl->AddRectFilled(ImVec2(x0, box_y), ImVec2(x1, box_y + rounding * 2.0f),
                          bar_col, rounding, ImDrawFlags_RoundCornersTop);
        dl->PopClipRect();
        dl->AddRect(ImVec2(x0, box_y), ImVec2(x1, box_y + box_h), border, rounding, 0,
                    (nodes[i].is_endpoint ? 1.25f : 1.0f) * s);

        const float text_max_w = std::max(12.0f, box_w - text_pad * 2.0f);
        if (nodes[i].is_endpoint) {
            audio_diagram_detail::draw_endpoint_glyph(
                dl, ImVec2(cx, box_y + 13.0f * s), s, hp,
                audio_diagram_detail::mul_alpha(accent, node_alpha));
        } else if (nodes[i].eyebrow) {
            audio_diagram_detail::draw_centered_fit_text(
                dl, font, fs_eye, 7.5f * s, cx, box_y + 9.0f * s, text_max_w,
                audio_diagram_detail::mul_alpha(col_eyebrow, node_alpha), nodes[i].eyebrow);
        }

        audio_diagram_detail::draw_centered_fit_text(
            dl, font, fs_title, 9.0f * s, cx, box_y + 25.0f * s, text_max_w,
            audio_diagram_detail::mul_alpha(col_title, node_alpha), nodes[i].title);

        audio_diagram_detail::draw_centered_fit_text(
            dl, font, fs_sub, 8.0f * s, cx, box_y + 44.0f * s, text_max_w,
            audio_diagram_detail::mul_alpha(col_sub, node_alpha), nodes[i].sub);

        if (i + 1 < nodes.size()) {
            const float ax0 = x1 + 2.0f * s;
            const float ax1 = x1 + gap_w - 3.0f * s;
            const ImU32 arrow_col = audio_diagram_detail::mul_alpha(col_arrow, a);
            if (ax1 > ax0 + 4.0f * s) {
                dl->AddLine(ImVec2(ax0, mid_y), ImVec2(ax1 - 4.0f * s, mid_y), arrow_col, 1.4f * s);
                dl->AddTriangleFilled(ImVec2(ax1, mid_y),
                                      ImVec2(ax1 - 5.5f * s, mid_y - 3.6f * s),
                                      ImVec2(ax1 - 5.5f * s, mid_y + 3.6f * s), arrow_col);
                if (i >= 1 && gap_w >= 14.0f * s) {
                    const char *badge = (i == 1)
                        ? (route.ring_channels == 2 ? "2ch" : "6ch")
                        : proc_to_ep_badge;
                    audio_diagram_detail::draw_centered_fit_text(
                        dl, font, fs_badge, 7.0f * s, (ax0 + ax1) * 0.5f,
                        mid_y - 16.0f * s, std::max(8.0f, gap_w - 1.0f * s),
                        audio_diagram_detail::mul_alpha(col_badge, a), badge);
                }
            }
        }
    }
}
