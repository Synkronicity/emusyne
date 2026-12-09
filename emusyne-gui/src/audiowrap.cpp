#include <atomic>
#include <vector>
#include "helpers/console_diagnostics.h"
#include <algorithm>
#include <memory>
#include <cstring>
#include <cmath>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <chrono>
#include <string>
#include <thread>

#define MINIAUDIO_IMPLEMENTATION
#include "../vendor/miniaudio/miniaudio.h"

// The one implementation in the program: voice_audio.cpp's resamplers call it too.
#define CLOWNRESAMPLER_IMPLEMENTATION
#include "../vendor/clownresampler/clownresampler.h"

#include "helpers/int.h"
#include "audiowrap.h"
#include "hle_binaural.h"
#include "spatial_audio_mac.h"
#include "spatial_sound_win.h"
#include "head_tracking.h"
#include "helpers/test_env.h"

// ── Shared resampler precomputed tables ───────────────────────────────────────

static ClownResampler_Precomputed precomputed;
static bool clown_init_done = false;

static void clown_ensure_init()
{
    if (!clown_init_done) {
        ClownResampler_Precompute(&precomputed);
        clown_init_done = true;
    }
}

const ClownResampler_Precomputed &clown_resampler_table()
{
    clown_ensure_init();
    return precomputed;
}

// ── Audio capture (EMUSYNE_AUDIO_CAPTURE=<dir>) ───────────────────────────────
// Diagnostic recording of what the app plays: source.wav is the first stream's samples as the
// callback consumes them (the emulator's own output, before resampling; a 5.1 stream's without its
// DC), device.wav is exactly
// what the device is handed (in its channels and their order), and events.csv stamps every callback, underrun and latency-cap skip
// on the steady clock. The audio thread only copies into preallocated SPSC rings; a writer thread
// drains them to disk, so the capture costs the callback a memcpy.

namespace {
struct capture_ring {
    std::vector<u8> data;
    std::atomic<u64> head{0}, tail{0};
    std::atomic<u64> dropped{0};
    explicit capture_ring(size_t bytes) : data(bytes) {}
    void push(const void *src, size_t n) {
        const u64 h = head.load(std::memory_order_relaxed);
        if (h + n - tail.load(std::memory_order_acquire) > data.size()) { dropped += n; return; }
        const size_t at = h % data.size(), first = std::min(n, data.size() - at);
        memcpy(data.data() + at, src, first);
        memcpy(data.data(), static_cast<const u8 *>(src) + first, n - first);
        head.store(h + n, std::memory_order_release);
    }
    void drain_to(FILE *f) {
        const u64 t = tail.load(std::memory_order_relaxed), h = head.load(std::memory_order_acquire);
        if (h == t) return;
        const size_t at = t % data.size(), n = static_cast<size_t>(h - t);
        const size_t first = std::min(n, data.size() - at);
        fwrite(data.data() + at, 1, first, f);
        fwrite(data.data(), 1, n - first, f);
        tail.store(h, std::memory_order_release);
    }
};

struct capture_event { u64 ns; char kind; u32 frames; u64 position; };

struct audio_capture {
    capture_ring device{32u << 20}, source{32u << 20}, events{sizeof(capture_event) << 17};
    FILE *device_file{}, *source_file{}, *events_file{};
    u64 device_bytes{}, source_bytes{};
    u32 device_rate{}, source_rate{};
    u16 device_channels{2}, source_channels{2};
    std::atomic<bool> running{false};
    std::thread writer;
    u64 device_frames{}; // audio thread only
#ifdef EMUSYNE_AUDIO_CAPTURE
    u64 source_frames{}; // audio thread only: source.wav's frames so far
#endif

    static u64 now_ns() {
        return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
            std::chrono::steady_clock::now().time_since_epoch()) .count());
    }
    static void wav_header(FILE *f, u32 rate, u16 format, u16 bits, u16 channels, u32 data_bytes) {
        const u16 block = channels * bits / 8;
        const u32 byte_rate = rate * block, riff = 36 + data_bytes, fmt_size = 16;
        fseek(f, 0, SEEK_SET);
        fwrite("RIFF", 1, 4, f); fwrite(&riff, 4, 1, f); fwrite("WAVEfmt ", 1, 8, f);
        fwrite(&fmt_size, 4, 1, f); fwrite(&format, 2, 1, f); fwrite(&channels, 2, 1, f);
        fwrite(&rate, 4, 1, f); fwrite(&byte_rate, 4, 1, f); fwrite(&block, 2, 1, f);
        fwrite(&bits, 2, 1, f); fwrite("data", 1, 4, f); fwrite(&data_bytes, 4, 1, f);
    }
    void flush() {
        long before = ftell(device_file);
        device.drain_to(device_file);
        device_bytes += static_cast<u64>(ftell(device_file) - before);
        before = ftell(source_file);
        source.drain_to(source_file);
        source_bytes += static_cast<u64>(ftell(source_file) - before);
        const u64 t = events.tail.load(std::memory_order_relaxed);
        const u64 h = events.head.load(std::memory_order_acquire);
        for (u64 at = t; at < h; at += sizeof(capture_event)) {
            capture_event e;
            memcpy(&e, events.data.data() + at % events.data.size(), sizeof e);
            fprintf(events_file, "%llu,%c,%u,%llu\n", static_cast<unsigned long long>(e.ns), e.kind,
                    e.frames, static_cast<unsigned long long>(e.position));
        }
        events.tail.store(h, std::memory_order_release);
    }
    // dev_ch: the device's channels (its own order); src_ch: the first stream's as it reaches the mix.
    bool start(const char *dir, u32 dev_rate, u32 src_rate, u32 dev_ch, u32 src_ch) {
        if (running) return true;
        const std::string d(dir);
        device_file = fopen((d + "/device.wav").c_str(), "wb");
        source_file = fopen((d + "/source.wav").c_str(), "wb");
        events_file = fopen((d + "/events.csv").c_str(), "w");
        if (!device_file || !source_file || !events_file) {
            std::fprintf(stderr, "[audio-capture] cannot create files in %s\n", dir);
            return false;
        }
        device_rate = dev_rate; source_rate = src_rate;
        device_channels = static_cast<u16>(dev_ch); source_channels = static_cast<u16>(src_ch);
        wav_header(device_file, device_rate, 1, 16, device_channels, 0);
        wav_header(source_file, source_rate, 3, 32, source_channels, 0);
        fprintf(events_file, "# steady_ns,kind,frames,position  C=callback (position=device frame), "
                             "U=underrun, T=latency-cap skip (frames dropped), device %u Hz, source %u Hz\n",
                device_rate, source_rate);
#ifdef EMUSYNE_AUDIO_CAPTURE
        fprintf(events_file, "# S=source position after each callback (frames=the ring's read position, position="
                             "source.wav frame): an audio-watch ring pos P is source.wav frame position + (P - frames)\n");
#endif
        running = true;
        writer = std::thread([this] {
            while (running.load(std::memory_order_acquire)) {
                flush();
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            flush();
        });
        std::fprintf(stderr, "[audio-capture] recording to %s (device %u Hz, source %u Hz)\n",
                     dir, device_rate, source_rate);
        return true;
    }
    void stop() {
        if (!running.exchange(false)) return;
        writer.join();
        wav_header(device_file, device_rate, 1, 16, device_channels, static_cast<u32>(device_bytes));
        wav_header(source_file, source_rate, 3, 32, source_channels, static_cast<u32>(source_bytes));
        fclose(device_file); fclose(source_file); fclose(events_file);
        std::fprintf(stderr, "[audio-capture] closed: device %.1f s, source %.1f s, dropped %llu bytes\n",
                     device_bytes / (2.0 * device_channels) / device_rate,
                     source_bytes / (4.0 * source_channels) / source_rate,
                     static_cast<unsigned long long>(device.dropped + source.dropped + events.dropped));
    }
    ~audio_capture() { stop(); } // a process that exits without shutting audio down
    void event(char kind, u32 frames, u64 position) {
        const capture_event e{now_ns(), kind, frames, position};
        events.push(&e, sizeof e);
    }
};

audio_capture *g_audio_capture{}; // set while a capture runs; read on the audio thread
}

// ── Per-stream state ──────────────────────────────────────────────────────────
// ClownResampler_HighLevel_State is not move-constructible, so streams are
// heap-allocated and held through unique_ptr so the vector never needs to
// move them on reallocation.

struct audio_stream {
    audio_output_ring ring{};
    u32 sample_rate{};
    f32 mix_volume{1.0f};
    bool resample{};
    ClownResampler_HighLevel_State resampler{};
    u32 lpf{}; // saved low-pass cutoff, for live ratio re-tune (Adjust)
    std::atomic<f32> speed{1.0f}; // pace ratio (host/guest) for refresh-snap; composes with base rate
    u32 applied_in_rate{0}; // audio-thread: last input rate handed to Adjust (base*speed)
    u32 cur_base_rate{0}; // audio-thread: current native input rate (0 => use sample_rate)

    // ── Lock / fade state ─────────────────────────────────────────────────
    // locked: audio callback outputs silence and does not consume the ring.
    // Streams start locked; prime_and_unlock() clears the lock after priming.
    std::atomic<bool> locked{true};
    // Audio thread only: the stream waits to refill. A period plays only whole, so a ring that holds just one
    // period at the callback goes silent at the first late push; after a silent period, and at the start, the
    // stream waits for a period and a half before it plays again. The device's clock and the wall clock the
    // emulation keeps also drift apart (tens of ppm), which drains the ring slowly.
    bool refilling{true};
    // Audio thread only: the device's clock and the emulation's run a few tens of ppm apart, which slowly drains
    // or fills the ring. Where its level leaves the band between a period and a half and four periods, a stream
    // played as it is repeats or drops one frame a period, and a resampled one runs its input 1/1000 slower or
    // faster until the level is back between two and three periods. A writer that renders ahead is asked for a
    // block more or less of lead instead (ask_lead); lead_wait is the periods before it may be asked again.
    i32 drift{};
    u32 lead_wait{};

    // Fade-out: emulator thread sets fade_out_steps > 0 to start a fade.
    // Audio callback decrements by 1 each period; at 0 it locks and drains.
    // fade_out_total is set before fade_out_steps to avoid a data race.
    std::atomic<i32> fade_out_steps{0};
    i32 fade_out_total{1}; // read-only in callback

    // Effective volume for the current callback period (audio thread only).
    f32 callback_volume{1.0f};
    bool capture_source{}; // audio capture records this stream's consumed samples

    // A 5.1 stream (ring.channels 6): its frames reach the stereo pipeline below rendered around the
    // listener (spatial) or folded (audio_frame_to_stereo). Scratch for one chunk, audio thread only.
    std::unique_ptr<spatial_renderer> spatial;
    hle_binaural_downmixer binaural{};
    std::atomic<audio_downmix_mode> downmix_mode{audio_downmix_mode::itu_bs775};
    audio_downmix_mode applied_downmix{audio_downmix_mode::itu_bs775}; // pop_stereo's last, audio thread only
    std::vector<f32> wide, planes, rendered;
    f32 dc_in[6]{}, dc_out[6]{}; // block_dc: each channel's last input and output, audio thread only
    bool holds_head{}; // its renderer follows the listener's head: the tracker runs while it lives

    // The samples a frame the stream hands the mix: 2 (a stereo ring's, or a 5.1 ring's rendered or
    // folded), or 6 (a 5.1 ring's as they are, on a device with more than two channels), and where each
    // goes in the device's frame (route_frame). Set by init_backend for the device it opens.
    u32 mix_channels{2};
    struct tap { u8 src, dst; f32 weight; };
    tap route[12]{{0, 0, 1.0f}, {1, 1, 1.0f}};
    u32 taps{2};

    audio_stream() = default;
    audio_stream(const audio_stream &) = delete;
    audio_stream &operator=(const audio_stream &) = delete;
    ~audio_stream() { if (holds_head) head_tracking::release(); }
};

struct audiowrap_streams {
    std::vector<std::unique_ptr<audio_stream>> v;
    std::unique_ptr<windows_spatial_sink> win_spatial;
    // The spatial sink failed on its own (not a device change, or its open hung): the miniaudio sink from then on.
    bool win_spatial_disabled{};
    u32 device_channels{2}; // the open device's samples a frame; set before it starts
    u32 device_rate{}; // the open device's rate; set before it starts
    audio_sink_preference open_sink_preference{audio_sink_preference::auto_detect};
    bool open_force_stereo_output{false};
    std::atomic<u32> latency_cap_ms{0};
    std::atomic<bool> muted{false};
    // Callback periods a playing stream could not fill (silence), and latency-cap skips.
    std::atomic<u64> underruns{0}, latency_trims{0};
};

// ── Miniaudio device wrapper ──────────────────────────────────────────────────

struct wkrr {
    ma_device_config config{};
    ma_device device{};
};

// ── Resampling callbacks ──────────────────────────────────────────────────────

struct StreamResamplerData {
    f32 *accum; // the next device frame of the float accumulator
    u32 frames_remaining;
    audio_stream *stream;
    u32 seg_in_remaining; // input frames left before the next rate marker (UINT32_MAX = no marker)
    u32 stride; // the device's samples a frame
};

// One of the stream's mix frames (mix_channels samples) into a device frame, through its route.
static inline void route_frame(const audio_stream &s, const f32 *in, f32 *acc, f32 vol)
{
    for (u32 t = 0; t < s.taps; t++) acc[s.route[t].dst] += in[s.route[t].src] * s.route[t].weight * vol;
}

// A 5.1 ring's DC is blocked (a one-pole highpass at 3 Hz) on every path that plays it: the console's
// outputs are AC-coupled, its analog ones and a receiver's after the optical link. A game's GP mix can
// hold a constant offset: Conker's two-input mixer, with its accumulate flag clear, never loads its
// first input and scales the status register in its place, so its LFE sits at -0.1875.
static void block_dc(audio_stream &s, f32 *frames, u32 count)
{
    if (s.ring.channels != 6) return;
    const f32 r = 1.0f - 6.2831853f * 3.0f / static_cast<f32>(s.sample_rate ? s.sample_rate : 48000);
    for (u32 c = 0; c < 6; c++) {
        f32 in = s.dc_in[c], out = s.dc_out[c];
        for (u32 k = 0; k < count; k++) {
            const f32 x = frames[k * 6 + c];
            out = x - in + r * out;
            if (out > -1e-20f && out < 1e-20f) out = 0.0f; // no denormals while it settles
            in = x;
            frames[k * 6 + c] = out;
        }
        s.dc_in[c] = in;
        s.dc_out[c] = out;
    }
}

// Up to `want` frames (want <= 128) of the stream's mix frames: a 5.1 ring's as they are where the
// device takes them, otherwise stereo pairs (pop_stereo, below).
static u32 pop_stereo(audio_stream &s, f32 *out, u32 want);
static u32 pop_mix(audio_stream &s, f32 *out, u32 want)
{
    if (s.mix_channels == s.ring.channels) {
        const u32 got = s.ring.pop(out, want);
        block_dc(s, out, got);
        return got;
    }
    return pop_stereo(s, out, want);
}

// Up to `want` frames from the stream's ring as stereo pairs into out (want <= 128): a stereo ring's
// as they are, a 5.1 ring's rendered by its spatial renderer or folded.
static u32 pop_stereo(audio_stream &s, f32 *out, u32 want)
{
    if (s.ring.channels == 2) return s.ring.pop(out, want);
    const u32 channels = s.ring.channels;
    const u32 got = s.ring.pop(s.wide.data(), want);
    block_dc(s, s.wide.data(), got);
    // Audio capture records the ring's frames as the emulator made them, before the fold or the renderer.
    if (s.capture_source && g_audio_capture) g_audio_capture->source.push(s.wide.data(), got * channels * sizeof(f32));
    if (s.spatial && s.spatial->ready() && channels == 6 && got) {
        // The renderer takes channel blocks; a little makeup gain matches the fold's loudness.
        constexpr f32 makeup = 1.12f;
        const f32 *blocks[6];
        for (u32 c = 0; c < 6; c++) {
            f32 *plane = s.planes.data() + c * 128;
            for (u32 k = 0; k < got; k++) plane[k] = s.wide[k * 6 + c];
            blocks[c] = plane;
        }
        f32 *left = s.rendered.data(), *right = s.rendered.data() + 128;
        if (s.spatial->render(blocks, left, right, got)) {
            for (u32 k = 0; k < got; k++) { out[k * 2] = left[k] * makeup; out[k * 2 + 1] = right[k] * makeup; }
            return got;
        }
    }
    const audio_downmix_mode downmix = s.downmix_mode.load(std::memory_order_relaxed);
    if (downmix != s.applied_downmix) {
        // A live switch (set_downmix_mode): the binaural render starts again, without the old one's delays.
        s.applied_downmix = downmix;
        s.binaural.reset();
    }
    if (channels == 6 && got && downmix == audio_downmix_mode::binaural) {
        s.binaural.process(s.wide.data(), out, got);
        return got;
    }
    for (u32 k = 0; k < got; k++) audio_frame_to_stereo_limited(s.wide.data() + k * channels, channels, out[k * 2], out[k * 2 + 1]);
    return got;
}

// Pull source samples: drain float ring -> i16 frames for clownresampler. Stops at a rate-marker boundary
// (seg_in_remaining hits 0) so the driver can Adjust the rate before resampling the next segment.
static size_t stream_rsin_cb(void *ud, cc_s16l *buf, size_t frames)
{
    auto *d = static_cast<StreamResamplerData *>(ud);
    constexpr u32 CHUNK = 128;
    const u32 ch = d->stream->mix_channels;
    f32 tmp[CHUNK * 6];
    u32 done = 0;
    while (done < static_cast<u32>(frames)) {
        if (d->seg_in_remaining == 0) break; // marker boundary -> end this segment
        u32 want = static_cast<u32>(frames) - done;
        if (want > CHUNK) want = CHUNK;
        if (want > d->seg_in_remaining) want = d->seg_in_remaining;
        u32 got = pop_mix(*d->stream, tmp, want);
        if (d->stream->capture_source && g_audio_capture) {
            if (d->stream->ring.channels == ch) g_audio_capture->source.push(tmp, got * ch * sizeof(f32));
#ifdef EMUSYNE_AUDIO_CAPTURE
            g_audio_capture->source_frames += got;
#endif
        }
        for (u32 i = 0; i < got * ch; i++)
            buf[done * ch + i] = static_cast<cc_s16l>(std::clamp(tmp[i], -1.0f, 1.0f) * 32767.0f);
        done += got;
        d->seg_in_remaining -= got;
        if (got < want) break; // ring empty
    }
    return done;
}

// Receive one resampled output frame — accumulate into the float buffer.
static cc_bool stream_rsout_cb(void *ud, const cc_s32f *frame, cc_u8f total_samples)
{
    auto *d = static_cast<StreamResamplerData *>(ud);
    f32 vol = d->stream->callback_volume; // set per-period by data_callback
    f32 in[6];
    for (cc_u8f i = 0; i < total_samples && i < 6; i++) in[i] = frame[i] / 32767.0f;
    route_frame(*d->stream, in, d->accum, vol);
    d->accum += d->stride;
    return --d->frames_remaining != 0;
}

// ── Direct drain (no resampling, stream already at output rate) ───────────────

// A writer that renders ahead or behind its clock (helpers/audio_ring.h) is asked for a block more lead when the level
// is low (side 1) and a block less when it is high (-1), at most once in four periods, so each ask has played out
// before the next. True while that keeps the level: then no frame is repeated or dropped. Past 100 ms either way the
// stream slips frames as any other.
static bool ask_lead(audio_stream &s, i32 side)
{
    audio_output_ring &ring = s.ring;
    if (!ring.producer_leads.load(std::memory_order_relaxed)) return false;
    if (s.lead_wait) {
        s.lead_wait--;
        return true;
    }
    const i32 lead = ring.lead_frames.load(std::memory_order_relaxed) + side * audio_output_ring::lead_step;
    if (lead > static_cast<i32>(s.sample_rate / 10) || lead < -static_cast<i32>(s.sample_rate / 10)) return false;
    ring.lead_frames.store(lead, std::memory_order_relaxed);
    s.lead_wait = 3;
#ifdef EMUSYNE_AUDIO_CAPTURE
    ring.watch_slip(side > 0 ? 4 : 5);
#endif
    return true;
}

// slip 1 plays the period's last frame twice (one frame less from the ring), -1 drops one frame first (one more).
static void drain_stream_to_accum(audio_stream &s, f32 *accum, u32 frames, u32 stride, i32 slip = 0)
{
    constexpr u32 CHUNK = 128;
    const u32 ch = s.mix_channels;
    f32 tmp[CHUNK * 6];
    if (slip < 0) pop_mix(s, tmp, 1);
    if (slip > 0) frames--;
    u32 done = 0;
    while (done < frames) {
        u32 want = frames - done;
        if (want > CHUNK) want = CHUNK;
        u32 got = pop_mix(s, tmp, want);
        if (s.capture_source && g_audio_capture) {
            if (s.ring.channels == ch) g_audio_capture->source.push(tmp, got * ch * sizeof(f32));
#ifdef EMUSYNE_AUDIO_CAPTURE
            g_audio_capture->source_frames += got;
#endif
        }
        for (u32 i = 0; i < got; i++)
            route_frame(s, tmp + i * ch, accum + (done + i) * stride, s.callback_volume);
        done += got;
        if (got < want) {
            slip = 0;
            break;
        }
        if (slip > 0 && done == frames) route_frame(s, tmp + (got - 1) * ch, accum + done * stride, s.callback_volume);
    }
}

static std::atomic<bool> g_mute_all{false}; // audiowrap::mute_all

// ── Miniaudio data callback (audio thread) ────────────────────────────────────
// pUserData = audiowrap_streams*, so no private-member access is needed here.

static f32 g_accum[4096 * 8]; // float accumulator in the device's frames (up to 8 channels), audio-thread-only

static void mix_active_streams_f32(audiowrap_streams *streams, f32 *accum, u32 frame_count, u32 device_rate)
{
    if (!streams || !accum || frame_count == 0) return;
    const u32 stride = streams->device_channels;

    memset(accum, 0, static_cast<size_t>(frame_count) * stride * sizeof(f32));

    for (auto &sp : streams->v) {
        audio_stream &s = *sp;

        // ── Locked: output silence, do not consume ring ───────────────────
        if (s.locked.load(std::memory_order_acquire)) {
            s.refilling = true;
            continue;
        }

        // ── Fade-out: compute per-period volume multiplier ─────────────────
        f32 vol_mult = 1.0f;
        i32 fade = s.fade_out_steps.load(std::memory_order_relaxed);
        if (fade > 0) {
            vol_mult = static_cast<f32>(fade) / static_cast<f32>(s.fade_out_total);
            i32 new_fade = fade - 1;
            s.fade_out_steps.store(new_fade, std::memory_order_relaxed);
            if (new_fade == 0) {
                // Fade complete — lock and drain; skip this period's output
                s.locked.store(true, std::memory_order_release);
                s.ring.drain();
                continue;
            }
        }
        s.callback_volume = streams->muted.load(std::memory_order_relaxed) || g_mute_all.load(std::memory_order_relaxed)
            ? 0.0f : s.mix_volume * vol_mult;

        // ── Real-time latency cap ─────────────────────────────────────────
        if (const u32 cap_ms = streams->latency_cap_ms.load(std::memory_order_relaxed)) {
            const u32 cap = s.sample_rate * cap_ms / 1000;
            if (const u32 queued = s.ring.available(); queued > cap) {
                s.ring.keep_latest(cap / 2);
                streams->latency_trims.fetch_add(1, std::memory_order_relaxed);
#ifdef EMUSYNE_AUDIO_CAPTURE
                s.ring.watch_trim(queued - cap / 2);
#endif
                if (s.capture_source && g_audio_capture)
                    g_audio_capture->event('T', queued - cap / 2, 0);
            }
        }

        // ── Normal output: resample or passthrough ────────────────────────
        if (s.resample) {
            // Effective input rate = current native base rate * pace ratio. The pace ratio (refresh-snap)
            // handles the monitor being slightly off-native (e.g. 59.94->60): the core produces samples at
            // that ratio, so we re-tune the resampler input to match (output stays device rate; pitch shifts
            // ~0.1%). The base rate is fixed (= sample_rate) for most streams; a variable-rate source (32X
            // PWM) shifts it via ring rate-markers, applied at their exact buffered sample below. Both fold
            // into one Adjust, recomputed only on a real change.
            f32 sp = s.speed.load(std::memory_order_relaxed);
            if (s.cur_base_rate == 0) s.cur_base_rate = s.sample_rate;
            {
                const u32 level = s.ring.available();
                const u32 period = static_cast<u32>(static_cast<f32>(frame_count) * static_cast<f32>(s.cur_base_rate) * sp /
                                                    static_cast<f32>(device_rate)) + 1;
                if (level < period + period / 2) s.drift = ask_lead(s, 1) ? 0 : -1;
                else if (level > period * 4) s.drift = ask_lead(s, -1) ? 0 : 1;
                else if (level >= period * 2 && level <= period * 3) s.drift = 0;
#ifdef EMUSYNE_AUDIO_CAPTURE
                if (s.drift) s.ring.watch_slip(s.drift > 0 ? 2 : 3);
#endif
            }
            auto apply_rate = [&](u32 base) {
                u32 want = static_cast<u32>(static_cast<f32>(base) * sp * (1.0f + 0.001f * static_cast<f32>(s.drift)) + 0.5f);
                if (want < 1) want = 1;
                if (want != s.applied_in_rate &&
                    ClownResampler_HighLevel_Adjust(&s.resampler, want, device_rate, s.lpf))
                    s.applied_in_rate = want;
            };
            apply_rate(s.cur_base_rate);

            u32 needed = static_cast<u32>(static_cast<u64>(frame_count) * s.applied_in_rate / device_rate) + 1;
            if (const u32 wanted = s.refilling ? needed + needed / 2 : needed; s.ring.available() < wanted) {
                s.refilling = true;
                streams->underruns.fetch_add(1, std::memory_order_relaxed);
#ifdef EMUSYNE_AUDIO_CAPTURE
                s.ring.watch_starve(wanted, s.ring.available());
#endif
                if (s.capture_source && g_audio_capture) g_audio_capture->event('U', frame_count, 0);
                continue;
            }
            s.refilling = false;

            // Resample the period, splitting at rate markers so a mid-buffer native-rate change lands at its
            // exact sample. No markers (every fixed-rate stream) -> one Resample call.
            StreamResamplerData d{accum, frame_count, &s, 0xFFFFFFFFu, stride};
            for (;;) {
                audio_output_ring::rate_marker mk{};
                bool have = s.ring.peek_rate_marker(mk);
                if (have && static_cast<i32>(mk.pos - s.ring.read_index()) <= 0) {
                    s.cur_base_rate = mk.rate; // reached -> apply its rate, then continue
                    s.ring.pop_rate_marker();
                    apply_rate(s.cur_base_rate);
                    continue;
                }
                d.seg_in_remaining = have ? static_cast<u32>(mk.pos - s.ring.read_index()) : 0xFFFFFFFFu;
                ClownResampler_HighLevel_Resample(&s.resampler, &precomputed,
                                                  stream_rsin_cb, stream_rsout_cb, &d);
                if (d.frames_remaining == 0) break; // produced the whole period
#ifdef EMUSYNE_AUDIO_CAPTURE
                // The ring ran dry part way through the period.
                if (!have || static_cast<i32>(mk.pos - s.ring.read_index()) > 0) s.ring.watch_starve(needed, 0);
#endif
                if (!have) break; // ring dry, no marker pending -> underrun
                if (static_cast<i32>(mk.pos - s.ring.read_index()) > 0) break; // ran dry before the marker -> underrun
                // else: cursor reached the marker exactly -> loop applies it and resumes
            }
        } else {
            if (const u32 wanted = s.refilling ? frame_count + frame_count / 2 : frame_count; s.ring.available() < wanted) {
                s.refilling = true;
                streams->underruns.fetch_add(1, std::memory_order_relaxed);
#ifdef EMUSYNE_AUDIO_CAPTURE
                s.ring.watch_starve(wanted, s.ring.available());
#endif
                if (s.capture_source && g_audio_capture) g_audio_capture->event('U', frame_count, 0);
                continue;
            }
            s.refilling = false;
            const u32 level = s.ring.available();
            i32 slip = level < frame_count + frame_count / 2 ? 1 : level > frame_count * 4 ? -1 : 0;
            if (slip && ask_lead(s, slip)) slip = 0;
#ifdef EMUSYNE_AUDIO_CAPTURE
            if (slip) s.ring.watch_slip(slip > 0 ? 0 : 1);
#endif
            drain_stream_to_accum(s, accum, frame_count, stride, slip);
        }
    }
}

#if defined(_WIN32)
static void win_spatial_mix_cb(void *ud, f32 *out_ac3_6ch, u32 frame_count, u32 sample_rate)
{
    auto *streams = static_cast<audiowrap_streams *>(ud);
    mix_active_streams_f32(streams, out_ac3_6ch, frame_count, sample_rate);
    const u32 total_samples = frame_count * 6;
    for (u32 i = 0; i < total_samples; ++i)
        out_ac3_6ch[i] = audio_soft_limit_c1(out_ac3_6ch[i]);
    if (audio_output_ring *realtime = g_audio_dump_realtime.load(std::memory_order_acquire);
        realtime && realtime->channels == 6)
        realtime->push_frames(out_ac3_6ch, frame_count);
    if (g_audio_capture) {
        static thread_local std::vector<i16> cap_pcm;
        if (cap_pcm.size() < total_samples) cap_pcm.resize(total_samples);
        for (u32 i = 0; i < total_samples; ++i)
            cap_pcm[i] = static_cast<i16>(out_ac3_6ch[i] * 32767.0f);
        g_audio_capture->device.push(cap_pcm.data(), total_samples * sizeof(i16));
        g_audio_capture->event('C', frame_count, g_audio_capture->device_frames);
        g_audio_capture->device_frames += frame_count;
#ifdef EMUSYNE_AUDIO_CAPTURE
        if (!streams->v.empty() && streams->v[0]->capture_source)
            g_audio_capture->event('S', streams->v[0]->ring.read_index(), g_audio_capture->source_frames);
#endif
    }
}
#endif

static void data_callback(ma_device *device, void *output,
                          const void * /*input*/, ma_uint32 frame_count)
{
    auto *streams = static_cast<audiowrap_streams *>(device->pUserData);
    const u32 stride = streams->device_channels;
    auto *out = static_cast<i16 *>(output);

    u32 offset = 0;
    while (offset < frame_count) {
        const u32 chunk = std::min<u32>(frame_count - offset, 4096u);
        mix_active_streams_f32(streams, g_accum, chunk, device->sampleRate);
        i16 *dst = out + static_cast<size_t>(offset) * stride;
        const u32 samples = chunk * stride;
        for (u32 i = 0; i < samples; i++)
            dst[i] = static_cast<i16>(std::clamp(g_accum[i], -1.0f, 1.0f) * 32767.0f);
        offset += chunk;
    }

    if (audio_output_ring *realtime = g_audio_dump_realtime.load(std::memory_order_acquire);
        realtime && realtime->channels == stride) {
        static thread_local std::vector<f32> heard;
        const size_t samples = static_cast<size_t>(frame_count) * stride;
        if (heard.size() < samples) heard.resize(samples);
        for (size_t i = 0; i < samples; i++) heard[i] = static_cast<f32>(out[i]) * (1.0f / 32768.0f);
        realtime->push_frames(heard.data(), frame_count);
    }

    if (g_audio_capture) {
        g_audio_capture->device.push(out, static_cast<size_t>(frame_count) * stride * sizeof(i16));
        g_audio_capture->event('C', frame_count, g_audio_capture->device_frames);
        g_audio_capture->device_frames += frame_count;
#ifdef EMUSYNE_AUDIO_CAPTURE
        // Where the audio watch's ring positions are in source.wav: frame = position + (ring pos - frames), in
        // 32-bit ring arithmetic.
        if (!streams->v.empty() && streams->v[0]->capture_source)
            g_audio_capture->event('S', streams->v[0]->ring.read_index(), g_audio_capture->source_frames);
#endif
    }
}

// ── audiowrap implementation ──────────────────────────────────────────────────

audiowrap::audiowrap()
{
    clown_ensure_init();
    impl = new audiowrap_streams();
}

audiowrap::~audiowrap()
{
    shutdown();
    delete impl;
    impl = nullptr;
}

// ── Device probing ────────────────────────────────────────────────────────────

u32 audiowrap::probe_output_channels()
{
    ma_context ctx;
    ma_context_config ctx_cfg = ma_context_config_init();
    if (ma_context_init(nullptr, 0, &ctx_cfg, &ctx) != MA_SUCCESS) return 0;
    u32 channels = 0;
    ma_device_info info;
    if (ma_context_get_device_info(&ctx, ma_device_type_playback, nullptr, &info) == MA_SUCCESS)
        for (u32 i = 0; i < info.nativeDataFormatCount; i++)
            if (!(info.nativeDataFormats[i].flags & MA_DATA_FORMAT_FLAG_EXCLUSIVE_MODE))
                channels = std::max(channels, info.nativeDataFormats[i].channels);
    ma_context_uninit(&ctx);
    if (console_diagnostics) printf("\nAudio probe: the default output has %u channels", channels);
    return channels;
}

std::vector<u32> audiowrap::probe_available_rates()
{
    std::vector<u32> rates;

    ma_context ctx;
    ma_context_config ctx_cfg = ma_context_config_init();
    if (ma_context_init(nullptr, 0, &ctx_cfg, &ctx) != MA_SUCCESS) {
        printf("\nAudio probe: context init failed, defaulting to 48000 Hz");
        return {48000};
    }

    ma_device_info info;
    if (ma_context_get_device_info(&ctx, ma_device_type_playback, nullptr, &info) == MA_SUCCESS) {
        for (u32 i = 0; i < info.nativeDataFormatCount; i++) {
            u32 r = info.nativeDataFormats[i].sampleRate;
            if (r > 0 && std::find(rates.begin(), rates.end(), r) == rates.end())
                rates.push_back(r);
        }
    }

    ma_context_uninit(&ctx);

    if (rates.empty()) {
        printf("\nAudio probe: no native formats reported, defaulting to 48000 Hz");
        return {48000};
    }

    // Sort ascending, then move 48000 to front if present
    std::sort(rates.begin(), rates.end());
    auto it = std::find(rates.begin(), rates.end(), 48000u);
    if (it != rates.end()) {
        rates.erase(it);
        rates.insert(rates.begin(), 48000u);
    }

    if (console_diagnostics) {
        printf("\nAudio probe: native rates:");
        for (u32 r : rates) printf(" %u", r);
        printf(" Hz");
    }

    return rates;
}

// ── Stream management ─────────────────────────────────────────────────────────

audio_output_ring *audiowrap::add_stream(u32 sample_rate, u32 num_channels,
                                          f32 mix_volume, u32 low_pass_filter, bool spatial,
                                          audio_downmix_mode downmix)
{
    assert(fps > 0.0f && "set audiowrap::fps before calling add_stream()");

    auto up = std::make_unique<audio_stream>();
    audio_stream &s = *up;

    s.sample_rate = sample_rate;
    s.mix_volume = mix_volume;
    s.downmix_mode.store(downmix, std::memory_order_relaxed);
    s.applied_downmix = downmix;

    // Size by time, not the construction-time display rate: display timing can change live.
    // One second is still small (<1 MiB for a stereo 48kHz stream) and covers low-refresh modes.
    const u32 channels = num_channels == 6 ? 6 : 2;
    s.ring.init(audio_ring_next_pow2(sample_rate + 16), channels);
    if (channels != 2) {
        // pop_stereo's scratch: one chunk (128 frames) of the ring's frames, six channel blocks, two out.
        s.wide.assign(128 * channels, 0.0f);
        s.planes.assign(128 * 6, 0.0f);
        s.rendered.assign(128 * 2, 0.0f);
        if (spatial) {
            s.spatial = std::make_unique<spatial_renderer>();
            const spatial_renderer::output kind = spatial_renderer::default_output();
            if (s.spatial->init(sample_rate, 128, kind)) {
                // The device under the stream follows the system's default output; the render follows it
                // too, and the listener's head while it is headphones (the mixer's own tracking, or
                // head_tracking's, as the option says).
                s.spatial->follow_default_output();
                s.spatial->follow_head();
                head_tracking::acquire();
                s.holds_head = true;
                printf("\nAudio stream: 5.1 rendered spatially for %s (latency %.1f ms), following the default output",
                       kind == spatial_renderer::output::headphones              ? "headphones"
                       : kind == spatial_renderer::output::built_in_speakers ? "built-in speakers" : "speakers",
                       s.spatial->latency() * 1000.0);
            } else
                s.spatial.reset();
        }
        // Otherwise init_backend sends it to the device as it is, or folds it, as the device has the
        // channels or not.
    }

    if (sample_rate != output_rate) {
        s.resample = true;
        u32 lpf = (low_pass_filter == 0 || low_pass_filter >= (sample_rate >> 1))
                  ? (sample_rate >> 1) : low_pass_filter;
        // The stream's mix frames: stereo until init_backend opens a device that takes a 5.1 ring whole.
        ClownResampler_HighLevel_Init(&s.resampler, 2, sample_rate, output_rate, lpf);
        s.lpf = lpf;
        s.applied_in_rate = sample_rate; // matches Init; the callback re-Adjusts only on a real rate change
        s.cur_base_rate = sample_rate; // variable-rate sources move this via ring rate-markers
        printf("Audio stream: resampling %u Hz → %d Hz (lpf %u, vol %.2f)\n",
               sample_rate, output_rate, lpf, static_cast<f64>(mix_volume));
    } else {
        printf("Audio stream: passthrough %u Hz (vol %.2f)\n",
               sample_rate, static_cast<f64>(mix_volume));
    }

    audio_output_ring *ring_ptr = &s.ring;
    impl->v.push_back(std::move(up));
    ok = true;
    return ring_ptr;
}

void audiowrap::clear_streams()
{
    if (dump.running()) dump.stop("The game's audio closed (the game closed, or its audio was set up again).");
    for (auto &sp : impl->v) sp->ring.destroy();
    impl->v.clear();
    ok = false;
}

u32 audiowrap::stream_count() const { return impl ? static_cast<u32>(impl->v.size()) : 0u; }

audio_output_ring *audiowrap::stream_ring(u32 index) const
{
    return impl && index < impl->v.size() ? &impl->v[index]->ring : nullptr;
}

bool audiowrap::realtime_format(u32 &rate, u32 &channels, bool &wav_order) const
{
    if (!impl || !started || !impl->device_rate) return false;
    rate = impl->device_rate;
    channels = impl->device_channels;
    // The Windows spatial bed is fed AC-3 5.1, like the rings; a device's own frames are in WAV order.
    wav_order = !(impl->win_spatial && impl->win_spatial->running());
    return true;
}

u32 audiowrap::stream_sample_rate(u32 index) const
{
    return impl && index < impl->v.size() ? impl->v[index]->sample_rate : 0u;
}

void audiowrap::set_downmix_mode(audio_downmix_mode mode)
{
    if (!impl) return;
    for (auto &sp : impl->v) sp->downmix_mode.store(mode, std::memory_order_relaxed);
}

bool audiowrap::spatial_sink_active() const noexcept
{
    return started && impl && impl->win_spatial && impl->win_spatial->running();
}

// The spatial sink stopped: its device changed, or it failed (then the next open takes the miniaudio sink).
bool audiowrap::backend_invalidated() const noexcept
{
    return started && impl && impl->win_spatial &&
           (impl->win_spatial->invalidated() || impl->win_spatial->failed());
}

// Set the pace ratio (host_refresh / guest_refresh) used by the refresh-snap feature. The audio callback
// re-tunes each resampling stream's input rate to this so audio stays in sync with the snapped frame pacing
// (no ring drift). 1.0 = native rate (no snap). Cheap; the actual resampler retune happens on the audio
// thread only when the value changes.
void audiowrap::set_speed(f32 speed)
{
    if (!impl) return;
    if (!(speed > 0.0f)) speed = 1.0f;
    for (auto &sp : impl->v) sp->speed.store(speed, std::memory_order_relaxed);
}

void audiowrap::set_latency_cap_ms(u32 ms)
{
    if (impl) impl->latency_cap_ms.store(ms, std::memory_order_relaxed);
}

void audiowrap::mute_all() { g_mute_all.store(true, std::memory_order_relaxed); }

void audiowrap::set_muted(bool muted)
{
    if (impl) impl->muted.store(muted, std::memory_order_relaxed);
}

u64 audiowrap::latency_trims() const
{
    return impl ? impl->latency_trims.load(std::memory_order_relaxed) : 0;
}

void audiowrap::set_frame_rate(f32 frame_rate)
{
    if (frame_rate > 0.0f) fps = frame_rate;
}

void audiowrap::discard_emulated_buffers()
{
    for (auto &sp : impl->v) sp->ring.drain();
}

void audiowrap::lock_all()
{
    if (!impl) return;
    for (auto &sp : impl->v) {
        // Cancel any in-progress fade first
        sp->fade_out_steps.store(0, std::memory_order_relaxed);
        // Lock and drain — audio callback will output silence from here on
        sp->ring.drain();
        sp->locked.store(true, std::memory_order_release);
    }
}

void audiowrap::begin_fadeout(u32 fade_steps)
{
    if (!impl) return;
    if (fade_steps == 0) {
        lock_all();
        return;
    }
    for (auto &sp : impl->v) {
        // Only fade streams that are currently playing (not already locked)
        if (sp->locked.load(std::memory_order_relaxed)) continue;
        sp->fade_out_total = static_cast<i32>(fade_steps);
        // Store after total is written so the callback sees a consistent value
        sp->fade_out_steps.store(static_cast<i32>(fade_steps), std::memory_order_release);
    }
}

void audiowrap::prime_and_unlock(f32 pad_frac)
{
    if (!impl) return;
    // The ramp below is written into the slots of the frames just before the read position: a dump copies them
    // first.
    dump.catch_up();
    for (auto &sp : impl->v) {
        audio_stream &s = *sp;

        if (pad_frac > 0.0f && fps > 0.0f) {
            u32 pad = static_cast<u32>(pad_frac * static_cast<f32>(s.sample_rate) / fps + 0.5f);
            if (pad > 0) {
                // Peek at the first sample waiting in the ring (at read_pos).
                // The stream is locked so the callback is not consuming.
                u32 r = s.ring.read_pos.load(std::memory_order_relaxed);
                u32 w = s.ring.write_pos.load(std::memory_order_relaxed);
                f32 target[8]{};
                if (w != r) {
                    const f32 *first = s.ring.frame_before_read(0);
                    for (u32 c = 0; c < s.ring.channels && c < 8; c++) target[c] = first[c];
                }
                s.ring.prepend_ramp(target, pad);
            }
        }

        // Reset any stale fade state and unlock
        s.fade_out_steps.store(0, std::memory_order_relaxed);
        s.callback_volume = s.mix_volume;
        s.locked.store(false, std::memory_order_release);
    }
}

void audiowrap::discard_all_but_latest_buffers()
{
    for (auto &sp : impl->v) {
        u32 keep = (fps > 0.0f) ? static_cast<u32>(static_cast<f32>(sp->sample_rate) / fps + 0.5f) : 0u;
        sp->ring.keep_latest(keep);
    }
}

// ── Backend ───────────────────────────────────────────────────────────────────

// The index of `pos` in the device's channel map, or -1.
static i32 device_channel(const ma_channel *map, u32 channels, ma_channel pos)
{
    for (u32 c = 0; c < channels; c++)
        if (map[c] == pos) return static_cast<i32>(c);
    return -1;
}

// Where each of the stream's mix channels goes in the device's frame. A stereo mix: the front pair. A
// 5.1 mix (L C R Ls Rs LFE): each to its own speaker, the surrounds to the side pair (7.1's surround
// pair, and 5.1's) or else the back pair; a speaker the device lacks folds into the front pair as the
// console's fold does (the centre and a surround at 1/sqrt2), and a missing LFE is left out, as there.
static void route_stream(audio_stream &s, const ma_channel *map, u32 channels)
{
    constexpr f32 k = 0.70710678f;
    const i32 fl0 = device_channel(map, channels, MA_CHANNEL_FRONT_LEFT);
    const i32 fr0 = device_channel(map, channels, MA_CHANNEL_FRONT_RIGHT);
    const u8 fl = static_cast<u8>(fl0 >= 0 ? fl0 : 0), fr = static_cast<u8>(fr0 >= 0 ? fr0 : 1);
    s.taps = 0;
    auto add = [&](u32 src, i32 dst, f32 weight) {
        if (dst >= 0) s.route[s.taps++] = {static_cast<u8>(src), static_cast<u8>(dst), weight};
    };
    add(0, fl, 1.0f);
    if (s.mix_channels == 2) { add(1, fr, 1.0f); return; }
    add(2, fr, 1.0f);
    if (const i32 c = device_channel(map, channels, MA_CHANNEL_FRONT_CENTER); c >= 0) add(1, c, 1.0f);
    else { add(1, fl, k); add(1, fr, k); }
    i32 ls = device_channel(map, channels, MA_CHANNEL_SIDE_LEFT), rs = device_channel(map, channels, MA_CHANNEL_SIDE_RIGHT);
    if (ls < 0 || rs < 0) {
        ls = device_channel(map, channels, MA_CHANNEL_BACK_LEFT);
        rs = device_channel(map, channels, MA_CHANNEL_BACK_RIGHT);
    }
    if (ls >= 0 && rs >= 0) { add(3, ls, 1.0f); add(4, rs, 1.0f); }
    else { add(3, fl, k); add(4, fr, k); }
    add(5, device_channel(map, channels, MA_CHANNEL_LFE), 1.0f);
}

static void start_audio_capture(audiowrap_streams &streams, u32 dev_rate, u32 dev_channels)
{
    static bool capture_used = false;
    if (const char *dir = getenv("EMUSYNE_AUDIO_CAPTURE"); dir && *dir && !capture_used && !streams.v.empty()) {
        static audio_capture capture;
        capture_used = true;
        if (capture.start(dir, dev_rate, streams.v[0]->sample_rate, dev_channels, streams.v[0]->ring.channels)) {
            streams.v[0]->capture_source = true;
            g_audio_capture = &capture;
        }
    }
}

i32 audiowrap::init_backend()
{
    if (!impl || impl->v.empty()) return -1;
    if (started) shutdown_backend();

    impl->open_sink_preference = sink_preference;
    impl->open_force_stereo_output = force_stereo_output;

    // A 5.1 stream nothing renders spatially (on macOS the spatial mixer does) goes to the device as it
    // is where the device has more than two channels: a 5.1 or 7.1 output, or headphones under Windows
    // Sonic or Dolby Atmos. The device then opens in its own channels and layout; everything else stays
    // stereo. EMUSYNE_AUDIO_CHANNELS=<n> opens n channels in miniaudio's standard layout instead.
    bool wide = false;
    for (auto &sp : impl->v) wide |= sp->ring.channels == 6 && !(sp->spatial && sp->spatial->ready());

#if defined(_WIN32)
    if (wide && sink_preference == audio_sink_preference::win_spatial_bed && !impl->win_spatial_disabled) {
        impl->win_spatial = std::make_unique<windows_spatial_sink>();
        if (impl->win_spatial->open(output_rate)) {
            const u32 dev_rate = impl->win_spatial->sample_rate();
            impl->device_channels = 6;
            impl->device_rate = dev_rate;
            for (auto &sp : impl->v) {
                audio_stream &s = *sp;
                if (s.ring.channels == 6) {
                    s.mix_channels = 6;
                    s.taps = 6;
                    for (u32 c = 0; c < 6; ++c)
                        s.route[c] = {static_cast<u8>(c), static_cast<u8>(c), 1.0f};
                } else {
                    s.mix_channels = 2;
                    s.taps = 2;
                    s.route[0] = {0, 0, 1.0f};
                    s.route[1] = {1, 2, 1.0f};
                }
                if (s.sample_rate != dev_rate) {
                    const u32 lpf = s.lpf ? s.lpf : (s.sample_rate >> 1);
                    ClownResampler_HighLevel_Init(&s.resampler, static_cast<cc_u8f>(s.mix_channels),
                                                  s.sample_rate, dev_rate, lpf);
                    s.lpf = lpf;
                    s.applied_in_rate = s.sample_rate;
                    s.cur_base_rate = s.sample_rate;
                    s.resample = true;
                } else {
                    s.resample = false;
                }
            }
            start_audio_capture(*impl, dev_rate, 6);
            if (impl->win_spatial->start(&win_spatial_mix_cb, impl)) {
                printf("\nAudio stream: 5.1 to Windows Spatial Audio 6ch static bed (%u Hz)", dev_rate);
                started = true;
                return 0;
            }
            if (g_audio_capture) {
                g_audio_capture->stop();
                g_audio_capture = nullptr;
                impl->v[0]->capture_source = false;
            }
        }
        if (impl->win_spatial->failed()) {
            impl->win_spatial_disabled = true;
            printf("\nAudio stream: Windows Spatial Audio failed, the 5.1 plays through the stereo output");
        }
        impl->win_spatial.reset();
    }
#endif

    u32 ask = 2;
    if (wide && !force_stereo_output) {
        ask = 0; // the device's own
        if (const char *e = test_env("EMUSYNE_AUDIO_CHANNELS"); e && *e)
            ask = static_cast<u32>(std::clamp(atoi(e), 2, 8));
    }

    w = new wkrr();
    w->config = ma_device_config_init(ma_device_type_playback);
    w->config.playback.format = ma_format_s16;
    w->config.playback.channels = ask;
    w->config.sampleRate = output_rate;
    w->config.dataCallback = data_callback;
    w->config.pUserData = impl; // streams ptr; no private-member access needed
    w->config.periodSizeInFrames = (fps > 0.0f)
                                   ? static_cast<u32>(roundf(static_cast<f32>(output_rate) / fps)) : 800u;

    ma_result opened = ma_device_init(nullptr, &w->config, &w->device);
    if (opened == MA_SUCCESS && (w->device.playback.channels < 2 || w->device.playback.channels > 8)) {
        // A mono device takes stereo, one with more than eight channels 7.1, converted by miniaudio.
        w->config.playback.channels = w->device.playback.channels < 2 ? 2 : 8;
        ma_device_uninit(&w->device);
        opened = ma_device_init(nullptr, &w->config, &w->device);
    }
    if (opened != MA_SUCCESS) {
        printf("\nAudio: device init failed");
        delete w;
        w = nullptr;
        return -1;
    }

    // Each stream's mix frames and their route into the device's.
    const u32 device_channels = w->device.playback.channels;
    const u32 dev_rate = w->device.sampleRate;
    impl->device_channels = device_channels;
    impl->device_rate = dev_rate;
    for (auto &sp : impl->v) {
        audio_stream &s = *sp;
        const bool discrete = s.ring.channels == 6 && !(s.spatial && s.spatial->ready()) && device_channels > 2;
        const u32 mix = discrete ? 6 : 2;
        const bool resamp = s.sample_rate != dev_rate;
        if (resamp) {
            const u32 lpf = s.lpf ? s.lpf : (s.sample_rate >> 1);
            ClownResampler_HighLevel_Init(&s.resampler, static_cast<cc_u8f>(mix), s.sample_rate, dev_rate, lpf);
            s.lpf = lpf;
            s.applied_in_rate = s.sample_rate;
            s.cur_base_rate = s.sample_rate;
        }
        s.resample = resamp;
        s.mix_channels = mix;
        route_stream(s, w->device.playback.channelMap, device_channels);
        if (s.ring.channels == 6 && !(s.spatial && s.spatial->ready())) {
            if (discrete) {
                char map[256];
                ma_channel_map_to_string(w->device.playback.channelMap, device_channels, map, sizeof map);
                printf("\nAudio stream: 5.1 to the device's %u channels as they are (%s)", device_channels, map);
            } else if (s.downmix_mode.load(std::memory_order_relaxed) == audio_downmix_mode::binaural) {
                printf("\nAudio stream: 5.1 rendered to headphones (Built-In Binaural)");
            } else {
                printf("\nAudio stream: 5.1 folded to stereo (ITU-R BS.775)");
            }
        }
    }

    // One capture per process: the first backend with a stream records until its shutdown.
    start_audio_capture(*impl, w->device.sampleRate, device_channels);

    ma_device_start(&w->device);
    started = true;
    return 0;
}

void audiowrap::shutdown_backend()
{
    if (impl && impl->win_spatial) {
        // A sink that stopped by itself, not for a device change, is not opened again: no reopen loop.
        if (impl->win_spatial->failed()) {
            impl->win_spatial_disabled = true;
            printf("\nAudio stream: Windows Spatial Audio failed, the 5.1 plays through the stereo output");
        }
        impl->win_spatial->stop();
        impl->win_spatial.reset();
        started = false;
    }
    if (started && w) {
        ma_device_stop(&w->device);
        started = false;
    }
    if (g_audio_capture) {
        g_audio_capture->stop();
        g_audio_capture = nullptr;
    }
    if (w) {
        ma_device_uninit(&w->device);
        delete w;
        w = nullptr;
    }
}

int audiowrap::reopen_backend()
{
    if (!impl || impl->v.empty()) return -1;
    if (started || w || impl->win_spatial) shutdown_backend();
    return init_backend();
}

void audiowrap::update_live_routing(bool spatial, audio_downmix_mode downmix)
{
    if (!impl) return;
    bool spatial_changed = false;
#if defined(__APPLE__)
    for (auto &sp : impl->v) {
        if (sp->ring.channels != 6) continue;
        if ((sp->spatial != nullptr) != spatial) {
            spatial_changed = true;
            break;
        }
    }
#endif
    const bool reopen = impl->open_sink_preference != sink_preference
                     || impl->open_force_stereo_output != force_stereo_output
                     || spatial_changed
                     || backend_invalidated();
    if (!reopen) {
        set_downmix_mode(downmix);
        return;
    }

    const bool was_started = started;
    if (was_started) shutdown_backend();
#if defined(__APPLE__)
    for (auto &sp : impl->v) {
        audio_stream &s = *sp;
        if (s.ring.channels != 6) continue;
        s.binaural.reset();
        if (spatial) {
            if (!s.spatial) {
                s.spatial = std::make_unique<spatial_renderer>();
                const spatial_renderer::output kind = spatial_renderer::default_output();
                if (s.spatial->init(s.sample_rate, 128, kind)) {
                    s.spatial->follow_default_output();
                    s.spatial->follow_head();
                    if (!s.holds_head) {
                        head_tracking::acquire();
                        s.holds_head = true;
                    }
                } else {
                    s.spatial.reset();
                }
            }
        } else {
            s.spatial.reset();
            if (s.holds_head) {
                head_tracking::release();
                s.holds_head = false;
            }
        }
    }
#else
    (void)spatial;
    for (auto &sp : impl->v) sp->binaural.reset();
#endif
    set_downmix_mode(downmix);
    if (was_started) reopen_backend();
}

void audiowrap::shutdown()
{
    if (impl && (w || impl->win_spatial) && (impl->underruns.load() || impl->latency_trims.load()))
        std::fprintf(stderr, "[audio] underrun periods=%llu latency-cap skips=%llu\n",
                     static_cast<unsigned long long>(impl->underruns.load()),
                     static_cast<unsigned long long>(impl->latency_trims.load()));
    shutdown_backend();
    clear_streams();
    fps = 0.0f;
}

// ── State queries ─────────────────────────────────────────────────────────────

u32 audiowrap::first_stream_sample_rate() const
{
    return (impl && !impl->v.empty()) ? impl->v[0]->sample_rate : 0u;
}

u32 audiowrap::first_stream_queued() const
{
    return (impl && !impl->v.empty()) ? impl->v[0]->ring.queued() : 0u;
}
