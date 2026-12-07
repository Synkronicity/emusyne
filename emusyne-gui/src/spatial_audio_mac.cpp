#include "spatial_audio_mac.h"
#include "host_profile.h"

#if defined(__APPLE__)
#include <AudioToolbox/AudioToolbox.h>
#include <CoreAudio/CoreAudio.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {
OSStatus supply(void *context, AudioUnitRenderActionFlags *, const AudioTimeStamp *, UInt32, UInt32 frames,
                AudioBufferList *data) {
    auto &self = *static_cast<spatial_renderer *>(context);
    if (!self.source || data->mNumberBuffers != 6) return -1;
    for (UInt32 c = 0; c < 6; c++) {
        data->mBuffers[c].mDataByteSize = frames * sizeof(f32);
        std::memcpy(data->mBuffers[c].mData, self.source[c], frames * sizeof(f32));
    }
    return noErr;
}

AudioStreamBasicDescription float_format(f64 rate, UInt32 channels) {
    AudioStreamBasicDescription f{};
    f.mSampleRate = rate;
    f.mFormatID = kAudioFormatLinearPCM;
    f.mFormatFlags = kAudioFormatFlagIsFloat | kAudioFormatFlagIsPacked | kAudioFormatFlagIsNonInterleaved;
    f.mBitsPerChannel = 32;
    f.mChannelsPerFrame = channels;
    f.mFramesPerPacket = 1;
    f.mBytesPerFrame = f.mBytesPerPacket = sizeof(f32); // per buffer: non-interleaved
    return f;
}

bool set(AudioUnit unit, AudioUnitPropertyID id, AudioUnitScope scope, UInt32 element, const void *value, UInt32 size,
         const char *what) {
    const OSStatus status = AudioUnitSetProperty(unit, id, scope, element, value, size);
    if (status != noErr) std::fprintf(stderr, "[spatial] %s failed (%d)\n", what, static_cast<i32>(status));
    return status == noErr;
}

// The listener's own HRTF on headphones where the system has one for them; it falls back to the
// generic one.
bool configure_output(AudioUnit au, spatial_renderer::output kind, bool tracking) {
    const UInt32 output_type = static_cast<UInt32>(kind);
    if (!set(au, kAudioUnitProperty_SpatialMixerOutputType, kAudioUnitScope_Global, 0, &output_type, sizeof output_type,
             "output type"))
        return false;
    // The mixer's own head tracking: macOS's, from the headphones' sensors.
    if (__builtin_available(macOS 12.3, *)) {
        const UInt32 on = tracking && kind == spatial_renderer::output::headphones;
        set(au, kAudioUnitProperty_SpatialMixerEnableHeadTracking, kAudioUnitScope_Global, 0, &on, sizeof on,
            on ? "mixer head tracking on" : "mixer head tracking off");
    }
    if (kind == spatial_renderer::output::headphones) {
        if (__builtin_available(macOS 13.0, *)) {
            const UInt32 personalized = kSpatialMixerPersonalizedHRTFMode_Auto;
            set(au, kAudioUnitProperty_SpatialMixerPersonalizedHRTFMode, kAudioUnitScope_Global, 0, &personalized,
                sizeof personalized, "personalized HRTF");
        }
    }
    return true;
}

const char *output_name(spatial_renderer::output kind) {
    return kind == spatial_renderer::output::headphones       ? "headphones"
           : kind == spatial_renderer::output::built_in_speakers ? "built-in speakers"
                                                                 : "speakers";
}

// AirPods connecting: the default device changing. Headphones into the Mac's jack: the device's
// data source changing. Its channels: the device's stream configuration changing.
std::atomic<u32> g_default_output{0};
std::atomic<u32> g_output_generation{0};

std::atomic<bool> g_mixer_tracking{false};

std::atomic<u64> g_head{0};
u64 pack_head_angle(f32 degrees) {
    const f32 d = degrees > 180.0f ? 180.0f : degrees < -180.0f ? -180.0f : degrees;
    return static_cast<u64>(static_cast<u16>(static_cast<i16>(std::lrint(d * 100.0f))));
}

f32 unpack_head_angle(u64 word, u32 shift) { return static_cast<i16>(static_cast<u16>(word >> shift)) / 100.0f; }
std::mutex g_watch_lock;
AudioDeviceID g_watched = kAudioObjectUnknown;
OSStatus default_output_changed(AudioObjectID, UInt32, const AudioObjectPropertyAddress *, void *);
void rewatch() {
    AudioObjectPropertyAddress where{kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
    AudioDeviceID device = kAudioObjectUnknown;
    UInt32 size = sizeof device;
    AudioObjectGetPropertyData(kAudioObjectSystemObject, &where, 0, nullptr, &size, &device);
    const AudioObjectPropertyAddress device_properties[]{
        {kAudioDevicePropertyDataSource, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain},
        {kAudioDevicePropertyStreamConfiguration, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain},
    };
    if (device != g_watched) {
        for (const AudioObjectPropertyAddress &property : device_properties) {
            if (g_watched != kAudioObjectUnknown)
                AudioObjectRemovePropertyListener(g_watched, &property, default_output_changed, nullptr);
            if (device != kAudioObjectUnknown && AudioObjectHasProperty(device, &property))
                AudioObjectAddPropertyListener(device, &property, default_output_changed, nullptr);
        }
        g_watched = device;
    }
    const auto kind = spatial_renderer::default_output();
    const u32 before = g_default_output.exchange(static_cast<u32>(kind));
    if (before && before != static_cast<u32>(kind)) std::printf("\n[spatial] the output is now %s", output_name(kind));
}

OSStatus default_output_changed(AudioObjectID, UInt32, const AudioObjectPropertyAddress *, void *) {
    std::lock_guard lock(g_watch_lock);
    rewatch();
    g_output_generation.fetch_add(1, std::memory_order_release);
    return noErr;
}

// One set of listeners for the process, shared by the spatial renderer and the output's probe: CoreAudio calls
// them on its own thread, so they are never removed under a call in flight.
void watch_default_output() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::lock_guard lock(g_watch_lock);
        const AudioObjectPropertyAddress where{kAudioHardwarePropertyDefaultOutputDevice,
                                               kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
        AudioObjectAddPropertyListener(kAudioObjectSystemObject, &where, default_output_changed, nullptr);
        rewatch();
    });
}
}

void watch_audio_output(bool on) {
    if (on) watch_default_output();
}

u32 audio_output_generation() { return g_output_generation.load(std::memory_order_acquire); }

spatial_renderer::output spatial_renderer::default_output() {
    AudioObjectPropertyAddress where{kAudioHardwarePropertyDefaultOutputDevice, kAudioObjectPropertyScopeGlobal,
                                     kAudioObjectPropertyElementMain};
    AudioDeviceID device = kAudioObjectUnknown;
    UInt32 size = sizeof device;
    if (AudioObjectGetPropertyData(kAudioObjectSystemObject, &where, 0, nullptr, &size, &device) != noErr ||
        device == kAudioObjectUnknown)
        return output::headphones;
    UInt32 transport = 0;
    size = sizeof transport;
    where = {kAudioDevicePropertyTransportType, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioObjectGetPropertyData(device, &where, 0, nullptr, &size, &transport);
    if (transport == kAudioDeviceTransportTypeBluetooth || transport == kAudioDeviceTransportTypeBluetoothLE)
        return output::headphones;
    if (transport == kAudioDeviceTransportTypeBuiltIn) {
        UInt32 source = 0;
        size = sizeof source;
        where = {kAudioDevicePropertyDataSource, kAudioDevicePropertyScopeOutput, kAudioObjectPropertyElementMain};
        if (AudioObjectGetPropertyData(device, &where, 0, nullptr, &size, &source) == noErr && source == 'hdpn')
            return output::headphones;
        return output::built_in_speakers;
    }
    return output::external_speakers;
}

void spatial_renderer::set_mixer_head_tracking(bool on) { g_mixer_tracking.store(on, std::memory_order_relaxed); }
bool spatial_renderer::mixer_head_tracking() { return g_mixer_tracking.load(std::memory_order_relaxed); }

bool spatial_renderer::mixer_tracking_active() const {
    if (!unit) return false;
    if (__builtin_available(macOS 12.3, *)) {
        UInt32 on = 0, size = sizeof on;
        return AudioUnitGetProperty(static_cast<AudioUnit>(unit), kAudioUnitProperty_SpatialMixerEnableHeadTracking,
                                    kAudioUnitScope_Global, 0, &on, &size) == noErr && on;
    }
    return false;
}

spatial_renderer::output spatial_renderer::followed_output() {
    const u32 kind = g_default_output.load(std::memory_order_relaxed);
    return kind ? static_cast<output>(kind) : default_output();
}

bool spatial_renderer::init(f64 rate, u32 max_frames, output kind) {
    destroy();
    AudioComponentDescription description{kAudioUnitType_Mixer, kAudioUnitSubType_SpatialMixer,
                                          kAudioUnitManufacturer_Apple, 0, 0};
    AudioComponent component = AudioComponentFindNext(nullptr, &description);
    AudioUnit au = nullptr;
    if (!component || AudioComponentInstanceNew(component, &au) != noErr || !au) {
        std::fprintf(stderr, "[spatial] no spatial mixer on this system\n");
        return false;
    }
    unit = au;
    limit = max_frames;
    const UInt32 one = 1, frames = max_frames;
    const AudioStreamBasicDescription in = float_format(rate, 6), out = float_format(rate, 2);
    AudioChannelLayout bed{}, stereo{};
    bed.mChannelLayoutTag = kAudioChannelLayoutTag_MPEG_5_1_C; // L C R Ls Rs LFE: the Xbox's ring order
    stereo.mChannelLayoutTag = kAudioChannelLayoutTag_Stereo;
    // The bed: each channel placed around the listener as its layout says, far field.
    const UInt32 algorithm = kSpatializationAlgorithm_UseOutputType, mode = kSpatialMixerSourceMode_AmbienceBed;
    AURenderCallbackStruct callback{supply, this};
    bool ok = set(au, kAudioUnitProperty_ElementCount, kAudioUnitScope_Input, 0, &one, sizeof one, "input count") &&
              set(au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Input, 0, &in, sizeof in, "input format") &&
              set(au, kAudioUnitProperty_AudioChannelLayout, kAudioUnitScope_Input, 0, &bed, sizeof bed, "input layout") &&
              set(au, kAudioUnitProperty_SpatializationAlgorithm, kAudioUnitScope_Input, 0, &algorithm,
                  sizeof algorithm, "algorithm") &&
              set(au, kAudioUnitProperty_SpatialMixerSourceMode, kAudioUnitScope_Input, 0, &mode, sizeof mode,
                  "source mode") &&
              set(au, kAudioUnitProperty_StreamFormat, kAudioUnitScope_Output, 0, &out, sizeof out, "output format") &&
              set(au, kAudioUnitProperty_AudioChannelLayout, kAudioUnitScope_Output, 0, &stereo, sizeof stereo,
                  "output layout") &&
              configure_output(au, kind, mixer_tracking = mixer_head_tracking()) &&
              set(au, kAudioUnitProperty_MaximumFramesPerSlice, kAudioUnitScope_Global, 0, &frames, sizeof frames,
                  "frames per slice") &&
              set(au, kAudioUnitProperty_SetRenderCallback, kAudioUnitScope_Input, 0, &callback, sizeof callback,
                  "render callback");
    current = kind;
    if (!ok || AudioUnitInitialize(au) != noErr) {
        std::fprintf(stderr, "[spatial] the spatial mixer did not start\n");
        destroy();
        return false;
    }
    Float64 seconds = 0;
    UInt32 size = sizeof seconds;
    if (AudioUnitGetProperty(au, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &seconds, &size) == noErr)
        latency_s = seconds;
    sample_time = 0;
    return true;
}

void spatial_renderer::destroy() {
    if (!unit) return;
    auto au = static_cast<AudioUnit>(unit);
    AudioUnitUninitialize(au);
    AudioComponentInstanceDispose(au);
    unit = nullptr;
}

bool spatial_renderer::set_output(output kind) {
    if (!unit) return false;
    auto au = static_cast<AudioUnit>(unit);
    // The mixer takes a new output type live, but one switched back to headphones keeps
    // rendering for speakers, both ears level, until it restarts.
    current = kind;
    applied_head = ~0ull;
    mixer_tracking = mixer_head_tracking();
    AudioUnitUninitialize(au);
    if (!configure_output(au, kind, mixer_tracking) || AudioUnitInitialize(au) != noErr) {
        std::fprintf(stderr, "[spatial] the spatial mixer did not restart for %s\n", output_name(kind));
        destroy();
        return false;
    }
    Float64 seconds = 0;
    UInt32 size = sizeof seconds;
    if (AudioUnitGetProperty(au, kAudioUnitProperty_Latency, kAudioUnitScope_Global, 0, &seconds, &size) == noErr)
        latency_s = seconds;
    return true;
}

void spatial_renderer::follow_default_output() {
    watch_default_output();
    following = true;
}

void spatial_renderer::publish_head(bool tracked, f32 yaw, f32 pitch, f32 roll) {
    g_head.store(tracked ? (1ull << 63) | pack_head_angle(yaw) | pack_head_angle(pitch) << 16 |
                               pack_head_angle(roll) << 32
                         : 0,
                 std::memory_order_relaxed);
}

void spatial_renderer::set_head(f32 yaw, f32 pitch, f32 roll) {
    if (!unit) return;
    auto au = static_cast<AudioUnit>(unit);
    AudioUnitSetParameter(au, kSpatialMixerParam_HeadYaw, kAudioUnitScope_Global, 0, yaw, 0);
    AudioUnitSetParameter(au, kSpatialMixerParam_HeadPitch, kAudioUnitScope_Global, 0, pitch, 0);
    AudioUnitSetParameter(au, kSpatialMixerParam_HeadRoll, kAudioUnitScope_Global, 0, roll, 0);
}

bool spatial_renderer::render(const f32 *const in[6], f32 *left, f32 *right, u32 frames) {
    if (following) {
        const u32 kind = g_default_output.load(std::memory_order_relaxed);
        if (kind && kind != static_cast<u32>(current) && !set_output(static_cast<output>(kind))) return false;
    }
    if (unit && mixer_head_tracking() != mixer_tracking && !set_output(current)) return false;
    if (!unit || frames > limit) return false;
    if (following_head) {
        const u64 head = current == output::headphones && !mixer_tracking ? g_head.load(std::memory_order_relaxed) : 0;
        if (head != applied_head) {
            applied_head = head;
            set_head(unpack_head_angle(head, 0), unpack_head_angle(head, 16), unpack_head_angle(head, 32));
        }
    }
    source = in;
    struct { AudioBufferList list; AudioBuffer second; } buffers{};
    buffers.list.mNumberBuffers = 2;
    buffers.list.mBuffers[0] = {1, frames * static_cast<UInt32>(sizeof(f32)), left};
    buffers.second = {1, frames * static_cast<UInt32>(sizeof(f32)), right};
    AudioTimeStamp stamp{};
    stamp.mFlags = kAudioTimeStampSampleTimeValid;
    stamp.mSampleTime = sample_time;
    AudioUnitRenderActionFlags flags = 0;
    const OSStatus status = AudioUnitRender(static_cast<AudioUnit>(unit), &flags, &stamp, 0, frames, &buffers.list);
    sample_time += frames;
    source = nullptr;
    if (status != noErr) {
        std::memset(left, 0, frames * sizeof(f32));
        std::memset(right, 0, frames * sizeof(f32));
        return false;
    }
    return true;
}
#else
spatial_renderer::output spatial_renderer::default_output() { return output::headphones; }
spatial_renderer::output spatial_renderer::followed_output() { return output::headphones; }
bool spatial_renderer::init(f64, u32, output) { return false; }
void spatial_renderer::destroy() {}
bool spatial_renderer::set_output(output) { return false; }
void spatial_renderer::set_mixer_head_tracking(bool) {}
bool spatial_renderer::mixer_head_tracking() { return false; }
bool spatial_renderer::mixer_tracking_active() const { return false; }
void spatial_renderer::publish_head(bool, f32, f32, f32) {}
void spatial_renderer::follow_default_output() {}
void spatial_renderer::set_head(f32, f32, f32) {}
bool spatial_renderer::render(const f32 *const *, f32 *, f32 *, u32) { return false; }
#endif
