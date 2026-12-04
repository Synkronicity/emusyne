#include "ppc_jit.h"

#include <algorithm>
#include <cstring>
#include <mutex>
#include <string_view>

#include "a64.h"
#include "component/cpu/ppc/ppc.h"
#include "helpers/mir_code_allocator.h"
#include "vendor/mir/mir-code-alloc.h"

// The PowerPC JIT's compiler: X360_PPC_JIT_DESIGN.md. The semantics are the cached interpreter's
// handlers' (ci/ppc_ci.cpp), instruction for instruction: the same names chosen the same way, the
// same results in the same order, so a run with native blocks is the CI's run exactly.
namespace PPC::jit {
namespace {
using namespace a64;

// Pinned (section 5): the CPU, the window, the run state.
constexpr u32 CPU = 20, WIN = 21, RS = 22;
// Scratch.
constexpr u32 T0 = 9, T1 = 10, T2 = 11, T3 = 12, T4 = 13, D0 = 16, D1 = 17;
// The guest GPRs' host registers, in order of assignment.
constexpr u32 POOL[] = {19, 23, 24, 25, 26, 27, 28, 0, 1, 2, 3, 4, 5, 6, 7, 8};
constexpr u32 POOL_SIZE = sizeof POOL / sizeof POOL[0];

inline u32 f_rd(u32 op) { return (op >> 21) & 31; }
inline u32 f_ra(u32 op) { return (op >> 16) & 31; }
inline u32 f_rb(u32 op) { return (op >> 11) & 31; }
inline bool f_rc(u32 op) { return op & 1; }
inline bool f_oe(u32 op) { return (op >> 10) & 1; }
inline i32 f_simm(u32 op) { return static_cast<i16>(op & 0xffff); }
inline u32 f_uimm(u32 op) { return op & 0xffff; }
inline u32 f_crf(u32 op) { return (op >> 23) & 7; }
inline u64 mask64(u32 mb, u32 me) {
    const u64 from_mb = ~0ull >> mb, to_me = ~0ull << (63 - me);
    return mb <= me ? (from_mb & to_me) : (from_mb | to_me);
}

struct access {
    u32 size{};
    bool sign{}, rev{}, store{}, ds{}, indexed{}, update{};
};
bool access_of(std::string_view name, access &k) {
    struct row { const char *name; u32 size; bool sign, rev, store, ds, indexed, update; };
    static constexpr row rows[] = {
        {"lbz", 1, false, false, false, false, false, false}, {"lbzu", 1, false, false, false, false, false, true},
        {"lbzx", 1, false, false, false, false, true, false}, {"lbzux", 1, false, false, false, false, true, true},
        {"lhz", 2, false, false, false, false, false, false}, {"lhzu", 2, false, false, false, false, false, true},
        {"lhzx", 2, false, false, false, false, true, false}, {"lhzux", 2, false, false, false, false, true, true},
        {"lha", 2, true, false, false, false, false, false}, {"lhau", 2, true, false, false, false, false, true},
        {"lhax", 2, true, false, false, false, true, false}, {"lhaux", 2, true, false, false, false, true, true},
        {"lwz", 4, false, false, false, false, false, false}, {"lwzu", 4, false, false, false, false, false, true},
        {"lwzx", 4, false, false, false, false, true, false}, {"lwzux", 4, false, false, false, false, true, true},
        {"lwa", 4, true, false, false, true, false, false}, {"lwax", 4, true, false, false, false, true, false},
        {"lwaux", 4, true, false, false, false, true, true},
        {"ld", 8, false, false, false, true, false, false}, {"ldu", 8, false, false, false, true, false, true},
        {"ldx", 8, false, false, false, false, true, false}, {"ldux", 8, false, false, false, false, true, true},
        {"lhbrx", 2, false, true, false, false, true, false}, {"lwbrx", 4, false, true, false, false, true, false},
        {"ldbrx", 8, false, true, false, false, true, false},
        {"stb", 1, false, false, true, false, false, false}, {"stbu", 1, false, false, true, false, false, true},
        {"stbx", 1, false, false, true, false, true, false}, {"stbux", 1, false, false, true, false, true, true},
        {"sth", 2, false, false, true, false, false, false}, {"sthu", 2, false, false, true, false, false, true},
        {"sthx", 2, false, false, true, false, true, false}, {"sthux", 2, false, false, true, false, true, true},
        {"stw", 4, false, false, true, false, false, false}, {"stwu", 4, false, false, true, false, false, true},
        {"stwx", 4, false, false, true, false, true, false}, {"stwux", 4, false, false, true, false, true, true},
        {"std", 8, false, false, true, true, false, false}, {"stdu", 8, false, false, true, true, false, true},
        {"stdx", 8, false, false, true, false, true, false}, {"stdux", 8, false, false, true, false, true, true},
        {"sthbrx", 2, false, true, true, false, true, false}, {"stwbrx", 4, false, true, true, false, true, false},
        {"stdbrx", 8, false, true, true, false, true, false},
    };
    for (const row &r : rows)
        if (name == r.name) {
            k = {r.size, r.sign, r.rev, r.store, r.ds, r.indexed, r.update};
            return true;
        }
    return false;
}

struct compiler {
    const layout &L;
    bool sf;
    buffer a;
    // Guest register state: its host register, whether loaded (equal to memory), whether dirty.
    u8 host[32];
    u32 loaded{}, dirty{};
    u32 used{};
    std::vector<site> sites;

    compiler(const layout &l, bool mode64) : L(l), sf(mode64) { std::memset(host, 0xff, sizeof host); }

    // How many guest registers in `regs` are not yet held.
    u32 needed(std::initializer_list<u32> regs) const {
        u32 n = 0, seen = 0;
        for (u32 r : regs)
            if (host[r] == 0xff && !(seen >> r & 1)) ++n, seen |= 1u << r;
        return n;
    }
    bool room(std::initializer_list<u32> regs) const { return used + needed(regs) <= POOL_SIZE; }
    u32 hold(u32 r) {
        if (host[r] == 0xff) host[r] = static_cast<u8>(POOL[used++]);
        return host[r];
    }
    // A guest register to read: loaded from the CPU on its first read.
    u32 R(u32 r) {
        const u32 h = hold(r);
        if (!(loaded >> r & 1)) {
            a.ldr_off(h, CPU, L.gpr + 8 * r, 8);
            loaded |= 1u << r;
        }
        return h;
    }
    // A guest register to write: no load; dirty from here.
    u32 W(u32 r) {
        const u32 h = hold(r);
        loaded |= 1u << r;
        dirty |= 1u << r;
        return h;
    }
    void write_back() {
        for (u32 r = 0; r < 32; ++r)
            if (dirty >> r & 1) a.str_off(host[r], CPU, L.gpr + 8 * r, 8);
    }

    // A load at any offset: the scaled form where it reaches, else the address formed first.
    void load_far(u32 rt, u32 rn, u32 off, u32 size) {
        if (buffer::fits(size, off)) a.ldr_off(rt, rn, off, size);
        else {
            a.mov_imm(T4, off);
            a.ldr_reg(rt, rn, T4, size);
        }
    }

    // rd = rn + imm, 64-bit.
    void add_const(u32 rd, u32 rn, i64 imm) {
        if (imm >= 0 && imm < 4096) a.add_imm(rd, rn, static_cast<u32>(imm));
        else if (imm < 0 && imm > -4096) a.sub_imm(rd, rn, static_cast<u32>(-imm));
        else if (imm >= 0 && imm < (1 << 24) && !(imm & 0xfff)) a.add_imm(rd, rn, static_cast<u32>(imm >> 12), true, true);
        else if (imm < 0 && imm > -(1 << 24) && !(-imm & 0xfff)) a.sub_imm(rd, rn, static_cast<u32>(-imm >> 12), true, true);
        else {
            a.mov_imm(T4, static_cast<u64>(imm));
            a.add(rd, rn, T4);
        }
    }
    // rd = rn OP v (logical, 64-bit).
    void and_const(u32 rd, u32 rn, u64 v) {
        if (!a.and_imm(rd, rn, v)) {
            if (v == 0) a.mov(rd, ZR);
            else if (v == ~0ull) a.mov(rd, rn);
            else a.mov_imm(T4, v), a.and_(rd, rn, T4);
        }
    }
    void orr_const(u32 rd, u32 rn, u64 v) {
        if (v == 0) {
            if (rd != rn) a.mov(rd, rn);
        } else if (!a.orr_imm(rd, rn, v)) a.mov_imm(T4, v), a.orr(rd, rn, T4);
    }
    void eor_const(u32 rd, u32 rn, u64 v) {
        if (v == 0) {
            if (rd != rn) a.mov(rd, rn);
        } else if (!a.eor_imm(rd, rn, v)) a.mov_imm(T4, v), a.eor(rd, rn, T4);
    }

    // A CR field from the flags of the last compare: LT GT EQ from (lt, gt), EQ, then SO from XER.
    void cr_from_flags(u32 field, cond lt, cond gt) {
        a.cset(T0, lt);
        a.cset(T1, gt);
        a.cset(T2, EQ);
        a.lsl_imm(T0, T0, 3, false);
        a.orr(T0, T0, T1, false, 0, 2);
        a.orr(T0, T0, T2, false, 0, 1);
        a.ldr_off(T1, CPU, L.xer, 4);
        a.orr(T0, T0, T1, false, 1, 31); // | xer >> 31
        a.str_off(T0, CPU, L.crf + field, 1);
    }
    // Rc=1: CR0 from the result, in the mode's width.
    void record(u32 v) {
        a.cmp_imm(v, 0, sf);
        cr_from_flags(0, LT, GT);
    }
    // XER[CA] from a host register holding 0 or 1.
    void set_ca(u32 bit) {
        a.ldr_off(T3, CPU, L.xer, 4);
        a.bfi(T3, bit, 29, 1, false);
        a.str_off(T3, CPU, L.xer, 4);
    }

    // The end of native code: to the block at a guest address (in D0 when dynamic), as the CI's
    // dispatch: the pc stored, its aperture slot's P loaded, [P-16] and [P-8] into x21 and x16.
    void dispatch_reg(bool check64) {
        a.str_off(D0, CPU, L.pc, 8);
        if (check64) {
            a.lsr_imm(T0, D0, 32);
            const u32 ok = a.cbz(T0, 0, true);
            a.mov_imm(T0, L.exit_pc64);
            a.str_off(T0, RS, L.rs_exit, 1);
            a.ret();
            a.bind(ok, a.pos());
        }
        a.ldr_off(D1, RS, L.rs_aperture, 8);
        a.uxtw(D0, D0);
        a.add(D1, D1, D0, true, 1);
        a.ldr_off(D1, D1, 0, 8);
        a.ldp(WIN, D0, D1, -16);
        a.br(D0);
    }
    void dispatch(u64 target) {
        a.mov_imm(D0, target);
        dispatch_reg(false);
    }

    // The effective address of an access into T0 (the whole 64 bits), its window offset into T1.
    void effective(u32 op, const access &k) {
        const u32 ra = f_ra(op), rb = f_rb(op);
        const bool zero = !k.update && ra == 0;
        if (k.indexed) {
            const u32 b = R(rb);
            if (zero) a.mov(T0, b);
            else a.add(T0, R(ra), b);
        } else {
            const i64 d = k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
            if (zero) a.mov_imm(T0, static_cast<u64>(d));
            else add_const(T0, R(ra), d);
        }
        if (!sf) a.uxtw(T1, T0);
        else {
            // The address below 4 GB; above it, the window's never-mapped upper half.
            a.lsr_imm(T1, T0, 32);
            a.cmp_imm(T1, 0);
            a.cset(T1, NE, true);
            a.uxtw(T2, T0);
            a.orr(T1, T2, T1, true, 0, 32);
        }
    }
    void note_site(u32 instruction) {
        sites.push_back({a.pos() * 4, static_cast<u16>(instruction), dirty});
    }

    enum class result { done, end_before, end_after };
    // One instruction; end_before where it has no emitter (or no room).
    result emit(u32 op, u64 cia, u32 index);
};

compiler::result compiler::emit(u32 op, u64 cia, u32 index) {
    const op_entry *e = PPC::decode(op);
    if (!e) return result::end_before;
    const std::string_view name = e->name;
    const bool rc = f_rc(op);
    const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
    const auto next_address = [&](u64 v) { return sf ? v : (v & 0xffffffffull); };

    if (name == "addi" || name == "addis") {
        if (!room({rd, ra})) return result::end_before;
        const i64 imm = name == "addi" ? f_simm(op) : static_cast<i64>(f_simm(op)) * 65536;
        if (ra == 0) {
            a.mov_imm(W(rd), static_cast<u64>(imm));
        } else {
            const u32 s = R(ra);
            add_const(W(rd), s, imm);
        }
        return result::done;
    }
    if (name == "mulli") {
        if (!room({rd, ra})) return result::end_before;
        const u32 s = R(ra);
        a.mov_imm(T0, static_cast<u64>(static_cast<i64>(f_simm(op))));
        a.mul(W(rd), s, T0);
        return result::done;
    }
    if (name == "subfic") {
        if (!room({rd, ra})) return result::end_before;
        const u32 s = R(ra);
        a.mov_imm(T0, static_cast<u64>(static_cast<i64>(f_simm(op))));
        // CA: no borrow of imm - rA, in the mode's width; the value in 64 bits.
        a.cmp(T0, s, sf);
        a.cset(T1, HS);
        a.sub(W(rd), T0, s);
        set_ca(T1);
        return result::done;
    }
    if (name == "ori" || name == "oris" || name == "xori" || name == "xoris" || name == "andi." || name == "andis.") {
        if (!room({rd, ra})) return result::end_before;
        const bool shifted = name.back() == 's' || name == "andis.";
        const u64 v = shifted ? static_cast<u64>(f_uimm(op)) << 16 : f_uimm(op);
        const u32 s = R(rd);
        if (name[0] == 'o') orr_const(W(ra), s, v);
        else if (name[0] == 'x') eor_const(W(ra), s, v);
        else {
            const u32 d = W(ra);
            and_const(d, s, v);
            record(d);
        }
        return result::done;
    }
    {
        enum { none, AND, ANDC, OR, ORC, XOR, NAND, NOR, EQV, SLW, SRW, SLD, SRD } kind = none;
        if (name == "and") kind = AND;
        else if (name == "andc") kind = ANDC;
        else if (name == "or") kind = OR;
        else if (name == "orc") kind = ORC;
        else if (name == "xor") kind = XOR;
        else if (name == "nand") kind = NAND;
        else if (name == "nor") kind = NOR;
        else if (name == "eqv") kind = EQV;
        else if (name == "slw") kind = SLW;
        else if (name == "srw") kind = SRW;
        else if (name == "sld") kind = SLD;
        else if (name == "srd") kind = SRD;
        if (kind != none) {
            if (!room({rd, ra, rb})) return result::end_before;
            const u32 s = R(rd), b = R(rb);
            const u32 d = W(ra);
            switch (kind) {
                case AND: a.and_(d, s, b); break;
                case ANDC: a.bic(d, s, b); break;
                case OR: a.orr(d, s, b); break;
                case ORC: a.orn(d, s, b); break;
                case XOR: a.eor(d, s, b); break;
                case NAND: a.and_(d, s, b), a.mvn(d, d); break;
                case NOR: a.orr(d, s, b), a.mvn(d, d); break;
                case EQV: a.eon(d, s, b); break;
                case SLW: // (zext32(s) << (b & 63)) & 0xffffffff
                    a.and_imm(T0, b, 63);
                    a.uxtw(T1, s);
                    a.lslv(T1, T1, T0);
                    a.uxtw(d, T1);
                    break;
                case SRW: // zext32(s) >> (b & 63)
                    a.and_imm(T0, b, 63);
                    a.uxtw(T1, s);
                    a.lsrv(d, T1, T0);
                    break;
                case SLD: // (b & 64) ? 0 : s << (b & 63)
                case SRD:
                    a.and_imm(T0, b, 63);
                    if (kind == SLD) a.lslv(T1, s, T0);
                    else a.lsrv(T1, s, T0);
                    a.tst_imm(b, 64);
                    a.csel(d, ZR, T1, NE);
                    break;
                default: break;
            }
            if (rc) record(d);
            return result::done;
        }
    }
    if (name == "extsb" || name == "extsh" || name == "extsw" || name == "cntlzw" || name == "cntlzd") {
        if (!room({rd, ra})) return result::end_before;
        const u32 s = R(rd);
        const u32 d = W(ra);
        if (name == "extsb") a.sxtb(d, s);
        else if (name == "extsh") a.sxth(d, s);
        else if (name == "extsw") a.sxtw(d, s);
        else if (name == "cntlzw") a.clz(d, s, false); // a 32-bit result clears the upper word
        else a.clz(d, s);
        if (rc) record(d);
        return result::done;
    }
    if (!f_oe(op) && (name == "add" || name == "subf" || name == "mullw" || name == "mulld" || name == "neg")) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra);
        const u32 y = name == "neg" ? 0 : R(rb);
        const u32 d = W(rd);
        if (name == "add") a.add(d, x, y);
        else if (name == "subf") a.sub(d, y, x);
        else if (name == "mullw") a.smull(d, x, y);
        else if (name == "mulld") a.mul(d, x, y);
        else a.neg(d, x);
        if (rc) record(d);
        return result::done;
    }
    if (name == "mulhdu") {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra), y = R(rb);
        const u32 d = W(rd);
        a.umulh(d, x, y);
        if (rc) record(d);
        return result::done;
    }
    if (name == "srawi") {
        if (!room({rd, ra})) return result::end_before;
        const u32 n = rb;
        const u32 s = R(rd);
        // CA: a negative value lost one bits.
        if (n == 0) a.mov(T1, ZR, false);
        else {
            a.tst_imm(s, (1ull << n) - 1, false);
            a.cset(T1, NE);
            a.lsr_imm(T2, s, 31, false);
            a.and_(T1, T1, T2, false);
        }
        a.asr_imm(T0, s, n, false);
        const u32 d = W(ra);
        a.sxtw(d, T0);
        set_ca(T1);
        if (rc) record(d);
        return result::done;
    }
    if (name == "rlwinm" || name == "rlwnm" || name == "rlwimi") {
        const u32 mb = (op >> 6) & 31, me = (op >> 1) & 31, sh = rb;
        const u64 mask = mask64(mb + 32, me + 32);
        const bool by_rb = name == "rlwnm", insert = name == "rlwimi";
        if (by_rb ? !room({rd, ra, rb}) : !room({rd, ra})) return result::end_before;
        const u32 s = R(rd);
        // rotl32: the low word rotated, duplicated into the upper word.
        if (by_rb) {
            const u32 b = R(rb);
            a.neg(T0, b, false);
            a.and_imm(T0, T0, 31, false);
            a.rorv(T1, s, T0, false);
        } else {
            a.ror_imm(T1, s, (32 - sh) & 31, false);
        }
        if (mask >> 32) a.orr(T1, T1, T1, true, 0, 32);
        if (insert) {
            const u32 old = R(ra);
            and_const(T1, T1, mask);
            and_const(T2, old, ~mask);
            const u32 d = W(ra);
            a.orr(d, T1, T2);
            if (rc) record(d);
        } else {
            const u32 d = W(ra);
            and_const(d, T1, mask);
            if (rc) record(d);
        }
        return result::done;
    }
    if (name == "cmpi" || name == "cmpli" || name == "cmp" || name == "cmpl") {
        const bool l = (op >> 21) & 1;
        const bool imm = name == "cmpi" || name == "cmpli", logical = name == "cmpl" || name == "cmpli";
        if (imm ? !room({ra}) : !room({ra, rb})) return result::end_before;
        const u32 x = R(ra);
        if (imm) {
            const i64 v = logical ? static_cast<i64>(f_uimm(op)) : f_simm(op);
            if (v >= 0 && v < 4096) a.cmp_imm(x, static_cast<u32>(v), l);
            else if (!logical && v < 0 && v > -4096) a.cmn_imm(x, static_cast<u32>(-v), l);
            else {
                a.mov_imm(T3, static_cast<u64>(v));
                a.cmp(x, T3, l);
            }
        } else {
            a.cmp(x, R(rb), l);
        }
        cr_from_flags(f_crf(op), logical ? LO : LT, logical ? HI : GT);
        return result::done;
    }
    const u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
    if (name == "mftb" && (spr == 268 || spr == 269)) {
        if (!room({rd})) return result::end_before;
        load_far(T0, CPU, L.shared, 8);
        load_far(T0, T0, L.tb, 8);
        if (spr == 269) a.lsr_imm(W(rd), T0, 32);
        else a.mov(W(rd), T0);
        return result::done;
    }
    if ((name == "mfspr" || name == "mtspr") && (spr == 8 || spr == 9)) {
        if (!room({rd})) return result::end_before;
        const u32 at = spr == 8 ? L.lr : L.ctr;
        if (name == "mfspr") a.ldr_off(W(rd), CPU, at, 8);
        else a.str_off(R(rd), CPU, at, 8);
        return result::done;
    }
    if (access k; access_of(name, k)) {
        if (k.indexed ? !room({rd, ra, rb}) : !room({rd, ra})) return result::end_before;
        effective(op, k);
        if (k.store) {
            const u32 v = R(rd);
            u32 src = v;
            if (!k.rev && k.size > 1) {
                if (k.size == 2) a.rev16(T2, v);
                else if (k.size == 4) a.rev32(T2, v);
                else a.rev64(T2, v);
                src = T2;
            }
            // A byte-reversed store's bytes are the value's own little-endian order: as it is.
            note_site(index);
            a.str_reg(src, WIN, T1, k.size);
        } else {
            note_site(index);
            a.ldr_reg(T2, WIN, T1, k.size);
            if (!k.rev && k.size > 1) {
                if (k.size == 2) a.rev16(T2, T2);
                else if (k.size == 4) a.rev32(T2, T2);
                else a.rev64(T2, T2);
            }
            const u32 d = W(rd);
            if (k.sign && k.size == 2) a.sxth(d, T2);
            else if (k.sign && k.size == 4) a.sxtw(d, T2);
            else a.mov(d, T2);
        }
        if (k.update) a.mov(W(ra), T0);
        return result::done;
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
        if ((next >> 32) || (target >> 32)) return result::end_before;
        const u32 bo = (op >> 21) & 31, bi = (op >> 16) & 31;
        const u32 kind = name == "b" ? 3 : name == "bc" ? 0 : name == "bclr" ? 1 : 2;
        if (kind == 2 && !(bo & 4)) return result::end_before;
        write_back();
        if (kind == 3) {
            if (lk) a.mov_imm(T0, next), a.str_off(T0, CPU, L.lr, 8);
            dispatch(target);
            return result::end_after;
        }
        const bool use_ctr = kind != 2 && !(bo & 4);
        const bool cond_always = bo & 0x10, cond_set = bo & 8;
        // The dynamic target first (bclr reads LR before LK writes it), into T3.
        if (kind == 1 || kind == 2) {
            a.ldr_off(T3, CPU, kind == 1 ? L.lr : L.ctr, 8);
            a.and_imm(T3, T3, ~3ull);
            if (!sf) a.uxtw(T3, T3);
        }
        // taken = ctr_ok & cond_ok, into T0.
        a.movz(T0, 1, 0, false);
        if (use_ctr) {
            a.ldr_off(T1, CPU, L.ctr, 8);
            a.sub_imm(T1, T1, 1);
            a.str_off(T1, CPU, L.ctr, 8);
            a.cmp_imm(T1, 0, sf);
            a.cset(T0, (bo & 2) ? EQ : NE);
        }
        if (!cond_always) {
            a.ldr_off(T1, CPU, L.crf + (bi >> 2), 1);
            a.lsr_imm(T1, T1, 3 - (bi & 3), false);
            a.and_imm(T1, T1, 1, false);
            if (!cond_set) a.eor_imm(T1, T1, 1, false);
            a.and_(T0, T0, T1, false);
        }
        if (lk) a.mov_imm(T1, next), a.str_off(T1, CPU, L.lr, 8);
        const u32 to_taken = a.cbnz(T0);
        dispatch(next);
        a.bind(to_taken, a.pos());
        if (kind == 0) dispatch(target);
        else {
            a.mov(D0, T3);
            dispatch_reg(sf);
        }
        return result::end_after;
    }
    return result::end_before;
}

// ---- The code pool: chunks from the host's code allocator, bump-allocated ----
std::mutex pool_lock;
u8 *chunk{}, *chunk_end{};
constexpr size_t CHUNK = 4u << 20;

u8 *code_alloc(size_t bytes, MIR_code_alloc *alloc) {
    bytes = (bytes + 15) & ~size_t{15};
    if (!chunk || static_cast<size_t>(chunk_end - chunk) < bytes) {
        void *p = alloc->mem_map(CHUNK, alloc->user_data);
        if (!p || p == reinterpret_cast<void *>(-1)) return nullptr;
        chunk = static_cast<u8 *>(p);
        chunk_end = chunk + CHUNK;
    }
    u8 *at = chunk;
    chunk += bytes;
    return at;
}
} // namespace

bool code_pool_ready() { return jsm::mir_code::allocator() != nullptr; }

const site *site_at(const native_block &b, u64 pc) {
    const u64 start = reinterpret_cast<u64>(b.code);
    if (pc < start || pc >= start + b.code_bytes) return nullptr;
    const u32 off = static_cast<u32>(pc - start);
    for (const site &s : b.sites)
        if (s.code_offset == off) return &s;
    return nullptr;
}

std::unique_ptr<native_block> compile(const layout &L, const std::vector<u32> &words, const std::vector<bool> &io, u64 ea,
                                      u32 physical, bool sf, u32 *ends_at_op) {
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (!alloc || !L.ready || words.empty()) return nullptr;
    compiler c(L, sf);
    buffer &a = c.a;
    // The entry: the block's one guard (no FP or VMX emitted yet: G0), then the CI's budget charge.
    const u32 n_pos = 0;
    a.str_off(ZR, RS, 4096 * (1 + G_EVENT), 8);
    a.ldr_off(T0, RS, L.rs_budget, 8);
    const u32 charge = a.pos();
    a.subs_imm(T0, T0, 0); // patched with the native count
    const u32 bail = a.b_cond(MI);
    a.str_off(T0, RS, L.rs_budget, 8);
    // The window: x21 arrives holding the CI's cell pointer.
    a.ldr_off(WIN, RS, L.rs_window, 8);
    (void)n_pos;
    u32 n = 0;
    bool closed = false;
    u64 cia = ea;
    for (u32 i = 0; i < words.size(); ++i) {
        if (i < io.size() && io[i]) break;
        const compiler::result r = c.emit(words[i], cia, i);
        if (r == compiler::result::end_before) {
            if (ends_at_op) *ends_at_op = words[i];
            break;
        }
        ++n;
        if (r == compiler::result::end_after) {
            closed = true;
            break;
        }
        cia = sf ? cia + 4 : ((cia + 4) & 0xffffffffull);
    }
    if (n == 0) return nullptr;
    if (!closed) {
        // Native code stops before an instruction: on, through the aperture, to the block there.
        c.write_back();
        c.dispatch(cia);
    }
    // The budget charge, and its bail: nothing has run, the CI's exit.
    a.patch(charge, a.w[charge] | (n & 0xfff) << 10);
    a.bind(bail, a.pos());
    a.mov_imm(T0, L.exit_budget);
    a.str_off(T0, RS, L.rs_exit, 1);
    a.ret();

    auto b = std::make_unique<native_block>();
    b->ea = ea;
    b->physical = physical;
    b->sf = sf;
    b->n = n;
    b->page = G_EVENT;
    std::memcpy(b->host_of, c.host, sizeof b->host_of);
    b->sites = std::move(c.sites);
    const size_t bytes = 16 + a.w.size() * 4;
    u8 *mem;
    {
        const std::lock_guard held(pool_lock);
        mem = code_alloc(bytes, alloc);
    }
    if (!mem) return nullptr;
    b->allocation = mem;
    b->allocation_bytes = static_cast<u32>(bytes);
    b->code = mem + 16;
    b->code_bytes = static_cast<u32>(a.w.size() * 4);
    const u64 header[2] = {ea, reinterpret_cast<u64>(b.get())};
    std::memcpy(mem, header, 16);
    std::memcpy(b->code, a.w.data(), b->code_bytes);
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_READ_EXEC, alloc->user_data);
    else __builtin___clear_cache(reinterpret_cast<char *>(mem), reinterpret_cast<char *>(mem + bytes));
    b->rec.entry = b->code;
    return b;
}

void release(native_block &) {
    // Code is not reused yet (a free list per size is the next step); the record goes with its
    // CI block.
}

} // namespace PPC::jit
