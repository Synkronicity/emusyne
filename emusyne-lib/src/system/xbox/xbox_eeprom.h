#pragma once
#include "helpers/int.h"
#include "helpers/host_time_zone.h"
#include <algorithm>
#include <array>
#include <span>

namespace XBOX {
// Its protected factory section is sealed with the version 1.0 EEPROM key, the one the
// Complex 4627 BIOS reads. Its identity is fixed: serial number 000000000000, HDD key zero,
// MAC address 00:50:F2:00:00:01.
std::array<u8, 256> default_eeprom();

// What makes each console its own, set at the factory: in the protected section the confounder
// (14h) and HDD key (1Ch); in the factory section the serial number (34h, twelve ASCII digits),
// the MAC address (40h, under Microsoft's OUI 00:50:F2) and the online key (48h-57h), with which
// Xbox Live knows the console.
struct console_identity {
    std::array<u8, 8> confounder{};
    std::array<u8, 16> hdd_key{};
    std::array<u8, 12> serial{};
    std::array<u8, 6> mac{};
    std::array<u8, 16> online_key{};
};
console_identity random_console_identity();
// The protected section is resealed under the key that sealed it; region, video standard and the
// user section are kept.
bool set_console_identity(std::array<u8, 256> &eeprom, const console_identity &identity);
// default_eeprom() with a random identity: a new machine's.
std::array<u8, 256> new_console_eeprom();
// default_eeprom()'s identity, or any all-zero serial number or HDD key: one many consoles share.
bool eeprom_identity_shared(const std::array<u8, 256> &eeprom);

// The console settings the dashboard keeps in the EEPROM's user section (its checksum at 60h covers
// 64h-BFh), as the 4034 dashboard writes each switch:
//   94h video flags: 00010000h widescreen (anamorphic), 00100000h letterbox, 00080000h 480p,
//       00020000h 720p, 00040000h 1080i (the last three offered only with the HDTV AV pack).
//   90h language: 1 English, 2 Japanese, 3 German, 4 French, 5 Spanish, 6 Italian, 7 Korean,
//       8 Traditional Chinese, 9 Portuguese.
//   98h audio flags: the low byte 0 stereo, 1 mono, 2 Dolby Surround; 00010000h Dolby Digital,
//       00020000h DTS (offered only with an AV pack with digital out; enabling Dolby Digital also
//       picks Dolby Surround).
//   B8h other flags: 00000002h no automatic daylight time.
//   64h-8Fh time zone: 64h the bias (minutes, UTC = local time + bias), 68h and 6Ch the standard and
//       daylight names (four characters), 78h and 7Ch the dates daylight time ends and starts (month,
//       week 1-5, weekday, hour), 88h and 8Ch the standard and daylight biases.
// The console's region is no dashboard setting but the factory's: the protected section's region
// (2Ch: 1 North America, 2 Japan, 4 Europe and the rest of the world, which games' certificates
// match) and the factory section's video standard (58h: 00400100h NTSC-M, 00400200h NTSC-J,
// 00800300h PAL-I; its checksum at 30h covers 34h-5Fh). A game from another region expects a console
// of its own: a European game on an NTSC-M console can relaunch itself at every boot.
struct console_settings {
    i32 video_mode{}; // 1 normal, 2 letterbox, 3 widescreen
    i32 hd_modes{}; // 1 none, 2 480p, 3 480p and 720p, 4 480p, 720p and 1080i
    i32 audio_mode{}; // 1 stereo, 2 mono, 3 Dolby Surround
    i32 digital_audio{}; // 1 off, 2 Dolby Digital, 3 Dolby Digital and DTS
    i32 time_zone{};
    i32 region{}; // 1 North America (NTSC-M), 2 Japan (NTSC-J), 3 Europe (PAL-I)
    i32 pal60{}; // a PAL console's 60 Hz mode: 0 on, 1 off, 2 the dashboard's
    i32 language{}; // as at 90h; 0 the dashboard's
};
bool apply_console_settings(std::array<u8, 256> &eeprom, const console_settings &settings, const host_time_zone *zone);
// A section's checksum, as at 30h (over 34h-5Fh) and 60h (over 64h-BFh).
u32 eeprom_section_checksum(const u8 *data, size_t size);
// Each retail revision's protected section is sealed with its own key: 1.0's, 1.1 to 1.5's, or 1.6's.
bool eeprom_region(const std::array<u8, 256> &eeprom, u32 &region);
// The protected section's HDD key, which signs the saves that stay on this console.
bool eeprom_hdd_key(const std::array<u8, 256> &eeprom, std::array<u8, 16> &key);
// The protected section resealed with a new HDD key, under the key that sealed it: another console's EEPROM.
bool set_eeprom_hdd_key(std::array<u8, 256> &eeprom, const std::array<u8, 16> &key);

// BR24C02: 256 bytes, eight-byte write pages.
struct eeprom_device {
    std::array<u8, 256> bytes{};
    std::array<bool, 256> written{}; // by the guest, since it was loaded or the console's settings were applied
    // What console settings given for one launch alone changed (core::apply_console_options), as the bytes were
    // without them (kept) and with them (launched). Loading other contents drops them with written.
    std::array<bool, 256> launch_byte{};
    std::array<u8, 256> kept{}, launched{};
    bool loaded{}, dirty{};
    u8 cursor{};
    struct { u8 offset{}, count{}; u16 data{}; u64 due{}; } program{};
    // ROHM's maximum write-cycle time
    static constexpr u64 write_ticks = 10'000'000; // 10 ms (ns)
    enum class result { unavailable, nack, ack };
    bool load(std::span<const u8> image) {
        if (image.size() != bytes.size()) return false;
        std::copy(image.begin(), image.end(), bytes.begin());
        written.fill(false);
        launch_byte.fill(false);
        loaded = true;
        dirty = false;
        cursor = 0;
        program = {};
        return true;
    }

    // The launch's own bytes the guest has not written since put back as kept in e: the protected section (00h-2Fh)
    // only as a whole, when the guest wrote none of it and all of it is still the launch's; each checksummed section
    // where a byte went back resealed over what it then holds.
    void without_launch(std::array<u8, 256> &e) const;

    void advance(u64 now) {
        if (!program.count || now < program.due) return;
        for (u8 n = 0; n < program.count; ++n) {
            const u8 at = (program.offset & 0xf8) | ((program.offset + n) & 7);
            const u8 value = program.data >> (8 * n);
            dirty |= bytes[at] != value;
            bytes[at] = value;
            written[at] = true;
        }
        program = {};
    }

    void rebase_clock(u64 now) {
        // Board CPU reset does not erase NVRAM or cut EEPROM power.
        advance(now);
        if (program.count) program.due -= now;
        cursor = 0;
    }

    result transfer(bool read, u8 type, u8 command, u16 &data, u64 address_at, u64 stop_at) {
        if (!loaded || type > 3) return result::unavailable;
        advance(address_at);
        if (program.count) return result::nack;
        if (type == 0) return result::ack; // address-only ACK polling
        if (type == 1 && !read) { // dummy address write
            cursor = static_cast<u8>(data);
            return result::ack;
        }
        if (type >= 2) cursor = command;
        const u8 count = type == 3 ? 2 : 1;
        if (read) {
            const u16 low = bytes[cursor++];
            data = count == 2 ? low | (static_cast<u16>(bytes[cursor++]) << 8) : (data & 0xff00) | low;
        } else {
            program = {cursor, count, data, stop_at + write_ticks};
            cursor = (cursor & 0xf8) | ((cursor + count) & 7);
        }
        return result::ack;
    }
};
}
