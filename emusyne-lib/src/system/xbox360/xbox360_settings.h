#pragma once
#include <vector>
#include "helpers/host_time_zone.h"
#include "helpers/int.h"

namespace XBOX360 {
// The console's own settings as the options set them, written into the flash at each power-on so
// the dashboard finds them there: the user settings (XConfig category 3), which the 1888 kernel
// reads from MobileB.dat, a "mobile" record of the flash file system.
struct console_settings {
    // 0 the console's own (the flash is left alone), 1 the dashboard's first-run setup skipped and
    // these settings written.
    i32 apply{1};
    // 0 the console's own, 1 this computer's, else an XConfig language (language - 1).
    i32 language{1};
    // 0 the console's own, 1 this computer's.
    i32 time_zone{1};
    // The video output: 0 720p (a component cable, a 1280x720 widescreen display), 1 SD widescreen,
    // 2 SD 4:3 (the composite cable). The cable is the SMC's AV pack; the display the user settings'
    // video flags and component screen size, written with these settings.
    i32 video{0};
    // 0 the console's own, 1 the profile below signed in at the start (0 there: none was found, the console's own).
    i32 sign_in{0};
    u64 profile{0};
    // What the console starts: 0 its own setting, 1 the disc in its drive, 2 the dashboard.
    i32 start_up{0};
};

// Writes the settings into a flash image of 0x210-byte pages (data and spare bytes) and its
// logical copy (the data bytes alone, page for page): the newest MobileB record updated in place,
// or a new one made in an erased block the file system's map leaves free. False where nothing was
// written (applying off, or no flash with spare bytes); `why` then says why when it is a failure.
bool apply_console_settings(std::vector<u8> &physical, std::vector<u8> &logical, const console_settings &settings,
                            const host_time_zone *zone, const char *host_language, char *why, size_t why_size);
}
