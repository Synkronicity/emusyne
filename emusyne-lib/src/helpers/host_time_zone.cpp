#include "host_time_zone.h"
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>
#include "helpers/int.h"
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace {
// Windows gives whole names, "Eastern Standard Time", which shorten to their initials as the
// usual abbreviations do: EST.
void set_name(char (&to)[5], const char *from, bool initials) {
    std::memset(to, 0, sizeof to);
    if (!from) return;
    u32 at = 0;
    if (!initials) {
        while (at < 4 && from[at]) { to[at] = from[at]; ++at; }
        return;
    }
    bool start = true;
    for (const char *c = from; *c && at < 4; ++c) {
        const bool letter = std::isalnum(static_cast<u8>(*c)) != 0;
        if (letter && start) to[at++] = static_cast<char>(std::toupper(static_cast<u8>(*c)));
        start = !letter;
    }
}
}

#if defined(_WIN32)
namespace {
host_time_zone::rule rule_from(const SYSTEMTIME &date) {
    // A rule with wYear set is an absolute date for that year only, which an Xbox cannot keep;
    // its month, the week it falls in and its weekday still name the same day.
    host_time_zone::rule r;
    if (!date.wMonth) return r;
    r.month = static_cast<uint8_t>(date.wMonth);
    r.week = static_cast<uint8_t>(date.wYear ? (date.wDay - 1) / 7 + 1 : date.wDay);
    r.weekday = static_cast<uint8_t>(date.wDayOfWeek);
    r.hour = static_cast<uint8_t>(date.wHour);
    return r;
}

void narrow(const WCHAR *wide, char *out, size_t size) {
    size_t n = 0;
    for (; wide[n] && n + 1 < size; ++n) out[n] = wide[n] < 128 ? static_cast<char>(wide[n]) : '?';
    out[n] = 0;
}
}

bool query_host_time_zone(i32 year, host_time_zone &zone) {
    zone = {};
    DYNAMIC_TIME_ZONE_INFORMATION dynamic{};
    TIME_ZONE_INFORMATION info{};
    if (GetDynamicTimeZoneInformation(&dynamic) == TIME_ZONE_ID_INVALID ||
        !GetTimeZoneInformationForYear(static_cast<USHORT>(year), &dynamic, &info)) {
        if (GetTimeZoneInformation(&info) == TIME_ZONE_ID_INVALID) return false;
    }
    zone.bias = info.Bias;
    zone.standard_bias = info.StandardBias;
    char name[64];
    narrow(info.StandardName, name, sizeof name);
    set_name(zone.standard_name, name, true);
    if (info.DaylightDate.wMonth && info.StandardDate.wMonth) {
        zone.daylight_bias = info.DaylightBias;
        zone.standard_date = rule_from(info.StandardDate);
        zone.daylight_date = rule_from(info.DaylightDate);
        narrow(info.DaylightName, name, sizeof name);
        set_name(zone.daylight_name, name, true);
    } else std::memcpy(zone.daylight_name, zone.standard_name, sizeof zone.daylight_name);
    return true;
}
#else
namespace {
bool leap(i32 year) { return (year % 4 == 0 && year % 100 != 0) || year % 400 == 0; }

i32 month_days(i32 year, i32 month) {
    static const i32 days[12] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    return month == 2 && leap(year) ? 29 : days[month - 1];
}

// The rules count the changeover hour on the clock that was running up to it.
host_time_zone::rule rule_at(std::time_t when, long offset_before) {
    const std::time_t wall = when + offset_before;
    std::tm civil{};
    gmtime_r(&wall, &civil);
    host_time_zone::rule r;
    r.month = static_cast<uint8_t>(civil.tm_mon + 1);
    const i32 year = civil.tm_year + 1900;
    r.week = static_cast<uint8_t>(civil.tm_mday + 7 > month_days(year, civil.tm_mon + 1) ? 5 : (civil.tm_mday - 1) / 7 + 1);
    r.weekday = static_cast<uint8_t>(civil.tm_wday);
    r.hour = static_cast<uint8_t>(civil.tm_hour);
    return r;
}

// The zone's recurring rule as POSIX writes it, TZ or the footer of a version 2+ zone file:
// std offset [dst [offset] [,start[/time],end[/time]]], offsets west of UTC, a date Mm.w.d.
// An Xbox rule cannot hold Julian-day dates, changeovers off the hour or outside the day.
bool parse_name(const char *&p, char (&out)[5]) {
    std::memset(out, 0, sizeof out);
    u32 length = 0, kept = 0;
    const bool quoted = *p == '<';
    if (quoted) ++p;
    while (*p && (quoted ? *p != '>' : std::isalpha(static_cast<u8>(*p)) != 0)) {
        if (kept < 4) out[kept++] = *p;
        ++p; ++length;
    }
    if (quoted) { if (*p != '>') return false; ++p; }
    return length > 0;
}

bool parse_time(const char *&p, long &seconds) {
    long sign = 1;
    if (*p == '+' || *p == '-') sign = *p++ == '-' ? -1 : 1;
    if (!std::isdigit(static_cast<u8>(*p))) return false;
    long parts[3] = {}, count = 0;
    for (;;) {
        long value = 0;
        while (std::isdigit(static_cast<u8>(*p))) value = value * 10 + (*p++ - '0');
        parts[count++] = value;
        if (*p != ':' || count == 3) break;
        ++p;
    }
    seconds = sign * (parts[0] * 3600 + parts[1] * 60 + parts[2]);
    return true;
}

bool parse_rule(const char *&p, host_time_zone::rule &rule) {
    if (*p++ != 'M') return false;
    long month = 0, week = 0, weekday = 0, at = 7200;
    for (long *field : {&month, &week, &weekday}) {
        if (!std::isdigit(static_cast<u8>(*p))) return false;
        while (std::isdigit(static_cast<u8>(*p))) *field = *field * 10 + (*p++ - '0');
        if (field != &weekday && *p++ != '.') return false;
    }
    if (*p == '/' && !parse_time(++p, at)) return false;
    if (month < 1 || month > 12 || week < 1 || week > 5 || weekday > 6 || at < 0 || at >= 86400 || at % 3600)
        return false;
    rule = {static_cast<uint8_t>(month), static_cast<uint8_t>(week), static_cast<uint8_t>(weekday),
            static_cast<uint8_t>(at / 3600)};
    return true;
}

bool from_posix_rule(const char *p, host_time_zone &zone) {
    zone = {};
    long standard = 0, daylight = 0;
    if (!parse_name(p, zone.standard_name) || !parse_time(p, standard)) return false;
    zone.bias = static_cast<int32_t>(standard / 60);
    if (!*p) { std::memcpy(zone.daylight_name, zone.standard_name, sizeof zone.daylight_name); return true; }
    if (!parse_name(p, zone.daylight_name)) return false;
    daylight = standard - 3600;
    if (*p && *p != ',' && !parse_time(p, daylight)) return false;
    if (*p++ != ',' || !parse_rule(p, zone.daylight_date) || *p++ != ',' || !parse_rule(p, zone.standard_date) || *p)
        return false;
    zone.daylight_bias = static_cast<int32_t>((daylight - standard) / 60);
    return true;
}

// TZif version 2 and later: a zone file ends with a newline, the rule, a newline.
bool zone_file_rule(const char *path, char *rule, size_t size) {
    std::FILE *file = std::fopen(path, "rb");
    if (!file) return false;
    static thread_local char data[1 << 17];
    const size_t length = std::fread(data, 1, sizeof data, file);
    std::fclose(file);
    if (length < 6 || length == sizeof data || std::memcmp(data, "TZif", 4) || data[4] < '2' || data[length - 1] != '\n')
        return false;
    size_t start = length - 1;
    while (start && data[start - 1] != '\n') --start;
    if (!start || length - 1 - start >= size) return false;
    std::memcpy(rule, data + start, length - 1 - start);
    rule[length - 1 - start] = 0;
    return true;
}

bool posix_rule_of_host(host_time_zone &zone) {
    char rule[128];
    const char *tz = std::getenv("TZ");
    if (tz && !*tz) return from_posix_rule("UTC0", zone); // TZ set empty: UTC, as the C library takes it
    if (tz && *tz != ':' && std::strpbrk(tz, "0123456789")) return from_posix_rule(tz, zone);
    std::string path = "/etc/localtime";
    if (tz && *tz) {
        const char *name = *tz == ':' ? tz + 1 : tz;
        path = *name == '/' ? std::string(name) : std::string("/usr/share/zoneinfo/") + name;
    }
    return zone_file_rule(path.c_str(), rule, sizeof rule) && from_posix_rule(rule, zone);
}
}

bool query_host_time_zone(i32 year, host_time_zone &zone) {
    if (posix_rule_of_host(zone)) return true;
    zone = {};
    std::tm january{};
    january.tm_year = year - 1900;
    january.tm_mday = 1;
    const std::time_t start = timegm(&january);
    if (start == static_cast<std::time_t>(-1)) return false;
    bool have_standard = false, have_daylight = false;
    long standard_offset = 0, daylight_offset = 0;
    std::tm previous{};
    std::time_t previous_time = start;
    if (!localtime_r(&previous_time, &previous)) return false;
    for (i32 day = 0; day <= 366; ++day) {
        const std::time_t now = start + static_cast<std::time_t>(day) * 86400 + 43200;
        std::tm local{};
        if (!localtime_r(&now, &local)) return false;
        if (local.tm_isdst > 0 && !have_daylight) {
            have_daylight = true; daylight_offset = local.tm_gmtoff;
            set_name(zone.daylight_name, local.tm_zone, false);
        } else if (local.tm_isdst <= 0 && !have_standard) {
            have_standard = true; standard_offset = local.tm_gmtoff;
            set_name(zone.standard_name, local.tm_zone, false);
        }
        if ((local.tm_isdst > 0) != (previous.tm_isdst > 0) && day > 0) {
            std::time_t low = previous_time, high = now;
            while (high - low > 1) {
                const std::time_t middle = low + (high - low) / 2;
                std::tm probe{};
                localtime_r(&middle, &probe);
                ((probe.tm_isdst > 0) == (previous.tm_isdst > 0) ? low : high) = middle;
            }
            auto &rule = local.tm_isdst > 0 ? zone.daylight_date : zone.standard_date;
            rule = rule_at(high, previous.tm_gmtoff);
        }
        previous = local; previous_time = now;
    }
    if (!have_standard) {
        standard_offset = daylight_offset;
        std::memcpy(zone.standard_name, zone.daylight_name, sizeof zone.standard_name);
    }
    zone.bias = static_cast<int32_t>(-standard_offset / 60);
    if (have_standard && have_daylight && zone.daylight_date.month && zone.standard_date.month)
        zone.daylight_bias = static_cast<int32_t>(-(daylight_offset - standard_offset) / 60);
    else {
        zone.daylight_date = zone.standard_date = {};
        std::memcpy(zone.daylight_name, zone.standard_name, sizeof zone.daylight_name);
    }
    return true;
}
#endif
