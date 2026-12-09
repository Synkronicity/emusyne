#include "xbox_communicator.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include "helpers/report_unmodelled.h"

namespace XBOX::USB {
namespace {
// As the Communicator gives them: USB 1.1, an 8-byte control pipe, release 1.58, no strings.
constexpr u8 device_descriptor[18]{
    18, 1, 0x10, 0x01,
    0, 0, 0, 8,
    0x5e, 0x04, 0x83, 0x02, 0x58, 0x01, // Microsoft, Xbox Communicator 0283h, 1.58
    0, 0, 0, 1};
// One configuration, bus powered, 100 mA: the headphone's interface and its isochronous OUT endpoint, then the
// microphone's and its isochronous IN endpoint, 48 bytes every frame, in the audio class's 9-byte form.
constexpr u8 configuration_descriptor[45]{
    9, 2, 45, 0, 2, 1, 0, 0x80, 50,
    9, 4, 0, 0, 1, 0x78, 0, 0, 0,
    9, 5, 0x04, 0x05, 48, 0, 1, 0, 0,
    9, 4, 1, 0, 1, 0x78, 0, 0, 0,
    9, 5, 0x85, 0x05, 48, 0, 1, 0, 0};
constexpr u32 rates[5]{8000, 11025, 16000, 22050, 24000};
// The karaoke microphone module, as its descriptors read: USB 1.1, an 8-byte control pipe, release 1.00, a maker
// and product string; one interface of class 79h, subclass 1, its isochronous IN endpoint 81h, 96 bytes a frame.
constexpr u8 karaoke_device_descriptor[18]{
    18, 1, 0x10, 0x01,
    0, 0, 0, 8,
    0x5e, 0x04, 0x01, 0x05, 0x00, 0x01, // Microsoft, karaoke microphone 0501h, 1.00
    1, 2, 0, 1};
constexpr u8 karaoke_configuration_descriptor[27]{
    9, 2, 27, 0, 1, 1, 0, 0x80, 50,
    9, 4, 0, 0, 1, 0x79, 0x01, 0, 0,
    9, 5, 0x81, 0x05, 96, 0, 1, 0, 0};
constexpr u8 language_ids[4]{4, 3, 0x09, 0x04}; // US English
// UTF-16LE strings: "Licensed 3PP Vendor", "Karaoke Microphone Module".
template <size_t N> constexpr std::array<u8, 2 + 2 * (N - 1)> usb_string(const char (&text)[N]) {
    std::array<u8, 2 + 2 * (N - 1)> out{};
    out[0] = static_cast<u8>(out.size());
    out[1] = 3;
    for (size_t n = 0; n + 1 < N; ++n) out[2 + 2 * n] = static_cast<u8>(text[n]);
    return out;
}
constexpr auto karaoke_maker = usb_string("Licensed 3PP Vendor");
constexpr auto karaoke_product = usb_string("Karaoke Microphone Module");
// Below this a sample counts as silence when the microphone catches up.
constexpr f32 silence_level = 1.0f / 256.0f;
}

communicator::communicator(u32 instance, variant k) : kind(k) {
    mic.init(ring_samples);
    headset.init(ring_samples);
    voice.init(HID_VOICE, false, false, true, true);
    voice.id = instance;
    voice.voice.mic = &mic;
    voice.voice.headset = kind == variant::karaoke ? nullptr : &headset;
    rate_hz = kind == variant::karaoke ? 48000 : 16000;
    voice.voice.sample_rate = rate_hz;
    std::snprintf(voice.voice.label, sizeof voice.voice.label, kind == variant::karaoke ? "Xbox Karaoke Microphone" :
                                                                                         "Xbox Communicator");
}

u32 communicator::rate() const { return rate_hz; }

u32 communicator::packet_samples() const {
    // A 1 ms frame's samples; 11.025 and 22.05 kHz add one every 40th and 20th frame.
    const u32 base = rate_hz / 1000, every = rate_hz == 11025 ? 40 : rate_hz == 22050 ? 20 : 0;
    return base + (every && frame_count % every == 0 ? 1 : 0);
}

void communicator::set_rate(u8 index) {
    if (index <= 4) set_rate_hz(rates[index]);
}

void communicator::set_rate_hz(u32 hz) {
    rate_hz = hz;
    voice.voice.sample_rate = hz;
    backlog.clear();
    earpiece.clear();
    mic.clear();
    host_chunk = 0;
}

void communicator::bus_reset() {
    device::bus_reset();
    set_rate_hz(kind == variant::karaoke ? 48000 : 16000);
    agc = false;
    frame_count = 0;
}

bool communicator::configure(u8 value) { return value <= 1; }

void communicator::start_of_frame() { ++frame_count; }

std::span<const u8> communicator::descriptor(u8 type, u8 index) const {
    if (kind == variant::karaoke) {
        if (type == 1) return karaoke_device_descriptor;
        if (type == 2) return karaoke_configuration_descriptor;
        if (type == 3) {
            if (index == 0) return language_ids;
            if (index == 1) return karaoke_maker;
            if (index == 2) return karaoke_product;
        }
        return {};
    }
    if (type == 1) return device_descriptor;
    if (type == 2) return configuration_descriptor;
    return {};
}

// SET_FEATURE (03h), vendor, to an interface: wIndex 0 the sample rate (wValue 100h | its index), wIndex 1 the
// microphone's AGC (wValue 1 on, 0 off). The index is the feature, not the interface, so either takes both.
// The karaoke module takes the rate request past the Communicator's five indices: Karaoke Revolution opens it with
// index 7, the 48 kHz its endpoint is sized for (96-byte packets; RESEARCH F2, F3). Indices 5 and 6 are not known.
// Its other requests are not documented: a zero-length class or vendor request it does not know is acknowledged and
// reported once, by its type, request, value and index (RESEARCH F4).
bool communicator::request(const ::USB::setup_packet &s, std::span<const u8>, std::vector<u8> &) {
    const bool set_feature = s.request_type == 0x41 && s.request == 0x03;
    if (set_feature && s.index == 0 && (s.value & 0xff00) == 0x0100) {
        const u8 index = static_cast<u8>(s.value);
        if (index <= 4) {
            set_rate(index);
            return true;
        }
        if (kind != variant::karaoke) return false;
        if (index == 7) set_rate_hz(48000);
        else report_unmodelled("xbox-karaoke-mic", "rate index (the rate it runs at kept)", index);
        return true;
    }
    if (set_feature && s.index == 1) {
        agc = s.value & 1;
        return true;
    }
    if (kind != variant::karaoke || (s.request_type & 0x80) || s.length || !(s.request_type & 0x60)) return false;
    report_unmodelled("xbox-karaoke-mic", "request (type<<56 | request<<48 | value<<32 | index)",
                      static_cast<u64>(s.request_type) << 56 | static_cast<u64>(s.request) << 48 |
                          static_cast<u64>(s.value) << 32 | s.index);
    return true;
}

void communicator::take_from_host() {
    const u32 waiting = mic.available();
    host_chunk = std::max(waiting, host_chunk - (host_chunk >> 8));
    if (!waiting) return;
    const size_t at = backlog.size();
    backlog.resize(at + waiting);
    backlog.resize(at + mic.pop(backlog.data() + at, waiting));
}

// More microphone samples waiting than `keep`: silent stretches longer than 1 ms shrink to 1 ms first, the oldest
// first; then, if `drop_voiced`, the oldest samples go until `keep` are left.
void communicator::catch_up(u32 keep, bool drop_voiced) {
    if (backlog.size() <= keep) return;
    size_t excess = backlog.size() - keep;
    const size_t run_limit = std::max<u32>(1, rate() / 1000);
    std::vector<f32> kept;
    kept.reserve(backlog.size());
    size_t run = 0;
    for (const f32 sample : backlog) {
        run = std::fabs(sample) < silence_level ? run + 1 : 0;
        if (run > run_limit && excess) { --excess; continue; }
        kept.push_back(sample);
    }
    backlog.swap(kept);
    if (drop_voiced && backlog.size() > keep) backlog.erase(backlog.begin(), backlog.end() - keep);
}

// The frame's start. Fixed timing: the microphone's samples since the last frame come over from the host, then
// a backlog over two frames' worth drops silence to catch up (voiced samples go only past a quarter second); the
// earpiece's frame goes to the host. Host timing takes samples packet by packet instead.
void communicator::frame_boundary(bool by_frame) {
    frame_by_frame = by_frame;
    if (!by_frame) return;
    take_from_host();
    const u32 two_frames = rate() / 30, cap = rate() / 4;
    catch_up(two_frames, false);
    if (backlog.size() > cap) catch_up(two_frames, true);
    if (!earpiece.empty()) {
        headset.push(earpiece.data(), static_cast<u32>(earpiece.size()));
        earpiece.clear();
    }
}

// The microphone's packet for this frame: the frame's count of samples, 16-bit little-endian; silence where the
// host has delivered none. Host timing keeps at most 3 ms waiting, or twice the host's chunk, dropping silence
// first.
::USB::handshake communicator::data_in(u8 endpoint, std::span<u8> data, u32 &count) {
    if (endpoint != (kind == variant::karaoke ? 1 : 5)) return ::USB::handshake::stall;
    // The karaoke module follows the packets the host asks for: a size that is no frame of the rate it runs at
    // names the rate the title opened it at (a whole number of samples a millisecond).
    if (const u32 asked = static_cast<u32>(data.size() / 2);
        kind == variant::karaoke && asked && (asked + 1 < packet_samples() || asked > packet_samples() + 1)) {
        report_unmodelled("xbox-karaoke-mic", "rate taken from the host's packet size (Hz)", data.size() / 2 * 1000);
        set_rate_hz(static_cast<u32>(data.size() / 2 * 1000));
    }
    const u32 samples = std::min<u32>(packet_samples(), static_cast<u32>(data.size() / 2));
    if (!frame_by_frame) {
        take_from_host();
        catch_up(samples + std::max(rate() * 3 / 1000, 2 * host_chunk), true);
    }
    std::atomic_ref<u32>(voice.voice.mic_reads).store(voice.voice.mic_reads + 1, std::memory_order_relaxed);
    const u32 have = std::min<u32>(samples, static_cast<u32>(backlog.size()));
    for (u32 n = 0; n < samples; ++n) {
        const f32 sample = n < have ? std::clamp(backlog[n], -1.0f, 1.0f) : 0.0f;
        const i16 value = static_cast<i16>(std::lrint(sample * 32767.0f));
        data[2 * n] = static_cast<u8>(value);
        data[2 * n + 1] = static_cast<u8>(static_cast<u16>(value) >> 8);
    }
    backlog.erase(backlog.begin(), backlog.begin() + have);
    count = samples * 2;
    return ::USB::handshake::ack;
}

// The earpiece's packet: 16-bit little-endian samples for the host's output.
::USB::handshake communicator::data_out(u8 endpoint, std::span<const u8> data) {
    if (endpoint != 4 || kind == variant::karaoke) return ::USB::handshake::stall;
    const u32 samples = static_cast<u32>(data.size() / 2);
    f32 converted[512];
    const u32 n = std::min<u32>(samples, 512);
    for (u32 k = 0; k < n; ++k)
        converted[k] = static_cast<f32>(static_cast<i16>(data[2 * k] | data[2 * k + 1] << 8)) / 32768.0f;
    if (frame_by_frame) earpiece.insert(earpiece.end(), converted, converted + n);
    else headset.push(converted, n);
    std::atomic_ref<u32>(voice.voice.earpiece_writes).store(voice.voice.earpiece_writes + 1, std::memory_order_relaxed);
    return ::USB::handshake::ack;
}

namespace DEVICE {
void *create_communicator(void *, device_instance_id instance_id) {
    return new communicator(static_cast<u32>(instance_id));
}

void *create_karaoke_microphone(void *, device_instance_id instance_id) {
    return new communicator(static_cast<u32>(instance_id), communicator::variant::karaoke);
}

void release_communicator(void *, void *device) {
    delete static_cast<communicator *>(device);
}

void power_on_communicator(void *device) {
    auto &unit = *static_cast<communicator *>(device);
    unit.voice.enabled = unit.voice.connected;
}

void power_off_communicator(void *device) {
    auto &unit = *static_cast<communicator *>(device);
    unit.bus_reset();
    unit.voice.enabled = false;
}

attachment_endpoint_binding bind_communicator_endpoint(void *device) {
    return {.object = device, .operations = &communicator_operations};
}

void *bind_communicator_voice(void *device) {
    return &static_cast<communicator *>(device)->voice;
}
}
}
