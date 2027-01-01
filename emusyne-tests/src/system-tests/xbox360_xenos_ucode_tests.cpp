// Xenos microcode parsed (system/xbox360/gpu/xenos_ucode.h) and the tiled layout (xenos_tiling.h): the
// 1888 kernel's EDRAM training shaders (its test pattern's vertex and pixel shaders, its resolve's
// vertex shader, as its ring loads them), what the parse refuses, and the tiled offsets covering a
// macro tile once each.
#include <array>
#include <cstdio>
#include <set>
#include <tuple>
#include <vector>

#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

#include "system/xbox360/gpu/xenos_draw.h"
#include "system/xbox360/gpu/xenos_export.h"
#include "system/xbox360/gpu/xenos_tiling.h"
#include "system/xbox360/gpu/xenos_ucode.h"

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

// BioShock Infinite's GPU memory copy (on 17559, after its logos): eight 16:16:16:16 fetches of a
// vertex's 64 bytes, its index times 8 (c255.w) less c6.x, two exports of four elements to c5's
// stream, the second at the index + 4 (c255.z).
const std::vector<u32> COPY_VS = {
    0xf5556005, 0x400b1203, 0x12003025, 0x00000002, 0x600fc600, 0x12000000, 0x00000002, 0x5015c600, 0x12000000, 0x00000000,
    0x101ac200, 0x12000000, 0x00000000, 0x0005c400, 0x22000000, 0x3df88000, 0x001a24c1, 0x00000010, 0x05f87000, 0x401a24c1,
    0x00000210, 0x05f86000, 0x401a24c1, 0x00000410, 0x05f85000, 0x401a24c1, 0x00000610, 0x3df84000, 0x001a24c1, 0x00000810,
    0x05f83000, 0x401a24c1, 0x00000a10, 0x05f82000, 0x401a24c1, 0x00000c10, 0x05f81000, 0x401a24c1, 0x00000e10, 0xc8010000,
    0x026c6c00, 0xa0000600, 0xa8100000, 0x00000000, 0xc20000ff, 0xc80f8020, 0x006c6000, 0x8b00ff05, 0xc80f8021, 0x00000000,
    0xe2080800, 0xc80f8022, 0x00000000, 0xe2070700, 0xc80f8023, 0x00000000, 0xe2060600, 0xc80f8024, 0x00000000, 0xe2050500,
    0xb0100000, 0x000000c0, 0xc20000ff, 0xc80f8020, 0x006c6000, 0x8b00ff05, 0xc80f8021, 0x00000000, 0xe2040400, 0xc80f8022,
    0x00000000, 0xe2030300, 0xc80f8023, 0x00000000, 0xe2020200, 0xc80f8024, 0x00000000, 0xe2010100, 0xc80f803e, 0x046c6c00,
    0xa580ff00, 0x00000000, 0x00000000, 0x00000000};

// BioShock Infinite's loop (17559, a pixel shader at frame ~9900 free running): three execs, a
// loop_start on loop constant 31 (skipping to 7), two execs (with two texture fetches), its
// loop_end, an alloc and the exec_end.
const std::vector<u32> LOOP_PS = {
    0x00006005, 0x600b1200, 0x12000000, 0x00002011, 0x00071200, 0x7000001f, 0x02506013, 0x30191200, 0x12000000, 0x001f0004,
    0x00008400, 0xc4000000, 0x0000201c, 0x00002200, 0x00000000, 0xc8030004, 0x006dc700, 0xa1000a00, 0xc8060001, 0x04bc6100,
    0xa0040800, 0xc8040000, 0x00b2b26c, 0xd10101ff, 0xa04c0004, 0x0071dbc6, 0x210a0a80, 0xa8800000, 0x00000002, 0xc20000ff,
    0x4c170102, 0x00b4b41b, 0x22ffff00, 0xa04f0003, 0x046c6c1b, 0xa580ff80, 0xa8430001, 0x00c56c02, 0xc10101ff, 0xc8040000,
    0x00c61b00, 0xe3000000, 0xc80c0000, 0x00acc600, 0xe1010000, 0xc80f0001, 0x00cba000, 0xa100fe00, 0x14160000, 0x00cbbc1b,
    0xe1040001, 0xa8830104, 0x006dc480, 0xc004010a, 0xac490100, 0x00b0b041, 0x81040a0a, 0x142f0104, 0x00f8a0c6, 0xa2000902,
    0xc80f0005, 0x00000a00, 0xa3040900, 0x100840a1, 0x1f1ff688, 0x00004000, 0xb80850a1, 0x1f1ff688, 0x00004000, 0x14180102,
    0x00b1c6b1, 0xe0020202, 0x14060002, 0x00bcc61b, 0xa101fe02, 0x041f0200, 0x0016006c, 0xe0010002, 0xc80f0003, 0x00006c00,
    0xeb050103, 0xc80f0003, 0x0000b100, 0xeb040103, 0x4c100000, 0x0000006c, 0xe2000002, 0xc80f8000, 0x00006c00, 0xe1030000,
    0x00000000, 0x00000000, 0x00000000};
// Two loops, one in the other: loop_start 0 (skip to 6), loop_start 1 repeating aL (skip to 5);
// exec mul r1 = c5[aL] * r0; exec max r2 = max(r2, r1); loop_end 1 breaking where p0 is 1;
// loop_end 0; exec_end colour 0 = max(r2, r2).
const std::vector<u32> NESTED_PS = {0x00000006, 0x20057000, 0x70000001, 0x00001004, 0x10051000, 0x10000000, 0x00210002,
                                    0x00018400, 0x80000000, 0x00001006, 0x00002000, 0x00000000, 0xc80f0001, 0x80000000,
                                    0x41050000, 0xc80f0002, 0x00000000, 0xc2020100, 0xc80f8000, 0x00000000, 0xc2020200};

} // namespace

// How each vertex fetch's index is known (XENOS::fetch_indices): steps written here by hand.
void fetch_index_kinds() {
    using namespace XBOX360::XENOS;
    const auto fetch = [](u32 by_reg, u32 by_component, u32 to_reg, std::array<u8, 4> swizzle = {0, 1, 2, 3}) {
        U::step s;
        s.what = U::step::kind::vertex_fetch;
        s.vfetch.src_reg = by_reg, s.vfetch.src_component = by_component, s.vfetch.dst_reg = to_reg, s.vfetch.dst_swizzle = swizzle;
        return s;
    };
    const auto vector = [](u32 op, u32 to_reg, u32 mask) {
        U::step s;
        s.what = U::step::kind::alu;
        s.op.vector_op = op, s.op.vector_dest = to_reg, s.op.vector_mask = mask, s.op.scalar_op = U::S_RETAIN_PREV;
        return s;
    };
    const auto scalar = [](u32 op, u32 to_reg, u32 mask) {
        U::step s;
        s.what = U::step::kind::alu;
        s.op.vector_op = U::V_MAX, s.op.scalar_op = op, s.op.scalar_dest = to_reg, s.op.scalar_mask = mask;
        return s;
    };
    const auto loop = [](bool start) {
        U::step s;
        s.what = start ? U::step::kind::loop_start : U::step::kind::loop_end;
        return s;
    };
    const auto all = [](std::vector<U::step> steps, u64 met = 0) {
        U::program p;
        p.steps = std::move(steps);
        std::vector<fetch_index> k;
        fetch_indices(p, met, k);
        return k;
    };
    const auto kinds = [&](std::vector<U::step> steps, u64 met = 0) {
        std::vector<u8> k;
        for (const fetch_index &f : all(std::move(steps), met)) k.push_back(f.kind);
        return k;
    };
    using K = std::vector<u8>;
    constexpr u8 V = FETCH_BY_VERTEX, F = FETCH_BY_FLAG, O = FETCH_BY_OTHER;
    // The vertex's own index until r0.x is written; another register or component is not it.
    check(kinds({fetch(0, 0, 1), fetch(0, 0, 2), fetch(1, 0, 3), fetch(0, 1, 3)}) == K{V, V, O, O}, "fetches by r0.x, by r1.x and by r0.y");
    check(kinds({fetch(0, 0, 0, {1, 0, 3, 2}), fetch(0, 0, 1), fetch(0, 3, 1)}) == K{V, O, O}, "r0 written by a fetch: its components are data");
    check(kinds({fetch(0, 0, 0, {U::KEEP, 0, 1, 2}), fetch(0, 0, 1)}) == K{V, V}, "a fetch that keeps r0.x");
    // Far Cry 3's records: sgt into every component of r0 (the fetches then by r0.w, z, y and x), and sgts into r0.x.
    check(kinds({fetch(0, 0, 2), vector(U::V_SGT, 0, 0xf), fetch(0, 3, 1), fetch(0, 2, 7), fetch(0, 1, 8), fetch(0, 0, 6)}) == K{V, F, F, F, F}, "sgt into r0, then fetches by its components");
    check(kinds({fetch(0, 0, 3), scalar(8, 0, 1), fetch(0, 0, 8), fetch(0, 1, 8)}) == K{V, F, O}, "sgts into r0.x alone");
    check(kinds({vector(U::V_SEQ, 5, 4), vector(U::V_SNE, 5, 2), scalar(9, 5, 1), fetch(5, 2, 1), fetch(5, 1, 1), fetch(5, 0, 1), fetch(5, 3, 1)}) == K{F, F, F, O}, "seq, sne and sges into r5");
    // Arithmetic is not a flag; nor is a flag once more is done to it.
    check(kinds({vector(U::V_MAD, 0, 1), fetch(0, 0, 1)}) == K{O}, "mad into r0.x");
    check(kinds({vector(U::V_SGT, 0, 1), vector(U::V_ADD, 0, 1), fetch(0, 0, 1)}) == K{O}, "a flag added to");
    check(kinds({scalar(13, 0, 1), fetch(0, 0, 1)}) == K{O}, "floors into r0.x");
    // The vertex's index times a constant (Fable II's quads: mul r0.yz, r0.xxxx, c255.xxyy, then fetches by r0.y).
    {
        const auto mul = [&](u32 to_reg, u32 mask, u32 temp, std::array<u8, 4> temp_swizzle, u32 constant, std::array<u8, 4> constant_swizzle) {
            U::step s = vector(U::V_MUL, to_reg, mask);
            s.op.src[0].temporary = true, s.op.src[0].index = temp, s.op.src[0].swizzle = temp_swizzle;
            s.op.src[1].index = constant, s.op.src[1].swizzle = constant_swizzle;
            return s;
        };
        const fetch_index X{FETCH_BY_SCALED, 0, 255}, Y{FETCH_BY_SCALED, 1, 255};
        const U::step quads = mul(0, 6, 0, {0, 0, 0, 0}, 255, {0, 0, 1, 1});
        check(all({quads, fetch(0, 1, 5), fetch(0, 2, 1), fetch(0, 0, 3), fetch(0, 3, 3)}) == std::vector<fetch_index>{X, Y, {FETCH_BY_VERTEX, 0, 0}, {}},
              "r0.yz = r0.x times c255.x and c255.y: fetches by r0.y, r0.z, r0.x and r0.w");
        U::step swapped = quads;
        std::swap(swapped.op.src[0], swapped.op.src[1]);
        check(all({swapped, fetch(0, 1, 5)}) == std::vector<fetch_index>{X}, "the constant first");
        // Every component reads r0.x as it was before the instruction, also where the instruction writes it.
        check(all({mul(0, 3, 0, {0, 0, 0, 0}, 255, {1, 0, 0, 0}), fetch(0, 0, 5), fetch(0, 1, 5)}) == std::vector<fetch_index>{Y, X}, "r0.xy = r0.x times c255.yx");
        // Not it: another component of r0, a product of a product, a negated or absolute operand, a constant by a0, a
        // clamped result, a product of two temporaries or two constants, one that may not happen.
        check(kinds({mul(0, 2, 0, {1, 1, 1, 1}, 255, {0, 0, 0, 0}), fetch(0, 1, 5)}) == K{O}, "r0.y times a constant");
        check(kinds({quads, mul(0, 2, 0, {1, 1, 1, 1}, 255, {0, 0, 0, 0}), fetch(0, 1, 5)}) == K{O}, "the product times a constant again");
        for (u32 which = 0; which < 6; ++which) {
            U::step s = quads;
            (which == 0 ? s.op.src[0].negate : which == 1 ? s.op.src[0].absolute : which == 2 ? s.op.src[1].negate : which == 3 ? s.op.src[1].absolute
             : which == 4 ? s.op.src[1].relative : s.op.vector_clamp) = true;
            check(kinds({s, fetch(0, 1, 5)}) == K{O}, "a negated, absolute, a0-relative or clamped product");
        }
        U::step temps = quads;
        temps.op.src[1].temporary = true, temps.op.src[1].index = 4;
        check(kinds({temps, fetch(0, 1, 5)}) == K{O}, "r0.x times a temporary");
        check(kinds({vector(U::V_MUL, 0, 2), fetch(0, 1, 5)}) == K{O}, "a constant times a constant");
        U::step maybe = quads;
        maybe.predicated = true;
        check(kinds({maybe, fetch(0, 1, 5)}) == K{O}, "a predicated product");
        check(all({quads, maybe, fetch(0, 1, 5)}) == std::vector<fetch_index>{X}, "a predicated product over the same product");
    }
    // A write that may not happen: known only where both ways agree.
    {
        U::step maybe = vector(U::V_SGT, 0, 1);
        maybe.predicated = true;
        check(kinds({maybe, fetch(0, 0, 1)}) == K{O}, "a predicated flag over the vertex's index");
        U::step first = vector(U::V_SGE, 0, 1);
        check(kinds({first, maybe, fetch(0, 0, 1)}) == K{F}, "a predicated flag over a flag");
        U::step jumped = vector(U::V_MUL, 0, 1);
        jumped.saved = 1;
        check(kinds({first, jumped, fetch(0, 0, 1)}) == K{O}, "arithmetic that may be jumped over");
    }
    // Loops: a fetch in one is not known, and a write in one is a write that may not have happened yet.
    check(kinds({loop(true), fetch(0, 0, 1), loop(false), fetch(0, 0, 2)}) == K{O, V}, "a fetch in a loop");
    check(kinds({loop(true), vector(U::V_SGT, 0, 1), loop(false), fetch(0, 0, 2)}) == K{O}, "a flag written in a loop");
    // Steps that do not run are not looked at, and still have their place.
    {
        U::step off = vector(U::V_MUL, 0, 1);
        off.guard = 3;
        U::step off_fetch = fetch(0, 0, 0);
        off_fetch.guard = 3;
        check(kinds({off, off_fetch, fetch(0, 0, 1)}, 0) == K{O, V}, "steps whose guard is not met");
        check(kinds({off, off_fetch, fetch(0, 0, 1)}, 1ull << 3) == K{O, O}, "the same steps with it met");
    }
    // A fetched component as the next fetch's index. Far Cry 3's: 16:16:16:16 integers by the vertex's index into r4 as
    // y x w z, then the object's record by r4.w: the fetch's own third component (z).
    {
        U::step first = fetch(0, 0, 4, {1, 0, 3, 2});
        first.vfetch.format = 26, first.vfetch.integer = true, first.vfetch.is_signed = true;
        const auto k = all({first, fetch(4, 3, 2), fetch(4, 0, 2), fetch(0, 0, 5)});
        check(k.size() == 4 && k[0].kind == V && k[1] == fetch_index{FETCH_BY_FETCHED, 2, 0} && k[2] == fetch_index{FETCH_BY_FETCHED, 1, 0} && k[3].kind == V,
              "fetches by the components of a 16:16:16:16 integer fetch");
        // Not from a fetch that was not by the vertex's index itself, a float format, or a predicated one.
        U::step second = fetch(4, 3, 6);
        second.vfetch.format = 26, second.vfetch.integer = true;
        check(kinds({first, second, fetch(6, 0, 1)}) == K{V, FETCH_BY_FETCHED, O}, "a fetch by a value fetched by a fetched value");
        U::step floats = fetch(0, 0, 4);
        floats.vfetch.format = 38;
        check(kinds({floats, fetch(4, 3, 2)}) == K{V, O}, "a fetch by a float component");
        U::step maybe = first;
        maybe.predicated = true;
        check(kinds({maybe, fetch(4, 3, 2)}) == K{V, O}, "a fetch by a predicated fetch's component");
        // Normalised and unsigned: 0 to 1. Signed and normalised: not known.
        U::step unit = fetch(0, 0, 4);
        unit.vfetch.format = 6;
        check(kinds({unit, fetch(4, 2, 2)}) == K{V, F}, "a fetch by an unsigned normalised component");
        unit.vfetch.is_signed = true;
        check(kinds({unit, fetch(4, 2, 2)}) == K{V, O}, "a fetch by a signed normalised component");
        // Components the format does not have (16:16 has two: z reads 0, w reads 1), and the swizzle's constants.
        U::step two = fetch(0, 0, 4, {0, 1, 2, 3});
        two.vfetch.format = 25, two.vfetch.integer = true;
        check(kinds({two, fetch(4, 2, 2), fetch(4, 3, 2), fetch(4, 1, 2)}) == K{V, F, F, FETCH_BY_FETCHED}, "fetches by the components 16:16 lacks, and one it has");
        check(kinds({fetch(0, 0, 4, {U::ZERO, U::ONE, 0, 1}), fetch(4, 0, 2), fetch(4, 1, 2)}) == K{V, F, F}, "fetches by a swizzle's 0 and 1");
    }
    // Other arithmetic on the index (BY_TERM), as instances are told apart: c0 = {0.5, 1 / vertices, vertices, first}.
    // r1.x = index + c0.x; r1.x = r1.x * c0.y; r2.x = trunc(r1.x) (the instance); r0.w = index + c0.w; r0.z = r0.w - r2.x * c0.z.
    {
        const auto temp = [](u32 index, u8 component, bool negate = false) {
            U::alu::source r;
            r.temporary = true, r.index = index, r.component = component, r.swizzle = {component, component, component, component}, r.negate = negate;
            return r;
        };
        const auto held = [](u8 component, u32 index = 0) {
            U::alu::source r;
            r.index = index, r.component = component, r.swizzle = {component, component, component, component};
            return r;
        };
        const auto scalar_of = [&](u32 op, u32 to_reg, u32 mask, U::alu::source a, U::alu::source b) {
            U::step s = scalar(op, to_reg, mask);
            s.op.scalar_a = a, s.op.scalar_b = b, s.op.scalar_operands = 2;
            return s;
        };
        const auto vector_of = [&](u32 op, u32 to_reg, u32 mask, U::alu::source a, U::alu::source b, U::alu::source c) {
            U::step s = vector(op, to_reg, mask);
            s.op.src = {a, b, c};
            return s;
        };
        const auto traced = [](std::vector<U::step> steps, std::vector<index_term> &terms) {
            U::program p;
            p.steps = std::move(steps);
            std::vector<fetch_index> k;
            fetch_indices(p, 0, k, &terms);
            return k;
        };
        const std::vector<U::step> program{scalar_of(44, 1, 1, held(0), temp(0, 0)), scalar_of(42, 1, 1, held(1), temp(1, 0)), vector_of(U::V_TRUNC, 2, 1, temp(1, 0), {}, {}),
                                           vector_of(U::V_ADD, 0, 8, temp(0, 0), held(3), {}), vector_of(U::V_MAD, 0, 4, temp(2, 0, true), held(2), temp(0, 3)),
                                           fetch(0, 2, 5), fetch(2, 0, 6), fetch(0, 0, 7), fetch(5, 0, 7)};
        std::vector<index_term> terms;
        const auto k = traced(program, terms);
        check(k.size() == 4 && k[0].kind == FETCH_BY_TERM && k[1].kind == FETCH_BY_TERM && k[2].kind == V && k[3].kind == O, "an instance and its vertex from the index");
        check(kinds(program) == K{O, O, V, O}, "no terms asked for: not known");
        const auto spans = [](const std::vector<index_term> &of, const std::array<float, 4> &c, u32 from, u32 to) {
            std::vector<float> values(of.size());
            for (size_t i = 0; i < of.size(); ++i)
                if (of[i].what == index_term::op::CONSTANT) values[i] = c[of[i].component];
            std::vector<index_span> spans(of.size());
            index_ranges(of, values, from, to, spans);
            return spans;
        };
        // Every index's own instance and vertex, as floats, lie within the bounds; and the bounds are not much wider.
        bool within = true, narrow = true;
        for (const u32 vertices : {3u, 4u, 18u, 69u, 449u, 1000u, 4096u})
            for (const u32 from : {0u, 2002u, 90000u})
                for (const u32 count : {1u, 7u, 449u, 5000u}) {
                    const std::array<float, 4> c{0.5f, 1.0f / static_cast<float>(vertices), static_cast<float>(vertices), 0.0f};
                    const auto s = spans(terms, c, from, from + count - 1);
                    if (k[0].from >= s.size() || k[1].from >= s.size() || !s[k[0].from].known || !s[k[1].from].known) {
                        within = false;
                        continue;
                    }
                    const index_span &vertex = s[k[0].from], &instance = s[k[1].from];
                    for (u32 i = from; i < from + count; ++i) {
                        const float at = static_cast<float>(i), n = std::trunc((at + c[0]) * c[1]), v = at - n * c[2];
                        within &= n >= instance.least && n <= instance.most && v >= vertex.least && v <= vertex.most;
                    }
                    narrow &= vertex.least > -1.0 && vertex.most < vertices + 1.0 && instance.most - instance.least <= std::trunc(count / vertices) + 1.0;
                }
        check(within, "the bounds hold every index's instance and vertex");
        check(narrow, "a mesh drawn many times keeps to its own vertices");
        check(!spans(terms, {0.5f, std::numeric_limits<float>::infinity(), 4.0f, 0.0f}, 0, 9)[k[0].from].known, "a constant that is no number: not known");
        // A constant by a0 is not known; a subtraction, a clamp, a choice and an absolute value are.
        U::step relative = vector_of(U::V_ADD, 0, 1, temp(0, 0), held(0), {});
        relative.op.src[1].relative = true;
        check(traced({relative, fetch(0, 0, 1)}, terms)[0].kind == O, "a constant by the address register");
        U::step clamped = vector_of(U::V_ADD, 3, 1, temp(0, 0), held(0), {});
        clamped.op.vector_clamp = true;
        U::alu::source size = temp(1, 0);
        size.absolute = true;
        const auto m = traced({scalar_of(46, 1, 1, held(0), temp(0, 0)), clamped, vector_of(U::V_CND_GT, 2, 1, temp(3, 0), temp(1, 0), held(1)), vector_of(U::V_MAX, 4, 1, size, held(1), {}),
                               fetch(1, 0, 5), fetch(3, 0, 5), fetch(2, 0, 5), fetch(4, 0, 5)}, terms);
        const auto r = spans(terms, {10.0f, 30.0f, 0.0f, 0.0f}, 2, 25);
        const auto near = [&](size_t n, double least, double most) {
            if (n >= m.size() || m[n].kind != FETCH_BY_TERM || !r[m[n].from].known) return false;
            return std::fabs(r[m[n].from].least - least) < 0.01 && std::fabs(r[m[n].from].most - most) < 0.01;
        };
        check(near(0, -15, 8) && near(1, 1, 1) && near(2, -15, 30) && near(3, 30, 30), "a subtraction, a clamp, a choice and an absolute value");
    }
    // The least and greatest of a stream's component (fetched_extent), as the shader's fetch decodes it.
    {
        // Three elements of 2 words, big-endian in memory (endian mode 2): 16:16:16:16 at word 0.
        const auto be = [](std::vector<u32> words) {
            std::vector<u8> b;
            for (u32 w : words)
                for (int i = 3; i >= 0; --i) b.push_back(static_cast<u8>(w >> (8 * i)));
            return b;
        };
        // (x low half of the first word, y its high half, z and w the second word's.)
        const std::vector<u8> m = be({0x00050001, 0x00070003, 0x00060002, 0xfffe0009, 0x00040008, 0x00010000});
        i64 lo = 0, hi = 0;
        check(fetched_extent(m.data(), m.size(), 6, 2, 2, 0, 26, false, 0, 0, 2, lo, hi) && lo == 1 && hi == 8, "x of three 16:16:16:16 elements");
        check(fetched_extent(m.data(), m.size(), 6, 2, 2, 0, 26, false, 1, 0, 2, lo, hi) && lo == 4 && hi == 6, "y");
        check(fetched_extent(m.data(), m.size(), 6, 2, 2, 0, 26, false, 2, 0, 2, lo, hi) && lo == 0 && hi == 9, "z");
        check(fetched_extent(m.data(), m.size(), 6, 2, 2, 0, 26, true, 3, 0, 2, lo, hi) && lo == -2 && hi == 7, "w, signed");
        check(fetched_extent(m.data(), m.size(), 6, 2, 2, 0, 26, false, 3, 0, 2, lo, hi) && lo == 1 && hi == 0xfffe, "w, unsigned");
        check(fetched_extent(m.data(), m.size(), 6, 2, 2, 0, 26, false, 2, 1, 1, lo, hi) && lo == 9 && hi == 9, "the middle element alone");
        // Past the stream's size the fetch reads 0: counted in.
        check(fetched_extent(m.data(), m.size(), 6, 2, 2, 0, 26, false, 0, 1, 4, lo, hi) && lo == 0 && hi == 8, "elements past the stream's end read 0");
        // 8:8:8:8 (x the low byte), 16:16 at an offset, and 32-bit words.
        check(fetched_extent(m.data(), m.size(), 6, 2, 2, 1, 6, false, 0, 0, 2, lo, hi) && lo == 0 && hi == 9, "8:8:8:8 x at word 1");
        check(fetched_extent(m.data(), m.size(), 6, 2, 2, 1, 6, false, 2, 0, 2, lo, hi) && lo == 1 && hi == 0xfe, "8:8:8:8 z");
        check(fetched_extent(m.data(), m.size(), 6, 2, 2, 1, 25, true, 1, 0, 2, lo, hi) && lo == -2 && hi == 7, "16:16 y at word 1, signed");
        check(fetched_extent(m.data(), m.size(), 6, 2, 2, 0, 34, false, 1, 0, 0, lo, hi) && lo == 0x00070003 && hi == 0x00070003, "32:32 y");
        // Not a format it reads, a component it lacks, too many elements.
        check(!fetched_extent(m.data(), m.size(), 6, 2, 2, 0, 38, false, 0, 0, 2, lo, hi), "floats refused");
        check(!fetched_extent(m.data(), m.size(), 6, 2, 2, 0, 25, false, 2, 0, 2, lo, hi), "16:16's z refused");
        check(!fetched_extent(m.data(), m.size(), 6, 2, 2, 0, 26, false, 0, 0, 70000, lo, hi), "70,000 elements refused");
        // No swap (mode 0): the words as the host reads them.
        const std::vector<u8> le = {0x01, 0x00, 0x05, 0x00, 0x03, 0x00, 0x07, 0x00};
        check(fetched_extent(le.data(), le.size(), 2, 0, 2, 0, 26, false, 3, 0, 0, lo, hi) && lo == 7, "no swap");
    }
    // An export's write is to no temporary.
    {
        U::step e = vector(U::V_MUL, 0, 0xf);
        e.op.exporting = true;
        check(kinds({e, fetch(0, 0, 1)}) == K{V}, "a write to export register 0");
    }
}

int main() {
    fetch_index_kinds();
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

    {
        // getWeights asking for linear beside a fetch of the same slot that leaves its filters to the constant (Far Cry 3's
        // shadow filter): the slot's stay the constant's. A fetch's own filters are the slot's, a query's beside it or not.
        const std::vector<u32> weights = {0x00052002, 0x00001200, 0xc4000000, 0x00001004, 0x00002200, 0x00000000,
                                          0x50080013, 0x1f1f5688, 0x00004000, 0x50080001, 0x1f1ff688, 0x00004000,
                                          0xc80f8000, 0x00000000, 0xc2000000};
        check(U::parse(weights, true, p, why, sizeof why), "getWeights and a fetch of one slot parse");
        check(p.steps.size() == 3 && p.steps[0].tfetch.query == 2 && p.steps[1].tfetch.query == 0, "a query, then a fetch");
        check(p.slot_filters[0] == 0, "getWeights' own filter is not the slot's");
        std::vector<u32> own = weights;
        own[10] = 0x1f1f5688;
        check(U::parse(own, true, p, why, sizeof why) && (p.slot_filters[0] & 0x800f) == 0x8005, "a fetch's own linear filter is");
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
    // A kill (kills_eq) parses in a pixel shader, and is refused in a vertex shader.
    scalar[9] = (35u << 26) | (0x0f << 16);
    check(U::parse(scalar, true, p, why, sizeof why), "a pixel shader's kill parses");
    check(!U::parse(scalar, false, p, why, sizeof why), "a vertex shader's kill refused");
    // A depth export (BioShock Infinite's): MAXs into export 61's x.
    check(U::parse(PS, true, p, why, sizeof why) && !p.exports_depth, "colour 0 alone exports no depth");
    scalar[9] = 0x1610803du;
    check(U::parse(scalar, true, p, why, sizeof why) && p.exports_depth && p.steps[1].op.vector_dest == 61 &&
              p.steps[1].op.scalar_mask == 1 && p.steps[1].op.vector_mask == 0,
          "a pixel shader's depth export parses");
    check(!U::parse(scalar, false, p, why, sizeof why), "a vertex shader's export 61 refused");
    check(U::scalar_operands(0) == 2 && U::scalar_operands(1) == 1 && U::scalar_operands(19) == 1 && U::scalar_operands(23) == 2 &&
              U::scalar_operands(25) == 2 && U::scalar_operands(26) == 1 && U::scalar_operands(27) == 1 && U::scalar_operands(33) == 0 &&
              U::scalar_operands(39) == 1 &&
              U::scalar_operands(40) == 1 && U::scalar_operands(41) == -1 && U::scalar_operands(42) == 3 && U::scalar_operands(47) == 3 &&
              U::scalar_operands(49) == 1 && U::scalar_operands(50) == 0,
          "the scalar operations' operands, as Xenia's table");
    // A jump past the shader's end is refused: the second exec made a cond_jmp (its address, 0x1003).
    std::vector<u32> jump = PS;
    jump[4] = (jump[4] & 0xffff0fffu) | (0xbu << 12);
    check(!U::parse(jump, true, p, why, sizeof why), "a jump past the end refused");

    // Jumps on a boolean constant: the steps they skip guarded. Colour 0 = r0 (as PS's ALU).
    const u32 A0 = 0xc80f8000, A1 = 0, A2 = 0xc2000000;
    // cond_jmp to 2 where b5 is 1; exec slot 2; exec_end slot 3; nop.
    const std::vector<u32> skip = {0x00000002, 0x1002b414, 0x10000000, 0x00001003, 0x00002000, 0, A0, A1, A2, A0, A1, A2};
    check(U::parse(skip, true, p, why, sizeof why), "a jump over an exec parses");
    check(p.steps.size() == 2 && p.guards.size() == 1 && p.steps[0].guard == 0 && p.steps[1].guard == -1 &&
              p.guards[0].terms == std::vector<std::vector<u16>>{{5u << 1}},
          "the skipped exec runs where b5 is 0; the exec_end always");
    std::array<u32, U::BOOL_COUNT> bools{};
    check(U::guards_met(p, bools) == 1, "b5 clear: the guard met");
    bools[0] = 1u << 5;
    check(U::guards_met(p, bools) == 0 && !U::runs(p.steps[0], 0) && U::runs(p.steps[1], 0), "b5 set: the skipped exec does not run");
    // If and else: cond_jmp to 3 where b5 is 1; exec slot 3; jmp to 4; exec slot 4; exec_end slot 5.
    const std::vector<u32> branches = {0x00000003, 0x1003b414, 0x10000000, 0x00002004, 0x1004b000, 0x10000000, 0x00001005,
                                       0x00002000, 0, A0, A1, A2, A0, A1, A2, A0, A1, A2};
    check(U::parse(branches, true, p, why, sizeof why), "an if and else parse");
    check(p.steps.size() == 3 && p.guards.size() == 2 && p.steps[0].guard == 0 && p.steps[1].guard == 1 && p.steps[2].guard == -1 &&
              p.guards[0].terms == std::vector<std::vector<u16>>{{5u << 1}} &&
              p.guards[1].terms == std::vector<std::vector<u16>>{{(5u << 1) | 1}},
          "the then where b5 is 0, the else where it is 1, the rest always");
    check(U::guards_met(p, bools) == 2, "b5 set: the else's guard met");
    // A jump on p0 (bit 14) where it is 1: the exec it jumps over runs where p0 is 0, nothing guarded.
    std::vector<u32> on_p0 = skip;
    on_p0[0] = 0x00004002;
    check(U::parse(on_p0, true, p, why, sizeof why) && p.steps.size() == 3 && p.guards.empty() &&
              p.steps[0].what == U::step::kind::save_predicate && p.steps[0].save == 0 && p.steps[1].saved == 1 &&
              p.steps[1].saved_want == 0 && !p.steps[1].predicated && p.steps[1].guard == -1 && p.steps[2].saved == 0,
          "a jump on p0 over an exec: p0 saved, its steps run where the saved p0 is 0");
    std::vector<u32> over_end = on_p0;
    over_end[0] = 0x00004003;
    check(!U::parse(over_end, true, p, why, sizeof why), "a jump on p0 over the program's end refused");
    std::vector<u32> over_setp = on_p0;
    over_setp[6] = (U::S_SETP_EQ << 26) | (A0 & 0x03ffffffu);
    check(U::parse(over_setp, true, p, why, sizeof why) && p.steps.size() == 3 && p.steps[1].saved == 1 && p.steps[1].saved_want == 0,
          "a jump on p0 over an instruction setting p0: it runs where the saved p0 is 0");
    // If and else on p0: cond_jmp to 3 where p0 is 1; exec slot 3; jmp to 4; exec slot 4; exec_end.
    std::vector<u32> p0_branches = branches;
    p0_branches[0] = 0x00004003;
    check(U::parse(p0_branches, true, p, why, sizeof why) && p.steps.size() == 4 && p.guards.empty() &&
              p.steps[0].what == U::step::kind::save_predicate && p.steps[1].saved == 1 && p.steps[1].saved_want == 0 &&
              p.steps[2].saved == 1 && p.steps[2].saved_want == 1 && p.steps[3].saved == 0,
          "an if and else on p0: the then where the saved p0 is 0, the else where it is 1, the rest always");
    // A jump out of a p0 jump's range on a boolean is refused (the else would need p0 or the boolean).
    std::vector<u32> p0_bool_out = p0_branches;
    p0_bool_out[3] = 0x00000004;
    p0_bool_out[4] = (p0_bool_out[4] & 0xffff0000u) | 0xb414u;
    check(!U::parse(p0_bool_out, true, p, why, sizeof why), "a boolean jump out of a p0 jump's range refused");
    // A jump backwards (a loop) is refused.
    std::vector<u32> back = skip;
    back[3] = 0x00002000; // the third instruction a jmp to 0
    back[4] = (back[4] & 0xffff0000u) | 0xb000u;
    check(!U::parse(back, true, p, why, sizeof why), "a jump backwards refused");

    // Loops: a loop_start and a loop_end step round their body's steps.
    check(U::parse(LOOP_PS, true, p, why, sizeof why), "BioShock Infinite's loop parses");
    {
        u32 fetches = 0;
        for (size_t n = 15; n < p.steps.size() && n < 24; ++n) fetches += p.steps[n].what == U::step::kind::texture_fetch;
        check(p.steps.size() == 27 && p.guards.empty() && p.steps[14].what == U::step::kind::loop_start && p.steps[14].loop == 31 &&
                  !p.steps[14].repeat && p.steps[24].what == U::step::kind::loop_end && p.steps[24].loop == 31 &&
                  !p.steps[24].loop_break && fetches == 2,
              "its 14 steps, loop 31 round 9 (two texture fetches), its last 2");
    }
    check(U::parse(NESTED_PS, true, p, why, sizeof why), "two loops, one in the other, parse");
    check(p.steps.size() == 7 && p.steps[0].what == U::step::kind::loop_start && p.steps[0].loop == 0 && !p.steps[0].repeat &&
              p.steps[1].what == U::step::kind::loop_start && p.steps[1].loop == 1 && p.steps[1].repeat &&
              p.steps[2].op.src[0].relative && p.steps[2].op.src[0].loop_relative && p.steps[2].op.src[0].index == 5 &&
              p.steps[4].what == U::step::kind::loop_end && p.steps[4].loop == 1 && p.steps[4].loop_break && p.steps[4].condition &&
              p.steps[5].what == U::step::kind::loop_end && p.steps[5].loop == 0 && !p.steps[5].loop_break,
          "the inner loop repeats aL and breaks where p0 is 1; c5 addressed by aL");
    // The inner loop's second exec made a jump past both loop_ends (to the exec_end): refused.
    std::vector<u32> out_of_loop = NESTED_PS;
    out_of_loop[4] = (out_of_loop[4] & 0xffffu) | (0x2006u << 16);
    out_of_loop[5] = 0xb000u << 16;
    check(!U::parse(out_of_loop, true, p, why, sizeof why), "a jump out of a loop refused");
    // The outer loop_start made a nop: its loop_end has no loop.
    std::vector<u32> no_start = NESTED_PS;
    no_start[0] = 0;
    no_start[1] &= 0xffff0000u;
    check(!U::parse(no_start, true, p, why, sizeof why), "a loop_end outside a loop refused");

    // A memory export: the copy shader run on the CPU copies 64 bytes a vertex, byte for byte (its
    // fetches 8 in 32, its stream 8 in 16, the fetches' swizzle swapping halves between them).
    {
        check(U::parse(COPY_VS, false, p, why, sizeof why) && p.memory_export, "the copy shader parses, exporting to memory");
        std::vector<u8> ram(0x10000);
        constexpr u32 SRC = 0x1000, DST = 0x8000, VERTICES = 5;
        for (u32 i = 0; i < 64 * VERTICES; ++i) ram[SRC + i] = static_cast<u8>(i * 7 + 3);
        std::vector<u32> file(0x5000);
        const auto set = [&](u32 c, float x, float y, float z, float w) {
            for (u32 k = 0; k < 4; ++k) file[0x4000 + 4 * c + k] = std::bit_cast<u32>(k == 0 ? x : k == 1 ? y : k == 2 ? z : w);
        };
        set(255, 0.0f, 1.0f, 4.0f, 8.0f);
        set(6, 0.0f, 0.0f, 0.0f, 0.0f);
        // The stream: DST in dwords, 2^23, 8 in 16 / 16:16:16:16 / unsigned integer, 2^23 + the count.
        file[0x4000 + 4 * 5 + 0] = 0x40000000u | (DST / 4);
        file[0x4000 + 4 * 5 + 1] = 0x4b000000u;
        file[0x4000 + 4 * 5 + 2] = 0x4b000000u | (2u << 16) | (26u << 8) | 1u;
        file[0x4000 + 4 * 5 + 3] = 0x4b000000u | (8 * VERTICES);
        // Vertex fetch slot 95: SRC, 16 words a vertex, 8 in 32.
        file[0x4800 + 190] = SRC | 3u;
        file[0x4800 + 191] = ((16 * VERTICES) << 2) | 2u;
        XBOX360::XENOS::export_run r;
        r.vs = &p;
        r.file = file.data();
        r.ram = ram.data();
        r.ram_size = ram.size();
        r.initiator = (VERTICES << 16) | (2u << 6) | 1u; // auto-indexed points
        std::vector<std::pair<u32, u32>> written;
        u64 vertices = 0;
        const bool ran = XBOX360::XENOS::run_memory_exports(r, written, vertices, why, sizeof why);
        if (!ran) std::printf("  (%s)\n", why);
        check(ran && vertices == VERTICES, "the copy shader runs for each vertex");
        check(written.size() == 1 && written[0].first == DST && written[0].second == 64 * VERTICES, "it writes one range, 64 bytes a vertex");
        check(std::memcmp(ram.data() + SRC, ram.data() + DST, 64 * VERTICES) == 0, "the copy is byte for byte");
    }

    // A memory export's loops (Rise of the Tomb Raider's ambient light, on 17559: a compute pass that blends
    // its lights' harmonics in a loop): the nested loops above, then r2 exported at the vertex's index. Each
    // vertex gets index * max(c[5 + aL].x), aL from loop 0's start by its step, loop 1 counting on from it.
    {
        U::program copy, nest;
        check(U::parse(COPY_VS, false, copy, why, sizeof why) && U::parse(NESTED_PS, true, nest, why, sizeof why), "the loop test's two shaders parse");
        U::program e;
        e.memory_export = true;
        e.steps.assign(nest.steps.begin(), nest.steps.begin() + 6);
        for (const auto &st : copy.steps)
            if (st.what == U::step::kind::alu && st.op.exporting && st.op.vector_dest == 32) {
                e.steps.push_back(st); // eA = c5 + (0, r0.x, 0, 0)
                break;
            }
        e.steps.push_back(nest.steps[6]);
        e.steps.back().op.vector_dest = 33; // eM0 = r2
        U::step end;
        end.what = U::step::kind::export_end;
        e.steps.push_back(end);
        constexpr u32 DST = 0x8000, VERTICES = 3;
        const auto run = [&](u32 loop0, u32 loop1, bool break_at_once, std::array<float, VERTICES> &got) {
            e.steps[4].condition = !break_at_once; // p0 stays 0: a break where it is 0 ends loop 1 after its first
            std::vector<u8> ram(0x10000);
            std::vector<u32> file(0x5000);
            for (u32 k = 15; k < 60; ++k) file[0x4000 + 4 * k] = std::bit_cast<u32>(static_cast<float>((k * 37) % 29 + 1));
            file[0x4000 + 4 * 255 + 1] = std::bit_cast<u32>(1.0f);
            file[0x4000 + 4 * 5 + 0] = 0x40000000u | (DST / 4);
            file[0x4000 + 4 * 5 + 1] = 0x4b000000u;
            file[0x4000 + 4 * 5 + 2] = 0x4b072602u; // 32:32:32:32 float, 8 in 32
            file[0x4000 + 4 * 5 + 3] = 0x4b000000u | VERTICES;
            file[U::LOOP_BASE + 0] = loop0;
            file[U::LOOP_BASE + 1] = loop1;
            XBOX360::XENOS::export_run r;
            r.vs = &e;
            r.file = file.data();
            r.ram = ram.data();
            r.ram_size = ram.size();
            r.initiator = (VERTICES << 16) | (2u << 6) | 1u;
            std::vector<std::pair<u32, u32>> written;
            u64 vertices = 0;
            if (!XBOX360::XENOS::run_memory_exports(r, written, vertices, why, sizeof why) || vertices != VERTICES) {
                std::printf("  (%s)\n", why);
                return false;
            }
            for (u32 v = 0; v < VERTICES; ++v) {
                u32 w;
                std::memcpy(&w, ram.data() + DST + 16 * v, 4);
                got[v] = std::bit_cast<float>(std::byteswap(w));
            }
            return true;
        };
        const auto expected = [](u32 n0, u32 start, i32 step0, u32 n1, i32 step1, u32 v) {
            float m = 0;
            for (u32 i = 0; i < n0; ++i)
                for (u32 j = 0; j < n1; ++j) {
                    const u32 k = 5 + start + static_cast<u32>(static_cast<i32>(i) * step0 + static_cast<i32>(j) * step1);
                    m = std::max(m, static_cast<float>((k * 37) % 29 + 1) * static_cast<float>(v));
                }
            return m;
        };
        const auto constant = [](u32 count, u32 start, i32 step) { return count | start << 8 | (static_cast<u32>(step) & 255u) << 16; };
        const auto same = [&](const std::array<float, VERTICES> &got, u32 n0, u32 start, i32 step0, u32 n1, i32 step1) {
            bool ok = true;
            for (u32 v = 0; v < VERTICES; ++v) ok &= got[v] == expected(n0, start, step0, n1, step1, v);
            return ok;
        };
        std::array<float, VERTICES> got{};
        check(run(constant(3, 10, 4), constant(3, 99, 1), false, got) && same(got, 3, 10, 4, 3, 1), "a memory export's nested loops: 3 by 3, the inner repeating aL");
        check(run(constant(4, 40, -5), constant(2, 0, 2), false, got) && same(got, 4, 40, -5, 2, 2), "a loop stepping down");
        check(run(constant(3, 10, 4), constant(3, 0, 1), true, got) && same(got, 3, 10, 4, 1, 1), "the inner loop's predicated break: one iteration each");
        check(run(constant(3, 10, 4), constant(0, 0, 1), false, got) && got == std::array<float, VERTICES>{}, "an inner loop of no iterations");
        check(run(constant(0, 10, 4), constant(3, 0, 1), false, got) && got == std::array<float, VERTICES>{}, "an outer loop of no iterations, its inner loop passed over");
    }

    // A draw's vertices together (xenos_export.cpp's lanes) export what they do one at a time: 2,000 random programs of
    // vector and scalar operations, predicates, saved predicates, constants addressed by a0 and aL, loops with
    // predicated breaks one in the other, over 37 vertices (two whole groups and a part of one).
    {
        U::program copy;
        check(U::parse(COPY_VS, false, copy, why, sizeof why), "the copy shader parses");
        U::step address;
        for (const auto &st : copy.steps)
            if (st.what == U::step::kind::alu && st.op.exporting && st.op.vector_dest == 32) {
                address = st;
                break;
            }
        u64 state = 0x9e3779b97f4a7c15ull;
        const auto random = [&](u32 below) {
            state ^= state << 13, state ^= state >> 7, state ^= state << 17;
            return static_cast<u32>((state >> 20) % below);
        };
        constexpr u32 DST = 0x8000, VERTICES = 37;
        std::vector<u32> file(0x5000);
        u32 differ = 0, refused = 0, distinct = 0;
        for (u32 round = 0; round < 2000; ++round) {
            for (u32 c = 6; c < 256; ++c)
                for (u32 k = 0; k < 4; ++k) {
                    static constexpr float SOME[8] = {0.0f, 1.0f, -1.0f, 0.5f, 3.0f, -2.25f, 1e-3f, 100.0f};
                    file[0x4000 + 4 * c + k] = std::bit_cast<u32>(SOME[random(8)]);
                }
            file[0x4000 + 4 * 255 + 0] = 0, file[0x4000 + 4 * 255 + 1] = std::bit_cast<u32>(1.0f);
            file[0x4000 + 4 * 5 + 0] = 0x40000000u | (DST / 4);
            file[0x4000 + 4 * 5 + 1] = 0x4b000000u;
            file[0x4000 + 4 * 5 + 2] = 0x4b072602u; // 32:32:32:32 float, 8 in 32
            file[0x4000 + 4 * 5 + 3] = 0x4b000000u | VERTICES;
            for (u32 k = 0; k < 2; ++k) file[U::LOOP_BASE + k] = random(5) | (6 + random(60)) << 8 | (random(7) - 3 & 255u) << 16;
            U::program e;
            e.memory_export = true;
            u16 saved = 0, want = 0;
            u32 open = 0;
            std::array<std::pair<u16, u16>, 2> under{};
            const auto source = [&] {
                U::alu::source s;
                s.temporary = random(3) != 0;
                s.index = s.temporary ? random(8) : 6 + random(60);
                s.relative = !s.temporary && random(2);
                s.loop_relative = s.relative && random(2);
                s.negate = random(4) == 0, s.absolute = random(6) == 0;
                for (auto &k : s.swizzle) k = static_cast<u8>(random(4));
                s.component = static_cast<u8>(random(4));
                return s;
            };
            const auto alu = [&](bool exporting) {
                U::step st;
                st.what = U::step::kind::alu;
                st.predicated = !exporting && random(4) == 0, st.condition = random(2);
                st.saved = exporting ? 0 : saved, st.saved_want = exporting ? 0 : want;
                do st.op.vector_op = random(24); while (!U::vector_sources(st.op.vector_op));
                if (random(12) == 0) st.op.vector_op = U::V_MAXA;
                st.op.scalar_op = random(3) ? U::S_RETAIN_PREV : random(35);
                st.op.scalar_operands = st.op.scalar_op == U::S_RETAIN_PREV ? 0 : 2;
                st.op.vector_dest = exporting ? 33 : 1 + random(7), st.op.scalar_dest = exporting ? 33 : 1 + random(7);
                st.op.vector_mask = exporting ? 0xf : random(16), st.op.scalar_mask = exporting ? 0 : random(16);
                st.op.exporting = exporting, st.op.vector_clamp = random(8) == 0, st.op.scalar_clamp = random(8) == 0;
                for (auto &s : st.op.src) s = source();
                st.op.scalar_a = source(), st.op.scalar_b = source();
                e.steps.push_back(st);
            };
            // r1-r7 from the vertex's index, each vertex its own values.
            for (u32 k = 1; k < 8; ++k) {
                U::step st;
                st.what = U::step::kind::alu;
                st.op.vector_op = U::V_MAD, st.op.scalar_op = U::S_RETAIN_PREV, st.op.vector_dest = k, st.op.vector_mask = 0xf;
                st.op.src[0].temporary = true; // r0.xxxx
                for (u32 s = 1; s < 3; ++s) st.op.src[s].index = 6 + random(60), st.op.src[s].swizzle = {0, 1, 2, 3};
                e.steps.push_back(st);
            }
            for (u32 n = 0; n < 40; ++n) {
                const u32 pick = random(12);
                if (pick == 0 && open < 2) {
                    U::step st;
                    st.what = U::step::kind::loop_start, st.loop = static_cast<u8>(open), st.repeat = open && random(2);
                    st.saved = saved, st.saved_want = want;
                    under[open++] = {saved, want};
                    e.steps.push_back(st);
                } else if (pick == 1 && open) {
                    U::step st;
                    st.what = U::step::kind::loop_end, st.loop = static_cast<u8>(--open), st.loop_break = random(2), st.condition = random(2);
                    std::tie(saved, want) = under[open];
                    st.saved = saved, st.saved_want = want;
                    e.steps.push_back(st);
                } else if (pick == 2 && n < 16) {
                    // A slot of its own, then the steps after it under it or no longer.
                    U::step st;
                    st.what = U::step::kind::save_predicate, st.save = static_cast<u8>(n), st.saved = saved, st.saved_want = want;
                    st.neutral = static_cast<u8>(random(2));
                    e.steps.push_back(st);
                    saved = static_cast<u16>(saved | 1u << n), want = static_cast<u16>(want | random(2) << n);
                } else if (pick == 3 && !open) {
                    saved = want = 0;
                } else {
                    alu(false);
                }
            }
            while (open) {
                U::step st;
                st.what = U::step::kind::loop_end, st.loop = static_cast<u8>(--open);
                std::tie(st.saved, st.saved_want) = under[open];
                e.steps.push_back(st);
            }
            e.steps.push_back(address);
            alu(true);
            U::step end;
            end.what = U::step::kind::export_end;
            e.steps.push_back(end);
            std::array<std::vector<u8>, 2> ram{std::vector<u8>(0x10000), std::vector<u8>(0x10000)};
            std::array<std::vector<std::pair<u32, u32>>, 2> written;
            bool ran = true;
            for (u32 k = 0; k < 2; ++k) {
                XBOX360::XENOS::export_run r;
                r.vs = &e, r.file = file.data(), r.ram = ram[k].data(), r.ram_size = ram[k].size();
                r.initiator = (VERTICES << 16) | (2u << 6) | 1u;
                r.one_at_a_time = k == 1;
                u64 vertices = 0;
                ran &= XBOX360::XENOS::run_memory_exports(r, written[k], vertices, why, sizeof why) && vertices == VERTICES;
            }
            refused += !ran;
            bool same = written[0] == written[1];
            std::set<u32> values;
            for (u32 at = DST; at < DST + 16 * VERTICES; at += 4) {
                std::array<float, 2> f{};
                for (u32 k = 0; k < 2; ++k) {
                    u32 w;
                    std::memcpy(&w, ram[k].data() + at, 4);
                    f[k] = std::bit_cast<float>(std::byteswap(w));
                }
                values.insert(std::bit_cast<u32>(f[0]));
                same &= std::bit_cast<u32>(f[0]) == std::bit_cast<u32>(f[1]) || (f[0] != f[0] && f[1] != f[1]);
            }
            distinct += values.size() > 4;
            differ += !same;
        }
        if (differ || refused || distinct <= 400) std::printf("  (%u programs differ, %u refused: %s; %u gave their vertices different values)\n", differ, refused, why, distinct);
        check(!differ && !refused && distinct > 400, "2,000 random programs: the same exports together and one at a time");
    }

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
