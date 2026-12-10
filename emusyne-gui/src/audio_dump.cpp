#include "audio_dump.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include "helpers/audio_ring.h"

namespace {
// Frames copied out of a ring at a time.
constexpr u32 chunk_frames = 4096;
// WAV sizes are 32 bits: a part ends before its data reaches this.
constexpr u64 part_byte_limit = 0xF0000000ull;
constexpr u16 wave_format_pcm = 1, wave_format_ieee_float = 3, wave_format_extensible = 0xFFFE;
// FL FR FC LFE BL BR, WAVE_FORMAT_EXTENSIBLE's 5.1.
constexpr u32 speaker_mask_5_1 = 0x3F;

void put16(std::vector<u8> &b, u16 v)
{
    b.push_back(static_cast<u8>(v));
    b.push_back(static_cast<u8>(v >> 8));
}
void put32(std::vector<u8> &b, u32 v)
{
    put16(b, static_cast<u16>(v));
    put16(b, static_cast<u16>(v >> 16));
}
void put_tag(std::vector<u8> &b, const char *tag) { b.insert(b.end(), tag, tag + 4); }

u32 sample_bytes(audio_dump_format format) { return format == audio_dump_format::float32 ? 4 : 2; }

// RIFF/WAVE header for `frames` frames: fmt (16 bytes for PCM, 18 for float, 40 for WAVE_FORMAT_EXTENSIBLE, used
// above two channels), fact (every format but plain PCM), then data's header. Its size depends only on the
// format and channels, so it is rewritten in place as the file grows.
std::vector<u8> wav_header(u32 rate, u16 channels, audio_dump_format format, u64 frames)
{
    const bool is_float = format == audio_dump_format::float32;
    const u16 bits = static_cast<u16>(sample_bytes(format) * 8);
    const u16 block = static_cast<u16>(channels * bits / 8);
    const bool extensible = channels > 2;
    const u16 tag = extensible ? wave_format_extensible : is_float ? wave_format_ieee_float : wave_format_pcm;
    const u32 fmt_size = extensible ? 40 : is_float ? 18 : 16;
    const bool fact = tag != wave_format_pcm;
    const u32 data_bytes = static_cast<u32>(frames * block);
    const u32 header_bytes = 12 + 8 + fmt_size + (fact ? 12 : 0) + 8;

    std::vector<u8> b;
    b.reserve(header_bytes);
    put_tag(b, "RIFF");
    put32(b, header_bytes - 8 + data_bytes);
    put_tag(b, "WAVE");
    put_tag(b, "fmt ");
    put32(b, fmt_size);
    put16(b, tag);
    put16(b, channels);
    put32(b, rate);
    put32(b, rate * block);
    put16(b, block);
    put16(b, bits);
    if (fmt_size > 16) put16(b, static_cast<u16>(fmt_size - 18)); // cbSize
    if (extensible) {
        put16(b, bits); // valid bits
        put32(b, channels == 6 ? speaker_mask_5_1 : 0);
        // KSDATAFORMAT_SUBTYPE_PCM / _IEEE_FLOAT: {0000000x-0000-0010-8000-00AA00389B71}
        put32(b, is_float ? wave_format_ieee_float : wave_format_pcm);
        put16(b, 0x0000);
        put16(b, 0x0010);
        static constexpr u8 tail[8]{0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71};
        b.insert(b.end(), tail, tail + 8);
    }
    if (fact) {
        put_tag(b, "fact");
        put32(b, 4);
        put32(b, static_cast<u32>(frames));
    }
    put_tag(b, "data");
    put32(b, data_bytes);
    return b;
}

std::FILE *open_for_write(const std::string &utf8)
{
#if defined(_WIN32)
    const std::filesystem::path p(std::u8string(reinterpret_cast<const char8_t *>(utf8.data()), utf8.size()));
    return _wfopen(p.c_str(), L"wb");
#else
    return std::fopen(utf8.c_str(), "wb");
#endif
}
}

std::atomic<audio_output_ring *> g_audio_dump_realtime{nullptr};

std::vector<audio_dump_channel> audio_dump_channels(u32 ring_channels, bool wav_order)
{
    if (ring_channels == 2) return {{"L", 0}, {"R", 1}};
    if (ring_channels == 6 && wav_order) return {{"FL", 0}, {"FR", 1}, {"C", 2}, {"LFE", 3}, {"BL", 4}, {"BR", 5}};
    // The ring's 5.1 is AC-3's L C R Ls Rs LFE (jsm_audio_layout).
    if (ring_channels == 6) return {{"FL", 0}, {"FR", 2}, {"C", 1}, {"LFE", 5}, {"BL", 3}, {"BR", 4}};
    std::vector<audio_dump_channel> out;
    for (u32 c = 0; c < ring_channels; c++) out.push_back({std::to_string(c + 1), c});
    return out;
}

struct audio_dump::wav_file {
    std::FILE *f{};
    std::vector<u32> ring_index; // the ring channel of each of the file's channels
    std::vector<u8> out; // one chunk, converted
};

struct audio_dump::tap {
    audio_dump_stream stream{};
    std::string stem; // the dump's stem and this stream's _sN
    std::vector<std::vector<u32>> layouts; // each file's ring channels
    std::vector<std::string> suffixes; // each file's _<channel>
    std::vector<wav_file> files; // the current part's
    u32 cursor{}; // the next ring position to copy
    u32 rm_next{}; // the next rate marker to look at
    u32 rate{};
    u32 part{};
    u64 part_frames{}, part_frame_limit{}, frames{};
    f64 seconds{};
};

audio_dump::audio_dump() = default;

audio_dump::~audio_dump() { stop(); }

bool audio_dump::start(const std::string &path, audio_dump_format fmt, const std::vector<audio_dump_stream> &streams)
{
    stop();
    {
        std::lock_guard g(quit_lock);
        quit = false;
        stop_reason.clear();
    }
    taps.clear();
    files.clear();
    error.clear();
    lost_frames = full_checks = 0;
    lost_markers = 0;
    format = fmt;

    // The stem is the path up to its extension's dot (in the last path component).
    const size_t slash = path.find_last_of("/\\");
    const size_t dot = path.rfind('.');
    if (dot != std::string::npos && (slash == std::string::npos || dot > slash) && dot + 1 < path.size()) {
        stem = path.substr(0, dot);
        extension = path.substr(dot);
    } else {
        stem = path;
        extension = ".wav";
    }

    u32 widest = 1;
    u32 index = 0;
    const size_t numbered = static_cast<size_t>(
        std::count_if(streams.begin(), streams.end(), [](const audio_dump_stream &s) { return s.name.empty(); }));
    for (const audio_dump_stream &s : streams) {
        if (!s.name.empty()) {
            if (s.ring && s.ring->data) s.ring->read_pos.store(s.ring->write_pos.load(std::memory_order_acquire));
        } else
            ++index;
        if (!s.ring || !s.ring->data) continue;
        auto t = std::make_unique<tap>();
        t->stream = s;
        t->stem = !s.name.empty() ? stem + s.name : numbered > 1 ? stem + "_s" + std::to_string(index) : stem;
        const std::vector<audio_dump_channel> channels = audio_dump_channels(s.ring->channels, s.wav_order);
        if (s.split) {
            for (const audio_dump_channel &c : channels) {
                if (!(s.channel_mask >> c.ring_index & 1)) continue;
                t->layouts.push_back({c.ring_index});
                t->suffixes.push_back("_" + c.label);
            }
        } else {
            std::vector<u32> all;
            for (const audio_dump_channel &c : channels) all.push_back(c.ring_index);
            t->layouts.push_back(all);
            t->suffixes.emplace_back();
        }
        if (t->layouts.empty()) continue;
        u32 file_channels = 1;
        for (const auto &l : t->layouts) file_channels = std::max(file_channels, static_cast<u32>(l.size()));
        t->part_frame_limit = part_byte_limit / (file_channels * sample_bytes(format));
        widest = std::max(widest, s.ring->channels);

        // From the write position now, at the rate of the newest marker (it is at or before that position), or the
        // stream's own without one.
        audio_output_ring &r = *s.ring;
        const u32 markers = r.rm_write.load(std::memory_order_acquire);
        t->cursor = r.write_pos.load(std::memory_order_acquire);
        t->rate = s.base_rate;
        t->rm_next = markers;
        if (markers) {
            audio_output_ring::rate_marker m{};
            if (r.rate_marker_at(markers - 1, m) && m.rate) t->rate = m.rate;
        }
        taps.push_back(std::move(t));
    }

    if (taps.empty()) {
        std::lock_guard g(status_lock);
        shown = {};
        shown.message = "Nothing to record: no stream, or no channel chosen.";
        return false;
    }
    frames.assign(static_cast<size_t>(chunk_frames) * widest, 0.0f);

    for (auto &t : taps) {
        if (!open_part(*t)) {
            for (auto &u : taps) close_part(*u);
            taps.clear();
            std::lock_guard g(status_lock);
            shown = {};
            shown.files = files;
            shown.message = error;
            return false;
        }
    }

    active.store(true, std::memory_order_release);
    {
        std::lock_guard g(work);
        publish_status();
    }
    realtime_tap = nullptr;
    for (const auto &t : taps)
        if (t->stream.realtime) realtime_tap = t->stream.ring;
    g_audio_dump_realtime.store(realtime_tap, std::memory_order_release);
    thread = std::thread([this] { run(); });
    return true;
}

void audio_dump::stop(const char *reason)
{
    if (!thread.joinable()) return;
    g_audio_dump_realtime.store(nullptr, std::memory_order_release);
    {
        std::lock_guard g(quit_lock);
        quit = true;
        if (reason) stop_reason = reason;
    }
    quit_wake.notify_all();
    thread.join();
}

void audio_dump::catch_up()
{
    if (!running()) return;
    std::lock_guard g(work);
    if (!error.empty()) return;
    for (auto &t : taps) poll(*t);
}

audio_dump_status audio_dump::status() const
{
    std::lock_guard g(status_lock);
    return shown;
}

void audio_dump::run()
{
    using clock = std::chrono::steady_clock;
    clock::time_point headers = clock::now();
    for (;;) {
        bool quitting;
        {
            std::unique_lock q(quit_lock);
            quitting = quit_wake.wait_for(q, std::chrono::milliseconds(5), [this] { return quit; });
        }
        std::lock_guard g(work);
        if (error.empty())
            for (auto &t : taps) poll(*t);
        if (quitting || !error.empty()) break;
        // Keep the headers whole about once a second, so a crash leaves files that play.
        if (const clock::time_point now = clock::now(); now - headers >= std::chrono::seconds(1)) {
            headers = now;
            for (auto &t : taps) {
                for (wav_file &w : t->files) {
                    const std::vector<u8> h = wav_header(t->rate, static_cast<u16>(w.ring_index.size()), format,
                                                         t->part_frames);
                    std::fflush(w.f);
                    std::fseek(w.f, 0, SEEK_SET);
                    std::fwrite(h.data(), 1, h.size(), w.f);
                    std::fseek(w.f, 0, SEEK_END);
                    std::fflush(w.f);
                }
            }
        }
        publish_status();
    }
    g_audio_dump_realtime.store(nullptr, std::memory_order_release);
    std::lock_guard g(work);
    for (auto &t : taps) close_part(*t);
    active.store(false, std::memory_order_release);
    publish_status();
    taps.clear();
}

void audio_dump::poll(tap &t)
{
    audio_output_ring &r = *t.stream.ring;
    // A ring found full: its writer drops what it pushes until the callback reads. Positions read around the
    // write position's, to not count the callback's own progress.
    const u32 read_before = r.read_pos.load(std::memory_order_acquire);
    const u32 end = r.write_pos.load(std::memory_order_acquire);
    if (read_before == r.read_pos.load(std::memory_order_relaxed) && end - read_before >= r.capacity) ++full_checks;

    // Rate markers: the frames from a marker's position on are at its rate.
    for (;;) {
        const u32 published = r.rm_write.load(std::memory_order_acquire);
        if (t.rm_next == published) break;
        audio_output_ring::rate_marker m{};
        if (!r.rate_marker_at(t.rm_next, m)) {
            // Its slot was reused (the recorder fell RM_CAP markers behind): go on from the newest.
            lost_markers += published - 1 - t.rm_next;
            t.rm_next = published - 1;
            continue;
        }
        if (static_cast<i32>(m.pos - end) > 0) break; // after this poll's frames
        if (static_cast<i32>(m.pos - t.cursor) > 0) copy_frames(t, m.pos);
        if (!error.empty()) return;
        set_rate(t, m.rate);
        ++t.rm_next;
    }
    copy_frames(t, end);
    // Nothing plays the real-time ring: the recorder is its reader, and frees what it has copied.
    if (t.stream.realtime) r.read_pos.store(t.cursor, std::memory_order_release);
}

void audio_dump::copy_frames(tap &t, u32 end)
{
    const audio_output_ring &r = *t.stream.ring;
    const u32 ch = r.channels;
    // A frame is overwritten when the writer comes round to its slot. Its write position goes up after a push's
    // frames are in, so a block in flight is up to a push ahead of it: frames further behind it than this are
    // taken as lost.
    const u32 safe = r.capacity - r.capacity / 4;
    while (t.cursor != end && error.empty()) {
        if (t.part_frames >= t.part_frame_limit) {
            close_part(t);
            if (!open_part(t)) return;
        }
        const u32 n = static_cast<u32>(std::min<u64>({static_cast<u64>(end - t.cursor), chunk_frames, r.capacity,
                                                      t.part_frame_limit - t.part_frames}));
        const u32 at = t.cursor & r.mask;
        const u32 first = std::min(n, r.capacity - at);
        std::memcpy(frames.data(), r.data + static_cast<size_t>(at) * ch, static_cast<size_t>(first) * ch * sizeof(f32));
        if (n > first)
            std::memcpy(frames.data() + static_cast<size_t>(first) * ch, r.data,
                        static_cast<size_t>(n - first) * ch * sizeof(f32));
        std::atomic_thread_fence(std::memory_order_acquire);
        if (const u32 behind = r.write_pos.load(std::memory_order_relaxed) - t.cursor; behind > safe) {
            const u32 bad = std::min(n, behind - safe);
            std::fill_n(frames.data(), static_cast<size_t>(bad) * ch, 0.0f);
            lost_frames += bad;
        }

        for (wav_file &w : t.files) {
            const size_t wc = w.ring_index.size();
            if (format == audio_dump_format::float32) {
                w.out.resize(static_cast<size_t>(n) * wc * sizeof(f32));
                f32 *o = reinterpret_cast<f32 *>(w.out.data());
                for (u32 k = 0; k < n; k++)
                    for (size_t c = 0; c < wc; c++) o[k * wc + c] = frames[static_cast<size_t>(k) * ch + w.ring_index[c]];
            } else {
                w.out.resize(static_cast<size_t>(n) * wc * sizeof(i16));
                i16 *o = reinterpret_cast<i16 *>(w.out.data());
                for (u32 k = 0; k < n; k++)
                    for (size_t c = 0; c < wc; c++) {
                        const f32 x = frames[static_cast<size_t>(k) * ch + w.ring_index[c]];
                        const f32 v = std::isnan(x) ? 0.0f : std::clamp(x, -1.0f, 1.0f) * 32767.0f;
                        o[k * wc + c] = static_cast<i16>(std::lrint(v));
                    }
            }
            if (std::fwrite(w.out.data(), 1, w.out.size(), w.f) != w.out.size()) {
                fail("Writing the WAV file failed (is the disk full?).");
                return;
            }
        }
        t.cursor += n;
        t.part_frames += n;
        t.frames += n;
        t.seconds += static_cast<f64>(n) / static_cast<f64>(t.rate ? t.rate : 1);
    }
}

void audio_dump::set_rate(tap &t, u32 rate)
{
    if (!rate || rate == t.rate) return;
    if (t.part_frames) {
        close_part(t);
        t.rate = rate;
        open_part(t);
        return;
    }
    // Nothing in this part yet: it takes the new rate.
    t.rate = rate;
    for (wav_file &w : t.files) {
        const std::vector<u8> h = wav_header(t.rate, static_cast<u16>(w.ring_index.size()), format, 0);
        std::fseek(w.f, 0, SEEK_SET);
        std::fwrite(h.data(), 1, h.size(), w.f);
        std::fseek(w.f, 0, SEEK_END);
    }
}

bool audio_dump::open_part(tap &t)
{
    ++t.part;
    t.part_frames = 0;
    t.files.clear();
    for (size_t i = 0; i < t.layouts.size(); i++) {
        std::string name = t.stem + t.suffixes[i];
        if (t.part > 1) name += "_" + std::to_string(t.part);
        name += extension;
        wav_file w;
        w.ring_index = t.layouts[i];
        w.f = open_for_write(name);
        if (!w.f) {
            fail("Cannot create " + name);
            return false;
        }
        const std::vector<u8> h = wav_header(t.rate, static_cast<u16>(w.ring_index.size()), format, 0);
        std::fwrite(h.data(), 1, h.size(), w.f);
        files.push_back(name);
        t.files.push_back(std::move(w));
    }
    return true;
}

void audio_dump::close_part(tap &t)
{
    for (wav_file &w : t.files) {
        const std::vector<u8> h = wav_header(t.rate, static_cast<u16>(w.ring_index.size()), format, t.part_frames);
        std::fseek(w.f, 0, SEEK_SET);
        std::fwrite(h.data(), 1, h.size(), w.f);
        std::fclose(w.f);
    }
    t.files.clear();
}

void audio_dump::fail(const std::string &message)
{
    if (error.empty()) error = message;
}

// With `work` held.
void audio_dump::publish_status()
{
    audio_dump_status s;
    s.running = active.load(std::memory_order_acquire);
    for (const auto &t : taps) {
        u64 file_channels = 0;
        for (const auto &l : t->layouts) file_channels += l.size();
        s.streams.push_back({t->rate, t->stream.ring->channels, t->part, t->frames, t->seconds, t->stream.realtime,
                             t->frames * file_channels * sample_bytes(format)});
    }
    s.lost_frames = lost_frames;
    s.full_checks = full_checks;
    s.lost_markers = lost_markers;
    s.files = files;
    if (!error.empty()) s.message = error;
    else if (!s.running) {
        std::lock_guard q(quit_lock);
        s.message = stop_reason;
    }
    std::lock_guard g(status_lock);
    shown = std::move(s);
}

audio_output_ring *audio_dump::realtime_ring(u32 channels, u32 rate)
{
    // Only while nothing records: the callback cannot be pushing into it then.
    if (running() || !channels || !rate) return nullptr;
    if (!realtime || realtime->channels != channels) {
        if (realtime) realtime->destroy();
        realtime = std::make_unique<audio_output_ring>();
        realtime->init(audio_ring_next_pow2(rate * 2), channels);
    }
    return realtime.get();
}

void audio_dump::set_realtime_paused(bool paused) noexcept
{
    if (!running() || !realtime_tap) return;
    g_audio_dump_realtime.store(paused ? nullptr : realtime_tap, std::memory_order_release);
}
