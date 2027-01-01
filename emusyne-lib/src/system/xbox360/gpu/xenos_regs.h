#pragma once
#include "helpers/int.h"

// Xenos's registers by dword index: PM4 type-0 packets write them so, and BAR0 holds them at four
// times the index. Names: Xenia's register table and libxenon's xe.c (documentation only), which
// follow AMD's R5xx/R6xx names; their meanings, where we use them, are noted beside each.
namespace XBOX360::XENOS::REG {

// The command processor's ring (libxenon's Xe_pSetupRingbuffer, Xe_pEnableWriteback, Xe_pResetCP).
constexpr u32 CP_RB_BASE = 0x1c0;       // the ring's physical address
constexpr u32 CP_RB_CNTL = 0x1c1;       // RB_BUFSZ 0-5, RB_BLKSZ 8-13, swap 16-17, RB_NO_UPDATE 27, RPTR_WR_ENA 31
constexpr u32 CP_RB_RPTR_ADDR = 0x1c3;  // the read pointer's writeback: address, swap in bits 0-1
constexpr u32 CP_RB_RPTR = 0x1c4;       // the read pointer, in dwords (read only)
constexpr u32 CP_RB_WPTR = 0x1c5;       // the write pointer, in dwords: the doorbell
constexpr u32 CP_RB_WPTR_DELAY = 0x1c6; // libxenon writes 0x10; no timing is modelled
constexpr u32 CP_RB_RPTR_WR = 0x1c7;    // sets the read pointer while CP_RB_CNTL.RPTR_WR_ENA
constexpr u32 SCRATCH_UMSK = 0x1dc;     // which scratch registers are written back
constexpr u32 SCRATCH_ADDR = 0x1dd;     // where: SCRATCH_ADDR + 4n
constexpr u32 CP_ME_CNTL = 0x1f6;       // bit 28 halts the micro-engine (libxenon's Xe_pResetCP checks it)
constexpr u32 SCRATCH_REG0 = 0x578, SCRATCH_REG7 = 0x57f;
constexpr u32 COHER_SIZE_HOST = 0xa2f, COHER_BASE_HOST = 0xa30, COHER_STATUS_HOST = 0xa31;
// The memory hub's apertures (the Xenon emulator's names): GPU address ranges, start and size.
// The kernel sets FB to 0 + 512 MB and the others empty; 1888's Direct3D sets PG to C0100000 +
// 07F00000 and WRITEBACK to C0000000 + 00100000 through the ring (libxenon's Xe_pGInit4 too).
constexpr u32 FB_START = 0xa00, FB_SIZE = 0xa01, PG_START = 0xa02, PG_SIZE = 0xa03, WRITEBACK_START = 0xa04,
              WRITEBACK_SIZE = 0xa05;
constexpr u32 VGT_EVENT_INITIATOR = 0x21f9;
// The CP's interrupts to the CPUs (Xenia's register table names): the INTERRUPT packet's CPU mask
// pending in CP_CPU_INT_STATUS until CP_CPU_INT_ACK clears it; MASTER_INT_SIGNAL, which blocks
// have a graphics interrupt pending.
constexpr u32 MASTER_INT_SIGNAL = 0x3b7, CP_CPU_INT_CNTL = 0x45c, CP_CPU_INT_STATUS = 0x45d, CP_CPU_INT_ACK = 0x45e;

// The display controller's block (+0x6000-0x65FF in BAR0).
constexpr u32 DISPLAY_FIRST = 0x1800, DISPLAY_END = 0x1980;

constexpr u32 CNTL_BUFSZ = 0x3f, CNTL_NO_UPDATE = 1u << 27, CNTL_RPTR_WR_ENA = 1u << 31;
constexpr u32 ME_CNTL_HALT = 1u << 28;

// The register file the command processor writes: up to the loop constants' end (0x4908 + 32), as
// far as Xenia's table goes (0x5002), rounded.
constexpr u32 REGISTER_COUNT = 0x5100;

} // namespace XBOX360::XENOS::REG
