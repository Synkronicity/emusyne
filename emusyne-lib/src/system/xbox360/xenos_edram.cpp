#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "xenos_edram.h"

namespace XBOX360::XENOS {

namespace {
// BAR0 offsets.
constexpr u32 TIMING = 0x3c00;          // RB_EDRAM_TIMING (Xenia's name)
constexpr u32 BUS_WRITE = 0x3c40, BUS_READ = 0x3c44, BUS_DATA = 0x3c48, BUS_BUSY = 0x3c4c;
constexpr u32 GPU_FIRST = 0x3c54, GPU_LAST = 0x3cb4;
constexpr u32 LANE_PHASES = 0x3c5c, LANE_SAMPLES = 0x3c68;
// RB_EDRAM_TIMING at power-on: bit 27, as libxenon's asserted readbacks imply (0x8900000 after it
// clears bits 16-21, sets 0x100000 and 0x800000); Xenia reads the register as 0x08100748.
constexpr u32 TIMING_POWER_ON = 0x08000000;
// Bits 9-10 report the link trained once bit 8 is set: libxenon's edram_p2 waits for them to reach
// 0x400; Xenia's reading has both set.
constexpr u32 TIMING_START = 0x100, TIMING_TRAINED = 0x600;
// +0x3C58 at power-on: libxenon asserts 0xFF4 after it sets bit 2 and clears bits 0-1.
constexpr u32 GPU_3C58_POWER_ON = 0xff0;

// The daughter die's registers.
constexpr u32 STROBE_1A = 0x1a, STROBE_ALL = 0xffff, ID = 0x2000, LINK_FIRST = 0x5000, LINK_LAST = 0x500c,
              CHIP_PHASES = 0x5002, CHIP_SAMPLES = 0x5005;

int control_slot(u32 index) {
    switch (index) {
        case 0x4000: return 0;
        case 0x4001: return 1;
        case 0x000f: return 2;
        case 0x100f: return 3;
        default: return -1;
    }
}

// What each sampler sees at the phase its 2-bit field selects.
template <size_t N> u32 samples(const std::array<u8, N> &pattern, u32 phases) {
    u32 v = 0;
    for (u32 c = 0; c < N; ++c) v |= u32{(pattern[c] >> ((phases >> (2 * c)) & 3)) & 1u} << c;
    return v;
}
} // namespace

// A CRC port's next slot. The EDRAM banks hold the four CRCs in slots 0-3, the GPU's in 1-4 (the
// kernel's comparison, 0x80095C68, checks those); the kernel's reset (0x80095BF0) reads all six.
u32 edram::crc_read(u32 port) {
    const u32 slot = crc_slot[port];
    crc_slot[port] = (slot + 1) % 6;
    const std::array<u32, 4> &crcs = (port & 1) ? test->b : test->a;
    const u32 first = port < 2 ? 0 : 1;
    report_unmodelled("xenos EDRAM", "a CRC read: the kernel's table for the test in progress (by port: 0x41, 0x1041, +0x3CA4, +0x3CA8)", port);
    return slot >= first && slot < first + 4 ? crcs[slot - first] : CRC_FILL;
}

void edram::reset() {
    crc_slot = {};
    test = &QUALIFICATION;
    address = data = 0;
    writing = false;
    control = {};
    control_written = {};
    link = {};
    link_written = {};
    timing = TIMING_POWER_ON;
    gpu = {};
    gpu_written = {};
    gpu[(0x3c58 - GPU_FIRST) / 4] = GPU_3C58_POWER_ON;
    gpu_written[(0x3c58 - GPU_FIRST) / 4] = true;
}

bool edram::read_register(u32 index, u32 &value, char *why, size_t why_size) {
    if (index == CHIP_SAMPLES) {
        u32 phases = link[CHIP_PHASES - LINK_FIRST];
        value = samples(CHIP_PATTERN, phases);
        report_unmodelled("xenos EDRAM", "the chips' samples (0x5005): libxenon's recorded eye at the phases set");
        return true;
    }
    if (index >= LINK_FIRST && index <= LINK_LAST) {
        const u32 i = index - LINK_FIRST;
        if (!link_written[i])
            report_unmodelled("xenos EDRAM", "a link register read before written (read to be modified): 0 (by register)", index);
        value = link[i];
        return true;
    }
    if (const int i = control_slot(index); i >= 0) {
        if (!control_written[i])
            report_unmodelled("xenos EDRAM", "a control register read before written (read to be modified): 0 (by register)", index);
        value = control[i];
        return true;
    }
    if (index == 0x41 || index == 0x1041) {
        value = crc_read(index == 0x41 ? 0 : 1);
        return true;
    }
    // The 17559 kernel reads it once (0x800CBBB4) and keeps it (0x80186230) to pick its EDRAM
    // tables: only on a Xenos of ID 0x5821 or later (0x8008ACA0), with the high half 0xD1 and a
    // revision past 0x10 or 0x20. A Xenon's (0x5811) takes its default tables whatever it reads.
    if (index == ID) {
        report_unmodelled("xenos EDRAM", "its ID (register 0x2000) read: 0, as which die and revision has no source "
                                         "(the 17559 kernel uses it only on a Xenos 0x5821 or later)");
        value = 0;
        return true;
    }
    std::snprintf(why, why_size, "Xenos EDRAM: register %04x read: not one known", index);
    return false;
}

bool edram::write_register(u32 index, u32 value, char *why, size_t why_size) {
    if (index == STROBE_1A || index == STROBE_ALL) {
        // The kernel follows each write with its value to 0x1A; 0xFFFF it writes 1 to after a set-up
        // step. Strobes: no effect is modelled.
        report_unmodelled("xenos EDRAM", "a strobe register written (0x1A, 0xFFFF): no effect modelled (by register)", index);
        return true;
    }
    if (index == CHIP_SAMPLES) {
        std::snprintf(why, why_size, "Xenos EDRAM: the chips' samples (0x5005) written (%08x): read only", value);
        return false;
    }
    if (index >= LINK_FIRST && index <= LINK_LAST) {
        const u32 i = index - LINK_FIRST;
        // 0x5002 keeps the nine chips' 2-bit phases, 18 bits: libxenon's edram_p2 checks the low 17
        // of them (A53CA53C reads A53C, FEE1CAA9 1CAA9), which 18 bits keep as well.
        link[i] = index == CHIP_PHASES ? value & 0x3ffff : value;
        link_written[i] = true;
        return true;
    }
    if (const int i = control_slot(index); i >= 0) {
        control[i] = value;
        control_written[i] = true;
        report_unmodelled("xenos EDRAM", "a control register written: kept, no effect modelled (by register)", index);
        return true;
    }
    std::snprintf(why, why_size, "Xenos EDRAM: register %04x written (%08x): not one known", index, value);
    return false;
}

bool edram::mmio(u32 offset, bool write, u32 &value, bool &handled, char *why, size_t why_size) {
    handled = true;
    switch (offset) {
        case TIMING:
            if (write) {
                timing = value;
                return true;
            }
            value = timing & ~TIMING_TRAINED;
            if (timing & TIMING_START) {
                value |= TIMING_TRAINED;
                report_unmodelled("xenos EDRAM", "RB_EDRAM_TIMING read with bit 8 set: bits 9-10 report the link trained (Xenia's reading)");
            }
            return true;
        case BUS_WRITE:
        case BUS_READ:
            if (!write) {
                value = address;
                return true;
            }
            address = value & 0xffff;
            writing = offset == BUS_WRITE;
            return writing || read_register(address, data, why, why_size);
        case BUS_DATA:
            if (!write) {
                value = data;
                return true;
            }
            if (!writing) {
                std::snprintf(why, why_size, "Xenos EDRAM: the bus's data written (%08x) after a read address", value);
                return false;
            }
            data = value;
            return write_register(address, value, why, why_size);
        case BUS_BUSY:
            if (write) {
                std::snprintf(why, why_size, "Xenos EDRAM: the bus's busy register written (%08x)", value);
                return false;
            }
            value = 0; // every transfer finishes at once
            return true;
        default: break;
    }
    if (offset < GPU_FIRST || offset > GPU_LAST || (offset & 3)) {
        handled = false;
        return true;
    }
    if ((offset == 0x3ca4 || offset == 0x3ca8) && !write) {
        value = crc_read(offset == 0x3ca4 ? 2 : 3);
        return true;
    }
    if (offset == LANE_SAMPLES) {
        if (write) {
            std::snprintf(why, why_size, "Xenos EDRAM: the GPU lanes' samples (+0x3C68) written (%08x): read only", value);
            return false;
        }
        value = samples(LANE_PATTERN, gpu[(LANE_PHASES - GPU_FIRST) / 4]);
        report_unmodelled("xenos EDRAM", "the GPU lanes' samples (+0x3C68): libxenon's recorded eye at the phases set");
        return true;
    }
    const u32 i = (offset - GPU_FIRST) / 4;
    if (write) {
        gpu[i] = value;
        gpu_written[i] = true;
        report_unmodelled("xenos EDRAM", "a register of the GPU's side of the link written: kept, no effect modelled (by offset)", offset);
        return true;
    }
    if (!gpu_written[i])
        report_unmodelled("xenos EDRAM", "a register of the GPU's side of the link read before written (read to be modified): 0 (by offset)", offset);
    value = gpu[i];
    return true;
}

} // namespace XBOX360::XENOS
