// The display controllers' registers by offset, each for the first and the second display.
#pragma once
#include "helpers/int.h"

namespace XBOX360::GPU {

namespace {
// A channel's control register and its readback register.
constexpr u32 CONTROL[2] = {0x2028, 0x2128};
constexpr u32 READBACK[2] = {0x20a8, 0x21a8};
constexpr u32 COMMAND[2] = {0x202c, 0x212c};
constexpr u32 WRITE_DATA[2] = {0x2030, 0x2130};

// Each channel's data capture register: what the chips drive on the data lines.
constexpr u32 CAPTURE[2] = {0x203c, 0x213c};

// The chips' ID byte: DQ[3:0] the vendor, DQ[7:4] the revision (GDDR3 datasheets: Infineon
// HYB18H512321AF 4.3.6, Samsung K4J52324QC, Hynix H5RS5223CFR). Which chips a first Xenon board
// has is not settled: these are Samsung's (vendor 1; the K4J52324QC is a 512 Mbit part of 2005),
// revision 0, which no datasheet lists. CB 8192 knows vendors 1, 2 (Qimonda) and 6 (Hynix).
constexpr u8 CHIP_ID = 0x01;

// The second rank's addresses (inferred; see core::command).
constexpr u64 RANK_BIT = 1ull << 28;

// The display controller's registers read here (AVIVO's D1MODE_VIEWPORT_SIZE at +0x6584; the line
// counter at +0x6530, Xenia's D1MODE_V_COUNTER; the vertical total at +0x6010, which the 1888
// kernel's mode set writes with the mode's line count less one, inferred from that).
// +0x6014, the active lines (the 1888 kernel's mode set writes the vertical timing at +0x6010-0x601C).
constexpr u32 H_TOTAL = 0x6000, V_TOTAL = 0x6010, V_BLANK = 0x6014, V_COUNTER = 0x6530, VLINE_START_END = 0x6538, VIEWPORT_START = 0x6580, VIEWPORT_SIZE = 0x6584;
} // namespace
} // namespace XBOX360::GPU
