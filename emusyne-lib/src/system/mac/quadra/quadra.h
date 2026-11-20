// Macintosh Quadra 700: 68040 @ 25MHz, VIA1/VIA2, DAFB video, ADB, TurboSCSI, EASC.
// The ROM's RAM-sizing and slot probing rely on the bus timeout.
//
// Memory map:
//   0x00000000+           RAM; ROM overlaid at reset until the first ROM-window access
//   0x40000000-0x4FFFFFFF ROM, 1MB repeating
//   0x50000000-0x50FFFFFF IO space, 256KB decode repeating: VIA1 +0x0000, VIA2 +0x2000,
//                         MAC PROM +0x8000, SONIC +0xA000, SCC +0xC000, TurboSCSI +0xF000,
//                         EASC +0x14000, SWIM +0x1E000
//   0xF9000000-0xF91FFFFF DAFB VRAM (2MB)
//   0xF9800000-0xF98003FF DAFB registers
// Anything else: bus error.
#pragma once

#include "helpers/sys_interface.h"

jsm_system *quadra700_new(const system_config &config = {});
