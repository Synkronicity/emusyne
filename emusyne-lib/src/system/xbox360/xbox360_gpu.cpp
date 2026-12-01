#include <cstdio>

#include "helpers/report_unmodelled.h"
#include "xbox360_gpu.h"

namespace XBOX360::GPU {
namespace {

// A channel's control register and its readback register.
constexpr u32 CONTROL[2] = {0x2028, 0x2128};
constexpr u32 READBACK[2] = {0x20a8, 0x21a8};

int channel_of(const u32 (&offsets)[2], u32 offset) {
    return offset == offsets[0] ? 0 : offset == offsets[1] ? 1 : -1;
}

} // namespace

void core::reset() {
    regs.reset();
    loaded = {};
    has_loaded = {};
}

// What CB 8192's script does (steps 744-817, called four times): it writes a setting such as
// FAF306h to both channels' control registers, then the same with its low three bits clear. For
// each channel it then writes 200h, 0 and 100h to the control register, reading the readback
// register after each, and rebuilds bits 8-9 and 12-23 of the setting from what it reads:
//   select 200h: readback bits 0-3 are the setting's bits 20-23;
//   select 0:    bits 0-3 are bits 16-19 inverted, bit 4 is bit 9;
//   select 100h: bits 0-3 are bits 12-15, bit 4 is bit 8.
// A mismatch retries, five times, then reports error 15159Ah. The register's behaviour is inferred
// from that check alone: the setting is loaded by a write whose low three bits are 6 (every
// setting CB writes ends 306h), and bits 8-9 of the control register choose what the readback
// shows. No document gives either.
bool core::read(u32 offset, u32 &value, char *why, size_t why_size) {
    const int ch = channel_of(READBACK, offset);
    if (ch < 0) return regs.read(offset, value, why, why_size);
    if (!has_loaded[ch]) {
        std::snprintf(why, why_size, "Xenos GPU +0x%x: memory channel %d read back before any setting is loaded",
                      offset, ch);
        return false;
    }
    u32 control{};
    if (!regs.peek(CONTROL[ch], control)) {
        std::snprintf(why, why_size, "Xenos GPU +0x%x: memory channel %d read back with no selection written", offset,
                      ch);
        return false;
    }
    const u32 setting = loaded[ch], select = (control >> 8) & 3;
    report_unmodelled("xbox360 Xenos GPU memory channel readback (inferred from CB's verify loop), by selection",
                      "+0x20A8/+0x21A8", select);
    switch (select) {
        case 2: value = (setting >> 20) & 0xf; break;
        case 0: value = (~setting >> 16 & 0xf) | ((setting >> 9 & 1) << 4); break;
        case 1: value = (setting >> 12 & 0xf) | ((setting >> 8 & 1) << 4); break;
        // CB reads it with selection 3 only to flush its writes (steps 751 and 756).
        default: value = 0; break;
    }
    return true;
}

bool core::write(u32 offset, u32 value, char *why, size_t why_size) {
    if (const int ch = channel_of(CONTROL, offset); ch >= 0 && (value & 7) == 6) {
        loaded[ch] = value;
        has_loaded[ch] = true;
    }
    return regs.write(offset, value, why, why_size);
}

} // namespace XBOX360::GPU
