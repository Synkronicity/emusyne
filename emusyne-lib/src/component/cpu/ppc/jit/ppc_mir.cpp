// The PowerPC JIT's MIR tier (X360_PPC_MIR_TIER.md, the notes): a trace through MIR, made into the
// same native_block the direct emitter makes (ppc_jit.cpp compile_pass), so the engine enters,
// leaves, faults and frees it the same way. Its first cut covers the integer instructions (ALU,
// compares, rotates and shifts, the CR's logic, LR/CTR/XER moves), loads and stores, and branches,
// as the direct tier does them; native code ends before anything else, as the direct tier's does
// where it has no emitter.
//
// The contracts it keeps (X360_PPC_JIT_DESIGN.md):
// - A preserve-none JRET function on the pinned registers, as MIR globals: x20 the CPU, x21 the
//   window (the CI's cell on entry), x22 the run state, x23 the aperture (kept for the CI's handlers),
//   and on the fixed clock x15 the budget. x30, the loop's return, is one MIR cannot tie: MIR keeps
//   it in its frame where the body calls, and every exit to the loop JRETs (MIR's epilogue first)
//   to the shared `ret` stub (ret_stub()).
// - Its one guard store at the entry, in a prologue before MIR's code (a fixed place), the guard
//   fault's handler resuming at the unwind stub as for the direct tier's code; free running, a
//   loop's back edge stores 8 bytes into the page (a MIR_FAULT_STORE), with its site.
// - A fault site per access: a MIR_USE code marker naming the guest registers dirty there, whose
//   final locations (host registers, or constants) the marker callback reports; the access carries
//   the marker too, for its host offset. MIR_USE_ASYNC_MEMORY before it keeps every store to the
//   machine's state done before the access (DSE and GVN stop there).
// - A stack frame is MIR's to make (spills, callee-saved registers): a guard fault resumes at the
//   unwind stub, which takes sp and x30 back to the chain's entry's (jit::entry_stub kept them in
//   the run state); a fault at an access leaves by longjmp. A site's register in a frame slot is
//   declined (its recipe reads host registers and constants only).
// - Guest GPRs are MIR variables: each offered from memory at the entry (MIR drops the loads it
//   does not need), written back at every exit where dirty. CR, XER, LR and CTR live in memory as
//   in the direct tier; a bc on a field the trace compared branches on the compare's own operands.
//
// The semantics are the interpreter's (ppc_ops.cpp), instruction for instruction, as the direct
// tier's are.
#include "ppc_jit.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <mutex>
#include <unordered_map>
#include <string>
#include <string_view>
#include <vector>

#include "component/cpu/ppc/ppc.h"
#include "helpers/jit_guards.h"
#include "helpers/report_unmodelled.h"
#include "helpers/mir_code_allocator.h"
#include "vendor/mir/mir.h"
#include "vendor/mir/mir-gen.h"

namespace PPC::jit {

int mir_tier_mode() {
    static const int mode = [] {
        const char *v = std::getenv("XBOX360_JIT_MIR");
        if (!v || !*v || *v == '0') return 0;
        return std::string_view(v) == "only" ? 2 : 1;
    }();
    return mode;
}

namespace {

// MIR's errors (a form it does not accept): the compile is declined, the context remade.
struct mir_refused : std::runtime_error {
    using std::runtime_error::runtime_error;
};
__attribute__((noreturn)) void on_mir_error(MIR_error_type_t, const char *format, ...) {
    char text[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    throw mir_refused(text);
}

// Each compiling thread's MIR context, made once and remade every RECYCLE compiles: MIR keeps each
// function's code in its own pages until the context ends (the code run is our copy in the pool).
constexpr u32 RECYCLE = 256;
struct mir_thread {
    MIR_context_t ctx{};
    u32 compiles{};
    // The context's native seam thunks (calls into C go through them) -> their copies in the
    // pool (jit::pool_keep), which the code calls: MIR's go with the context's code.
    std::unordered_map<void *, void *> seams;
    ~mir_thread() { drop(); }
    // After MIR's error the context may hold an unfinished module, and finishing it could raise
    // again: it is let go (leaked) instead. Its errors are forms this frontend did not foresee.
    void abandon() {
        ctx = nullptr;
        compiles = 0;
        seams.clear();
    }
    void drop() {
        if (!ctx) return;
        MIR_gen_finish(ctx);
        MIR_finish(ctx);
        ctx = nullptr;
        seams.clear();
    }
    MIR_context_t get() {
        if (ctx && compiles >= RECYCLE) drop();
        if (!ctx) {
            ctx = MIR_init2(nullptr, jsm::mir_code::allocator());
            MIR_set_error_func(ctx, on_mir_error);
            MIR_gen_init(ctx);
            MIR_gen_set_optimize_level(ctx, 2);
            compiles = 0;
        }
        ++compiles;
        return ctx;
    }
};
thread_local mir_thread tls_mir;

inline u32 f_rd(u32 op) { return (op >> 21) & 31; }
inline u32 f_ra(u32 op) { return (op >> 16) & 31; }
inline u32 f_rb(u32 op) { return (op >> 11) & 31; }
inline i64 f_simm(u32 op) { return static_cast<i16>(op & 0xffff); }
inline u64 f_uimm(u32 op) { return op & 0xffff; }
inline u64 mask64(u32 mb, u32 me) {
    const u64 from_mb = ~0ull >> mb;
    const u64 to_me = ~0ull << (63 - me);
    return mb <= me ? (from_mb & to_me) : (from_mb | to_me);
}

// A site's recipe (MIR_USE) and its access, as the marker callback reports them.
struct recipe_seen {
    u64 id;
    size_t offset;
    std::vector<MIR_op_t> where; // each dirty register's final location, in the order named
};
struct access_seen {
    u64 id;
    size_t offset;
};
struct seen {
    std::vector<recipe_seen> recipes;
    std::vector<access_seen> accesses;
};
void on_marker(void *data, uint64_t id, size_t offset, MIR_reg_t, MIR_insn_t insn) {
    auto *s = static_cast<seen *>(data);
    if (!insn) return;
    if (insn->code == MIR_USE) {
        const MIR_op_t &tag = insn->ops[0];
        const bool recipe = insn->nops >= 2 && ((tag.mode == MIR_OP_UINT && tag.u.u == MIR_USE_CODE_MARKER) ||
                                                (tag.mode == MIR_OP_INT && static_cast<u64>(tag.u.i) == MIR_USE_CODE_MARKER));
        if (!recipe) return;
        recipe_seen r{id, offset, {}};
        for (size_t n = 2; n < insn->nops; ++n) r.where.push_back(insn->ops[n]);
        s->recipes.push_back(std::move(r));
        return;
    }
    s->accesses.push_back({id, offset});
}
void on_fault_store(void *, size_t, size_t, MIR_insn_t) {}

// A site as the frontend planned it: its id (the marker), where it is, and the registers dirty there
// in the order the recipe names them.
struct planned_site {
    u16 instruction, segment;
    u32 dirty;
    std::vector<u32> order;
};

struct front {
    const layout &L;
    const bool sf, free, guarded, dry;
    MIR_context_t ctx{};
    MIR_item_t f{};
    MIR_func_t fn{};
    MIR_reg_t cpu{}, win{}, rs{}, bud{}, ap{};
    MIR_reg_t g[32]{};
    // Prototypes for calls into C: protos[n] takes n 64-bit integers and returns one.
    MIR_item_t protos[5]{};
    u32 dirty{}, written{}, head_dirty{};
    // The FPRs as double variables (where the trace has FP: fp_vars), dirty and written as the GPRs;
    // uses_fp once an FP instruction is emitted (the block's guard then G_FP: page).
    MIR_reg_t fr[32]{};
    u32 fdirty{}, fwritten{};
    bool fp_vars{}, uses_fp{};
    guard page = G_EVENT;
    u32 temps{};
    // The trace being compiled, as compile_pass keeps it.
    u32 seg{};
    bool has_follow{}, loop_back{}, went_round{};
    u64 follow_ea{}, trace_start{};
    MIR_label_t head{};
    // The charges, known from the dry pass: each segment's instruction count.
    std::vector<u32> counts;
    std::vector<planned_site> sites;
    // The last compare made into each CR field on this path (a bc on it branches on its operands).
    struct compared {
        bool valid{}, sign{};
        MIR_op_t x{}, y{};
    } cmp[8];
    u64 cia{};
    // Why the compile ended where it did (the census's ends-before).
    u32 ended_at{};
    // Hard links (rule 6, as the direct tier's, the SH4 MIR tier's way): a static exit from the
    // first segment to a block in its page loads its link word, which the engine fills with the
    // target's native entry (jit::link); until then, 0, the exit goes through the dispatch.
    bool link_ok{};
    u64 *link_words{};
    u32 link_cap{}, first_physical{};
    std::vector<native_block::link> links;

    front(const layout &l, bool mode64, bool free_layout, bool guard, bool dry_pass)
        : L(l), sf(mode64), free(free_layout), guarded(guard), dry(dry_pass) {}

    // ---- MIR building ----
    MIR_op_t R(MIR_reg_t r) { return MIR_new_reg_op(ctx, r); }
    MIR_op_t K(i64 v) { return MIR_new_int_op(ctx, v); }
    MIR_op_t KU(u64 v) { return MIR_new_uint_op(ctx, v); }
    MIR_op_t M(MIR_type_t t, i64 disp, MIR_reg_t base) { return MIR_new_mem_op(ctx, t, disp, base, 0, 1); }
    MIR_reg_t T() {
        char name[16];
        std::snprintf(name, sizeof name, "t%u", temps++);
        return MIR_new_func_reg(ctx, fn, MIR_T_I64, name);
    }
    MIR_reg_t DT() {
        char name[16];
        std::snprintf(name, sizeof name, "d%u", temps++);
        return MIR_new_func_reg(ctx, fn, MIR_T_D, name);
    }
    MIR_reg_t dop2(MIR_insn_code_t c, MIR_op_t b) {
        const MIR_reg_t t = DT();
        I2(c, R(t), b);
        return t;
    }
    MIR_reg_t dop3(MIR_insn_code_t c, MIR_op_t b, MIR_op_t d) {
        const MIR_reg_t t = DT();
        I3(c, R(t), b, d);
        return t;
    }
    // A double constant from its bits (mov + fmov): MIR keeps a double immediate as a data item in
    // the module, which goes when the module is removed (the code is our copy; it would read it).
    MIR_op_t KD(double v) { return R(dop2(MIR_I2DB, KU(std::bit_cast<u64>(v)))); }
    MIR_reg_t op2f(MIR_insn_code_t c, MIR_op_t b) {
        char name[16];
        std::snprintf(name, sizeof name, "s%u", temps++);
        const MIR_reg_t t = MIR_new_func_reg(ctx, fn, MIR_T_F, name);
        I2(c, R(t), b);
        return t;
    }
    void fwr(u32 r, MIR_op_t v) {
        I2(MIR_DMOV, R(fr[r]), v);
        fdirty |= 1u << r;
        fwritten |= 1u << r;
    }
    void put(MIR_insn_t i) { MIR_append_insn(ctx, f, i); }
    void I2(MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) { put(MIR_new_insn(ctx, c, a, b)); }
    void I3(MIR_insn_code_t c, MIR_op_t a, MIR_op_t b, MIR_op_t d) { put(MIR_new_insn(ctx, c, a, b, d)); }
    MIR_reg_t op2(MIR_insn_code_t c, MIR_op_t b) {
        const MIR_reg_t t = T();
        I2(c, R(t), b);
        return t;
    }
    MIR_reg_t op3(MIR_insn_code_t c, MIR_op_t b, MIR_op_t d) {
        const MIR_reg_t t = T();
        I3(c, R(t), b, d);
        return t;
    }
    MIR_reg_t notv(MIR_op_t x) { return op3(MIR_XOR, x, K(-1)); }
    MIR_reg_t ld(MIR_type_t t, i64 disp, MIR_reg_t base) { return op2(MIR_MOV, M(t, disp, base)); }
    void st(MIR_type_t t, i64 disp, MIR_reg_t base, MIR_op_t v) { I2(MIR_MOV, M(t, disp, base), v); }
    // A call into C (AAPCS: x19-x28 kept, so the pinned registers are), its result. On the fixed
    // clock the budget to the run state over it and back (x15 is caller-saved; a helper may charge
    // it). The guest registers stay in their variables (MIR keeps them across the call, in
    // callee-saved registers or its frame); a helper that reads or writes them is given them in
    // memory by the caller (write_back) and its results read back.
    MIR_reg_t call(const void *fn_address, std::initializer_list<MIR_op_t> args) {
        const MIR_reg_t res = T();
        const MIR_reg_t addr = op2(MIR_MOV, KU(reinterpret_cast<u64>(fn_address)));
        if (!free) st(MIR_T_I64, L.rs_budget, rs, R(bud));
        std::vector<MIR_op_t> ops{MIR_new_ref_op(ctx, protos[args.size()]), R(addr), R(res)};
        ops.insert(ops.end(), args.begin(), args.end());
        put(MIR_new_insn_arr(ctx, MIR_CALL, ops.size(), ops.data()));
        if (!free) I2(MIR_MOV, R(bud), M(MIR_T_I64, L.rs_budget, rs));
        return res;
    }
    MIR_label_t label() { return MIR_new_label(ctx); }
    void bind(MIR_label_t l) { put(l); }
    void jmp(MIR_label_t l) { put(MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, l))); }
    void br3(MIR_insn_code_t c, MIR_label_t l, MIR_op_t a, MIR_op_t b) { put(MIR_new_insn(ctx, c, MIR_new_label_op(ctx, l), a, b)); }
    void br2(MIR_insn_code_t c, MIR_label_t l, MIR_op_t a) { put(MIR_new_insn(ctx, c, MIR_new_label_op(ctx, l), a)); }

    // ---- Guest state ----
    MIR_reg_t rd_(u32 r) { return g[r]; }
    void wr(u32 r, MIR_op_t v) {
        I2(MIR_MOV, R(g[r]), v);
        dirty |= 1u << r;
        written |= 1u << r;
    }
    MIR_op_t mode_word(MIR_reg_t v) { return sf ? R(v) : R(op2(MIR_EXT32, R(v))); }
    MIR_reg_t zext32(MIR_op_t v) { return op2(MIR_UEXT32, v); }
    MIR_reg_t sext32(MIR_op_t v) { return op2(MIR_EXT32, v); }

    void write_back() {
        for (u32 r = 0; r < 32; ++r)
            if (dirty >> r & 1) st(MIR_T_I64, L.gpr + 8 * r, cpu, R(g[r]));
        for (u32 r = 0; r < 32; ++r)
            if (fdirty >> r & 1) I2(MIR_DMOV, M(MIR_T_D, L.fpr + 8 * r, cpu), R(fr[r]));
    }
    // Out to the run loop at the `ret` stub (x30 the loop's): the budget back to the run state first.
    void leave() {
        if (!free) st(MIR_T_I64, L.rs_budget, rs, R(bud));
        const MIR_reg_t stub = op2(MIR_MOV, KU(reinterpret_cast<u64>(ret_stub())));
        put(MIR_new_insn(ctx, MIR_JRET, R(stub)));
    }
    // Out mid-segment: its charge back for the instruction at `index` and all after it (exact).
    void refund(u32 index) {
        if (free || seg >= counts.size() || counts[seg] <= index) return;
        I3(MIR_ADD, R(bud), R(bud), K(counts[seg] - index));
    }
    void leave_with(u8 exit, u64 pc) {
        st(MIR_T_I64, L.pc, cpu, KU(pc));
        st(MIR_T_U8, L.rs_exit, rs, K(exit));
        leave();
    }
    // The CI's dispatch: the aperture's slot for the pc (its low word), P's [P-16] into x21 and its
    // [P-8] the code to go on at.
    // The aperture is x23's (pinned, as for the direct tier).
    void dispatch_tail(MIR_op_t low_word) {
        if (!free) st(MIR_T_I64, L.rs_budget, rs, R(bud));
        const MIR_reg_t lw = op2(MIR_MOV, low_word);
        const MIR_reg_t p = op2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, ap, lw, 2));
        I2(MIR_MOV, R(win), M(MIR_T_I64, -16, p));
        const MIR_reg_t code = ld(MIR_T_I64, -8, p);
        put(MIR_new_insn(ctx, MIR_JRET, R(code)));
    }
    void dispatch(u64 target) {
        st(MIR_T_I64, L.pc, cpu, KU(target));
        // Linked: on into the target's native entry, the budget live in x15 and x21 the window it
        // shares (a target in the first segment's page runs in this context).
        if (link_ok && seg == 0 && (target >> 12) == (trace_start >> 12) && links.size() < link_cap) {
            const u32 k = static_cast<u32>(links.size());
            links.push_back({k, target, (first_physical & ~0xfffu) | static_cast<u32>(target & 0xfff)});
            const MIR_reg_t word = op2(MIR_MOV, KU(reinterpret_cast<u64>(link_words + k)));
            const MIR_reg_t to = ld(MIR_T_I64, 0, word);
            const MIR_label_t unlinked = label();
            br3(MIR_BEQ, unlinked, R(to), K(0));
            put(MIR_new_insn(ctx, MIR_JRET, R(to)));
            bind(unlinked);
        }
        dispatch_tail(KU(target & 0xffffffffull));
    }
    // To a pc in a register; above 4 GB (64-bit mode), out to the loop (exit_pc64).
    void dispatch_reg(MIR_reg_t pc, bool check64) {
        st(MIR_T_I64, L.pc, cpu, R(pc));
        if (check64) {
            const MIR_label_t ok = label();
            const MIR_reg_t hi = op3(MIR_URSH, R(pc), K(32));
            br3(MIR_BEQ, ok, R(hi), K(0));
            st(MIR_T_U8, L.rs_exit, rs, K(L.exit_pc64));
            leave();
            bind(ok);
        }
        dispatch_tail(R(zext32(R(pc))));
    }

    // ---- The condition register ----
    // A field from a compare of x with y: LT GT EQ, then XER[SO].
    void set_field(u32 field, MIR_op_t x, MIR_op_t y, bool sign) {
        // Copies: a guest register named here may be written before the bc that branches on them.
        if (x.mode == MIR_OP_REG) x = R(op2(MIR_MOV, x));
        if (y.mode == MIR_OP_REG) y = R(op2(MIR_MOV, y));
        const MIR_reg_t lt = op3(sign ? MIR_LT : MIR_ULT, x, y);
        const MIR_reg_t gt = op3(sign ? MIR_GT : MIR_UGT, x, y);
        const MIR_reg_t eq = op3(MIR_EQ, x, y);
        const MIR_reg_t so = op3(MIR_URSH, R(ld(MIR_T_U32, L.xer, cpu)), K(31));
        MIR_reg_t v = op3(MIR_LSH, R(lt), K(3));
        v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(gt), K(2))));
        v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(eq), K(1))));
        v = op3(MIR_OR, R(v), R(so));
        st(MIR_T_U8, L.crf + field, cpu, R(v));
        cmp[field] = {true, sign, x, y};
    }
    // Rc=1: CR0 from the result, in the mode's width.
    void record(MIR_reg_t v) { set_field(0, mode_word(v), K(0), true); }
    MIR_reg_t cr_bit(u32 bit) {
        const MIR_reg_t b = ld(MIR_T_U8, L.crf + (bit >> 2), cpu);
        return op3(MIR_AND, R(op3(MIR_URSH, R(b), K(3 - (bit & 3)))), K(1));
    }
    void set_cr_bit(u32 bit, MIR_reg_t v) {
        const u32 field = bit >> 2, m = 1u << (3 - (bit & 3));
        const MIR_reg_t b = ld(MIR_T_U8, L.crf + field, cpu);
        const MIR_reg_t kept = op3(MIR_AND, R(b), K(~m & 0xf));
        st(MIR_T_U8, L.crf + field, cpu, R(op3(MIR_OR, R(kept), R(op3(MIR_LSH, R(v), K(3 - (bit & 3)))))));
        cmp[field].valid = false;
    }
    // XER[CA] from a 0/1 value.
    void set_ca(MIR_reg_t bit) {
        const MIR_reg_t x = ld(MIR_T_U32, L.xer, cpu);
        const MIR_reg_t kept = op3(MIR_AND, R(x), K(~(1ll << 29) & 0xffffffffll));
        st(MIR_T_U32, L.xer, cpu, R(op3(MIR_OR, R(kept), R(op3(MIR_LSH, R(bit), K(29))))));
    }
    MIR_reg_t get_ca() { return op3(MIR_AND, R(op3(MIR_URSH, R(ld(MIR_T_U32, L.xer, cpu)), K(29))), K(1)); }

    // a + b + carry_in, the carry out of the mode's width (add3).
    MIR_reg_t add3(MIR_op_t a, MIR_op_t b, MIR_op_t cin, MIR_reg_t *carry) {
        const MIR_reg_t ab = op3(MIR_ADD, a, b);
        const MIR_reg_t r = op3(MIR_ADD, R(ab), cin);
        if (carry) {
            if (sf) {
                // Carry out of 64 bits: a+b wrapped, or (a+b)+cin wrapped.
                const MIR_reg_t c1 = op3(MIR_ULT, R(ab), a);
                const MIR_reg_t c2 = op3(MIR_ULT, R(r), R(ab));
                *carry = op3(MIR_OR, R(c1), R(c2));
            } else {
                const MIR_reg_t low = op3(MIR_ADD, R(op3(MIR_ADD, R(zext32(a)), R(zext32(b)))), cin);
                *carry = op3(MIR_AND, R(op3(MIR_URSH, R(low), K(32))), K(1));
            }
        }
        return r;
    }
    // x rotated left by n (0-63, a constant or a register's low six bits).
    MIR_reg_t rotl64(MIR_reg_t x, MIR_op_t n) {
        if (n.mode == MIR_OP_INT) {
            const i64 k = n.u.i & 63;
            if (!k) return op2(MIR_MOV, R(x));
            return op3(MIR_OR, R(op3(MIR_LSH, R(x), K(k))), R(op3(MIR_URSH, R(x), K(64 - k))));
        }
        const MIR_reg_t s = op3(MIR_AND, n, K(63));
        const MIR_reg_t back = op3(MIR_AND, R(op2(MIR_NEG, R(s))), K(63));
        return op3(MIR_OR, R(op3(MIR_LSH, R(x), R(s))), R(op3(MIR_URSH, R(x), R(back))));
    }
    // The 32-bit rotates: the low word doubled, rotated.
    MIR_reg_t rotl32(MIR_reg_t x, MIR_op_t n) {
        const MIR_reg_t low = zext32(R(x));
        const MIR_reg_t d = op3(MIR_OR, R(low), R(op3(MIR_LSH, R(low), K(32))));
        if (n.mode == MIR_OP_INT) return rotl64(d, K(n.u.i & 31));
        return rotl64(d, R(op3(MIR_AND, n, K(31))));
    }

    // ---- Fault sites ----
    // Before an access: every store to the machine's state done (MIR's DSE and GVN stop here), and
    // the recipe naming each dirty guest register; the access carries the same id. Everything the
    // access needs (its address, a store's value) is made before the recipe, and after the access
    // keep_alive names the same registers again: they stay where the recipe found them through the
    // access (else MIR may give their registers to the address or the value where they are not
    // read again, and a fault there writes those back). The two must agree (compile_trace_mir).
    static constexpr u64 AFTER = 1ull << 32;
    void keep_alive(u32 id) {
        std::vector<MIR_op_t> ops{KU(MIR_USE_CODE_MARKER), KU(id + AFTER)};
        for (const u32 r : sites[id].order) ops.push_back(R(key_var(r)));
        put(MIR_new_insn_arr(ctx, MIR_USE, ops.size(), ops.data()));
    }
    // A site's key: a GPR (0-31) or an FPR (FKEY + r, the site's vkey numbering).
    static constexpr u32 FKEY = 128;
    MIR_reg_t key_var(u32 k) const { return k >= FKEY ? fr[k - FKEY] : g[k]; }
    u32 site(u32 instruction) {
        const u32 id = static_cast<u32>(sites.size());
        planned_site s{static_cast<u16>(instruction), static_cast<u16>(seg), dirty, {}};
        std::vector<MIR_op_t> ops{KU(MIR_USE_ASYNC_MEMORY)};
        put(MIR_new_insn_arr(ctx, MIR_USE, ops.size(), ops.data()));
        ops = {KU(MIR_USE_CODE_MARKER), KU(id)};
        for (u32 r = 0; r < 32; ++r)
            if (dirty >> r & 1) ops.push_back(R(g[r])), s.order.push_back(r);
        for (u32 r = 0; r < 32; ++r)
            if (fdirty >> r & 1) ops.push_back(R(fr[r])), s.order.push_back(FKEY + r);
        put(MIR_new_insn_arr(ctx, MIR_USE, ops.size(), ops.data()));
        sites.push_back(std::move(s));
        return id;
    }
    MIR_op_t marked(MIR_op_t m, u32 id) {
        m.u.mem.code_marker = id + 1;
        return m;
    }

    enum class result { done, end_before, end_after, follow };
    result emit(u32 op, u32 index);
    result emit_access(u32 op, const access_desc &k, u32 index);
    result emit_io(u32 op, u32 index);
    result emit_reservation(u32 op, std::string_view name, u32 index);
    result emit_fp(u32 op, std::string_view name, u32 index);
    // Rc=1 on an FP instruction: CR1 from FPSCR[FX FEX VX OX].
    void fp_record(u32 op) {
        if (!(op & 1)) return;
        st(MIR_T_U8, L.crf + 1, cpu, R(op3(MIR_URSH, R(ld(MIR_T_U32, L.fpscr, cpu)), K(28))));
        cmp[1].valid = false;
    }
    // An address's window offset: 32-bit mode, the low word; 64-bit mode, the address below 4 GB,
    // above it the window's never-mapped upper half (its start: the access faults as one above 4 GB).
    MIR_reg_t window_offset(MIR_reg_t ea) {
        if (!sf) return zext32(R(ea));
        const MIR_reg_t nz = op3(MIR_NE, R(op3(MIR_URSH, R(ea), K(32))), K(0));
        const MIR_reg_t keep = op3(MIR_AND, R(ea), R(op3(MIR_SUB, R(nz), K(1))));
        return op3(MIR_OR, R(keep), R(op3(MIR_LSH, R(nz), K(32))));
    }
    result emit_branch(u32 op, std::string_view name);
    void back_edge();
};

// A device's access (the CI's I/O cell, the direct tier's machine path): the layout's io_access
// helper, called with the guest registers in memory (all written back first); rD of a load and an
// update form's rA read back from there. Where it does not complete, out at the instruction for
// the interpreter (it and everything after it refunded).
front::result front::emit_io(u32 op, u32 index) {
    static const bool no_call = std::getenv("XBOX360_JIT_NO_IO_CALL") != nullptr;
    access_desc k;
    if (no_call || !L.io_access || !describe_access(op, k)) return result::end_before;
    const u32 rd = f_rd(op), ra = f_ra(op);
    write_back();
    dirty = 0;
    const MIR_reg_t ok = call(L.io_access, {R(cpu), R(rs), KU(io_shape(op, k, sf))});
    const MIR_label_t completed = label();
    br3(MIR_BNES, completed, R(ok), K(0)); // a u32: x0's upper half is not the helper's
    refund(index);
    leave_with(L.exit_interp, cia);
    bind(completed);
    if (!k.store) I2(MIR_MOV, R(g[rd]), M(MIR_T_I64, L.gpr + 8 * rd, cpu));
    if (k.update) I2(MIR_MOV, R(g[ra]), M(MIR_T_I64, L.gpr + 8 * ra, cpu));
    return result::done;
}

// The reservation (ppc_ops.cpp's reserve_load and store_conditional, the direct tier's): the
// load-and-reserve records the address (in the mode's width) and the value; the store-conditional,
// where its thread holds the reservation on that address, swaps the value read for its own if
// memory still holds it (one casal on the window, a site of its own: a fault there leaves the
// reservation as it was, for the interpreter's run of the instruction). CR0: EQ where stored, SO.
front::result front::emit_reservation(u32 op, std::string_view name, u32 index) {
    const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
    const bool dword = name == "ldarx" || name == "stdcx."; // (not the second letter: stdcx.'s is a 't')
    const MIR_type_t type = dword ? MIR_T_I64 : MIR_T_U32;
    const MIR_insn_code_t swap = dword ? MIR_BSWAP64 : MIR_BSWAP32;
    const MIR_reg_t ea = ra == 0 ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb]));
    const MIR_reg_t off = window_offset(ea);
    const MIR_reg_t key = sf ? ea : off;
    if (name[0] == 'l') {
        const u32 id = site(index);
        MIR_reg_t v = op2(MIR_MOV, marked(MIR_new_mem_op(ctx, type, 0, win, off, 1), id));
        keep_alive(id);
        v = op2(swap, R(v));
        wr(rd, R(v));
        st(MIR_T_I64, L.reserve_ea, cpu, R(key));
        st(MIR_T_I64, L.reserve_value, cpu, R(v));
        st(MIR_T_U8, L.reserved, cpu, K(1));
        return result::done;
    }
    const MIR_reg_t stored = op2(MIR_MOV, K(0));
    const MIR_label_t fail = label(), done = label();
    br3(MIR_BEQ, fail, R(ld(MIR_T_U8, L.reserved, cpu)), K(0));
    br3(MIR_BNE, fail, R(ld(MIR_T_I64, L.reserve_ea, cpu)), R(key));
    {
        const MIR_reg_t expected = op2(swap, R(ld(MIR_T_I64, L.reserve_value, cpu)));
        const MIR_reg_t value = op2(swap, R(g[rd]));
        const MIR_reg_t at = op3(MIR_ADD, R(win), R(off));
        const MIR_reg_t old = T();
        const u32 id = site(index);
        put(MIR_new_insn(ctx, dword ? MIR_CASAL : MIR_CASALS, R(old), R(expected), R(value), marked(M(type, 0, at), id)));
        keep_alive(id);
        I3(MIR_EQ, R(stored), R(old), R(expected));
        jmp(done);
    }
    bind(fail);
    I2(MIR_MOV, R(stored), K(0));
    bind(done);
    st(MIR_T_U8, L.reserved, cpu, K(0));
    const MIR_reg_t so = op3(MIR_URSH, R(ld(MIR_T_U32, L.xer, cpu)), K(31));
    st(MIR_T_U8, L.crf, cpu, R(op3(MIR_OR, R(op3(MIR_LSH, R(stored), K(1))), R(so))));
    cmp[0].valid = false;
    return result::done;
}

front::result front::emit_access(u32 op, const access_desc &k, u32 index) {
    const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
    const bool zero = !k.update && ra == 0;
    MIR_reg_t ea;
    if (k.indexed) ea = zero ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb]));
    else {
        const i64 d = k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
        ea = zero ? op2(MIR_MOV, K(d)) : op3(MIR_ADD, R(g[ra]), K(d));
    }
    const MIR_reg_t off = window_offset(ea);
    const MIR_type_t type = k.size == 1 ? MIR_T_U8 : k.size == 2 ? MIR_T_U16 : k.size == 4 ? MIR_T_U32 : MIR_T_I64;
    const MIR_insn_code_t swap = k.size == 2 ? MIR_BSWAP16 : k.size == 4 ? MIR_BSWAP32 : MIR_BSWAP64;
    // A store's value, made before the site (see site()).
    MIR_op_t stored{};
    if (k.store) {
        stored = R(g[rd]);
        if (k.size > 1 && !k.rev) stored = R(op2(swap, stored));
    }
    const u32 id = site(index);
    const MIR_op_t at = marked(MIR_new_mem_op(ctx, type, 0, win, off, 1), id);
    if (k.store) {
        I2(MIR_MOV, at, stored);
        keep_alive(id);
    } else {
        MIR_reg_t v = op2(MIR_MOV, at);
        keep_alive(id);
        if (k.size > 1 && !k.rev) v = op2(swap, R(v));
        if (k.sign && k.size == 2) v = op2(MIR_EXT16, R(v));
        if (k.sign && k.size == 4) v = op2(MIR_EXT32, R(v));
        wr(rd, R(v));
    }
    // Rule 4: an update form's base written after the access.
    if (k.update) wr(ra, R(ea));
    return result::done;
}

// A branch back to the trace's start: the first segment's charge (out at the start where it is
// spent), or free running the guard, 8 bytes into the page, with its site; then round to the head,
// the registers still in their variables (the head's dirty set is the loop's written).
void front::back_edge() {
    went_round = true;
    if (free) {
        const MIR_reg_t zero = op2(MIR_MOV, K(0));
        const u32 id = site(0);
        const MIR_label_t land = label();
        put(MIR_new_insn(ctx, MIR_FAULT_STORE, MIR_new_label_op(ctx, land),
                         marked(M(MIR_T_I64, 4096 * (1 + page) + 8, rs), id), R(zero)));
        keep_alive(id);
        const MIR_label_t go = label();
        jmp(go);
        bind(land);
        write_back();
        leave_with(L.exit_budget, trace_start); // never taken: the handler resumes at the stub
        bind(go);
        jmp(head);
        return;
    }
    const i64 n0 = counts.empty() ? 0 : counts[0];
    I3(MIR_SUB, R(bud), R(bud), K(n0));
    const MIR_label_t ok = label();
    br3(MIR_BGE, ok, R(bud), K(0));
    I3(MIR_ADD, R(bud), R(bud), K(n0));
    write_back();
    leave_with(L.exit_budget, trace_start);
    bind(ok);
    jmp(head);
}

front::result front::emit_branch(u32 op, std::string_view name) {
    const bool lk = op & 1, aa = op & 2;
    const auto next_address = [&](u64 x) { return sf ? x : (x & 0xffffffffull); };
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
    const bool back = loop_back && !has_follow && !lk &&
                      (((kind == 0 || kind == 3) && target == trace_start) || (kind == 1 && (bo & 0x14) == 0x14));
    if (has_follow) {
        const bool ok = kind == 3 ? follow_ea == target
                        : kind == 0 ? !lk && (follow_ea == target || follow_ea == next)
                        : kind == 1 ? !lk && (bo & 0x14) == 0x14
                                    : false;
        if (!ok) return result::end_before;
    }
    if (kind == 3) {
        if (lk) st(MIR_T_I64, L.lr, cpu, KU(next));
        if (back) {
            back_edge();
            return result::end_after;
        }
        if (has_follow) return result::follow;
        write_back();
        dispatch(target);
        return result::end_after;
    }
    const bool use_ctr = kind != 2 && !(bo & 4);
    const bool cond_always = bo & 0x10, cond_set = bo & 8;
    // The dynamic target first (bclr reads LR before LK writes it).
    MIR_reg_t dyn{};
    if (kind == 1 || kind == 2) {
        dyn = op3(MIR_AND, R(ld(MIR_T_I64, kind == 1 ? L.lr : L.ctr, cpu)), K(~3ll));
        if (!sf) dyn = zext32(R(dyn));
    }
    // Taken: a compare-and-branch on the field's last compare where the trace made it (LT, GT, EQ),
    // else a 0/1 value from CTR and the CR bit.
    const compared &cf = cmp[bi >> 2];
    const bool fused = kind == 0 && !cond_always && !use_ctr && cf.valid && (bi & 3) != 3;
    MIR_reg_t taken{};
    if (!fused && (use_ctr || !cond_always)) {
        MIR_reg_t ctr_ok{}, cond_ok{};
        if (use_ctr) {
            const MIR_reg_t ctr = op3(MIR_SUB, R(ld(MIR_T_I64, L.ctr, cpu)), K(1));
            st(MIR_T_I64, L.ctr, cpu, R(ctr));
            const MIR_reg_t tested = sf ? ctr : zext32(R(ctr));
            ctr_ok = op3((bo & 2) ? MIR_EQ : MIR_NE, R(tested), K(0));
        }
        if (!cond_always) {
            cond_ok = cr_bit(bi);
            if (!cond_set) cond_ok = op3(MIR_XOR, R(cond_ok), K(1));
        }
        taken = ctr_ok && cond_ok ? op3(MIR_AND, R(ctr_ok), R(cond_ok)) : ctr_ok ? ctr_ok : cond_ok;
    }
    if (lk) st(MIR_T_I64, L.lr, cpu, KU(next));
    // A branch to `l` when the branch is (or is not) taken.
    const auto branch_if = [&](bool want, MIR_label_t l) {
        if (fused) {
            const u32 b = bi & 3;
            bool yes = cond_set == want; // branch where the bit is set
            MIR_insn_code_t c;
            if (b == 0) c = yes ? (cf.sign ? MIR_BLT : MIR_UBLT) : (cf.sign ? MIR_BGE : MIR_UBGE);
            else if (b == 1) c = yes ? (cf.sign ? MIR_BGT : MIR_UBGT) : (cf.sign ? MIR_BLE : MIR_UBLE);
            else c = yes ? MIR_BEQ : MIR_BNE;
            br3(c, l, cf.x, cf.y);
        } else if (!taken) {
            if (want) jmp(l); // always taken
        } else {
            br2(want ? MIR_BT : MIR_BF, l, R(taken));
        }
    };
    if (back && kind == 1) {
        // Round again where LR is the start, else out to LR.
        // (back requires bo 0x14 here: always taken.)
        const MIR_label_t out = label();
        br3(MIR_BNE, out, R(dyn), KU(trace_start));
        back_edge();
        bind(out);
        write_back();
        dispatch_reg(dyn, sf);
        return result::end_after;
    }
    if (has_follow && kind == 1) {
        // A return the trace expects (bo 0x14: always taken): on where LR is that address.
        const MIR_label_t on = label();
        br3(MIR_BEQ, on, R(dyn), KU(follow_ea));
        write_back();
        dispatch_reg(dyn, sf);
        bind(on);
        return result::follow;
    }
    if (has_follow) {
        // On the side the trace follows; out on the other.
        const bool want = follow_ea == target;
        const MIR_label_t on = label();
        branch_if(want, on);
        write_back();
        dispatch(want ? next : target);
        bind(on);
        return result::follow;
    }
    if (back) {
        const MIR_label_t round = label();
        branch_if(true, round);
        write_back();
        dispatch(next);
        bind(round);
        back_edge();
        return result::end_after;
    }
    const MIR_label_t to_taken = label();
    branch_if(true, to_taken);
    write_back();
    dispatch(next);
    bind(to_taken);
    write_back();
    if (kind == 0) dispatch(target);
    else dispatch_reg(dyn, sf);
    return result::end_after;
}

// XBOX360_JIT_MIR_REFUSE=name,name...: those instructions left to the direct tier (bisecting).
// hostcall from MIR code: the machine's call (run_host_call), its cycles off the budget, the host
// at nearest around it (the chain may run in the guest's FPSCR[RN] mode), as the direct tier's.
// 1 where it ran (the PC is where it goes on), 0 where the machine has none.
u64 host_call_from_mir(core *c, u64 op, u64 cia, i64 *budget) {
    u64 fpcr = 0;
#if defined(__aarch64__)
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (fpcr & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(fpcr & ~(3ull << 22)));
#endif
    u64 cycles = 0;
    const bool ran = run_host_call(*c, static_cast<u32>(op), cia, cycles);
    if (ran) *budget -= static_cast<i64>(cycles);
#if defined(__aarch64__)
    if (fpcr & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(fpcr));
#endif
    return ran ? 1 : 0;
}

bool refused_by_name(std::string_view name) {
    static const std::string list = [] {
        const char *v = std::getenv("XBOX360_JIT_MIR_REFUSE");
        return v ? "," + std::string(v) + "," : std::string();
    }();
    return !list.empty() && list.find("," + std::string(name) + ",") != std::string::npos;
}

front::result front::emit(u32 op, u32 index) {
    const op_entry *e = PPC::decode(op);
    if (!e || !e->name) return result::end_before;
    const std::string_view name = e->name;
    if (refused_by_name(name)) return result::end_before;
    const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
    const bool rc = op & 1, oe = (op >> 10) & 1;

    if (name == "b" || name == "bc" || name == "bclr" || name == "bcctr") return emit_branch(op, name);
    if (access_desc k; describe_access(op, k)) return emit_access(op, k, index);

    // ---- Immediate arithmetic ----
    if (name == "addi" || name == "addis") {
        const i64 imm = name == "addi" ? f_simm(op) : static_cast<i64>(static_cast<u64>(f_simm(op)) << 16);
        wr(rd, ra ? R(op3(MIR_ADD, R(g[ra]), K(imm))) : K(imm));
        return result::done;
    }
    if (name == "addic" || name == "addic." || name == "subfic") {
        MIR_reg_t ca;
        const MIR_reg_t v = name == "subfic" ? add3(R(notv(R(g[ra]))), K(f_simm(op)), K(1), &ca)
                                             : add3(R(g[ra]), K(f_simm(op)), K(0), &ca);
        wr(rd, R(v));
        set_ca(ca);
        if (name == "addic.") record(v);
        return result::done;
    }
    if (name == "mulli") {
        wr(rd, R(op3(MIR_MUL, R(g[ra]), K(f_simm(op)))));
        return result::done;
    }

    // ---- XO-form adds and subtracts (OE, which sets OV and SO, stays the direct tier's) ----
    struct xo { const char *name; int a, b, cin; bool carry; }; // a: 0 rA, 1 ~rA; b: 0 rB, 1 zero, 2 ~0; cin: 0, 1, 2 CA
    static constexpr xo xos[] = {
        {"add", 0, 0, 0, false},   {"addc", 0, 0, 0, true},    {"adde", 0, 0, 2, true},
        {"addze", 0, 1, 2, true},  {"addme", 0, 2, 2, true},   {"subf", 1, 0, 1, false},
        {"subfc", 1, 0, 1, true},  {"subfe", 1, 0, 2, true},   {"subfze", 1, 1, 2, true},
        {"subfme", 1, 2, 2, true}, {"neg", 1, 1, 1, false},
    };
    for (const xo &x : xos) {
        if (name != x.name) continue;
        if (oe) return result::end_before;
        const MIR_op_t a = x.a ? R(notv(R(g[ra]))) : R(g[ra]);
        const MIR_op_t b = x.b == 0 ? R(g[rb]) : x.b == 1 ? K(0) : K(-1);
        const MIR_op_t cin = x.cin == 2 ? R(get_ca()) : K(x.cin);
        MIR_reg_t ca{};
        const MIR_reg_t v = add3(a, b, cin, x.carry ? &ca : nullptr);
        wr(rd, R(v));
        if (x.carry) set_ca(ca);
        if (rc) record(v);
        return result::done;
    }
    if (name == "mullw") {
        if (oe) return result::end_before;
        const MIR_reg_t v = op3(MIR_MUL, R(sext32(R(g[ra]))), R(sext32(R(g[rb]))));
        wr(rd, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "mulhw" || name == "mulhwu") {
        const bool s = name == "mulhw";
        const MIR_reg_t p = op3(MIR_MUL, R(s ? sext32(R(g[ra])) : zext32(R(g[ra]))), R(s ? sext32(R(g[rb])) : zext32(R(g[rb]))));
        const MIR_reg_t v = s ? sext32(R(op3(MIR_URSH, R(p), K(32)))) : op3(MIR_URSH, R(p), K(32));
        wr(rd, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "mulld") {
        if (oe) return result::end_before;
        const MIR_reg_t v = op3(MIR_MUL, R(g[ra]), R(g[rb]));
        wr(rd, R(v));
        if (rc) record(v);
        return result::done;
    }
    // The 128-bit product's high doubleword (the fork's UMULH/SMULH: umulh, smulh).
    if (name == "mulhd" || name == "mulhdu") {
        const MIR_reg_t v = op3(name == "mulhd" ? MIR_SMULH : MIR_UMULH, R(g[ra]), R(g[rb]));
        wr(rd, R(v));
        if (rc) record(v);
        return result::done;
    }
    // Leading zeros of rS's low word or doubleword into rA (the fork's CLZS/CLZ: clz).
    if (name == "cntlzw" || name == "cntlzd") {
        const MIR_reg_t v = op2(name == "cntlzw" ? MIR_CLZS : MIR_CLZ, R(g[rd]));
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "divw" || name == "divwu" || name == "divd" || name == "divdu") {
        if (oe) return result::end_before;
        const bool word = name == "divw" || name == "divwu", sign = name == "divw" || name == "divd";
        const MIR_reg_t a = word ? (sign ? sext32(R(g[ra])) : zext32(R(g[ra]))) : op2(MIR_MOV, R(g[ra]));
        const MIR_reg_t b = word ? (sign ? sext32(R(g[rb])) : zext32(R(g[rb]))) : op2(MIR_MOV, R(g[rb]));
        // Book I's undefined cases (by zero, the most negative by -1) give 0: the divisor made 1
        // there, the quotient masked.
        MIR_reg_t bad = op3(MIR_EQ, R(b), K(0));
        if (sign) {
            const i64 most_negative = word ? INT32_MIN : INT64_MIN;
            const MIR_reg_t over = op3(MIR_AND, R(op3(MIR_EQ, R(a), K(most_negative))), R(op3(MIR_EQ, R(b), K(-1))));
            bad = op3(MIR_OR, R(bad), R(over));
        }
        const MIR_reg_t safe = op3(MIR_OR, R(b), R(bad)); // 0 -> 1; -1 stays -1 but then a is not divided
        const MIR_reg_t a_safe = op3(MIR_AND, R(a), R(op3(MIR_SUB, R(bad), K(1))));
        MIR_reg_t q = op3(sign ? MIR_DIV : MIR_UDIV, R(a_safe), R(safe));
        q = op3(MIR_AND, R(q), R(op3(MIR_SUB, R(bad), K(1))));
        if (word) q = zext32(R(q));
        wr(rd, R(q));
        if (rc) record(q);
        return result::done;
    }

    // ---- Logical (results in rA, the source in rS's place) ----
    if (name == "andi." || name == "andis." || name == "ori" || name == "oris" || name == "xori" || name == "xoris") {
        const u64 imm = (name.back() == 's' || name == "andis.") ? f_uimm(op) << 16 : f_uimm(op);
        const MIR_insn_code_t c = name[0] == 'a' ? MIR_AND : name[0] == 'o' ? MIR_OR : MIR_XOR;
        const MIR_reg_t v = op3(c, R(g[rd]), KU(imm));
        wr(ra, R(v));
        if (name[0] == 'a') record(v);
        return result::done;
    }
    struct lg { const char *name; MIR_insn_code_t c; bool invert_b, invert_result; };
    static constexpr lg lgs[] = {
        {"and", MIR_AND, false, false}, {"andc", MIR_AND, true, false}, {"or", MIR_OR, false, false},
        {"orc", MIR_OR, true, false},   {"xor", MIR_XOR, false, false}, {"nand", MIR_AND, false, true},
        {"nor", MIR_OR, false, true},   {"eqv", MIR_XOR, false, true},
    };
    for (const lg &x : lgs) {
        if (name != x.name) continue;
        const MIR_op_t b = x.invert_b ? R(op3(MIR_XOR, R(g[rb]), K(-1))) : R(g[rb]);
        MIR_reg_t v = op3(x.c, R(g[rd]), b);
        if (x.invert_result) v = op3(MIR_XOR, R(v), K(-1));
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "extsb" || name == "extsh" || name == "extsw") {
        const MIR_reg_t v = op2(name == "extsb" ? MIR_EXT8 : name == "extsh" ? MIR_EXT16 : MIR_EXT32, R(g[rd]));
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }

    // ---- Compares ----
    if (name == "cmpi" || name == "cmpli" || name == "cmp" || name == "cmpl") {
        const u32 field = (op >> 23) & 7;
        const bool wide = (op >> 21) & 1, sign = name == "cmpi" || name == "cmp";
        const auto narrow = [&](MIR_reg_t v) -> MIR_op_t { return wide ? R(v) : R(sign ? sext32(R(v)) : zext32(R(v))); };
        const MIR_op_t x = narrow(g[ra]);
        const MIR_op_t y = name == "cmpi" ? K(f_simm(op)) : name == "cmpli" ? KU(f_uimm(op)) : narrow(g[rb]);
        set_field(field, x, y, sign);
        return result::done;
    }

    // ---- Rotates and shifts ----
    if (name == "rlwinm" || name == "rlwnm" || name == "rlwimi") {
        const u32 mb = (op >> 6) & 31, me = (op >> 1) & 31;
        const u64 m = mask64(mb + 32, me + 32);
        const MIR_op_t n = name == "rlwnm" ? R(g[rb]) : K((op >> 11) & 31);
        MIR_reg_t v = op3(MIR_AND, R(rotl32(g[rd], n)), KU(m));
        if (name == "rlwimi") v = op3(MIR_OR, R(v), R(op3(MIR_AND, R(g[ra]), KU(~m))));
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "rldicl" || name == "rldicr" || name == "rldic" || name == "rldimi" || name == "rldcl" || name == "rldcr") {
        const u32 sh = ((op >> 11) & 31) | ((op & 2) << 4), mb = ((op >> 6) & 31) | (op & 0x20);
        const bool by_reg = name == "rldcl" || name == "rldcr";
        const u64 m = name == "rldicl" || name == "rldcl" ? mask64(mb, 63)
                      : name == "rldicr" || name == "rldcr" ? mask64(0, mb)
                                                            : mask64(mb, 63 - sh);
        MIR_reg_t v = op3(MIR_AND, R(rotl64(g[rd], by_reg ? R(g[rb]) : K(sh))), KU(m));
        if (name == "rldimi") v = op3(MIR_OR, R(v), R(op3(MIR_AND, R(g[ra]), KU(~m))));
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "slw" || name == "srw" || name == "sld" || name == "srd") {
        const bool word = name[2] == 'w', left = name[1] == 'l';
        const MIR_reg_t n = op3(MIR_AND, R(g[rb]), K(word ? 63 : 127));
        const MIR_reg_t big = op3(MIR_UGT, R(n), K(word ? 31 : 63));
        const MIR_reg_t x = word ? zext32(R(g[rd])) : op2(MIR_MOV, R(g[rd]));
        const MIR_reg_t s = op3(MIR_AND, R(n), K(63));
        MIR_reg_t v = op3(left ? MIR_LSH : MIR_URSH, R(x), R(s));
        if (word) v = zext32(R(v));
        v = op3(MIR_AND, R(v), R(op3(MIR_SUB, R(big), K(1)))); // 0 past the width
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }
    if (name == "sraw" || name == "srawi" || name == "srad" || name == "sradi") {
        const bool word = name[3] == 'w';
        const bool imm = name.back() == 'i';
        const u32 width = word ? 32 : 64;
        // The count: srawi's sh, sradi's 6-bit sh; sraw's rB & 63, srad's rB & 127.
        MIR_op_t n;
        if (imm) n = K(word ? (op >> 11) & 31 : (((op >> 11) & 31) | ((op & 2) << 4)));
        else n = R(op3(MIR_AND, R(g[rb]), K(word ? 63 : 127)));
        const MIR_reg_t s = word ? sext32(R(g[rd])) : op2(MIR_MOV, R(g[rd]));
        // Past the width: all sign; else s >> n. One shift by min(n, width - 1) gives both.
        const MIR_reg_t big = op3(MIR_UGT, n, K(width - 1));
        const MIR_reg_t clamp = n.mode == MIR_OP_INT ? op2(MIR_MOV, K(std::min<i64>(n.u.i, width - 1)))
                                                     : op3(MIR_OR, R(op3(MIR_AND, n, R(op3(MIR_SUB, R(big), K(1))))),
                                                           R(op3(MIR_AND, K(width - 1), R(op2(MIR_NEG, R(big))))));
        const MIR_reg_t shifted = op3(MIR_RSH, R(s), R(clamp));
        const MIR_reg_t v = word ? sext32(R(shifted)) : shifted;
        // CA: negative and a one bit shifted out (all of them past the width).
        const MIR_reg_t neg = op3(MIR_LT, R(s), K(0));
        const MIR_reg_t lost_mask = op3(MIR_SUB, R(op3(MIR_LSH, K(1), R(clamp))), K(1));
        const MIR_reg_t lost = op3(MIR_NE, R(op3(MIR_AND, R(s), R(lost_mask))), K(0));
        const MIR_reg_t ca = op3(MIR_AND, R(neg), R(op3(MIR_OR, R(lost), R(big))));
        set_ca(ca);
        wr(ra, R(v));
        if (rc) record(v);
        return result::done;
    }

    // ---- The condition register ----
    struct crop { const char *name; MIR_insn_code_t c; bool invert_b, invert_result; };
    static constexpr crop crops[] = {
        {"crand", MIR_AND, false, false}, {"crandc", MIR_AND, true, false}, {"cror", MIR_OR, false, false},
        {"crorc", MIR_OR, true, false},   {"crxor", MIR_XOR, false, false}, {"crnand", MIR_AND, false, true},
        {"crnor", MIR_OR, false, true},   {"creqv", MIR_XOR, false, true},
    };
    for (const crop &x : crops) {
        if (name != x.name) continue;
        const MIR_reg_t a = cr_bit(ra);
        MIR_reg_t b = cr_bit(rb);
        if (x.invert_b) b = op3(MIR_XOR, R(b), K(1));
        MIR_reg_t v = op3(x.c, R(a), R(b));
        if (x.invert_result) v = op3(MIR_XOR, R(v), K(1));
        set_cr_bit(rd, v);
        return result::done;
    }
    if (name == "mcrf") {
        const u32 to = (op >> 23) & 7, from = (op >> 18) & 7;
        st(MIR_T_U8, L.crf + to, cpu, R(ld(MIR_T_U8, L.crf + from, cpu)));
        cmp[to] = cmp[from];
        return result::done;
    }
    if (name == "mfcr") {
        MIR_reg_t v = op2(MIR_MOV, K(0));
        for (u32 fld = 0; fld < 8; ++fld) {
            const MIR_reg_t b = op3(MIR_AND, R(ld(MIR_T_U8, L.crf + fld, cpu)), K(0xf));
            v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(b), K((7 - fld) * 4))));
        }
        wr(rd, R(v));
        return result::done;
    }
    if (name == "mtcrf") {
        const u32 fxm = (op >> 12) & 0xff;
        for (u32 fld = 0; fld < 8; ++fld) {
            if (!(fxm & (0x80u >> fld))) continue;
            st(MIR_T_U8, L.crf + fld, cpu, R(op3(MIR_AND, R(op3(MIR_URSH, R(g[rd]), K((7 - fld) * 4))), K(0xf))));
            cmp[fld].valid = false;
        }
        return result::done;
    }

    if (name == "lwarx" || name == "ldarx" || name == "stwcx." || name == "stdcx.") return emit_reservation(op, name, index);

    // ---- hostcall (HOST_CALL): the machine's call, then on to the pc it set (as bclr to LR) ----
    // Every guest register to memory first (the call reads and may write them) and back from it
    // after; its cycles off the budget in the run state. Where the machine has none, out to the
    // interpreter at it, which stops there. Not where the trace goes on past it (the trace builder
    // ends a segment at it), as the direct tier.
    if (name == "hostcall") {
        if (has_follow) return result::end_before;
        write_back();
        dirty = 0;
        const MIR_reg_t budget_at = op3(MIR_ADD, R(rs), K(L.rs_budget));
        const MIR_reg_t ran = call(reinterpret_cast<const void *>(&host_call_from_mir), {R(cpu), KU(op), KU(cia), R(budget_at)});
        const MIR_label_t went = label();
        br3(MIR_BNE, went, R(ran), K(0));
        refund(index);
        leave_with(L.exit_interp, cia);
        bind(went);
        dispatch_reg(ld(MIR_T_I64, L.pc, cpu), sf);
        return result::end_after;
    }

    // ---- The time base (the direct tier's three ways) ----
    if (name == "mftb") {
        const u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
        if (spr != 268 && spr != 269) return result::end_before;
        MIR_reg_t tb;
        if (live_time_base && free && live_tb.anchor && L.tb_seen) {
            // Free running, inline where the machine gave its sources: what bus::live_time_base
            // computes. now = the anchor's machine cycles + (cntvct - its counter) * the rate (0
            // before it); live = the shared TB + (now > the timeline ? now / 64 - timeline / 64 :
            // 0), never below what this thread read last (tb_seen, stored).
            const MIR_reg_t counter = T();
            put(MIR_new_insn(ctx, MIR_READ_COUNTER, R(counter)));
            const MIR_reg_t anchor = op2(MIR_MOV, KU(reinterpret_cast<u64>(live_tb.anchor)));
            const MIR_reg_t a0 = ld(MIR_T_I64, 0, anchor);
            const MIR_reg_t after = op3(MIR_UGT, R(counter), R(a0));
            const MIR_reg_t ticks = op3(MIR_AND, R(op3(MIR_SUB, R(counter), R(a0))), R(op2(MIR_NEG, R(after))));
            const MIR_reg_t rate = op2(MIR_MOV, KU(live_tb.mc_per_tick_q32));
            const MIR_reg_t lo = op3(MIR_MUL, R(ticks), R(rate)), hi = op3(MIR_UMULH, R(ticks), R(rate));
            const MIR_reg_t scaled = op3(MIR_OR, R(op3(MIR_LSH, R(hi), K(32))), R(op3(MIR_URSH, R(lo), K(32))));
            const MIR_reg_t now = op3(MIR_ADD, R(scaled), R(ld(MIR_T_I64, 8, anchor)));
            const MIR_reg_t timeline = ld(MIR_T_I64, 0, op2(MIR_MOV, KU(reinterpret_cast<u64>(live_tb.timeline))));
            const MIR_reg_t shared_tb = ld(MIR_T_I64, L.tb, ld(MIR_T_I64, L.shared, cpu));
            const MIR_reg_t ahead = op3(MIR_UGT, R(now), R(timeline));
            const MIR_reg_t step = op3(MIR_SUB, R(op3(MIR_URSH, R(now), K(6))), R(op3(MIR_URSH, R(timeline), K(6))));
            const MIR_reg_t live = op3(MIR_ADD, R(shared_tb), R(op3(MIR_AND, R(step), R(op2(MIR_NEG, R(ahead))))));
            const MIR_reg_t seen = ld(MIR_T_I64, L.tb_seen, cpu);
            const MIR_reg_t below = op3(MIR_ULT, R(live), R(seen));
            // max(live, seen): live + (seen - live) where below.
            tb = op3(MIR_ADD, R(live), R(op3(MIR_AND, R(op3(MIR_SUB, R(seen), R(live))), R(op2(MIR_NEG, R(below))))));
            st(MIR_T_I64, L.tb_seen, cpu, R(tb));
        } else if (live_time_base) {
            // Free running, no sources: the machine's function called (rule 1: a call, not an exit).
            if (!free || !L.read_tb) return result::end_before;
            tb = call(L.read_tb, {R(cpu)});
        } else {
            // The fixed clock: the shared time base, loaded.
            tb = ld(MIR_T_I64, L.tb, ld(MIR_T_I64, L.shared, cpu));
        }
        wr(rd, spr == 269 ? R(op3(MIR_URSH, R(tb), K(32))) : R(tb));
        return result::done;
    }

    // ---- LR, CTR, XER ----
    if (name == "mfspr" || name == "mtspr") {
        const u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
        if (spr != 1 && spr != 8 && spr != 9) return result::end_before;
        const u32 at = spr == 8 ? L.lr : spr == 9 ? L.ctr : L.xer;
        const MIR_type_t t = spr == 1 ? MIR_T_U32 : MIR_T_I64;
        if (name == "mfspr") wr(rd, R(ld(t, at, cpu)));
        else st(t, at, cpu, R(g[rd]));
        return result::done;
    }

    // ---- Traps, the MSR, barriers, caches (the direct tier's, ppc_jit.cpp) ----
    // A trap: where its condition holds, out before it for the interpreter to take the Program
    // interrupt (the trap and everything after it refunded). tw's operands are the low words
    // sign-extended, as the interpreter's (trap_condition).
    if (name == "tw" || name == "twi" || name == "td" || name == "tdi") {
        const u32 to = rd;
        if (!to) return result::done;
        const bool imm = name.back() == 'i', dword = name[1] == 'd';
        const MIR_reg_t x = dword ? op2(MIR_MOV, R(g[ra])) : sext32(R(g[ra]));
        const MIR_op_t y = imm ? K(f_simm(op)) : dword ? R(op2(MIR_MOV, R(g[rb]))) : R(sext32(R(g[rb])));
        static constexpr MIR_insn_code_t conds[5] = {MIR_LT, MIR_GT, MIR_EQ, MIR_ULT, MIR_UGT};
        MIR_reg_t hit = op2(MIR_MOV, K(0));
        for (u32 i = 0; i < 5; ++i)
            if (to & (0x10u >> i)) hit = op3(MIR_OR, R(hit), R(op3(conds[i], R(x), y)));
        const MIR_label_t fine = label();
        br3(MIR_BEQ, fine, R(hit), K(0));
        write_back();
        refund(index);
        leave_with(L.exit_interp, cia);
        bind(fine);
        return result::done;
    }
    if (name == "mfmsr") {
        wr(rd, R(ld(MIR_T_I64, L.msr, cpu)));
        return result::done;
    }
    // mtmsrd L=1: EE and RI from rS. Where EE is then set and the thread's irq_hint says an
    // interrupt may be pending, out at the next instruction for the loop to ask (the direct tier's).
    if (name == "mtmsrd" && ((op >> 16) & 1)) {
        constexpr u64 EE_RI = MSR_EE | MSR_RI;
        const MIR_reg_t kept = op3(MIR_AND, R(ld(MIR_T_I64, L.msr, cpu)), KU(~EE_RI));
        const MIR_reg_t msr = op3(MIR_OR, R(kept), R(op3(MIR_AND, R(g[rd]), KU(EE_RI))));
        st(MIR_T_I64, L.msr, cpu, R(msr));
        const MIR_label_t stay = label();
        br3(MIR_BEQ, stay, R(op3(MIR_AND, R(msr), KU(MSR_EE))), K(0));
        if (L.irq_hint) br3(MIR_BEQ, stay, R(ld(MIR_T_U8, L.irq_hint, cpu)), K(0));
        write_back();
        refund(index + 1);
        leave_with(L.exit_ee, sf ? cia + 4 : ((cia + 4) & 0xffffffffull));
        bind(stay);
        return result::done;
    }
    // isync: a staged HRMOR takes effect there (out before it for the interpreter); else nothing.
    if (name == "isync") {
        if (L.hrmor_staged == ~0u) return result::end_before;
        const MIR_reg_t shared = ld(MIR_T_I64, L.shared, cpu);
        const MIR_label_t none = label();
        br3(MIR_BEQ, none, R(ld(MIR_T_U8, L.hrmor_staged, shared)), K(0));
        write_back();
        refund(index);
        leave_with(L.exit_interp, cia);
        bind(none);
        return result::done;
    }
    if (name == "sync" || name == "eieio" || name == "tlbsync") {
        put(MIR_new_insn(ctx, MIR_FENCE));
        return result::done;
    }
    // The cache hints: the interpreter's no-ops (no caches are modelled), reported as it does.
    if (name == "dcbt" || name == "dcbtst" || name == "dcbf" || name == "dcbst") {
        report_unmodelled("ppc instruction run as a no-op (no caches are modelled)", name.data());
        return result::done;
    }
    // dcbz: the block (32 bytes, or 128 with bit 21, dcbz128) zeroed, a doubleword at a time, each
    // store its own site (a fault re-runs the whole instruction in the interpreter).
    if (name == "dcbz") {
        const u64 size = (op & (1u << 21)) ? 128 : 32;
        const MIR_reg_t ea = ra == 0 ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb]));
        MIR_reg_t off;
        if (!sf) off = op3(MIR_AND, R(zext32(R(ea))), KU(~(size - 1)));
        else {
            const MIR_reg_t at = op3(MIR_AND, R(ea), KU(~(size - 1)));
            const MIR_reg_t nz = op3(MIR_NE, R(op3(MIR_URSH, R(at), K(32))), K(0));
            const MIR_reg_t keep = op3(MIR_AND, R(at), R(op3(MIR_SUB, R(nz), K(1))));
            off = op3(MIR_OR, R(keep), R(op3(MIR_LSH, R(nz), K(32))));
        }
        const MIR_reg_t base = op3(MIR_ADD, R(win), R(off));
        const MIR_reg_t zero = op2(MIR_MOV, K(0));
        for (u64 d = 0; d < size; d += 8) {
            const u32 id = site(index);
            I2(MIR_MOV, marked(M(MIR_T_I64, static_cast<i64>(d), base), id), R(zero));
            keep_alive(id);
        }
        return result::done;
    }
    // FP, under the block's G_FP guard (only where the host can arm guard pages, as the direct tier).
    if (L.guards && fp_vars) return emit_fp(op, name, index);
    return result::end_before;
}

// The floating-point instructions, the direct tier's semantics (ppc_jit.cpp emit_fp, after
// ppc_fpu.cpp): no FPSCR status bits are computed in either tier; the host runs in FPSCR[RN]'s
// mode (engine::enter). The FPRs are double variables; a single result is rounded to single and
// back.
front::result front::emit_fp(u32 op, std::string_view name, u32 index) {
    const u32 ft = f_rd(op), fa = f_ra(op), fb = f_rb(op), fc = (op >> 6) & 31;
    const u32 ra = f_ra(op), rb = f_rb(op);
    const auto single_round = [&](MIR_reg_t d) { return dop2(MIR_F2D, R(op2f(MIR_D2F, R(d)))); };
    // mffs: the FPSCR into FRT's low word, its upper word 0.
    if (name == "mffs") {
        uses_fp = true;
        fwr(ft, R(dop2(MIR_I2DB, R(ld(MIR_T_U32, L.fpscr, cpu)))));
        fp_record(op);
        return result::done;
    }
    // mtfsf: FPSCR's fields FLM selects from FRB's low word, then VX and FEX summarised. An enable
    // set: out before it, for the interpreter. RN or NI changed: on past it to the loop (exit_mode),
    // whose next chain takes the context the new modes want.
    if (name == "mtfsf") {
        if (!L.exit_mode || ((op >> 25) & 1) || ((op >> 16) & 1)) return result::end_before;
        const u32 flm = (op >> 17) & 0xff;
        u32 mask = 0;
        for (u32 i = 0; i < 8; ++i)
            if ((flm >> (7 - i)) & 1) mask |= 0xfu << (4 * (7 - i));
        uses_fp = true;
        constexpr u32 VX = 1u << 29, FEX = 1u << 30, VX_ALL = 0x01f80700u, ENABLES = 0xf8u;
        const MIR_reg_t old = ld(MIR_T_U32, L.fpscr, cpu);
        const MIR_reg_t low = zext32(R(op2(MIR_D2IB, R(fr[fb]))));
        MIR_reg_t v = op3(MIR_OR, R(op3(MIR_AND, R(old), KU(~mask & 0xffffffffu))), R(op3(MIR_AND, R(low), KU(mask))));
        v = op3(MIR_AND, R(v), KU(~(VX | FEX) & 0xffffffffu));
        v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(op3(MIR_NE, R(op3(MIR_AND, R(v), KU(VX_ALL))), K(0))), K(29))));
        const MIR_reg_t over = op3(MIR_AND, R(op3(MIR_URSH, R(v), K(22))), R(v));
        v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(op3(MIR_NE, R(op3(MIR_AND, R(over), KU(ENABLES))), K(0))), K(30))));
        const MIR_label_t plain = label();
        br3(MIR_BEQ, plain, R(op3(MIR_AND, R(v), KU(ENABLES))), K(0));
        write_back();
        refund(index);
        leave_with(L.exit_interp, cia);
        bind(plain);
        st(MIR_T_U32, L.fpscr, cpu, R(v));
        fp_record(op);
        const MIR_label_t same = label();
        br3(MIR_BEQ, same, R(op3(MIR_AND, R(op3(MIR_XOR, R(old), R(v))), K(7))), K(0));
        write_back();
        refund(index + 1);
        leave_with(L.exit_mode, sf ? cia + 4 : ((cia + 4) & 0xffffffffull));
        bind(same);
        return result::done;
    }
    // Loads and stores: single (converted as the host converts) or double (the bits as they are).
    const bool lf = name.starts_with("lf"), stf = name.starts_with("stf");
    if ((lf || stf) && name != "stfiwx") {
        const std::string_view rest = name.substr(lf ? 2 : 3); // s|d, then u, x, ux
        if (rest.empty() || (rest[0] != 's' && rest[0] != 'd')) return result::end_before;
        const bool single = rest[0] == 's', update = rest.find('u') != std::string_view::npos,
                   indexed = rest.find('x') != std::string_view::npos;
        uses_fp = true;
        const bool zero = !update && ra == 0;
        MIR_reg_t ea;
        if (indexed) ea = zero ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb]));
        else ea = zero ? op2(MIR_MOV, K(f_simm(op))) : op3(MIR_ADD, R(g[ra]), K(f_simm(op)));
        const MIR_reg_t off = window_offset(ea);
        const MIR_type_t type = single ? MIR_T_U32 : MIR_T_I64;
        if (stf) {
            // The value made before the site (see site()).
            const MIR_reg_t bits = single ? op2(MIR_F2IB, R(op2f(MIR_D2F, R(fr[ft])))) : op2(MIR_D2IB, R(fr[ft]));
            const MIR_reg_t v = op2(single ? MIR_BSWAP32 : MIR_BSWAP64, R(bits));
            const u32 id = site(index);
            I2(MIR_MOV, marked(MIR_new_mem_op(ctx, type, 0, win, off, 1), id), R(v));
            keep_alive(id);
        } else {
            const u32 id = site(index);
            const MIR_reg_t raw = op2(MIR_MOV, marked(MIR_new_mem_op(ctx, type, 0, win, off, 1), id));
            keep_alive(id);
            const MIR_reg_t bits = op2(single ? MIR_BSWAP32 : MIR_BSWAP64, R(raw));
            fwr(ft, single ? R(dop2(MIR_F2D, R(op2f(MIR_I2FB, R(bits))))) : R(dop2(MIR_I2DB, R(bits))));
        }
        if (update) wr(ra, R(ea));
        return result::done;
    }
    // stfiwx: FRS's low word, as it is, at (rA|0) + rB.
    if (name == "stfiwx") {
        uses_fp = true;
        const MIR_reg_t ea = ra == 0 ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb]));
        const MIR_reg_t off = window_offset(ea);
        const MIR_reg_t v = op2(MIR_BSWAP32, R(op2(MIR_D2IB, R(fr[ft]))));
        const u32 id = site(index);
        I2(MIR_MOV, marked(MIR_new_mem_op(ctx, MIR_T_U32, 0, win, off, 1), id), R(v));
        keep_alive(id);
        return result::done;
    }
    // Moves: the sign bit alone (on the bits: exact for NaNs too).
    if (name == "fmr" || name == "fneg" || name == "fabs" || name == "fnabs") {
        uses_fp = true;
        constexpr u64 SIGN = 1ull << 63;
        MIR_reg_t x = op2(MIR_D2IB, R(fr[fb]));
        if (name == "fneg") x = op3(MIR_XOR, R(x), KU(SIGN));
        else if (name == "fabs") x = op3(MIR_AND, R(x), KU(~SIGN));
        else if (name == "fnabs") x = op3(MIR_OR, R(x), KU(SIGN));
        fwr(ft, R(dop2(MIR_I2DB, R(x))));
        fp_record(op);
        return result::done;
    }
    // fsel: FRA >= 0 (a NaN is not; -0 is) picks FRC, else FRB.
    if (name == "fsel") {
        uses_fp = true;
        const MIR_reg_t res = dop2(MIR_DMOV, R(fr[fb]));
        const MIR_label_t pick_c = label(), done = label();
        br3(MIR_DBGE, pick_c, R(fr[fa]), KD(0.0));
        jmp(done);
        bind(pick_c);
        I2(MIR_DMOV, R(res), R(fr[fc]));
        bind(done);
        fwr(ft, R(res));
        fp_record(op);
        return result::done;
    }
    // Arithmetic: the host's double result, a single one rounded to single after, a negative
    // multiply-add's rounded result negated unless a NaN.
    {
        enum kind { none, ADD, SUB, MUL, DIV, SQRT, MADD, MSUB, RES, RSQRTE };
        struct row { std::string_view name; kind k; bool single, negate; };
        static constexpr row rows[] = {
            {"fadd", ADD, false, false}, {"fadds", ADD, true, false}, {"fsub", SUB, false, false}, {"fsubs", SUB, true, false},
            {"fmul", MUL, false, false}, {"fmuls", MUL, true, false}, {"fdiv", DIV, false, false}, {"fdivs", DIV, true, false},
            {"fsqrt", SQRT, false, false}, {"fsqrts", SQRT, true, false}, {"fres", RES, true, false},
            {"frsqrte", RSQRTE, false, false}, {"fmadd", MADD, false, false}, {"fmadds", MADD, true, false},
            {"fmsub", MSUB, false, false}, {"fmsubs", MSUB, true, false}, {"fnmadd", MADD, false, true},
            {"fnmadds", MADD, true, true}, {"fnmsub", MSUB, false, true}, {"fnmsubs", MSUB, true, true},
        };
        // The decoder's names carry no '.' (Rc is the op's bit 0).
        const row *r = nullptr;
        for (const row &x : rows)
            if (x.name == name) r = &x;
        if (r) {
            uses_fp = true;
            const MIR_op_t a = R(fr[fa]), b = R(fr[fb]), c = R(fr[fc]);
            MIR_reg_t v;
            switch (r->k) {
                case ADD: v = dop3(MIR_DADD, a, b); break;
                case SUB: v = dop3(MIR_DSUB, a, b); break;
                case MUL: v = dop3(MIR_DMUL, a, c); break;
                case DIV: v = dop3(MIR_DDIV, a, b); break;
                case SQRT: v = dop2(MIR_DSQRT, b); break;
                case MADD: v = DT(), put(MIR_new_insn(ctx, MIR_DFMA, R(v), a, c, b)); break;  // a * c + b
                case MSUB: v = DT(), put(MIR_new_insn(ctx, MIR_DFNMS, R(v), a, c, b)); break; // a * c - b
                case RES: v = dop3(MIR_DDIV, KD(1.0), b); break;
                case RSQRTE: v = dop3(MIR_DDIV, KD(1.0), R(dop2(MIR_DSQRT, b))); break;
                default: return result::end_before;
            }
            if (r->single) v = single_round(v);
            if (r->negate) {
                const MIR_label_t nan = label();
                br3(MIR_DBNE, nan, R(v), R(v));
                I2(MIR_DNEG, R(v), R(v));
                bind(nan);
            }
            fwr(ft, R(v));
            fp_record(op);
            return result::done;
        }
    }
    if (name == "frsp") {
        uses_fp = true;
        fwr(ft, R(single_round(fr[fb])));
        fp_record(op);
        return result::done;
    }
    if (name == "fcfid") {
        uses_fp = true;
        fwr(ft, R(dop2(MIR_I2D, R(op2(MIR_D2IB, R(fr[fb]))))));
        fp_record(op);
        return result::done;
    }
    // To integer: saturating, a NaN 0x80000000 (word, nothing above) or the sign bit (doubleword);
    // a word result's upper word its sign extension. fctiw/fctid round in FPSCR[RN]'s mode (the
    // host's in the chain), the z forms toward zero.
    if (name == "fctiw" || name == "fctiwz" || name == "fctid" || name == "fctidz") {
        uses_fp = true;
        const bool word = name[4] == 'w', zero = name.back() == 'z';
        const MIR_reg_t v = zero ? fr[fb] : dop2(MIR_DRINTI, R(fr[fb]));
        const MIR_reg_t x = op2(MIR_D2I, R(v)); // fcvtzs: saturating, a NaN 0
        if (word) {
            const MIR_label_t low_ok = label(), high_ok = label();
            br3(MIR_BGE, low_ok, R(x), K(INT32_MIN));
            I2(MIR_MOV, R(x), K(INT32_MIN));
            bind(low_ok);
            br3(MIR_BLE, high_ok, R(x), K(INT32_MAX));
            I2(MIR_MOV, R(x), K(INT32_MAX));
            bind(high_ok);
        }
        const MIR_label_t number = label();
        br3(MIR_DBEQ, number, R(v), R(v));
        I2(MIR_MOV, R(x), KU(word ? 0x80000000ull : 0x8000000000000000ull));
        bind(number);
        fwr(ft, R(dop2(MIR_I2DB, R(x))));
        fp_record(op);
        return result::done;
    }
    // Compares: CR field BF and FPSCR[FPCC] (8 less, 4 greater, 2 equal, 1 unordered).
    if (name == "fcmpu" || name == "fcmpo") {
        uses_fp = true;
        const u32 field = (op >> 23) & 7;
        const MIR_op_t a = R(fr[fa]), b = R(fr[fb]);
        const MIR_reg_t lt = op3(MIR_DLT, a, b), gt = op3(MIR_DGT, a, b), eq = op3(MIR_DEQ, a, b);
        const MIR_reg_t ordered = op3(MIR_OR, R(op3(MIR_OR, R(lt), R(gt))), R(eq));
        MIR_reg_t v = op3(MIR_OR, R(op3(MIR_LSH, R(lt), K(3))), R(op3(MIR_LSH, R(gt), K(2))));
        v = op3(MIR_OR, R(v), R(op3(MIR_LSH, R(eq), K(1))));
        v = op3(MIR_OR, R(v), R(op3(MIR_XOR, R(ordered), K(1))));
        st(MIR_T_U8, L.crf + field, cpu, R(v));
        cmp[field].valid = false;
        const MIR_reg_t fpscr = op3(MIR_AND, R(ld(MIR_T_U32, L.fpscr, cpu)), KU(~0xf000u & 0xffffffffu));
        st(MIR_T_U32, L.fpscr, cpu, R(op3(MIR_OR, R(fpscr), R(op3(MIR_LSH, R(v), K(12))))));
        return result::done;
    }
    return result::end_before;
}

// The declines' tallies, printed at exit with XBOX360_JIT_MIR_REPORT=1.
struct tallies {
    std::atomic<u64> made{}, refused{}, framed{}, recipe{}, moved{}, empty{}, ns{};
    // Where compiles stopped (the instruction MIR had no emitter for), by name: the parity work's
    // list (compiles, not executions).
    std::mutex ends_lock;
    std::unordered_map<std::string, u64> ends;
    void ended(u32 op) {
        const op_entry *e = PPC::decode(op);
        std::string key = e && e->name ? e->name : "(unknown)";
        if (key == "mfspr" || key == "mtspr") key += ":" + std::to_string(((op >> 16) & 31) | (((op >> 11) & 31) << 5));
        const std::lock_guard held(ends_lock);
        ++ends[key];
    }
    ~tallies() {
        if (std::getenv("XBOX360_JIT_MIR_REPORT") && !ends.empty()) {
            std::vector<std::pair<u64, std::string>> v;
            for (const auto &[k, n] : ends) v.push_back({n, k});
            std::sort(v.rbegin(), v.rend());
            std::fprintf(stderr, "[ppc-mir] compiles stopped before:");
            for (size_t i = 0; i < v.size() && i < 30; ++i) std::fprintf(stderr, " %s %llu", v[i].second.c_str(), static_cast<unsigned long long>(v[i].first));
            std::fprintf(stderr, "\n");
        }
        if (std::getenv("XBOX360_JIT_MIR_REPORT"))
            std::fprintf(stderr, "[ppc-mir] made %llu; declined: MIR refused %llu, a relocation %llu, a recipe %llu, a site's "
                                 "registers moved across its access %llu, nothing %llu\n",
                         static_cast<unsigned long long>(made.load()), static_cast<unsigned long long>(refused.load()),
                         static_cast<unsigned long long>(framed.load()), static_cast<unsigned long long>(recipe.load()),
                         static_cast<unsigned long long>(moved.load()), static_cast<unsigned long long>(empty.load()));
        if (std::getenv("XBOX360_JIT_MIR_REPORT"))
            std::fprintf(stderr, "[ppc-mir] compiling took %.1f ms (both passes, made or declined)\n",
                         static_cast<double>(ns.load()) / 1e6);
    }
};
tallies g_tallies;

// The body's code survives the copy into the pool: no pc-relative call (bl), no address
// relocation (adrp), no literal outside it. (A frame is allowed: the unwind stub undoes it.)
bool plain_body(const u32 *w, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        const u32 x = w[i];
        if ((x & 0xfc000000u) == 0x94000000u) return false;                                       // bl
        if ((x & 0x9f000000u) == 0x90000000u) return false;                                       // adrp
        if ((x & 0x3b000000u) == 0x18000000u) {                                                   // a literal load
            const i64 at = static_cast<i64>(i) + (static_cast<i32>(x << 8) >> 13);
            if (at < 0 || static_cast<size_t>(at) >= n) return false;
        }
    }
    return true;
}

} // namespace

std::unique_ptr<native_block> compile_trace_mir(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout) {
#if !defined(__aarch64__)
    return nullptr; // its pinned registers, fault stores and preserve-none functions are AArch64's
#endif
    if (!L.ready || L.census || L.profile || t.segments.empty() || t.segments[0].words.empty() || !ret_stub()) return nullptr;
    static const bool all_guarded = std::getenv("XBOX360_JIT_ALL_GUARDED") != nullptr;
    // No FP or VMX in this tier yet: a guard only for free running's events, or where kicks do not
    // take the budget (as compile_trace decides it, less FP and VMX's contexts).
    const bool guarded = free_layout || all_guarded || !g_jit_guards.kick_budget;
    MIR_context_t ctx = tls_mir.get();
    static std::atomic<u32> serial{0};
    const u32 id = serial.fetch_add(1, std::memory_order_relaxed);
    // Its time, however it ends (XBOX360_JIT_MIR_REPORT).
    struct timed {
        std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
        ~timed() {
            g_tallies.ns += static_cast<u64>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        }
    } timer;
    // Bisecting (XBOX360_JIT_SYNC=1 keeps the compiles' order from run to run): XBOX360_JIT_MIR_KEEP=a,b
    // keeps compiles a to b-1 only (by this number); XBOX360_JIT_MIR_LOG=1 prints each one made.
    static const std::pair<u32, u32> keep = [] {
        const char *v = std::getenv("XBOX360_JIT_MIR_KEEP");
        if (!v || !*v) return std::pair<u32, u32>{0, ~0u};
        char *end = nullptr;
        const u32 a = static_cast<u32>(std::strtoul(v, &end, 0));
        const u32 b = end && *end == ',' ? static_cast<u32>(std::strtoul(end + 1, nullptr, 0)) : a + 1;
        return std::pair<u32, u32>{a, b};
    }();
    static const bool log_made = std::getenv("XBOX360_JIT_MIR_LOG") != nullptr;
    // XBOX360_JIT_MIR_DUMP=n: compile n's MIR (each pass), its machine code's words and its sites to
    // stderr.
    static const i64 dump_id = [] {
        const char *v = std::getenv("XBOX360_JIT_MIR_DUMP");
        return v && *v ? static_cast<i64>(std::strtoll(v, nullptr, 0)) : -1;
    }();
    const bool dumping = dump_id == static_cast<i64>(id);
    if (id < keep.first || id >= keep.second) return nullptr;

    // Two passes, as the direct tier's loops: a dry one for where native code ends, each segment's
    // count and the registers the loop writes; then the real one with them known.
    std::vector<u32> counts;
    u32 loop_written = 0, loop_fwritten = 0, ended_at = 0;
    // FP: its FPR variables only where the trace has an instruction FP's emitter might take; the
    // block's guard G_FP where the dry pass emitted one (then guarded whatever the layout).
    bool has_fp = false, fp_used = false;
    for (const trace_segment &ts : t.segments)
        for (const u32 w : ts.words)
            if (const op_entry *e = PPC::decode(w); e && e->name) {
                const std::string_view nm = e->name;
                has_fp |= nm[0] == 'f' || nm.starts_with("lf") || nm.starts_with("stf") || nm == "mffs" || nm == "mtfsf";
            }
    bool closed = false;
    std::unique_ptr<native_block> made;
    seen markers;
    std::vector<planned_site> sites;
    // Its link words (front::dispatch), at a fixed address the code holds: the native block keeps
    // them. Not under the cycle tally (a MIR block keeps no count to carry across a link).
    static constexpr u32 LINK_WORDS = 16;
    static const bool no_links = std::getenv("XBOX360_JIT_NO_LINKS") != nullptr;
    const bool linking = can_link() && !no_links && !cycle_tally;
    std::unique_ptr<u64[]> link_words;
    if (linking) link_words.reset(new u64[LINK_WORDS]());
    try {
        for (int pass = 0; pass < 2; ++pass) {
            const bool dry = pass == 0;
            char name[32];
            std::snprintf(name, sizeof name, "ppc%u_%d", id, pass);
            MIR_module_t module = MIR_new_module(ctx, name);
            MIR_item_t protos[5];
            {
                MIR_type_t r64 = MIR_T_I64;
                MIR_var_t args[4] = {{MIR_T_I64, "a", 0}, {MIR_T_I64, "b", 0}, {MIR_T_I64, "c", 0}, {MIR_T_I64, "d", 0}};
                for (u32 k = 0; k < 5; ++k) {
                    char pn[40];
                    std::snprintf(pn, sizeof pn, "%s_p%u", name, k);
                    protos[k] = MIR_new_proto_arr(ctx, pn, 1, &r64, k, args);
                }
            }
            MIR_item_t f = MIR_new_func(ctx, name, 0, nullptr, 0);
            front c(L, sf, free_layout, guarded || fp_used, dry);
            c.page = fp_used ? G_FP : G_EVENT;
            c.ctx = ctx, c.f = f, c.fn = f->u.func;
            std::copy(std::begin(protos), std::end(protos), std::begin(c.protos));
            c.counts = counts;
            c.fn->aarch64_preserve_none_p = TRUE;
            // x30 is the loop's through the chain (the direct tier's exits, the CI's cells and the
            // exit stub return by it): kept over each call into C.
            c.fn->aarch64_seam_keeps_lr_p = TRUE;
            c.fn->machine_code_fault_store = on_fault_store;
            c.fn->machine_code_fault_store_data = nullptr;
            c.fn->machine_code_marker = on_marker;
            // Calls into C go through MIR's native seam thunks, which go with the context (remade
            // every RECYCLE compiles): each copied into the pool as MIR makes it, the code made to
            // call the copy. XBOX360_JIT_MIR_SEAMS=1 prints each (its words).
            c.fn->machine_code_seam_data = &tls_mir.seams;
            c.fn->machine_code_seam = [](void *data, void *code, size_t bytes, uint64_t live, size_t stack_args) {
                static const bool log_seams = std::getenv("XBOX360_JIT_MIR_SEAMS") != nullptr;
                void *kept = pool_keep(code, bytes);
                (*static_cast<std::unordered_map<void *, void *> *>(data))[code] = kept;
                if (!log_seams) return;
                std::fprintf(stderr, "[ppc-mir] seam thunk at %p, kept at %p (%zu bytes, live %#llx, %zu stack args):", code, kept,
                             bytes, static_cast<unsigned long long>(live), stack_args);
                for (size_t k = 0; k < bytes / 4; ++k) std::fprintf(stderr, "%s%08x", k % 8 ? " " : "\n  ", static_cast<const u32 *>(code)[k]);
                std::fprintf(stderr, "\n");
            };
            c.fn->machine_code_seam_target = [](void *data, void *thunk) -> void * {
                const auto &m = *static_cast<std::unordered_map<void *, void *> *>(data);
                const auto found = m.find(thunk);
                return found == m.end() ? nullptr : found->second; // none: MIR's error, the trace declined
            };
            c.fn->machine_code_marker_data = &markers;
            c.cpu = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "cpu", "r20");
            c.win = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "win", "r21");
            c.rs = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "rs", "r22");
            // x23 the aperture, pinned for the CI's handlers this code jumps into (never written here).
            c.ap = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "ap", "r23");
            if (!free_layout) c.bud = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "bud", "r15");
            for (u32 r = 0; r < 32; ++r) {
                char gn[8];
                std::snprintf(gn, sizeof gn, "g%u", r);
                c.g[r] = MIR_new_func_reg(ctx, c.fn, MIR_T_I64, gn);
            }
            // The entry, the direct tier's layout so links enter and leave alike: the budget's load
            // into x15 (exact) and the guard are a prologue written before this code (place_mir), so
            // x15 arrives live. Here, exact: the first segment's charge, out at a bail where it is
            // spent (nothing has run).
            const MIR_label_t bail = c.label();
            c.link_ok = !dry && linking;
            c.link_words = link_words.get();
            c.link_cap = LINK_WORDS;
            c.first_physical = t.segments[0].physical;
            if (!free_layout) {
                const i64 n0 = counts.empty() ? 0 : counts[0];
                c.I3(MIR_SUB, c.R(c.bud), c.R(c.bud), c.K(n0));
                c.br3(MIR_BLT, bail, c.R(c.bud), c.K(0));
            }
            // The window (x21 arrives holding the CI's cell), the guest registers offered.
            c.I2(MIR_MOV, c.R(c.win), c.M(MIR_T_I64, L.rs_window, c.rs));
            for (u32 r = 0; r < 32; ++r) c.I2(MIR_MOV, c.R(c.g[r]), c.M(MIR_T_I64, L.gpr + 8 * r, c.cpu));
            if (has_fp && L.guards) {
                c.fp_vars = true;
                for (u32 r = 0; r < 32; ++r) {
                    char fname[8];
                    std::snprintf(fname, sizeof fname, "f%u", r);
                    c.fr[r] = MIR_new_func_reg(ctx, c.fn, MIR_T_D, fname);
                    c.I2(MIR_DMOV, c.R(c.fr[r]), c.M(MIR_T_D, L.fpr + 8 * r, c.cpu));
                }
            }
            c.head = c.label();
            c.bind(c.head);
            c.trace_start = t.segments[0].ea;
            if (t.loops) c.dirty = loop_written, c.fdirty = loop_fwritten; // the head's: what the loop writes, written back on any exit
            std::vector<native_block::segment> segs;
            u32 n = 0;
            bool stopped = false;
            closed = false;
            u64 cia = t.segments[0].ea;
            for (u32 s = 0; s < t.segments.size() && !closed && !stopped; ++s) {
                const trace_segment &ts = t.segments[s];
                c.seg = s;
                c.has_follow = s + 1 < t.segments.size();
                c.follow_ea = c.has_follow ? t.segments[s + 1].ea : 0;
                c.loop_back = t.loops && !c.has_follow;
                cia = ts.ea;
                segs.push_back({ts.ea, ts.physical, 0});
                if (s > 0 && (ts.ea >> 12) != (t.segments[s - 1].ea >> 12)) {
                    // Into another page: on only where this context's slot there holds the code the
                    // trace was built from (code_tag); else out through the dispatch.
                    const MIR_reg_t low = c.op2(MIR_MOV, c.KU(ts.ea & 0xffffffffull));
                    const MIR_reg_t p = c.op2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, c.ap, low, 2));
                    const MIR_reg_t tag = c.ld(MIR_T_I64, 0, p);
                    const MIR_label_t same = c.label();
                    c.br3(MIR_BEQ, same, c.R(tag), c.KU(code_tag(ts.physical, sf)));
                    c.write_back();
                    c.dispatch(ts.ea);
                    c.bind(same);
                }
                if (s > 0 && !free_layout) {
                    // The segment's charge; out at its start where the budget is spent.
                    const i64 ns = s < counts.size() ? counts[s] : 0;
                    const MIR_label_t ok = c.label();
                    c.I3(MIR_SUB, c.R(c.bud), c.R(c.bud), c.K(ns));
                    c.br3(MIR_BGE, ok, c.R(c.bud), c.K(0));
                    c.I3(MIR_ADD, c.R(c.bud), c.R(c.bud), c.K(ns));
                    c.write_back();
                    c.leave_with(L.exit_budget, ts.ea);
                    c.bind(ok);
                }
                for (u32 i = 0; i < ts.words.size(); ++i) {
                    const bool io = i < ts.io.size() && ts.io[i];
                    c.cia = cia;
                    // XBOX360_JIT_MIR_FIND=name: each compile holding that instruction printed (to pick one
                    // for XBOX360_JIT_MIR_DUMP); "io" for a device access.
                    static const char *find = std::getenv("XBOX360_JIT_MIR_FIND");
                    if (find && !dry) {
                        const op_entry *fe = PPC::decode(ts.words[i]);
                        if ((io && !std::strcmp(find, "io")) || (fe && fe->name && !std::strcmp(find, fe->name)))
                            std::fprintf(stderr, "[ppc-mir] compile #%u: %s at %#llx\n", id, find, static_cast<unsigned long long>(cia));
                    }
                    const front::result r = io ? c.emit_io(ts.words[i], i) : c.emit(ts.words[i], i);
                    if (r == front::result::end_before) {
                        ended_at = ts.words[i];
                        if (dry) g_tallies.ended(ended_at); // (every compile runs the dry pass)
                        stopped = true;
                        break;
                    }
                    ++n;
                    ++segs[s].n;
                    if (r == front::result::end_after) {
                        closed = true;
                        break;
                    }
                    cia = sf ? cia + 4 : ((cia + 4) & 0xffffffffull);
                    if (r == front::result::follow) break;
                }
            }
            if (!closed && n) {
                // Native code stops before an instruction: on, through the aperture, to the block there.
                c.write_back();
                c.dispatch(cia);
            }
            if (!free_layout) {
                c.bind(bail);
                c.I3(MIR_ADD, c.R(c.bud), c.R(c.bud), c.K(counts.empty() ? 0 : counts[0]));
                c.st(MIR_T_U8, L.rs_exit, c.rs, c.K(L.exit_budget));
                c.leave();
            }
            MIR_finish_func(ctx);
            MIR_finish_module(ctx);
            if (dumping) {
                std::fprintf(stderr, "[ppc-mir] compile #%u pass %d:\n", id, pass);
                MIR_output_item(ctx, stderr, f);
            }
            if (dry) {
                MIR_remove_module(ctx, module);
                if (n == 0) {
                    ++g_tallies.empty;
                    if (ends_at_op) *ends_at_op = ended_at;
                    return nullptr;
                }
                counts.clear();
                for (const auto &sg : segs) counts.push_back(sg.n);
                loop_written = c.written;
                loop_fwritten = c.fwritten;
                fp_used = c.uses_fp;
                continue;
            }
            // The real pass: generated, its sites from the markers, its code into the pool.
            MIR_load_module(ctx, module);
            MIR_link(ctx, MIR_set_gen_interface, nullptr);
            const u32 *code = static_cast<const u32 *>(c.fn->machine_code);
            const size_t len = c.fn->machine_code_len;
            sites = std::move(c.sites);
            if (!code || !len || !plain_body(code, len / 4)) {
                MIR_remove_module(ctx, module);
                ++g_tallies.framed;
                return nullptr;
            }
            made = std::make_unique<native_block>();
            native_block &b = *made;
            b.ea = t.segments[0].ea;
            b.physical = t.segments[0].physical;
            b.sf = sf;
            b.n = n;
            b.segments = std::move(segs);
            b.page = c.page;
            b.guarded = guarded || fp_used;
            b.free_layout = free_layout;
            b.mir = true;
            b.links = std::move(c.links);
            if (!b.links.empty()) b.link_words = std::move(link_words);
            // The prologue before MIR's code, the direct tier's entry: exact, the budget's load
            // (ldr x15, [x22, #rs_budget]); then the guard where it has one (str xzr, [x22, #4096 *
            // (1 + G_EVENT)]). A link enters past the load, and past the guard where covered.
            std::vector<u32> words;
            if (!free_layout) words.push_back(0xF9400000u | (static_cast<u32>(L.rs_budget / 8) << 10) | (22u << 5) | 15u);
            if (guarded || fp_used) words.push_back(0xF9000000u | ((4096u * (1 + c.page) / 8) << 10) | (22u << 5) | 31u);
            const u32 prologue = static_cast<u32>(words.size() * 4);
            words.insert(words.end(), code, code + len / 4);
            // Each access (and back edge) occurrence: its recipe, the one of its id nearest before it.
            for (const access_seen &a : markers.accesses) {
                if (a.id >= sites.size()) continue;
                const recipe_seen *best = nullptr, *after = nullptr;
                for (const recipe_seen &r : markers.recipes) {
                    if (r.id == a.id && r.offset <= a.offset && (!best || r.offset > best->offset)) best = &r;
                    if (r.id == a.id + front::AFTER && r.offset > a.offset && (!after || r.offset < after->offset)) after = &r;
                }
                const planned_site &ps = sites[a.id];
                // Each register where the recipe found it, still there after the access: else a
                // fault at the access would read what MIR put there in between.
                const auto same = [](const MIR_op_t &x, const MIR_op_t &y) {
                    if (x.mode == MIR_OP_VAR || y.mode == MIR_OP_VAR) return x.mode == y.mode && x.u.var == y.u.var;
                    const bool xk = x.mode == MIR_OP_INT || x.mode == MIR_OP_UINT, yk = y.mode == MIR_OP_INT || y.mode == MIR_OP_UINT;
                    return xk && yk && x.u.u == y.u.u;
                };
                bool agree = best && after && best->where.size() == after->where.size();
                for (size_t k = 0; agree && k < best->where.size(); ++k) agree = same(best->where[k], after->where[k]);
                if (!best || best->where.size() != ps.order.size() || !agree) {
                    MIR_remove_module(ctx, module);
                    ++(best && best->where.size() == ps.order.size() ? g_tallies.moved : g_tallies.recipe);
                    return nullptr;
                }
                site s{static_cast<u32>(a.offset) + prologue, ps.instruction, ps.segment, ps.dirty, {}};
                std::memset(s.host, 0xff, sizeof s.host);
                for (size_t k = 0; k < ps.order.size(); ++k) {
                    const MIR_op_t &w = best->where[k];
                    const u32 r = ps.order[k];
                    // An FPR: in a NEON register (V0 is MIR's hard register 32), through the site's
                    // vector map; else (a frame slot, a constant) declined.
                    if (r >= front::FKEY) {
                        if (w.mode != MIR_OP_VAR || w.u.var < 32 || w.u.var >= 64 || s.vcount >= sizeof s.vkey) {
                            MIR_remove_module(ctx, module);
                            ++g_tallies.recipe;
                            return nullptr;
                        }
                        s.vkey[s.vcount] = static_cast<u8>(r);
                        s.vhost[s.vcount++] = static_cast<u8>(w.u.var - 32);
                        continue;
                    }
                    if (w.mode == MIR_OP_VAR && w.u.var < 31) s.host[r] = static_cast<u8>(w.u.var);
                    else if (w.mode == MIR_OP_INT || w.mode == MIR_OP_UINT) {
                        s.host[r] = site::CONSTANT;
                        s.constants.push_back({static_cast<u8>(r), w.u.u});
                    } else {
                        MIR_remove_module(ctx, module);
                        ++g_tallies.recipe;
                        return nullptr;
                    }
                }
                b.sites.push_back(std::move(s));
            }
            if (dumping) {
                std::fprintf(stderr, "[ppc-mir] compile #%u code (%zu bytes, the prologue's first):", id, words.size() * 4);
                for (size_t k = 0; k < words.size(); ++k) std::fprintf(stderr, "%s%08x", k % 8 ? " " : "\n  ", words[k]);
                std::fprintf(stderr, "\n");
                for (const site &s : b.sites) {
                    std::fprintf(stderr, "  site at +%u: segment %u instruction %u, dirty %llx:", s.code_offset, s.segment,
                                 s.instruction, static_cast<unsigned long long>(s.dirty));
                    for (u32 r = 0; r < 32; ++r) {
                        if (!(s.dirty >> r & 1)) continue;
                        if (s.host[r] == site::CONSTANT) {
                            for (const auto &[reg, value] : s.constants)
                                if (reg == r) std::fprintf(stderr, " r%u=%#llx", r, static_cast<unsigned long long>(value));
                        } else
                            std::fprintf(stderr, " r%u:x%u", r, s.host[r]);
                    }
                    std::fprintf(stderr, "\n");
                }
            }
            if (!place_code(b, words.data(), words.size() * 4)) {
                MIR_remove_module(ctx, module);
                return nullptr;
            }
            MIR_remove_module(ctx, module);
        }
    } catch (const mir_refused &e) {
        static std::atomic<u32> told{0};
        if (told.fetch_add(1) < 8) std::fprintf(stderr, "[ppc-mir] a trace at %#llx declined: %s\n", static_cast<unsigned long long>(t.segments[0].ea), e.what());
        tls_mir.abandon();
        ++g_tallies.refused;
        return nullptr;
    }
    if (ends_at_op) *ends_at_op = closed ? 0 : ended_at;
    ++g_tallies.made;
    if (log_made)
        std::fprintf(stderr, "[ppc-mir] #%u at %#llx: %u instructions, %zu segments%s, %zu sites\n", id,
                     static_cast<unsigned long long>(made->ea), made->n, made->segments.size(), t.loops ? ", a loop" : "",
                     made->sites.size());
    return made;
}

} // namespace PPC::jit
