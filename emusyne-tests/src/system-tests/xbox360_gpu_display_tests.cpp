// The Xenos GPU's display line counter and viewport size (system/xbox360/gpu/xbox360_gpu.h), as the 1888
// kernel's vertical blank wait (0x80093F00) reads them: the viewport size 0 before written, the line
// counter derived from the time in the frame over the programmed vertical total, refused with none.
// Values are given as the registers hold them (the CPU's view swapped).
#include <algorithm>
#include <bit>
#include <cstdio>

#include "system/xbox360/gpu/xbox360_gpu.h"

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
    check(g.frame_num == XBOX360::GPU::core::NTSC_FRAME_NUM && g.frame_den == XBOX360::GPU::core::NTSC_FRAME_DEN && g.frame_origin == 0,
          "525 lines at NTSC's 60000/1001 Hz, the frames from 0");
    // The lines in round numbers from here: a frame FRAME cycles long.
    g.frame_num = FRAME;
    g.frame_den = 1;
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

    // The line compare: the kernel's 676-677 (+0x6538) with its interrupt enabled (INT_MASK bit 4),
    // ticked each sixteenth of a frame: once a frame, acknowledged through +0x653C bit 4. Time only
    // runs forward: the reads above left the clock at a frame's first cycle (1), and the compare's
    // line (676 of the 720-line viewport) is output line 489, 0.93 of a frame in: four times by
    // four frames' end. (Three before its programmed line was modelled, 5219e9a55.)
    static int raised = 0;
    g.graphics_interrupt = [](void *, char *, size_t) { ++raised; return true; };
    check(g.write(0x6538, std::byteswap(0x02a502a4u), why, sizeof why), "the line compare is written");
    check(g.write(0x6540, std::byteswap(0x10u), why, sizeof why), "the line compare's interrupt is enabled");
    for (u64 t = FRAME; t <= 4 * FRAME; t += FRAME / 16) g.tick(t, why, sizeof why);
    check(raised == 4, "the line compare raises the graphics interrupt once a frame");
    check(g.read(0x653c, v, 4 * FRAME, why, sizeof why) && (std::byteswap(v) & 1), "D1MODE_VLINE_STATUS bit 0 once it has passed");
    check(g.read(0x6544, v, 4 * FRAME, why, sizeof why) && (std::byteswap(v) & 0x10000), "the summary's bit 16");
    check(g.write(0x653c, std::byteswap(0x10u), why, sizeof why) && g.read(0x653c, v, 4 * FRAME, why, sizeof why) && !(std::byteswap(v) & 1),
          "bit 4 written acknowledges it");

    // The frame's rate from the mode's totals (+0x6000, +0x6010, each less one): the vertical blank
    // (its interrupt, INT_MASK bit 0) at each frame's start before the active lines are written,
    // ticked at each time the display asks for (display_due).
    static int vblanks = 0;
    const auto vblanks_until = [](XBOX360::GPU::core &k, u64 from, u64 end, u64 &last) {
        vblanks = 0;
        last = 0;
        for (u64 t = from; t < end;) {
            t = std::max(t + 1, k.display_due.load());
            if (t > end) break;
            const int before = vblanks;
            k.tick(t, why, sizeof why);
            if (vblanks != before) last = t;
        }
        return vblanks;
    };
    {
        XBOX360::GPU::core k;
        k.reset();
        k.graphics_interrupt = [](void *, char *, size_t) { ++vblanks; return true; };
        check(k.write(0x6000, std::byteswap(1649u), why, sizeof why) && k.write(0x6010, std::byteswap(749u), why, sizeof why),
              "720p's totals are written");
        check(k.frame_num == XBOX360::GPU::core::NTSC_FRAME_NUM && k.frame_den == XBOX360::GPU::core::NTSC_FRAME_DEN,
              "720p's 1650 x 750 at NTSC's 60000/1001 Hz, as the 17559 kernel reports it");
        check(k.write(0x6540, std::byteswap(1u), why, sizeof why), "the vertical blank's interrupt is enabled");
        u64 last = 0;
        // 60 frames of 1001/60000 s: 1.001 s, 3,203,200,000 cycles, the last on that very cycle.
        check(vblanks_until(k, 0, 3'203'200'000ull, last) == 60 && last == 3'203'200'000ull, "60 vertical blanks in 1.001 s, the 60th at its end");
        check(vblanks_until(k, last, last + 160'160'000ull, last) == 3 && last == 3'363'360'000ull, "three more each 160,160,000 cycles");
        // A PAL mode (625 lines): 50 Hz, its frames from the write.
        const u64 at = last + 1'000'000;
        k.tick(at, why, sizeof why);
        check(k.write(0x6000, std::byteswap(863u), why, sizeof why) && k.write(0x6010, std::byteswap(624u), why, sizeof why),
              "a PAL mode's totals are written");
        check(k.frame_num == XBOX360::GPU::core::PAL_FRAME_NUM && k.frame_den == XBOX360::GPU::core::PAL_FRAME_DEN && k.frame_origin == at,
              "625 lines at 50 Hz, the frames restarted at the write");
        check(vblanks_until(k, at, at + 50 * 64'000'000ull, last) == 50 && last == at + 50 * 64'000'000ull, "50 vertical blanks a second");
        // CEA-861's 720p50 (1980 x 750) is PAL's rate too; back to 720p60's frame, NTSC's.
        check(k.write(0x6000, std::byteswap(1979u), why, sizeof why) && k.write(0x6010, std::byteswap(749u), why, sizeof why) &&
                  k.frame_num == XBOX360::GPU::core::PAL_FRAME_NUM,
              "720p50's 1980 x 750 at 50 Hz");
        check(k.write(0x6000, std::byteswap(1649u), why, sizeof why) && k.frame_num == XBOX360::GPU::core::NTSC_FRAME_NUM,
              "720p60's 1650 x 750 at NTSC's again");
    }

    // The board's frame ends where the display's next frame starts (one schedule), and a rate set
    // stands in place of the mode's until cleared.
    {
        XBOX360::GPU::core m;
        m.reset();
        check(m.frame_end_after(0) == 53'386'667 && m.frame_end_after(53'386'667) == 106'773'334 &&
                  m.frame_end_after(160'160'000) == 213'546'667,
              "frames end on NTSC's frame starts, the fraction carried (160,160,000 cycles each three)");
        m.set_rate(160'000'000, 3);
        check(m.frame_num == 160'000'000 && m.frame_end_after(0) == 53'333'334, "60 Hz set: frames of 160,000,000/3 cycles");
        check(m.write(0x6010, std::byteswap(624u), why, sizeof why) && m.frame_num == 160'000'000, "a set rate holds whatever the mode");
        m.reset();
        check(m.frame_num == 160'000'000, "a set rate is kept across a reset");
        m.set_rate(0, 0);
        check(m.frame_num == XBOX360::GPU::core::NTSC_FRAME_NUM, "cleared: the mode's again (none written since the reset: NTSC's)");
    }

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xbox360 GPU display: all passed\n");
    return 0;
}
