#include "tg16_arcade_card.h"

namespace TG16 {
// bit 3 borrows 64 KiB on offset addition; bit 2 does not sign-extend the increment.
static constexpr u32 BASE_MASK = 0xFFFFFF;
static constexpr u32 RAM_MASK = 0x1FFFFF;
static constexpr u8 AUTO_INCREMENT = 1, INDEXED = 2, OFFSET_BORROW = 8, ADVANCE_BASE = 16;

u32 arcade_card::port::indexed_base() const
{
    return (base + offset - ((control & OFFSET_BORROW) ? 0x10000 : 0)) & BASE_MASK;
}

u32 arcade_card::port::address() const
{
    return ((control & INDEXED) ? indexed_base() : base) & RAM_MASK;
}

void arcade_card::port::advance()
{
    if (!(control & AUTO_INCREMENT)) return;
    if (control & ADVANCE_BASE) base = (base + increment) & BASE_MASK;
    else offset += increment;
}

void arcade_card::reset()
{
    for (auto &p : ports) p = {};
    shift_value = 0;
    shift_count = rotate_count = 0;
}

u8 arcade_card::read(u8 reg, bool has_effect)
{
    if (reg < 0x80) {
        auto &p = ports[(reg >> 4) & 3];
        const u8 field = reg & 15;
        if (field <= 1) {
            const u8 result = ram[p.address()];
            if (has_effect) p.advance();
            return result;
        }
        if (field <= 4) return p.base >> (8 * (field - 2));
        if (field <= 6) return p.offset >> (8 * (field - 5));
        if (field <= 8) return p.increment >> (8 * (field - 7));
        if (field == 9) return p.control;
        return 0xFF;
    }
    if (reg >= 0xE0 && reg <= 0xE3) return shift_value >> (8 * (reg - 0xE0));
    switch (reg) {
        case 0xE4: return shift_count;
        case 0xE5: return rotate_count;
        case 0xFC: case 0xFD: return 0;
        case 0xFE: return 0x10;
        case 0xFF: return 0x51;
        default: return 0xFF;
    }
}

static u32 replace_byte(u32 word, u32 byte, u8 value)
{
    const u32 shift = 8 * byte;
    return (word & ~(0xFFu << shift)) | (static_cast<u32>(value) << shift);
}

void arcade_card::write(u8 reg, u8 value)
{
    if (reg < 0x80) {
        auto &p = ports[(reg >> 4) & 3];
        const u8 field = reg & 15;
        if (field <= 1) {
            ram[p.address()] = value;
            p.advance();
            return;
        }
        if (field <= 4) p.base = replace_byte(p.base, field - 2, value);
        else if (field <= 6) p.offset = replace_byte(p.offset, field - 5, value);
        else if (field <= 8) p.increment = replace_byte(p.increment, field - 7, value);
        else if (field == 9) p.control = value & 0x7F;

        const u8 trigger = p.control >> 5;
        if ((trigger == 1 && field == 5) || (trigger == 2 && field == 6) ||
            (trigger == 3 && field == 10)) p.base = p.indexed_base();
        return;
    }
    if (reg >= 0xE0 && reg <= 0xE3) {
        shift_value = replace_byte(shift_value, reg - 0xE0, value);
        return;
    }
    if (reg != 0xE4 && reg != 0xE5) return;
    const u8 nibble = value & 15;
    const bool right = nibble & 8;
    const u32 count = right ? 16 - nibble : nibble;
    if (reg == 0xE4) shift_count = nibble;
    else rotate_count = nibble;
    if (!count) return;
    const u32 before = shift_value;
    shift_value = right ? before >> count : before << count;
    if (reg == 0xE5) shift_value |= right ? before << (32 - count) : before >> (32 - count);
}
}
