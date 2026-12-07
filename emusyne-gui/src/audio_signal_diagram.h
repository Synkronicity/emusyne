#pragma once

// Copyright (c) 2026 Will Bonnett (Synkronicity)
// PolyForm Noncommercial License 1.0.0 — see LICENSE for terms.

#include <algorithm>
#include <array>
#include <cfloat>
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
        return {s.proc_direct_2ch, route.sensaura_xtc ? s.proc_direct_2ch_sub : s.bus_2ch_sub};
    }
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
        }
    }
    if (route.speakers == xbox_audio_route::spk_mode::surround_51) {
        return {s.proc_direct_51, s.proc_direct_51_sub};
    }
    return {s.proc_bs775, s.proc_bs775_sub};
}

inline bool is_xbox_audio_or_advanced_key(std::string_view category, std::string_view key) noexcept {
    if (category == "Audio") return true;
    return category == "Advanced" && (key == "xbox_eeprom_audio" || key == "xbox_av_pack");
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

inline int detect_xbox_audio_preset(const AppSettings &settings, const full_system *fsys) {
    const char *ck = AppSettings::sys_to_core_key(jsm::systems::XBOX);
    if (!ck) return -1;

    std::vector<jsm_core_option> defs;
    populate_core_options(jsm::systems::XBOX, defs);
    if (defs.empty()) return -1;

    auto find_def = [&](const char *key, i32 fallback) -> i32 {
        for (const jsm_core_option &opt : defs) {
            if (opt.key[0] && std::strcmp(opt.key, key) == 0) return opt.value;
        }
        return fallback;
    };

    const i32 def_eeprom = find_def("xbox_eeprom_audio", -1);
    const i32 def_av = find_def("xbox_av_pack", 1);

    const i32 endpoint = xbox_audio_option_val(settings, ck, fsys, "audio_endpoint", 0);
    const i32 hp_spatial = xbox_audio_option_val(settings, ck, fsys, "headphones_spatial", 0);
    const i32 spk_layout = xbox_audio_option_val(settings, ck, fsys, "speakers_layout", 0);
    const i32 xtc = xbox_audio_option_val(settings, ck, fsys, "xbox_sensaura_xtc", 0);
    const i32 dsp = xbox_audio_option_val(settings, ck, fsys, "xbox_dsp_emulation", -1);
    const i32 eeprom = xbox_audio_option_val(settings, ck, fsys, "xbox_eeprom_audio", def_eeprom);
    const i32 av_pack = xbox_audio_option_val(settings, ck, fsys, "xbox_av_pack", def_av);

    if (dsp == 0) return 4;
    if (dsp != -1 || xtc != 0 || eeprom != def_eeprom || av_pack != def_av) return -1;
    if (endpoint == 0 && hp_spatial == 0 && spk_layout == 0) return 0;
    if (endpoint == 1 && hp_spatial == 0) return 1;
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
    const bool prev_eeprom_stereo = resolve_xbox_audio_route(settings, ck).eeprom_stereo;

    auto apply_one = [&](const char *key, i32 value) {
        settings.set_core_option(ck, key, value);
        if (xbox_live) {
            for (jsm_core_option &live_opt : fsys->sys->options) {
                if (live_opt.key[0] && std::strcmp(live_opt.key, key) == 0) {
                    live_opt.value = value;
                    break;
                }
            }
        }
        sync_xbox_audio_option_change(settings, ck, key, value, xbox_live ? fsys->sys : nullptr);
    };

    for (const auto &[key, value] : updates) {
        apply_one(key, value);
    }

    if (xbox_live) {
        const u32 active_ch = fsys->active_audio_ring_channels;
        for (const auto &[key, value] : updates) {
            for (const jsm_core_option &live_opt : fsys->sys->options) {
                if (!live_opt.key[0] || std::strcmp(live_opt.key, key) != 0) continue;
                const bool is_live_opt = !live_opt.construct_only &&
                    xbox_audio_option_live(key, settings, ck, active_ch);
                if (live_opt.consumer == COC_core && is_live_opt) {
                    fsys->sys->option_changed(key, value);
                }
                break;
            }
        }
        fsys->apply_live_xbox_audio(settings);
    }

    const bool new_eeprom_stereo = resolve_xbox_audio_route(settings, ck).eeprom_stereo;
    res.applied = true;
    res.restart_required = xbox_live && (prev_eeprom_stereo != new_eeprom_stereo);
    return res;
}

inline audio_preset_result apply_xbox_audio_preset(
    AppSettings &settings, full_system *fsys, int preset_index) {
    const char *ck = AppSettings::sys_to_core_key(jsm::systems::XBOX);
    if (!ck || preset_index < 0 || preset_index > 4) return {};

    std::vector<jsm_core_option> defs;
    populate_core_options(jsm::systems::XBOX, defs);
    if (defs.empty()) return {};

    auto find_def = [&](const char *key, i32 fallback) -> i32 {
        for (const jsm_core_option &opt : defs) {
            if (opt.key[0] && std::strcmp(opt.key, key) == 0) return opt.value;
        }
        return fallback;
    };

    std::vector<std::pair<const char *, i32>> updates;
    if (preset_index == 4) {
        updates.push_back({"xbox_dsp_emulation", 0});
    } else {
        updates.push_back({"xbox_dsp_emulation", -1});
        updates.push_back({"xbox_sensaura_xtc", 0});
        updates.push_back({"xbox_eeprom_audio", find_def("xbox_eeprom_audio", -1)});
        updates.push_back({"xbox_av_pack", find_def("xbox_av_pack", 1)});
        switch (preset_index) {
            case 0:
                updates.push_back({"audio_endpoint", 0});
                updates.push_back({"headphones_spatial", 0});
                updates.push_back({"speakers_layout", 0});
                break;
            case 1:
                updates.push_back({"audio_endpoint", 1});
                updates.push_back({"headphones_spatial", 0});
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

    std::vector<std::pair<const char *, i32>> updates;
    updates.reserve(defs.size());
    for (const jsm_core_option &opt : defs) {
        if (opt.key[0] && !opt.runtime_only && is_xbox_audio_managed_option(opt)) {
            updates.push_back({opt.key, opt.value});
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
    return 76.0f * scale;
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
    const float gap_w = std::clamp(inner_w * 0.042f, 10.0f * s, 26.0f * s);
    const float box_w = (inner_w - 3.0f * gap_w) * 0.25f;
    const float box_h = 64.0f * s;
    const float box_y = origin.y + 6.0f * s;
    const float mid_y = box_y + box_h * 0.5f;
    const float rounding = 7.0f * s;

    const bool hp = route.endpoint == xbox_audio_route::endpoint_kind::headphones;
    const auto proc = xbox_audio_processor_title(route, str);

    const char *src_title = route.dsp_accurate ? str.src_gp_jit : str.src_gp_hle;
    const char *src_sub = route.dsp_accurate ? str.src_sub_jit : str.src_sub_hle;

    const char *bus_title = route.ring_channels == 2
        ? (route.sensaura_xtc ? str.bus_2ch_xtc : str.bus_2ch_sub)
        : str.bus_6ch;
    const char *bus_sub = route.ring_channels == 2
        ? (route.sensaura_xtc ? str.bus_2ch_sub : "2ch Float")
        : str.bus_6ch_sub;

    const char *ep_title = hp ? str.ep_headphones : str.ep_speakers;
    char ep_sub[40];
    if (route.host_channels >= 6) {
        if (hp && route.headphones == xbox_audio_route::hp_mode::os_spatial) {
            std::snprintf(ep_sub, sizeof(ep_sub), "%s", route.mac_spatial ? "Spatial 6ch" : "Spatial 6ch Bed");
        } else {
            std::snprintf(ep_sub, sizeof(ep_sub), "5.1 Surround");
        }
    } else if (hp && route.headphones == xbox_audio_route::hp_mode::binaural) {
        std::snprintf(ep_sub, sizeof(ep_sub), "3D Binaural");
    } else {
        std::snprintf(ep_sub, sizeof(ep_sub), "2.0 Stereo");
    }

    struct node_spec {
        const char *eyebrow;
        const char *title;
        const char *sub;
        bool accent_tint;
        bool warm_tint;
        bool is_endpoint;
    };

    const std::array<node_spec, 4> nodes = {{
        {"DSP SOURCE", src_title, src_sub, false, !route.dsp_accurate, false},
        {"MIX BUS", bus_title, bus_sub, route.ring_channels == 6, route.ring_channels == 2, false},
        {"PROCESSOR", proc.first, proc.second, true, false, false},
        {nullptr, ep_title, ep_sub, true, false, true},
    }};

    const ImU32 night_fill = IM_COL32(28, 34, 46, 240);
    const ImU32 night_accent_fill = IM_COL32(34, 52, 76, 245);
    const ImU32 night_warm_fill = IM_COL32(52, 42, 28, 240);
    const ImU32 night_border = IM_COL32(72, 82, 102, 220);
    const ImU32 night_accent = IM_COL32(92, 168, 242, 245);
    const ImU32 night_warm = IM_COL32(224, 174, 82, 235);
    const ImU32 night_main = IM_COL32(236, 240, 245, 255);
    const ImU32 night_dim = IM_COL32(150, 162, 180, 255);

    const ImU32 col_text = style.night_theme
        ? night_main
        : audio_diagram_detail::imgui_col_with_alpha(ImGuiCol_Text, 1.0f);
    const ImU32 col_dim = style.night_theme
        ? night_dim
        : audio_diagram_detail::imgui_col_with_alpha(ImGuiCol_TextDisabled, 1.0f);
    const ImU32 col_accent = style.night_theme
        ? night_accent
        : audio_diagram_detail::imgui_col_with_alpha(ImGuiCol_CheckMark, 0.95f);
    const ImU32 col_warm = style.night_theme ? night_warm : IM_COL32(215, 152, 56, 235);

    const ImU32 fill_base = style.night_theme
        ? night_fill
        : audio_diagram_detail::imgui_col_with_alpha(ImGuiCol_FrameBg, 0.72f);
    const ImU32 fill_accent = style.night_theme
        ? night_accent_fill
        : audio_diagram_detail::imgui_col_with_alpha(ImGuiCol_FrameBgHovered, 0.85f);
    const ImU32 fill_warm = style.night_theme
        ? night_warm_fill
        : IM_COL32(82, 64, 34, 165);
    const ImU32 border_base = style.night_theme
        ? night_border
        : audio_diagram_detail::imgui_col_with_alpha(ImGuiCol_Border, 0.80f);

    const float fs_eye = 9.5f * s;
    const float fs_title = 13.0f * s;
    const float fs_sub = 11.0f * s;
    const float fs_badge = 10.0f * s;
    const float text_pad = 7.0f * s;

    for (size_t i = 0; i < nodes.size(); ++i) {
        const float x0 = origin.x + pad_x + static_cast<float>(i) * (box_w + gap_w);
        const float x1 = x0 + box_w;
        const float cx = (x0 + x1) * 0.5f;
        const float node_alpha = (i == 0) ? 1.0f : a;

        ImU32 fill = nodes[i].warm_tint ? fill_warm : (nodes[i].accent_tint ? fill_accent : fill_base);
        ImU32 border = nodes[i].warm_tint ? col_warm : (nodes[i].accent_tint ? col_accent : border_base);
        fill = audio_diagram_detail::mul_alpha(fill, node_alpha);
        border = audio_diagram_detail::mul_alpha(border, node_alpha);

        dl->AddRectFilled(ImVec2(x0, box_y), ImVec2(x1, box_y + box_h), fill, rounding);
        dl->AddRect(ImVec2(x0, box_y), ImVec2(x1, box_y + box_h), border, rounding, 0,
                    (nodes[i].is_endpoint ? 1.6f : 1.15f) * s);

        const float text_max_w = std::max(12.0f, box_w - text_pad * 2.0f);
        if (nodes[i].is_endpoint) {
            audio_diagram_detail::draw_endpoint_glyph(
                dl, ImVec2(cx, box_y + 11.0f * s), s, hp,
                audio_diagram_detail::mul_alpha(col_accent, node_alpha));
        } else if (nodes[i].eyebrow) {
            audio_diagram_detail::draw_centered_fit_text(
                dl, font, fs_eye, 7.5f * s, cx, box_y + 7.0f * s, text_max_w,
                audio_diagram_detail::mul_alpha(col_dim, node_alpha), nodes[i].eyebrow);
        }

        audio_diagram_detail::draw_centered_fit_text(
            dl, font, fs_title, 9.0f * s, cx, box_y + 23.0f * s, text_max_w,
            audio_diagram_detail::mul_alpha(col_text, node_alpha), nodes[i].title);

        audio_diagram_detail::draw_centered_fit_text(
            dl, font, fs_sub, 8.0f * s, cx, box_y + 42.0f * s, text_max_w,
            audio_diagram_detail::mul_alpha(col_dim, node_alpha), nodes[i].sub);

        if (i + 1 < nodes.size()) {
            const float ax0 = x1 + 2.0f * s;
            const float ax1 = x1 + gap_w - 3.0f * s;
            const ImU32 arrow_col = audio_diagram_detail::mul_alpha(col_dim, a);
            if (ax1 > ax0 + 4.0f * s) {
                dl->AddLine(ImVec2(ax0, mid_y), ImVec2(ax1 - 4.0f * s, mid_y), arrow_col, 1.4f * s);
                dl->AddTriangleFilled(ImVec2(ax1, mid_y),
                                      ImVec2(ax1 - 5.5f * s, mid_y - 3.6f * s),
                                      ImVec2(ax1 - 5.5f * s, mid_y + 3.6f * s), arrow_col);
                if (i >= 1 && gap_w >= 13.0f * s) {
                    const char *badge = (i == 1)
                        ? (route.ring_channels == 2 ? "2ch" : "6ch")
                        : (route.host_channels >= 6 ? "6ch" : "2ch");
                    audio_diagram_detail::draw_centered_fit_text(
                        dl, font, fs_badge, 7.5f * s, (ax0 + ax1) * 0.5f,
                        mid_y - 15.0f * s, gap_w + 4.0f * s,
                        audio_diagram_detail::mul_alpha(col_accent, a), badge);
                }
            }
        }
    }
}
