// The PowerPC core's vector unit (ppc_vmx.cpp), on what Xenia's instruction tests do not reach:
// VSCR[SAT] from the saturating instructions, non-Java mode, mfvscr and mtvscr, Vector Unavailable
// and MSR[VEC] on interrupts, the multiply-add's rounding, VMX128's split register numbers, its
// Direct3D packs and unpacks, the edge cases of lvrx and stvrx, CR6 from the record forms, and the
// conversions' saturation. Each case runs one instruction through the opcode table.
#include <array>
#include <bit>
#include <cstdio>
#include <cstring>

#include "component/cpu/ppc/ppc.h"

using namespace PPC;

namespace {

int failures = 0;

void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

constexpr u32 NJ = 1u << 16, SAT = 1u;

std::array<u8, 0x1000> memory{};
u64 mem_read(void *, u64 ea, u32 size) {
    u64 v = 0;
    for (u32 i = 0; i < size; ++i) v = (v << 8) | memory[(ea + i) & 0xfff];
    return v;
}
void mem_write(void *, u64 ea, u32 size, u64 value) {
    for (u32 i = 0; i < size; ++i) memory[(ea + i) & 0xfff] = static_cast<u8>(value >> (8 * (size - 1 - i)));
}
u32 mem_fetch(void *, u64 ea) { return static_cast<u32>(mem_read(nullptr, ea, 4)); }

void fresh(core &c) {
    c.reset();
    c.regs.msr = MSR_SF | MSR_VEC;
    c.regs.vscr = 0;
    c.mem = {nullptr, mem_read, mem_write, mem_fetch};
    memory.fill(0);
}

void run(core &c, u32 op) {
    const op_entry *e = decode(op);
    if (!e) {
        check(false, "the instruction decodes");
        return;
    }
    c.cia = 0x1000;
    c.regs.pc = 0x1004;
    e->exec(c, op);
}

vr128 V(u32 a, u32 b, u32 c, u32 d) { return {{a, b, c, d}}; }
bool same(const vr128 &x, const vr128 &y) { return !std::memcmp(x.w, y.w, sizeof x.w); }
u32 f(float x) { return std::bit_cast<u32>(x); }

// Book I's forms.
u32 vx(u32 xo, u32 d, u32 a, u32 b) { return (4u << 26) | (d << 21) | (a << 16) | (b << 11) | xo; }
u32 va_form(u32 xo, u32 d, u32 a, u32 b, u32 cc) { return (4u << 26) | (d << 21) | (a << 16) | (b << 11) | (cc << 6) | xo; }
u32 x31(u32 xo, u32 d, u32 a, u32 b) { return (31u << 26) | (d << 21) | (a << 16) | (b << 11) | (xo << 1); }
// VMX128's split register fields.
u32 d128(u32 n) { return ((n & 31) << 21) | ((n >> 5) << 2); }
u32 a128(u32 n) { return ((n & 31) << 16) | (((n >> 5) & 1) << 5) | (((n >> 6) & 1) << 10); }
u32 b128(u32 n) { return ((n & 31) << 11) | (n >> 5); }

constexpr u32 VADDUBS = 0x200, VADDUBM = 0x000, VADDFP = 0x00a, VPKSWSS = 0x1ce, VCTSXS = 0x3ca, VCTUXS = 0x38a,
              MFVSCR = 0x604, MTVSCR = 0x644, VCMPEQUW = 0x086, VMADDFP = 0x2e;
constexpr u32 VADDFP128 = 0x14000010u, VMSUM4FP128 = 0x140001d0u, VPERM128 = 0x14000000u,
              VPKD3D128 = 0x18000610u, VUPKD3D128 = 0x180007f0u, VMADDFP128 = 0x140000d0u;

} // namespace

int main() {
    core c{};

    // Vector Unavailable: MSR[VEC] clear, the instruction not run, 0xF20 taken.
    fresh(c);
    c.regs.msr = MSR_SF;
    c.regs.vr[1] = V(1, 2, 3, 4);
    c.regs.vr[2] = V(1, 1, 1, 1);
    run(c, vx(VADDUBM, 3, 1, 2));
    check(c.regs.pc == 0xf20 && c.regs.srr0 == 0x1000, "Vector Unavailable: vector 0xF20, SRR0 the instruction");
    check(same(c.regs.vr[3], V(0, 0, 0, 0)), "Vector Unavailable: nothing written");
    // Every interrupt clears MSR[VEC] (Book III's MSR settings on an interrupt).
    fresh(c);
    c.interrupt(VEC_PROGRAM, 0x1000, 0);
    check(!(c.regs.msr & MSR_VEC), "an interrupt clears MSR[VEC]");

    // SAT: set by saturation, sticky, read by mfvscr; mtvscr keeps NJ and SAT only.
    fresh(c);
    c.regs.vr[1] = V(0xff010203, 0, 0, 0);
    c.regs.vr[2] = V(0x01010101, 0, 0, 0);
    run(c, vx(VADDUBS, 3, 1, 2));
    check(c.regs.vr[3].w[0] == 0xff020304 && (c.regs.vscr & SAT), "vaddubs: 0xFF + 1 saturates, SAT set");
    c.regs.vr[1] = V(1, 1, 1, 1);
    run(c, vx(VADDUBS, 3, 1, 2));
    check(c.regs.vscr & SAT, "SAT is sticky");
    run(c, vx(MFVSCR, 4, 0, 0));
    check(same(c.regs.vr[4], V(0, 0, 0, SAT)), "mfvscr: the VSCR in word 3, zeros above");
    c.regs.vr[5] = V(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff);
    run(c, vx(MTVSCR, 0, 0, 5));
    check(c.regs.vscr == (NJ | SAT), "mtvscr: word 3's NJ and SAT only");
    fresh(c);
    c.regs.vr[1] = V(0x7fffffff, 0x80000000, 5, 0);
    c.regs.vr[2] = V(0x00010000, 0xffff7fff, 0xfffffffb, 0);
    run(c, vx(VPKSWSS, 3, 1, 2));
    check(same(c.regs.vr[3], V(0x7fff8000, 0x00050000, 0x7fff8000, 0xfffb0000)) && (c.regs.vscr & SAT),
          "vpkswss: clamped to 16 bits, SAT set");

    // Conversions: Book I's saturation; a NaN gives 0 without SAT; (-1, 1) rounds to 0 without it.
    fresh(c);
    c.regs.vr[1] = V(f(3e9f), f(-3e9f), 0x7fc00000u, f(-0.5f));
    run(c, vx(VCTSXS, 2, 0, 1));
    check(same(c.regs.vr[2], V(0x7fffffff, 0x80000000, 0, 0)) && (c.regs.vscr & SAT), "vctsxs: saturated both ways");
    fresh(c);
    c.regs.vr[1] = V(0x7fc00000u, f(-0.2f), f(2.75f), 0);
    run(c, vx(VCTSXS, 2, 2, 1)); // scale 2^2
    check(same(c.regs.vr[2], V(0, 0, 11, 0)) && !(c.regs.vscr & SAT), "vctsxs: NaN 0, -0.2 * 4 0, 2.75 * 4 = 11, no SAT");
    fresh(c);
    c.regs.vr[1] = V(f(-2.0f), f(-0.5f), f(5e9f), f(7.9f));
    run(c, vx(VCTUXS, 2, 0, 1));
    check(same(c.regs.vr[2], V(0, 0, 0xffffffff, 7)) && (c.regs.vscr & SAT), "vctuxs: negative 0 (SAT), large all ones");

    // Non-Java mode: denormal operands and results become zeros of their sign.
    fresh(c);
    c.regs.vr[1] = V(0x00000001u, 0x80400000u, f(2e-38f), f(1.0f));
    c.regs.vr[2] = V(0, 0x80000000u, f(-1.5e-38f), f(1.0f));
    run(c, vx(VADDFP, 3, 1, 2));
    check(c.regs.vr[3].w[0] == 1 && c.regs.vr[3].w[1] == 0x80400000u, "Java mode: denormals kept");
    c.regs.vscr = NJ;
    run(c, vx(VADDFP, 3, 1, 2));
    check(c.regs.vr[3].w[0] == 0 && c.regs.vr[3].w[1] == 0x80000000u, "non-Java mode: a denormal operand is a signed zero");
    check(c.regs.vr[3].w[2] == 0 && c.regs.vr[3].w[3] == f(2.0f), "non-Java mode: a denormal result (from normal operands) is zero");

    // The multiply-add rounds its product (1.1 * 1.1 + 1.1).
    fresh(c);
    c.regs.vr[4] = V(0x3f8ccccdu, 0x3f8ccccdu, 0x3f8ccccdu, 0x3f8ccccdu);
    run(c, va_form(VMADDFP, 3, 4, 4, 4));
    check(c.regs.vr[3].w[0] == 0x4013d70au, "vmaddfp: the product rounded before the add");
    // vmaddfp128: vD = vA * vB + vD, through 128-register numbers.
    c.regs.vr[100] = V(f(1.0f), f(2.0f), f(3.0f), f(4.0f));
    c.regs.vr[65] = V(f(2.0f), f(2.0f), f(2.0f), f(2.0f));
    c.regs.vr[127] = V(f(10.0f), f(10.0f), f(10.0f), f(10.0f));
    run(c, VMADDFP128 | d128(100) | a128(65) | b128(127));
    check(same(c.regs.vr[100], V(f(21.0f), f(22.0f), f(23.0f), f(24.0f))), "vmaddfp128 v100,v65,v127: v65 * v127 + v100");
    run(c, VADDFP128 | d128(126) | a128(65) | b128(127));
    check(same(c.regs.vr[126], V(f(12.0f), f(12.0f), f(12.0f), f(12.0f))), "vaddfp128 v126,v65,v127");

    // The dot products splat their sum.
    fresh(c);
    c.regs.vr[1] = V(f(1.0f), f(2.0f), f(3.0f), f(4.0f));
    c.regs.vr[2] = V(f(5.0f), f(6.0f), f(7.0f), f(8.0f));
    run(c, VMSUM4FP128 | d128(3) | a128(1) | b128(2));
    check(same(c.regs.vr[3], V(f(70.0f), f(70.0f), f(70.0f), f(70.0f))), "vmsum4fp128: 70 in every word");

    // vperm128's vC is three bits: v0-v7.
    fresh(c);
    c.regs.vr[7] = V(0x1f1e1d1c, 0x03020100, 0x10111213, 0x0c0d0e0f);
    c.regs.vr[1] = V(0x00010203, 0x04050607, 0x08090a0b, 0x0c0d0e0f);
    c.regs.vr[2] = V(0x10111213, 0x14151617, 0x18191a1b, 0x1c1d1e1f);
    run(c, VPERM128 | d128(3) | a128(1) | b128(2) | (7u << 6));
    check(same(c.regs.vr[3], V(0x1f1e1d1c, 0x03020100, 0x10111213, 0x0c0d0e0f)), "vperm128 with v7 as control");

    // The Direct3D packs: D3DCOLOR (type 0) packs biased bytes as ARGB into word 3 (pack 1, shift 0),
    // and the unpack gives 1.0 | each byte.
    fresh(c);
    c.regs.vr[1] = V(0x40400022u, 0x40400033u, 0x40400044u, 0x40400011u);
    c.regs.vr[2] = V(0xaaaaaaaa, 0xbbbbbbbb, 0xcccccccc, 0xdddddddd);
    run(c, VPKD3D128 | d128(2) | b128(1) | (((0u << 2) | 1u) << 16));
    check(same(c.regs.vr[2], V(0xaaaaaaaa, 0xbbbbbbbb, 0xcccccccc, 0x11223344)), "vpkd3d128 D3DCOLOR into word 3");
    run(c, VPKD3D128 | d128(2) | b128(1) | (((0u << 2) | 1u) << 16) | (3u << 6));
    check(c.regs.vr[2].w[0] == 0x11223344u, "vpkd3d128 D3DCOLOR, shift 3: into word 0");
    c.regs.vr[1] = V(0x7fc00000u, 0x40500000u, 0x40400000u, 0x40400080u);
    run(c, VPKD3D128 | d128(2) | b128(1) | (((0u << 2) | 1u) << 16));
    check(c.regs.vr[2].w[3] == 0x8000ff00u, "vpkd3d128 D3DCOLOR: a NaN packs as 0, too big as 0xFF");
    c.regs.vr[3] = V(0, 0, 0, 0x11223344);
    run(c, VUPKD3D128 | d128(4) | b128(3) | ((0u << 2) << 16));
    check(same(c.regs.vr[4], V(0x3f800022u, 0x3f800033u, 0x3f800044u, 0x3f800011u)), "vupkd3d128 D3DCOLOR");
    // FLOAT16_4 (type 5) into words 2-3 (pack 2, shift 0) and back.
    c.regs.vr[1] = V(f(1.0f), f(-2.0f), f(0.5f), f(65504.0f));
    c.regs.vr[2] = V(0, 0, 0, 0);
    run(c, VPKD3D128 | d128(2) | b128(1) | (((5u << 2) | 2u) << 16));
    check(same(c.regs.vr[2], V(0, 0, 0x3c00c000u, 0x38007bffu)), "vpkd3d128 FLOAT16_4 into words 2-3");
    run(c, VUPKD3D128 | d128(5) | b128(2) | ((5u << 2) << 16));
    check(same(c.regs.vr[5], c.regs.vr[1]), "vupkd3d128 FLOAT16_4 gives the floats back");
    // NORMSHORT2 (type 1): -32768 unpacks as a quiet NaN.
    c.regs.vr[3] = V(0, 0, 0, 0x80000001u);
    run(c, VUPKD3D128 | d128(4) | b128(3) | ((1u << 2) << 16));
    check(same(c.regs.vr[4], V(0x7fc00000u, 0x40400001u, 0, 0x3f800000u)), "vupkd3d128 NORMSHORT2");

    // lvrx and stvrx at an aligned address: nothing loaded (zeros), nothing stored.
    fresh(c);
    for (int i = 0; i < 32; ++i) memory[0x100 + i] = static_cast<u8>(0x40 + i);
    c.regs.gpr[4] = 0x100;
    c.regs.vr[3] = V(1, 2, 3, 4);
    run(c, x31(0x227, 3, 4, 0)); // lvrx v3,r4,r0
    check(same(c.regs.vr[3], V(0, 0, 0, 0)), "lvrx at an aligned address: zeros");
    c.regs.vr[3] = V(0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff);
    run(c, x31(0x2a7, 3, 4, 0)); // stvrx v3,r4,r0
    check(memory[0x100] == 0x40 && memory[0x10f] == 0x4f, "stvrx at an aligned address: nothing stored");
    c.regs.gpr[4] = 0x103;
    run(c, x31(0x207, 3, 4, 0)); // lvlx v3,r4,r0
    check(same(c.regs.vr[3], V(0x43444546, 0x4748494a, 0x4b4c4d4e, 0x4f000000)), "lvlx: from the address to the quadword's end");
    run(c, x31(0x227, 3, 4, 0)); // lvrx v3,r4,r0
    check(same(c.regs.vr[3], V(0, 0, 0, 0x00404142)), "lvrx: the quadword's bytes before the address, at the right");

    // CR6 from a record form: all true (bit 3), none true (bit 1).
    fresh(c);
    c.regs.vr[1] = V(1, 2, 3, 4);
    c.regs.vr[2] = V(1, 2, 3, 4);
    run(c, vx(VCMPEQUW | 0x400, 3, 1, 2));
    check(c.regs.crf[6] == 8, "vcmpequw.: all equal sets CR6's first bit");
    c.regs.vr[2] = V(5, 6, 7, 8);
    run(c, vx(VCMPEQUW | 0x400, 3, 1, 2));
    check(c.regs.crf[6] == 2, "vcmpequw.: none equal sets CR6's third bit");

    // The disassembler reads VMX128's split numbers.
    char text[96];
    disassemble(VADDFP128 | d128(100) | a128(65) | b128(127), 0, text, sizeof text);
    check(!std::strcmp(text, "vaddfp128 v100,v65,v127"), "vaddfp128 disassembles with its 128-register numbers");

    if (failures) {
        std::printf("ppc-vmx-tests: %d failed\n", failures);
        return 1;
    }
    std::printf("ppc-vmx-tests: all passed\n");
    return 0;
}
