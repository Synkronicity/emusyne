#include "host_profile.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include "helpers/work_pool.h"
#if defined(__linux__) && !defined(__ANDROID__)
#include <unistd.h>
#endif

namespace {
bool detect_steam_deck()
{
    if (const char *steam = std::getenv("SteamDeck"); steam && !std::strcmp(steam, "1")) return true;
#if defined(__linux__)
    std::ifstream vendor("/sys/class/dmi/id/sys_vendor"), product("/sys/class/dmi/id/product_name");
    std::string vendor_name, product_name;
    std::getline(vendor, vendor_name);
    std::getline(product, product_name);
    return vendor_name == "Valve" && (product_name == "Jupiter" || product_name == "Galileo");
#else
    return false;
#endif
}

host_profile detect_host()
{
    host_profile h{};
#if defined(_WIN32)
    h.platform = host_platform::windows;
#elif defined(__APPLE__)
    h.platform = host_platform::macos;
#elif defined(__ANDROID__)
    h.platform = host_platform::android;
#else
    h.platform = host_platform::gnu_linux;
#endif
    h.steam_deck = detect_steam_deck();
#if defined(EMUSYNE_XR)
    h.xr = true;
#endif
#if defined(__linux__) && !defined(__ANDROID__)
    h.flatpak = access("/.flatpak-info", F_OK) == 0;
#endif
    h.physical_cores = static_cast<u32>(std::max(WorkPool::physical_cores(), 1));
    h.low_power = h.physical_cores <= 2;
    h.audio_device_notifications = h.platform == host_platform::windows || h.platform == host_platform::macos;
    return h;
}
} // namespace

const host_profile &host()
{
    static const host_profile profile = detect_host();
    return profile;
}

bool host_is_steam_deck() { return host().steam_deck; }

bool host_is(host_platform platform)
{
    if (platform == host_platform::steam_deck) return host().steam_deck;
    return host().platform == platform;
}

#if !defined(_WIN32) && !defined(__APPLE__)
// No notifications here (host().audio_device_notifications): the generation stays where it is.
void watch_audio_output(bool) {}
u32 audio_output_generation() { return 0; }
#endif
