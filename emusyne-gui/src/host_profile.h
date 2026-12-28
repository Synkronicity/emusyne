#pragma once
// The host the frontend runs on, detected once: the facts its defaults and its audio follow.
#include "helpers/int.h"

enum class host_platform { windows, macos, gnu_linux, android, steam_deck };

struct host_profile {
    host_platform platform{}; // the OS; a Steam Deck is gnu_linux with steam_deck set
    // A Steam Deck by its firmware's names: Valve's Jupiter, LCD, or Galileo, OLED; Steam sets SteamDeck=1 on one.
    bool steam_deck{};
    bool xr{};                // the Android XR build: its output is the headset's
    // Run as a Flatpak (its sandbox has /.flatpak-info): settings stay in the app's own folder, as on Android.
    bool flatpak{};
    u32 physical_cores{};
    bool low_power{};         // two physical cores or fewer
    // The OS reports default-output changes (Windows' endpoint notifications, CoreAudio's listeners); elsewhere
    // the output is probed when a game's audio starts and when it is refreshed.
    bool audio_device_notifications{};
};
const host_profile &host();

bool host_is_steam_deck();
// The OS, or steam_deck: true on a Steam Deck (where gnu_linux is true as well).
bool host_is(host_platform platform);

// The default audio output's notifications, on where host().audio_device_notifications: each change to the
// output (another default device, its channels, a jack's headphones) adds one to the generation.
void watch_audio_output(bool on);
u32 audio_output_generation();

// The host's sleep, from the OS's notices (host_sleep.cpp): before it sleeps, `prepare` runs on the notice's
// thread, where it may wait a little (a second or so) for the machine to stop; host_asleep() is true from
// then until the wake, and host_sleeps() counts the sleeps. Watching starts once; false where the OS gives
// no notices (Android: its lifecycle events instead) or they could not be had.
bool watch_host_sleep(void (*prepare)(void *), void *opaque);
bool host_asleep();
u32 host_sleeps();
// A stand-in for a sleep of the host (a UI script's `sleep`): its notice now, its wake `seconds` after the machine has stopped.
// The host itself runs on, its clocks with it.
void stand_in_host_sleep(double seconds);
