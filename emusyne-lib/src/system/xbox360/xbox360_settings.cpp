#include "xbox360_settings.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xbox360_sfcx.h"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

// Sources (documentation only): the small-block flash's spare bytes and the file system's root
// block from the Free60 wiki's NAND File System page, libxenon's xenon_sfcx.c and xeBuild-reBuild
// (spare byte 12's low six bits the block type: 30h the file system root, 31h-39h MobileB-J.dat;
// bytes 2-4 and 6 the sequence, the highest the newest; bytes 7-8 a record's length, 9 the pages
// the block has left after it). The user settings' layout from the Free60 wiki's XConfig page
// and xkelib's keXConfig.h; the language numbers and the OOBE flag's name also from Xenia's
// xconfig.h, read for its names only. The 1888 kernel itself gives the rest: it reads the user
// settings from \Device\FlashFs\MobileB.dat's first sector (0x800F01E8's table), 0x1BD bytes
// laid out as its table at 0x800F0098 says, and zeroes them unless the version word at +4 is 1
// (0x80051840).
namespace XBOX360 {
namespace {
constexpr u32 PAGE = 0x210, DATA = 0x200, BLOCK_PAGES = 32, FS_BLOCKS = 0x3dc;
constexpr u8 TYPE_ROOT = 0x30, TYPE_MOBILE_B = 0x31;
constexpr u16 MAP_FREE = 0x1ffe;
// MobileB.dat in the 1888 kernel: the user settings (category 3), the console settings (7) and the
// network parameters (5), a 512-byte sector each.
constexpr u32 MOBILE_B_LENGTH = 0x600;
// The user settings (big-endian): the version word, the time zone, the language, the retail flags.
constexpr u32 USER_VERSION = 0x04, TZ_BIAS = 0x08, TZ_STD_NAME = 0x0c, TZ_DLT_NAME = 0x10, TZ_STD_DATE = 0x14,
              TZ_DLT_DATE = 0x18, TZ_STD_BIAS = 0x1c, TZ_DLT_BIAS = 0x20, LANGUAGE = 0x2c, RETAIL_FLAGS = 0x38;
constexpr u32 FLAG_DONT_USE_DST = 0x02, FLAG_OOBE_HAS_RUN = 0x40;
// The profile signed in at the start (an offline XUID, 64 bits), and what the console starts: the dashboard, IPTV, the disc
// or the Media Center extender (the names from Xenia's xconfig.h). With the XUID and the disc's flag the 17559 system
// goes from its boot animation into the disc's title, the profile signed in; with the XUID alone to the dashboard,
// signed in; with neither to the sign-in screen.
constexpr u32 DEFAULT_PROFILE = 0x24, FLAG_START_DASHBOARD = 0x80, FLAG_START_DISC = 0x2000,
              FLAGS_START = FLAG_START_DASHBOARD | 0x800 | FLAG_START_DISC | 0x20000;

u8 type_of(const u8 *page) { return page[DATA + 12] & 0x3f; }
u32 sequence_of(const u8 *page) {
    const u8 *s = page + DATA;
    return s[2] | u32(s[3]) << 8 | u32(s[4]) << 16 | u32(s[6]) << 24;
}
u32 length_of(const u8 *page) { return page[DATA + 7] | u32(page[DATA + 8]) << 8; }
bool erased(const u8 *page) {
    return std::all_of(page, page + PAGE, [](u8 b) { return b == 0xff; });
}
void put32(u8 *at, u32 v) {
    at[0] = u8(v >> 24), at[1] = u8(v >> 16), at[2] = u8(v >> 8), at[3] = u8(v);
}
u32 get32(const u8 *at) { return u32(at[0]) << 24 | u32(at[1]) << 16 | u32(at[2]) << 8 | at[3]; }

struct record {
    u32 page{~0u}, sequence{}, length{};
};

// The newest record of a type: the scan the readers make, block by block, a record's pages after
// the last; a deleted mobile (length bit 15) or a length of 0 ends the block.
record newest(const std::vector<u8> &flash, u8 type) {
    record best;
    const u32 pages = static_cast<u32>(flash.size() / PAGE);
    for (u32 block = 0; block < FS_BLOCKS && (block + 1) * BLOCK_PAGES <= pages; ++block) {
        for (u32 p = block * BLOCK_PAGES; p < (block + 1) * BLOCK_PAGES;) {
            const u8 *page = flash.data() + size_t(p) * PAGE;
            if (erased(page)) break;
            const u8 t = type_of(page);
            if (t == TYPE_ROOT || t == 0) {
                if (t == type && (best.page == ~0u || sequence_of(page) >= best.sequence))
                    best = {p, sequence_of(page), BLOCK_PAGES * DATA};
                break;
            }
            if (t < TYPE_MOBILE_B || t > 0x39) break;
            const u32 length = length_of(page);
            if (!length || (length & 0x8000)) break;
            if (t == type && (best.page == ~0u || sequence_of(page) >= best.sequence)) best = {p, sequence_of(page), length};
            p += (length + DATA - 1) / DATA;
        }
    }
    return best;
}

// XConfig's language numbers, from an ISO 639-1 code: the nine the 1888 dashboard lists.
u32 language_number(const char *code) {
    static constexpr struct { char code[3]; u32 number; } table[]{{"en", 1}, {"ja", 2}, {"de", 3}, {"fr", 4}, {"es", 5},
                                                                  {"it", 6}, {"ko", 7}, {"zh", 8}, {"pt", 9}};
    if (code)
        for (const auto &e : table)
            if (!std::strcmp(code, e.code)) return e.number;
    return 0;
}
}

bool apply_console_settings(std::vector<u8> &physical, std::vector<u8> &logical, const console_settings &settings,
                            const host_time_zone *zone, const char *host_language, char *why, size_t why_size) {
    why[0] = 0;
    if (!settings.apply) return false;
    if (physical.size() < size_t(FS_BLOCKS) * BLOCK_PAGES * PAGE || logical.size() * PAGE != physical.size() * DATA) {
        std::snprintf(why, why_size, "the flash image has no spare bytes: its file system cannot be written");
        return false;
    }
    record mobile = newest(physical, TYPE_MOBILE_B);
    bool made = false;
    if (mobile.page == ~0u || mobile.length < 0x200) {
        // A new MobileB.dat: an erased block the newest root's map leaves free, from the top down.
        const record root = newest(physical, TYPE_ROOT);
        if (root.page == ~0u) {
            std::snprintf(why, why_size, "the flash has no file system root (spare type 30h): no MobileB.dat can be made");
            return false;
        }
        const auto map_entry = [&](u32 block) {
            const u8 *page = physical.data() + size_t(root.page + 2 * (block / 256)) * PAGE;
            return u16(page[2 * (block % 256)] << 8 | page[2 * (block % 256) + 1]);
        };
        u32 chosen = ~0u;
        for (u32 block = FS_BLOCKS; block-- > 1 && chosen == ~0u;) {
            // Free in the map, and holding nothing: erased, or formatted (data bytes 0xFF, spare bytes
            // naming the block with type 0, as image builders leave free blocks).
            bool clear = map_entry(block) == MAP_FREE;
            for (u32 p = 0; clear && p < BLOCK_PAGES; ++p) {
                const u8 *page = physical.data() + size_t(block * BLOCK_PAGES + p) * PAGE;
                clear = std::all_of(page, page + DATA, [](u8 b) { return b == 0xff; }) && (erased(page) || type_of(page) == 0);
            }
            if (clear) chosen = block;
        }
        if (chosen == ~0u) {
            std::snprintf(why, why_size, "no erased block is free in the file system's map: no MobileB.dat can be made");
            return false;
        }
        mobile = {chosen * BLOCK_PAGES, 1, MOBILE_B_LENGTH};
        // The rest of the block erased: the record's pages are written, and the pages after it free.
        std::memset(physical.data() + size_t(mobile.page) * PAGE, 0xff, size_t(BLOCK_PAGES) * PAGE);
        std::memset(logical.data() + size_t(mobile.page) * DATA, 0xff, size_t(BLOCK_PAGES) * DATA);
        const u32 pages = MOBILE_B_LENGTH / DATA;
        for (u32 i = 0; i < pages; ++i) {
            u8 *page = physical.data() + size_t(mobile.page + i) * PAGE;
            std::memset(page, 0, DATA);
            u8 *spare = page + DATA;
            std::memset(spare, 0, 16);
            spare[0] = u8(chosen), spare[1] = u8(chosen >> 8) & 0x0f;
            spare[2] = 1; // sequence 1
            spare[5] = 0xff; // a good block
            spare[7] = u8(MOBILE_B_LENGTH), spare[8] = u8(MOBILE_B_LENGTH >> 8);
            spare[9] = u8(BLOCK_PAGES - pages);
            spare[12] = TYPE_MOBILE_B;
        }
        made = true;
    }

    // The user settings, the record's first sector.
    u8 *user = physical.data() + size_t(mobile.page) * PAGE;
    const auto before = std::vector<u8>(user, user + DATA);
    put32(user + USER_VERSION, 1);
    u32 flags = get32(user + RETAIL_FLAGS) | FLAG_OOBE_HAS_RUN;
    u32 language = 0;
    if (settings.language == 1) {
        language = language_number(host_language);
        if (!language) {
            report_unmodelled("xbox360 settings", "this computer's language is none the 1888 dashboard offers: English");
            language = 1;
        }
    } else if (settings.language >= 2) language = static_cast<u32>(settings.language - 1);
    if (language) put32(user + LANGUAGE, language);
    // The display. The video flags (XConfig's XCONFIG_USER_VIDEO_FLAGS, setting 10, +0x30): bit 16
    // widescreen (seen in the 17559 kernel's scan-out: the whole 16:9 frame scaled into the mode, not
    // its 4:3 middle; no other bit alone changed the mode). The component cable's screen size
    // (setting 20, +0x160: width and height, 16 bits each): the mode the kernel asks its mode table
    // for with that cable (0x800C1108, called from 0x800C1570 after reading setting 20; setting 21,
    // +0x164, for a VGA cable), 0 x 0 its 640x480 (576 lines in PAL regions). 1280x720 gives 720p,
    // the scan-out unscaled. XBOX360_VIDEO_FLAGS=hex: the flags written whole (a test).
    {
        constexpr u32 VIDEO_FLAGS = 0x30, WIDESCREEN = 0x00010000, COMPONENT_SCREEN_SIZE = 0x160;
        u32 video = get32(user + VIDEO_FLAGS);
        video = settings.video <= 1 ? video | WIDESCREEN : video & ~WIDESCREEN;
        if (const char *v = test_env("XBOX360_VIDEO_FLAGS")) video = static_cast<u32>(std::strtoul(v, nullptr, 16));
        put32(user + VIDEO_FLAGS, video);
        if (settings.video == 0) put32(user + COMPONENT_SCREEN_SIZE, (1280u << 16) | 720u);
    }
    if (settings.time_zone == 1 && zone) {
        put32(user + TZ_BIAS, static_cast<u32>(zone->bias));
        std::memset(user + TZ_STD_NAME, 0, 8);
        std::memcpy(user + TZ_STD_NAME, zone->standard_name, std::min<size_t>(4, std::strlen(zone->standard_name)));
        std::memcpy(user + TZ_DLT_NAME, zone->daylight_name, std::min<size_t>(4, std::strlen(zone->daylight_name)));
        const auto put_rule = [&](u32 at, const host_time_zone::rule &r) {
            user[at] = r.month, user[at + 1] = r.week, user[at + 2] = r.weekday, user[at + 3] = r.hour;
        };
        put_rule(TZ_STD_DATE, zone->standard_date);
        put_rule(TZ_DLT_DATE, zone->daylight_date);
        put32(user + TZ_STD_BIAS, static_cast<u32>(zone->standard_bias));
        put32(user + TZ_DLT_BIAS, static_cast<u32>(zone->daylight_bias));
        flags = zone->daylight() ? flags & ~FLAG_DONT_USE_DST : flags | FLAG_DONT_USE_DST;
    }
    if (settings.sign_in == 1 && settings.profile) {
        put32(user + DEFAULT_PROFILE, static_cast<u32>(settings.profile >> 32));
        put32(user + DEFAULT_PROFILE + 4, static_cast<u32>(settings.profile));
    }
    if (settings.start_up) flags = (flags & ~FLAGS_START) | (settings.start_up == 1 ? FLAG_START_DISC : FLAG_START_DASHBOARD);
    put32(user + RETAIL_FLAGS, flags);
    // Experiments: XBOX360_USER_SET and XBOX360_CONSOLE_SET=offset:hex[,...], bytes written into the
    // user settings (the record's first sector) or the console settings (its second: category 7,
    // 0x1F9 bytes, its version word 0x0B at +4, the 17559 kernel's table at 0x800406FC; the version
    // word set where it is not).
    bool console_changed = false;
    const auto poke = [&](u8 *sector, const char *e, const char *what) {
        for (const char *c = e; *c;) {
            char *end{};
            const u32 at = static_cast<u32>(std::strtoul(c, &end, 16));
            if (*end != ':') break;
            const char *h = end + 1;
            u32 n = 0;
            while (std::isxdigit(static_cast<unsigned char>(h[0])) && std::isxdigit(static_cast<unsigned char>(h[1])) && at + n < DATA) {
                const char pair[3]{h[0], h[1], 0};
                sector[at + n++] = static_cast<u8>(std::strtoul(pair, nullptr, 16));
                h += 2;
            }
            console_changed = console_changed || n;
            std::fprintf(stderr, "[xbox360] settings: %s settings +%x: %u bytes written\n", what, at, n);
            c = *h == ',' ? h + 1 : h;
        }
    };
    if (const char *e = test_env("XBOX360_USER_SET")) poke(user, e, "user");
    if (const char *e = test_env("XBOX360_CONSOLE_SET"); e && mobile.length >= 2 * DATA) {
        u8 *console = physical.data() + size_t(mobile.page + 1) * PAGE;
        if (get32(console + 4) != 0x0b) put32(console + 4, 0x0b), console_changed = true;
        poke(console, e, "console");
    }
    if (!made && !console_changed && std::equal(before.begin(), before.end(), user)) return false;

    // Each page of the record sealed again, and the logical copy kept in step.
    for (u32 i = 0; i < (mobile.length + DATA - 1) / DATA; ++i) {
        u8 *page = physical.data() + size_t(mobile.page + i) * PAGE;
        page_ecc_set(page);
        std::memcpy(logical.data() + size_t(mobile.page + i) * DATA, page, DATA);
    }
    std::fprintf(stderr, "[xbox360] settings: MobileB.dat %s at flash page %x (block %x): language %u, time zone %s, "
                         "first-run setup marked done; signs in %s, starts %s\n",
                 made ? "made" : "updated", mobile.page, mobile.page / BLOCK_PAGES, get32(user + LANGUAGE),
                 settings.time_zone == 1 && zone ? "this computer's" : "the console's",
                 // (Not which one: a log is passed on with a report, and the number is the player's.)
                 settings.sign_in == 1 && settings.profile                                ? "the drive's profile"
                 : get32(user + DEFAULT_PROFILE) | get32(user + DEFAULT_PROFILE + 4) ? "the console's own profile"
                                                                                          : "nobody",
                 settings.start_up == 1 ? "the disc" : settings.start_up == 2 ? "the dashboard" : "as the console's own flags say");
    return true;
}
}
