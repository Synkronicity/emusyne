// Xenos microcode parsed (system/xbox360/xenos_ucode.h) and the tiled layout (xenos_tiling.h): the
// 1888 kernel's EDRAM training shaders (its test pattern's vertex and pixel shaders, its resolve's
// vertex shader, as its ring loads them), what the parse refuses, and the tiled offsets covering a
// macro tile once each.
#include <cstdio>
#include <set>
#include <vector>

#include "system/xbox360/xenos_tiling.h"
#include "system/xbox360/xenos_ucode.h"

namespace {

int failures = 0;
void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

namespace U = XBOX360::XENOS::UCODE;
char why[240];

// The training's shaders (1888: IM_LOAD_IMMEDIATE in bootanim's ring at the E74 test).
const std::vector<u32> VS = {0x30052003, 0x00001200, 0xc4000000, 0x00001005, 0x00001200, 0xc2000000, 0x00001006, 0x10071200,
                             0x22000000, 0x1df81000, 0x00253b08, 0x00000004, 0x00080000, 0x40253908, 0x00000200, 0xc8038000,
                             0x00b0b000, 0xc2000000, 0xc80f803e, 0x00000000, 0xc2010100, 0xc8000000, 0x00000000, 0x02000000};
const std::vector<u32> PS = {0x00011002, 0x00001200, 0xc4000000, 0x00001003, 0x00002200, 0x00000000,
                             0x50080001, 0x1f1ff688, 0x00004000, 0xc80f8000, 0x00000000, 0xc2000000};
const std::vector<u32> RESOLVE_VS = {0x10011002, 0x00001200, 0xc4000000, 0x00000000, 0x1003c200, 0x22000000,
                                     0x05f80000, 0x00253b48, 0x00000002, 0xc80f803e, 0x00000000, 0xc2000000};

} // namespace

int main() {
    U::program p;
    check(U::parse(VS, false, p, why, sizeof why), "the vertex shader parses");
    check(p.steps.size() == 5, "the vertex shader: two fetches and three ALU instructions");
    if (p.steps.size() == 5) {
        const auto &f0 = p.steps[0].vfetch, &f1 = p.steps[1].vfetch;
        check(p.steps[0].what == U::step::kind::vertex_fetch && f0.slot == 95 && f0.format == 37 && f0.stride == 4 &&
                  f0.offset == 0 && f0.dst_reg == 1 && f0.src_reg == 0 && f0.dst_swizzle == std::array<u8, 4>{0, 1, U::ZERO, U::ONE},
              "fetch 1: slot 95's float2 at 0, stride 4, into r1 as (x, y, 0, 1)");
        check(p.steps[1].what == U::step::kind::vertex_fetch && f1.slot == 95 && f1.stride == 4 && f1.offset == 2 && f1.dst_reg == 0 &&
                  f1.dst_swizzle == std::array<u8, 4>{0, 1, U::ZERO, U::ZERO},
              "fetch 2, a mini fetch: slot 95 and stride 4 from fetch 1, offset 2, into r0 as (u, v, 0, 0)");
        const auto &a0 = p.steps[2].op, &a1 = p.steps[3].op;
        check(a0.vector_op == U::V_MAX && a0.exporting && a0.vector_dest == 0 && a0.vector_mask == 3 && a0.src[0].temporary &&
                  a0.src[0].index == 0 && a0.src[0].swizzle == std::array<u8, 4>{0, 1, 1, 1},
              "ALU 1: interpolator 0's xy = max(r0, r0), the swizzle .xyyy");
        check(a1.vector_op == U::V_MAX && a1.exporting && a1.vector_dest == 62 && a1.vector_mask == 0xf && a1.src[0].index == 1 &&
                  a1.src[0].swizzle == std::array<u8, 4>{0, 1, 2, 3},
              "ALU 2: the position = r1");
        check(p.steps[4].op.vector_mask == 0 && !p.steps[4].op.exporting, "ALU 3 writes nothing");
    }

    check(U::parse(PS, true, p, why, sizeof why), "the pixel shader parses");
    check(p.steps.size() == 2, "the pixel shader: a texture fetch and an ALU instruction");
    if (p.steps.size() == 2) {
        const auto &t = p.steps[0].tfetch;
        check(p.steps[0].what == U::step::kind::texture_fetch && t.slot == 0 && t.dimension == 1 && t.src_reg == 0 && t.dst_reg == 0 &&
                  t.src_swizzle[0] == 0 && t.src_swizzle[1] == 1 && t.dst_swizzle == std::array<u8, 4>{0, 1, 2, 3} && !t.denormalized,
              "a 2D fetch from slot 0 at r0.xy into r0");
        check(p.steps[1].op.exporting && p.steps[1].op.vector_dest == 0 && p.steps[1].op.vector_mask == 0xf, "colour 0 = r0");
    }

    check(U::parse(RESOLVE_VS, false, p, why, sizeof why), "the resolve's vertex shader parses");
    check(p.steps.size() == 2 && p.steps[0].vfetch.slot == 95 && p.steps[0].vfetch.stride == 2 &&
              p.steps[0].vfetch.dst_swizzle == std::array<u8, 4>{0, 1, U::ONE, U::ONE},
          "the resolve: slot 95's float2s, stride 2, as (x, y, 1, 1)");

    // A scalar operation: ADDs writing r0.x reads src3's W and X (Xenia's `a` and `b`).
    std::vector<u32> scalar = PS;
    scalar[9] = (0u << 26) | (1u << 20) | (0x0f << 16); // ADDs into r0.x, the vector op into r0
    scalar[10] = 0x000000e4u; // src3's swizzle: its W lane reads z, its X lane x
    check(U::parse(scalar, true, p, why, sizeof why) && p.steps.size() == 2 && p.steps[1].op.scalar_operands == 2 &&
              p.steps[1].op.scalar_a.component == ((0xe4u >> 6) + 3) % 4 && p.steps[1].op.scalar_b.component == (0xe4u & 3),
          "ADDs: a is src3's W lane, b its X lane");
    // A kill is not parsed: the machine stops at the draw that uses it.
    scalar[9] = (35u << 26) | (0x0f << 16);
    check(!U::parse(scalar, true, p, why, sizeof why), "a kill refused");
    check(U::scalar_operands(0) == 2 && U::scalar_operands(1) == 1 && U::scalar_operands(19) == 1 && U::scalar_operands(23) == -1 &&
              U::scalar_operands(25) == 2 && U::scalar_operands(26) == 1 && U::scalar_operands(27) == 1 && U::scalar_operands(33) == 0 &&
              U::scalar_operands(39) == -1 &&
              U::scalar_operands(40) == 1 && U::scalar_operands(41) == -1 && U::scalar_operands(42) == 3 && U::scalar_operands(47) == 3 &&
              U::scalar_operands(49) == 1 && U::scalar_operands(50) == 0,
          "the scalar operations' operands, as Xenia's table");
    // Control flow other than exec, exec_end, alloc and nop is refused: the second exec a cond_jmp.
    std::vector<u32> jump = PS;
    jump[4] = (jump[4] & 0xffff0fffu) | (0xbu << 12);
    check(!U::parse(jump, true, p, why, sizeof why), "a jump refused");

    // The tiled layout: a 32x32 macro tile of 4-byte texels covers 1024 texels once each, and a
    // 64-wide surface's second macro tile follows the first.
    std::set<u32> seen;
    bool in_range = true;
    for (u32 y = 0; y < 32; ++y)
        for (u32 x = 0; x < 32; ++x) {
            const u32 o = XBOX360::XENOS::tiled_offset_2d(x, y, 32, 2);
            seen.insert(o);
            in_range &= o < 1024;
        }
    check(seen.size() == 1024 && in_range, "a macro tile's texels each in it once");
    seen.clear();
    for (u32 y = 0; y < 32; ++y)
        for (u32 x = 32; x < 64; ++x) seen.insert(XBOX360::XENOS::tiled_offset_2d(x, y, 64, 2));
    check(seen.size() == 1024 && *seen.begin() == 1024 && *seen.rbegin() == 2047, "the second macro tile follows the first");
    check(XBOX360::XENOS::tiled_bytes_2d(32, 8, 2) == 4096, "a 32x8 surface spans one 4 KB macro tile");

    if (failures) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("xbox360 Xenos microcode: all passed\n");
    return 0;
}
