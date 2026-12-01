#pragma once

#include <atomic>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include "int.h"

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
    rate_marker rmark[RM_CAP]{};
    alignas(64) std::atomic<u32> rm_write{0};
    alignas(64) std::atomic<u32> rm_read{0};
    u32 rm_last_rate{0};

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
        if (channels != 2 || w - read_pos.load(std::memory_order_acquire) >= capacity)
            return; // full — drop (natural fast-forward protection)
        u32 i = (w & mask) * 2;
        data[i] = l;
        data[i + 1] = r;
        write_pos.store(w + 1, std::memory_order_release);
    }

    inline void push_frames(const f32 *frames, u32 count) noexcept
    {
        const u32 w = write_pos.load(std::memory_order_relaxed);
        const u32 queued = w - read_pos.load(std::memory_order_acquire);
        const u32 n = std::min(count, capacity - std::min(queued, capacity));
        if (!n) return;
        for (u32 k = 0; k < n; k++)
            std::memcpy(data + static_cast<size_t>((w + k) & mask) * channels, frames + static_cast<size_t>(k) * channels,
                        channels * sizeof(f32));
        write_pos.store(w + n, std::memory_order_release);
    }

    inline void push_many(const f32 *interleaved, u32 pairs) noexcept
    {
        if (channels != 2) return;
        const u32 w = write_pos.load(std::memory_order_relaxed);
        const u32 queued = w - read_pos.load(std::memory_order_acquire);
        const u32 count = std::min(pairs, capacity - std::min(queued, capacity));
        if (!count) return;
        for (u32 n = 0; n < count; n++) {
            const u32 out = ((w + n) & mask) * 2;
            data[out] = interleaved[n * 2];
            data[out + 1] = interleaved[n * 2 + 1];
        }
        write_pos.store(w + count, std::memory_order_release);
    }

    inline void set_input_rate(u32 hz) noexcept
    {
        if (hz == 0 || hz == rm_last_rate) return;
        rm_last_rate = hz;
        u32 w = rm_write.load(std::memory_order_relaxed);
        if (w - rm_read.load(std::memory_order_acquire) >= RM_CAP) return;
        rmark[w & (RM_CAP - 1)] = {write_pos.load(std::memory_order_relaxed), hz};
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
        out = rmark[r & (RM_CAP - 1)];
        return true;
    }
    inline void pop_rate_marker() noexcept
    {
        rm_read.store(rm_read.load(std::memory_order_relaxed) + 1, std::memory_order_release);
    }
    inline u32 read_index() const noexcept { return read_pos.load(std::memory_order_relaxed); }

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
