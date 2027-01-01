// The Xbox 360's settings written into its flash (system/xbox360/xbox360_settings): a MobileB.dat
// record made in a free block, then updated in place; its spare bytes and ECC.
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "helpers/fatx/xbox360_content.h"
#include "system/xbox360/xbox360_settings.h"
#include "system/xbox360/xbox360_sfcx.h"

namespace {
int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}
constexpr u32 PAGE = 0x210, DATA = 0x200, BLOCKS = 0x400, ROOT = 0x241;
u32 get32(const u8 *at) { return u32(at[0]) << 24 | u32(at[1]) << 16 | u32(at[2]) << 8 | at[3]; }
}

int main() {
    // A 16 MB flash: every block formatted free (data 0xFF, spare naming the block, type 0), a
    // file system root at block 241h whose map leaves blocks 242h-3DBh free.
    std::vector<u8> physical(size_t(BLOCKS) * 32 * PAGE, 0xff), logical(size_t(BLOCKS) * 32 * DATA, 0xff);
    for (u32 page = 0; page < BLOCKS * 32; ++page) {
        u8 *p = physical.data() + size_t(page) * PAGE;
        std::memset(p + DATA, 0, 16);
        p[DATA] = u8(page / 32), p[DATA + 1] = u8(page / 32 >> 8);
        p[DATA + 5] = 0xff;
        XBOX360::page_ecc_set(p);
    }
    for (u32 k = 0; k < 32; ++k) {
        u8 *p = physical.data() + size_t(ROOT * 32 + k) * PAGE;
        std::memset(p, 0, DATA);
        if (!(k & 1))
            for (u32 i = 0; i < 256; ++i) {
                const u32 block = 256 * (k / 2) + i;
                const u16 v = block > ROOT && block < 0x3dc ? 0x1ffe : 0x1fff;
                p[2 * i] = u8(v >> 8), p[2 * i + 1] = u8(v);
            }
        p[DATA + 2] = 1; // sequence 1
        p[DATA + 12] = 0x30; // the root
        XBOX360::page_ecc_set(p);
        std::memcpy(logical.data() + size_t(ROOT * 32 + k) * DATA, p, DATA);
    }
    host_time_zone zone{};
    zone.bias = 480, zone.standard_bias = 0, zone.daylight_bias = -60;
    std::strcpy(zone.standard_name, "PST"), std::strcpy(zone.daylight_name, "PDT");
    zone.standard_date = {11, 1, 0, 2}, zone.daylight_date = {3, 2, 0, 2};
    XBOX360::console_settings settings{};
    char why[200];

    check(XBOX360::apply_console_settings(physical, logical, settings, &zone, "ja", why, sizeof why), "a new MobileB.dat");
    const u32 page = 0x3db * 32;
    const u8 *p = physical.data() + size_t(page) * PAGE;
    check((p[DATA + 12] & 0x3f) == 0x31 && p[DATA + 7] == 0x00 && p[DATA + 8] == 0x06 && p[DATA + 2] == 1,
          "made at the top free block: type 31h, 600h bytes, sequence 1");
    check(p[DATA] == 0xdb && p[DATA + 1] == 0x03 && p[DATA + 9] == 29, "its block number, 29 pages left");
    check(XBOX360::page_ecc_ok(p) && XBOX360::page_ecc_ok(p + PAGE) && XBOX360::page_ecc_ok(p + 2 * PAGE), "its pages' ECC");
    check(get32(p + 4) == 1, "the user settings' version 1");
    check(get32(p + 0x2c) == 2, "the language: Japanese (2)");
    check(get32(p + 0x08) == 480 && !std::memcmp(p + 0x0c, "PST", 4) && !std::memcmp(p + 0x10, "PDT", 4), "the zone's bias and names");
    check(p[0x14] == 11 && p[0x15] == 1 && p[0x18] == 3 && p[0x19] == 2 && get32(p + 0x20) == 0xffffffc4u, "its rules and daylight bias");
    check((get32(p + 0x38) & 0x40) && !(get32(p + 0x38) & 2), "setup marked done, daylight time used");
    check(!std::memcmp(logical.data() + size_t(page) * DATA, p, DATA), "the logical copy in step");

    // Again: the same settings change nothing; another language updates the record in place.
    check(!XBOX360::apply_console_settings(physical, logical, settings, &zone, "ja", why, sizeof why) && !why[0],
          "unchanged settings write nothing");
    settings.language = 4; // German (3)
    check(XBOX360::apply_console_settings(physical, logical, settings, nullptr, "ja", why, sizeof why) &&
              get32(p + 0x2c) == 3 && p[DATA + 2] == 1 && XBOX360::page_ecc_ok(p),
          "a new language updates the record in place");
    check(get32(p + 0x08) == 480, "the time zone kept when this computer's is unknown");
    settings.apply = 0;
    settings.language = 2;
    check(!XBOX360::apply_console_settings(physical, logical, settings, &zone, "en", why, sizeof why) && get32(p + 0x2c) == 3,
          "the console's own: nothing written");

    std::vector<u8> bare(logical);
    std::vector<u8> no_spare;
    settings.apply = 1;
    check(!XBOX360::apply_console_settings(no_spare, bare, settings, &zone, "en", why, sizeof why) && why[0],
          "a flash without spare bytes refused, with a reason");

    // The profile signed in at the start and what the console starts.
    settings = {};
    settings.sign_in = 1, settings.profile = 0xE000001234567890ull, settings.start_up = 1;
    check(XBOX360::apply_console_settings(physical, logical, settings, nullptr, "en", why, sizeof why), "a profile and the disc");
    p = physical.data() + size_t(page) * PAGE;
    check(get32(p + 0x24) == 0xE0000012u && get32(p + 0x28) == 0x34567890u, "the default profile's XUID");
    check((get32(p + 0x38) & 0x22880) == 0x2000 && (get32(p + 0x38) & 0x40), "the disc started, setup still marked done");
    settings.profile = 0, settings.start_up = 2;
    check(XBOX360::apply_console_settings(physical, logical, settings, nullptr, "en", why, sizeof why), "no profile, the dashboard");
    check(get32(p + 0x24) == 0xE0000012u && (get32(p + 0x38) & 0x22880) == 0x80, "the console's profile kept, the dashboard started");
    settings.sign_in = 0, settings.profile = 1, settings.start_up = 0;
    check(!XBOX360::apply_console_settings(physical, logical, settings, nullptr, "en", why, sizeof why) && !why[0],
          "the console's own for both: nothing changed");

    // The profile found on a drive: the one written last, not the shared folder, a stray name or a folder without its package.
    {
        std::vector<u8> bytes(16u << 20);
        fatx::memory_io disk(bytes);
        fatx::format_options options;
        options.kind = fatx::family::xbox360;
        std::string error;
        fatx::volume data;
        check(fatx::format(disk, 0, bytes.size(), options, error) && data.open(disk, 0, bytes.size(), fatx::hdd_sector_bytes), "a drive to look on");
        check(xbox360_content::last_profile(data) == 0, "no profile on an empty drive");
        const std::vector<u8> package(16, 1);
        const auto add = [&](const std::string &xuid, u32 minute, bool whole) {
            const fatx::times at{minute << 5, minute << 5, minute << 5};
            const std::string folder = "Content/" + xuid + "/FFFE07D1/00010000";
            return data.make_directories(folder, at) && (!whole || data.write_file(folder + "/" + xuid, package, at));
        };
        check(add("0000000000000000", 9, true) && add("NOT-A-PROFILE-ID", 9, true) && add("E000000000000009", 9, false), "folders that are none");
        check(xbox360_content::last_profile(data) == 0, "none of those taken for a profile");
        check(add("E000001234567890", 5, true) && add("E0000000000000AA", 3, true), "two profiles");
        check(xbox360_content::last_profile(data) == 0xE000001234567890ull, "the profile written last");
        // Those made for players 2 and 3 are on the drive as any other, and player 1's only where there is nothing else.
        check(add("E0454D5553590002", 20, true) && add("E0454D5553590003", 21, true), "two players' profiles, played with since");
        check(xbox360_content::profiles(data) == std::vector<u64>{0xE0454D5553590003ull, 0xE0454D5553590002ull, 0xE000001234567890ull, 0xE0000000000000AAull},
              "every profile, the one written last first");
        check(xbox360_content::last_profile(data) == 0xE000001234567890ull, "player 1 keeps the own one");
        check(xbox360_content::own_profile({0xE0454D5553590002ull}) == 0xE0454D5553590002ull && xbox360_content::own_profile({0xE0454D5553590003ull, 0xE0454D5553590001ull}) == 0xE0454D5553590001ull,
              "a drive with none but those: player 1's made one, or any");
    }

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xbox360 settings: all passed\n");
    return 0;
}
