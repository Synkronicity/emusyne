#include "system/genesis/mars/m32x_pwm.h"
#include "system/genesis/mars/m32x_vdp.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <vector>

using namespace genesis;

static void video() {
    M32X_VDP v{};
    v.reset();
    std::vector<u8> fb(0x20000);
    std::vector<u16> line(1280, 0x3000);
    auto word = [&](u32 at, u16 value) {
        fb[at] = value >> 8;
        fb[at + 1] = value;
    };
    word(0, 0x100); // First scanline begins at byte 0x200.
    v.bitmap_mode.mode = 2;
    word(0x200, 0x001f);
    word(0x202, 0x03e0);
    v.composite_line(fb.data(), line.data(), 0, true);
    for (u32 i = 0; i < 4; i++) {
        assert(line[i] == 0x801f);
        assert(line[4 + i] == 0x83e0);
    }

    // An opaque Genesis pixel wins unless the 32X priority/through bits select it.
    std::fill(line.begin(), line.end(), 0x0012);
    v.composite_line(fb.data(), line.data(), 0, true);
    assert(line[0] == 0x0012);
    v.bitmap_mode.pri = 1;
    v.composite_line(fb.data(), line.data(), 0, true);
    assert(line[0] == 0x801f);
    v.bitmap_mode.pri = 0;
    word(0x200, 0x801f);
    std::fill(line.begin(), line.end(), 0x0012);
    v.composite_line(fb.data(), line.data(), 0, true);
    assert(line[0] == 0x801f);

    v.bitmap_mode.mode = 1;
    v.cram[1] = 0x001f;
    v.cram[2] = 0x03e0;
    word(0x200, 0x0102);
    std::fill(line.begin(), line.end(), 0x3000);
    v.composite_line(fb.data(), line.data(), 0, true);
    assert(line[0] == 0x801f && line[4] == 0x83e0);
    v.screen_shift = 1;
    std::fill(line.begin(), line.end(), 0x3000);
    v.composite_line(fb.data(), line.data(), 0, true);
    assert(line[0] == 0x83e0);

    v.bitmap_mode.mode = 3;
    v.screen_shift = 0;
    v.cram[5] = 0x001f;
    v.cram[6] = 0x03e0;
    word(0x200, 0xff05);
    word(0x202, 0x3f06); // 256 red pixels, then 64 green.
    std::fill(line.begin(), line.end(), 0x3000);
    v.composite_line(fb.data(), line.data(), 0, true);
    assert(line[0] == 0x801f && line[1023] == 0x801f && line[1024] == 0x83e0 &&
           line[1279] == 0x83e0);
    std::fill(line.begin(), line.end(), 0x3000);
    v.composite_line(fb.data(), line.data(), 0, false);
    assert(line[12] == 0x3000 && line[13] == 0x801f && line[1279] == 0x3000);

    v.autofill_len = 3;
    v.autofill_addr = 0x12fe;
    v.autofill_data = 0x55aa;
    assert(v.autofill(fb.data()) == 4 && v.autofill_addr == 0x1202);
    for (u32 addr : {0x12feu, 0x12ffu, 0x1200u, 0x1201u})
        assert(fb[addr * 2] == 0x55 && fb[addr * 2 + 1] == 0xaa);
    v.bitmap_mode.mode = 2;
    v.frame_ctrl = 0;
    v.fb_display = 0;
    v.reg_write(0x0a, 1, 0xffff);
    assert(v.fb_display == 0 && v.fs_pending == 1);
    v.frame_ctrl = 0x8000;
    v.reg_write(0x0a, 1, 0xffff);
    assert(v.fb_display == 1);
    assert(v.reg_read(0xfe, 0x1234, false) == 0x1234);
}

static void audio() {
    M32X_PWM p{};
    p.reset();
    assert(p.read_reg(4, 0) == 0x4000 && p.read_reg(6, 0) == 0x4000);
    p.write_reg(0, 0xffff);
    assert(p.ctrl.u == 0x0f8f);
    p.write_reg(2, 0xffff);
    assert(p.cycle == 0x0fff);
    p.write_reg(0, 5);
    p.write_reg(2, 257);
    p.write_reg(4, 129);
    p.write_reg(4, 257);
    p.write_reg(4, 1);
    assert(p.read_reg(4, 0) == 0x8001);
    float l = 0, r = 0;
    p.step(l, r);
    assert(l == 0.0f && p.lcount == 2);
    p.step(l, r);
    assert(l == 1.0f && p.lcount == 1);
    p.step(l, r);
    assert(l == -1.0f && p.lcount == 0);
    p.write_reg(8, 129);
    assert(p.mono_flag && p.lcount == 1 && p.rcount == 1);
    assert((p.read_reg(0, 0) & 0x10) != 0);
    p.write_reg(6, 42);
    assert(!p.mono_flag && p.rcount == 2);
    assert(p.read_reg(0xfe, 0x1234) == 0x1234);
}

int main() {
    video();
    audio();
    std::puts("32X VDP/PWM component checks passed");
}
