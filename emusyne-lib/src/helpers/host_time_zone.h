#pragma once
#include <cstdint>
#include "helpers/int.h"

// Windows' TIME_ZONE_INFORMATION, which is also how an Xbox keeps its zone in the EEPROM:
// UTC = local time + bias, where the bias is standard_bias more in standard time and daylight_bias
// more in daylight time. A rule date names the transition by month, week of the month (1-4, 5 for
// the last), weekday (0 Sunday) and the hour on the clock that is changing; month 0 means the zone
// has no daylight time.
struct host_time_zone {
    struct rule { uint8_t month{}, week{}, weekday{}, hour{}; };
    int32_t bias{}, standard_bias{}, daylight_bias{};
    char standard_name[5]{}, daylight_name[5]{}; // abbreviations, up to four characters
    rule standard_date, daylight_date; // when daylight time ends, and when it starts
    bool daylight() const { return daylight_date.month != 0; }
};

bool query_host_time_zone(i32 year, host_time_zone &zone);
