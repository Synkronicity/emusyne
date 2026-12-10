#pragma once

#include <vector>
#include "helpers/int.h"
#include "helpers/audio_ring.h"
#include "audio_dump.h"

struct wkrr;
struct audiowrap_streams; // pimpl — keeps clownresampler out of this header
struct ClownResampler_Precomputed;

enum class audio_downmix_mode : u8 { itu_bs775 = 0, binaural = 1, macos_spatial = 2 };
enum class audio_sink_preference : u8 { auto_detect = 0, miniaudio_out = 1, win_spatial_bed = 2 };

// clownresampler's shared table (the program's one copy, audiowrap.cpp's), computed on the first call: make it on
// the UI thread, before an audio callback uses it.
const ClownResampler_Precomputed &clown_resampler_table();

// ─────────────────────────────────────────────────────────────────────────────
// audiowrap  —  multi-stream audio output
//
// Usage when loading a core:
//   1. audio.fps = display_fps;
//   2. audio.output_rate = <rate from settings>;
//   3. For each HID_AUDIO_CHANNEL PIO:
//        chan.ring = audio.add_stream(chan.sample_rate, chan.num,
//                                    chan.mix_volume, chan.low_pass_filter);
//   4. audio.init_backend()
//
// Each stream is independently resampled from its native sample rate to
// output_rate Hz, multiplied by mix_volume, and summed into the output.
//
// Streams start locked: the audio callback outputs silence until
// prime_and_unlock() is called after the first emulated frame.
//
// On core unload:
//   audio.shutdown()  →  stops backend + releases all streams
// ─────────────────────────────────────────────────────────────────────────────

struct audiowrap {
    audiowrap();
    ~audiowrap();

    // ── Stream management ──────────────────────────────────────────────────
    // Set fps and output_rate before calling add_stream().
    float fps{};
    u32   output_rate{48000}; // target output sample rate; set from settings
    audio_sink_preference sink_preference{audio_sink_preference::auto_detect};
    bool  force_stereo_output{false};

    audio_output_ring* add_stream(u32 sample_rate, u32 num_channels,
                                  f32 mix_volume, u32 low_pass_filter = 0, bool spatial = false,
                                  audio_downmix_mode downmix = audio_downmix_mode::itu_bs775);

    // Drop all streams (call before reloading a core). Stops a dump of them first.
    void clear_streams();

    // The streams added, in order: their rings and the rates they were added at.
    u32 stream_count() const;
    audio_output_ring *stream_ring(u32 index) const;
    u32 stream_sample_rate(u32 index) const;
    // What the device plays: its rate and channels a frame, and whether those are in WAV order. False with no
    // device open.
    bool realtime_format(u32 &rate, u32 &channels, bool &wav_order) const;

    // The Dump audio view's recorder of these streams (its own thread; see audio_dump.h).
    audio_dump dump;

    void set_downmix_mode(audio_downmix_mode mode);

    void set_speed(f32 speed);
    void set_latency_cap_ms(u32 ms);
    void set_muted(bool muted);
    // Every stream of every backend from now on plays unheard (a UI test script's run); capture still records.
    static void mute_all();
    u64 latency_trims() const;
    void set_frame_rate(f32 frame_rate);

    void discard_emulated_buffers();       // flush every ring
    void discard_all_but_latest_buffers(); // keep ~1 frame in each ring

    // ── Playback control ───────────────────────────────────────────────────
    // Lock all streams immediately: silence output, drain rings.
    // Call on pause or when about to discard audio (media swap, core load).
    void lock_all();

    // Begin a fade-out over `fade_steps` callback periods (~16 ms each at
    // 60 fps / 48 kHz).  When the fade completes each stream locks and drains.
    // fade_steps == 0 is equivalent to lock_all() (instant silence).
    void begin_fadeout(u32 fade_steps = 5);

    // Prepend a 0→first-sample ramp of pad_frac * (sample_rate / fps) samples
    // to every stream's ring, then unlock all streams to start output.
    // pad_frac == 0 skips the ramp and just unlocks.
    // Call after the first emulated frame has been pushed to the rings.
    void prime_and_unlock(float pad_frac);

    // ── Backend ────────────────────────────────────────────────────────────
    // Initialise and start miniaudio.  add_stream() must have been called first.
    int  init_backend();
    void shutdown_backend();
    int  reopen_backend();
    void update_live_routing(bool spatial, audio_downmix_mode downmix);
    bool backend_running() const { return started; }
    bool spatial_sink_active() const noexcept;
    bool backend_invalidated() const noexcept;

    // ── Lifecycle ──────────────────────────────────────────────────────────
    void shutdown(); // stop backend + free all streams

    // ── Device probing ─────────────────────────────────────────────────────
    // Query the default playback device's native sample rates.
    // Returns a list sorted with 48000 first (if present), then ascending.
    // Can be called before any stream is added.
    static std::vector<u32> probe_available_rates();
    static u32 probe_output_channels();

    // ── State queries ──────────────────────────────────────────────────────
    bool ok{}; // true once at least one stream has been added

    // Reference values from the first stream (for timing-loop queries).
    u32 first_stream_sample_rate() const;
    u32 first_stream_queued()      const;

private:
    audiowrap_streams *impl{};
    wkrr              *w{};
    bool               started{};
};
