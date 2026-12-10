#include "voice_audio.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <utility>

#include "../vendor/miniaudio/miniaudio.h"           // audiowrap.cpp holds the implementation
#include "../vendor/clownresampler/clownresampler.h" // so does it of this
#include "app_settings.h"
#include "audiowrap.h"
#include "helpers/audio_ring.h"
#include "helpers/hardware_catalog.h"
#include "helpers/physical_io.h"
#include "helpers/test_env.h"

namespace {
using steady = std::chrono::steady_clock;

// A device that failed to open or went away is tried again after this; the host's device list is read again
// after this while the settings show it, or while a device asked for by name is missing.
constexpr auto retry_after = std::chrono::seconds(2);
// A voice device's host microphone or output stays open this long after the game last used it.
constexpr auto in_use_for = std::chrono::seconds(2);
constexpr auto relist_after = std::chrono::seconds(2);
// The voice rates a game can choose (the Communicator's 8 to 24 kHz): a resampler is made for the widest ratio
// they give with its host device, so a game's change of rate only adjusts it.
constexpr u32 lowest_voice_rate = 8000, highest_voice_rate = 24000;

f32 gain_from_db(f32 db) {
    return std::pow(10.0f, std::clamp(db, voice_audio::min_gain_db, voice_audio::max_gain_db) / 20.0f);
}

// A resampler from `in` to `out`, its low-pass at the lower rate's band, made to also take `in` and `out` within
// `widest_in` to `widest_out`.
void resampler_init(ClownResampler_HighLevel_State &r, u32 widest_in, u32 widest_out, u32 in, u32 out) {
    ClownResampler_HighLevel_Init(&r, 1, widest_in, widest_out, std::max(widest_in, widest_out));
    ClownResampler_HighLevel_Adjust(&r, in, out, std::max(in, out));
}

// One host input, at its own rate: its samples times the input's gain go through a resampler to a voice device's
// microphone ring at the voice rate (silence while the gate is shut), or nowhere (the settings' meter). `level` is
// the gained peak, falling away.
struct capture {
    ma_device device{};
    std::string choice;  // "" the system default, or the device asked for by name
    std::string input;   // the device behind it now, whose gain applies ("" unknown)
    bool stand_in{};     // the device asked for is missing: the system default stands in
    u32 device_rate{};   // the host device's own rate, which miniaudio leaves as it is
    audio_mono_ring *ring{};
    const std::atomic<bool> *gate{};
    std::atomic<u32> voice_rate{}; // the game's choice, the UI thread's to change
    std::atomic<f32> gain{1.0f};
    std::atomic<f32> level{0.0f};
    std::atomic<bool> rerouted{}, lost{}, closing{};
    // The callback's own.
    u32 applied_rate{};
    const ClownResampler_Precomputed *table{};
    ClownResampler_HighLevel_State resampler{};
};

// One host output, at its own rate: a voice device's earpiece ring, resampled from the voice rate.
struct playback {
    ma_device device{};
    std::string choice;
    u32 device_rate{};
    audio_mono_ring *ring{};
    std::atomic<u32> voice_rate{};
    std::atomic<bool> rerouted{}, lost{}, closing{};
    // The callback's own.
    u32 applied_rate{};
    bool playing{}; // false from a start or a dry run until a cushion is queued
    const ClownResampler_Precomputed *table{};
    ClownResampler_HighLevel_State resampler{};
};

// A capture callback's samples through its resampler: in from `in`, out into the ring in blocks.
struct capture_pass {
    capture *c{};
    const f32 *in{};
    u32 left{};
    bool open{}, room{};
    f32 out[256]{};
    u32 count{};
};
void capture_flush(capture_pass &pass) {
    if (pass.room && pass.count) pass.c->ring->push(pass.out, pass.count);
    pass.count = 0;
}
size_t capture_take(void *user, cc_s16l *buffer, size_t frames) {
    capture_pass &pass = *static_cast<capture_pass *>(user);
    const u32 n = static_cast<u32>(std::min<size_t>(pass.left, frames));
    for (u32 k = 0; k < n; ++k) buffer[k] = static_cast<cc_s16l>(std::lrint(pass.in[k] * 32767.0f));
    pass.in += n;
    pass.left -= n;
    return n;
}
cc_bool capture_give(void *user, const cc_s32f *frame, cc_u8f) {
    capture_pass &pass = *static_cast<capture_pass *>(user);
    pass.out[pass.count++] = pass.open ? std::clamp(static_cast<f32>(frame[0]) / 32767.0f, -1.0f, 1.0f) : 0.0f;
    if (pass.count == std::size(pass.out)) capture_flush(pass);
    return cc_true;
}

void capture_data(ma_device *device, void *, const void *input, ma_uint32 frames) {
    capture &c = *static_cast<capture *>(device->pUserData);
    const f32 *in = static_cast<const f32 *>(input);
    const f32 gain = c.gain.load(std::memory_order_relaxed);
    capture_pass pass{.c = &c};
    if (c.ring) {
        const u32 rate = c.voice_rate.load(std::memory_order_relaxed);
        if (rate != c.applied_rate) {
            if (!ClownResampler_HighLevel_Adjust(&c.resampler, c.device_rate, rate, std::max(c.device_rate, rate)))
                resampler_init(c.resampler, c.device_rate, std::min(rate, lowest_voice_rate), c.device_rate, rate);
            c.applied_rate = rate;
        }
        pass.open = !c.gate || c.gate->load(std::memory_order_relaxed);
        // A microphone ring the core is not reading (a paused game) fills to a quarter second, then takes nothing:
        // what waits is the newest sound, not a backlog from the pause's start.
        pass.room = c.ring->available() < rate / 4;
    }
    f32 peak = 0.0f, gained[256];
    for (u32 at = 0; at < frames;) {
        const u32 n = std::min<u32>(frames - at, 256);
        for (u32 k = 0; k < n; ++k) {
            gained[k] = std::clamp(in[at + k] * gain, -1.0f, 1.0f);
            peak = std::max(peak, std::fabs(gained[k]));
        }
        if (c.ring) {
            pass.in = gained;
            pass.left = n;
            ClownResampler_HighLevel_Resample(&c.resampler, c.table, capture_take, capture_give, &pass);
        }
        at += n;
    }
    if (c.ring) capture_flush(pass);
    const f32 fall = std::exp(-static_cast<f32>(frames) / (static_cast<f32>(c.device_rate) * 0.3f));
    c.level.store(std::max(peak, c.level.load(std::memory_order_relaxed) * fall), std::memory_order_relaxed);
}

// A playback callback's period through its resampler: in from the ring, out into the device's buffer.
struct playback_pass {
    playback *p{};
    f32 *out{};
    u32 left{};
};
size_t playback_take(void *user, cc_s16l *buffer, size_t frames) {
    playback_pass &pass = *static_cast<playback_pass *>(user);
    f32 block[256];
    const u32 got = pass.p->ring->pop(block, static_cast<u32>(std::min<size_t>(frames, std::size(block))));
    for (u32 k = 0; k < got; ++k)
        buffer[k] = static_cast<cc_s16l>(std::lrint(std::clamp(block[k], -1.0f, 1.0f) * 32767.0f));
    return got;
}
cc_bool playback_give(void *user, const cc_s32f *frame, cc_u8f) {
    playback_pass &pass = *static_cast<playback_pass *>(user);
    *pass.out++ = std::clamp(static_cast<f32>(frame[0]) / 32767.0f, -1.0f, 1.0f);
    return --pass.left != 0;
}

void playback_data(ma_device *device, void *output, const void *, ma_uint32 frames) {
    playback &p = *static_cast<playback *>(device->pUserData);
    f32 *out = static_cast<f32 *>(output);
    const u32 rate = p.voice_rate.load(std::memory_order_relaxed);
    if (rate != p.applied_rate) {
        if (!ClownResampler_HighLevel_Adjust(&p.resampler, rate, p.device_rate, std::max(rate, p.device_rate)))
            resampler_init(p.resampler, std::max(rate, highest_voice_rate), p.device_rate, rate, p.device_rate);
        p.applied_rate = rate;
    }
    // 40 ms queued before it plays (from a start, or after running dry), and never more than 200 ms behind: a
    // backlog past that (the output stalled, or runs slower than the machine) drops to 60 ms.
    const u32 cushion = rate / 25, most = rate / 5;
    u32 queued = p.ring->available();
    if (queued > most) {
        f32 scratch[256];
        for (u32 drop = queued - cushion * 3 / 2; drop;) {
            const u32 n = p.ring->pop(scratch, std::min<u32>(drop, 256));
            if (!n) break;
            drop -= n;
        }
        queued = p.ring->available();
    }
    if (!p.playing && queued < cushion) {
        std::fill(out, out + frames, 0.0f);
        return;
    }
    p.playing = true;
    playback_pass pass{.p = &p, .out = out, .left = frames};
    if (frames) ClownResampler_HighLevel_Resample(&p.resampler, p.table, playback_take, playback_give, &pass);
    if (pass.left) {
        std::fill(pass.out, pass.out + pass.left, 0.0f);
        p.playing = false;
    }
}

// A default device the system replaced is rerouted (miniaudio follows it); a device that stops without being
// closed went away (unplugged).
void capture_note(const ma_device_notification *note) {
    capture &c = *static_cast<capture *>(note->pDevice->pUserData);
    if (note->type == ma_device_notification_type_rerouted) c.rerouted.store(true);
    else if (note->type == ma_device_notification_type_stopped && !c.closing.load()) c.lost.store(true);
}
void playback_note(const ma_device_notification *note) {
    playback &p = *static_cast<playback *>(note->pDevice->pUserData);
    if (note->type == ma_device_notification_type_rerouted) p.rerouted.store(true);
    else if (note->type == ma_device_notification_type_stopped && !p.closing.load()) p.lost.store(true);
}

void close(std::unique_ptr<capture> &c) {
    if (!c) return;
    c->closing.store(true);
    ma_device_uninit(&c->device); // waits for a callback in flight
    c.reset();
}
void close(std::unique_ptr<playback> &p) {
    if (!p) return;
    p->closing.store(true);
    ma_device_uninit(&p->device);
    p.reset();
}

std::string voice_label(const physical_io_device &pio) {
    const std::string label(pio.voice.label, strnlen(pio.voice.label, sizeof pio.voice.label));
    return label.empty() ? "Voice device" : label;
}

bool live(const physical_io_device *pio) {
    return pio && pio->kind == HID_VOICE && pio->connected && pio->enabled && pio->voice.mic &&
           pio->voice.sample_rate;
}
} // namespace

// A live voice device's host devices.
struct voice_link {
    physical_io_device *pio{};
    std::string label;
    std::string input_choice, output_choice;
    std::unique_ptr<capture> mic;
    std::unique_ptr<playback> ear;
    steady::time_point mic_retry{}, ear_retry{};
    // The game's use: its read and write counts as last seen, and when each last moved.
    u32 reads_seen{}, writes_seen{};
    steady::time_point read_at{}, written_at{};
};

struct voice_audio::impl {
    ma_context context{};
    bool context_open{}, context_failed{};
    std::vector<std::string> input_names, output_names;
    std::vector<ma_device_id> input_ids, output_ids;
    std::string default_in, default_out;
    steady::time_point listed_at{};
    bool listed{};
    std::vector<std::string> missing_noted; // inputs and outputs asked for by name and reported missing

    std::atomic<bool> gate{};
    bool transmitting{};
    std::vector<voice_link> links;
    std::vector<std::string> labels;
    std::vector<std::string> earpieces; // the labels of live devices with one

    std::unique_ptr<capture> monitor;
    bool monitor_asked{};
    std::string monitor_choice;
    steady::time_point monitor_retry{};

    ~impl() {
        for (voice_link &l : links) {
            close(l.mic);
            close(l.ear);
        }
        close(monitor);
        if (context_open) ma_context_uninit(&context);
    }

    bool open_context() {
        if (context_open) return true;
        if (context_failed) return false;
        ma_context_config config = ma_context_config_init();
        // Test runs (EMUSYNE_VOICE_NULL_AUDIO): miniaudio's null devices, silent, so a scripted run opens no real
        // microphone and asks for no permission.
        const ma_backend null_backend = ma_backend_null;
        const bool null_audio = test_env("EMUSYNE_VOICE_NULL_AUDIO") != nullptr;
        if (ma_context_init(null_audio ? &null_backend : nullptr, null_audio ? 1 : 0, &config, &context) !=
            MA_SUCCESS) {
            context_failed = true;
            std::printf("\nVoice audio: no host audio");
            return false;
        }
        context_open = true;
        return true;
    }

    std::string default_name(ma_device_type type) {
        ma_device_info info{};
        return ma_context_get_device_info(&context, type, nullptr, &info) == MA_SUCCESS ? std::string(info.name)
                                                                                         : std::string();
    }

    void list(bool force) {
        const steady::time_point now = steady::now();
        if (!open_context() || (!force && listed && now - listed_at < relist_after)) return;
        listed = true;
        listed_at = now;
        input_names.clear();
        input_ids.clear();
        output_names.clear();
        output_ids.clear();
        ma_device_info *playback_infos{}, *capture_infos{};
        ma_uint32 playback_count{}, capture_count{};
        if (ma_context_get_devices(&context, &playback_infos, &playback_count, &capture_infos, &capture_count) ==
            MA_SUCCESS) {
            for (ma_uint32 i = 0; i < capture_count; ++i) {
                input_names.emplace_back(capture_infos[i].name);
                input_ids.push_back(capture_infos[i].id);
            }
            for (ma_uint32 i = 0; i < playback_count; ++i) {
                output_names.emplace_back(playback_infos[i].name);
                output_ids.push_back(playback_infos[i].id);
            }
        }
        default_in = default_name(ma_device_type_capture);
        default_out = default_name(ma_device_type_playback);
    }

    // A device asked for by name: its id, from the list (read again once when it is not there); null when it is
    // missing, reported once.
    const ma_device_id *find(bool output, const std::string &name) {
        const auto look = [&]() -> const ma_device_id * {
            const std::vector<std::string> &names = output ? output_names : input_names;
            const auto at = std::find(names.begin(), names.end(), name);
            if (at == names.end()) return nullptr;
            return &(output ? output_ids : input_ids)[static_cast<size_t>(at - names.begin())];
        };
        list(false);
        const ma_device_id *id = look();
        if (!id) {
            list(true);
            id = look();
        }
        if (!id && std::find(missing_noted.begin(), missing_noted.end(), name) == missing_noted.end()) {
            missing_noted.push_back(name);
            std::printf("\nVoice audio: no %s named %s: the system default stands in", output ? "output" : "input",
                        name.c_str());
        }
        return id;
    }

    // A host input at its own rate; for a voice device (`ring`), resampled to `voice_rate`. The settings' meter
    // has no ring and no resampler.
    std::unique_ptr<capture> open_capture(AppSettings &settings, const std::string &choice, u32 voice_rate,
                                          audio_mono_ring *ring, const std::atomic<bool> *gate) {
        if (!open_context()) return nullptr;
        const ma_device_id *id = choice.empty() ? nullptr : find(false, choice);
        auto c = std::make_unique<capture>();
        c->choice = choice;
        c->stand_in = !choice.empty() && !id;
        c->ring = ring;
        c->gate = gate;
        ma_device_config config = ma_device_config_init(ma_device_type_capture);
        config.capture.pDeviceID = id; // null: the system default, followed as the system changes it
        config.capture.format = ma_format_f32;
        config.capture.channels = 1;
        config.sampleRate = 0; // the device's own: a host input seldom offers the voice rates
        // Short periods: a machine timed by the host takes its microphone's samples a millisecond at a time.
        config.periodSizeInMilliseconds = 2;
        config.dataCallback = capture_data;
        config.notificationCallback = capture_note;
        config.pUserData = c.get();
        if (ma_device_init(&context, &config, &c->device) != MA_SUCCESS) return nullptr;
        c->device_rate = c->device.sampleRate;
        if (ring) {
            c->table = &clown_resampler_table();
            c->voice_rate.store(voice_rate);
            c->applied_rate = voice_rate;
            resampler_init(c->resampler, c->device_rate, std::min(voice_rate, lowest_voice_rate), c->device_rate,
                           voice_rate);
        }
        char name[256]{};
        if (ma_device_get_name(&c->device, ma_device_type_capture, name, sizeof name, nullptr) == MA_SUCCESS)
            c->input = name;
        if (!id) default_in = c->input;
        c->gain.store(gain_from_db(settings.get_mic_gain_db(c->input)));
        if (ma_device_start(&c->device) != MA_SUCCESS) {
            close(c);
            return nullptr;
        }
        return c;
    }

    // A host output at its own rate, `voice_rate` resampled to it.
    std::unique_ptr<playback> open_playback(const std::string &choice, u32 voice_rate, audio_mono_ring *ring) {
        if (!open_context()) return nullptr;
        const ma_device_id *id = choice.empty() ? nullptr : find(true, choice);
        auto p = std::make_unique<playback>();
        p->choice = choice;
        p->ring = ring;
        ma_device_config config = ma_device_config_init(ma_device_type_playback);
        config.playback.pDeviceID = id;
        config.playback.format = ma_format_f32;
        config.playback.channels = 1;
        config.sampleRate = 0; // the device's own
        config.dataCallback = playback_data;
        config.notificationCallback = playback_note;
        config.pUserData = p.get();
        if (ma_device_init(&context, &config, &p->device) != MA_SUCCESS) return nullptr;
        p->device_rate = p->device.sampleRate;
        p->table = &clown_resampler_table();
        p->voice_rate.store(voice_rate);
        p->applied_rate = voice_rate;
        resampler_init(p->resampler, std::max(voice_rate, highest_voice_rate), p->device_rate, voice_rate,
                       p->device_rate);
        if (ma_device_start(&p->device) != MA_SUCCESS) {
            close(p);
            return nullptr;
        }
        return p;
    }

    // An open input's device after the system changed its default, and its gain as the settings have it now.
    void follow(AppSettings &settings, capture &c) {
        if (c.rerouted.exchange(false)) {
            char name[256]{};
            if (ma_device_get_name(&c.device, ma_device_type_capture, name, sizeof name, nullptr) == MA_SUCCESS)
                c.input = name;
            if (c.choice.empty() || c.stand_in) default_in = c.input;
            listed = false;
            std::printf("\nVoice audio: the system's input is now %s", c.input.c_str());
        }
        c.gain.store(gain_from_db(settings.get_mic_gain_db(c.input)), std::memory_order_relaxed);
    }

    // A stand-in for an input asked for by name gives way once that input is there (plugged in).
    bool wanted_back(const capture &c) {
        if (!c.stand_in) return false;
        list(false);
        return std::find(input_names.begin(), input_names.end(), c.choice) != input_names.end();
    }

    std::string resolve(const std::string &choice) {
        if (!choice.empty()) return choice;
        list(false);
        return default_in;
    }
};

voice_audio::voice_audio() : p(std::make_unique<impl>()) {}
voice_audio::~voice_audio() = default;

// Closes a voice device's microphone, saying why in the log (a capture that keeps closing and opening drops audio).
static void close_mic(std::unique_ptr<capture> &mic, const std::string &label, const char *why) {
    if (!mic) return;
    std::printf("\nVoice audio: %s's microphone closed: %s", label.c_str(), why);
    close(mic);
}

void voice_audio::update(AppSettings &settings, std::span<physical_io_device *const> voices, bool push_to_talk_held) {
    impl &d = *p;
    const steady::time_point now = steady::now();
    const bool enabled = settings.get_mic_enabled();
    const bool open = enabled && (!settings.get_mic_push_to_talk() || push_to_talk_held);
    d.gate.store(open, std::memory_order_relaxed);

    // Voice devices gone, unplugged or powered off: their host devices close.
    std::erase_if(d.links, [&](voice_link &l) {
        const bool keep = std::find(voices.begin(), voices.end(), l.pio) != voices.end() && live(l.pio);
        if (!keep) {
            close_mic(l.mic, l.label, "the voice device is unplugged or off");
            close(l.ear);
        }
        return !keep;
    });

    d.labels.clear();
    d.earpieces.clear();
    for (physical_io_device *pio : voices) {
        if (!live(pio)) continue;
        auto at = std::find_if(d.links.begin(), d.links.end(), [&](const voice_link &l) { return l.pio == pio; });
        if (at == d.links.end()) {
            d.links.emplace_back();
            at = std::prev(d.links.end());
            at->pio = pio;
            // Counts from before it was seen are no use by the game now.
            at->reads_seen = std::atomic_ref<u32>(pio->voice.mic_reads).load(std::memory_order_relaxed);
            at->writes_seen = std::atomic_ref<u32>(pio->voice.earpiece_writes).load(std::memory_order_relaxed);
        }
        voice_link &l = *at;
        const std::string label = voice_label(*pio);
        const u32 rate = pio->voice.sample_rate;
        const std::string input = settings.get_voice_device(label, false);
        const std::string output = settings.get_voice_device(label, true);
        if (std::find(d.labels.begin(), d.labels.end(), label) == d.labels.end()) d.labels.push_back(label);
        if (pio->voice.headset && std::find(d.earpieces.begin(), d.earpieces.end(), label) == d.earpieces.end())
            d.earpieces.push_back(label);

        // Another choice: the host device opens again for it. Another voice rate (the game chose one) only
        // retunes the resamplers, in their callbacks.
        if (label != l.label || input != l.input_choice) {
            close_mic(l.mic, l.label, "another input chosen");
            l.mic_retry = {};
        }
        if (label != l.label || output != l.output_choice) {
            close(l.ear);
            l.ear_retry = {};
        }
        // Only while the game uses them: its microphone reads and earpiece writes are counted by the core.
        const u32 reads = std::atomic_ref<u32>(pio->voice.mic_reads).load(std::memory_order_relaxed);
        const u32 writes = std::atomic_ref<u32>(pio->voice.earpiece_writes).load(std::memory_order_relaxed);
        if (reads != l.reads_seen) { l.reads_seen = reads; l.read_at = now; }
        if (writes != l.writes_seen) { l.writes_seen = writes; l.written_at = now; }
        const bool mic_used = l.read_at != steady::time_point{} && now - l.read_at < in_use_for;
        const bool ear_used = pio->voice.headset && l.written_at != steady::time_point{} && now - l.written_at < in_use_for;
        if (!mic_used) close_mic(l.mic, label, "the game read no microphone audio for 2 s");
        if (!ear_used) close(l.ear);
        if (l.mic) l.mic->voice_rate.store(rate, std::memory_order_relaxed);
        if (l.ear) l.ear->voice_rate.store(rate, std::memory_order_relaxed);
        l.label = label;
        l.input_choice = input;
        l.output_choice = output;

        // A device that went away (unplugged) closes, to open again after a while, the system default standing
        // in for one asked for by name; a stand-in gives way as soon as the one asked for is back.
        if (l.mic && l.mic->lost.load()) {
            close_mic(l.mic, label, "the host device stopped (lost)");
            l.mic_retry = now + retry_after;
            d.listed = false;
        } else if (l.mic && d.wanted_back(*l.mic)) {
            close_mic(l.mic, label, "the input asked for by name is back");
        }
        if (l.ear && l.ear->lost.load()) {
            close(l.ear);
            l.ear_retry = now + retry_after;
            d.listed = false;
        }
        // A system default the system replaced with a device at another rate (a Bluetooth headset's 16 or 24 kHz
        // for a built-in 48 kHz) opens again at that rate: miniaudio would convert to the old one, and only the
        // resampler should.
        if (l.mic && l.mic->rerouted.load() && l.mic->device.capture.internalSampleRate != l.mic->device_rate) {
            char why[96];
            std::snprintf(why, sizeof why, "the system rerouted it to a device at %u Hz (opened at %u Hz)",
                          l.mic->device.capture.internalSampleRate, l.mic->device_rate);
            close_mic(l.mic, label, why);
        }
        if (l.ear && l.ear->rerouted.exchange(false) &&
            l.ear->device.playback.internalSampleRate != l.ear->device_rate)
            close(l.ear);

        // The microphone off: no input open, nothing pushed.
        if (!enabled) {
            close_mic(l.mic, label, "the microphone is off in Settings");
        } else if (mic_used && !l.mic && now >= l.mic_retry) {
            l.mic = d.open_capture(settings, input, rate, pio->voice.mic, &d.gate);
            if (l.mic)
                std::printf("\nVoice audio: %s's microphone: %s at %u Hz, to %u Hz", label.c_str(),
                            l.mic->input.c_str(), l.mic->device_rate, rate);
            l.mic_retry = l.mic ? steady::time_point{} : now + retry_after;
        }
        if (ear_used && !l.ear && now >= l.ear_retry) {
            l.ear = d.open_playback(output, rate, pio->voice.headset);
            if (l.ear)
                std::printf("\nVoice audio: %s's earpiece: %s at %u Hz, from %u Hz", label.c_str(),
                            output.empty() ? "the system default" : output.c_str(), l.ear->device_rate, rate);
            l.ear_retry = l.ear ? steady::time_point{} : now + retry_after;
        }
        if (l.mic) d.follow(settings, *l.mic);
    }

    // The settings' meter: its input opens while they show it, unless a voice device's capture of that input is
    // open already.
    if (d.monitor_asked && enabled) {
        const std::string input = d.resolve(d.monitor_choice);
        const bool served = !input.empty() && std::any_of(d.links.begin(), d.links.end(), [&](const voice_link &l) {
            return l.mic && l.mic->input == input;
        });
        if (d.monitor && d.monitor->lost.load()) {
            close(d.monitor);
            d.monitor_retry = now + retry_after;
            d.listed = false;
        }
        if (d.monitor && d.monitor->rerouted.load() &&
            d.monitor->device.capture.internalSampleRate != d.monitor->device_rate)
            close(d.monitor);
        if (served || (d.monitor && (d.monitor->choice != d.monitor_choice || d.wanted_back(*d.monitor))))
            close(d.monitor);
        if (!served && !d.monitor && now >= d.monitor_retry) {
            d.monitor = d.open_capture(settings, d.monitor_choice, 0, nullptr, nullptr);
            if (d.monitor)
                std::printf("\nVoice audio: the level meter's input: %s at %u Hz", d.monitor->input.c_str(),
                            d.monitor->device_rate);
            d.monitor_retry = d.monitor ? steady::time_point{} : now + retry_after;
        }
        if (d.monitor) d.follow(settings, *d.monitor);
    } else {
        close(d.monitor);
    }
    d.monitor_asked = false;

    const auto listening = [](const voice_link &l) { return l.mic != nullptr; };
    d.transmitting = open && std::any_of(d.links.begin(), d.links.end(), listening);
}

void voice_audio::release(std::span<physical_io_device *const> voices) {
    impl &d = *p;
    std::erase_if(d.links, [&](voice_link &l) {
        if (std::find(voices.begin(), voices.end(), l.pio) == voices.end()) return false;
        close(l.mic);
        close(l.ear);
        return true;
    });
    const auto listening = [](const voice_link &l) { return l.mic != nullptr; };
    if (!std::any_of(d.links.begin(), d.links.end(), listening)) d.transmitting = false;
}

bool voice_audio::transmitting() const { return p->transmitting; }

const std::vector<std::string> &voice_audio::inputs() {
    p->list(false);
    return p->input_names;
}
const std::vector<std::string> &voice_audio::outputs() {
    p->list(false);
    return p->output_names;
}
const std::string &voice_audio::default_input() {
    p->list(false);
    return p->default_in;
}
const std::string &voice_audio::default_output() {
    p->list(false);
    return p->default_out;
}
std::string voice_audio::resolve_input(const std::string &choice) { return p->resolve(choice); }

float voice_audio::meter(AppSettings &settings, const std::string &choice) {
    impl &d = *p;
    d.monitor_asked = true;
    d.monitor_choice = choice;
    if (!settings.get_mic_enabled()) return -1.0f;
    const std::string input = d.resolve(choice);
    for (const voice_link &l : d.links)
        if (l.mic && !input.empty() && l.mic->input == input) return l.mic->level.load(std::memory_order_relaxed);
    if (d.monitor && d.monitor->choice == choice) return d.monitor->level.load(std::memory_order_relaxed);
    return 0.0f;
}

const std::vector<std::string> &voice_audio::live_labels() const { return p->labels; }

bool voice_audio::has_earpiece(const std::string &label) const {
    return std::find(p->earpieces.begin(), p->earpieces.end(), label) != p->earpieces.end();
}

bool voice_audio::family_takes_voice(const core_family_description &family) {
    // Walked once a system: its machines' device types, and every device their ports take, for a voice interface.
    static std::vector<std::pair<const core_family_description *, bool>> known;
    for (const auto &[f, takes] : known)
        if (f == &family) return takes;
    const hardware_catalog &catalog = get_hardware_catalog();
    std::vector<const device_type_description *> seen, next;
    for (const core_mode_description &mode : family.modes)
        if (const device_type_description *root = catalog.find_device_type(mode.root_device_type_id))
            next.push_back(root);
    bool takes = false;
    while (!next.empty() && !takes) {
        const device_type_description *type = next.back();
        next.pop_back();
        if (std::find(seen.begin(), seen.end(), type) != seen.end()) continue;
        seen.push_back(type);
        for (const device_interface_description &io : type->interfaces) takes = takes || io.kind == HID_VOICE;
        for (const device_port_description &port : type->ports)
            for (const attachment_compatibility &fits : catalog.find_compatible_endpoints(port))
                if (fits.device) next.push_back(fits.device);
    }
    known.emplace_back(&family, takes);
    return takes;
}
