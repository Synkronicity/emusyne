#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "helpers/int.h"

struct audio_output_ring;

// ─────────────────────────────────────────────────────────────────────────────
// audio_dump  —  the Dump audio debug view's recorder
//
// Records what a core writes into its audio_output_rings to WAV files: every frame the core pushed, in emulated
// time, whatever speed the emulation runs at. A thread of its own follows each ring's write position every few
// milliseconds and copies the frames behind it; the core, the ring's push and the audio callback do nothing
// more while it runs, and nothing at all while it does not.
//
// A ring keeps a frame until the writer comes round again, a capacity later (a second of audio); a recorder
// that falls further behind than that writes the frames it lost as silence and counts them. Frames a full ring
// refused (the emulation outrunning playback with no latency cap) never reach it and are not in the dump.
// A rate change (the ring's rate markers) closes the files and continues in a new numbered part; so does a
// file nearing WAV's 4 GiB limit.
// ─────────────────────────────────────────────────────────────────────────────

enum class audio_dump_format : u8 { float32 = 0, pcm16 = 1 };

// A ring's channels in the order a WAV file keeps them, with where each is in the ring's frame: a 5.1 ring's
// L C R Ls Rs LFE become WAVE_FORMAT_EXTENSIBLE's FL FR FC LFE BL BR.
struct audio_dump_channel {
    std::string label;
    u32 ring_index{};
};
// `wav_order`: the frames are already in a WAV file's order (the device's own frames), not the ring's AC-3 5.1.
std::vector<audio_dump_channel> audio_dump_channels(u32 ring_channels, bool wav_order = false);

// What the audio device plays, pushed by its callback while a real-time recording runs: the resampled mix with
// every underrun, skip and crackle in it. Null otherwise; the callback tests it once a period.
extern std::atomic<audio_output_ring *> g_audio_dump_realtime;

// One stream to record.
struct audio_dump_stream {
    audio_output_ring *ring{};
    u32 base_rate{}; // the rate the stream was added at; rate markers move it
    bool split{}; // one mono file per channel in channel_mask, else one file of every channel
    u32 channel_mask{}; // bit n: ring channel n (split only)
    std::string name{}; // the files' stem suffix in place of _sN (the real-time stream's _realtime)
    bool wav_order{}; // see audio_dump_channels
    bool realtime{}; // the ring is realtime_ring(): the audio callback fills it while this records
};

struct audio_dump_stream_status {
    u32 rate{}; // the current part's
    u32 channels{};
    u32 part{};
    u64 frames{};
    f64 seconds{};
    bool realtime{};
    u64 bytes{}; // the samples written to this stream's files, every part
};

struct audio_dump_status {
    bool running{};
    std::vector<audio_dump_stream_status> streams;
    u64 lost_frames{}; // overwritten before the recorder copied them: written as silence
    u64 full_checks{}; // checks that found a ring full: its writer may have dropped frames then
    u32 lost_markers{}; // rate changes the recorder could not place
    std::vector<std::string> files; // every file written, in order
    std::string message; // why it stopped, or why it could not start
};

class audio_dump {
public:
    audio_dump();
    audio_dump(const audio_dump &) = delete;
    audio_dump &operator=(const audio_dump &) = delete;
    ~audio_dump();

    // `path`: the first file's (".wav" added when it has no extension); a stream, channel or part beyond the
    // first adds _sN, _<channel> and _N to its stem. Records from each ring's write position now.
    bool start(const std::string &path, audio_dump_format format, const std::vector<audio_dump_stream> &streams);
    // Copies what is left, closes the files. `reason` is kept for the status (empty: stopped by the user).
    void stop(const char *reason = nullptr);
    // Copies every frame written so far: call before rewriting ring slots behind the read position.
    void catch_up();
    [[nodiscard]] bool running() const noexcept { return active.load(std::memory_order_acquire); }
    [[nodiscard]] audio_dump_status status() const;
    // The ring the audio callback fills for a real-time stream: `channels` a frame, a couple of seconds long.
    audio_output_ring *realtime_ring(u32 channels, u32 rate);
    // While the emulation is paused the real-time stream records nothing: the silence then isn't the game's.
    void set_realtime_paused(bool paused) noexcept;

private:
    struct wav_file;
    struct tap;

    void run();
    void poll(tap &t);
    void copy_frames(tap &t, u32 end);
    void set_rate(tap &t, u32 rate);
    bool open_part(tap &t);
    void close_part(tap &t);
    void publish_status();
    void fail(const std::string &message);

    std::atomic<bool> active{false};
    std::unique_ptr<audio_output_ring> realtime;
    audio_output_ring *realtime_tap{}; // the real-time stream's ring while one records
    std::vector<std::unique_ptr<tap>> taps;
    std::string stem, extension;
    audio_dump_format format{audio_dump_format::float32};
    std::vector<f32> frames; // one chunk of a ring's frames
    u64 lost_frames{}, full_checks{};
    u32 lost_markers{};
    std::vector<std::string> files;
    std::string error;

    std::mutex work; // the taps and their files: the recorder thread and catch_up
    std::mutex quit_lock;
    std::condition_variable quit_wake;
    bool quit{};
    std::string stop_reason; // quit_lock
    std::thread thread;

    mutable std::mutex status_lock;
    audio_dump_status shown;
};
