#pragma once
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>
#include "helpers/int.h"
#include "helpers/render_scale.h"

namespace XBOX {

inline constexpr u32 scale_steps[] = {6, 9, 10, 12, 18, 24};
inline constexpr u32 scale_steps_count = sizeof scale_steps / sizeof scale_steps[0];
inline u32 scale_step_below(u32 sixths) {
    u32 below = scale_steps[0];
    for (u32 step : scale_steps) if (step < sixths) below = step;
    return below;
}

inline u32 scale_step_above(u32 sixths) {
    for (u32 step : scale_steps) if (step > sixths) return step;
    return scale_steps[scale_steps_count - 1];
}

inline u32 scale_step_covering(u32 sixths) {
    for (u32 step : scale_steps) if (step >= sixths) return step;
    return scale_steps[scale_steps_count - 1];
}

inline u32 scale_step_fitting(f32 shown) {
    for (u32 step : scale_steps)
        if (static_cast<f32>(step) / 6.0f >= shown - 0.1f) return step;
    return scale_steps[scale_steps_count - 1];
}

// Auto (Performance)'s: the sixth over the window's pixels up to 1.67x, the nearest whole scale past it. A console pixel is
// then a whole number of the image's: at 13/6 a 128-pixel target is 277, not 277.33, and what is laid over it by the pixel
// drifts. 1080 lines (2.25x) take 2x and 1600 (3.33x) 3x, where a sixth over them cost a third or a quarter more.
inline u32 scale_nearest_fitting(f32 shown) {
    const u32 sixths = static_cast<u32>(std::max(6.0f, std::ceil(shown * 6.0f - 0.05f)));
    if (sixths <= 10) return sixths;
    const u32 whole = static_cast<u32>(std::max(2.0f, std::ceil(shown - 0.51f)));
    return std::min(whole * 6, scale_step_fitting(shown)); // never more than Auto (Quality)
}

inline u32 render_scale_option_sixths(i32 value) {
    if (value >= 1 && value <= 8) return static_cast<u32>(value) * 6;
    if (value == 109 || value == 110) return static_cast<u32>(value - 100);
    return 0;
}

inline constexpr i32 render_scale_auto_quality = 99;
inline bool render_scale_option_known(i32 value) {
    return value == 0 || value == render_scale_auto_quality || render_scale_option_sixths(value);
}

struct auto_scale {
    // board time: 733 MHz cycles; the game's frames: its Presents, FLIP_INCREMENT_WRITE, or the
    // scanout's start changes, a game that flips by PCRTC_START: Riddick.
    struct counts {
        u64 now_ns{}, frames{}, vblanks{}, behind{}, gpu_wait_ns{}, machine_wait_ns{}, gpu_busy_ns{}, gpu_timed{},
            cycles{}, idle{}, fence{}, board{}, flips{}, starts{}, overlay{}, presents{}, unshown{}, refresh_ns{},
            pipelines{}; // draws' own, built so far
    };
    u32 follow(const counts &c, u32 fits, u32 limit = 0);
    void reset() { *this = {}; }
    void restart_look() {
        if (trial) cap = trial_from;
        trial = 0;
        look = {};
        last_fps = 0.0;
        settling = false;
    }

private:
    u32 shown(u32 fits) const { return cap ? std::min(cap, fits) : fits; }
    counts look;
    u32 cap{};
    bool settling{};
    f64 last_fps{};
    u64 quiet_ns{}, raised_ns{}, probe_ns{};
    f64 retry_s{15.0}, probe_s{60.0};
    f64 probe_fps{};
    i32 trial{};
    u32 trial_from{}, trial_looks{};
    f64 trial_fps{}, trial_after{};
    // A step down while draws' own pipelines were being built says nothing of the scale: the general ones that draw meanwhile
    // are slow on some GPUs. Taken back once the burst is over (Halo 2's first play on an Intel UHD, two bursts of 40 in 15 s,
    // stayed at 1x). A burst is four in two looks: one now and then slows nothing, and would have the scale go up and down
    // with each on a GPU too slow for it.
    bool doubtful{};
    u32 before_burst{}; // the cap ahead of the first such step
    u64 built{}, burst_ns{}; // those built in the last look; the last look in a burst
};

inline u32 auto_scale::follow(const counts &c, u32 fits, u32 limit) {
    if (!look.now_ns) {
        look = c;
        quiet_ns = probe_ns = c.now_ns;
        return shown(fits);
    }
    if (c.now_ns - look.now_ns < 2'000'000'000ull) return shown(fits);
    const counts was = look;
    look = c;
    const u64 built_before = std::exchange(built, c.pipelines >= was.pipelines ? c.pipelines - was.pipelines : 0);
    if (built + built_before >= 4) burst_ns = c.now_ns;
    const u64 vblanks = c.frames >= was.frames ? c.frames - was.frames : 0;
    // A window the machine hardly ran (paused): nothing to judge, and its time does not count toward a retry or
    // a probe, or a pause would raise the scale and the game would drop it again once running.
    if (vblanks < 30) {
        quiet_ns += c.now_ns - was.now_ns;
        probe_ns += c.now_ns - was.now_ns;
        if (raised_ns) raised_ns += c.now_ns - was.now_ns;
        return shown(fits);
    }
    const u64 seen = c.vblanks >= was.vblanks && c.behind >= was.behind ? c.vblanks - was.vblanks : 0;
    const u64 late = seen ? c.behind - was.behind : 0;
    const bool behind = seen >= 30 && late * 4 > seen;
    const f64 span = static_cast<f64>(c.now_ns - was.now_ns);
    const bool counted = c.cycles > was.cycles && c.idle >= was.idle && c.fence >= was.fence && c.board >= was.board;
    const u64 ran = counted ? c.cycles - was.cycles : 0;
    const u64 idled = counted ? c.idle - was.idle : 0, fenced = counted ? c.fence - was.fence : 0;
    const f64 kept = counted ? static_cast<f64>(c.board - was.board) / 0.733 / span : 1.0;
    const f64 gpu_waited = c.gpu_wait_ns >= was.gpu_wait_ns ? static_cast<f64>(c.gpu_wait_ns - was.gpu_wait_ns) / span : 0.0;
    const f64 machine_waited =
        c.machine_wait_ns >= was.machine_wait_ns ? static_cast<f64>(c.machine_wait_ns - was.machine_wait_ns) / span : 0.0;
    const u64 made = c.flips > was.flips ? c.flips - was.flips
                                         : std::max(c.starts >= was.starts ? c.starts - was.starts : 0,
                                                    c.overlay >= was.overlay ? c.overlay - was.overlay : 0);
    const u64 flipped = std::min(made, vblanks);
    const u64 presents = c.presents >= was.presents ? c.presents - was.presents : 0;
    const u64 unshown = presents && c.unshown >= was.unshown ? c.unshown - was.unshown : 0;
    const f64 refreshes = c.refresh_ns ? span / static_cast<f64>(c.refresh_ns) : 0.0;
    const u64 room = !c.refresh_ns ? unshown
                     : refreshes > static_cast<f64>(presents) ? static_cast<u64>(refreshes - static_cast<f64>(presents) + 0.5) : 0;
    const u64 missed = std::min({unshown, room, flipped});
    const bool window_behind = flipped >= 30 && missed * 20 > flipped;
    const bool window_missing = flipped >= 30 && missed * 50 > flipped;
    const f64 fps = flipped >= 10 ? static_cast<f64>(flipped - missed) * 1e9 / span : 0.0;
    const f64 vblank_rate = static_cast<f64>(vblanks) * 1e9 / span;
    const f64 fps2 = fps > 0.0 && last_fps > 0.0 ? (fps + last_fps) / 2.0 : 0.0;
    const f64 limit_rate = limit > 1 ? vblank_rate / static_cast<f64>(limit) : vblank_rate;
    const f64 due_rate = fps2 <= 1.03 * limit_rate ? limit_rate : vblank_rate;
    const bool changed = probe_fps > 0.0 && fps2 > 0.0 && fps2 < 0.85 * probe_fps;
    const u32 current = shown(fits);
    const bool timed = c.gpu_timed > was.gpu_timed && c.gpu_busy_ns >= was.gpu_busy_ns;
    const f64 gpu_busy = timed ? static_cast<f64>(c.gpu_busy_ns - was.gpu_busy_ns) / span : 0.0;
    const bool gpu_bound = timed ? gpu_busy >= 0.35 : gpu_waited >= 0.2;
    const f64 gpu_load = timed ? gpu_busy : gpu_waited;
    const bool fence_held = gpu_bound && ran && idled * 10 <= ran && fenced * 10 >= ran;
    const bool render_held = gpu_bound && machine_waited >= 0.1 && kept <= 0.95;
    const f64 share = vblank_rate > 0.0 ? fps2 / vblank_rate : 0.0;
    const bool capped = (share >= 0.49 && share <= 0.51) || (share >= 0.98 / 3.0 && share <= 1.02 / 3.0);
    const bool render_chain = timed && gpu_busy >= 0.25 && ran && idled * 4 >= ran && fenced * 10 < ran && !capped;
    const u32 next = std::min(scale_step_above(current), fits);
    const f64 more = static_cast<f64>(next) * static_cast<f64>(next) / (static_cast<f64>(current) * static_cast<f64>(current));
    const bool gpu_room =
        fenced * 20 < ran && machine_waited < 0.05 && (timed ? gpu_busy * more < 0.6 : gpu_waited * more < 0.9);
    const char *const load_said = timed ? "the GPU busy" : "the render thread waiting on the GPU";
    const u32 was_cap = cap;
    const bool in_burst = burst_ns && c.now_ns - burst_ns < 5'000'000'000ull;
    if (settling) {
        settling = false;
        last_fps = 0.0;
        return shown(fits);
    }
    last_fps = fps;
    if (vblanks >= 30 && ((gpu_bound && (behind || window_behind)) || fence_held || render_held)) {
        if (current > scale_steps[0]) {
            retry_s = raised_ns && c.now_ns - raised_ns < 30'000'000'000ull ? std::min(retry_s * 2.0, 120.0) : 15.0;
            if (in_burst && !doubtful) before_burst = cap;
            doubtful = in_burst;
            cap = scale_step_below(current);
            raised_ns = 0;
            if (gpu_bound && behind)
                std::fprintf(stderr, "[xbox] render scale Auto: %.3gx, the renderer behind at %.0f%% of vblanks\n",
                             cap / 6.0, 100.0 * static_cast<f64>(late) / static_cast<f64>(seen));
            else if (gpu_bound && window_behind)
                std::fprintf(stderr, "[xbox] render scale Auto: %.3gx, the window missed %.0f%% of the game's frames, %s %.0f%% "
                                     "of the time\n",
                             cap / 6.0, 100.0 * static_cast<f64>(missed) / static_cast<f64>(flipped), load_said, 100.0 * gpu_load);
            else
                std::fprintf(stderr, "[xbox] render scale Auto: %.3gx, %s %.0f%% of the time, the CPU at its fences "
                                     "%.0f%% (idle %.0f%%), the machine on the render thread %.0f%% (board time %.0f%% "
                                     "of the wall's)\n",
                             cap / 6.0, load_said, 100.0 * gpu_load, ran ? 100.0 * static_cast<f64>(fenced) / static_cast<f64>(ran) : 0.0,
                             ran ? 100.0 * static_cast<f64>(idled) / static_cast<f64>(ran) : 0.0, 100.0 * machine_waited, 100.0 * kept);
        }
        trial = 0;
        quiet_ns = c.now_ns;
    } else if (doubtful && !in_burst) {
        doubtful = false;
        trial = 0;
        cap = before_burst;
        raised_ns = quiet_ns = c.now_ns;
        std::fprintf(stderr, "[xbox] render scale Auto: %.3gx again, the game's shaders built\n", shown(fits) / 6.0);
    } else if (trial && ++trial_looks < 2) {
        trial_after = fps;
    } else if (trial) {
        const f64 after = trial_after > 0.0 && fps > 0.0 ? (trial_after + fps) / 2.0 : 0.0;
        const bool told = after > 0.0 && trial_fps > 0.0;
        const f64 gain = told ? after / trial_fps : 1.0;
        const u32 tried = current;
        if (trial > 0 && told && gain < 0.97) {
            retry_s = std::min(retry_s * 2.0, 120.0);
            cap = trial_from;
            raised_ns = 0;
            std::fprintf(stderr, "[xbox] render scale Auto: %.3gx, the game made %.0f%% fewer frames at %.3gx\n",
                         shown(fits) / 6.0, 100.0 * (1.0 - gain), tried / 6.0);
        } else if (trial < 0 && told && gain >= 1.03) {
            probe_s = 20.0;
            probe_fps = 0.0;
            retry_s = std::max(retry_s, 60.0);
            std::fprintf(stderr, "[xbox] render scale Auto: %.3gx, the game makes %.0f%% more frames than at %.3gx\n",
                         tried / 6.0, 100.0 * (gain - 1.0), (trial_from ? std::min(trial_from, fits) : fits) / 6.0);
        } else if (trial < 0) {
            probe_s = std::clamp(probe_s * 2.0, 60.0, 480.0);
            probe_fps = trial_fps;
            cap = trial_from;
            std::fprintf(stderr, "[xbox] render scale Auto: %.3gx again, the game no faster at %.3gx\n", shown(fits) / 6.0,
                         tried / 6.0);
        }
        trial = 0;
        quiet_ns = c.now_ns;
    } else if (vblanks >= 30 && (gpu_bound || render_chain) && current > scale_steps[0] && fps2 > 0.0 && fps2 < 0.97 * due_rate &&
               (static_cast<f64>(c.now_ns - probe_ns) >= probe_s * 1e9 || (changed && c.now_ns - probe_ns >= 20'000'000'000ull))) {
        if (changed) probe_s = 60.0;
        trial = -1;
        trial_from = cap;
        trial_fps = fps2;
        trial_looks = 0;
        cap = scale_step_below(current);
        probe_ns = quiet_ns = c.now_ns;
        if (gpu_bound)
            std::fprintf(stderr, "[xbox] render scale Auto: trying %.3gx, %s %.0f%% of the time\n", cap / 6.0, load_said,
                         100.0 * gpu_load);
        else
            std::fprintf(stderr, "[xbox] render scale Auto: trying %.3gx, the GPU busy %.0f%% of the time, the CPU idle %.0f%% "
                                 "(at its fences %.0f%%), the game at %.0f%% of vblanks\n", cap / 6.0, 100.0 * gpu_load,
                         100.0 * static_cast<f64>(idled) / static_cast<f64>(ran), 100.0 * static_cast<f64>(fenced) / static_cast<f64>(ran),
                         100.0 * fps2 / vblank_rate);
    } else if (vblanks >= 30 && ((seen >= 30 && late * 50 > seen) || window_missing || !gpu_room)) {
        quiet_ns = c.now_ns;
    } else if (cap && static_cast<f64>(c.now_ns - quiet_ns) >= retry_s * 1e9) {
        trial = 1;
        trial_from = cap;
        trial_fps = fps2;
        trial_looks = 0;
        cap = scale_step_above(cap) >= fits ? 0 : scale_step_above(cap);
        raised_ns = quiet_ns = c.now_ns;
        std::fprintf(stderr, "[xbox] render scale Auto: %.3gx again\n", shown(fits) / 6.0);
    }
    settling = cap != was_cap;
    return shown(fits);
}

} // namespace XBOX
