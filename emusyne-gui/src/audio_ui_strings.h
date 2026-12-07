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
    const char *restart_note = "5.1 surround sound changes the console's settings: it applies when a game next starts.";
    const char *override_note = "An Advanced option decides the route: 5.1 surround sound and the downmixes wait.";
    const char *reset_defaults = "Reset Audio Defaults";
    const char *open_audio_settings = "Open Audio Settings...";
    const char *xbox_options_audio_note = "Xbox audio presets, routing, sample rate, and voice settings live in the Audio page.";

    std::array<const char *, 5> preset_names = {
        "Automatic (Recommended)",
        "Headphones",
        "5.1 Speakers",
        "Stereo",
        "Low-Power (Symphony)",
    };

    std::array<const char *, 5> preset_helps = {
        "Emusyne's defaults for this computer: 5.1 surround sound (off on the Steam Deck and Android), the "
        "output detected, its downmix, and no Advanced overrides.",
        "5.1 surround sound for headphones, with the Headphones downmix.",
        "5.1 surround sound for speakers: as 5.1 on an output with more channels, else the Speakers downmix.",
        "5.1 surround sound off: the console says Stereo and its own stereo plays.",
        "Audio DSPs Symphony: the DSPs off, with lightweight mixing and Symphony's built-in reverb, for lower CPU load.",
    };

    const char *reset_help =
        "Restores all audio presets, routing, sample rate, ramp cushion, and advanced flags to defaults.";

    // Signal-path stages
    const char *src_gp_jit = "MCPX VP + GP JIT";
    const char *src_gp_hle = "MCPX VP + Symphony reverb";
    const char *src_gp_off = "MCPX VP";
    const char *src_sub_jit = "Full DSPs";
    const char *src_sub_hle = "Symphony (DSPs off)";
    const char *src_sub_off = "DSPs off, dry";

    const char *bus_6ch = "6ch Discrete Float";
    const char *bus_6ch_sub = "L C R Ls Rs LFE";
    const char *bus_2ch_xtc = "2ch Sensaura XTC";
    const char *bus_2ch_sub = "EEPROM Stereo";
    const char *bus_2ch_game = "2ch Console Stereo";
    const char *bus_2ch_game_sub = "The console's own mix";

    const char *proc_binaural = "Symphony Binaural";
    const char *proc_binaural_sub = "Woodworth 3D HRTF";
    const char *proc_win_spatial = "Windows Spatial Bed";
    const char *proc_win_spatial_sub = "Sonic / Atmos 6ch";
    const char *proc_apple_spatial = "Apple Spatial Mixer";
    const char *proc_apple_spatial_sub = "AUSpatialMixer";
    const char *proc_direct_51 = "Direct 5.1 PCM";
    const char *proc_direct_51_sub = "Discrete 6ch Out";
    const char *proc_bs775 = "Symphony Fold";
    const char *proc_bs775_sub = "ITU-R BS.775, limited";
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

    // The question at the first Xbox start
    const char *surround_question_title = "5.1 surround sound";
    const char *surround_question_text =
        "Enable 5.1 surround sound? The console then plays games in 5.1: as 5.1 on an output with more "
        "channels, mixed down to stereo on headphones and stereo speakers. Settings > Audio changes it later.";
    const char *surround_question_yes = "Yes, and down-mix to 2.0 when 5.1 isn't available";
    const char *surround_question_no = "No, always use 2.0";

    // Status notices
    const char *status_preset_applied = "Audio preset applied";
    const char *status_restart_eeprom = "Applied \xe2\x80\x94 the console's settings change when a game next starts";
    const char *status_defaults_restored = "Audio defaults restored";

    // Console UI row helps
    const char *console_audio_row_help =
        "5.1 surround sound, headphones or speakers and their downmix, signal path, sample rate, and microphones.";
    const char *console_advanced_toggle_help =
        "Route overrides, Sensaura XTC, and the console's own audio settings. Usually unnecessary.";
};

inline const audio_ui_strings &get_audio_ui_strings() noexcept {
    static constexpr audio_ui_strings strings{};
    return strings;
}
