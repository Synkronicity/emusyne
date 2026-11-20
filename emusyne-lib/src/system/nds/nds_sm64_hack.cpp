// A port of LRFLEW's AM64DS patcher for the Wii U Virtual Console:
//     https://github.com/LRFLEW/AM64DS_WiiU      (Apache License 2.0)
//
// A custom IO register at 0x04000150, the same register address the Wii U's DS emulator exposes,
// returns the magnitude/x/y/angle fixed-point values SM64DS's controls struct uses.
//
// Attribution / licensing: ANY_PAT_BIN and GET_ANALOG_BIN below are assembled verbatim from
// AM64DS_WiiU/arm_asm/{any_pat,get_analog}.s, and PATCH_OFFSETS + the patch table reproduce
// AM64DS_WiiU/installer/ntr_patch.cpp. Those are (c) LRFLEW, Apache-2.0; see
// docs/THIRD_PARTY_NOTICES.md. The rest of this file (Emusyne wiring, the IO register,
// host-stick mapping, install/uninstall) is Emusyne's own MIT code. No GPL DeSmuME /
// AM64DS_DeSmuME code is used.

#include "nds_bus.h"

#include <cmath>
#include <cstring>

namespace NDS {

// AM64DS_WiiU/arm_asm/any_pat.s, assembled for ARMv5TE (Apache-2.0, (c) LRFLEW).
// Runs the displaced instruction bic r3,r1,#0x1f. Ends with the "AMDS" magic.
static const u32 ANY_PAT_BIN[24] = {
    0xe28f6058, 0xe4960008, 0xe3500000, 0x0a000010, 0xe5165004, 0xba000004,
    0xe4962004, 0xe4852004, 0xe2500001, 0x1afffffb, 0xeafffff5, 0xe3c00102,
    0xe4962008, 0xe4953004, 0xe1520003, 0x1a000001, 0xe5162004, 0xe5052004,
    0xe2500001, 0x1afffff7, 0xeaffffeb, 0xe3c1301f, 0xeafff8d8, 0x53444d41,
};

// AM64DS_WiiU/arm_asm/get_analog.s, assembled for ARMv5TE (Apache-2.0, (c) LRFLEW):
//   mov r3,#0x04000000 ; orr r3,r3,#0x150 ; ldm r3,{r0,r1}
//   add r3,r9,#8       ; stm r3,{r0,r1}   ; mov r0,#1 ; strb r0,[r9,#0x14]
//   b get_btn; the offset to get_btn is constant across regions
static const u32 GET_ANALOG_BIN[8] = {
    0xe3a03301, 0xe3833e15, 0xe8930003, 0xe2893008,
    0xe8830003, 0xe3a00001, 0xe5c90014, 0xea0000bc,
};

static constexpr u32 BRANCH_OFF = 0x495C;
static constexpr u32 BLOCK_OFF = 0x65A0;
static constexpr u32 BRANCH_INST = 0xEA00070F;

struct sm64_offsets {
    u32 touch_buttons, direction_input, dpad_mapping, draw_target, draw_touch_buttons;
};
static const sm64_offsets PATCH_OFFSETS[6] = {
    {0x020244EC, 0x0202B320, 0x02073324, 0x020F0D88, 0x020F2584},
    {0x02024724, 0x0202B5A8, 0x020738C8, 0x020F0588, 0x020F1D98},
    {0x02024A68, 0x0202B3E4, 0x0206FF14, 0x020F9780, 0x020FAFB4},
    {0x02024D60, 0x0202C404, 0x02075658, 0x020FA7C0, 0x020FC0C0},
    {0x02024760, 0x0202B5E4, 0x02074044, 0x020F2848, 0x020F4058},
    {0x0202475C, 0x0202B5E0, 0x02074168, 0x020F1768, 0x020F2F78},
};

static u32 rd_le32(const u8 *p) {
    return static_cast<u32>(p[0]) | (static_cast<u32>(p[1]) << 8) | (static_cast<u32>(p[2]) << 16) | (static_cast<u32>(p[3]) << 24);
}


u8 SM64DS_analog::reg_byte(u32 off) const {
    u16 v = 0;
    switch ((off >> 1) & 3) {
    case 0: v = mag; break;
    case 1: v = x; break;
    case 2: v = y; break;
    case 3: v = ang; break;
    }
    return (off & 1) ? static_cast<u8>(v >> 8) : static_cast<u8>(v & 0xFF);
}

void SM64DS_analog::set_value(f32 sx, f32 sy) {
    f32 m = std::sqrt(sx * sx + sy * sy);
    f32 a = std::atan2(sx, sy);
    if (m > 1.0f) { sx /= m; sy /= m; m = 1.0f; }
    x = static_cast<u16>(static_cast<i16>(std::lround(sx * 4096.0f)));
    y = static_cast<u16>(static_cast<i16>(std::lround(sy * 4096.0f)));
    mag = static_cast<u16>(static_cast<i16>(std::lround(m * 4096.0f)));
    ang = static_cast<u16>(static_cast<i16>(std::lround(a * 10430.37835047f)));
}


void core::sm64_detect() {
    sm64.is_sm64ds = false;
    sm64.region = -1;
    sm64.installed = false;
    if (!cart.ROM.ptr || cart.ROM.size < 0x200) return;

    const u8 *h = static_cast<const u8 *>(cart.ROM.ptr);
    if (memcmp(h + 0x0C, "ASM", 3) != 0) return;
    const char reg = static_cast<char>(h[0x0F]);
    if (reg != 'E' && reg != 'J' && reg != 'P' && reg != 'K') return;

    const i32 idx = (((reg - 1) & 3)) | (static_cast<i32>(h[0x1E]) << 2);
    if (idx < 0 || idx >= 6) return;

    sm64.is_sm64ds = true;
    sm64.region = idx;
    const u32 bin9_off = rd_le32(h + 0x20);
    const u32 bin9_lo = rd_le32(h + 0x28);
    sm64.branch_ram = (BRANCH_OFF - bin9_off) + bin9_lo;
    sm64.block_ram = (BLOCK_OFF - bin9_off) + bin9_lo;
    printf("\n[SM64DS-analog] detected ASM%c rev%d -> row %d; loader @%08X branch @%08X",
           reg, h[0x1E], idx, sm64.block_ram, sm64.branch_ram);
}


void core::sm64_install() {
    if (sm64.installed || sm64.region < 0) return;
    const sm64_offsets &o = PATCH_OFFSETS[sm64.region];

    u32 bw[51];
    memcpy(bw, ANY_PAT_BIN, sizeof(ANY_PAT_BIN));
    i32 i = 24;
    bw[i++] = 1; bw[i++] = o.touch_buttons; bw[i++] = 0xEA00000C;
    bw[i++] = 8; bw[i++] = o.direction_input;
    memcpy(&bw[i], GET_ANALOG_BIN, sizeof(GET_ANALOG_BIN)); i += 8;
    bw[i++] = 2; bw[i++] = o.dpad_mapping; bw[i++] = 0x02000100; bw[i++] = 0x00000000;
    bw[i++] = 0x80000001u; bw[i++] = o.draw_target; bw[i++] = 0xE7D22001; bw[i++] = 0xE3A02000;
    bw[i++] = 0x80000001u; bw[i++] = o.draw_touch_buttons; bw[i++] = 0xE19100B0; bw[i++] = 0xEA000070;
    bw[i++] = 0; bw[i++] = 0;

    const auto saved_ws = waitstates.current_transaction;
    auto rd = [&](u32 a) { return mainbus_read9<4, false, true>(this, a, 0); };
    auto wr = [&](u32 a, u32 v) { mainbus_write9<4, false>(this, a, 0, v); };

    sm64.bak_branch = rd(sm64.branch_ram);
    for (i32 w = 0; w < 51; w++) sm64.bak_block[w] = rd(sm64.block_ram + 4 * w);
    for (i32 w = 0; w < 8; w++) sm64.bak_dir[w] = rd(o.direction_input + 4 * w);
    sm64.bak_touch = rd(o.touch_buttons);

    for (i32 w = 0; w < 51; w++) wr(sm64.block_ram + 4 * w, bw[w]);
    wr(sm64.branch_ram, BRANCH_INST);

    sm64.installed = true;
    waitstates.current_transaction = saved_ws;
    printf("\n[SM64DS-analog] loader installed");
}

void core::sm64_uninstall() {
    if (!sm64.installed || sm64.region < 0) return;
    const sm64_offsets &o = PATCH_OFFSETS[sm64.region];

    const auto saved_ws = waitstates.current_transaction;
    auto wr = [&](u32 a, u32 v) { mainbus_write9<4, false>(this, a, 0, v); };

    wr(sm64.branch_ram, sm64.bak_branch);
    for (i32 w = 0; w < 51; w++) wr(sm64.block_ram + 4 * w, sm64.bak_block[w]);
    for (i32 w = 0; w < 8; w++) wr(o.direction_input + 4 * w, sm64.bak_dir[w]);
    wr(o.touch_buttons, sm64.bak_touch);

    sm64.installed = false;
    waitstates.current_transaction = saved_ws;
    printf("\n[SM64DS-analog] loader uninstalled");
}

void core::sm64_update() {
    for (HID_analog_axis &axis : pios.controller.controller.analog_axes) axis.enabled = sm64.active();
    if (!sm64.active()) {
        if (sm64.installed) sm64_uninstall();
        return;
    }

    if (controller.pio) {
        auto &ax = controller.pio->controller.analog_axes;
        if (ax.size() >= 2) {
            // Host axes 0..0xFFFF centred at 0x8000; stick_x +right, stick_y +down, SDL.
            // SM64DS's register uses the same orientation.
            const f32 rx = (static_cast<f32>(ax[0].value) - 32768.0f) / 32768.0f;
            const f32 ry = (static_cast<f32>(ax[1].value) - 32768.0f) / 32768.0f;
            sm64.set_value(rx, ry);
        }
    }
    if (!sm64.installed) sm64_install();
}

}
