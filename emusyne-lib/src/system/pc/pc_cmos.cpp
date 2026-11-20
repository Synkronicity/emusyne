#include "pc_bus.h"
#include "helpers/local_time.h"
#include <algorithm>
#include <ctime>

namespace PC {

void core::ensure_cmos_bound()
{
    persistent_store &ps = pios.cmos.nvram.store;
    if (!ps.ready_to_use || !ps.data) return;
    cmos.bind_ram(static_cast<u8 *>(ps.data), &ps.dirty,
                  static_cast<std::size_t>(ps.actual_size));
    cmos_defaults();
    cmos_sync_fixed_disk_bytes();
}

static u8 pc_rtc_bcd(u32 value) {
    return static_cast<u8>(((value / 10) << 4) | (value % 10));
}

static u32 pc_rtc_unbcd(u8 value) {
    return static_cast<u32>((value >> 4) * 10 + (value & 0x0F));
}

void core::sync_rtc_pio() {
    JSM_RTC &pio = pios.rtc.rtc;
    if (!pio.present || !cmos.ram) return;

    if (pio.reseed) {
        const rtc_datetime &source = pio.source == RTC_SOURCE_USER ? pio.user : pio.wall;
        if (pio.source == RTC_SOURCE_USER || pio.wall_valid) {
            cmos.ram[0] = pc_rtc_bcd(source.second);
            cmos.ram[2] = pc_rtc_bcd(source.minute);
            cmos.ram[4] = pc_rtc_bcd(source.hour);
            cmos.ram[6] = pc_rtc_bcd((source.weekday % 7) + 1);
            cmos.ram[7] = pc_rtc_bcd(source.day);
            cmos.ram[8] = pc_rtc_bcd(source.month);
            cmos.ram[9] = pc_rtc_bcd(source.year % 100);
            cmos.ram[0x32] = pc_rtc_bcd(source.year / 100);
            cmos.mark_dirty();
        }
        pio.reseed = false;
    }

    const u32 century = pc_rtc_unbcd(cmos.ram[0x32]);
    pio.game.year = static_cast<u16>((century >= 19 && century <= 99 ? century : 20) * 100 +
                                     pc_rtc_unbcd(cmos.ram[9]));
    pio.game.month = static_cast<u8>(pc_rtc_unbcd(cmos.ram[8]));
    pio.game.day = static_cast<u8>(pc_rtc_unbcd(cmos.ram[7]));
    pio.game.hour = static_cast<u8>(pc_rtc_unbcd(cmos.ram[4]));
    pio.game.minute = static_cast<u8>(pc_rtc_unbcd(cmos.ram[2]));
    pio.game.second = static_cast<u8>(pc_rtc_unbcd(cmos.ram[0]));
    pio.game.weekday = static_cast<u8>((pc_rtc_unbcd(cmos.ram[6]) + 6) % 7);
}

bool core::get_current_rtc_epoch(i64 &epoch_out) {
    sync_rtc_pio();
    const rtc_datetime &date = pios.rtc.rtc.game;
    std::tm local{};
    local.tm_year = static_cast<i32>(date.year) - 1900;
    local.tm_mon = static_cast<i32>(date.month) - 1;
    local.tm_mday = date.day;
    local.tm_hour = date.hour;
    local.tm_min = date.minute;
    local.tm_sec = date.second;
    local.tm_isdst = -1;
    epoch_out = static_cast<i64>(std::mktime(&local));
    return epoch_out >= 0;
}

bool core::set_current_rtc_epoch(i64 epoch) {
    if (epoch < 0) return false;
    int64_t offset{};
    if (!local_utc_offset(static_cast<std::time_t>(epoch), offset)) return false;
    return set_current_rtc_local(epoch + offset);
}

bool core::set_current_rtc_local(i64 local_seconds) {
    if (local_seconds < 0) return false;
    const i64 days = local_seconds / 86400, seconds = local_seconds % 86400;
    const i64 z = days + 719468, era = z / 146097, doe = z - era * 146097;
    const i64 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const i64 doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    const i64 month = mp < 10 ? mp + 3 : mp - 9;
    JSM_RTC &pio = pios.rtc.rtc;
    pio.user.year = static_cast<u16>(yoe + era * 400 + (month <= 2));
    pio.user.month = static_cast<u8>(month);
    pio.user.day = static_cast<u8>(doy - (153 * mp + 2) / 5 + 1);
    pio.user.hour = static_cast<u8>(seconds / 3600);
    pio.user.minute = static_cast<u8>(seconds / 60 % 60);
    pio.user.second = static_cast<u8>(seconds % 60);
    pio.user.weekday = static_cast<u8>((days + 4) % 7); // 1970-01-01 was a Thursday
    pio.source = RTC_SOURCE_USER;
    pio.wall_valid = true;
    pio.reseed = true;
    sync_rtc_pio();
    return true;
}

// The BIOS validates CMOS 0x10-0x2D against the checksum at 0x2E (big-endian).
void core::cmos_checksum()
{
    u8 *nv = cmos.ram;
    u16 sum = 0;
    for (u32 i = 0x10; i <= 0x2D; i++) sum = static_cast<u16>(sum + nv[i]);
    nv[0x2E] = static_cast<u8>(sum >> 8);
    nv[0x2F] = static_cast<u8>(sum & 0xFF);
    cmos.mark_dirty();
}

// The AT fixed-disk types. The BIOS carries the same table and indexes it by the CMOS type byte;
// INT 13h reads past the end of a disk that disagrees.
const core::at_disk_type &core::pick_disk_type() const
{
    static constexpr at_disk_type types[] = {
        {46, 1024, 15, 17}, // 127.5MB -- the largest entry this BIOS's table carries. There is no
        {17, 977, 5, 17}, // 42.5MB
        {1, 306, 4, 17}, // 10MB
    };
    const u64 have = ata.image_size / 512;
    for (const auto &t : types)
        if (have >= static_cast<u64>(t.cyls) * t.heads * t.spt) return t;
    return types[std::size(types) - 1];
}

void core::configure_disk_geometry() {
    const u64 sectors = ata.image_size / 512;
    if (bios_type != bios_kind::micronics && sectors) {
        ata.heads = 16;
        ata.spt = 63;
        ata.cyls = static_cast<u32>((sectors + ata.heads * ata.spt - 1) /
                                    (ata.heads * ata.spt));
        ata.cyls = std::min<u32>(ata.cyls, 65535);
        return;
    }
    const at_disk_type &disk = pick_disk_type();
    ata.cyls = disk.cyls;
    ata.heads = disk.heads;
    ata.spt = disk.spt;
}

// Classic AT fixed-disk description: type byte 12h, extended type 47 "user defined" in 19h,
// geometry at 1Bh-23h. Windows' hardware detection DetectESDI consults byte 12h to decide whether
// an IDE controller is worth probing; with it zero the controller is never created, leaving the OS
// on INT 13h compatibility disk access and unable to see the CD-ROM.
void core::cmos_sync_fixed_disk_bytes()
{
    u8 *nv = cmos.ram;
    if (bios_type == bios_kind::micronics || bios_type == bios_kind::bx6 || !ata.present()) return;
    if ((nv[0x12] & 0xF0) != 0) return;
    nv[0x12] = 0xF0; // drive 0 present, type in byte 19h
    nv[0x19] = 47;
    const u32 cyls = std::min<u32>(ata.cyls, 0xFFFF);
    nv[0x1B] = cyls & 0xFF; nv[0x1C] = static_cast<u8>(cyls >> 8);
    nv[0x1D] = static_cast<u8>(ata.heads);
    nv[0x1E] = 0xFF; nv[0x1F] = 0xFF; // write precompensation: none
    nv[0x20] = static_cast<u8>(0xC0 | (ata.heads > 8 ? 8 : 0));
    nv[0x21] = cyls & 0xFF; nv[0x22] = static_cast<u8>(cyls >> 8); // landing zone
    nv[0x23] = static_cast<u8>(ata.spt);
    cmos_checksum();
}

void core::cmos_defaults()
{
    if (bios_type == bios_kind::bx6) return;
    u8 *nv = cmos.ram;

    bool blank = true;
    for (u32 i = 0x10; i <= 0x2F; i++)
        if (nv[i]) { blank = false; break; }

    if (blank && bios_type != bios_kind::micronics) {
        // An emulator BIOS finds the drives itself over ATA; what it does read is the memory sizing
        // and the boot order.
        nv[0x10] = 0x40; // floppy A: 1.44M 3.5"
        nv[0x14] = 0x05; // equipment: floppy present, 80x25 colour
        const u32 base_kb = 640, ext_kb = (RAM_size / 1024) > 1024 ? (RAM_size / 1024) - 1024 : 0;
        nv[0x15] = base_kb & 0xFF;      nv[0x16] = base_kb >> 8;
        nv[0x17] = ext_kb & 0xFF;       nv[0x18] = static_cast<u8>(ext_kb >> 8);
        nv[0x30] = ext_kb & 0xFF;       nv[0x31] = static_cast<u8>(ext_kb >> 8);
        // memory above 16 MB, in 64 KB units: the only place a >16 MB machine is reported
        { const u32 over = RAM_size > 0x1000000 ? (RAM_size - 0x1000000) / 65536 : 0;
          nv[0x34] = over & 0xFF;       nv[0x35] = static_cast<u8>(over >> 8); }
        nv[0x39] = 0x00; // ATA translation: none (LBA as reported)
        // boot order, low nibble first: 1 floppy, 2 hard disk, 3 CD-ROM.
        nv[0x3D] = boot_cdrom ? 0x23 : 0x12;
        nv[0x38] = boot_cdrom ? 0x10 : 0x30; // third device
        nv[0x32] = 0x20; // century
        cmos_checksum();
        return;
    }

    if (bios_type != bios_kind::micronics && nv[0x3D] == 0x21)
        nv[0x3D] = 0x12;
    { const u8 want3d = boot_cdrom ? 0x23 : 0x12, want38 = boot_cdrom ? 0x10 : 0x30;
      if (nv[0x3D] != want3d || nv[0x38] != want38) { nv[0x3D] = want3d; nv[0x38] = want38; cmos_checksum(); } }

    if (blank) {
        nv[0x10] = 0x40; // floppy A: type 4 (1.44M 3.5")
        // Fixed disk 0. Types above 15 do not fit the nibble: 0xF there means "see byte 0x19".
        const at_disk_type &d = pick_disk_type();
        nv[0x12] = d.type <= 15 ? static_cast<u8>(d.type << 4) : 0xF0;
        if (d.type > 15) nv[0x19] = d.type;
        nv[0x14] = 0x33; // equipment: one floppy, 387, COM1 present
        nv[0x32] = 0x19; // century (outside the checksummed range)

        // Bytes this Micronics BIOS insists on that are not part of the documented AT layout: with
        // any of them cleared POST stops at "Entering System SETUP due to invalid config
        // information", and without 0x2A bit 0 it boots but DOS reports "Invalid drive C:".
        nv[0x23] = 0x40;
        nv[0x2A] = 0x01;
        nv[0x33] = 0x80;
        nv[0x34] = 0x14; nv[0x35] = 0x20; nv[0x36] = 0x02; nv[0x39] = 0x92;
    }

    // A stored memory size that no longer matches is a "config change" to POST, which stops for SETUP.
    u32 ext = RAM_size > 0x100000 ? (RAM_size - 0x100000) / 1024 : 0;
    if (ext > 0xFFFF) ext = 0xFFFF;
    const u8 lo = static_cast<u8>(ext & 0xFF), hi = static_cast<u8>(ext >> 8);
    if (blank || nv[0x15] != 0x80 || nv[0x16] != 0x02 || nv[0x17] != lo || nv[0x18] != hi) {
        nv[0x15] = 0x80; nv[0x16] = 0x02; // 640 KB base memory
        nv[0x17] = lo; nv[0x18] = hi;
        nv[0x30] = lo; nv[0x31] = hi; // POST keeps a second extended-size copy
        if (bios_type != bios_kind::micronics) { // Micronics: 34h/35h are its own required bytes
            const u32 over = RAM_size > 0x1000000 ? (RAM_size - 0x1000000) / 65536 : 0;
            nv[0x34] = over & 0xFF; nv[0x35] = static_cast<u8>(over >> 8); // above 16 MB, 64 KB units
        }
        cmos_checksum();
    }
}

} // namespace PC
