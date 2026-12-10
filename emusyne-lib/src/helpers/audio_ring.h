#pragma once

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <cmath>
#include "int.h"

#ifdef EMUSYNE_AUDIO_CAPTURE
#include <chrono>
#include <cstdarg>
#include <cstdio>

// The audio watch, in EMUSYNE_AUDIO_CAPTURE builds only: each hand-off of samples between threads reports what it
// should never do (frames that reach a ring after the device asked for them, frames a full ring dropped, an APU
// frame that sent no block or two), a line each to stderr, stamped in seconds on the steady clock audio capture's
// events.csv uses.
namespace audio_watch {
inline u64 now_ns() noexcept
{
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((format(printf, 1, 2), cold, noinline))
#endif
inline void note(const char *format, ...) noexcept
{
    char line[400];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof line, format, args);
    va_end(args);
    std::fprintf(stderr, "[audio-watch] %.6f %s\n", static_cast<f64>(now_ns()) * 1e-9, line);
}

// The Xbox's voice methods since the last GP frame start: VOICE_OFF, VOICE_PAUSE (pausing), VOICE_RELEASE.
inline std::atomic<u32> voice_offs{}, voice_pauses{}, voice_releases{};

// At most a line each quarter second for an event that can come every frame; the ones between are counted, and
// the next line says how many.
struct limiter {
    u64 last{};
    u32 held{};
    bool pass() noexcept
    {
        const u64 now = now_ns();
        if (last && now - last < 250'000'000) {
            ++held;
            return false;
        }
        last = now;
        return true;
    }
    u32 take_held() noexcept
    {
        const u32 n = held;
        held = 0;
        return n;
    }
};
}
#endif

struct audio_output_ring {
    f32 *data = nullptr;
    u32 capacity = 0;
    u32 mask = 0; // capacity - 1  (fast modulo)
    u32 channels = 2;

    // Emulator writes write_pos; audio callback reads it (and vice-versa for read_pos).
    // Placed on separate cache lines to eliminate false sharing.
    alignas(64) std::atomic<u32> write_pos{0};
    alignas(64) std::atomic<u32> read_pos{0};

    struct rate_marker { u32 pos; u32 rate; };
    static constexpr u32 RM_CAP = 64;
    // A marker packed pos | rate << 32. Atomic so a third thread (the GUI's audio dump) can read markers the
    // callback has already popped (rate_marker_at); stored only when the rate changes.
    std::atomic<u64> rmark[RM_CAP]{};
    static constexpr rate_marker unpack_marker(u64 bits) noexcept
    {
        return {static_cast<u32>(bits), static_cast<u32>(bits >> 32)};
    }
    alignas(64) std::atomic<u32> rm_write{0};
    alignas(64) std::atomic<u32> rm_read{0};
    u32 rm_last_rate{0};

    // A writer that can render ahead of its clock or behind it (the Xbox's APU in real time) sets producer_leads.
    // Then the callback keeps the level in its band by asking for a block more or less of lead (lead_frames, below
    // none: behind), not by repeating or dropping a frame: every frame played is one the writer rendered.
    static constexpr i32 lead_step = 32;
    alignas(64) std::atomic<bool> producer_leads{false};
    std::atomic<i32> lead_frames{0};

#ifdef EMUSYNE_AUDIO_CAPTURE
    // The audio watch. The callback leaves what it found (too few frames, a latency-cap skip); the writer's next
    // push reports it, so the audio thread never prints.
    std::atomic<u64> watch_starved_ns{0}; // the first callback of a run that found too few frames
    std::atomic<u64> watch_starved_idle_ns{0}; // how long before it the writer had last pushed
    std::atomic<u32> watch_starved_need{0}, watch_starved_had{0}, watch_starved_periods{0};
    std::atomic<u32> watch_trim_frames{0}, watch_trims{0};
    std::atomic<u64> watch_push_ns{0}; // the writer's last push
    u64 watch_drop_began{0}; // writer only: a run of pushes a full ring dropped from
    u32 watch_dropped{0}, watch_drop_pushes{0};
    // Callback: drift corrections (frames repeated, frames dropped, periods run slower, periods run faster, lead
    // asked up a block, lead asked down a block).
    std::atomic<u32> watch_slips[6]{};
    u64 watch_slip_ns{0}; // writer only: the last drift report
    inline void watch_slip(u32 kind) noexcept { watch_slips[kind].fetch_add(1, std::memory_order_relaxed); }
    u64 watch_pace_ns{0}; // writer only: the frames pushed in the last whole second
    u32 watch_pace_pos{0}, watch_pace{0};

    // Callback: a period this ring could not fill.
    inline void watch_starve(u32 need, u32 had) noexcept
    {
        if (!watch_starved_ns.load(std::memory_order_relaxed)) {
            const u64 now = audio_watch::now_ns();
            const u64 pushed = watch_push_ns.load(std::memory_order_relaxed);
            watch_starved_need.store(need, std::memory_order_relaxed);
            watch_starved_had.store(had, std::memory_order_relaxed);
            watch_starved_idle_ns.store(pushed && now > pushed ? now - pushed : 0, std::memory_order_relaxed);
            watch_starved_ns.store(now, std::memory_order_release);
        }
        watch_starved_periods.fetch_add(1, std::memory_order_relaxed);
    }
    // Callback: the latency cap skipped frames.
    inline void watch_trim(u32 frames) noexcept
    {
        watch_trim_frames.fetch_add(frames, std::memory_order_relaxed);
        watch_trims.fetch_add(1, std::memory_order_relaxed);
    }
    // Writer: after each push, with the frames it could not take.
    inline void watch_pushed(u32 dropped) noexcept
    {
        const u64 now = audio_watch::now_ns();
        watch_push_ns.store(now, std::memory_order_relaxed);
        if (now - watch_pace_ns >= 1'000'000'000) {
            const u32 pos = write_pos.load(std::memory_order_relaxed);
            watch_pace = watch_pace_ns && now - watch_pace_ns < 3'000'000'000
                ? static_cast<u32>(static_cast<u64>(pos - watch_pace_pos) * 1'000'000'000 / (now - watch_pace_ns)) : 0;
            watch_pace_ns = now;
            watch_pace_pos = pos;
        }
        if (now - watch_slip_ns >= 10'000'000'000ull) {
            if (watch_slip_ns) {
                u32 n[6];
                for (u32 k = 0; k < 6; ++k) n[k] = watch_slips[k].exchange(0, std::memory_order_relaxed);
                if (n[0] | n[1] | n[2] | n[3] | n[4] | n[5])
                    audio_watch::note("%uch ring: drift in the last %.0f s: %u frames repeated, %u dropped, %u periods slower, %u "
                                      "faster, lead %u blocks up, %u down (now %d frames); %u queued", channels,
                                      static_cast<f64>(now - watch_slip_ns) * 1e-9, n[0], n[1], n[2], n[3], n[4], n[5],
                                      lead_frames.load(std::memory_order_relaxed), queued());
            }
            watch_slip_ns = now;
        }
        if (dropped || watch_dropped || watch_starved_ns.load(std::memory_order_relaxed) ||
            watch_trim_frames.load(std::memory_order_relaxed))
            watch_report(now, dropped);
    }
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((cold, noinline))
#endif
    inline void watch_report(u64 now, u32 dropped) noexcept
    {
        const u32 pos = write_pos.load(std::memory_order_relaxed);
        if (dropped) {
            if (!watch_dropped) {
                watch_drop_began = now;
                audio_watch::note("%uch ring: OVERFLOW: full (%u of %u frames queued), a push lost %u frames; ring pos %u",
                                  channels, queued(), capacity, dropped, pos);
            }
            watch_dropped += dropped;
            ++watch_drop_pushes;
        } else if (watch_dropped) {
            audio_watch::note("%uch ring: overflow over: %u frames lost from %u pushes in %.1f ms; ring pos %u", channels,
                              watch_dropped, watch_drop_pushes, static_cast<f64>(now - watch_drop_began) * 1e-6, pos);
            watch_dropped = watch_drop_pushes = 0;
        }
        if (const u32 frames = watch_trim_frames.exchange(0, std::memory_order_relaxed))
            audio_watch::note("%uch ring: latency cap skipped %u frames in %u skips; ring pos %u", channels, frames,
                              watch_trims.exchange(0, std::memory_order_relaxed), pos);
        const u64 starved = watch_starved_ns.load(std::memory_order_acquire);
        const u32 need = watch_starved_need.load(std::memory_order_relaxed);
        if (starved && queued() >= need) {
            const u32 periods = watch_starved_periods.exchange(0, std::memory_order_relaxed);
            audio_watch::note("%uch ring: LATE: at %.6f the device asked for %u frames and the ring had %u (last push %.2f ms "
                              "before); they were all in the ring %.2f ms after it asked; %u silent period%s; the second "
                              "before, %u frames were pushed; ring pos %u",
                              channels, static_cast<f64>(starved) * 1e-9, need,
                              watch_starved_had.load(std::memory_order_relaxed),
                              static_cast<f64>(watch_starved_idle_ns.load(std::memory_order_relaxed)) * 1e-6,
                              static_cast<f64>(now - starved) * 1e-6, periods, periods == 1 ? "" : "s", watch_pace, pos);
            watch_starved_ns.store(0, std::memory_order_release);
        }
    }
#endif

    // ── Lifecycle ─────────────────────────────────────────────────────────────

    void init(u32 capacity_frames, u32 frame_channels = 2)
    {
        destroy();
        capacity = capacity_frames;
        mask = capacity_frames - 1;
        channels = frame_channels ? frame_channels : 2;
        data = static_cast<f32 *>(malloc(static_cast<size_t>(capacity_frames) * channels * sizeof(f32)));
        memset(data, 0, static_cast<size_t>(capacity_frames) * channels * sizeof(f32));
        write_pos.store(0, std::memory_order_relaxed);
        read_pos.store(0, std::memory_order_relaxed);
        rm_write.store(0, std::memory_order_relaxed);
        rm_read.store(0, std::memory_order_relaxed);
        rm_last_rate = 0;
    }

    void destroy()
    {
        if (data) { free(data); data = nullptr; }
        capacity = 0;
        mask = 0;
    }

    // ── Emulator-thread API ───────────────────────────────────────────────────

    // Push one stereo pair (a stereo ring's).  Drops silently when the ring is full.
    inline void push(f32 l, f32 r) noexcept
    {
        u32 w = write_pos.load(std::memory_order_relaxed);
        if (channels != 2 || w - read_pos.load(std::memory_order_acquire) >= capacity) {
#ifdef EMUSYNE_AUDIO_CAPTURE
            if (channels == 2) watch_pushed(1);
#endif
            return; // full — drop (natural fast-forward protection)
        }
        u32 i = (w & mask) * 2;
        data[i] = l;
        data[i + 1] = r;
        write_pos.store(w + 1, std::memory_order_release);
#ifdef EMUSYNE_AUDIO_CAPTURE
        watch_pushed(0);
#endif
    }

    inline void push_frames(const f32 *frames, u32 count) noexcept
    {
        const u32 w = write_pos.load(std::memory_order_relaxed);
        const u32 queued = w - read_pos.load(std::memory_order_acquire);
        const u32 n = std::min(count, capacity - std::min(queued, capacity));
        if (!n) {
#ifdef EMUSYNE_AUDIO_CAPTURE
            if (count) watch_pushed(count);
#endif
            return;
        }
        for (u32 k = 0; k < n; k++)
            std::memcpy(data + static_cast<size_t>((w + k) & mask) * channels, frames + static_cast<size_t>(k) * channels,
                        channels * sizeof(f32));
        write_pos.store(w + n, std::memory_order_release);
#ifdef EMUSYNE_AUDIO_CAPTURE
        watch_pushed(count - n);
#endif
    }

    inline void push_many(const f32 *interleaved, u32 pairs) noexcept
    {
        if (channels != 2) return;
        const u32 w = write_pos.load(std::memory_order_relaxed);
        const u32 queued = w - read_pos.load(std::memory_order_acquire);
        const u32 count = std::min(pairs, capacity - std::min(queued, capacity));
        if (!count) {
#ifdef EMUSYNE_AUDIO_CAPTURE
            if (pairs) watch_pushed(pairs);
#endif
            return;
        }
        for (u32 n = 0; n < count; n++) {
            const u32 out = ((w + n) & mask) * 2;
            data[out] = interleaved[n * 2];
            data[out + 1] = interleaved[n * 2 + 1];
        }
        write_pos.store(w + count, std::memory_order_release);
#ifdef EMUSYNE_AUDIO_CAPTURE
        watch_pushed(pairs - count);
#endif
    }

    inline void set_input_rate(u32 hz) noexcept
    {
        if (hz == 0 || hz == rm_last_rate) return;
        rm_last_rate = hz;
        u32 w = rm_write.load(std::memory_order_relaxed);
        if (w - rm_read.load(std::memory_order_acquire) >= RM_CAP) return;
        // Release: a reader that loads this slot and then fences can tell (by rm_write) it was overwritten.
        const u64 marker = static_cast<u64>(write_pos.load(std::memory_order_relaxed)) | static_cast<u64>(hz) << 32;
        rmark[w & (RM_CAP - 1)].store(marker, std::memory_order_release);
        rm_write.store(w + 1, std::memory_order_release);
    }

    inline u32 queued() const noexcept
    {
        u32 w = write_pos.load(std::memory_order_relaxed);
        u32 r = read_pos.load(std::memory_order_acquire);
        return w - r; // unsigned subtraction wraps correctly on overflow
    }

    // Discard every buffered sample (game load, hard fast-forward flush).
    inline void drain() noexcept
    {
        read_pos.store(write_pos.load(std::memory_order_relaxed),
                       std::memory_order_relaxed);
    }

    inline void keep_latest(u32 keep) noexcept
    {
        u32 q = queued();
        if (q > keep) {
            u32 w = write_pos.load(std::memory_order_relaxed);
            read_pos.store(w - keep, std::memory_order_relaxed);
        }
    }

    inline void prepend_ramp(const f32 *target, u32 pad) noexcept
    {
        if (pad == 0) return;
        u32 r = read_pos.load(std::memory_order_relaxed);
        f32 inv = 1.0f / static_cast<f32>(pad);
        for (u32 i = 0; i < pad; i++) {
            f32 t = static_cast<f32>(i + 1) * inv; // 1/pad … 1.0 (ramps up to target)
            f32 *frame = data + static_cast<size_t>((r - pad + i) & mask) * channels;
            for (u32 c = 0; c < channels; c++) frame[c] = target[c] * t;
        }
        read_pos.store(r - pad, std::memory_order_release);
    }
    inline void prepend_ramp(f32 target_l, f32 target_r, u32 pad) noexcept
    {
        const f32 target[2]{target_l, target_r};
        if (channels == 2) prepend_ramp(target, pad);
    }
    inline const f32 *frame_before_read(u32 back) const noexcept
    {
        return data + static_cast<size_t>((read_pos.load(std::memory_order_relaxed) - back) & mask) * channels;
    }

    // ── Audio-callback-thread API ─────────────────────────────────────────────

    inline bool peek_rate_marker(rate_marker &out) const noexcept
    {
        u32 r = rm_read.load(std::memory_order_relaxed);
        if (r == rm_write.load(std::memory_order_acquire)) return false;
        out = unpack_marker(rmark[r & (RM_CAP - 1)].load(std::memory_order_relaxed));
        return true;
    }
    inline void pop_rate_marker() noexcept
    {
        rm_read.store(rm_read.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
    inline u32 read_index() const noexcept { return read_pos.load(std::memory_order_relaxed); }

    // ── Observer API (a thread that neither writes nor plays: the GUI's audio dump) ──

    // Marker `index` (below rm_write), without consuming it. False if the writer may have reused its slot: the
    // callback popped it and RM_CAP newer markers followed.
    inline bool rate_marker_at(u32 index, rate_marker &out) const noexcept
    {
        out = unpack_marker(rmark[index & (RM_CAP - 1)].load(std::memory_order_relaxed));
        std::atomic_thread_fence(std::memory_order_acquire);
        return rm_write.load(std::memory_order_relaxed) - index < RM_CAP;
    }

    inline u32 available() const noexcept
    {
        u32 w = write_pos.load(std::memory_order_acquire);
        u32 r = read_pos.load(std::memory_order_relaxed);
        return w - r;
    }

    inline u32 pop(f32 *out, u32 n) noexcept
    {
        u32 r = read_pos.load(std::memory_order_relaxed);
        u32 w = write_pos.load(std::memory_order_acquire);
        u32 avail = w - r;
        u32 count = (n < avail) ? n : avail;
        for (u32 i = 0; i < count; i++) {
            const f32 *frame = data + static_cast<size_t>((r + i) & mask) * channels;
            for (u32 c = 0; c < channels; c++) out[i * channels + c] = frame[c];
        }
        read_pos.store(r + count, std::memory_order_release);
        return count;
    }
};

inline f32 audio_soft_limit_c1(f32 x) noexcept
{
    constexpr f32 THRESHOLD = 0.92f;
    constexpr f32 HEADROOM  = 1.0f - THRESHOLD; // 0.08f
    const f32 ax = std::abs(x);
    if (ax <= THRESHOLD) return x;
    const f32 over = ax - THRESHOLD;
    return std::copysign(THRESHOLD + HEADROOM * (over / (over + HEADROOM)), x);
}

// The Xbox's encoder DSP folds 5.1, L C R Ls Rs LFE, for the analog outputs in Stereo mode:
// L + C/sqrt2 + Ls/sqrt2 and R + C/sqrt2 + Rs/sqrt2, the LFE left out. In the Dolby modes the
// console's analog output is instead a Dolby Surround Lt/Rt, the surrounds phase-shifted.
inline void audio_frame_to_stereo(const f32 *frame, u32 channels, f32 &l, f32 &r)
{
    if (channels == 6) {
        constexpr f32 k = 0.70710678f;
        l = frame[0] + k * (frame[1] + frame[3]);
        r = frame[2] + k * (frame[1] + frame[4]);
    } else {
        l = frame[0];
        r = channels > 1 ? frame[1] : frame[0];
    }
}

// The host's own stereo fold of the 5.1 (ITU-R BS.775 weights, as the console's) for the Audio page's
// stereo routes: 1 / (1 + sqrt(0.5)) = -4.64 dB of summing headroom, then the soft limiter.
inline void audio_frame_to_stereo_limited(const f32 *frame, u32 channels, f32 &l, f32 &r)
{
    if (channels == 6) {
        constexpr f32 k = 0.70710678f, gain = 0.58578644f;
        l = audio_soft_limit_c1((frame[0] + k * (frame[1] + frame[3])) * gain);
        r = audio_soft_limit_c1((frame[2] + k * (frame[1] + frame[4])) * gain);
    } else audio_frame_to_stereo(frame, channels, l, r);
}

// Return the smallest power of two >= n (minimum 1).
inline u32 audio_ring_next_pow2(u32 n)
{
    if (n <= 1) return 1;
    n--;
    n |= n >> 1; n |= n >> 2; n |= n >> 4; n |= n >> 8; n |= n >> 16;
    return n + 1;
}

// One channel of samples between one writer thread and one reader thread: a microphone's, from the host's
// capture callback to the core, or a voice headset's, from the core to the host's output callback. A full
// ring drops what is pushed; an empty one gives what it has.
struct audio_mono_ring {
    f32 *data = nullptr;
    u32 capacity = 0;
    u32 mask = 0;
    alignas(64) std::atomic<u32> write_pos{0};
    alignas(64) std::atomic<u32> read_pos{0};

    audio_mono_ring() = default;
    audio_mono_ring(const audio_mono_ring &) = delete;
    audio_mono_ring &operator=(const audio_mono_ring &) = delete;
    ~audio_mono_ring() { destroy(); }

    void init(u32 capacity_samples)
    {
        destroy();
        capacity = audio_ring_next_pow2(capacity_samples);
        mask = capacity - 1;
        data = static_cast<f32 *>(calloc(capacity, sizeof(f32)));
        write_pos.store(0, std::memory_order_relaxed);
        read_pos.store(0, std::memory_order_relaxed);
    }

    void destroy()
    {
        free(data);
        data = nullptr;
        capacity = mask = 0;
    }

    [[nodiscard]] u32 available() const noexcept
    {
        return write_pos.load(std::memory_order_acquire) - read_pos.load(std::memory_order_relaxed);
    }

    // Writer: as many of `count` samples as fit.
    u32 push(const f32 *samples, u32 count) noexcept
    {
        if (!data) return 0;
        const u32 w = write_pos.load(std::memory_order_relaxed);
        const u32 queued = w - read_pos.load(std::memory_order_acquire);
        const u32 n = std::min(count, capacity - std::min(queued, capacity));
        for (u32 k = 0; k < n; k++) data[(w + k) & mask] = samples[k];
        write_pos.store(w + n, std::memory_order_release);
        return n;
    }

    // Reader: up to `count` samples; the count read.
    u32 pop(f32 *out, u32 count) noexcept
    {
        if (!data) return 0;
        const u32 r = read_pos.load(std::memory_order_relaxed);
        const u32 n = std::min(count, write_pos.load(std::memory_order_acquire) - r);
        for (u32 k = 0; k < n; k++) out[k] = data[(r + k) & mask];
        read_pos.store(r + n, std::memory_order_release);
        return n;
    }

    // Reader: everything queued is dropped.
    void clear() noexcept { read_pos.store(write_pos.load(std::memory_order_acquire), std::memory_order_release); }
};
