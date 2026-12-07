#pragma once

#include "helpers/int.h"
#include <memory>

// Windows Sonic for Headphones, Dolby Atmos for Headphones or DTS Headphone:X render a spatial
// output around the listener.
struct windows_sound_output {
    bool headphones{};      // endpoint form factor: headphones or headset
    bool spatial{};         // spatial_objects || mix_channels > 2 (legacy compat)
    bool spatial_objects{}; // ISpatialAudioClient active (Windows Sonic / Atmos / DTS:X)
    u32  mix_channels{2};   // IAudioClient::GetMixFormat()->nChannels
};
windows_sound_output probe_windows_sound_output();
// Windows' Sound settings, where each output's Spatial sound is.
void open_windows_sound_settings();

class windows_spatial_sink {
public:
    using mix_callback_fn = void (*)(void *user_data, f32 *interleaved_ac3_6ch, u32 frames, u32 sample_rate);
    windows_spatial_sink();
    ~windows_spatial_sink();
    windows_spatial_sink(const windows_spatial_sink &) = delete;
    windows_spatial_sink &operator=(const windows_spatial_sink &) = delete;

    // Opens the default render endpoint's ISpatialAudioObjectRenderStream on the worker thread
    // and determines the exact stream sample rate before playback starts.
    bool open(u32 preferred_rate);
    // Starts the spatial render loop invoking cb(user_data, buf_6ch, frames, rate) per period.
    bool start(mix_callback_fn cb, void *user_data);
    void stop();
    bool running() const noexcept;
    // Stopped for its device: the default output changed, or the stream's resources went.
    bool invalidated() const noexcept;
    // Stopped by itself otherwise (a failed start or update), or its open hung: not worth opening again.
    bool failed() const noexcept;
    u32  sample_rate() const noexcept;
private:
    struct impl;
    std::shared_ptr<impl> p; // the worker holds it too: an open that hangs leaves it to the worker
};
