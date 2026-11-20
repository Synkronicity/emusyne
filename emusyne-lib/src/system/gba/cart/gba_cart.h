#pragma once

#include "helpers/int.h"
#include "helpers/buf.h"

struct scheduler_t;
namespace GBA {
    struct core;
}

namespace GBA::CART {

enum flash_kinds {
    FK_atmel,
    FK_macronix,
    FK_panasonic,
    FK_SST,
    FK_sanyo128k,
    FK_macronix128k,
    FK_other
};


enum flash_states {
    FS_idle,
    FS_get_id,
    FS_erase_4k,
    FS_write_byte,
    FS_await_bank
};

struct EEPROM {
    void serial_clear();
    void serial_add(u32 v);
    u32 addr_bus_size{};
    bool size_was_detected{true};
    u32 size_in_bytes{8192};
    u32 addr_mask{};

    u32 mode{1}; // STATE_GET_CMD

    u64 ready_at{0};

    struct {
        u64 data{};
        u32 sz{};
    } serial{};

    struct {
        u32 cur_bit_addr{};
    } cmd{};

};

struct FLASH {
    u32 cmd_loc{};
    flash_kinds kind{};
    flash_states state{};
    u32 flash_cmd[2]{};
    u32 bank_offset{};
    u32 last_cmd{};

    struct {
        u32 r55{};
        u32 r2a{};
    } regs{};
};

struct core {
    explicit core(GBA::core *parent) : gba(parent) {}
    GBA::core *gba;
    BUF ROM{};
    u32 last_read{};
    u32 prefetch_penalty() const;
    void prefetch_sim_advance(u64 now);
    void prefetch_tick(i32 clocks, i32 S);
    template<u8 sz, bool do_debug> static void write(GBA::core *gba, u32 addr, u8 access, u32 val);
    template<u8 sz, bool do_debug, bool peek> static u32 read_sram(GBA::core *gba, u32 addr, u8 access);
    template<u8 sz, bool do_debug> static void write_sram(GBA::core *gba, u32 addr, u8 access, u32 val);
    template<u8 sz, bool do_debug, bool peek> static u32 read(GBA::core *gba, u32 addr, u8 access);
    bool load_ROM_from_RAM(const char* fil, u64 fil_sz, physical_io_device *pio, u32 *SRAM_enable);

    void rtc_reset();
    void rtc_reschedule();
    void register_scheduler_callbacks(scheduler_t &s);

private:
    void write_RTC(u32 addr, u8 sz, u8 access, u32 val);
    void detect_RTC(const BUF *ROM);

    // S-3511A serial RTC, reached over the GPIO port
    void rtc_seed_from_host();
    void rtc_schedule_next();
    static void rtc_on_tick(void *ptr, u64 key, u64 clock, u32 jitter);
    void rtc_tick_second();

    // GPIO port at ROM 0x080000C4 data / 0xC6 direction / 0xC8 control
    u32 read_RTC(u32 addr, u8 sz) const;

    void rtc_write_cs(u8 level);
    void rtc_write_sck(u8 level);
    void rtc_write_sio(u8 level);
    u8 rtc_read_sio() const;
    void rtc_byte_complete();
    void rtc_latch_command();
    void rtc_load_out_byte();
    void rtc_store_in_byte();

    void init_eeprom();
    void write_eeprom(u32 addr, u8 sz, u8 access, u32 val);
    template<u8 sz, bool do_debug, bool peek> u32 read_eeprom(u32 addr, u8 access);
    void erase_flash();
    void write_flash_cmd(u32 addr, u32 cmd);
    template<u8 sz, bool do_debug, bool peek> u32 read_flash(u32 addr, u8 access);
    void write_flash(u32 addr, u8 sz, u8 access, u32 val);
    void finish_flash_cmd(u32 addr, u8 sz, u32 val);

public:
    struct {
        u32 mask{}, size{}, present{}, persists{};
        bool is_sram{};
        bool is_flash{};
        bool is_eeprom{};

        FLASH flash{};
        EEPROM eeprom{};
        persistent_store *store{};
    } RAM{};

    struct {
        u32 present{};

        // GPIO port: direction bit set = GBA drives the pin; read_enable low = write-only
        u8 gpio_data{};
        u8 gpio_direction{};
        bool gpio_read_enable{};

        // BCD registers; datetime = year, month, day, weekday, hour, minute, second
        u8 datetime[7]{};
        u8 status{};
        u8 alarm[2]{}; // hour, minute

        u8 cs{}, sck{}, sio{};
        u8 in_byte{}, out_byte{};
        u8 bit_pos{};
        u8 byte_pos{};
        bool cmd_active{};
        bool cmd_read{};
        u8 reg_select{};

        u64 sch_id{};
        bool sch_still{};
    } RTC{};

    struct {
        bool enable{false};
        bool was_disabled{};
        // Lazy sim state (see prefetch_sim_advance / prefetch_tick).
        // head  = next address the CPU will consume from the buffer;
        // fetch = next address the prefetcher will load (buffer holds fetch-head bytes;
        //         full at 16 = 8 half-words);
        // countdown = cycles until the in-flight half-word at fetch completes;
        // active    = unit has started counting since last reset (NBA: prefetch.active);
        // was_filled = buffer hit capacity; stall until empty (Mesen: WasFilled);
        // pf_clock  = master clock the unit was last advanced to.
        u32 head{};
        u32 fetch{};
        i32 countdown{};
        i32 duty{};
        bool active{};
        bool was_filled{};
        u64 pf_clock{};
    } prefetch{};
};

}
