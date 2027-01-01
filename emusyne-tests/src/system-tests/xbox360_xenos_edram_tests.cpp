// The EDRAM link (system/xbox360/gpu/xenos_edram.h) driven as libxenon's edram.c and the 1888 kernel drive
// it: the daughter die's register bus, 0x5002's 17 bits, the chips' and the GPU lanes' samples at
// each phase (libxenon's recorded eye), the chips' setting that eye gives (0x2FCB, libxenon's note),
// RB_EDRAM_TIMING reporting the link trained, and the CRC ports' slots.
#include <cstdio>

#include "system/xbox360/gpu/xenos_edram.h"

namespace {

int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

char why[240];
XBOX360::XENOS::edram link;

bool mmio(u32 offset, bool writing, u32 &value) {
    bool handled = false;
    const bool ok = link.mmio(offset, writing, value, handled, why, sizeof why);
    if (!ok) std::printf("refused: %s\n", why);
    return ok && handled;
}
void w32(u32 offset, u32 v) { mmio(offset, true, v); }
u32 r32(u32 offset) {
    u32 v = 0;
    mmio(offset, false, v);
    return v;
}
// libxenon's edram_write and edram_read, as the kernel does them (0x80095A18, 0x80095AC8).
void edram_write(u32 address, u32 v) {
    w32(0x3c40, address);
    w32(0x3c48, v);
    w32(0x3c40, 0x1a);
    w32(0x3c48, v);
}
u32 edram_read(u32 address) {
    w32(0x3c44, address);
    return r32(0x3c48);
}

// libxenon's edram_p2: the setting each sampler's pattern makes.
const int data6_old[16] = {1, 3, 0, 3, 1, 1, 0, 0, 2, 2, 1, 3, 1, 2, 1, 1};

} // namespace

int main() {
    link.reset();

    edram_write(0x5002, 0xa53ca53c);
    check((edram_read(0x5002) & 0x1ffff) == 0xa53c, "0x5002 keeps 17 bits (A53CA53C)");
    edram_write(0x5002, 0xfee1caa9);
    check((edram_read(0x5002) & 0x1ffff) == 0x1caa9, "0x5002 keeps 17 bits (FEE1CAA9)");
    check(r32(0x3c4c) == 0, "the bus never busy");

    // The chips' eye, as edram_p3 reads it.
    int chips[9] = {};
    for (int phase = 0; phase < 4; ++phase) {
        edram_write(0x5002, 0x15555 * phase);
        const u32 v = edram_read(0x5005);
        for (int c = 0; c < 9; ++c) chips[c] |= ((v >> c) & 1) << phase;
    }
    bool same = true;
    for (int c = 0; c < 9; ++c) same &= chips[c] == XBOX360::XENOS::edram::CHIP_PATTERN[c];
    check(same, "the chips sample libxenon's recorded eye");
    u32 res = 0;
    for (int c = 0; c < 9; ++c) res |= u32(data6_old[chips[c]]) << (c * 2);
    check(res == 0x2fcb, "the chips' eye trains to 0x2FCB (libxenon's note)");

    // The GPU lanes' eye, as edram_p4 reads it.
    int lanes[6] = {};
    for (int phase = 0; phase < 4; ++phase) {
        w32(0x3c5c, 0x555 * phase);
        const u32 v = r32(0x3c68);
        for (int c = 0; c < 6; ++c) lanes[c] |= ((v >> c) & 1) << phase;
    }
    same = true;
    for (int c = 0; c < 6; ++c) same &= lanes[c] == XBOX360::XENOS::edram::LANE_PATTERN[c];
    check(same, "the lanes sample libxenon's recorded eye");

    // RB_EDRAM_TIMING: power-on bit 27, trained once bit 8 is set.
    check((r32(0x3c00) & 0x08000000) && !(r32(0x3c00) & 0x600), "RB_EDRAM_TIMING at power-on");
    w32(0x3c00, (r32(0x3c00) & ~0xffu) | (9 << 3) | 0x100);
    check((r32(0x3c00) & 0x600) >= 0x400, "RB_EDRAM_TIMING reports the link trained");

    // +0x3C58 at power-on, as libxenon asserts after its first change.
    w32(0x3c58, r32(0x3c58) | 4);
    w32(0x3c58, r32(0x3c58) & ~3u);
    check(r32(0x3c58) == 0xff4, "+0x3C58 reads 0xFF4 after libxenon's first change");

    // The CRC ports: the comparison (0x80095C68) sees the test's CRCs in its slots.
    const auto &t = XBOX360::XENOS::edram::QUALIFICATION;
    bool crcs = true;
    for (u32 i = 0; i < 6; ++i) {
        const u32 v = edram_read(0x41);
        if (i < 4) crcs &= v == t.a[i];
    }
    for (u32 i = 0; i < 6; ++i) {
        const u32 v = r32(0x3ca8);
        if (i >= 1 && i <= 4) crcs &= v == t.b[i - 1];
    }
    check(crcs, "the CRC ports hold the test's CRCs where the kernel compares them");

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xbox360 Xenos EDRAM: all passed\n");
    return 0;
}
