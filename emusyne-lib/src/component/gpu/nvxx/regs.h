#pragma once
#include "helpers/int.h"

namespace NVxx::regs {
// Offsets within the relocatable GPU MMIO BAR, not CPU physical addresses.
inline constexpr u32 PMC = 0x000000;
inline constexpr u32 PBUS = 0x001000;
inline constexpr u32 PFIFO = 0x2000;
inline constexpr u32 PVIDEO = 0x8000;
inline constexpr u32 PTIMER = 0x9000;
inline constexpr u32 PRMVIO = 0x0c0000;
inline constexpr u32 PRMVIO_VIDEO_SUBSYSTEM_ENABLE = PRMVIO + 0x3c3;
inline constexpr u32 PRMVIO_MISC_WRITE = PRMVIO + 0x3c2;
inline constexpr u32 PRMVIO_MISC_READ = PRMVIO + 0x3cc;
inline constexpr u32 PRMVIO_ATT_WRITE = PRMVIO + 0x3c0;
inline constexpr u32 PRMVIO_ATT_READ = PRMVIO + 0x3c1;
inline constexpr u32 PRMVIO_SEQ_INDEX = PRMVIO + 0x3c4;
inline constexpr u32 PRMVIO_SEQ_DATA = PRMVIO + 0x3c5;
inline constexpr u32 PRMVIO_PEL_MASK = PRMVIO + 0x3c6;
inline constexpr u32 PRMVIO_PEL_READ_INDEX = PRMVIO + 0x3c7;
inline constexpr u32 PRMVIO_PEL_WRITE_INDEX = PRMVIO + 0x3c8;
inline constexpr u32 PRMVIO_PEL_DATA = PRMVIO + 0x3c9;
inline constexpr u32 PRMVIO_FEATURE_CONTROL = PRMVIO + 0x3ca;
inline constexpr u32 PRMVIO_GFX_INDEX = PRMVIO + 0x3ce;
inline constexpr u32 PRMVIO_GFX_DATA = PRMVIO + 0x3cf;
inline constexpr u32 PFB = 0x100000;
inline constexpr u32 PGRAPH = 0x400000, pgraph_bytes = 0x10000;
inline constexpr u32 PRMCIO = 0x601000;
inline constexpr u32 PCRTC = 0x600000;
inline constexpr u32 PSTRAPS = 0x101000;
inline constexpr u32 PRAMIN = 0x700000, instance_bytes = 0x100000;
inline constexpr u32 PRAMDAC = 0x680000;
inline constexpr u32 PRMDIO = 0x681000;
// NV10-class channel control area: 32 channels, each on a 64 KiB stride, in a window that runs to the aperture's end
// (800000h-FFFFFFh: 128 strides); see user_offset in nvxx.cpp.
inline constexpr u32 NV_USER = 0x800000, user_bytes = 0x200000, user_window = 0x800000;
inline constexpr u32 USER_DMA_PUT = 0x40;
inline constexpr u32 USER_DMA_GET = 0x44;
inline constexpr u32 USER_REF = 0x48;
inline constexpr u32 block_mask = 0xfffff000;
inline constexpr u32 aperture_size = 0x1000000;

inline constexpr u32 PMC_BOOT_0 = PMC;
inline constexpr u32 PMC_ENABLE = PMC + 0x200;
inline constexpr u32 engine_media = 1u << 4, engine_fifo = 1u << 8, engine_graph = 1u << 12;
inline constexpr u32 engine_timer = 1u << 16, engine_fb = 1u << 20, engine_crtc = 1u << 24, engine_video = 1u << 28;
inline constexpr u32 engine_mask = engine_media | engine_fifo | engine_graph | engine_timer | engine_fb | engine_crtc | engine_video;
inline constexpr u32 PMC_INTR = PMC + 0x100;
inline constexpr u32 PMC_INTR_ENABLE = PMC + 0x140;
inline constexpr u32 pmc_pfifo = 1u << 8;
inline constexpr u32 pmc_pgraph = 1u << 12;
inline constexpr u32 pmc_pvideo = 1u << 16;
inline constexpr u32 pmc_ptimer = 1u << 20;
inline constexpr u32 pmc_pcrtc = 1u << 24, pmc_software = 1u << 31;
inline constexpr u32 pmc_enable_hardware = 1, pmc_enable_software = 2;
inline constexpr u32 PCRTC_INTR = PCRTC + 0x100;
inline constexpr u32 PCRTC_INTR_ENABLE = PCRTC + 0x140;
inline constexpr u32 PCRTC_START = PCRTC + 0x800;
inline constexpr u32 PCRTC_RASTER = PCRTC + 0x804;
// NV10 and later: raster status, line and vertical blank in bit 16, then the hardware cursor's
// image address in VRAM and its configuration.
inline constexpr u32 PCRTC_RASTER_STATUS = PCRTC + 0x808;
inline constexpr u32 PCRTC_CURSOR_ADDRESS = PCRTC + 0x80c;
inline constexpr u32 PCRTC_CURSOR_CONFIG = PCRTC + 0x810;
inline constexpr u32 pcrtc_vblank = 1;
inline constexpr u32 PBUS_PCI_BASE = PBUS + 0x800;
inline constexpr u32 PBUS_PCI_END = PBUS_PCI_BASE + 0x100;
inline constexpr u32 PBUS_CALIBRATION_SAMPLE = PBUS + 0x21c;
inline constexpr u32 PBUS_CALIBRATION_ENABLE = PBUS + 0x220;
inline constexpr u32 PBUS_CALIBRATION_SELECT = PBUS + 0x228;
inline constexpr u32 PFB_NVM = PFB + 0x214;
inline constexpr u32 PFB_MEM_AMOUNT = PFB + 0x20c;
inline constexpr u32 PFB_WBC = PFB + 0x410;
inline constexpr u32 PSTRAPS_CONFIG = PSTRAPS;
inline constexpr u32 PRAMDAC_NVPLL_COEFF = PRAMDAC + 0x500;
inline constexpr u32 PRAMDAC_MPLL_COEFF = PRAMDAC + 0x504;
inline constexpr u32 PRAMDAC_VPLL_COEFF = PRAMDAC + 0x508;
inline constexpr u32 PRAMDAC_PLL_COEFF_SELECT = PRAMDAC + 0x50c;
inline constexpr u32 PRAMDAC_PLL_TEST_COUNTER = PRAMDAC + 0x514;
inline constexpr u32 PRAMDAC_GENERAL_CONTROL = PRAMDAC + 0x600;
inline constexpr u32 PRAMDAC_CURSOR_POSITION = PRAMDAC + 0x300; // X in bits 15:0, Y in 31:16
// The flat-panel timing, line and pixel counts less one.
inline constexpr u32 PRAMDAC_FP_VDISPLAY_END = PRAMDAC + 0x800;
inline constexpr u32 PRAMDAC_FP_VTOTAL = PRAMDAC + 0x804;
inline constexpr u32 PRAMDAC_FP_VCRTC = PRAMDAC + 0x808;
inline constexpr u32 PRAMDAC_FP_VSYNC_START = PRAMDAC + 0x80c;
inline constexpr u32 PRAMDAC_FP_VSYNC_END = PRAMDAC + 0x810;
inline constexpr u32 PRAMDAC_FP_VVALID_START = PRAMDAC + 0x814;
inline constexpr u32 PRAMDAC_FP_VVALID_END = PRAMDAC + 0x818;
inline constexpr u32 PRAMDAC_FP_HDISPLAY_END = PRAMDAC + 0x820;
inline constexpr u32 PRAMDAC_FP_HTOTAL = PRAMDAC + 0x824;
inline constexpr u32 PRAMDAC_FP_HCRTC = PRAMDAC + 0x828;
inline constexpr u32 PRAMDAC_FP_HSYNC_START = PRAMDAC + 0x82c;
inline constexpr u32 PRAMDAC_FP_HSYNC_END = PRAMDAC + 0x830;
inline constexpr u32 PRAMDAC_FP_HVALID_START = PRAMDAC + 0x834;
inline constexpr u32 PRAMDAC_FP_HVALID_END = PRAMDAC + 0x838;
// Undocumented register the retail init reads.
inline constexpr u32 PRAMDAC_UNDOCUMENTED_6A0 = PRAMDAC + 0x6a0;
inline constexpr u32 strap_override = 0x80000000;
inline constexpr u32 nvpll_fields = 0x0007ffff;
inline constexpr u32 memory_programmable = 0x00000100;
inline constexpr u32 vpll_programmable = 0x00000200;
inline constexpr u32 core_programmable = 0x00000400;
// Observed select values include bit28.
inline constexpr u32 supported_clock_select = 0x100a0500;
}
