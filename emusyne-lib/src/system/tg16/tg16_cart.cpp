#include <cstring>
#include "helpers/debug.h"
#include "helpers/physical_io.h"
#include "tg16_cart.h"

namespace TG16 {
void CART::reset()
{

}

void CART::write(u32 addr, u8 val)
{
    // NEUTOPIA!!!
    //printf("\nWARN cart write %06x %02x", addr, val);
    /*if (addr == 0x02b802) {
        dbg_break("CARTWRITE", 0);
    }*/
    //dbg_break("WHATHO", 0);
}

u8 CART::read(u32 addr, u8 old) const {
    u32 bank = (addr >> 17) & 7;
    u32 inner = addr & 0x1FFFF;
    return ptrs[bank] ? ptrs[bank][inner] : old;
}

void CART::load_ROM_from_RAM(void *ptr, u64 sz, physical_io_device &pio)
{
    for (auto &bank : ptrs) bank = nullptr;
    ROM.del();
    if (!ptr || !sz) return;
    ROM.allocate(0x100000);
    u64 num_banks = (sz % 0x20000) ? 0 : sz / 0x20000;
    // 384, 512, 768...
    u32 offsets[8];
    switch(num_banks) {
        case 3: {
            // 384kb: 256 + 128x2
            static constexpr u32 o[8] = {0, 1, 0, 1, 2, 2, 2, 2};
            memcpy(offsets, o, sizeof(offsets));
            break; }
        case 4: {
            // 512kb: 256 + 256x3
            static constexpr u32 o[8] = {0, 1, 2, 3, 2, 3, 2, 3};
            memcpy(offsets, o, sizeof(offsets));
            break; }
        case 6: {
            // 768kb: 512 + 256x2
            static constexpr u32 o[8] = {0, 1, 2, 3, 4, 5, 4, 5};
            memcpy(offsets, o, sizeof(offsets));
            break;}
        default: {
            // Elsewise
            static constexpr u32 o[8] = {0, 1, 2, 3, 4, 5, 6, 7};
            memcpy(offsets, o, sizeof(offsets));
            break; }
    }
    for (u32 i = 0; i < 8; i++) {
        ptrs[i] = static_cast<u8 *>(ROM.ptr) + i * 0x20000;
        for (u32 j = 0; j < 0x20000; ++j)
            ptrs[i][j] = static_cast<const u8 *>(ptr)[(offsets[i] * 0x20000ULL + j) % sz];
    }
    SRAM = &pio.cartridge_port.SRAM;
    if (SRAM) {
        SRAM->persistent = true;
        SRAM->fill_value = 0xFF;
        SRAM->dirty = true;
        SRAM->requested_size = 8192;
    }
}

u8 CART::read_SRAM(u32 addr) const
{
    if (!SRAM || !SRAM->ready_to_use || !SRAM->data) return 0xFF;
    return static_cast<u8 *>(SRAM->data)[addr & 0x1FFF];
}

void CART::write_SRAM(u32 addr, u8 val)
{
    if (SRAM && SRAM->ready_to_use && SRAM->data) {
        static_cast<u8 *>(SRAM->data)[addr & 0x1FFF] = val;
        SRAM->dirty = true;
    }
}
}