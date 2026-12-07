#pragma once
#include <span>
#include "helpers/int.h"
#include "regs.h"

namespace NVxx {
struct chip {
    const char *name;
    // PMC ID layout from NV10: GPU id bits 20-27, low device id bits 16-19,
    // stepping bits 0-7. Independent of the PCI revision byte.
    u32 pmc_boot_0;
    u64 crystal_numerator, crystal_denominator;
    // RAMHT handles fold in chunks of (this + RAMHT size field) bits.
    u8 ramht_fold_base;
    // PLL_COEFF_SELECT bits the chip accepts.
    u32 pll_select_mask;
    std::span<const u32> retained_registers;
    // PBUS calibration inputs: PBUS_CALIBRATION_SAMPLE by the select's low bits.
    std::span<const u32> calibration_samples{};
    // The driver switches PGRAPH between channels: a method for a channel CTX_USER and CTX_CONTROL do not name raises
    // CONTEXT_SWITCH, and the handler saves and loads contexts through CHANNEL_CTX_STATUS (788h). The Xbox's Direct3D
    // and nxdk's pbkit both carry the handler. Otherwise PGRAPH switches itself.
    bool driver_switches_contexts{};
    // PMC_ENABLE's bits the chip keeps of a write (the engines it resets are regs::engine_mask's); 0: those alone.
    u32 pmc_enable_kept{};
};

// NV2A calibration inputs: not a ready/success status bit. Selector groups 0..3 / 4..7 feed
// separate four-sample averages. The GeForce 3's firmware never reads the sample.
inline constexpr u32 nv2a_calibration_samples[]{74, 74, 74, 74, 93, 93, 93, 93};

// Read before anything writes them: nxdk's pbkit copies PFB 300h-37Fh as one block into PGRAPH
// 980h-9FFh and the RDI's EA 90h-10Fh at startup.
inline constexpr u32 nv2a_retained_registers[]{
    0x100320, 0x100334, 0x10033c, 0x100340, 0x100344, 0x100348, 0x10034c, 0x100350, 0x100354,
    0x100358, 0x10035c, 0x100360, 0x100364, 0x100368, 0x10036c, 0x100370, 0x100374, 0x100378, 0x10037c,
};

// Xbox NV2A A03 silicon (PCI revision A1). Nominal 16 2/3 MHz reference.
// The 11-bit fold for a 4 KiB table matches the Xbox kernel boot and nxdk's
// hash; both use handles below 512, where a 9-bit fold agrees, so the width
// is unproven for larger handles.
inline constexpr chip nv2a{"NV2A", 0x02a000a3u, 50'000'000u, 3u, 11, regs::supported_clock_select,
                           nv2a_retained_registers, nv2a_calibration_samples, true,
                           0x13111113u}; // PMC_ENABLE: FFFFFFFFh reads back 13111113h (console, probe v36)

// Written by the Leadtek Ti 500 VBIOS 3.20.00.19 during POST: PBUS controls and PFB timing words.
inline constexpr u32 nv20_retained_registers[]{
    0x001084, 0x001088, 0x00108c, 0x0010e0,
    0x100080, 0x100208, 0x100218, 0x10021c, 0x100220, 0x100224,
};

// GeForce 3 (NV20) stepping A3, as retail cards enumerate (PCI revision a3).
// Board straps choose the low device-id bits (12-13) and the reference
// crystal (bit 6: 13.5 MHz or 14.31818 MHz). RAMHT folds by log2(entries),
// i.e. 9 bits plus the size field, as nouveau programs NV04-NV40 hardware
// with large handles. The VBIOS also selects the programmed VPLL source.
constexpr chip nv20(u32 straps) {
    const u32 device_low = (straps >> 12) & 3;
    const u32 select = regs::supported_clock_select | regs::vpll_programmable;
    return straps & 0x40 ? chip{"NV20", 0x020000a3u | (device_low << 16), 315'000'000u, 22u, 9, select, nv20_retained_registers}
                       : chip{"NV20", 0x020000a3u | (device_low << 16), 13'500'000u, 1u, 9, select, nv20_retained_registers};
}
}
