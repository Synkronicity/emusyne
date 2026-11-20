#pragma once

// Windows Sonic for Headphones, Dolby Atmos for Headphones or DTS Headphone:X render a 7.1 output
// around the listener.
struct windows_sound_output {
    bool headphones{}; // the endpoint's form factor: headphones or a headset
    bool spatial{};
};
windows_sound_output probe_windows_sound_output();
// Windows' Sound settings, where each output's Spatial sound is.
void open_windows_sound_settings();
