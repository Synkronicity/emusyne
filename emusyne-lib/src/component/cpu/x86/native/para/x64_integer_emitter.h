#pragma once
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <vector>

#include "helpers/test_env.h"

namespace X86::x64 {
// BMI2's MULX, SHRX and RORX leave RFLAGS alone. Without BMI2 (Ivy Bridge and before) MUL and the plain shifts run
// between PUSHFQ and POPFQ.
inline bool host_bmi2() {
#if defined(__x86_64__)
    static const bool bmi2 = [] {
        const bool has = (__builtin_cpu_init(), __builtin_cpu_supports("bmi2"));
        const bool off = has && test_env("EMUSYNE_TEST_NO_BMI2");
        if (!has || off)
            std::fprintf(stderr, "[x86-para] %s: MUL and shifts between PUSHFQ and POPFQ in place of MULX, SHRX and RORX\n",
                         off ? "BMI2 set aside (EMUSYNE_TEST_NO_BMI2)" : "this CPU has no BMI2");
        return has && !off;
    }();
    return bmi2;
#else
    return false;
#endif
}

struct integer_body {
    std::vector<uint8_t> code;
    bool flags_written{}, df_written{};
    static u32 pin(u32 guest) { return guest == 4 ? 12 : guest; }
    void byte(u32 v) { code.push_back(static_cast<uint8_t>(v)); flags_pop = SIZE_MAX; }
    void imm32(uint32_t v) { for (u32 n = 0; n < 4; ++n) byte(v >> (8 * n)); }
    void rr(u32 op, u32 reg, u32 rm) {
        const u32 rex = 0x40 | ((reg >> 3) << 2) | (rm >> 3);
        if (rex != 0x40) byte(rex);
        byte(op); byte(0xc0 | ((reg & 7) << 3) | (rm & 7));
    }

    void mov_imm(u32 reg, uint32_t v) {
        if (reg >= 8) byte(0x41);
        byte(0xb8 + (reg & 7)); imm32(v);
    }

    void alu_flags(u32) {
        flags_written = true;
    }

    size_t branch(u32 condition) {
        byte(0x0f); byte(0x80 + condition); const auto patch = code.size(); imm32(0); return patch;
    }

    void bind(size_t patch) {
        const uint32_t rel = static_cast<uint32_t>(code.size() - patch - 4);
        for (u32 n = 0; n < 4; ++n) code[patch + n] = rel >> (8 * n);
        flags_pop = SIZE_MAX;
    }
    size_t flags_pop{SIZE_MAX};
    std::vector<size_t> elided_pops;
    void push_flags(bool may_elide) {
        if (may_elide && flags_pop == code.size() && !code.empty() && code.back() == 0x9d) {
            code.pop_back(); elided_pops.push_back(code.size()); flags_pop = SIZE_MAX; return;
        }
        byte(0x9c);
    }

    void pop_flags() { byte(0x9d); flags_pop = code.size(); }
    void rollback(size_t to) {
        code.resize(to);
        while (!elided_pops.empty() && elided_pops.back() + 1 >= to) {
            if (elided_pops.back() + 1 == to) code[elided_pops.back()] = 0x9d;
            elided_pops.pop_back();
        }
        flags_pop = SIZE_MAX;
    }

    template<class Cell> bool shift32_cell(const Cell &c) {
        const u32 op = c.opcode, sub = (c.modrm >> 3) & 7, dst = pin(c.modrm & 7);
        if (!c.osize32 || !c.has_modrm || !c.ea.is_reg || sub < 4 ||
           (op != 0xc1 && op != 0xd1 && op != 0xd3)) return false;
        const bool variable = op == 0xd3;
        const u32 count = op == 0xd1 ? 1 : c.immediate0 & 31;
        if (!variable && !count) return true;
        // Hardware masks CL and leaves flags unchanged for a zero count.
        rr(op, sub, dst); if (op == 0xc1) byte(c.immediate0);
        flags_written = true; return true;
    }

    template<class Cell> bool cell(const Cell &c) {
        if (c.has_lock || c.rep) return false;
        const u32 op = c.opcode, sub = (c.modrm >> 3) & 7;
        const u32 reg = pin(sub), rm = pin(c.modrm & 7);
        if (shift32_cell(c)) return true;
        if (op == 0x90) { byte(op); return true; }
        if (op == 0x98 || op == 0x99) { if (!c.osize32) byte(0x66); byte(op); return true; }
        if (op == 0x9f) { byte(op); return true; }
        if (op == 0x9e) { byte(op); flags_written = true; return true; }
        if (op == 0xf8 || op == 0xf9 || op == 0xf5) { byte(op); flags_written = true; return true; }
        if (op == 0xfc || op == 0xfd) { byte(op); df_written = true; return true; }
        if (op == 0x0f && c.osize32 && c.opcode2 >= 0xc8 && c.opcode2 <= 0xcf) {
            const auto target = pin(c.opcode2 & 7); if (target >= 8) byte(0x41);
            byte(0x0f); byte(0xc8 | (target & 7)); return true;
        }
        if (op < 0x40 && (op & 7) == 4) { byte(op); byte(c.immediate0); alu_flags(op >> 3); return true; }
        if (op == 0xa8) { byte(op); byte(c.immediate0); alu_flags(4); return true; }
        if (c.has_modrm && c.ea.is_reg) {
            if (op < 0x40 && ((op & 7) == 0 || (op & 7) == 2)) {
                byte(op); byte(c.modrm); alu_flags(op >> 3); return true;
            }
            if (op == 0x80 || op == 0x82) { byte(0x80); byte(c.modrm); byte(c.immediate0); alu_flags(sub); return true; }
            if (op == 0x84) { byte(op); byte(c.modrm); alu_flags(4); return true; }
            if (op == 0xf6 && (sub == 0 || sub == 2 || sub == 3)) {
                byte(op); byte(c.modrm);
                if (sub == 0) { byte(c.immediate0); alu_flags(4); }
                if (sub == 3) { flags_written = true; } return true;
            }
            if (op == 0xfe && sub <= 1) { byte(op); byte(c.modrm); flags_written = true; return true; }
            if (op == 0x0f && c.opcode2 >= 0x90 && c.opcode2 <= 0x9f) {
                byte(0x0f); byte(c.opcode2); byte(0xc0 | (c.modrm & 7)); return true;
            }
            if (op == 0x0f && c.opcode2 >= 0x40 && c.opcode2 <= 0x4f) {
                if (!c.osize32) byte(0x66);
                byte(0x40 | ((reg >> 3) << 2) | (rm >> 3)); byte(0x0f); byte(c.opcode2);
                byte(0xc0 | ((reg & 7) << 3) | (rm & 7)); return true;
            }
        }
        if (op >= 0xb0 && op <= 0xb7) { byte(op); byte(c.immediate0); return true; }
        if (c.has_modrm && c.ea.is_reg && (op == 0x88 || op == 0x8a || op == 0x86)) {
            byte(op); byte(c.modrm); return true; // legacy high-byte encodings need no REX
        }
        if (c.has_modrm && c.ea.is_reg && op == 0xc6 && sub == 0) {
            byte(op); byte(c.modrm); byte(c.immediate0); return true;
        }
        if (!c.osize32) {
            const auto word = [&](uint32_t v) {byte(v);byte(v>>8); };
            if (op < 0x40 && (op & 7) == 5) { byte(0x66); byte(op); word(c.immediate0); alu_flags(op >> 3); return true; }
            if (op == 0xa9) { byte(0x66); byte(op); word(c.immediate0); alu_flags(4); return true; }
            if (op >= 0x40 && op <= 0x4f) {
                byte(0x66); rr(0xff, op >= 0x48 ? 1 : 0, pin(op & 7)); flags_written = true; return true;
            }
            if (op >= 0x91 && op <= 0x97) { byte(0x66); rr(0x87, 0, pin(op & 7)); return true; }
            if (c.has_modrm && c.ea.is_reg) {
                if (op < 0x40 && ((op & 7) == 1 || (op & 7) == 3)) {
                    byte(0x66); rr(op, reg, rm); alu_flags(op >> 3); return true;
                }
                if (op == 0x81 || op == 0x83) {
                    byte(0x66); rr(0x81, sub, rm); word(op == 0x83 ? static_cast<int8_t>(c.immediate0) : c.immediate0);
                    alu_flags(sub); return true;
                }
                if (op == 0x85 || op == 0x87) { byte(0x66); rr(op, reg, rm); if (op == 0x85) alu_flags(4); return true; }
                if (op == 0xf7 && (sub == 0 || sub == 2 || sub == 3)) {
                    byte(0x66); rr(op, sub, rm);
                    if (sub == 0) { word(c.immediate0); alu_flags(4); }
                    if (sub == 3) { flags_written = true; } return true;
                }
                if (op == 0xff && sub <= 1) { byte(0x66); rr(op, sub, rm); flags_written = true; return true; }
            }
            if (op >= 0xb8 && op <= 0xbf) {
                byte(0x66); const auto r = pin(op & 7); if (r >= 8) byte(0x41);
                byte(0xb8 + (r & 7)); byte(c.immediate0); byte(c.immediate0 >> 8); return true;
            }
            if (c.has_modrm && c.ea.is_reg && (op == 0x89 || op == 0x8b)) {
                byte(0x66); rr(op, reg, rm); return true;
            }
            if (c.has_modrm && c.ea.is_reg && op == 0xc7 && sub == 0) {
                byte(0x66); rr(op, 0, rm); byte(c.immediate0); byte(c.immediate0 >> 8); return true;
            }
            return false;
        }
        if (op == 0x90) { byte(0x90); return true; }
        if (op >= 0xb8 && op <= 0xbf) { mov_imm(pin(op & 7), c.immediate0); return true; }
        if (op >= 0x40 && op <= 0x4f) {
            rr(0xff, op >= 0x48 ? 1 : 0, pin(op & 7)); flags_written = true; return true;
        }
        if (op >= 0x91 && op <= 0x97) { rr(0x87, 0, pin(op & 7)); return true; }
        if (op == 0xf8 || op == 0xf9 || op == 0xf5) { byte(op); flags_written = true; return true; }
        if (op == 0xfc || op == 0xfd) { byte(op); df_written = true; return true; }
        if (op < 0x40 && (op & 7) == 5) {
            byte(op); imm32(c.immediate0); alu_flags(op >> 3); return true;
        }
        if (op == 0xa9) { byte(op); imm32(c.immediate0); alu_flags(4); return true; }
        if (!c.has_modrm || !c.ea.is_reg) return false;
        if (op == 0x89 || op == 0x8b) { rr(0x89, op == 0x89 ? reg : rm, op == 0x89 ? rm : reg); return true; }
        if (op == 0xc7 && sub == 0) { mov_imm(rm, c.immediate0); return true; }
        if (op == 0x87) { rr(op, reg, rm); return true; }
        if (op < 0x40 && ((op & 7) == 1 || (op & 7) == 3)) { rr(op, reg, rm); alu_flags(op >> 3); return true; }
        if (op == 0x81 || op == 0x83) {
            rr(0x81, sub, rm); imm32(op == 0x83 ? static_cast<int8_t>(c.immediate0) : c.immediate0);
            alu_flags(sub); return true;
        }
        if (op == 0x85) { rr(op, reg, rm); alu_flags(4); return true; }
        if (op == 0xf7 && sub == 0) { rr(op, sub, rm); imm32(c.immediate0); alu_flags(4); return true; }
        if (op == 0xf7 && (sub == 2 || sub == 3)) {
            rr(op, sub, rm); if (sub == 3) { flags_written = true; } return true;
        }
        if (op == 0xff && sub <= 1) { rr(op, sub, rm); flags_written = true; return true; }
        return false;
    }

    // MOV/LEA/Jcc preserve the native flags.
    void continuation(uint32_t next, i32 condition = -1, int32_t relative = 0) {
        for (u32 b : {0x4c, 0x8b, 0x44, 0x24, 0x28, 0x45, 0x8b, 0x48, 0x24}) byte(b);
        for (u32 b : {0x45, 0x8d, 0x89}) byte(b);
        imm32(next);
        if (condition >= 0) { byte(0x70 + (condition ^ 1)); byte(7); }
        if (condition >= 0 || relative) {
            for (u32 b : {0x45, 0x8d, 0x89}) byte(b);
            imm32(static_cast<uint32_t>(relative));
        }
        for (u32 b : {0x45, 0x89, 0x48, 0x24}) byte(b);
    }

    void charge(uint32_t cycles) {
        // LEA preserves all guest flags.
        for (u32 b : {0x4d, 0x8d, 0xad}) byte(b);
        imm32(cycles); byte(0xc3);
    }
};

template<class E> inline void ts_border_enter(E &e, int64_t home) {
    e.byte(0x41); e.byte(0x80); e.byte(0xbf); e.imm32(static_cast<uint32_t>(home)); e.byte(0); // cmp byte [r15+home],0
    e.byte(0x74); e.byte(2); e.byte(0x0f); e.byte(0x06); // je +2; clts
}

template<class E> inline void ts_border_leave(E &e, int64_t home) {
    e.byte(0x41); e.byte(0x80); e.byte(0xbf); e.imm32(static_cast<uint32_t>(home)); e.byte(0); // cmp byte [r15+home],0
    e.byte(0x74); e.byte(12); e.byte(0x50); // je +12; push rax
    e.byte(0x0f); e.byte(0x20); e.byte(0xc0); // mov rax,cr0
    e.byte(0x48); e.byte(0x83); e.byte(0xc8); e.byte(0x08); // or rax,8
    e.byte(0x0f); e.byte(0x22); e.byte(0xc0); e.byte(0x58); // mov cr0,rax; pop rax
}

template<class E> inline void ts_border_enter_neutral(E &e, int64_t home) {
    e.byte(0x49); e.byte(0x89); e.byte(0xc9); // mov r9,rcx
    e.byte(0x41); e.byte(0x0f); e.byte(0xb6); e.byte(0x8f); e.imm32(static_cast<uint32_t>(home)); // movzx ecx,byte [r15+home]
    e.byte(0xe3); e.byte(2); e.byte(0x0f); e.byte(0x06); // jrcxz +2; clts
    e.byte(0x4c); e.byte(0x89); e.byte(0xc9); // mov rcx,r9
}

template<class E> inline void ts_border_leave_neutral(E &e, int64_t home) {
    e.byte(0x49); e.byte(0x89); e.byte(0xc9); // mov r9,rcx
    e.byte(0x41); e.byte(0x0f); e.byte(0xb6); e.byte(0x8f); e.imm32(static_cast<uint32_t>(home)); // movzx ecx,byte [r15+home]
    e.byte(0xe3); e.byte(14); e.byte(0x50); e.byte(0x9c); // jrcxz +14; push rax; pushfq
    e.byte(0x0f); e.byte(0x20); e.byte(0xc0); // mov rax,cr0
    e.byte(0x48); e.byte(0x83); e.byte(0xc8); e.byte(0x08); // or rax,8
    e.byte(0x0f); e.byte(0x22); e.byte(0xc0); e.byte(0x9d); e.byte(0x58); // mov cr0,rax; popfq; pop rax
    e.byte(0x4c); e.byte(0x89); e.byte(0xc9); // mov rcx,r9
}

struct pinned_integer_artifact : integer_body {
    void bytes(std::initializer_list<u32> v) { for (auto b : v) byte(b); }
    void imm64(uint64_t v) { imm32(v); imm32(v >> 32); }
    void mov64(u32 reg, uint64_t value) {
        byte(0x48 | (reg >> 3)); byte(0xb8 + (reg & 7)); imm64(value);
    }
    struct folded_operand { bool on{}, fs{}; u32 base{16}, index{16}, scale{}; int32_t disp{}; } fold;
    u32 operand_rex() const {
        if (!fold.on) return 1;
        return (fold.base < 16 && fold.base >= 8 ? 1u : 0u) | (fold.index < 16 && fold.index >= 8 ? 2u : 0u);
    }

    void memory_operand(u32 reg, u32 base, int64_t displacement) {
        if (fold.on && base == 8 && !displacement) {
            const u32 b = fold.base, x = fold.index == 16 ? 4 : fold.index & 7;
            const int32_t d = fold.disp;
            if (b == 16) { // [index*scale + disp32]: SIB with no base
                byte(((reg & 7) << 3) | 4); byte((fold.scale << 6) | (x << 3) | 5); imm32(static_cast<uint32_t>(d));
                return;
            }
            const u32 mod = d == 0 && (b & 7) != 5 ? 0 : d >= -128 && d <= 127 ? 1 : 2;
            if (fold.index == 16 && (b & 7) != 4) byte((mod << 6) | ((reg & 7) << 3) | (b & 7));
            else { byte((mod << 6) | ((reg & 7) << 3) | 4); byte((fold.scale << 6) | (x << 3) | (b & 7)); }
            if (mod == 1) byte(static_cast<uint8_t>(d)); else if (mod == 2) imm32(static_cast<uint32_t>(d));
            return;
        }
        const auto disp = static_cast<int32_t>(displacement);
        const u32 mod = disp == 0 && (base & 7) != 5 ? 0 : disp >= -128 && disp <= 127 ? 1 : 2;
        byte((mod << 6) | ((reg & 7) << 3) | (base & 7));
        if ((base & 7) == 4) byte(0x24);
        if (mod == 1) byte(disp); else if (mod == 2) imm32(disp);
    }

    void mem(u32 op, u32 reg, u32 base, int64_t displacement, bool wide = false) {
        byte(0x40 | (wide ? 8 : 0) | ((reg >> 3) << 2) | (base == 8 && !displacement ? operand_rex() : base >> 3)); byte(op);
        memory_operand(reg, base, displacement);
    }

    void load8(u32 reg, u32 base, int64_t displacement) {
        byte(0x40 | ((reg >> 3) << 2) | (base >> 3)); bytes({0x0f, 0xb6});
        memory_operand(reg, base, displacement);
    }

    void store8(int64_t displacement, u32 value) {
        mem(0xc6, 0, 15, displacement); byte(value);
    }

    void add_mem(u32 base, int64_t displacement, uint32_t value, bool wide = true) {
        mem(0x81, 0, base, displacement, wide); imm32(value);
    }

    void add_mem_neutral(u32 base, int64_t displacement, uint32_t value, bool wide = true) {
        mem(0x8b, 9, base, displacement, wide);
        mem(0x8d, 9, 9, static_cast<int32_t>(value), wide);
        mem(0x89, 9, base, displacement, wide);
    }

    template<class Layout> void materialize_clock(const Layout &l) {
        mem(0x8b, 8, 15, l.ccdl, true);
        bytes({0x4f, 0x8d, 0x04, 0x28}); // lea r8,[r8+r13]
        mem(0x8b, 10, 15, l.ccmc, true);
        mem(0x8b, 9, 10, 0, true); mem(0x89, 8, 10, 0, true);
        bytes({0x49, 0xf7, 0xd1}); // not r9
        bytes({0x4f, 0x8d, 0x4c, 0x08, 0x01}); // lea r9,[r8+r9+1]
        mem(0x8b, 8, 15, l.cycles, true);
        bytes({0x4f, 0x8d, 0x04, 0x08}); // lea r8,[r8+r9]
        mem(0x89, 8, 15, l.cycles, true);
    }
    struct udiv_magic { uint64_t multiplier; bool add; u32 shift; };
    static udiv_magic magic_unsigned(uint64_t d) {
        u32 p = 63;
        const uint64_t nc = ~uint64_t{0} - (uint64_t{0} - d) % d;
        uint64_t q1 = 0x8000000000000000ull / nc, r1 = 0x8000000000000000ull - q1 * nc;
        uint64_t q2 = 0x7FFFFFFFFFFFFFFFull / d, r2 = 0x7FFFFFFFFFFFFFFFull - q2 * d;
        bool add = false;
        uint64_t delta;
        do {
            p++;
            if (r1 >= nc - r1) { q1 = 2 * q1 + 1; r1 = 2 * r1 - nc; }
            else { q1 = 2 * q1; r1 = 2 * r1; }
            if (r2 + 1 >= d - r2) {
                if (q2 >= 0x7FFFFFFFFFFFFFFFull) add = true;
                q2 = 2 * q2 + 1; r2 = 2 * r2 + 1 - d;
            } else {
                if (q2 >= 0x8000000000000000ull) add = true;
                q2 = 2 * q2; r2 = 2 * r2 + 1;
            }
            delta = d - 1 - r2;
        } while (p < 128 && (q1 < delta || (q1 == delta && r1 == 0)));
        return {q2 + 1, add, p - 64};
    }

    // R9:R8 = RDX * RAX, guest RFLAGS kept.
    void mul_rdx_rax() {
        if (host_bmi2()) {
            bytes({0xc4, 0x62, 0xbb, 0xf6, 0xc8}); // mulx r9,r8,rax
            return;
        }
        bytes({0x9c, 0x50, 0x52}); // pushfq; push rax; push rdx
        bytes({0x48, 0xf7, 0xe2}); // mul rdx
        bytes({0x49, 0x89, 0xc0, 0x49, 0x89, 0xd1}); // mov r8,rax; mov r9,rdx
        bytes({0x5a, 0x58, 0x9d}); // pop rdx; pop rax; popfq
    }

    // RAX /= d, guest RFLAGS kept. Clobbers RDX and R8 to R10.
    void udiv_rax(uint64_t d) {
        const auto m = magic_unsigned(d);
        if (!host_bmi2()) {
            bytes({0x9c, 0x49, 0x89, 0xc0}); // pushfq; mov r8,rax
            mov64(2, m.multiplier);
            bytes({0x48, 0xf7, 0xe2}); // mul rdx
            if (!m.add) {
                bytes({0x48, 0x89, 0xd0}); // mov rax,rdx
                if (m.shift) bytes({0x48, 0xc1, 0xe8, static_cast<uint8_t>(m.shift)}); // shr rax,shift
            } else {
                bytes({0x4c, 0x89, 0xc0, 0x48, 0x29, 0xd0}); // mov rax,r8; sub rax,rdx
                bytes({0x48, 0xd1, 0xe8, 0x48, 0x01, 0xd0}); // shr rax,1; add rax,rdx
                if (m.shift > 1) bytes({0x48, 0xc1, 0xe8, static_cast<uint8_t>(m.shift - 1)}); // shr rax,shift-1
            }
            byte(0x9d); // popfq
            return;
        }
        mov64(2, m.multiplier);
        bytes({0xc4, 0x62, 0xbb, 0xf6, 0xc8}); // mulx r9,r8,rax
        if (!m.add) {
            mov_imm(8, m.shift);
            bytes({0xc4, 0xc2, 0xbb, 0xf7, 0xc1}); // shrx rax,r9,r8
            return;
        }
        bytes({0x4d, 0x89, 0xca, 0x49, 0xf7, 0xd2}); // mov r10,r9; not r10
        bytes({0x4e, 0x8d, 0x54, 0x10, 0x01}); // lea r10,[rax+r10+1]
        mov_imm(8, 1);
        bytes({0xc4, 0x42, 0xbb, 0xf7, 0xd2}); // shrx r10,r10,r8
        bytes({0x4f, 0x8d, 0x14, 0x0a}); // lea r10,[r10+r9]
        mov_imm(8, m.shift - 1);
        bytes({0xc4, 0xc2, 0xbb, 0xf7, 0xc2}); // shrx rax,r10,r8
    }

    // JECXZ tests the architectural count without disturbing guest RFLAGS.
    size_t count_branch(bool zero, bool word = false) {
        if (word) {
            // Long mode has no JCXZ encoding.
            bytes({0x49, 0x89, 0xca, 0x0f, 0xb7, 0xc9, 0xe3, 8});
            bytes({0x4c, 0x89, 0xd1, 0xe9});
            const auto nonzero = code.size(); imm32(0);
            bytes({0x4c, 0x89, 0xd1});
            if (!zero) return nonzero;
            byte(0xe9); const auto taken = code.size(); imm32(0);
            bind(nonzero); return taken;
        }
        bytes({0x67, 0xe3, zero ? 2u : 5u});
        if (zero) bytes({0xeb, 5});
        byte(0xe9); const auto patch = code.size(); imm32(0); return patch;
    }

    size_t deadline_neutral() {
        bytes({0x49, 0x89, 0xca}); // mov r10,rcx
        bytes({0x4d, 0x89, 0xe8, 0x49, 0xf7, 0xd0}); // mov r8,r13; not r8
        if (host_bmi2()) {
            bytes({0xb9, 63, 0, 0, 0, 0xc4, 0xc2, 0xf3, 0xf7, 0xc8}); // mov ecx,63; shrx rcx,r8,rcx
        } else {
            bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe8}); // movq XMM13,r8
            // MOVQ zeroes the upper lane, so MOVMSKPD yields exactly the low lane's sign bit.
            bytes({0x66, 0x41, 0x0f, 0x50, 0xcd}); // movmskpd ecx,XMM13
        }
        bytes({0xe3, 8}); // jrcxz
        bytes({0x4c, 0x89, 0xd1, 0xe9});
        const auto exhausted = code.size(); imm32(0);
        bytes({0x4c, 0x89, 0xd1});
        return exhausted;
    }

    size_t mask_rejected_neutral(u32 base, int64_t displacement, uint64_t mask) {
        bytes({0x49, 0x89, 0xc1, 0x9f, 0x0f, 0x90, 0xc0}); // mov r9,rax; lahf; seto al
        if (mask <= 0xffffffffull) { mem(0xf7, 0, base, displacement); imm32(static_cast<uint32_t>(mask)); }
        else if (!(mask & 0xffffffffull)) { mem(0xf7, 0, base, displacement + 4); imm32(static_cast<uint32_t>(mask >> 32)); }
        else { mov64(8, mask); mem(0x85, 8, base, displacement, true); }
        bytes({0x74, 11, 0x04, 0x7f, 0x9e, 0x4c, 0x89, 0xc8, 0xe9}); // jz; add al,127; sahf; mov rax,r9; jmp
        const auto rejected = code.size(); imm32(0);
        bytes({0x04, 0x7f, 0x9e, 0x4c, 0x89, 0xc8}); // add al,127; sahf; mov rax,r9
        return rejected;
    }

    // LEA keeps the guest arithmetic flags live. Truncation is the guest's address-size wrap.
    template<class EA> void effective_address(const EA &ea) {
        const u32 base = ea.base == 255 ? 5 : pin(ea.base);
        const u32 index = ea.index == 255 ? 4 : pin(ea.index);
        const auto disp = static_cast<int32_t>(ea.displacement);
        const u32 mod = ea.base == 255 ? 0 : disp == 0 && (base & 7) != 5 ? 0 : disp >= -128 && disp <= 127                                 ? 1 : 2;
        byte(0x44 | ((index >> 3) << 1) | (ea.base == 255 ? 0 : base >> 3));
        byte(0x8d); byte((mod << 6) | 4);
        byte((ea.scale << 6) | ((index & 7) << 3) | (base & 7));
        if (ea.base == 255 || mod == 2) imm32(disp); else if (mod == 1) byte(disp);
        if (!ea.address32) bytes({0x45, 0x0f, 0xb7, 0xc0}); // movzx r8d,r8w
    }

    template<class Cell> static bool lock_memory_cell(const Cell &c) {
        if (!c.has_modrm || c.ea.is_reg) return false;
        const u32 op = c.opcode, sub = (c.modrm >> 3) & 7;
        // Illegal LOCK targets: the architectural #UD path, before any operand access.
        if (op == 0x0f && (c.opcode2 == 0xb0 || c.opcode2 == 0xb1 || c.opcode2 == 0xc0 || c.opcode2 == 0xc1)) return true;
        if (op == 0x0f && c.opcode2 == 0xc7 && sub == 1) return true;
        if (op == 0x0f && (c.opcode2 == 0xab || c.opcode2 == 0xb3 || c.opcode2 == 0xbb ||
                        (c.opcode2 == 0xba && sub >= 5))) return true;
        if (op < 0x38 && (op & 7) < 2) return true;
        if (op == 0x80 || op == 0x81 || op == 0x83) return sub != 7;
        if (op == 0x86 || op == 0x87) return true;
        if (op == 0xf6 || op == 0xf7) return sub == 2 || sub == 3;
        return (op == 0xfe || op == 0xff) && sub < 2;
    }

    template<class Cell> static bool memory_cell(const Cell &c, bool &write) {
        if (c.rep || (c.has_lock && !lock_memory_cell(c))) return false;
        const u32 op = c.opcode, sub = (c.modrm >> 3) & 7;
        if (op >= 0xa0 && op <= 0xa3) { write = op >= 0xa2; return true; }
        if (!c.has_modrm || c.ea.is_reg) return false;
        if (op == 0x8a || op == 0x88 || op == 0x8b || op == 0x89 || ((op == 0xc7 || op == 0xc6) && sub == 0)) {
            write = op != 0x8b && op != 0x8a; return true;
        }
        if (op == 0x0f && (c.opcode2 == 0xb6 || c.opcode2 == 0xb7 || c.opcode2 == 0xbe || c.opcode2 == 0xbf)) {
            write = false; return true;
        }
        if (op == 0x0f && ((c.opcode2 >= 0x40 && c.opcode2 <= 0x4f) ||
                       (c.opcode2 >= 0x90 && c.opcode2 <= 0x9f))) {
            write = c.opcode2 >= 0x90; return true;
        }
        if (op == 0x86 || op == 0x87) { write = true; return true; }
        if (op < 0x40 && (op & 7) <= 3) { write = !(op & 2) && (op >> 3) != 7; return true; }
        if (op == 0x80 || op == 0x82 || op == 0x81 || op == 0x83) { write = sub != 7; return true; }
        if (op == 0x84 || op == 0x85 || ((op == 0xf6 || op == 0xf7) && sub == 0)) { write = false; return true; }
        if (((op == 0xf6 || op == 0xf7) && (sub == 2 || sub == 3)) || ((op == 0xfe || op == 0xff) && sub <= 1)) {
            write = true; return true;
        }
        return false;
    }

    // High byte registers cannot coexist with a REX memory base.
    void extract_high_byte(u32 parent) {
        bytes({0x49, 0x89, 0xc1}); // mov r9,rax
        bytes({0x0f, 0xb6, 0xc4 | parent}); // movzx eax,ah/ch/dh/bh (no REX)
        rr(0x89, 0, 10);
        bytes({0x4c, 0x89, 0xc8}); // mov rax,r9
    }

    void insert_high_byte(u32 parent) {
        const u32 borrowed = parent == 0 ? 1 : 0;
        bytes({0x49, 0x89, 0xc1 | (borrowed << 3)}); // mov r9,borrowed
        rr(0x89, 10, borrowed);
        bytes({0x88, 0xc4 | (borrowed << 3) | parent}); // mov ah/ch/dh/bh,al/cl
        bytes({0x4c, 0x89, 0xc8 | borrowed});
    }

    template<class Cell> void memory_prepare(const Cell &c) {
        const auto op = c.opcode;
        if ((op == 0x88 || op == 0x84 || op == 0x86 || (op < 0x40 && ((op & 7) == 0 || (op & 7) == 2))) &&
           ((c.modrm >> 3) & 7) >= 4) extract_high_byte((c.modrm >> 3) & 3);
    }

    template<class Cell> void memory_commit(const Cell &c) {
        if ((c.opcode != 0x8a && c.opcode != 0x86 && !(c.opcode < 0x38 && (c.opcode & 7) == 2)) || ((c.modrm >> 3) & 7) < 4) return;
        const u32 parent = (c.modrm >> 3) & 3;
        insert_high_byte(parent);
    }

    template<class Cell> bool extend_register(const Cell &c) {
        if (c.opcode != 0x0f || !c.has_modrm || !c.ea.is_reg ||
           (c.opcode2 != 0xb6 && c.opcode2 != 0xb7 && c.opcode2 != 0xbe && c.opcode2 != 0xbf)) return false;
        const u32 guest = c.modrm & 7, destination = pin((c.modrm >> 3) & 7);
        u32 source = pin(guest);
        if (!(c.opcode2 & 1)) {
            if (guest >= 4) { extract_high_byte(guest & 3); source = 10; }
            else source = guest;
        }
        if (!c.osize32) byte(0x66);
        byte(0x40 | ((destination >> 3) << 2) | (source >> 3)); bytes({0x0f, c.opcode2});
        byte(0xc0 | ((destination & 7) << 3) | (source & 7)); return true;
    }

    template<class Cell> void memory_instruction(const Cell &c) {
        const u32 op = c.opcode, sub = (c.modrm >> 3) & 7, reg = pin(sub);
        if (fold.on && fold.fs) byte(0x64); // FS
        if (c.has_lock) byte(0xf0);
        if (op == 0x0f) {
            const bool set = c.opcode2 >= 0x90 && c.opcode2 <= 0x9f;
            if (!set && !c.osize32) byte(0x66);
            byte(0x40 | (set ? 0 : (reg >> 3) << 2) | operand_rex()); bytes({0x0f, c.opcode2}); memory_operand(set ? 0 : reg, 8, 0); return;
        }
        if (op < 0x40 && ((op & 7) == 0 || (op & 7) == 2)) {
            mem(op, sub >= 4 ? 10 : sub, 8, 0); alu_flags(op >> 3); return;
        }
        if (op == 0x80 || op == 0x82) { mem(0x80, sub, 8, 0); byte(c.immediate0); alu_flags(sub); return; }
        if (op == 0x84) { mem(op, sub >= 4 ? 10 : sub, 8, 0); alu_flags(4); return; }
        if (op == 0xf6 || op == 0xfe) {
            mem(op, sub, 8, 0);
            if (op == 0xf6 && sub == 0) { byte(c.immediate0); alu_flags(4); }
            else if (op == 0xfe || sub == 3) { flags_written = true; }
            return;
        }
        if (op == 0x8a && sub >= 4) { byte(0x44 | operand_rex()); bytes({0x0f, 0xb6}); memory_operand(10, 8, 0); return; } // movzx r10d,byte
        if (op == 0x88 || op == 0x8a || op == 0x86) { mem(op, sub >= 4 ? 10 : sub, 8, 0); return; }
        if (op == 0xa0 || op == 0xa2) { mem(op == 0xa0 ? 0x8a : 0x88, 0, 8, 0); return; }
        if (op == 0xc6) { mem(op, 0, 8, 0); byte(c.immediate0); return; }
        if (!c.osize32) byte(0x66);
        if (op == 0xa1 || op == 0xa3) { mem(op == 0xa1 ? 0x8b : 0x89, 0, 8, 0); return; }
        if (op == 0x89 || op == 0x8b || op == 0x87) { mem(op, reg, 8, 0); return; }
        if (op == 0xc7) {
            mem(op, 0, 8, 0);
            if (c.osize32) imm32(c.immediate0); else { byte(c.immediate0); byte(c.immediate0 >> 8); }
            return;
        }
        if (op < 0x40) { mem(op, reg, 8, 0); alu_flags(op >> 3); return; }
        if (op == 0x81 || op == 0x83) {
            mem(0x81, sub, 8, 0); const auto value = op == 0x83 ? static_cast<int8_t>(c.immediate0) : c.immediate0;
            if (c.osize32) imm32(value); else { byte(value); byte(value >> 8); }
            alu_flags(sub); return;
        }
        mem(op, op == 0x85 ? reg : sub, 8, 0);
        if (op == 0x85) alu_flags(4);
        else if (op == 0xf7 && sub == 0) {
            if (c.osize32) imm32(c.immediate0); else { byte(c.immediate0); byte(c.immediate0 >> 8); }
            alu_flags(4);
        }
        else if (op == 0xff || (op == 0xf7 && sub == 3)) { flags_written = true; }
    }

    template<class Layout> void import_flags(const Layout &l, int64_t parity_pointer) {
        // Bit 1 and the host's IF.
        mov_imm(10, 0x202);
        const int64_t offsets[]{l.f_cf, l.f_pf, l.f_af, l.f_zf, l.f_sf, l.f_df, l.f_of};
        const u32 bits[]{0, 2, 4, 6, 7, 10, 11};
        for (u32 n = 0; n < 7; ++n) {
            load8(9, 15, offsets[n]);
            if (n == 1) {
                mem(0x8b, 11, 15, parity_pointer, true);
                bytes({0x4d, 0x01, 0xcb}); // add r11,r9
                load8(9, 11, 0);
            }
            if (bits[n]) bytes({0x41, 0xc1, 0xe1, bits[n]});
            rr(0x09, 9, 10);
        }
        bytes({0x41, 0x52, 0x9d}); // push r10; popfq
    }

    template<class Layout> void export_flags(const Layout &l, const integer_body &body) {
        const int64_t offsets[]{l.f_cf, l.f_pf, l.f_af, l.f_zf, l.f_sf, l.f_df, l.f_of};
        const u32 bits[]{0, 2, 4, 6, 7, 10, 11};
        for (u32 n = 0; n < 7; ++n) {
            if (n == 5 ? !body.df_written : !body.flags_written) continue;
            rr(0x89, 10, 9);
            if (bits[n]) bytes({0x41, 0xc1, 0xe9, bits[n]});
            bytes({0x41, 0x83, 0xe1, 1});
            if (n == 1) bytes({0x41, 0x83, 0xf1, 1});
            mem(0x88, 9, 15, offsets[n]);
        }
    }
};

}
