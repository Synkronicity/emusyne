// What the files of the machine itself share and no other file needs.
#pragma once
#include <array>
#include <bit>
#include <cstring>

#include "xbox360_bus.h"

namespace XBOX360 {
// The largest picture the output buffer holds (1080i/1080p's 1920x1080), and the picture before the
// CRTC is programmed.
static constexpr u32 MAX_PICTURE_WIDTH = 1920, MAX_PICTURE_HEIGHT = 1080, FIRST_WIDTH = 1280, FIRST_HEIGHT = 720;

// The kernel's idle loop: two priority hints (or r1,r1,r1 and or r31,r31,r31), the processor
// block's byte +8 loaded into r3, compared with 0, and back while it is 0. An interrupt's DPC
// request or another processor sets the byte. The same five words in each kernel seen, at 1888's
// 0x8005F2AC (0x8005F2A8 sets EE) and 17559's 0x8007588C; a thread is parked only where RAM holds
// them at its loop's top.
static constexpr std::array<u64, 2> IDLE_TOPS{0x8005f2ac, 0x8007588c};
static constexpr std::array<u32, 5> IDLE_WORDS{0x7c210b78, 0x7ffffb78, 0x886d0008, 0x28030000, 0x41e2fff0};
static constexpr u64 IDLE_BYTES = 4 * IDLE_WORDS.size();

// The top of the idle loop `pc` is in, or 0.
static constexpr u64 idle_top_of(u64 pc) {
    for (const u64 top : IDLE_TOPS)
        if (pc >= top && pc < top + IDLE_BYTES) return top;
    return 0;
}

namespace {
// The I/O window's address for a physical one in either of its two places.
bool io_window(u64 physical, u32 size, u32 &io) {
    u64 low = physical;
    if (physical >= IO_ALIAS + IO_LOW && physical < IO_ALIAS + IO_HIGH) low = physical - IO_ALIAS;
    if (low < IO_LOW || low + size > IO_HIGH) return false;
    io = static_cast<u32>(low);
    return true;
}

// The CPU's view of a little-endian register: its bytes in the opposite order.
u64 swap_lanes(u64 v, u32 size) {
    switch (size) {
        case 2: return std::byteswap(static_cast<u16>(v));
        case 4: return std::byteswap(static_cast<u32>(v));
        case 8: return std::byteswap(v);
        default: return v;
    }
}
} // namespace

// A big-endian load or store as one host access, so another host thread never sees half of it.
static inline u64 load_be(const u8 *p, u32 size) {
    switch (size) {
        case 1: return p[0];
        case 2: { u16 v; std::memcpy(&v, p, 2); return std::byteswap(v); }
        case 4: { u32 v; std::memcpy(&v, p, 4); return std::byteswap(v); }
        default: { u64 v; std::memcpy(&v, p, 8); return std::byteswap(v); }
    }
}

static inline void store_be(u8 *p, u32 size, u64 value) {
    switch (size) {
        case 1: p[0] = static_cast<u8>(value); return;
        case 2: { const u16 v = std::byteswap(static_cast<u16>(value)); std::memcpy(p, &v, 2); return; }
        case 4: { const u32 v = std::byteswap(static_cast<u32>(value)); std::memcpy(p, &v, 4); return; }
        default: { const u64 v = std::byteswap(value); std::memcpy(p, &v, 8); return; }
    }
}

} // namespace XBOX360
