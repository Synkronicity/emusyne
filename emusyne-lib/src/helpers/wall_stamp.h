#pragma once

#include <chrono>
#include <cstdio>
#include <ctime>

// The wall clock's local time of day as HH:MM:SS.mmm, for a log line to set beside a recording.
//
// Safe inside the 360's VM (its frame loop and guest threads run at EL1): the time-zone code
// (localtime_r) reads pages the VM cannot map, so the offset from UTC is taken once, as the program
// starts (outside it), and each stamp only reads the clock (the commpage, mapped). A change of
// daylight saving time while running is not followed.
namespace wall_stamp_detail {
inline long utc_offset_seconds() {
    const std::time_t t = std::time(nullptr);
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &t);
    std::tm utc{};
    gmtime_s(&utc, &t);
    return static_cast<long>(std::difftime(std::mktime(&local), std::mktime(&utc)));
#else
    localtime_r(&t, &local);
    return local.tm_gmtoff;
#endif
}
inline const long utc_offset = utc_offset_seconds();
} // namespace wall_stamp_detail

inline void wall_stamp(char (&out)[16]) {
    const long long ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() +
                         static_cast<long long>(wall_stamp_detail::utc_offset) * 1000;
    const long long day_ms = ((ms % 86'400'000) + 86'400'000) % 86'400'000;
    std::snprintf(out, sizeof out, "%02d:%02d:%02d.%03d", static_cast<int>(day_ms / 3'600'000), static_cast<int>(day_ms / 60'000 % 60),
                  static_cast<int>(day_ms / 1000 % 60), static_cast<int>(day_ms % 1000));
}
