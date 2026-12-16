#include <cstdio>

#include "helpers/report_unmodelled.h"
#include <algorithm>
#include "xbox360_pci.h"

namespace XBOX360::PCI {

const std::array<u32, 64> XENOS_JASPER_SPACE = {
    0x58311414, 0x00100002, 0x03800011, 0x00000000, 0xec800000, 0xffffffff, 0xffffffff, 0xffffffff,
    0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0xffffffff, 0x00000050, 0xffffffff, 0xffffffff,
    0xffffffff, 0xffffffff, 0xffffffff, 0x00000000, 0x06020001, 0x00000000, 0xffffffff, 0x00000000,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x0000c421,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0x00000000,
};

bool function::read(u16 reg, u32 &value, const char *&why) const {
    switch (reg) {
        case 0x00:
            if (!id.known) {
                why = "its vendor and device ID have no source";
                return false;
            }
            value = id.vendor | (static_cast<u32>(id.device) << 16);
            return true;
        case 0x04: value = command; return true; // status reads clear
        case 0x08:
            if (class_revision_source) {
                report_unmodelled("xbox360 PCI revision and class code from", class_revision_source);
                value = class_revision;
                return true;
            }
            if (revision_discarded) {
                report_unmodelled("xbox360 PCI revision and class code read with no source (discarded by the boot code): 0",
                                  name);
                value = 0;
                return true;
            }
            why = "its revision and class code have no source";
            return false;
        case 0x0c:
            if (observed) {
                report_unmodelled("xbox360 PCI header type and latency from", observed_source);
                value = (*observed)[3];
                return true;
            }
            why = "its header type and latency have no source";
            return false;
        case 0x18:
            if (bridge) {
                value = bus_numbers;
                return true;
            }
            break;
        default: break;
    }
    if (reg >= 0x10 && reg < (bridge ? 0x18 : 0x28)) {
        value = bars[(reg - 0x10) / 4];
        return true;
    }
    if (observed && reg >= 0x28 && reg < 0x40) {
        report_unmodelled("xbox360 PCI header register (0x28-0x3C) from", observed_source);
        value = (*observed)[reg / 4];
        return true;
    }
    if (reg >= 0x40) {
        const u32 i = (reg - 0x40) / 4;
        if (observed && !((specific_written >> i) & 1)) {
            report_unmodelled("xbox360 PCI device-specific register read before written, from", observed_source);
            value = (*observed)[reg / 4];
            return true;
        }
        if (!((specific_written >> i) & 1))
            report_unmodelled("xbox360 PCI device-specific register read before written: no source, reads 0 (by offset)",
                              name, reg);
        value = specific[i];
        return true;
    }
    why = "the register is not modelled";
    return false;
}

bool function::write(u16 reg, u32 value, u32 mask, const char *&why) {
    const auto merge = [&](u32 old) { return (old & ~mask) | (value & mask); };
    switch (reg) {
        // The ID and the revision are read-only.
        case 0x00: case 0x08: return true;
        // Command in the low half; the status half clears where 1s are written, and none are set.
        case 0x04: command = static_cast<u16>(merge(command)); return true;
        case 0x18:
            if (bridge) {
                bus_numbers = merge(bus_numbers);
                return true;
            }
            break;
        default: break;
    }
    if (reg >= 0x10 && reg < (bridge ? 0x18 : 0x28)) {
        // All ones asks the BAR its size, which no source gives.
        if ((value & mask) == mask && mask == 0xffffffffu) {
            why = "a BAR size probe, and the BAR's size has no source";
            return false;
        }
        u32 &bar = bars[(reg - 0x10) / 4];
        bar = merge(bar);
        return true;
    }
    if (reg >= 0x40) {
        const u32 i = (reg - 0x40) / 4;
        specific[i] = merge(specific[i]);
        specific_written |= 1ull << i;
        report_unmodelled("xbox360 PCI device-specific register written: kept, no effect modelled (by offset)", name, reg);
        return true;
    }
    why = "the register is not modelled";
    return false;
}

function *core::at(u32 offset) {
    const u8 bus = static_cast<u8>(offset >> 20), dev = (offset >> 15) & 31, fn = (offset >> 12) & 7;
    for (auto &f : functions)
        if (f.bus == bus && f.device == dev && f.fn == fn) return &f;
    return nullptr;
}

bool core::config_read(u32 offset, u32 size, u32 &value, char *why, size_t why_size) {
    function *f = at(offset);
    const u32 reg = offset & 0xfff;
    if (!f) {
        std::snprintf(why, why_size, "PCI %u:%u.%u: no function is known there", offset >> 20,
                      (offset >> 15) & 31, (offset >> 12) & 7);
        return false;
    }
    if ((reg & 3) + size > 4) {
        std::snprintf(why, why_size, "PCI %s: a %u-byte read at 0x%03x crosses a dword", f->name, size, reg);
        return false;
    }
    u32 dword{};
    const char *reason = "";
    if (!f->read(static_cast<u16>(reg & ~3u), dword, reason)) {
        std::snprintf(why, why_size, "PCI %s (%u:%u.%u) read of 0x%03x: %s", f->name, f->bus, f->device, f->fn,
                      reg, reason);
        return false;
    }
    const u32 lane_mask = size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1);
    value = (dword >> ((reg & 3) * 8)) & lane_mask;
    return true;
}

bool core::config_write(u32 offset, u32 size, u32 value, char *why, size_t why_size) {
    function *f = at(offset);
    const u32 reg = offset & 0xfff;
    if (!f) {
        std::snprintf(why, why_size, "PCI %u:%u.%u: no function is known there", offset >> 20,
                      (offset >> 15) & 31, (offset >> 12) & 7);
        return false;
    }
    if ((reg & 3) + size > 4) {
        std::snprintf(why, why_size, "PCI %s: a %u-byte write at 0x%03x crosses a dword", f->name, size, reg);
        return false;
    }
    const u32 shift = (reg & 3) * 8;
    const u32 lane_mask = size == 4 ? 0xffffffffu : ((1u << (size * 8)) - 1);
    const char *reason = "";
    if (!f->write(static_cast<u16>(reg & ~3u), value << shift, lane_mask << shift, reason)) {
        std::snprintf(why, why_size, "PCI %s (%u:%u.%u) write of 0x%x to 0x%03x: %s", f->name, f->bus, f->device,
                      f->fn, value, reg, reason);
        return false;
    }
    if (reg >= 0x10 && reg < 0x28) place_bars();
    return true;
}

void core::place_bars() {
    placed_count = 0;
    u32 n = 0;
    for (u32 k = 0; k < functions.size(); ++k)
        for (u32 i = 0; i < (functions[k].bridge ? 2u : 6u); ++i)
            if (const u32 value = functions[k].bars[i]; value && !(value & 1)) placed[n++] = {value & ~0xfu, static_cast<u8>(k), static_cast<u8>(i)};
    std::stable_sort(placed.begin(), placed.begin() + n, [](const placed_bar &a, const placed_bar &b) { return a.base > b.base; });
    placed_count = n;
}

// A set BAR decodes whatever its function's command register says: CB_B 1942 sets the BARs (its
// table at 0x6810) and at once writes the host bridge's registers at 0xEA000000 and the
// southbridge's (0x4268), with no command register written; CB 1888's script sets both. Where the
// memory space bit is clear, the access is reported.
const function *core::nearest_bar(u32 address, u32 &bar, u32 &offset) const {
    const function *best = nullptr;
    u32 best_base = 0;
    for (u32 n = 0; n < placed_count; ++n)
        if (placed[n].base <= address) {
            best = &functions[placed[n].function], best_base = placed[n].base, bar = placed[n].bar;
            break;
        }
    if (!placed_count) for (const auto &f : functions) {
        for (u32 i = 0; i < (f.bridge ? 2u : 6u); ++i) {
            const u32 value = f.bars[i];
            if (!value || (value & 1)) continue; // unset, or I/O space
            const u32 base = value & ~0xfu;
            if (base <= address && (!best || base > best_base)) {
                best = &f;
                best_base = base;
                bar = i;
            }
        }
    }
    if (best) offset = address - best_base;
    if (best && !(best->command & 2))
        report_unmodelled("xbox360 PCI: a BAR decoded with its function's memory space off (the command "
                          "register's bit 1; CB_B 1942 writes there before any command write): reaches it",
                          best->name);
    return best;
}

u32 core::base_above(u32 base) const {
    u32 above = 0xffffffffu;
    for (const auto &f : functions) {
        for (u32 i = 0; i < (f.bridge ? 2u : 6u); ++i) {
            const u32 value = f.bars[i];
            if (!value || (value & 1)) continue;
            const u32 b = value & ~0xfu;
            if (b > base && b < above) above = b;
        }
    }
    return above;
}

} // namespace XBOX360::PCI
