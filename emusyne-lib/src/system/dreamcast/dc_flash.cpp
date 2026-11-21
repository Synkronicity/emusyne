#include <cstring>

#include "helpers/multisize_memaccess.h"
#include "dc_bus.h"

namespace DREAMCAST {

u64 FLASH::read(u32 addr, u8 sz) {
    //*success = true;
    u32 full_addr = addr;
    addr &= 0x1FFFF;
    u8 *m = mem ? mem : buf.ptr;
    u64 v = cR[sz](m, addr);

    // The factory partition's region/language/broadcast bytes are overridden by settings. Patch them
    // into the result for ANY access size: the boot ROM reads the region as a 4-byte access at 0x1A000,
    // so a byte-only override is missed and it would see the factory value
    // for an import disc). Mirrors Flycast writing these into the flash image.
    auto patch = [&](u32 ra, u8 byte) {
        if (ra >= addr && ra < addr + sz) {
            u32 shift = (ra - addr) * 8;
            v = (v & ~(static_cast<u64>(0xFF) << shift)) | (static_cast<u64>(byte) << shift);
        }
    };
    if (bus->settings.region <= 2) {
        patch(0x1A002, '0' + bus->settings.region);
        patch(0x1A0A2, '0' + bus->settings.region);
    }
    if (bus->settings.language <= 5) {
        patch(0x1A003, '0' + bus->settings.language);
        patch(0x1A0A3, '0' + bus->settings.language);
    }
    if (bus->settings.broadcast <= 3) {
        patch(0x1A004, '0' + bus->settings.broadcast);
        patch(0x1A0A4, '0' + bus->settings.broadcast);
    }
    return v;
}

void FLASH::ensure_bound() {
    persistent_store &ps = bus->pios.flash.nvram.store;
    if (ps.ready_to_use && ps.data) mem = static_cast<u8 *>(ps.data);
}

// DC flash block CRC (CCITT-ish, over the first 62 bytes of a 64-byte block). From Flycast.
static u16 dc_flash_crc(const u8 *buf) {
    i32 n = 0xFFFF;
    for (i32 i = 0; i < 62; i++) {
        n ^= (buf[i] << 8);
        for (i32 c = 0; c < 8; c++) n = (n & 0x8000) ? ((n << 1) ^ 4129) : (n << 1);
    }
    return static_cast<u16>(~n & 0xFFFF);
}

// Ensure the flash USER partition (0x1C000, 16KB) holds a valid syscfg block with autostart=1 and
// the current RTC time, so the BIOS treats the console as configured and skips the Set Date/Time
// setup (it would otherwise overwrite the RTC). Mirrors Flycast fixUpDCFlash / WriteBlock. The USER
// partition is block-allocated: block0 = "KATANA_FLASH____" header, blocks 1..254 = data, block255
// = allocation bitmap. We write the syscfg as data block 1. Runs once, after the store is bound and
// the RTC is seeded; persists via the store (dirty), so later boots find it already valid.
void FLASH::fixup() {
    u8 *m = mem ? mem : buf.ptr;
    if (!m) return;
    constexpr u32 OFF = 0x1C000, SZ = 0x4000, BLK = 0x40, BITMAP = 255;
    // Overwrite unconditionally: the syscfg's "last set time" must equal the RTC we seeded, or the
    // BIOS treats the clock as un-set and runs Set Date/Time
    // ~year 2000). Rewriting it every boot with time = current RTC is what Flycast does.
    memset(m + OFF, 0xFF, SZ); // erase USER partition
    memcpy(m + OFF, "KATANA_FLASH____", 16); // block 0: partition header
    m[OFF + 16] = 2; // part_id = FLASH_PT_USER
    m[OFF + 17] = 0; // version

    u8 blk[BLK];
    memset(blk, 0xFF, sizeof(blk));
    u32 now = bus->rtc.base; // absolute wall-clock base
    blk[0] = 0x05; blk[1] = 0x00; // block_id = SYSCFG
    blk[2] = now & 0xFF; blk[3] = (now >> 8) & 0xFF; // time_lo
    blk[4] = (now >> 16) & 0xFF; blk[5] = (now >> 24) & 0xFF; // time_hi
    blk[6] = 0; // time_zone
    blk[7] = (bus->settings.language <= 5) ? static_cast<u8>(bus->settings.language) : 1; // BIOS UI language
    blk[8] = 1; // audio: 0 = mono, 1 = stereo (KOS flashrom syscfg). Hardware default is stereo;
                // this block is rewritten every boot, so 0 here forced every syscfg-honoring game to mono.
    blk[9] = 1; // autostart -> BIOS boots the disc without the menu
    u16 crc = dc_flash_crc(blk);
    blk[62] = crc & 0xFF;
    blk[63] = (crc >> 8) & 0xFF;
    memcpy(m + OFF + 1 * BLK, blk, BLK); // data block 1 = syscfg

    u8 *bm = m + OFF + BITMAP * BLK; // block 255: allocation bitmap
    memset(bm, 0xFF, BLK);
    bm[0] = 0x7F; // mark phys block 1 allocated (clear bit 0x80)

    bus->pios.flash.nvram.store.dirty = true;
}

// AMD/JEDEC flash write command FSM (ported from reicast DCFlashChip). The BIOS uses this to save
// system settings (date/time, language) into the flash; without it the settings-save hit the
// unmapped-write breakpoint. Program ANDs (flash only clears bits); erase fills 0xFF. 16KB sectors.
void FLASH::write(u32 addr, u8 val) {
    u8 *m = mem ? mem : buf.ptr;
    if (!m) return;
    addr &= 0x1FFFF;
    u8 v = val & 0xFF;
    auto set_dirty = [&] { bus->pios.flash.nvram.store.dirty = true; };
    switch (state) {
        case 0: // normal
            if (v == 0xF0 || v == 0xFF) state = 0; // reset
            else if (v == 0xAA && ((addr & 0xFFF) == 0x555 || (addr & 0xFFF) == 0xAAA)) state = 1;
            break;
        case 1: // got AA
            if (v == 0x55 && ((addr & 0xFFFF) == 0x2AAA || (addr & 0xFFF) == 0x2AA || (addr & 0xFFF) == 0x555)) state = 2;
            else state = 0;
            break;
        case 2: // got AA,55 -> command
            if (v == 0xA0 && ((addr & 0xFFFF) == 0x5555 || (addr & 0xFFF) == 0x555 || (addr & 0xFFF) == 0xAAA)) state = 3; // byte program
            else if (v == 0x80 && ((addr & 0xFFFF) == 0x5555 || (addr & 0xFFF) == 0x555 || (addr & 0xFFF) == 0xAAA)) state = 4; // erase setup
            else state = 0;
            break;
        case 3: // byte program
            m[addr] &= v;
            set_dirty();
            state = 0;
            break;
        case 4: // erase: got 80, expect AA
            if (v == 0xAA && ((addr & 0xFFF) == 0x555 || (addr & 0xFFF) == 0xAAA)) state = 5;
            else state = 0;
            break;
        case 5: // erase: got 80,AA, expect 55
            if (v == 0x55 && ((addr & 0xFFFF) == 0x2AAA || (addr & 0xFFF) == 0x2AA || (addr & 0xFFF) == 0x555)) state = 6;
            else state = 0;
            break;
        case 6: // erase command
            if (v == 0x10) { // chip erase
                memset(m, 0xFF, buf.sz);
                set_dirty();
            } else if (v == 0x30) { // sector erase
                memset(&m[addr & ~0x3FFFu], 0xFF, 0x4000);
                set_dirty();
            }
            state = 0;
            break;
        default: state = 0; break;
    }
}

}
