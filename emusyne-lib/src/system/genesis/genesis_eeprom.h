#pragma once
#include "helpers/int.h"

namespace genesis {

enum eeprom_kind {
    ee_none,
    ee_x24c01,
    ee_m24c01,
    ee_m24c02,
    ee_m24c04,
    ee_m24c08,
    ee_m24c16,
    ee_m24c32,
    ee_m24c64,
    ee_m24c65,
};

struct I2C_EEPROM {
    struct line {
        u8 latch{1};
        u8 value{1};
        bool hi() const { return latch && value; }
        bool fall() const { return latch && !value; }
        bool rise() const { return !latch && value; }
        bool get() const { return value; }
        void set(bool v) { latch = value; value = v; }
    };
    enum phase { ph_standby, ph_device, ph_bank, ph_address, ph_read, ph_write };

    eeprom_kind kind{ee_none};
    phase mode{ph_standby};
    line clock;
    line data;
    u8 counter{}, device{}, bank{}, address{}, input{}, output{}, response{};
    bool writable{true};
    bool dirtied{};

    u8 *mem{};
    u32 mem_size{};

    void power();
    bool read() const;
    void write();

private:
    u32 offset() const;
    bool select() const;
    bool load();
    bool store();
};

u32 eeprom_size_of(eeprom_kind k);

}
