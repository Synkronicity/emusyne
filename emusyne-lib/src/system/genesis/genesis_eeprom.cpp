#include <cstdio>
#include <cstring>

#include "helpers/physical_io.h"
#include "genesis_cart.h"

#define flprintf(...) (void)0

namespace genesis {

static constexpr u8 EE_ACK = 0;

u32 eeprom_size_of(eeprom_kind k)
{
    switch (k) {
        case ee_x24c01: return 128;
        case ee_m24c01: return 128;
        case ee_m24c02: return 256;
        case ee_m24c04: return 512;
        case ee_m24c08: return 1024;
        case ee_m24c16: return 2048;
        case ee_m24c32: return 4096;
        case ee_m24c64: return 8192;
        case ee_m24c65: return 8192;
        default: return 0;
    }
}

void I2C_EEPROM::power()
{
    mode = ph_standby;
    clock = {};
    data = {};
    counter = 0;
    device = 0xA0;
    bank = 0;
    address = 0;
    input = 0;
    output = 0;
    response = EE_ACK;
    writable = true;
}

bool I2C_EEPROM::select() const
{
    return (device >> 4) == 0b1010 ? EE_ACK : !EE_ACK;
}

u32 I2C_EEPROM::offset() const
{
    if (kind == ee_x24c01) return address >> 1;
    if (kind <= ee_m24c16) return (device >> 1 << 8) | address;
    return (device >> 1 << 16) | (bank << 8) | address;
}

bool I2C_EEPROM::load()
{
    if ((device >> 4) != 0b1010) return !EE_ACK;
    output = mem ? mem[offset() & (mem_size - 1)] : 0xFF;
    return EE_ACK;
}

bool I2C_EEPROM::store()
{
    if ((device >> 4) != 0b1010) return !EE_ACK;
    if (!writable) return !EE_ACK;
    if (mem) {
        mem[offset() & (mem_size - 1)] = input;
        dirtied = true;
    }
    return EE_ACK;
}

bool I2C_EEPROM::read() const
{
    if (mode == ph_standby) return data.get();
    return response;
}

void I2C_EEPROM::write()
{
    phase cur = mode;

    if (clock.hi()) {
        if (data.fall()) {
            counter = 0;
            mode = (kind == ee_x24c01) ? ph_address : ph_device;
        } else if (data.rise()) {
            counter = 0;
            mode = ph_standby;
        }
    }

    if (clock.fall()) {
        if (counter++ > 8) counter = 1;
    }

    if (clock.rise()) {
        switch (cur) {
            case ph_device:
                if (counter <= 8) {
                    device = (device << 1) | data.get();
                } else if (select() != EE_ACK) {
                    mode = ph_standby;
                } else if (device & 1) {
                    mode = ph_read;
                    response = load();
                } else {
                    mode = (kind <= ee_m24c16) ? ph_address : ph_bank;
                    response = EE_ACK;
                }
                break;
            case ph_bank:
                if (counter <= 8) {
                    bank = (bank << 1) | data.get();
                } else {
                    mode = ph_address;
                    response = EE_ACK;
                }
                break;
            case ph_address:
                if (counter <= 8) {
                    address = (address << 1) | data.get();
                } else if (kind == ee_x24c01 && (address & 1)) {
                    mode = ph_read;
                    response = load();
                } else {
                    mode = ph_write;
                    response = EE_ACK;
                }
                break;
            case ph_read:
                if (counter <= 8) {
                    response = output >> (8 - counter);
                } else if (data.get() == EE_ACK) {
                    address += (kind == ee_x24c01) ? 2 : 1;
                    if (!address) bank++;
                    response = load();
                } else {
                    mode = ph_standby;
                }
                break;
            case ph_write:
                if (counter <= 8) {
                    input = (input << 1) | data.get();
                } else {
                    response = store();
                    address += (kind == ee_x24c01) ? 2 : 1;
                    if (!address) bank++;
                }
                break;
            default:
                break;
        }
    }
}

bool CART::eeprom_present_ready()
{
    if (!SRAM || !SRAM->ready_to_use) return false;
    eeprom.mem = static_cast<u8 *>(SRAM->data);
    eeprom.mem_size = eeprom_size_of(eeprom.kind);
    return true;
}

u16 CART::eeprom_read(u32 mask, u16 old)
{
    if (!eeprom_present_ready()) return old & mask;
    const bool upper = mask & 0xFF00;
    const bool lower = mask & 0x00FF;
    u16 v = old;
    const bool sda = eeprom.read();
    if (upper && (ee_rsda >> 3) == 1) v = (v & ~(1u << ee_rsda)) | (sda << ee_rsda);
    if (lower && (ee_rsda >> 3) == 0) v = (v & ~(1u << ee_rsda)) | (sda << ee_rsda);
    flprintf("\nEE R %04x sda=%d", v & mask, sda);
    return v & mask;
}

void CART::eeprom_write(u32 mask, u32 val)
{
    const bool upper = mask & 0xFF00;
    const bool lower = mask & 0x00FF;

    if (ee_wscl == 8 && upper && lower) {
        ee_enable = !(val & 1);
        return;
    }
    if (!eeprom_present_ready()) return;

    if (upper && (ee_wscl >> 3) == 1) eeprom.clock.set((val >> ee_wscl) & 1);
    if (upper && (ee_wsda >> 3) == 1) eeprom.data.set((val >> ee_wsda) & 1);
    if (lower && (ee_wscl >> 3) == 0) eeprom.clock.set((val >> ee_wscl) & 1);
    if (lower && (ee_wsda >> 3) == 0) eeprom.data.set((val >> ee_wsda) & 1);
    eeprom.write();
    if (eeprom.dirtied) {
        SRAM->dirty = true;
        eeprom.dirtied = false;
    }
}

struct ee_entry {
    const char *serial;
    u16 checksum;
    eeprom_kind kind;
    u8 rsda, wsda, wscl;
};

static const ee_entry ee_db[] = {
    {"GM T-081276 00", 0x7651, ee_m24c02, 0, 0, 8},
    {"GM T-81406 -00", 0xCC3F, ee_m24c04, 0, 0, 8},
    {"GM T-81406 -00", 0x16B2, ee_m24c04, 0, 0, 8},
    {"GM T-081586-00", 0x3DE6, ee_m24c16, 0, 0, 8},
    {"GM T-81476 -00", 0xCB78, ee_m24c65, 0, 0, 8},
    {"GM T-81576 -00", 0x6DD9, ee_m24c65, 0, 0, 8},
    {"GM T-8104B -00", 0xDB97, ee_m24c04, 0, 0, 8},
    {"GM T-8102B -00", 0xDFE4, ee_m24c02, 0, 0, 8},
    {"GM T-50606 -00", 0x8512, ee_x24c01, 7, 7, 6},
    {"GM MK-1215 -00", 0x760F, ee_x24c01, 0, 0, 1},
    {"GM MK-1228 -00", 0x7270, ee_x24c01, 0, 0, 1},
    {"GM T-50446 -00", 0xA107, ee_x24c01, 7, 7, 6},
    {"GM T-50516 -00", 0x5807, ee_x24c01, 7, 7, 6},
    {"GM T-50396 -00", 0x2799, ee_x24c01, 7, 7, 6},
    {"GM T-50396 -01", 0xFA57, ee_x24c01, 7, 7, 6},
    {"GM T-50176 -00", 0x8B9F, ee_x24c01, 7, 7, 6},
    {"MK 00001211-00", 0xB939, ee_x24c01, 0, 0, 1},
    {"GM G-4060  -00", 0x9D79, ee_x24c01, 0, 0, 1},
    {"GM T-081326 00", 0x694F, ee_m24c02, 1, 0, 1},
    {"GM T-081326 01", 0xBFA9, ee_m24c02, 1, 0, 1},
    {"GM 00000000-00", 0x168B, ee_m24c08, 7, 0, 1},
    {"GM 00000000-00", 0x165E, ee_m24c16, 7, 0, 1},
};

void CART::reset_eeprom()
{
    if (!eeprom_present) return;
    eeprom.power();
    ee_enable = (ee_wscl != 8);
}

void CART::setup_eeprom(physical_io_device *pio)
{
    const ee_entry *hit = nullptr;
    for (const auto &e : ee_db) {
        if (e.checksum == header.rom_checksum && strncmp(e.serial, header.serial_number, 14) == 0) {
            hit = &e;
            break;
        }
    }
    if (!hit) return;

    eeprom_present = true;
    eeprom_addr = 0x200000;
    ee_rsda = hit->rsda;
    ee_wsda = hit->wsda;
    ee_wscl = hit->wscl;
    ee_enable = (hit->wscl != 8);
    eeprom.kind = hit->kind;
    eeprom.mem_size = eeprom_size_of(hit->kind);
    eeprom.power();

    RAM_present = 0;
    RAM_size = 0;
    pio->cartridge_port.SRAM.requested_size = eeprom.mem_size;
    pio->cartridge_port.SRAM.ready_to_use = 0;
    pio->cartridge_port.SRAM.fill_value = 0xFF;
    pio->cartridge_port.SRAM.dirty = false;
    snprintf(pio->cartridge_port.SRAM.ext, sizeof(pio->cartridge_port.SRAM.ext), "eeprom");
    printf("\nSerial EEPROM detected (%u bytes) for '%s'", eeprom.mem_size, header.serial_number);
}

}
