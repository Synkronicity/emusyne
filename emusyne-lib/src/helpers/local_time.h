#pragma once
#include <cstdint>
#include <ctime>

inline bool local_utc_offset(std::time_t time, int64_t &offset) {
    std::tm local{};
#if defined(_WIN32)
    if (localtime_s(&local, &time)) return false;
    // _mkgmtime reads the local calendar fields as UTC.
    offset = static_cast<int64_t>(_mkgmtime(&local)) - static_cast<int64_t>(time);
#else
    if (!localtime_r(&time, &local)) return false;
    offset = local.tm_gmtoff;
#endif
    return true;
}
