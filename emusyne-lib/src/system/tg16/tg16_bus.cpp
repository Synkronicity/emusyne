//
// Created by . on 6/18/25.
//

#include <cassert>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "tg16_bus.h"

namespace TG16 {
u8 core::bus_read(u32 addr, u8 old, bool has_effect)
{
    // Address bit 8 mirrors the Arcade Card register window; banks 40-43
    // alias the four data ports for HuC6280 block transfers.
    if ((addr & 0x1FFE00) == 0x1FFA00)
        return is_arcade_card ? arcade.read(addr & 0xFF, has_effect) : old;
    if (is_arcade_card && addr >= 0x80000 && addr < 0x88000)
        return arcade.read(((addr >> 13) & 3) << 4, has_effect);
    if (addr >= 0x1FE000) {
        if (addr < 0x1FE400) {
            if (is_sgx) return vpc.read(addr & 0x1F, old, has_effect);
            return vdc0.read(addr, old, has_effect);
        }
        else if (addr < 0x1FE800) {
            return vce.read(addr, old, has_effect);
        }
        else if (is_cd && addr >= 0x1FF800) {
            return cdrom.read(addr, old, has_effect);
        }
        return 0xFF; // open bus: unmapped hardware-page reads
    }
    if (is_cd && addr >= CDROM_RAM_BASE && addr < CDROM_RAM_BASE + CDROM_RAM_SIZE) {
        return cdrom_ram[addr - CDROM_RAM_BASE];
    }
    if (is_cd && addr >= BRAM_BASE && addr < BRAM_BASE + 0x2000) {
        if (!cdrom.bram_unlocked || !bram_store || !bram_store->ready_to_use || !bram_store->data) return 0xFF;
        u32 offset = addr - BRAM_BASE;
        if (offset < BRAM_SIZE) return static_cast<u8 *>(bram_store->data)[offset];
        return 0xFF;
    }
    if (is_cd && bios_size > 0 && addr < bios_size) {
        return BIOS[addr];
    }
    if (is_cd && bios_size == 0 && addr < 0x40000) {
        static bool warned = false;
        if (!warned) { warned = true; printf("\nTG16CD: BIOS NOT LOADED - addr %06X returns 0", addr); }
    }
    if (!is_cd && addr < 0x100000) return cart.read(addr, old);
    else if (!is_cd && (addr >= 0x1EE000) && (addr < 0x1F0000)) {
        return cart.read_SRAM(addr);
    }
    else if ((addr >= 0x1F0000) && (addr <= 0x1F8000)) {
        return RAM[addr & (is_sgx ? 0x7FFF : 0x1FFF)];
    }

    printf("\nUnserviced bus read addr:%06x", addr);
    return 0;
}

template<bool do_debug>
void core::bus_write(u32 addr, u8 val)
{
    if ((addr & 0x1FFE00) == 0x1FFA00) {
        if (is_arcade_card) arcade.write(addr & 0xFF, val);
        return;
    }
    if (is_arcade_card && addr >= 0x80000 && addr < 0x88000) {
        arcade.write(((addr >> 13) & 3) << 4, val);
        return;
    }
    if (addr >= 0x1FE000) {
        if (addr < 0x1FE400) {
            if (is_sgx) {
                u8 ir = cpu.regs.IR;
                if (ir == 0x03 || ir == 0x13 || ir == 0x23) { vpc.store<do_debug>(addr & 3, val); return; }
                vpc.write<do_debug>(addr & 0x1F, val);
                return;
            }
            return vdc0.write<do_debug>(addr, val);
        }
        else if (addr < 0x1FE800) {
            return vce.write<do_debug>(addr, val);
        }
        else if (is_cd && addr >= 0x1FF800) {
            cdrom.write(addr, val);
            return;
        }
        assert(1==2);
        printf("\nWHAT22");
        return;
    }
    if (is_cd && addr >= CDROM_RAM_BASE && addr < CDROM_RAM_BASE + CDROM_RAM_SIZE) {
        cdrom_ram[addr - CDROM_RAM_BASE] = val;
        return;
    }
    if (is_cd && addr >= BRAM_BASE && addr < BRAM_BASE + 0x2000) {
        if (!cdrom.bram_unlocked || !bram_store || !bram_store->ready_to_use || !bram_store->data) return;
        u32 offset = addr - BRAM_BASE;
        if (offset < BRAM_SIZE) {
            static_cast<u8 *>(bram_store->data)[offset] = val;
            bram_store->dirty = true;
        }
        return;
    }
    if (!is_cd && addr < 0x100000) return cart.write(addr, val);
    else if (!is_cd && (addr >= 0x1EE000) && (addr < 0x1F0000)) {
        cart.write_SRAM(addr, val);
        return;
    }
    else if ((addr >= 0x1F0000) && (addr <= 0x1F8000)) {
        RAM[addr & (is_sgx ? 0x7FFF : 0x1FFF)] = val;
        return;
    }

    printf("\nUnserviced bus write addr%06x val:%02x", addr, val);
}


u8 core::huc_read_mem(void *ptr, u32 addr, u8 old, bool has_effect)
{
    auto *th = static_cast<core *>(ptr);
    return th->bus_read(addr, old, has_effect);
}

template<bool do_debug>
void core::huc_write_mem(void *ptr, u32 addr, u8 val)
{
    auto *th = static_cast<core *>(ptr);
    th->bus_write<do_debug>(addr, val);
}

template void core::huc_write_mem<false>(void *ptr, u32 addr, u8 val);
template void core::huc_write_mem<true>(void *ptr, u32 addr, u8 val);

void core::select_debug_handlers(bool do_debug)
{
    cpu.write_func = do_debug ? &huc_write_mem<true> : &huc_write_mem<false>;
}

u8 core::huc_read_io(void *ptr)
{
    auto *th = static_cast<core *>(ptr);
    // Bits 0-3 = joypad; 4-5 always read 1; bit6 = 0 to identify as a TurboGrafx-16;
    // bit7 = add-on.
    u8 data = th->controller_port.read_data() & 0x0F;
    data |= 0x30;
    if (!th->is_cd) data |= 0x80;
    return data;
}

void core::huc_write_io(void *ptr, u8 val)
{
    auto *th = static_cast<core *>(ptr);
    th->controller_port.write_data(val & 3);
}
}
