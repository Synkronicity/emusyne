#pragma once

// Copyright (c) 2026 Will Bonnett (Synkronicity)
// PolyForm Noncommercial License 1.0.0 — see LICENSE for terms.

#include <array>

struct audio_ui_strings {
    const char *page_title = "Audio";
    const char *presets_section = "Presets";
    const char *signal_path_section = "Signal Path";
    const char *xbox_audio_section = "Xbox Audio";
    const char *host_output_section = "Host Output";
    const char *advanced_section = "Advanced";
    const char *advanced_toggle_label = "Advanced options";
    const char *reset_defaults = "Reset Audio Defaults";
    const char *open_audio_settings = "Open Audio Settings...";
    const char *xbox_options_audio_note = "Xbox audio presets, routing, sample rate, and voice settings live in the Audio page.";

    std::array<const char *, 5> preset_names = {
        "Auto (Recommended)",
        "Headphones 3D",
        "Home Theater 5.1",
        "Stereo Speakers",
        "Low-Power Fast DSP",
    };

    std::array<const char *, 5> preset_helps = {
        "Automatic endpoint detection, OS/binaural headphones or 5.1/2.0 speakers, HDTV AV pack, and Automatic Audio DSPs.",
        "Routes 5.1 console sound for headphones (OS Spatial Audio if enabled, or Built-in 3D Binaural HRTF).",
        "Outputs discrete 5.1 surround sound for multi-channel speakers and receivers (folds to stereo on 2ch outputs).",
        "Configures 2.0 stereo speaker output with ITU-R BS.775 fold-down and C1 soft limiting.",
        "Switches Xbox Audio DSP emulation to fast HLE voice mixing with built-in Freeverb reverb.",
    };

    const char *reset_help =
        "Restores all Xbox audio options, AV pack (HDTV), Audio DSPs (Automatic), output sample rate, and ramp cushion to defaults.";

    // Signal-path stages
    const char *src_gp_jit = "MCPX VP + GP JIT";
    const char *src_gp_hle = "MCPX VP + HLE Freeverb";
    const char *src_sub_jit = "Full DSPs";
    const char *src_sub_hle = "Fast HLE DSP";

    const char *bus_6ch = "6ch Discrete Float";
    const char *bus_6ch_sub = "L C R Ls Rs LFE";
    const char *bus_2ch_xtc = "2ch Sensaura XTC";
    const char *bus_2ch_sub = "EEPROM Stereo";

    const char *proc_binaural = "Built-In Binaural HRTF";
    const char *proc_binaural_sub = "Woodworth 3D HRTF";
    const char *proc_win_spatial = "Windows Spatial Bed";
    const char *proc_win_spatial_sub = "Sonic / Atmos 6ch";
    const char *proc_apple_spatial = "Apple Spatial Mixer";
    const char *proc_apple_spatial_sub = "AUSpatialMixer";
    const char *proc_direct_51 = "Direct 5.1 PCM";
    const char *proc_direct_51_sub = "Discrete 6ch Out";
    const char *proc_bs775 = "ITU-R BS.775 + C1";
    const char *proc_bs775_sub = "2.0 Soft-Limited";
    const char *proc_direct_2ch = "Direct 2ch PCM";
    const char *proc_direct_2ch_sub = "Sensaura Passthrough";

    const char *ep_headphones = "Headphones";
    const char *ep_speakers = "Speakers";

    // Global host output controls
    const char *output_sample_rate = "Output sample rate";
    const char *output_sample_rate_help =
        "Output sample rate sent to the audio device.\n"
        "Takes effect when the next core is loaded.\n"
        "Prefer 48000 Hz to avoid double-resampling.";
    const char *startup_ramp = "Startup ramp cushion";
    const char *startup_ramp_help =
        "Prepend a silent-to-audio ramp of this length before the first sample when resuming play.\n"
        "Prevents a click if the audio device woke up mid-frame. 1/4 frame is a good default.";
    const char *auto_detect = "Auto-detect";
    const char *takes_effect_next_core = "(takes effect on next core load)";
    std::array<const char *, 4> ramp_labels = { "None", "1/4 frame", "1/2 frame", "1 frame" };

    // First-run pill
    const char *first_run_audio_prefix = "Audio:";
    const char *first_run_endpoint_auto = "Auto";
    const char *first_run_endpoint_headphones = "Headphones";
    const char *first_run_endpoint_speakers = "Speakers";
    const char *first_run_hint_mouse = "Click or press Tab to cycle audio endpoint";
    const char *first_run_hint_gamepad = "Click, Tab, or View to cycle audio endpoint";

    // Status notices
    const char *status_preset_applied = "Audio preset applied";
    const char *status_restart_eeprom = "Applied \xe2\x80\x94 restart game for EEPROM change";
    const char *status_defaults_restored = "Audio defaults restored";

    // Console UI row helps
    const char *console_audio_row_help =
        "Presets, live 3D headphone/speaker routing, signal-path diagram, sample rate, and microphone settings.";
    const char *console_advanced_toggle_help =
        "Low-level Xbox EEPROM audio flags and AV pack overrides. Usually unnecessary.";
};

inline const audio_ui_strings &get_audio_ui_strings() noexcept {
    static constexpr audio_ui_strings strings{};
    return strings;
}
