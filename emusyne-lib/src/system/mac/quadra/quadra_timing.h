#pragma once
#include "helpers/int.h"

namespace macquadra {
// A stock Quadra 700 is 25MHz; the ROM identifies the model from VIA1 port A and measures the
// CPU's real speed at boot: TimeDBRA/TimeSCCDB/TimeSCSIDB are calibration loops timed against a
// VIA timer.
static constexpr i64 MASTER_HZ = 200000000;
static constexpr i64 CPU_DIV_25MHZ = 8, CPU_DIV_40MHZ = 5;

// Fixed peripheral rates: properties of the parts, not of the CPU.
static constexpr i64 VIA_HZ = 783360; // 6522 E-clock
static constexpr i64 EASC_SAMPLE_HZ = 44100;
static constexpr i64 TICK_MILLI_HZ = 60150; // 60.15Hz VIA1 CA1 heartbeat (milli-Hz)
static constexpr i64 ADB_BYTE_US = 1500; // 8 ADB bit times
// Apple 13" RGB: 640x480, 30.24MHz dot clock. The Swatch counts in dot clocks: HPIX is a line's
// length in them.
static constexpr i64 DOT_HZ = 30240000;

static constexpr i64 MASTER_PER_VIA = MASTER_HZ / VIA_HZ;
static constexpr i64 MASTER_PER_SAMPLE = MASTER_HZ / EASC_SAMPLE_HZ;
static constexpr i64 MASTER_PER_TICK = (MASTER_HZ * 1000) / TICK_MILLI_HZ;
static constexpr i64 MASTER_PER_ADB_BYTE = (MASTER_HZ * ADB_BYTE_US) / 1000000;
// The modem's autonomous pacing: a completed Talk's data is announced ~4ms after the host parks
// in idle, and the idle autopoll re-runs the last Talk every ~8ms.
static constexpr i64 MASTER_PER_ADB_DOORBELL = (MASTER_HZ * 4) / 1000;
static constexpr i64 MASTER_PER_ADB_AUTOPOLL = (MASTER_HZ * 8) / 1000;
// The 13" mode: 864x525 dots at DOT_HZ, 66.67Hz.
static constexpr i64 MASTER_PER_FRAME = (MASTER_HZ * 864 * 525) / DOT_HZ;

}
