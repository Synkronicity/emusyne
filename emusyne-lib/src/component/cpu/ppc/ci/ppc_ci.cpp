#include "ppc_ci.h"

#include <bit>
#include <cstdio>
#include <cstring>
#include <string_view>

#if !PPC_CI_THREADED && !defined(EMUSYNE_ALLOW_SLOW_COMPILER)
#error "the PowerPC cached interpreter needs upstream Clang 21 or later (preserve_none, musttail), as the SH4's does"
#endif

namespace PPC::ci {
namespace {

#if PPC_CI_THREADED
#define CI_TAIL [[clang::musttail]] return
#else
#define CI_TAIL return
#endif
#define CI_ARGS core *cpu, const cell *c, run_state *rs
// On to the next cell, or the one after an extension cell.
#define CI_NEXT CI_TAIL c[1].fn(cpu, c + 1, rs)
#define CI_NEXT2 CI_TAIL c[2].fn(cpu, c + 2, rs)
// Through the aperture to the block at `next`, a 32-bit address (its upper word checked first when
// CHECK: a runtime target in 64-bit mode).
#define CI_DISPATCH(next_value, CHECK)                                                                     \
    do {                                                                                                   \
        const u64 next_ = (next_value);                                                                    \
        cpu->regs.pc = next_;                                                                              \
        if constexpr (CHECK) {                                                                             \
            if (next_ >> 32) {                                                                             \
                rs->exit = exit_kind::pc64;                                                                \
                return;                                                                                    \
            }                                                                                              \
        }                                                                                                  \
        void *const *p_ = *reinterpret_cast<void *const *const *>(rs->aperture +                         \
                                                                   (static_cast<u64>(static_cast<u32>(next_)) << 1)); \
        CI_TAIL reinterpret_cast<handler>(p_[-1])(cpu, reinterpret_cast<const cell *>(p_[-2]), rs);        \
    } while (0)

inline u64 &gpr(core *cpu, u32 r) { return cpu->regs.gpr[r]; }
inline u64 sext32(u64 v) { return static_cast<u64>(static_cast<i64>(static_cast<i32>(v))); }
inline u64 zext32(u64 v) { return v & 0xffffffffull; }
inline u32 so(const core *cpu) { return cpu->regs.xer >> 31; }
// A compare's LT, GT and EQ, without a branch.
inline u32 compare(i64 a, i64 b) {
    return (static_cast<u32>(a < b) << 3) | (static_cast<u32>(a > b) << 2) | (static_cast<u32>(a == b) << 1);
}
inline u32 compare_u(u64 a, u64 b) {
    return (static_cast<u32>(a < b) << 3) | (static_cast<u32>(a > b) << 2) | (static_cast<u32>(a == b) << 1);
}
inline void set_crf(core *cpu, u32 shift, u32 v) { cpu->regs.cr = (cpu->regs.cr & ~(0xfu << shift)) | (v << shift); }
// Rc=1: CR0 from the result in the mode's width.
template<bool SF> inline void record(core *cpu, u64 r) {
    const i64 v = SF ? static_cast<i64>(r) : static_cast<i64>(static_cast<i32>(r));
    set_crf(cpu, 28, compare(v, 0) | so(cpu));
}
inline void set_ca(core *cpu, u64 ca) { cpu->regs.xer = (cpu->regs.xer & ~XER_CA) | (static_cast<u32>(ca) << 29); }
inline u64 rotl32(u64 x, u32 n) {
    const u64 low = zext32(x);
    return std::rotl(low | (low << 32), static_cast<int>(n & 31));
}

// ---- Block entry and exits ----

PPC_CI_CC void h_entry(CI_ARGS) {
    const i64 n = c->p.entry.n;
    rs->budget -= n;
    if (rs->budget < 0) [[unlikely]] {
        rs->budget += n;
        rs->exit = exit_kind::budget;
        return;
    }
    CI_NEXT;
}

// The verify build: the block's source words, against RAM, at every entry. The extension cell holds
// the block.
PPC_CI_CC void h_entry_verify(CI_ARGS) {
    const block *b = reinterpret_cast<const block *>(c[1].p.raw);
    for (u32 i = 0; i < b->words.size(); ++i) {
        u32 v;
        std::memcpy(&v, rs->ram + b->physical + 4 * i, 4);
        if (std::byteswap(v) != b->words[i]) {
            cpu->regs.pc = b->ea;
            rs->exit = exit_kind::stale;
            return;
        }
    }
    const i64 n = c->p.entry.n;
    rs->budget -= n;
    if (rs->budget < 0) [[unlikely]] {
        rs->budget += n;
        rs->exit = exit_kind::budget;
        return;
    }
    CI_NEXT2;
}

// An instruction this CI has no handler for: the interpreter runs it.
PPC_CI_CC void h_interp(CI_ARGS) {
    cpu->regs.pc = c->p.exit.next;
    rs->at = c;
    rs->exit = exit_kind::interp;
}

// The page's end: on to the next block.
PPC_CI_CC void h_fallthrough(CI_ARGS) { CI_DISPATCH(c->p.exit.next, false); }

PPC_CI_CC void h_miss(core *, const cell *, run_state *rs) { rs->exit = exit_kind::miss; }

// ---- Integer ----

// rD = (rA|0) + imm (addi; addis with the immediate shifted at build).
template<bool RA0> PPC_CI_CC void h_addi(CI_ARGS) {
    gpr(cpu, c->p.r.rd) = (RA0 ? 0 : gpr(cpu, c->p.r.ra)) + static_cast<u64>(static_cast<i64>(c->p.r.imm));
    CI_NEXT;
}
PPC_CI_CC void h_mulli(CI_ARGS) {
    gpr(cpu, c->p.r.rd) = static_cast<u64>(static_cast<i64>(gpr(cpu, c->p.r.ra)) * static_cast<i64>(c->p.r.imm));
    CI_NEXT;
}
// subfic: rD = ~rA + imm + 1, CA its carry in the mode's width.
template<bool SF> PPC_CI_CC void h_subfic(CI_ARGS) {
    const u64 a = ~gpr(cpu, c->p.r.ra), b = static_cast<u64>(static_cast<i64>(c->p.r.imm));
    const u64 r = a + b + 1;
    u64 carry;
    if constexpr (SF) carry = static_cast<u64>((static_cast<unsigned __int128>(a) + b + 1) >> 64);
    else carry = (zext32(a) + zext32(b) + 1) >> 32;
    gpr(cpu, c->p.r.rd) = r;
    set_ca(cpu, carry);
    CI_NEXT;
}

// Logical immediates: rA = f(rS, uimm); andi./andis. record.
struct op_or { static u64 f(u64 a, u64 b) { return a | b; } };
struct op_xor { static u64 f(u64 a, u64 b) { return a ^ b; } };
struct op_and { static u64 f(u64 a, u64 b) { return a & b; } };
struct op_andc { static u64 f(u64 a, u64 b) { return a & ~b; } };
struct op_orc { static u64 f(u64 a, u64 b) { return a | ~b; } };
struct op_nand { static u64 f(u64 a, u64 b) { return ~(a & b); } };
struct op_nor { static u64 f(u64 a, u64 b) { return ~(a | b); } };
struct op_eqv { static u64 f(u64 a, u64 b) { return ~(a ^ b); } };
struct op_slw { static u64 f(u64 a, u64 b) { return (zext32(a) << (b & 63)) & 0xffffffffull; } };
struct op_srw { static u64 f(u64 a, u64 b) { return zext32(a) >> (b & 63); } };
struct op_sld { static u64 f(u64 a, u64 b) { return (b & 64) ? 0 : a << (b & 63); } };
struct op_srd { static u64 f(u64 a, u64 b) { return (b & 64) ? 0 : a >> (b & 63); } };
template<class Op, bool RC, bool SF> PPC_CI_CC void h_logic_imm(CI_ARGS) {
    const u64 v = Op::f(gpr(cpu, c->p.r.rd), static_cast<u32>(c->p.r.imm));
    gpr(cpu, c->p.r.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
// X-form logical and shifts: rA = f(rS, rB).
template<class Op, bool RC, bool SF> PPC_CI_CC void h_logic(CI_ARGS) {
    const u64 v = Op::f(gpr(cpu, c->p.r.rd), gpr(cpu, c->p.r.rb));
    gpr(cpu, c->p.r.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
// One-source logical: rA = f(rS).
struct op_extsb { static u64 f(u64 a) { return static_cast<u64>(static_cast<i64>(static_cast<i8>(a))); } };
struct op_extsh { static u64 f(u64 a) { return static_cast<u64>(static_cast<i64>(static_cast<i16>(a))); } };
struct op_extsw { static u64 f(u64 a) { return sext32(a); } };
struct op_cntlzw { static u64 f(u64 a) { return static_cast<u64>(std::countl_zero(static_cast<u32>(a))); } };
struct op_cntlzd { static u64 f(u64 a) { return static_cast<u64>(std::countl_zero(a)); } };
template<class Op, bool RC, bool SF> PPC_CI_CC void h_logic1(CI_ARGS) {
    const u64 v = Op::f(gpr(cpu, c->p.r.rd));
    gpr(cpu, c->p.r.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
// XO-form without OE: rD = f(rA, rB).
struct op_add { static u64 f(u64 a, u64 b) { return a + b; } };
struct op_subf { static u64 f(u64 a, u64 b) { return b - a; } };
struct op_mullw {
    static u64 f(u64 a, u64 b) { return static_cast<u64>(static_cast<i64>(static_cast<i32>(a)) * static_cast<i32>(b)); }
};
struct op_mulld { static u64 f(u64 a, u64 b) { return a * b; } };
struct op_mulhdu {
    static u64 f(u64 a, u64 b) { return static_cast<u64>((static_cast<unsigned __int128>(a) * b) >> 64); }
};
template<class Op, bool RC, bool SF> PPC_CI_CC void h_xo(CI_ARGS) {
    const u64 v = Op::f(gpr(cpu, c->p.r.ra), gpr(cpu, c->p.r.rb));
    gpr(cpu, c->p.r.rd) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
template<bool RC, bool SF> PPC_CI_CC void h_neg(CI_ARGS) {
    const u64 v = ~gpr(cpu, c->p.r.ra) + 1;
    gpr(cpu, c->p.r.rd) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
// srawi: CA when a negative value loses one bits.
template<bool RC, bool SF> PPC_CI_CC void h_srawi(CI_ARGS) {
    const i32 s = static_cast<i32>(gpr(cpu, c->p.r.rd));
    const u32 n = c->p.r.rb;
    set_ca(cpu, static_cast<u64>(s < 0) & static_cast<u64>((static_cast<u32>(s) & ((1u << n) - 1)) != 0));
    const u64 v = sext32(static_cast<u32>(s >> n));
    gpr(cpu, c->p.r.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}

// ---- Rotates ----

// rlwinm: the mask's upper word is all ones when it wraps (WRAP), else zero.
template<bool RC, bool SF, bool WRAP> PPC_CI_CC void h_rlwinm(CI_ARGS) {
    const u64 mask = (WRAP ? 0xffffffff00000000ull : 0) | c->p.m.mask;
    const u64 v = rotl32(gpr(cpu, c->p.m.rs), c->p.m.sh) & mask;
    gpr(cpu, c->p.m.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
template<bool RC, bool SF, bool WRAP> PPC_CI_CC void h_rlwnm(CI_ARGS) {
    const u64 mask = (WRAP ? 0xffffffff00000000ull : 0) | c->p.m.mask;
    const u64 v = rotl32(gpr(cpu, c->p.m.rs), static_cast<u32>(gpr(cpu, c->p.m.rb)) & 31) & mask;
    gpr(cpu, c->p.m.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
template<bool RC, bool SF, bool WRAP> PPC_CI_CC void h_rlwimi(CI_ARGS) {
    const u64 mask = (WRAP ? 0xffffffff00000000ull : 0) | c->p.m.mask;
    const u64 v = (rotl32(gpr(cpu, c->p.m.rs), c->p.m.sh) & mask) | (gpr(cpu, c->p.m.ra) & ~mask);
    gpr(cpu, c->p.m.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
// The 64-bit rotates: the mask in the extension cell. INSERT keeps rA's bits outside it; BY_RB
// rotates by rB's low six bits.
template<bool RC, bool SF, bool INSERT, bool BY_RB> PPC_CI_CC void h_rld(CI_ARGS) {
    const u64 mask = c[1].p.raw;
    const u32 n = BY_RB ? static_cast<u32>(gpr(cpu, c->p.m.rb)) & 63 : c->p.m.sh;
    const u64 r = std::rotl(gpr(cpu, c->p.m.rs), static_cast<int>(n));
    const u64 v = INSERT ? (r & mask) | (gpr(cpu, c->p.m.ra) & ~mask) : r & mask;
    gpr(cpu, c->p.m.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT2;
}

// ---- Compares: L picks the doubleword; IMM compares with the cell's immediate ----

template<bool L, bool IMM> PPC_CI_CC void h_cmp(CI_ARGS) {
    const u64 a = gpr(cpu, c->p.r.ra);
    const i64 x = L ? static_cast<i64>(a) : static_cast<i64>(static_cast<i32>(a));
    i64 y;
    if constexpr (IMM) y = c->p.r.imm;
    else {
        const u64 b = gpr(cpu, c->p.r.rb);
        y = L ? static_cast<i64>(b) : static_cast<i64>(static_cast<i32>(b));
    }
    set_crf(cpu, c->p.r.crf_shift, compare(x, y) | so(cpu));
    CI_NEXT;
}
template<bool L, bool IMM> PPC_CI_CC void h_cmpl(CI_ARGS) {
    const u64 a = gpr(cpu, c->p.r.ra);
    const u64 x = L ? a : zext32(a);
    u64 y;
    if constexpr (IMM) y = static_cast<u32>(c->p.r.imm);
    else {
        const u64 b = gpr(cpu, c->p.r.rb);
        y = L ? b : zext32(b);
    }
    set_crf(cpu, c->p.r.crf_shift, compare_u(x, y) | so(cpu));
    CI_NEXT;
}

// ---- Special registers ----

template<bool UPPER> PPC_CI_CC void h_mftb(CI_ARGS) {
    gpr(cpu, c->p.r.rd) = UPPER ? cpu->shared->tb >> 32 : cpu->shared->tb;
    CI_NEXT;
}
PPC_CI_CC void h_mflr(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.lr; CI_NEXT; }
PPC_CI_CC void h_mfctr(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.ctr; CI_NEXT; }
PPC_CI_CC void h_mtlr(CI_ARGS) { cpu->regs.lr = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mtctr(CI_ARGS) { cpu->regs.ctr = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mfcr(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.cr; CI_NEXT; }

// ---- Branches: the block's last instruction; the extension cell holds the target and the next ----

enum ctr_mode : u8 { CTR_NONE, CTR_NZ, CTR_Z };
enum cond_mode : u8 { COND_ALWAYS, COND_SET, COND_CLEAR };

template<bool SF, ctr_mode CTR> inline u64 ctr_ok(core *cpu) {
    if constexpr (CTR == CTR_NONE) return 1;
    else {
        const u64 ctr = --cpu->regs.ctr;
        const u64 zero = (SF ? ctr : zext32(ctr)) == 0;
        return CTR == CTR_Z ? zero : zero ^ 1;
    }
}
template<cond_mode COND> inline u64 cond_ok(const core *cpu, const cell *c) {
    if constexpr (COND == COND_ALWAYS) return 1;
    else {
        const u64 bit = (cpu->regs.cr >> c->p.bc.bi_shift) & 1;
        return COND == COND_SET ? bit : bit ^ 1;
    }
}

template<bool LK> PPC_CI_CC void h_b(CI_ARGS) {
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next;
    CI_DISPATCH(c[1].p.jump.target, false);
}
template<bool SF, ctr_mode CTR, cond_mode COND, bool LK> PPC_CI_CC void h_bc(CI_ARGS) {
    const u64 taken = ctr_ok<SF, CTR>(cpu) & cond_ok<COND>(cpu, c);
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next;
    CI_DISPATCH(taken ? c[1].p.jump.target : c[1].p.jump.next, false);
}
template<bool SF, ctr_mode CTR, cond_mode COND, bool LK> PPC_CI_CC void h_bclr(CI_ARGS) {
    const u64 target = SF ? cpu->regs.lr & ~3ull : zext32(cpu->regs.lr & ~3ull);
    const u64 taken = ctr_ok<SF, CTR>(cpu) & cond_ok<COND>(cpu, c);
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next;
    CI_DISPATCH(taken ? target : c[1].p.jump.next, SF);
}
template<bool SF, cond_mode COND, bool LK> PPC_CI_CC void h_bcctr(CI_ARGS) {
    const u64 target = SF ? cpu->regs.ctr & ~3ull : zext32(cpu->regs.ctr & ~3ull);
    const u64 taken = cond_ok<COND>(cpu, c);
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next;
    CI_DISPATCH(taken ? target : c[1].p.jump.next, SF);
}

// ---- The miss record: what an empty slot holds ----

const cell miss_cell{&h_miss, {}};
const block::p_record miss_record{&miss_cell, &h_miss, {0, 0}};

// ---- Choosing a handler: the instruction's table entry names it; its fields fill the cell ----

inline u32 f_rd(u32 op) { return (op >> 21) & 31; }
inline u32 f_ra(u32 op) { return (op >> 16) & 31; }
inline u32 f_rb(u32 op) { return (op >> 11) & 31; }
inline bool f_rc(u32 op) { return op & 1; }
inline bool f_oe(u32 op) { return (op >> 10) & 1; }
inline i32 f_simm(u32 op) { return static_cast<i16>(op & 0xffff); }
inline u32 f_uimm(u32 op) { return op & 0xffff; }
inline u32 f_crf_shift(u32 op) { return (7 - ((op >> 23) & 7)) * 4; }
inline u64 mask64(u32 mb, u32 me) {
    const u64 from_mb = ~0ull >> mb, to_me = ~0ull << (63 - me);
    return mb <= me ? (from_mb & to_me) : (from_mb | to_me);
}

// Picks among the RC and SF instantiations.
#define PICK_RC_SF(T, ...)                                                                                 \
    (rc ? (sf ? &T<__VA_ARGS__ __VA_OPT__(, ) true, true> : &T<__VA_ARGS__ __VA_OPT__(, ) true, false>)    \
        : (sf ? &T<__VA_ARGS__ __VA_OPT__(, ) false, true> : &T<__VA_ARGS__ __VA_OPT__(, ) false, false>))

struct built {
    cell first{}, extension{};
    bool uses_extension{}, terminator{};
};

template<bool SF, ctr_mode CTR, cond_mode COND>
handler pick_bc(u32 kind, bool lk) {
    if (kind == 0) return lk ? &h_bc<SF, CTR, COND, true> : &h_bc<SF, CTR, COND, false>;
    if (kind == 1) return lk ? &h_bclr<SF, CTR, COND, true> : &h_bclr<SF, CTR, COND, false>;
    if constexpr (CTR == CTR_NONE) return lk ? &h_bcctr<SF, COND, true> : &h_bcctr<SF, COND, false>;
    return nullptr;
}
template<bool SF> handler pick_bc_modes(u32 bo, u32 kind, bool lk) {
    const bool use_ctr = kind != 2 && !(bo & 4);
    const ctr_mode ctr = !use_ctr ? CTR_NONE : (bo & 2) ? CTR_Z : CTR_NZ;
    const cond_mode cond = (bo & 0x10) ? COND_ALWAYS : (bo & 8) ? COND_SET : COND_CLEAR;
#define PICK_COND(CTRV)                                                                                     \
    (cond == COND_ALWAYS ? pick_bc<SF, CTRV, COND_ALWAYS>(kind, lk)                                         \
                         : cond == COND_SET ? pick_bc<SF, CTRV, COND_SET>(kind, lk) : pick_bc<SF, CTRV, COND_CLEAR>(kind, lk))
    return ctr == CTR_NONE ? PICK_COND(CTR_NONE) : ctr == CTR_NZ ? PICK_COND(CTR_NZ) : PICK_COND(CTR_Z);
#undef PICK_COND
}

// The cell for op at cia, or false where this CI has none (the interpreter runs it).
bool specialise(u32 op, u64 cia, bool sf, built &out) {
    const op_entry *e = decode(op);
    if (!e) return false;
    const std::string_view name = e->name;
    cell &c = out.first;
    const bool rc = f_rc(op);
    const auto r3 = [&](u32 rd, u32 ra, u32 rb) {
        c.p.r.rd = static_cast<u8>(rd);
        c.p.r.ra = static_cast<u8>(ra);
        c.p.r.rb = static_cast<u8>(rb);
    };
    const auto next_address = [&](u64 ea) { return sf ? ea : (ea & 0xffffffffull); };

    if (name == "addi" || name == "addis") {
        r3(f_rd(op), f_ra(op), 0);
        c.p.r.imm = name == "addi" ? f_simm(op) : static_cast<i32>(static_cast<u32>(f_simm(op)) << 16);
        if (name == "addis" && static_cast<i64>(static_cast<i32>(c.p.r.imm)) != static_cast<i64>(f_simm(op)) * 65536)
            return false; // the shifted immediate does not fit 32 bits signed (it always does: -2^31..2^31-2^16)
        c.fn = f_ra(op) ? &h_addi<false> : &h_addi<true>;
        return true;
    }
    if (name == "mulli") {
        r3(f_rd(op), f_ra(op), 0);
        c.p.r.imm = f_simm(op);
        c.fn = &h_mulli;
        return true;
    }
    if (name == "subfic") {
        r3(f_rd(op), f_ra(op), 0);
        c.p.r.imm = f_simm(op);
        c.fn = sf ? &h_subfic<true> : &h_subfic<false>;
        return true;
    }
    if (name == "ori" || name == "oris" || name == "xori" || name == "xoris" || name == "andi." || name == "andis.") {
        r3(f_rd(op), f_ra(op), 0);
        const bool shifted = name.back() == 's' || name == "andis.";
        c.p.r.imm = static_cast<i32>(shifted ? f_uimm(op) << 16 : f_uimm(op));
        if (name[0] == 'o') c.fn = &h_logic_imm<op_or, false, false>;
        else if (name[0] == 'x') c.fn = &h_logic_imm<op_xor, false, false>;
        else c.fn = sf ? &h_logic_imm<op_and, true, true> : &h_logic_imm<op_and, true, false>;
        return true;
    }
    {
        handler h = nullptr;
        if (name == "and") h = PICK_RC_SF(h_logic, op_and);
        else if (name == "andc") h = PICK_RC_SF(h_logic, op_andc);
        else if (name == "or") h = PICK_RC_SF(h_logic, op_or);
        else if (name == "orc") h = PICK_RC_SF(h_logic, op_orc);
        else if (name == "xor") h = PICK_RC_SF(h_logic, op_xor);
        else if (name == "nand") h = PICK_RC_SF(h_logic, op_nand);
        else if (name == "nor") h = PICK_RC_SF(h_logic, op_nor);
        else if (name == "eqv") h = PICK_RC_SF(h_logic, op_eqv);
        else if (name == "slw") h = PICK_RC_SF(h_logic, op_slw);
        else if (name == "srw") h = PICK_RC_SF(h_logic, op_srw);
        else if (name == "sld") h = PICK_RC_SF(h_logic, op_sld);
        else if (name == "srd") h = PICK_RC_SF(h_logic, op_srd);
        if (h) {
            r3(f_rd(op), f_ra(op), f_rb(op));
            c.fn = h;
            return true;
        }
        if (name == "extsb") h = PICK_RC_SF(h_logic1, op_extsb);
        else if (name == "extsh") h = PICK_RC_SF(h_logic1, op_extsh);
        else if (name == "extsw") h = PICK_RC_SF(h_logic1, op_extsw);
        else if (name == "cntlzw") h = PICK_RC_SF(h_logic1, op_cntlzw);
        else if (name == "cntlzd") h = PICK_RC_SF(h_logic1, op_cntlzd);
        if (h) {
            r3(f_rd(op), f_ra(op), 0);
            c.fn = h;
            return true;
        }
        // XO forms, only without OE (OE sets OV and SO: the interpreter's).
        if (!f_oe(op)) {
            if (name == "add") h = PICK_RC_SF(h_xo, op_add);
            else if (name == "subf") h = PICK_RC_SF(h_xo, op_subf);
            else if (name == "mullw") h = PICK_RC_SF(h_xo, op_mullw);
            else if (name == "mulld") h = PICK_RC_SF(h_xo, op_mulld);
            else if (name == "neg") h = PICK_RC_SF(h_neg);
        }
        if (name == "mulhdu") h = PICK_RC_SF(h_xo, op_mulhdu);
        if (h) {
            r3(f_rd(op), f_ra(op), f_rb(op));
            c.fn = h;
            return true;
        }
    }
    if (name == "srawi") {
        r3(f_rd(op), f_ra(op), (op >> 11) & 31);
        c.fn = PICK_RC_SF(h_srawi);
        return true;
    }
    if (name == "rlwinm" || name == "rlwnm" || name == "rlwimi") {
        const u32 mb = (op >> 6) & 31, me = (op >> 1) & 31;
        const u64 mask = mask64(mb + 32, me + 32);
        const bool wrap = (mask >> 32) != 0;
        c.p.m.rs = static_cast<u8>(f_rd(op));
        c.p.m.ra = static_cast<u8>(f_ra(op));
        c.p.m.sh = static_cast<u8>((op >> 11) & 31);
        c.p.m.rb = static_cast<u8>(f_rb(op));
        c.p.m.mask = static_cast<u32>(mask);
#define PICK_ROT(T)                                                                                         \
    (wrap ? (rc ? (sf ? &T<true, true, true> : &T<true, false, true>) : (sf ? &T<false, true, true> : &T<false, false, true>)) \
          : (rc ? (sf ? &T<true, true, false> : &T<true, false, false>) : (sf ? &T<false, true, false> : &T<false, false, false>)))
        c.fn = name == "rlwinm" ? PICK_ROT(h_rlwinm) : name == "rlwnm" ? PICK_ROT(h_rlwnm) : PICK_ROT(h_rlwimi);
#undef PICK_ROT
        return true;
    }
    if (name == "rldicl" || name == "rldicr" || name == "rldic" || name == "rldimi" || name == "rldcl" || name == "rldcr") {
        const u32 sh = ((op >> 11) & 31) | ((op & 2) << 4);
        const u32 mb = ((op >> 6) & 31) | (op & 0x20);
        u64 mask;
        bool insert = false, by_rb = false;
        if (name == "rldicl") mask = mask64(mb, 63);
        else if (name == "rldicr") mask = mask64(0, mb);
        else if (name == "rldic") mask = mask64(mb, 63 - sh);
        else if (name == "rldimi") mask = mask64(mb, 63 - sh), insert = true;
        else if (name == "rldcl") mask = mask64(mb, 63), by_rb = true;
        else mask = mask64(0, mb), by_rb = true;
        c.p.m.rs = static_cast<u8>(f_rd(op));
        c.p.m.ra = static_cast<u8>(f_ra(op));
        c.p.m.sh = static_cast<u8>(sh);
        c.p.m.rb = static_cast<u8>(f_rb(op));
        out.extension.p.raw = mask;
        out.uses_extension = true;
#define PICK_RLD(I, B) (rc ? (sf ? &h_rld<true, true, I, B> : &h_rld<true, false, I, B>) : (sf ? &h_rld<false, true, I, B> : &h_rld<false, false, I, B>))
        c.fn = insert ? PICK_RLD(true, false) : by_rb ? PICK_RLD(false, true) : PICK_RLD(false, false);
#undef PICK_RLD
        return true;
    }
    if (name == "cmpi" || name == "cmpli" || name == "cmp" || name == "cmpl") {
        const bool l = (op >> 21) & 1;
        r3(0, f_ra(op), f_rb(op));
        c.p.r.crf_shift = static_cast<u8>(f_crf_shift(op));
        if (name == "cmpi") c.p.r.imm = f_simm(op), c.fn = l ? &h_cmp<true, true> : &h_cmp<false, true>;
        else if (name == "cmp") c.fn = l ? &h_cmp<true, false> : &h_cmp<false, false>;
        else if (name == "cmpli") c.p.r.imm = static_cast<i32>(f_uimm(op)), c.fn = l ? &h_cmpl<true, true> : &h_cmpl<false, true>;
        else c.fn = l ? &h_cmpl<true, false> : &h_cmpl<false, false>;
        return true;
    }
    const u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
    if (name == "mftb" && (spr == 268 || spr == 269)) {
        r3(f_rd(op), 0, 0);
        c.fn = spr == 269 ? &h_mftb<true> : &h_mftb<false>;
        return true;
    }
    if ((name == "mfspr" || name == "mtspr") && (spr == 8 || spr == 9)) {
        r3(f_rd(op), 0, 0);
        c.fn = name == "mfspr" ? (spr == 8 ? &h_mflr : &h_mfctr) : (spr == 8 ? &h_mtlr : &h_mtctr);
        return true;
    }
    if (name == "mfcr") {
        r3(f_rd(op), 0, 0);
        c.fn = &h_mfcr;
        return true;
    }
    // Branches end the block.
    if (name == "b" || name == "bc" || name == "bclr" || name == "bcctr") {
        const bool lk = op & 1, aa = op & 2;
        const u64 next = next_address(cia + 4);
        u64 target = 0;
        if (name == "b") {
            const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((op & 0x03fffffc) << 6) >> 6));
            target = next_address(aa ? li : cia + li);
        } else if (name == "bc") {
            const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xfffc)));
            target = next_address(aa ? bd : cia + bd);
        }
        if ((next >> 32) || (target >> 32)) return false;
        out.extension.p.jump.target = static_cast<u32>(target);
        out.extension.p.jump.next = static_cast<u32>(next);
        out.uses_extension = out.terminator = true;
        if (name == "b") {
            c.fn = lk ? &h_b<true> : &h_b<false>;
            return true;
        }
        const u32 bo = (op >> 21) & 31, bi = (op >> 16) & 31;
        c.p.bc.bi_shift = static_cast<u8>(31 - bi);
        const u32 kind = name == "bc" ? 0 : name == "bclr" ? 1 : 2;
        // bcctr that decrements CTR is an invalid form: the interpreter's.
        if (kind == 2 && !(bo & 4)) return false;
        c.fn = sf ? pick_bc_modes<true>(bo, kind, lk) : pick_bc_modes<false>(bo, kind, lk);
        return c.fn != nullptr;
    }
    return false;
}

inline u32 load_be32(const u8 *p) {
    u32 v;
    std::memcpy(&v, p, 4);
    return std::byteswap(v);
}

} // namespace

void *engine::miss_p() { return const_cast<u64 *>(&miss_record.p[0]); }

block *engine::build(core &c, u64 ea, u32 physical, bool sf) {
    const u8 *ram = m.ram(m.opaque);
    if (!ram) return nullptr;
    std::vector<cell> cells;
    std::vector<u32> words;
    cells.push_back({&h_entry, {}});
    if (verify) cells.push_back({});
    u32 n = 0;
    u64 at = ea;
    bool ended = false;
    // A block stays inside its 4 KB page.
    while (!ended) {
        const u32 offset = static_cast<u32>(at - ea);
        if (((physical + offset) & 0xfff) == 0 && offset) {
            cell exit{&h_fallthrough, {}};
            exit.p.exit.next = static_cast<u32>(at);
            cells.push_back(exit);
            break;
        }
        const u32 op = load_be32(ram + physical + offset);
        built b;
        if (!specialise(op, at, sf, b)) {
            cell exit{&h_interp, {}};
            exit.p.exit.next = static_cast<u32>(at);
            cells.push_back(exit);
            ++stats.interp_cells;
            break;
        }
        words.push_back(op);
        cells.push_back(b.first);
        if (b.uses_extension) cells.push_back(b.extension);
        ++n;
        ended = b.terminator;
        at += 4;
        if (!sf) at &= 0xffffffffull;
        if (at >> 32) {
            cell exit{&h_interp, {}};
            exit.p.exit.next = 0;
            // Unreachable: a block starts below 4 GB and stops at its page's end.
            cells.push_back(exit);
            break;
        }
    }
    (void)c;
    auto b = std::make_unique<block>();
    b->ea = ea;
    b->physical = physical;
    b->n = n;
    b->sf = sf;
    b->words = std::move(words);
    b->cells = std::make_unique<cell[]>(cells.size());
    std::memcpy(static_cast<void *>(b->cells.get()), cells.data(), cells.size() * sizeof(cell));
    b->cells[0].p.entry.n = n;
    if (verify) {
        b->cells[0].fn = &h_entry_verify;
        b->cells[1].p.raw = reinterpret_cast<u64>(b.get());
    }
    b->rec.cells = b->cells.get();
    b->rec.entry = b->cells[0].fn;
    ++stats.blocks_built;
    stats.cells_built += cells.size();
    block *raw = b.get();
    const u64 store_key = (static_cast<u64>(static_cast<u32>(ea)) << 32) | physical | (sf ? 1ull << 31 : 0);
    by_page[physical >> 12].push_back(raw);
    blocks[store_key] = std::move(b);
    return raw;
}

u64 engine::step(core &c, run_state &rs) {
    const u64 n = c.run(1);
    rs.budget -= static_cast<i64>(n);
    stats.interpreted += n;
    return n;
}

u64 engine::run(core &c, u64 budget) {
    run_state rs{};
    rs.budget = static_cast<i64>(budget);
    while (rs.budget > 0 && !c.stopped && !c.suspended) {
        graveyard.clear();
        const u64 pc = c.regs.pc;
        const u64 key = m.key(m.opaque, c);
        if (key != current_key) {
            aperture = m.select(m.opaque, key);
            current_key = key;
            ++stats.contexts;
        }
        if (!aperture || (pc >> 32) || (pc & 3)) {
            if (!step(c, rs)) break;
            continue;
        }
        rs.aperture = aperture;
        rs.ram = m.ram(m.opaque);
        rs.exit = exit_kind::none;
        void *const *p = *reinterpret_cast<void *const *const *>(aperture + (pc << 1));
        const i64 before = rs.budget;
        reinterpret_cast<handler>(p[-1])(&c, reinterpret_cast<const cell *>(p[-2]), &rs);
        const u64 ran = static_cast<u64>(before - rs.budget);
        c.cycles += ran;
        stats.chain_instructions += ran;
        switch (rs.exit) {
            case exit_kind::miss: {
                ++stats.misses;
                const u64 at = c.regs.pc;
                u32 physical{};
                const bool sf = c.mode64();
                if (!m.code_page(m.opaque, c, at, physical)) {
                    if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                    break;
                }
                const u64 store_key = (static_cast<u64>(static_cast<u32>(at)) << 32) | physical | (sf ? 1ull << 31 : 0);
                block *b = nullptr;
                if (auto found = blocks.find(store_key); found != blocks.end()) b = found->second.get();
                else b = build(c, at, physical, sf);
                if (!b || !m.publish(m.opaque, static_cast<u32>(at), physical, b->P())) {
                    // Not publishable: run it once from here.
                    if (!b) {
                        if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                        break;
                    }
                    rs.exit = exit_kind::none;
                    const i64 b0 = rs.budget;
                    b->rec.entry(&c, b->rec.cells, &rs);
                    const u64 r = static_cast<u64>(b0 - rs.budget);
                    c.cycles += r;
                    stats.chain_instructions += r;
                    if (rs.exit == exit_kind::budget) {
                        ++stats.budget_exits;
                        const u64 n = c.run(static_cast<u64>(rs.budget));
                        stats.interpreted += n;
                        rs.budget -= static_cast<i64>(n);
                    } else if ((rs.exit == exit_kind::interp || rs.exit == exit_kind::pc64) && rs.budget > 0) {
                        if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                    }
                }
                break;
            }
            case exit_kind::budget: {
                // The block does not fit the slice: the interpreter finishes it exactly.
                ++stats.budget_exits;
                const u64 n = c.run(static_cast<u64>(rs.budget));
                stats.interpreted += n;
                rs.budget -= static_cast<i64>(n);
                break;
            }
            // The instruction the chain stopped at runs in the interpreter, if the slice has room
            // (else the next slice starts with it).
            case exit_kind::interp:
                ++stats.interp_exits;
                if (rs.budget > 0 && !step(c, rs)) return budget - static_cast<u64>(rs.budget);
                break;
            case exit_kind::pc64:
                ++stats.pc64_exits;
                if (rs.budget > 0 && !step(c, rs)) return budget - static_cast<u64>(rs.budget);
                break;
            case exit_kind::stale:
                c.stop("cached interpreter: a block's code at %016llx changed without icbi",
                       static_cast<unsigned long long>(c.regs.pc));
                break;
            case exit_kind::none:
                break;
        }
    }
    return budget - static_cast<u64>(rs.budget > 0 ? rs.budget : 0);
}

void engine::invalidate_page(u32 physical_page) {
    auto found = by_page.find(physical_page);
    if (found == by_page.end()) return;
    for (block *b : found->second) {
        const u64 store_key =
            (static_cast<u64>(static_cast<u32>(b->ea)) << 32) | b->physical | (b->sf ? 1ull << 31 : 0);
        if (auto it = blocks.find(store_key); it != blocks.end()) {
            graveyard.push_back(std::move(it->second));
            blocks.erase(it);
            ++stats.invalidated_blocks;
        }
    }
    by_page.erase(found);
}

void engine::invalidate_all() {
    for (auto &[key, b] : blocks) graveyard.push_back(std::move(b));
    blocks.clear();
    by_page.clear();
    current_key = ~0ull;
    aperture = nullptr;
}

void engine::print_stats() const {
    const counters &s = stats;
    std::fprintf(stderr,
                 "[ppc-ci] blocks %llu (cells %llu, interpreter cells %llu), chain instructions %llu, interpreted %llu; "
                 "exits: miss %llu budget %llu interp %llu pc64 %llu; invalidated %llu; context switches %llu\n",
                 static_cast<unsigned long long>(s.blocks_built), static_cast<unsigned long long>(s.cells_built),
                 static_cast<unsigned long long>(s.interp_cells), static_cast<unsigned long long>(s.chain_instructions),
                 static_cast<unsigned long long>(s.interpreted), static_cast<unsigned long long>(s.misses),
                 static_cast<unsigned long long>(s.budget_exits), static_cast<unsigned long long>(s.interp_exits),
                 static_cast<unsigned long long>(s.pc64_exits), static_cast<unsigned long long>(s.invalidated_blocks),
                 static_cast<unsigned long long>(s.contexts));
}

} // namespace PPC::ci
