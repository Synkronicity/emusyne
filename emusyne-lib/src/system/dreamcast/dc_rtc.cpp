#include <ctime>

#include "dc_bus.h"

namespace DREAMCAST {

static i64 dc_days_from_civil(i32 y, u32 m, u32 d) {
    y -= m <= 2;
    i32 era = (y >= 0 ? y : y - 399) / 400;
    u32 yoe = static_cast<u32>(y - era * 400);
    u32 doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return static_cast<i64>(era) * 146097 + static_cast<i64>(doe) - 719468;
}

static void dc_civil_from_days(i64 z, i32 &y, u32 &m, u32 &d) {
    z += 719468;
    i64 era = (z >= 0 ? z : z - 146096) / 146097;
    u32 doe = static_cast<u32>(z - era * 146097);
    u32 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<i32>(yoe) + static_cast<i32>(era) * 400;
    u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    u32 mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp + (mp < 10 ? 3 : -9);
    y += (m <= 2);
}

static u32 dc_seconds_since_1950(const rtc_datetime &t) {
    i64 days = dc_days_from_civil(t.year, t.month, t.day) - dc_days_from_civil(1950, 1, 1);
    return static_cast<u32>(days * 86400 + static_cast<i64>(t.hour) * 3600 + static_cast<i64>(t.minute) * 60 + t.second);
}

rtc_datetime RTC::seed_datetime() {
    JSM_RTC &pio = bus->pios.rtc.rtc;
    if (pio.wall_valid) return pio.source == RTC_SOURCE_USER ? pio.user : pio.wall;
    rtc_datetime dt;
    time_t now = time(nullptr);
    struct tm lt = *localtime(&now);
    dt.year = static_cast<u16>(lt.tm_year + 1900);
    dt.month = static_cast<u8>(lt.tm_mon + 1);
    dt.day = static_cast<u8>(lt.tm_mday);
    dt.hour = static_cast<u8>(lt.tm_hour);
    dt.minute = static_cast<u8>(lt.tm_min);
    dt.second = static_cast<u8>(lt.tm_sec);
    dt.weekday = static_cast<u8>(lt.tm_wday);
    return dt;
}

void RTC::sync_aica() {
    bus->aica.rtc.counter = dc_seconds_since_1950(seed_datetime());
}

bool core::get_current_rtc_epoch(i64 &epoch_out) {
    // days_since_1950(1970) offset: 20 years + 5 leap days
    i64 secs_since_1970_local = static_cast<i64>(aica.rtc.counter) - static_cast<i64>(20 * 365 + 5) * 86400;
    i64 days = secs_since_1970_local / 86400;
    i64 sod = secs_since_1970_local % 86400;
    if (sod < 0) {
        sod += 86400;
        days -= 1;
    }
    i32 y;
    u32 mo, d;
    dc_civil_from_days(days, y, mo, d);
    struct tm lt{};
    lt.tm_year = y - 1900;
    lt.tm_mon = static_cast<i32>(mo) - 1;
    lt.tm_mday = static_cast<i32>(d);
    lt.tm_hour = static_cast<i32>(sod / 3600);
    lt.tm_min = static_cast<i32>((sod % 3600) / 60);
    lt.tm_sec = static_cast<i32>(sod % 60);
    lt.tm_isdst = -1;
    epoch_out = static_cast<i64>(mktime(&lt));
    return true;
}

bool core::set_current_rtc_local(i64 local_seconds) {
    if (local_seconds < 0) return false;
    i64 days = local_seconds / 86400;
    const i64 sod = local_seconds % 86400;
    i32 y;
    u32 mo, d;
    dc_civil_from_days(days, y, mo, d);
    JSM_RTC &p = pios.rtc.rtc;
    rtc_datetime &dt = p.user;
    dt.year = static_cast<u16>(y);
    dt.month = static_cast<u8>(mo);
    dt.day = static_cast<u8>(d);
    dt.hour = static_cast<u8>(sod / 3600);
    dt.minute = static_cast<u8>(sod / 60 % 60);
    dt.second = static_cast<u8>(sod % 60);
    dt.weekday = static_cast<u8>((days + 4) % 7); // 1970-01-01 was a Thursday
    p.source = RTC_SOURCE_USER;
    p.wall_valid = true;
    rtc.sync_aica();
    return true;
}

bool core::set_current_rtc_epoch(i64 epoch) {
    if (epoch < 0) return false;
    time_t t = static_cast<time_t>(epoch);
    struct tm lt = *localtime(&t);
    JSM_RTC &p = pios.rtc.rtc;
    rtc_datetime &dt = p.user;
    dt.year = static_cast<u16>(lt.tm_year + 1900);
    dt.month = static_cast<u8>(lt.tm_mon + 1);
    dt.day = static_cast<u8>(lt.tm_mday);
    dt.hour = static_cast<u8>(lt.tm_hour);
    dt.minute = static_cast<u8>(lt.tm_min);
    dt.second = static_cast<u8>(lt.tm_sec);
    dt.weekday = static_cast<u8>(lt.tm_wday);
    p.source = RTC_SOURCE_USER;
    p.wall_valid = true;
    rtc.sync_aica();
    return true;
}

void RTC::sync() {
    JSM_RTC &p = bus->pios.rtc.rtc;
    bool seed = false;
    rtc_datetime dt;
    if (!seeded) {
        dt = seed_datetime();
        seed = true;
        seeded = true;
    } else if (p.reseed) {
        dt = (p.source == RTC_SOURCE_USER) ? p.user : p.wall;
        seed = true;
        p.reseed = false;
    }
    if (seed) base = dc_seconds_since_1950(dt);
}

}
