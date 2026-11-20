#pragma once
// Apple's spatial renderer, AUSpatialMixer, AudioToolbox: binaural stereo for headphones, or
// virtualized for built-in or external speakers.
#include "helpers/int.h"

struct spatial_renderer {
    enum class output : u32 { headphones = 1, built_in_speakers = 2, external_speakers = 3 };
    spatial_renderer() = default;
    spatial_renderer(const spatial_renderer &) = delete;
    spatial_renderer &operator=(const spatial_renderer &) = delete;
    ~spatial_renderer() { destroy(); }

    static output default_output();
    static output followed_output();
    bool init(f64 rate, u32 max_frames, output kind);
    void destroy();
    bool set_output(output kind);
    void follow_default_output();
    [[nodiscard]] bool ready() const { return unit != nullptr; }
    void set_head(f32 yaw, f32 pitch, f32 roll);
    void follow_head() { following_head = true; applied_head = ~0ull; }
    static void publish_head(bool tracked, f32 yaw, f32 pitch, f32 roll);
    // The mixer tracks the listener's head itself, from their headphones, as macOS does,
    // recentring on its own.
    static void set_mixer_head_tracking(bool on);
    static bool mixer_head_tracking();
    [[nodiscard]] bool mixer_tracking_active() const;
    // AC-3 order L C R Ls Rs LFE.
    bool render(const f32 *const in[6], f32 *left, f32 *right, u32 frames);
    [[nodiscard]] f64 latency() const { return latency_s; }

    void *unit{}; // AudioUnit
    const f32 *const *source{};
    f64 sample_time{};
    f64 latency_s{};
    u32 limit{};
    output current{output::headphones};
    bool following{}, following_head{}, mixer_tracking{};
    u64 applied_head{~0ull};
};
