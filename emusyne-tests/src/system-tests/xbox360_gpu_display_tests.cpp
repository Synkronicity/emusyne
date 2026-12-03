// The Xenos GPU's display line counter and viewport size (system/xbox360/xbox360_gpu.h), as the 1888
// kernel's vertical blank wait (0x80093F00) reads them: the viewport size 0 before written, the line
// counter derived from the time in the frame over the programmed vertical total, refused with none.
// Values are given as the registers hold them (the CPU's view swapped).
#include <bit>
#include <cstdio>

#include "system/xbox360/xbox360_gpu.h"

namespace {

int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

char why[240];
constexpr u64 FRAME = 1'000'000;

u32 line_at(XBOX360::GPU::core &g, u64 now) {
    u32 v = 0;
    if (!g.read(0x6530, v, now, why, sizeof why)) {
        std::printf("line counter refused: %s\n", why);
        ++failures;
    }
    return std::byteswap(v);
}

} // namespace

int main() {
    XBOX360::GPU::core g;
    g.reset();
    g.frame_cycles = FRAME;

    u32 v = 1;
    check(g.read(0x6584, v, 0, why, sizeof why) && v == 0, "the viewport size reads 0 before written");
    v = 1;
    check(g.read(0x6134, v, 0, why, sizeof why) && v == 0, "every display register reads 0 before written");
    check(g.write(0x6134, 0x12345678, why, sizeof why) && g.read(0x6134, v, 0, why, sizeof why) && v == 0x12345678,
          "a display register reads back as written");
    check(!g.read(0x6136, v, 0, why, sizeof why), "an unaligned display register read refuses");
    check(!g.read(0x6530, v, 0, why, sizeof why), "the line counter with no vertical total refuses");

    // The kernel's boot mode 0: 525 lines, written as 524.
    check(g.write(0x6010, std::byteswap(524u), why, sizeof why), "the vertical total is written");
    check(line_at(g, 0) == 0, "line 0 at a frame's start");
    check(line_at(g, FRAME / 2) == 262, "line 262 halfway through");
    check(line_at(g, FRAME - 1) == 524, "line 524 at a frame's end");
    check(line_at(g, 3 * FRAME + FRAME / 4) == 131, "the next frames over again");

    check(g.write(0x6584, std::byteswap((1280u << 16) | 480u), why, sizeof why), "the viewport size is written");
    check(g.read(0x6584, v, 0, why, sizeof why) && (std::byteswap(v) & 0xfff) == 480, "the viewport size reads back as written");
    check(line_at(g, FRAME / 2) == 262, "output lines until the active lines are written");

    // The 1888 kernel's 480-line mode with a 960x720 viewport: active lines 38-517 (+0x6014 =
    // 0x00260206), counted in the viewport's lines from the first active one.
    check(g.write(0x6014, std::byteswap(0x00260206u), why, sizeof why), "the active lines are written");
    check(g.write(0x6584, std::byteswap((960u << 16) | 720u), why, sizeof why), "a 720-line viewport is written");
    const auto at_line = [](u64 output_line) { return output_line * FRAME / 525 + 1; };
    check(line_at(g, at_line(38)) == 0, "0 at the first active line");
    check(line_at(g, at_line(278)) == 360, "halfway down the picture, half the viewport");
    check(line_at(g, at_line(518)) == 720, "the viewport's height at the picture's end (the kernel's flip waits for it)");
    check(line_at(g, at_line(0)) == (525 - 38) * 720 / 480, "on through the blank");

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xbox360 GPU display: all passed\n");
    return 0;
}
