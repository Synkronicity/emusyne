//
// Created by . on 6/1/24.
//

#pragma once
#include "helpers/int.h"
#include "helpers/buf.h"
#include "genesis_eeprom.h"

namespace genesis {

enum cart_kinds {
    sc_invalid,
    sc_genesis,
    sc_32x,
    sc_everdrive,
    sc_ssf,
    sc_megawifi,
    sc_pico,
    sc_tera68k,
    sc_tera286,
};

enum cart_devices_supported {
    scd_cnt_3button,
    scd_cnt_6button,
    scd_cnt_master_system,
    scd_analog_joystick,
    scd_multitap,
    scd_lightgun,
    scd_activator,
    scd_mouse,
    scd_trackball,
    scd_tablet,
    scd_paddle,
    scd_keyboard_or_keypad,
    scd_rs_232,
    scd_printer,
    scd_segacd,
    scd_floppy,
    scd_download,
    scd_none,
};

enum cart_extra_RAM_kind {
    sce_none,
    sce_16bit,
    sce_8bit_even,
    sce_8bit_odd,
};

struct CART {
    CART();
    BUF ROM{};

private:
    void write_RAM8(u32 addr, u32 val);
    void write_RAM16(u32 addr, u32 val);
    u8 read_RAM8(u32 addr);
    u16 read_RAM16(u32 addr);
    char *eval_cart_RAM(char *tptr);

public:
    u32 RAM_mask{};
    u32 RAM_present{};
    u32 RAM_always_on{};
    u32 RAM_size{};
    u32 RAM_persists{};

    struct {
        char copyright[17]{};
        char title_domestic[49]{};
        char title_overseas[49]{};
        char serial_number[15]{};

        u16 rom_checksum{};

        u32 num_devices_supported{};
        cart_devices_supported devices_supported[16]{};

        u32 rom_addr_start{};
        u32 rom_addr_end{};

        u32 ram_addr_start{};
        u32 ram_addr_end{};

        u32 extra_ram_addr_start{};
        u32 extra_ram_addr_end{};
        u32 extra_ram_is_eeprom{};
        cart_extra_RAM_kind extra_ram_kind{};

        u32 region_japan{};
        u32 region_europe{};
        u32 region_usa{};
    } header{};

    u32 bank_offset[8]{};
    bool ssf_rom_writable{}; // Everdrive Extended-SSF CTRL0.W: ROM banks act as writable RAM

    // Everdrive Extended-SSF: bank 31 is reserved; its upper 256K is battery-backed save SRAM.
    persistent_store *ssf_sram31{};
    bool ssf_bank31_hit(u32 addr_in_4MB, u32 &sram_off) const {
        if (kind != sc_ssf || !ssf_sram31 || !ssf_sram31->ready_to_use) return false;
        if (bank_offset[(addr_in_4MB >> 19) & 7] != (31u << 19)) return false;
        const u32 saddr = addr_in_4MB & 0x7FFFF;
        if (saddr < 0x40000) return false;
        sram_off = (saddr - 0x40000) & 0x3FFFF;
        return true;
    }

    cart_kinds kind{};

    bool sf004{};
    u8 sf004_mode{}, sf004_lock{}, sf004_ram_enable{}, sf004_base{};
    void sf004_reset();
    u16 sf004_read(u32 addr, u32 mask);
    void sf004_write(u32 addr, u32 mask, u32 val);
    u16 sf004_read_time() const { return static_cast<u16>(sf004_base << 4); }

    persistent_store *SRAM{};

    bool eeprom_present{};
    u32 eeprom_addr{0x200000};
    u8 ee_rsda{}, ee_wsda{}, ee_wscl{};
    bool ee_enable{};
    I2C_EEPROM eeprom{};

    bool eeprom_read_active(u32 addr) const { return eeprom_present && ee_enable && (addr == eeprom_addr); }
    bool eeprom_present_ready();
    u16 eeprom_read(u32 mask, u16 old);
    void eeprom_write(u32 mask, u32 val);
    void setup_eeprom(physical_io_device *pio);
    void reset_eeprom();

    u16 read(u32 addr, u32 mask, bool has_effect, bool SRAM_enable);
    void write(u32 addr, u32 mask, u32 val, bool SRAM_enable);
    bool load_ROM_from_RAM(char *fil, size_t fil_sz, physical_io_device *pio, bool *SRAM_enable);
};


}
