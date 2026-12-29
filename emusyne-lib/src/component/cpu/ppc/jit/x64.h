#pragma once
// x86-64 machine code for the PowerPC JIT's own x86-64 tier (ppc_x64.cpp): bytes appended to a buffer, labels with
// 32-bit displacements, and a pool of 16-byte constants after the code, reached from rip. It assumes the x86-64-v3
// instructions (AVX2, FMA3, BMI2, MOVBE, LZCNT): the tier checks for them.
#include <cstring>
#include <memory>
#include <vector>

#include "helpers/int.h"

namespace PPC::jit::x64 {

enum gp : u8 { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };
constexpr u8 NOREG = 0xff;
enum cc : u8 { CC_O, CC_NO, CC_B, CC_AE, CC_E, CC_NE, CC_BE, CC_A, CC_S, CC_NS, CC_P, CC_NP, CC_L, CC_GE, CC_LE, CC_G };
constexpr u8 inverse(u8 c) { return c ^ 1; }
enum alu_op : u8 { ADD, OR, ADC, SBB, AND, SUB, XOR, CMP };
enum shift_op : u8 { ROL, ROR, SHL = 4, SHR, SAR = 7 };

struct mem {
    u8 base{NOREG}, index{NOREG}, scale{};
    i32 disp{}, pool{-1};
    u8 seg{}; // a segment's prefix byte: the address the 32-bit sum of the rest, from that segment's base
};
constexpr mem place(u8 base, u32 disp = 0) { return {base, NOREG, 0, static_cast<i32>(disp)}; }
constexpr mem place(u8 base, u8 index, u8 scale, i32 disp) { return {base, index, scale, disp}; }

// A register or memory operand.
struct opnd {
    bool is_mem{};
    u8 r{NOREG};
    mem m{};
    opnd(u8 reg) : r(reg) {}
    opnd(gp reg) : r(reg) {}
    opnd(const mem &mm) : is_mem(true), m(mm) {}
};

struct label {
    i32 at{-1};
    // Displacements to fill in when it is bound: nearly always one or two.
    u32 few_n{}, few[4]{};
    std::vector<u32> more;
    void refer(u32 where) {
        if (few_n < 4) few[few_n++] = where;
        else more.push_back(where);
    }
    void reset() { at = -1, few_n = 0, more.clear(); }
};

// The code as it is written: grown by doubling, kept from one use to the next.
struct code_bytes {
    [[nodiscard]] u8 *data() { return held.get(); }
    [[nodiscard]] const u8 *data() const { return held.get(); }
    [[nodiscard]] size_t size() const { return n; }
    [[nodiscard]] const u8 *begin() const { return held.get(); }
    [[nodiscard]] const u8 *end() const { return held.get() + n; }
    u8 &operator[](size_t i) { return held[i]; }
    void clear() { n = 0; }
    void push_back(u8 v) {
        if (n == room) grow(1);
        held[n++] = v;
    }
    // The first `count` of 16 bytes.
    void put(const u8 (&from)[16], u32 count) {
        if (room - n < 16) grow(16);
        std::memcpy(held.get() + n, from, 16);
        n += count;
    }
    void put32(u32 v) {
        if (room - n < 4) grow(4);
        std::memcpy(held.get() + n, &v, 4);
        n += 4;
    }

private:
    void grow(size_t by) {
        const size_t to = std::max<size_t>(room * 2, std::max<size_t>(4096, n + by));
        std::unique_ptr<u8[]> next(new u8[to]);
        if (n) std::memcpy(next.get(), held.get(), n);
        held = std::move(next), room = to;
    }
    std::unique_ptr<u8[]> held;
    size_t n{}, room{};
};

constexpr bool fits8(i64 v) { return v >= -128 && v <= 127; }
constexpr bool fits32(i64 v) { return v == static_cast<i32>(v); }

struct assembler {
    code_bytes b;

    // `dry`: nothing written, for a pass that only finds out what the code will use.
    bool dry{};
    void reset(bool dry_pass = false) { b.clear(), pool.clear(), fixes.clear(), too_far = false, dry = dry_pass; }
    u32 pos() const { return static_cast<u32>(b.size()); }
    void put8(u32 v) {
        if (!dry) b.push_back(static_cast<u8>(v));
    }
    void put32(u32 v) {
        if (!dry) b.put32(v);
    }
    void put64(u64 v) { put32(static_cast<u32>(v)), put32(static_cast<u32>(v >> 32)); }

    // ---- Encodings ----
    // An instruction up to its immediate (15 bytes at most), put together here and written at once.
    struct bytes16 {
        u8 at[16];
        u32 n{};
        void put(u32 v) { at[n++] = static_cast<u8>(v); }
        void put32(u32 v) { std::memcpy(at + n, &v, 4), n += 4; }
    };
    void modrm(bytes16 &i, u32 r, const opnd &o, u32 imm_bytes) {
        if (!o.is_mem) return i.put(0xc0 | (r & 7) << 3 | (o.r & 7));
        const mem &m = o.m;
        if (m.pool >= 0) {
            i.put((r & 7) << 3 | 5);
            fixes.push_back({pos() + i.n, static_cast<u32>(m.pool), pos() + i.n + 4 + imm_bytes});
            return i.put32(0);
        }
        if (m.base == NOREG) { // (an address alone)
            i.put((r & 7) << 3 | 4), i.put(0x25);
            return i.put32(static_cast<u32>(m.disp));
        }
        const u32 base = m.base & 7;
        const bool sib = m.index != NOREG || base == 4;
        const u32 mod = m.disp == 0 && base != 5 ? 0 : fits8(m.disp) ? 1 : 2;
        i.put(mod << 6 | (r & 7) << 3 | (sib ? 4 : base));
        if (sib) i.put(static_cast<u32>(m.scale) << 6 | (m.index != NOREG ? m.index & 7u : 4u) << 3 | base);
        if (mod == 1) i.put(static_cast<u32>(m.disp));
        else if (mod == 2) i.put32(static_cast<u32>(m.disp));
    }
    static u32 high(u8 r) { return r != NOREG ? (r >> 3) & 1 : 0; }
    // pp: 0 none, 1 66, 2 F3, 3 F2. map: 0 one byte, 1 0F, 2 0F38, 3 0F3A. `byte`: register operands are bytes.
    void op(u32 pp, u32 map, u32 code, bool w, u32 r, const opnd &o, u32 imm_bytes = 0, bool byte = false) {
        if (dry) return;
        bytes16 i;
        if (o.is_mem && o.m.seg) i.put(o.m.seg), i.put(0x67);
        if (pp) i.put(pp == 1 ? 0x66 : pp == 2 ? 0xf3 : 0xf2);
        const u32 x = o.is_mem ? high(o.m.index) : 0, base = o.is_mem ? high(o.m.base) : high(o.r);
        const u32 rex = (w ? 8 : 0) | ((r >> 3) & 1) << 2 | x << 1 | base;
        if (rex || (byte && ((r >= 4 && r < 8) || (!o.is_mem && o.r >= 4 && o.r < 8)))) i.put(0x40 | rex);
        if (map) i.put(0x0f);
        if (map > 1) i.put(map == 2 ? 0x38 : 0x3a);
        i.put(code);
        modrm(i, r, o, imm_bytes);
        b.put(i.at, i.n);
    }
    void vex(u32 pp, u32 map, u32 code, bool w, bool l, u32 r, u32 v, const opnd &o, u32 imm_bytes = 0) {
        if (dry) return;
        bytes16 i;
        if (o.is_mem && o.m.seg) i.put(o.m.seg), i.put(0x67);
        const u32 x = o.is_mem ? high(o.m.index) : 0, base = o.is_mem ? high(o.m.base) : high(o.r);
        const u32 nr = ((r >> 3) & 1) ^ 1, tail = (~v & 15) << 3 | (l ? 4 : 0) | pp;
        if (map == 1 && !w && !x && !base) i.put(0xc5), i.put(nr << 7 | tail);
        else i.put(0xc4), i.put(nr << 7 | (x ^ 1) << 6 | (base ^ 1) << 5 | map), i.put((w ? 0x80 : 0) | tail);
        i.put(code);
        modrm(i, r, o, imm_bytes);
        b.put(i.at, i.n);
    }

    // ---- Integer ----
    void mov(bool w, u8 d, const opnd &s) { op(0, 0, 0x8b, w, d, s); }
    void store(bool w, const mem &m, u8 s) { op(0, 0, 0x89, w, s, m); }
    void store8(const mem &m, u8 s) { op(0, 0, 0x88, false, s, m, 0, true); }
    void store_imm(bool w, const mem &m, i32 v) { op(0, 0, 0xc7, w, 0, m, 4), put32(static_cast<u32>(v)); }
    void store_imm8(const mem &m, u8 v) { op(0, 0, 0xc6, false, 0, m, 1), put8(v); }
    void mov_imm(u8 d, u64 v) {
        if (!v) return op(0, 0, 0x31, false, d, d);
        mov_imm_flags(d, v);
    }
    // The same, the flags kept.
    void mov_imm_flags(u8 d, u64 v) {
        if (!(v >> 32)) {
            if (d >= 8) put8(0x41);
            put8(0xb8 | (d & 7)), put32(static_cast<u32>(v));
        } else if (fits32(static_cast<i64>(v))) {
            op(0, 0, 0xc7, true, 0, d, 4), put32(static_cast<u32>(v));
        } else {
            put8(d >= 8 ? 0x49 : 0x48), put8(0xb8 | (d & 7)), put64(v);
        }
    }
    void alu(alu_op n, bool w, u8 d, const opnd &s) { op(0, 0, static_cast<u32>(n) * 8 + 3, w, d, s); }
    void alu_mem(alu_op n, bool w, const mem &m, u8 s) { op(0, 0, static_cast<u32>(n) * 8 + 1, w, s, m); }
    void alui(alu_op n, bool w, const opnd &d, i32 v) {
        if (fits8(v)) op(0, 0, 0x83, w, n, d, 1), put8(static_cast<u32>(v));
        else op(0, 0, 0x81, w, n, d, 4), put32(static_cast<u32>(v));
    }
    void alui8(alu_op n, const mem &m, u8 v) { op(0, 0, 0x80, false, n, m, 1), put8(v); }
    void lea(bool w, u8 d, const mem &m) { op(0, 0, 0x8d, w, d, m); }
    void test(bool w, u8 x, u8 y) { op(0, 0, 0x85, w, y, x); }
    void testi(bool w, const opnd &x, u32 v) { op(0, 0, 0xf7, w, 0, x, 4), put32(v); }
    void testi8(const mem &m, u8 v) { op(0, 0, 0xf6, false, 0, m, 1), put8(v); }
    void not_(bool w, u8 d) { op(0, 0, 0xf7, w, 2, d); }
    void neg(bool w, u8 d) { op(0, 0, 0xf7, w, 3, d); }
    void muldiv(u32 n, bool w, const opnd &s) { op(0, 0, 0xf7, w, n, s); } // 4 mul, 5 imul, 6 div, 7 idiv
    void imul(bool w, u8 d, const opnd &s) { op(0, 1, 0xaf, w, d, s); }
    void imuli(bool w, u8 d, const opnd &s, i32 v) {
        if (fits8(v)) op(0, 0, 0x6b, w, d, s, 1), put8(static_cast<u32>(v));
        else op(0, 0, 0x69, w, d, s, 4), put32(static_cast<u32>(v));
    }
    void shi(shift_op n, bool w, u8 d, u32 count) { op(0, 0, 0xc1, w, n, d, 1), put8(count); }
    void shcl(shift_op n, bool w, u8 d) { op(0, 0, 0xd3, w, n, d); }
    void ror16_8(u8 d) { op(1, 0, 0xc1, false, ROR, d, 1), put8(8); }
    void rorx(bool w, u8 d, const opnd &s, u32 count) { vex(3, 3, 0xf0, w, false, d, 0, s, 1), put8(count); }
    void shlx(bool w, u8 d, const opnd &s, u8 count) { vex(1, 2, 0xf7, w, false, d, count, s); }
    void shrx(bool w, u8 d, const opnd &s, u8 count) { vex(3, 2, 0xf7, w, false, d, count, s); }
    void sarx(bool w, u8 d, const opnd &s, u8 count) { vex(2, 2, 0xf7, w, false, d, count, s); }
    void andn(bool w, u8 d, u8 inverted, const opnd &s) { vex(0, 2, 0xf2, w, false, d, inverted, s); }
    void movzx8(u8 d, const opnd &s) { op(0, 1, 0xb6, false, d, s, 0, !s.is_mem); }
    void movzx16(u8 d, const opnd &s) { op(0, 1, 0xb7, false, d, s); }
    void movsx8(u8 d, const opnd &s) { op(0, 1, 0xbe, true, d, s, 0, !s.is_mem); }
    void movsx16(u8 d, const opnd &s) { op(0, 1, 0xbf, true, d, s); }
    void movsxd(u8 d, const opnd &s) { op(0, 0, 0x63, true, d, s); }
    void setcc(u8 c, u8 d) { op(0, 1, 0x90 | c, false, 0, d, 0, true); }
    void cmov(u8 c, bool w, u8 d, const opnd &s) { op(0, 1, 0x40 | c, w, d, s); }
    void bt(bool w, u8 d, u32 bit) { op(0, 1, 0xba, w, 4, d, 1), put8(bit); }
    void bswap(bool w, u8 d) {
        if (w || d >= 8) put8(0x40 | (w ? 8 : 0) | (d >> 3));
        put8(0x0f), put8(0xc8 | (d & 7));
    }
    void lzcnt(bool w, u8 d, const opnd &s) { op(2, 1, 0xbd, w, d, s); }
    void cdq(bool w) {
        if (w) put8(0x48);
        put8(0x99);
    }
    void movbe_load(u32 size, u8 d, const mem &m) { op(size == 2 ? 1 : 0, 2, 0xf0, size == 8, d, m); }
    void movbe_store(u32 size, const mem &m, u8 s) { op(size == 2 ? 1 : 0, 2, 0xf1, size == 8, s, m); }
    void store16(const mem &m, u8 s) { op(1, 0, 0x89, false, s, m); }
    void lock_cmpxchg(bool w, const mem &m, u8 s) { put8(0xf0), op(0, 1, 0xb1, w, s, m); }
    void lock_alu(alu_op n, bool w, const mem &m, u8 s) { put8(0xf0), alu_mem(n, w, m, s); }
    // FS's or GS's base from a register (WRFSBASE, WRGSBASE).
    void write_base(bool gs, u8 from) { op(2, 1, 0xae, true, gs ? 3 : 2, from); }
    void full_barrier() { put8(0xf0), alui(OR, false, place(RSP), 0); }
    void push(u8 r) {
        if (r >= 8) put8(0x41);
        put8(0x50 | (r & 7));
    }
    void nops(u32 n) {
        static constexpr u8 forms[9][9]{{0x90},
                                        {0x66, 0x90},
                                        {0x0f, 0x1f, 0x00},
                                        {0x0f, 0x1f, 0x40, 0x00},
                                        {0x0f, 0x1f, 0x44, 0x00, 0x00},
                                        {0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00},
                                        {0x0f, 0x1f, 0x80, 0x00, 0x00, 0x00, 0x00},
                                        {0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
                                        {0x66, 0x0f, 0x1f, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00}};
        while (n) {
            const u32 k = n < 9 ? n : 9;
            for (u32 i = 0; i < k; ++i) put8(forms[k - 1][i]);
            n -= k;
        }
    }

    // ---- Branches ----
    void refer(label &l) {
        if (dry) return;
        if (l.at >= 0) return put32(static_cast<u32>(l.at - static_cast<i32>(pos()) - 4));
        l.refer(pos());
        put32(0);
    }
    void jcc(u8 c, label &l) { put8(0x0f), put8(0x80 | c), refer(l); }
    void jmp(label &l) { put8(0xe9), refer(l); }
    void bind(label &l) {
        if (dry) return;
        l.at = static_cast<i32>(pos());
        for (u32 k = 0; k < l.few_n; ++k) patch32(l.few[k], static_cast<u32>(l.at - static_cast<i32>(l.few[k]) - 4));
        for (u32 at : l.more) patch32(at, static_cast<u32>(l.at - static_cast<i32>(at) - 4));
        l.few_n = 0, l.more.clear();
    }
    void patch32(u32 where, u32 v) { std::memcpy(&b[where], &v, 4); }
    // A short forward branch over a few instructions.
    u32 jcc8(u8 c) { return put8(0x70 | c), put8(0), pos(); }
    u32 jmp8() { return put8(0xeb), put8(0), pos(); }
    void bind8(u32 from) {
        if (dry) return;
        const u32 distance = pos() - from;
        if (distance > 127) too_far = true;
        b[from - 1] = static_cast<u8>(distance);
    }
    void jmp_to(const opnd &o) { op(0, 0, 0xff, false, 4, o); }
    void call(const opnd &o) { op(0, 0, 0xff, false, 2, o); }

    // ---- Vectors (VEX, 128 bits) ----
    void vload(u8 d, const opnd &s) { vex(0, 1, 0x10, false, false, d, 0, s); }           // vmovups
    void vstore(const mem &m, u8 s) { vex(0, 1, 0x11, false, false, s, 0, m); }           // vmovups
    void vcopy(u8 d, u8 s) {
        if (d != s) vex(0, 1, 0x28, false, false, d, 0, s); // vmovaps
    }
    void vload64(u8 d, const mem &s) { vex(3, 1, 0x10, false, false, d, 0, s); }          // vmovsd
    void vstore64(const mem &m, u8 s) { vex(3, 1, 0x11, false, false, s, 0, m); }         // vmovsd
    void vload32(u8 d, const mem &s) { vex(2, 1, 0x10, false, false, d, 0, s); }          // vmovss
    void vstore32(const mem &m, u8 s) { vex(2, 1, 0x11, false, false, s, 0, m); }         // vmovss
    void vmovq_to(u8 d, u8 gpr) { vex(1, 1, 0x6e, true, false, d, 0, gpr); }
    void vmovd_to(u8 d, u8 gpr) { vex(1, 1, 0x6e, false, false, d, 0, gpr); }
    void vmovq_from(u8 gpr, u8 s) { vex(1, 1, 0x7e, true, false, s, 0, gpr); }
    void vmovd_from(u8 gpr, u8 s) { vex(1, 1, 0x7e, false, false, s, 0, gpr); }
    // pp: 0 ps, 1 pd (and the integer forms), 2 ss, 3 sd.
    void v3(u32 pp, u32 code, u8 d, u8 x, const opnd &y) { vex(pp, 1, code, false, false, d, x, y); }
    void v38(u32 code, u8 d, u8 x, const opnd &y) { vex(1, 2, code, false, false, d, x, y); }
    void v3i(u32 pp, u32 code, u8 d, u8 x, const opnd &y, u32 imm) { vex(pp, 1, code, false, false, d, x, y, 1), put8(imm); }
    void v3a(u32 code, u8 d, u8 x, const opnd &y, u32 imm) { vex(1, 3, code, false, false, d, x, y, 1), put8(imm); }
    void fma(u32 code, bool dbl, u8 d, u8 x, const opnd &y) { vex(1, 2, code, dbl, false, d, x, y); }
    void vshift_imm(u32 code, u32 n, u8 d, u8 s, u32 imm) { vex(1, 1, code, false, false, n, d, s, 1), put8(imm); }
    void vldmxcsr(const mem &m) { vex(0, 1, 0xae, false, false, 2, 0, m); }
    void vstmxcsr(const mem &m) { vex(0, 1, 0xae, false, false, 3, 0, m); }

    // ---- Constants ----
    mem k128(u64 lo, u64 hi) {
        if (dry) return in_pool(0);
        for (size_t i = 0; i < pool.size(); ++i)
            if (pool[i].lo == lo && pool[i].hi == hi) return in_pool(i);
        pool.push_back({lo, hi});
        return in_pool(pool.size() - 1);
    }
    mem k64(u64 v) { return k128(v, v); }
    mem k32(u32 v) { return k64(static_cast<u64>(v) << 32 | v); }
    mem k8(u8 v) { return k32(0x01010101u * v); }

    // The constants after the code, every reference to them filled in.
    void finish() {
        while (pos() % 16) put8(0xcc);
        const u32 base = pos();
        for (const constant &c : pool) put64(c.lo), put64(c.hi);
        for (const fix &f : fixes) patch32(f.where, base + 16 * f.index - f.next);
        fixes.clear();
    }
    bool too_far{};

private:
    struct constant { u64 lo, hi; };
    struct fix { u32 where, index, next; };
    static mem in_pool(size_t i) {
        mem m;
        m.pool = static_cast<i32>(i);
        return m;
    }
    std::vector<constant> pool;
    std::vector<fix> fixes;
};

} // namespace PPC::jit::x64
