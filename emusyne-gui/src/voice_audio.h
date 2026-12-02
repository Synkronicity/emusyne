#pragma once
// Host audio for the emulated voice peripherals (HID_VOICE: the Xbox Communicator's headset). The core owns each
// one's two mono rings at its sample rate. While it is connected and enabled this opens a host input for it, whose
// samples times the input's gain go into `mic`, and a host output that plays `headset` (silence when it runs dry);
// each is the device's own choice or the system default, which follows the system as its default changes. Host
// devices run at their own rates, clownresampler converting to and from the voice rate, which a game may change
// while they play. One gate serves every microphone ([audio_input]): off closes the inputs, push-to-talk passes
// silence until it is held. Each host input keeps its own gain, by its name. The core never touches a host device;
// this never touches the machine beyond the rings.

#include <memory>
#include <span>
#include <string>
#include <vector>
#include "helpers/int.h"

class AppSettings;
struct physical_io_device;
struct core_family_description;

class voice_audio {
public:
    static constexpr f32 min_gain_db = -20.0f, max_gain_db = 30.0f;

    voice_audio();
    ~voice_audio();
    voice_audio(const voice_audio &) = delete;
    voice_audio &operator=(const voice_audio &) = delete;

    // Each frame, on the UI thread: the running machine's voice devices (none without a machine) and whether Push
    // to talk is held. Host devices open for the live ones and close for the rest; the settings' meter's input
    // opens while they ask for it.
    void update(AppSettings &settings, std::span<physical_io_device *const> voices, bool push_to_talk_held);
    // Before these voice devices' machine changes its device tree or is destroyed: their host devices close now,
    // so no host callback touches their rings after.
    void release(std::span<physical_io_device *const> voices);

    // A microphone open for a voice device and passing its sound (not push-to-talk's silence): the recording dot.
    [[nodiscard]] bool transmitting() const;

    // The host's devices by name, in the system's order (listed again at most every two seconds while asked for),
    // and the one each system default is now ("" for none).
    const std::vector<std::string> &inputs();
    const std::vector<std::string> &outputs();
    const std::string &default_input();
    const std::string &default_output();
    // The input a choice stands for: the system default's device for "".
    std::string resolve_input(const std::string &choice);

    // The input the settings show the gain and level of: "" the system default, or a device's name. Both
    // interfaces share it; it is not kept.
    std::string selected_input;
    // The settings' level meter, asked for each frame it shows: `choice`'s level after its gain (a peak that falls
    // away over a few tenths of a second), 0..1. An input opens for it unless a voice device's own capture of that
    // input is open. -1 while the microphone is off: nothing opens.
    float meter(AppSettings &settings, const std::string &choice);

    // The labels of the voice devices live now, each once.
    [[nodiscard]] const std::vector<std::string> &live_labels() const;
    // Whether a live voice device has an earpiece (a karaoke microphone has none).
    [[nodiscard]] bool has_earpiece(const std::string &label) const;

    // A system whose machines can be fitted with a voice device.
    static bool family_takes_voice(const core_family_description &family);

private:
    struct impl;
    std::unique_ptr<impl> p;
};
