#pragma once

#include "helpers/int.h"

#include <array>
#include <cstring>

namespace SST29EE010 {

// SST29EE010 1 Mbit (128K x 8) page-write EEPROM, the Abit BX6's BIOS part.
// Commands are JEDEC write cycles on A14-A0, 5555h/2AAAh; A16-A15 are don't care. A page write
// loads up to 128 bytes of one page (A16-A7) into the page buffer. Once no byte has been loaded for
// the byte-load time-out the internal write erases the page and programs it, so bytes that were
// not loaded read back FFh. Reads answer Data# Polling, DQ7 the complement of the last byte
// loaded, and Toggle Bit, DQ6 alternating, during a real write cycle.
// Software Data Protection is non-volatile. While it is on, a page load has to follow the
// AA/55/A0 sequence and any other write is ignored; the six-byte AA/55/80/AA/55/20 sequence turns
// it off and the next protected write turns it back on. Parts ship with it off, but a board whose
// BIOS has ever rewritten its ESCD has it on.
// SST29EE010/SST29LE010/SST29VE010 data sheet (S71061).
struct core {
    static constexpr u32 SIZE = 0x20000, PAGE = 128;
    static constexpr u8 MANUFACTURER_ID = 0xbf, DEVICE_ID = 0x07;
    static constexpr u64 BYTE_LOAD_TIMEOUT_NS = 200'000; // T_BLCO

    u8 *array{};
    void *owner{};
    void (*programmed)(void *owner, u32 offset, u32 size){};
    bool data_protection{true};

    // Power-on: back to reading the array. Protection is non-volatile.
    void reset() {
        commit();
        id_mode = armed = false;
        cycle = 0;
    }

    u8 read(u32 offset, u64 now_ns) {
        settle(now_ns);
        if (loading) {
            toggle ^= 0x40;
            return static_cast<u8>((~last_loaded & 0x80) | toggle);
        }
        offset &= SIZE - 1;
        if (id_mode) return offset & 1 ? DEVICE_ID : MANUFACTURER_ID;
        return array[offset];
    }

    void write(u32 offset, u8 value, u64 now_ns) {
        offset &= SIZE - 1;
        settle(now_ns);
        if (loading) {
            if ((offset & ~(PAGE - 1)) == page) {
                load(offset, value, now_ns);
                return;
            }
            commit(); // the loads of one write all fall in one page
        }
        if (armed) {
            armed = false;
            load(offset, value, now_ns);
            return;
        }
        if (command(offset & 0x7fff, value)) return;
        if (id_mode && value == 0xf0) { id_mode = false; return; } // the single-cycle reset
        if (!data_protection) load(offset, value, now_ns); // an unprotected page write
    }

private:
    bool id_mode{}, armed{}, loading{};
    u8 cycle{}; // command bytes: AA, 55, then 80, AA, 55 for the six-byte ones
    u8 last_loaded{}, toggle{};
    u32 page{};
    u64 last_load_ns{};
    std::array<u8, PAGE> buffer{};
    std::array<bool, PAGE> loaded{};

    bool command(u32 address, u8 value) {
        const u8 step = cycle;
        cycle = 0;
        if (step == 0 || step == 3) {
            if (address != 0x5555 || value != 0xaa) return false;
            cycle = step + 1;
            return true;
        }
        if (step == 1 || step == 4) {
            if (address != 0x2aaa || value != 0x55) return false;
            cycle = step + 1;
            return true;
        }
        if (address != 0x5555) return false;
        if (step == 2) {
            switch (value) {
                case 0xa0: data_protection = armed = true; return true; // protected page write
                case 0x90: id_mode = true; return true; // Software ID entry
                case 0xf0: id_mode = false; return true; // Software ID exit
                case 0x80: cycle = 3; return true; // a six-byte command
                default: return false;
            }
        }
        switch (value) {
            case 0x20: data_protection = false; return true; // unprotect
            case 0x60: id_mode = true; return true; // Software ID entry
            case 0x10: // chip erase
                std::memset(array, 0xff, SIZE);
                if (programmed) programmed(owner, 0, SIZE);
                return true;
            default: return false;
        }
    }

    void load(u32 offset, u8 value, u64 now_ns) {
        if (!loading) {
            loading = true;
            page = offset & ~(PAGE - 1);
            loaded.fill(false);
        }
        buffer[offset & (PAGE - 1)] = value;
        loaded[offset & (PAGE - 1)] = true;
        last_loaded = value;
        last_load_ns = now_ns;
    }

    void settle(u64 now_ns) {
        if (loading && now_ns - last_load_ns >= BYTE_LOAD_TIMEOUT_NS) commit();
    }

    void commit() {
        if (!loading) return;
        loading = false;
        for (u32 i = 0; i < PAGE; ++i) array[page + i] = loaded[i] ? buffer[i] : 0xff;
        if (programmed) programmed(owner, page, PAGE);
    }
};

} // namespace SST29EE010
