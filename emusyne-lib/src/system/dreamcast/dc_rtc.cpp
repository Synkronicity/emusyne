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

static u32 dc_seconds_since_1950(const rtc_datetime &datetime) {
    i64 days = dc_days_from_civil(datetime.year, datetime.month, datetime.day) - dc_days_from_civil(1950, 1, 1);
    return static_cast<u32>(days * 86400 + static_cast<i64>(datetime.hour) * 3600 + static_cast<i64>(datetime.minute) * 60 + datetime.second);
}

rtc_datetime RTC::seed_datetime() {
    JSM_RTC &pio = bus->pios.rtc.rtc;
    if (pio.wall_valid) return pio.source == RTC_SOURCE_USER ? pio.user : pio.wall;
    rtc_datetime datetime;
    time_t now = time(nullptr);
    struct tm local = *localtime(&now);
    datetime.year = static_cast<u16>(local.tm_year + 1900);
    datetime.month = static_cast<u8>(local.tm_mon + 1);
    datetime.day = static_cast<u8>(local.tm_mday);
    datetime.hour = static_cast<u8>(local.tm_hour);
    datetime.minute = static_cast<u8>(local.tm_min);
    datetime.second = static_cast<u8>(local.tm_sec);
    datetime.weekday = static_cast<u8>(local.tm_wday);
    return datetime;
}

void RTC::sync_aica() {
    bus->aica.rtc.counter = dc_seconds_since_1950(seed_datetime());
}

bool core::get_current_rtc_epoch(i64 &epoch_out) {
    // days_since_1950(1970) offset: 20 years + 5 leap days
    i64 secs_since_1970_local = static_cast<i64>(aica.rtc.counter) - static_cast<i64>(20 * 365 + 5) * 86400;
    i64 days = secs_since_1970_local / 86400;
    i64 seconds_of_day = secs_since_1970_local % 86400;
    if (seconds_of_day < 0) {
        seconds_of_day += 86400;
        days -= 1;
    }
    i32 year;
    u32 month, day;
    dc_civil_from_days(days, year, month, day);
    struct tm local{};
    local.tm_year = year - 1900;
    local.tm_mon = static_cast<i32>(month) - 1;
    local.tm_mday = static_cast<i32>(day);
    local.tm_hour = static_cast<i32>(seconds_of_day / 3600);
    local.tm_min = static_cast<i32>((seconds_of_day % 3600) / 60);
    local.tm_sec = static_cast<i32>(seconds_of_day % 60);
    local.tm_isdst = -1;
    epoch_out = static_cast<i64>(mktime(&local));
    return true;
}

bool core::set_current_rtc_local(i64 local_seconds) {
    if (local_seconds < 0) return false;
    i64 days = local_seconds / 86400;
    const i64 seconds_of_day = local_seconds % 86400;
    i32 year;
    u32 month, day;
    dc_civil_from_days(days, year, month, day);
    JSM_RTC &pio = pios.rtc.rtc;
    rtc_datetime &datetime = pio.user;
    datetime.year = static_cast<u16>(year);
    datetime.month = static_cast<u8>(month);
    datetime.day = static_cast<u8>(day);
    datetime.hour = static_cast<u8>(seconds_of_day / 3600);
    datetime.minute = static_cast<u8>(seconds_of_day / 60 % 60);
    datetime.second = static_cast<u8>(seconds_of_day % 60);
    datetime.weekday = static_cast<u8>((days + 4) % 7); // 1970-01-01 was a Thursday
    pio.source = RTC_SOURCE_USER;
    pio.wall_valid = true;
    rtc.sync_aica();
    return true;
}

bool core::set_current_rtc_epoch(i64 epoch) {
    if (epoch < 0) return false;
    time_t seconds = static_cast<time_t>(epoch);
    struct tm local = *localtime(&seconds);
    JSM_RTC &pio = pios.rtc.rtc;
    rtc_datetime &datetime = pio.user;
    datetime.year = static_cast<u16>(local.tm_year + 1900);
    datetime.month = static_cast<u8>(local.tm_mon + 1);
    datetime.day = static_cast<u8>(local.tm_mday);
    datetime.hour = static_cast<u8>(local.tm_hour);
    datetime.minute = static_cast<u8>(local.tm_min);
    datetime.second = static_cast<u8>(local.tm_sec);
    datetime.weekday = static_cast<u8>(local.tm_wday);
    pio.source = RTC_SOURCE_USER;
    pio.wall_valid = true;
    rtc.sync_aica();
    return true;
}

void RTC::sync() {
    JSM_RTC &pio = bus->pios.rtc.rtc;
    bool seed = false;
    rtc_datetime datetime;
    if (!seeded) {
        datetime = seed_datetime();
        seed = true;
        seeded = true;
    } else if (pio.reseed) {
        datetime = (pio.source == RTC_SOURCE_USER) ? pio.user : pio.wall;
        seed = true;
        pio.reseed = false;
    }
    if (seed) base = dc_seconds_since_1950(datetime);
}

}
