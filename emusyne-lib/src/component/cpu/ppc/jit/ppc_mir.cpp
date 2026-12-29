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
#include "a64.h"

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

#include "component/cpu/ppc/ci/ppc_ci.h"
#include "component/cpu/ppc/ppc.h"
#include "helpers/jit_guards.h"
#include "helpers/report_unmodelled.h"
#include "helpers/mir_code_allocator.h"
#include "vendor/mir/mir.h"
#include "vendor/mir/mir-gen.h"

namespace PPC::jit {

namespace {
// The pinned registers (the CI's handler arguments under preserve-none, and the budget), by host:
// AArch64 x20-x23 and x15; x86-64 r12-r15 (clang's preserve-none order, the window first: ci::CPU_BIAS) and rbx (callee-saved in
// Win64, so a call into C keeps it as it keeps the others).
#if defined(__x86_64__)
constexpr bool X86_HOST = true;
constexpr const char *PIN_WIN = "r12", *PIN_CPU = "r13", *PIN_RS = "r14", *PIN_AP = "r15", *PIN_BUD = "rbx";
constexpr i64 CPU_PAST = ci::CPU_BIAS; // (how far past the core its register points)
// The prologue's two instructions: mov rbx, [r14 + rs_budget] (7 bytes); mov qword [r14 + guard], 0 (11).
constexpr u32 PROLOGUE_BUDGET_BYTES = 7, PROLOGUE_GUARD_BYTES = 11, PROLOGUE_WORD_GUARD_BYTES = 20;
#else
constexpr bool X86_HOST = false;
constexpr const char *PIN_CPU = "r20", *PIN_WIN = "r21", *PIN_RS = "r22", *PIN_AP = "r23", *PIN_BUD = "r15";
constexpr i64 CPU_PAST = 0;
constexpr u32 PROLOGUE_BUDGET_BYTES = 4, PROLOGUE_GUARD_BYTES = 4, PROLOGUE_WORD_GUARD_BYTES = 4;
#endif
} // namespace

#if defined(__x86_64__)
bool host_has_fma() {
    static const bool fma = __builtin_cpu_supports("fma");
    return fma;
}
#else
constexpr bool host_has_fma() { return true; }
#endif

// FPCTL's rounding mode field: AArch64 FPCR.RMode (bits 22-23), x86-64 MXCSR.RC (bits 13-14); 3 rounds toward
// zero in both.
constexpr u64 HOST_RMODE = X86_HOST ? 3ull << 13 : 3ull << 22;

// x86-64 lowers the VMX emitter's NEON words to AVX (MIR's x86 backend): AVX2 (the variable shifts), FMA3 (fmla)
// and F16C (fcvtn) as well; without them, VMX stays the interpreter's there.
#if defined(__x86_64__)
bool host_vmx_lowering() {
    // XBOX360_JIT_X86_VMX=0 (a test switch): VMX the interpreter's.
    static const bool ok = __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("f16c") &&
                           !(std::getenv("XBOX360_JIT_X86_VMX") && *std::getenv("XBOX360_JIT_X86_VMX") == '0');
    return ok;
}
#else
constexpr bool host_vmx_lowering() { return true; }
#endif

u32 mir_prologue_budget_bytes() { return PROLOGUE_BUDGET_BYTES; }
u32 mir_prologue_guard_offset(bool free_layout) { return !free_layout ? PROLOGUE_BUDGET_BYTES : word_kicks ? PROLOGUE_WORD_GUARD_BYTES - 12 : 0; }
u32 mir_prologue_guard_bytes(bool free_layout) { return word_kicks && free_layout ? PROLOGUE_WORD_GUARD_BYTES : PROLOGUE_GUARD_BYTES; }

int mir_tier_mode() {
    static const int mode = [] {
        const char *v = std::getenv("XBOX360_JIT_MIR");
#if defined(__aarch64__)
        if (!v || !*v) return 0;
#else
        // The direct tier writes AArch64 code alone: elsewhere MIR's, and before it a tier of the host's own (compile_trace),
        // are all there is. (Off unless asked for until 2026-12-22: a start without the switch ran the CI and nothing else.)
        if (!v || !*v) return 2;
#endif
        if (*v == '0') return 0;
        return std::string_view(v) == "only" || std::string_view(v) == "both" ? 2 : 1;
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
            // XBOX360_JIT_MIR_OPT=n (a test switch, 0-3): MIR's optimization level (default 2).
            static const unsigned level = [] {
                const char *v = std::getenv("XBOX360_JIT_MIR_OPT");
                return v && *v >= '0' && *v <= '3' ? static_cast<unsigned>(*v - '0') : 2u;
            }();
            MIR_gen_set_optimize_level(ctx, level);
            // x86-64: the lowerings of the NEON words and FMAs use the V128 scratch registers (kept out of allocation).
            if (X86_HOST) MIR_gen_set_x86_vector_scratch(ctx, 1);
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
    // A trace with no loop (lazy): each GPR loaded where an instruction first names it (load_named),
    // not at the entry; loaded, those so far (a write counts).
    bool lazy{};
    u32 loaded{};
    // The FPRs as double variables (where the trace has FP: fp_vars), dirty and written as the GPRs;
    // uses_fp once an FP instruction is emitted (the block's guard then G_FP: page).
    MIR_reg_t fr[32]{};
    u32 fdirty{}, fwritten{};
    bool fp_vars{}, uses_fp{};
    // The VRs (VMX128's 128) as V128 variables, each made at its first use and loaded at the entry
    // (inserted before the head: entry_at), dirty and written as the GPRs; uses_vec once a VMX
    // instruction is emitted (the guard then G_VEC or G_FP_VEC). A VR lies as the direct tier keeps
    // it: its four words element 0 first, each word host-endian (a quadword load rev32'd).
    MIR_reg_t vrv[128]{};
    u64 vdirty[2]{}, vwritten[2]{};
    // The device access being emitted's specialization (io_spec, free running).
    io_spec cur_spec{};
    bool uses_vec{};
    MIR_insn_t entry_at{};
    guard page = G_EVENT;
    u32 temps{};
    // The trace being compiled, as compile_pass keeps it.
    u32 seg{};
    bool has_follow{}, loop_back{}, went_round{};
    // The trace only waits: each round loads and compares, and nothing it keeps changes (waits_only).
    bool waits{};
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
    // (The core's by its own offsets: its register is CPU_PAST past it.)
    MIR_op_t M(MIR_type_t t, i64 disp, MIR_reg_t base) { return MIR_new_mem_op(ctx, t, base == cpu ? disp - CPU_PAST : disp, base, 0, 1); }
    MIR_op_t core_itself() { return CPU_PAST ? R(op3(MIR_ADD, R(cpu), K(-CPU_PAST))) : R(cpu); }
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
    MIR_reg_t VT() {
        char name[16];
        std::snprintf(name, sizeof name, "q%u", temps++);
        return MIR_new_func_reg(ctx, fn, MIR_T_V128, name);
    }
    MIR_op_t VM(i64 disp, MIR_reg_t base) { return MIR_new_mem_op(ctx, MIR_T_V128, base == cpu ? disp - CPU_PAST : disp, base, 0, 1); }
    MIR_reg_t vget(u32 k) {
        if (!vrv[k]) {
            char name[8];
            std::snprintf(name, sizeof name, "v%u", k);
            vrv[k] = MIR_new_func_reg(ctx, fn, MIR_T_V128, name);
            MIR_insn_t load = MIR_new_insn(ctx, MIR_VMOV, R(vrv[k]), VM(L.vr + 16 * k, cpu));
            if (entry_at) MIR_insert_insn_before(ctx, f, entry_at, load);
            else put(load);
        }
        return vrv[k];
    }
    void vset(u32 k, MIR_reg_t v) {
        I2(MIR_VMOV, R(vget(k)), R(v));
        vdirty[k / 64] |= 1ull << (k % 64);
        vwritten[k / 64] |= 1ull << (k % 64);
    }
    // Raw NEON (the MIR fork's VRAW ops): the instruction as a64.h encodes it with its registers 0.
    template<class F> static u32 enc(F &&fn_) {
        a64::buffer b;
        fn_(b);
        return b.w.back();
    }
    MIR_reg_t vraw(MIR_insn_code_t c, u32 e, std::initializer_list<MIR_op_t> in, bool to_int = false) {
        const MIR_reg_t d = to_int ? T() : VT();
        std::vector<MIR_op_t> ops{R(d)};
        ops.insert(ops.end(), in.begin(), in.end());
        ops.push_back(KU(e));
        put(MIR_new_insn_arr(ctx, c, ops.size(), ops.data()));
        return d;
    }
    MIR_reg_t v0(u32 e) { return vraw(MIR_VRAW0, e, {}); }
    MIR_reg_t v1(u32 e, MIR_reg_t n) { return vraw(MIR_VRAW1, e, {R(n)}); }
    MIR_reg_t v2(u32 e, MIR_reg_t n, MIR_reg_t m) { return vraw(MIR_VRAW2, e, {R(n), R(m)}); }
    MIR_reg_t v1t(u32 e, MIR_reg_t d, MIR_reg_t n) { return vraw(MIR_VRAW1T, e, {R(d), R(n)}); }
    MIR_reg_t v2t(u32 e, MIR_reg_t d, MIR_reg_t n, MIR_reg_t m) { return vraw(MIR_VRAW2T, e, {R(d), R(n), R(m)}); }
    MIR_reg_t vtoi(u32 e, MIR_reg_t n) { return vraw(MIR_VRAWTOI, e, {R(n)}, true); }
    MIR_reg_t vfromi(u32 e, MIR_op_t x) { return vraw(MIR_VRAWFROMI, e, {x}); }
    MIR_reg_t vfromit(u32 e, MIR_reg_t d, MIR_op_t x) { return vraw(MIR_VRAWFROMIT, e, {R(d), x}); }
    // A 128-bit constant: its low and high doublewords.
    MIR_reg_t vconst(u64 lo, u64 hi) {
        const MIR_reg_t v = vfromi(enc([](a64::buffer &b) { b.fmov_d_x(0, 0); }), R(op2(MIR_MOV, KU(lo))));
        return vfromit(enc([](a64::buffer &b) { b.ins_d1(0, 0); }), v, R(op2(MIR_MOV, KU(hi))));
    }
    MIR_reg_t vdup32(MIR_op_t x) { return vfromi(enc([](a64::buffer &b) { b.dup_4s_w(0, 0); }), x); }
    MIR_reg_t vdup8(MIR_op_t x) { return vfromi(enc([](a64::buffer &b) { b.dup_16b_w(0, 0); }), x); }
    MIR_reg_t vdup16(MIR_op_t x) { return vfromi(enc([](a64::buffer &b) { b.dup_8h_w(0, 0); }), x); }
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
        loaded |= 1u << r;
    }
    // Before an instruction of a trace with no loop: the GPRs its rS/rD, rA and rB fields name, loaded
    // where not yet, by the form (named_gprs; more than it reads at times: a destination, an X-form
    // FPR's number; MIR drops a load nothing reads). Loaded at the entry, every live one held a
    // register from there to its first use, and MIR spilled them to its frame (it cannot reload
    // from the CPU). No instruction here reads a GPR outside those fields (lmw, stmw and the string
    // forms end a trace before them), and a call that changes one in memory is followed by its read
    // (emit_io).
    static u32 named_gprs(u32 w) {
        const u32 p = w >> 26, S = 1u << ((w >> 21) & 31), A = 1u << ((w >> 16) & 31), B = 1u << ((w >> 11) & 31);
        switch (p) {
        case 16: case 17: case 18: case 19: case 59: case 63: return 0; // branches, sc, the CR's, FP arithmetic
        case 48: case 49: case 50: case 51: case 52: case 53: case 54: case 55: return A; // FP loads, stores
        case 2: case 3: case 10: case 11: return A;                       // tdi, twi, cmpli, cmpi
        case 20: case 21: return S | A;                                   // rlwimi, rlwinm: rB's place the shift
        case 30: return ((w >> 1) & 0xf) >= 8 ? S | A | B : S | A;        // rldcl/rldcr by rB; the MD forms by sh
        case 4: case 23: case 31: return S | A | B;
        default: return p >= 7 ? S | A : S | A | B;                       // D and DS forms: rB's place the immediate
        }
    }
    void load_named(u32 word) {
        if (!lazy) return;
        for (u32 want = named_gprs(word) & ~loaded; want; want &= want - 1) {
            const u32 r = static_cast<u32>(std::countr_zero(want));
            I2(MIR_MOV, R(g[r]), M(MIR_T_I64, L.gpr + 8 * r, cpu));
            loaded |= 1u << r;
        }
    }
    MIR_op_t mode_word(MIR_reg_t v) { return sf ? R(v) : R(op2(MIR_EXT32, R(v))); }
    MIR_reg_t zext32(MIR_op_t v) { return op2(MIR_UEXT32, v); }
    MIR_reg_t sext32(MIR_op_t v) { return op2(MIR_EXT32, v); }

    void write_back() {
        for (u32 r = 0; r < 32; ++r)
            if (dirty >> r & 1) st(MIR_T_I64, L.gpr + 8 * r, cpu, R(g[r]));
        for (u32 r = 0; r < 32; ++r)
            if (fdirty >> r & 1) I2(MIR_DMOV, M(MIR_T_D, L.fpr + 8 * r, cpu), R(fr[r]));
        for (u32 k = 0; k < 128; ++k)
            if (vdirty[k / 64] >> (k % 64) & 1) I2(MIR_VMOV, VM(L.vr + 16 * k, cpu), R(vrv[k]));
    }
    // Out to the run loop at the `ret` stub (x30 the loop's): the budget back to the run state first.
    void leave() {
        if (!free) st(MIR_T_I64, L.rs_budget, rs, R(bud));
        const MIR_reg_t stub = op2(MIR_MOV, KU(reinterpret_cast<u64>(ret_stub())));
        put(MIR_new_insn(ctx, MIR_JRET, R(stub)));
    }
    // Out mid-segment: its charge back for the instruction at `index` and all after it (exact).
    void refund(u32 index) {
        if (seg >= counts.size() || counts[seg] <= index) return;
        if (!free) I3(MIR_ADD, R(bud), R(bud), K(counts[seg] - index));
        else if (block_count) st(MIR_T_I64, L.rs_count, rs, R(op3(MIR_ADD, R(ld(MIR_T_I64, L.rs_count, rs)), K(counts[seg] - index))));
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
    // x rotated left by a constant sh within a width (32: the low word's rotate; 64), masked by m (at
    // most the width's bits): a shift and the mask where m takes bits from one side of the rotate only
    // (the other side's bits never reach m), else both shifts. The direct tier's ror and and in two or
    // three of MIR's, not the doubled word's seven.
    MIR_reg_t rot_masked(MIR_reg_t x, u32 sh, u32 width, u64 m) {
        const u64 low = sh ? (1ull << sh) - 1 : 0; // the bits the rotate brings round from the top
        if (!sh) return op3(MIR_AND, R(x), KU(m));
        if (!(m & low)) return op3(MIR_AND, R(op3(MIR_LSH, R(x), K(sh))), KU(m));
        if (!(m & ~low)) return op3(MIR_AND, R(op3(MIR_URSH, R(x), K(width - sh))), KU(m));
        const MIR_reg_t top = width == 32 ? zext32(R(x)) : x;
        return op3(MIR_AND, R(op3(MIR_OR, R(op3(MIR_LSH, R(x), K(sh))), R(op3(MIR_URSH, R(top), K(width - sh))))), KU(m));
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
    static constexpr u32 FKEY = 128, VKEY = 256; // VKEY + k: VR k (the site's vkey k)
    MIR_reg_t key_var(u32 k) const { return k >= VKEY ? vrv[k - VKEY] : k >= FKEY ? fr[k - FKEY] : g[k]; }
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
        for (u32 k = 0; k < 128; ++k)
            if (vdirty[k / 64] >> (k % 64) & 1) ops.push_back(R(vrv[k])), s.order.push_back(VKEY + k);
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
    result emit_vmx(u32 op, std::string_view name, u32 index);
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
    void hand_over(u64 at);
};

// A device's access (the CI's I/O cell, the direct tier's machine path): the layout's io_access
// helper, called with the guest registers in memory (all written back first); rD of a load and an
// update form's rA read back from there. Where it does not complete, out at the instruction for
// the interpreter (it and everything after it refunded).
front::result front::emit_io(u32 op, u32 index) {
    static const bool no_call = std::getenv("XBOX360_JIT_NO_IO_CALL") != nullptr;
    access_desc k;
    if (no_call || !L.io_access || !describe_access(op, k)) return result::end_before;
    const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
    // A specialized access (io_spec, free running; the direct tier's): its address against the one
    // it was specialized at; where they match, the register's word in host memory read (acquire)
    // or, a task priority, written (release), with no call. Elsewhere, and where a task priority's
    // write lets a pending interrupt through, the machine's path below. (Acquire and release are a
    // full fence after the load and before the store here; the atomic updates CAS loops.)
    const io_spec spec = cur_spec;
    const auto offset_of = [&](const void *p) { return p ? static_cast<i64>(static_cast<const u8 *>(p) - static_cast<const u8 *>(spec.word)) : -1; };
    const i64 off_check = offset_of(spec.check), off_tally = offset_of(spec.tally);
    const bool iic_ok = (spec.kind == io_spec::READ || (off_check >= 0 && off_check < 4096 && off_check % 8 == 0)) &&
                        (!spec.tally || (off_tally >= 0 && off_tally < 4096 && off_tally % 4 == 0)) &&
                        ((spec.kind != io_spec::ACK && spec.kind != io_spec::EOI) || spec.tally);
    const bool shape_ok = spec.kind == io_spec::READ ? !k.store
                          : spec.kind == io_spec::ACK ? !k.store && !k.rev && !k.sign && k.size == 8
                                                      : k.store && !k.rev && k.size == 8;
    // XBOX360_JIT_MIR_SPEC=mask: only these kinds (bit 1 READ, 2 PRIORITY, 4 ACK, 8 EOI) take the
    // fast path (to bisect); default all.
    static const u32 spec_kinds = [] {
        const char *v = std::getenv("XBOX360_JIT_MIR_SPEC");
        return v ? static_cast<u32>(std::strtoul(v, nullptr, 0)) : 0xfu;
    }();
    const bool kind_on = spec.kind != io_spec::NONE && (spec_kinds >> (spec.kind - 1) & 1);
    const bool fast = free && kind_on && shape_ok && iic_ok && (spec.count == 1 || std::has_single_bit(spec.ea_stride));
    MIR_label_t spec_done{};
    if (fast) {
        spec_done = label();
        const MIR_label_t to_machine = label();
        const bool zero = ra == 0 && !k.update;
        const i64 disp = k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
        MIR_reg_t ea = zero ? op2(MIR_MOV, k.indexed ? R(g[rb]) : K(disp)) : op3(MIR_ADD, R(g[ra]), k.indexed ? R(g[rb]) : K(disp));
        if (!sf) ea = zext32(R(ea));
        MIR_reg_t word, index{};
        if (spec.count > 1) {
            // One of a run: the offset from the first, within the run and exactly on a register.
            const MIR_reg_t rel = op3(MIR_SUB, R(ea), KU(spec.ea));
            br3(MIR_UBGE, to_machine, R(rel), KU(static_cast<u64>(spec.count) * spec.ea_stride));
            br3(MIR_BNE, to_machine, R(op3(MIR_AND, R(rel), KU(spec.ea_stride - 1))), K(0));
            index = op3(MIR_URSH, R(rel), K(std::countr_zero(spec.ea_stride)));
            word = op3(MIR_ADD, R(op3(MIR_MUL, R(index), KU(spec.word_stride))), KU(reinterpret_cast<u64>(spec.word)));
        } else {
            br3(MIR_BNE, to_machine, R(ea), KU(spec.ea));
            word = op2(MIR_MOV, KU(reinterpret_cast<u64>(spec.word)));
        }
        const auto fence = [&] { put(MIR_new_insn(ctx, MIR_FENCE)); };
        // An atomic update of the 32-bit word at p: new = f(old), by compare and swap.
        const auto atomic32 = [&](MIR_reg_t p, auto &&f) {
            const MIR_label_t again = label();
            bind(again);
            const MIR_reg_t old = ld(MIR_T_U32, 0, p);
            const MIR_reg_t got = T();
            put(MIR_new_insn(ctx, MIR_CASALS, R(got), R(old), R(f(old)), M(MIR_T_U32, 0, p)));
            br3(MIR_BNE, again, R(got), R(old));
        };
        // An end of interrupt: one fewer in service (the thread's own count, so plain); with none,
        // the machine's path (it reports that).
        const auto end_of_interrupt = [&] {
            const MIR_reg_t n = ld(MIR_T_U32, off_tally, word);
            br3(MIR_BEQ, to_machine, R(n), K(0));
            st(MIR_T_U32, off_tally, word, R(op3(MIR_SUB, R(n), K(1))));
        };
        // The highest pending vector not fresh (bit 0 none), its bit; 0 where none.
        const auto pending = [&](bool skip_zero) {
            const MIR_reg_t chk = ld(MIR_T_I64, off_check, word);
            fence();
            MIR_reg_t p = op3(MIR_AND, R(chk), R(op3(MIR_XOR, R(op3(MIR_URSH, R(chk), K(32))), K(-1))));
            p = op3(MIR_AND, R(p), KU(skip_zero ? 0xfffffffeu : 0xffffffffu));
            return p;
        };
        if (spec.kind == io_spec::READ) {
            MIR_reg_t v = ld(k.size == 8 ? MIR_T_I64 : MIR_T_U32, 0, word);
            fence();
            if (k.rev) {
                if (k.size == 4) v = op2(MIR_BSWAP32, R(v));
                else if (k.size == 8) v = op2(MIR_BSWAP64, R(v));
            }
            if (k.sign && k.size == 4) v = sext32(R(v));
            wr(rd, R(v));
        } else if (spec.kind == io_spec::ACK) {
            // The highest pending vector above the task priority's low byte leaves pending (an atomic
            // clear), one more in service; else 0x7C.
            const MIR_reg_t result = op2(MIR_MOV, K(0x7c));
            const MIR_label_t none = label();
            const MIR_reg_t p = pending(true);
            br3(MIR_BEQ, none, R(p), K(0));
            const MIR_reg_t bit = op3(MIR_SUB, K(31), R(op2(MIR_CLZS, R(p))));
            const MIR_reg_t priority = op3(MIR_AND, R(ld(MIR_T_I64, 0, word)), K(0xff));
            fence();
            const MIR_reg_t vector = op3(MIR_LSH, R(bit), K(2));
            br3(MIR_UBLE, none, R(vector), R(priority));
            I2(MIR_MOV, R(result), R(vector));
            const MIR_reg_t mask = op3(MIR_LSH, K(1), R(bit));
            atomic32(op3(MIR_ADD, R(word), K(off_check)), [&](MIR_reg_t old) { return op3(MIR_AND, R(old), R(op3(MIR_XOR, R(mask), K(-1)))); });
            st(MIR_T_U32, off_tally, word, R(op3(MIR_ADD, R(ld(MIR_T_U32, off_tally, word)), K(1))));
            bind(none);
            wr(rd, R(result));
        } else if (spec.kind == io_spec::EOI) {
            end_of_interrupt();
        } else {
            if (spec.tally) end_of_interrupt(); // an end of interrupt that sets the priority
            // The highest pending vector not fresh, above the new priority's low byte: let through.
            const MIR_reg_t v = op2(MIR_MOV, R(g[rd]));
            const MIR_label_t none = label(), through = label();
            const MIR_reg_t p = pending(false);
            br3(MIR_BEQ, none, R(p), K(0));
            const MIR_reg_t vector = op3(MIR_LSH, R(op3(MIR_SUB, K(31), R(op2(MIR_CLZS, R(p))))), K(2));
            br3(MIR_UBGT, through, R(vector), R(op3(MIR_AND, R(v), K(0xff))));
            bind(none);
            fence();
            st(MIR_T_I64, 0, word, R(v));
            if (k.update) wr(ra, R(ea));
            jmp(spec_done);
            // An interrupt let through: the write, the thread's version incremented (so the loop looks
            // at the controller again), and out after the instruction for the loop to take it (exit
            // ee, as mtmsrd's).
            bind(through);
            fence();
            st(MIR_T_I64, 0, word, R(v));
            if (k.update) wr(ra, R(ea));
            MIR_reg_t signal = op2(MIR_MOV, KU(reinterpret_cast<u64>(spec.signal)));
            if (spec.count > 1) signal = op3(MIR_ADD, R(signal), R(op3(MIR_LSH, R(index), K(2))));
            atomic32(signal, [&](MIR_reg_t old) { return op3(MIR_ADD, R(old), K(1)); });
            write_back();
            leave_with(L.exit_ee, sf ? cia + 4 : ((cia + 4) & 0xffffffffull));
        }
        if (spec.kind != io_spec::PRIORITY) {
            if (k.update) wr(ra, R(ea));
            jmp(spec_done);
        }
        bind(to_machine);
    }
    write_back();
    if (!fast) dirty = 0; // (with a fast path beside it, the registers it left dirty stay so)
    const MIR_reg_t ok = call(L.io_access, {core_itself(), R(rs), KU(io_shape(op, k, sf))});
    const MIR_label_t completed = label();
    br3(MIR_BNES, completed, R(ok), K(0)); // a u32: x0's upper half is not the helper's
    refund(index);
    leave_with(L.exit_interp, cia);
    bind(completed);
    if (!k.store) I2(MIR_MOV, R(g[rd]), M(MIR_T_I64, L.gpr + 8 * rd, cpu));
    if (k.update) I2(MIR_MOV, R(g[ra]), M(MIR_T_I64, L.gpr + 8 * ra, cpu));
    if (spec_done) bind(spec_done);
    return result::done;
}

// The reservation (ppc_ops.cpp's reserve_load and store_conditional, the direct tier's): the
// load-and-reserve records the address (in the mode's width) and the value; the store-conditional,
// where its thread holds the reservation on that address, swaps the value read for its own if
// memory still holds it (one casal on the window, a site of its own: a fault there leaves the
// reservation as it was, for the interpreter's run of the instruction). CR0: EQ where stored, SO.
front::result front::emit_reservation(u32 op, std::string_view name, u32 index) {
    if (PPC::reserve_check()) return result::end_before; // XBOX360_RESERVE_CHECK: the interpreter's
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
        if (PPC::strong_order()) put(MIR_new_insn(ctx, MIR_FENCE)); // XBOX360_STRONG_ORDER's test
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
    // The wake on store-conditionals (PPC::store_wake_mask, set before any code is built), as the direct tier's: a
    // successful one calls into C while a thread is parked on a polled word, with the address as the reservation
    // holds it. (MIR keeps the trace's values across the call; the wake reads no guest register.)
    if (PPC::store_wake_mask) {
        const MIR_label_t no_wake = label();
        br3(MIR_BEQ, no_wake, R(stored), K(0));
        const MIR_reg_t mask_at = op2(MIR_MOV, KU(reinterpret_cast<u64>(PPC::store_wake_mask)));
        br3(MIR_BEQ, no_wake, R(ld(MIR_T_U32, 0, mask_at)), K(0));
        (void)call(reinterpret_cast<const void *>(PPC::store_wake), {KU(reinterpret_cast<u64>(PPC::store_wake_ctx)), R(key)});
        bind(no_wake);
    }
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
    if (waits && free) hand_over(trace_start);
    // XBOX360_GUEST_PROFILE: the trace's address again at each round, as the direct tier's.
    if (L.profile) st(MIR_T_U32, L.profile_pc, cpu, KU(trace_start & 0xffffffffull));
    if (free && X86_HOST) {
        // x86-64: no MIR_FAULT_STORE yet; the same store, marked (its fault's handler resumes at the
        // unwind stub, as the exceptional edge's never-taken path would).
        // Its address with core::leave_ask added (word_kicks).
        const MIR_reg_t ask = ld(MIR_T_I64, L.leave, cpu);
        const u32 id = site(0);
        I2(MIR_MOV, marked(MIR_new_mem_op(ctx, MIR_T_I64, 4096 * (1 + page) + 8, rs, ask, 1), id), R(ask));
        keep_alive(id);
        // Free running keeps no budget (bud is not loaded): round to the head, as below.
        jmp(head);
        return;
    } else if (free) {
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

// A spin hint's pauses (layout::spin_pause), for the hint met in a MIR block.
static u64 spin_pauses(u64 count) {
    for (; count; --count) {
#if defined(__x86_64__)
        __builtin_ia32_pause();
#endif
    }
    return 0;
}

// Where the machine says this thread's sibling on its host thread has work (core::spin_yield), out at `at` with the
// chunk ended, 2 noted for the machine, so the sibling runs rather than this spinning out its slice. Else nothing.
void front::hand_over(u64 at) {
    if (!L.spin_yield) return;
    const MIR_label_t stay = label();
    br3(MIR_BNE, stay, R(ld(MIR_T_U8, L.spin_yield, cpu)), K(1));
    st(MIR_T_U8, L.spin_yield, cpu, K(2));
    write_back();
    leave_with(L.exit_event, at);
    bind(stay);
}

// Whether a loop's trace only waits for another thread's store (or for time to pass): loads, compares, integer work and
// branches, no register's value kept from one round to the next. CoD2's main thread waits so for its render thread
// (0x82380114: lwz, cmpwi, bne), 5-11% of its time, its sibling's turn wanting the host thread.
static bool waits_only(const trace &t) {
    if (!t.loops) return false;
    struct use { u32 reads, writes; };
    std::vector<use> uses;
    for (const trace_segment &sg : t.segments)
        for (size_t i = 0; i < sg.words.size(); ++i) {
            const u32 op = sg.words[i], major = op >> 26, x = (op >> 1) & 0x3ff;
            const u32 d = 1u << f_rd(op), a = 1u << f_ra(op), b = 1u << f_rb(op), a0 = f_ra(op) ? a : 0;
            if (uses.size() >= 24 || (i < sg.io.size() && sg.io[i])) return false;
            use u{};
            switch (major) {
                case 10: case 11: u = {a, 0}; break;                                                   // cmpli, cmpi
                case 14: case 15: u = {a0, d}; break;                                                  // addi, addis
                case 16: if ((op & 1) || !((op >> 21) & 4)) return false; break;                       // bc on CR alone
                case 18: if (op & 1) return false; break;                                              // b
                case 19: if (x != 150) return false; break;                                            // isync
                case 20: u = {d | a, a}; break;                                                        // rlwimi
                case 21: case 24: case 25: case 26: case 27: case 28: case 29: u = {d, a}; break;      // rlwinm, ori ... andis.
                case 23: u = {d | b, a}; break;                                                        // rlwnm
                case 30: u = {d | (((op >> 2) & 7) == 3 ? a : 0) | (((op >> 4) & 1) ? b : 0), a}; break; // rld*
                case 32: case 34: case 40: case 42: u = {a0, d}; break;                                // lwz, lbz, lhz, lha
                case 58: if ((op & 3) == 1) return false; u = {a0, d}; break;                          // ld, lwa
                case 31:
                    switch (x) {
                        case 0: case 32: u = {a | b, 0}; break;                                        // cmp, cmpl
                        case 21: case 23: case 87: case 279: case 341: case 343: case 534: case 790: u = {a0 | b, d}; break; // loads
                        case 28: case 60: case 124: case 284: case 316: case 412: case 444: case 476: u = {d | b, a}; break; // logical
                        case 40: case 266: u = {a | b, d}; break;                                      // subf, add
                        case 26: case 58: case 922: case 954: case 986: u = {d, a}; break;             // cntlz*, exts*
                        case 598: case 854: break;                                                     // sync, eieio
                        case 339: case 371:                                                            // the time base
                            if (const u32 spr = ((op >> 16) & 31) | ((op >> 6) & 0x3e0); spr != 268 && spr != 269) return false;
                            u = {0, d};
                            break;
                        default: return false;
                    }
                    break;
                default: return false;
            }
            uses.push_back(u);
        }
    u32 all = 0, before = 0;
    for (const use &u : uses) all |= u.writes;
    for (const use &u : uses) {
        if (u.reads & all & ~before) return false;
        before |= u.writes;
    }
    return true;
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
    // XBOX360_JIT_MIR_BRANCH_CLEAN=1: a trace's branch stores the dirty FPRs and VRs first (the
    // direct tier's default since CoD2's screen-bounds loop, its cause not found), to compare.
    static const bool branch_clean = std::getenv("XBOX360_JIT_MIR_BRANCH_CLEAN") != nullptr;
    if (branch_clean && (has_follow || back)) {
        for (u32 r = 0; r < 32; ++r)
            if (fdirty >> r & 1) I2(MIR_DMOV, M(MIR_T_D, L.fpr + 8 * r, cpu), R(fr[r]));
        for (u32 k = 0; k < 128; ++k)
            if (vdirty[k / 64] >> (k % 64) & 1) I2(MIR_VMOV, VM(L.vr + 16 * k, cpu), R(vrv[k]));
        fdirty = 0, vdirty[0] = vdirty[1] = 0;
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
// Native code's calls into C (the report's): host calls, and VMX ops the interpreter's handler does.
std::atomic<u64> mir_host_calls{0}, mir_interpreter_calls{0};
u64 host_call_from_mir(core *c, u64 op, u64 cia, i64 *budget) {
    mir_host_calls.fetch_add(1, std::memory_order_relaxed);
    u64 fpcr = 0;
#if defined(__aarch64__)
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (fpcr & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(fpcr & ~(3ull << 22)));
#elif defined(__x86_64__)
    u32 mxcsr;
    asm volatile("stmxcsr %0" : "=m"(mxcsr));
    if (mxcsr & (3u << 13)) {
        const u32 nearest = mxcsr & ~(3u << 13);
        asm volatile("ldmxcsr %0" ::"m"(nearest));
    }
#endif
    u64 cycles = 0;
    native_host_call = true;
    const bool ran = run_host_call(*c, static_cast<u32>(op), cia, cycles);
    native_host_call = false;
    if (ran) *budget -= static_cast<i64>(cycles);
#if defined(__aarch64__)
    if (fpcr & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(fpcr));
#elif defined(__x86_64__)
    if (mxcsr & (3u << 13)) asm volatile("ldmxcsr %0" ::"m"(mxcsr));
#endif
    return ran ? 1 : 0;
}

// A pure VMX op's interpreter handler from MIR code, the host at nearest around it (VMX rounds so,
// and the chain may run in FPSCR[RN]'s mode), as the direct tier's call_interpreter.
u64 interpret_from_mir(core *c, u64 op, u64 exec) {
    mir_interpreter_calls.fetch_add(1, std::memory_order_relaxed);
    u64 fpcr = 0;
#if defined(__aarch64__)
    asm volatile("mrs %0, fpcr" : "=r"(fpcr));
    if (fpcr & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(fpcr & ~(3ull << 22)));
#elif defined(__x86_64__)
    u32 mxcsr;
    asm volatile("stmxcsr %0" : "=m"(mxcsr));
    if (mxcsr & (3u << 13)) {
        const u32 nearest = mxcsr & ~(3u << 13);
        asm volatile("ldmxcsr %0" ::"m"(nearest));
    }
#endif
    reinterpret_cast<void (*)(core &, u32)>(exec)(*c, static_cast<u32>(op));
#if defined(__aarch64__)
    if (fpcr & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(fpcr));
#elif defined(__x86_64__)
    if (mxcsr & (3u << 13)) asm volatile("ldmxcsr %0" ::"m"(mxcsr));
#endif
    return 0;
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

    // or r31,r31,r31, the very-low-priority hint at the top of the kernel's spin loops (the direct tier's): the same, its
    // pauses by a call (MIR has no such instruction; the kernel's loops are the direct tier's, so this is seldom met).
    if (op == 0x7ffffb78u) {
        if (L.spin_pause) (void)call(reinterpret_cast<const void *>(&spin_pauses), {KU(L.spin_pause)});
        if (free) hand_over(sf ? cia + 4 : ((cia + 4) & 0xffffffffull));
        return result::done;
    }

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
        // subf and neg with no carry: rB - rA and -rA (~rA + rB + 1 is three of MIR's).
        if (x.a == 1 && x.cin == 1 && !x.carry) {
            const MIR_reg_t v = x.b == 0 ? op3(MIR_SUB, R(g[rb]), R(g[ra])) : op2(MIR_NEG, R(g[ra]));
            wr(rd, R(v));
            if (rc) record(v);
            return result::done;
        }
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
        // A constant rotate under a mask within the low word (mb <= me): its shifts (rot_masked). A
        // mask that wraps takes the high word's bits too: the doubled word's rotate.
        MIR_reg_t v = name != "rlwnm" && mb <= me ? rot_masked(g[rd], (op >> 11) & 31, 32, m)
                                                  : op3(MIR_AND, R(rotl32(g[rd], n)), KU(m));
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
        MIR_reg_t v = by_reg ? op3(MIR_AND, R(rotl64(g[rd], R(g[rb]))), KU(m)) : rot_masked(g[rd], sh, 64, m);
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
        const MIR_reg_t ran = call(reinterpret_cast<const void *>(&host_call_from_mir), {core_itself(), KU(op), KU(cia), R(budget_at)});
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
        if (live_time_base && free && live_tb.anchor && L.tb_seen && !X86_HOST) {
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
            tb = call(L.read_tb, {core_itself()});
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
        if (PPC::strong_order()) put(MIR_new_insn(ctx, MIR_FENCE)); // XBOX360_STRONG_ORDER's test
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
    // FP and VMX, under the block's guard (only where the host can arm guard pages, as the direct
    // tier). VMX not yet on x86-64 (its emitter's are NEON words).
    if (L.guards) {
        if (fp_vars) {
            const result r = emit_fp(op, name, index);
            if (r != result::end_before) return r;
        }
        return X86_HOST && !host_vmx_lowering() ? result::end_before : emit_vmx(op, name, index);
    }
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
        // The fused forms on x86-64 need FMA3 (Haswell, Piledriver on): without it, the interpreter's.
        if (r && X86_HOST && (r->k == MADD || r->k == MSUB) && !host_has_fma()) return result::end_before;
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
        if (X86_HOST) {
            // cvttsd2si: 2^63 and above INT64_MIN, not saturated.
            const MIR_label_t in_range = label();
            br3(MIR_DBLT, in_range, R(v), KD(9223372036854775808.0));
            I2(MIR_MOV, R(x), K(INT64_MAX));
            bind(in_range);
        }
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

// The vector unit (VMX and VMX128), the direct tier's semantics op for op (ppc_jit.cpp emit_vmx,
// after ppc_vmx.cpp), its NEON through the MIR fork's raw ops on V128 variables. A VR lies as the
// direct tier keeps it: words in element order, each word host-endian, so a quadword in memory
// (big-endian) is its bytes rev32'd; a halfword element i is NEON lane i ^ 1, a byte i lane i ^ 3.
#define NE(call) enc([&](a64::buffer &b) { b.call; })
// XBOX360_JIT_SKIP=name,name,... (the direct tier's too): native code stops before those instructions.
bool mir_skipped(std::string_view name) {
    static const std::string list = [] {
        const char *v = std::getenv("XBOX360_JIT_SKIP");
        return v ? "," + std::string(v) + "," : std::string();
    }();
    return !list.empty() && list.find("," + std::string(name) + ",") != std::string::npos;
}

front::result front::emit_vmx(u32 op, std::string_view name, u32 index) {
    if (mir_skipped(name)) return result::end_before;
    const op_entry *e = PPC::decode(op);
    if (!e || name.empty() || (name[0] != 'v' && !name.starts_with("lv") && !name.starts_with("stv"))) return result::end_before;
    const op_id id = e->id;
    const bool v128 = vmx128(id);
    const std::string_view base = v128 ? name.substr(0, name.size() - 3) : name;
    const op_id bid = vmx_base(id);
    const u32 d = v128 ? (((op >> 21) & 31) | (((op >> 2) & 3) << 5)) : ((op >> 21) & 31);
    const u32 va = v128 ? (((op >> 16) & 31) | (((op >> 5) & 1) << 5) | (((op >> 10) & 1) << 6)) : ((op >> 16) & 31);
    const u32 vb = v128 ? (((op >> 11) & 31) | ((op & 3) << 5)) : ((op >> 11) & 31);
    const u32 ra = f_ra(op), rb = f_rb(op);
    using a64::buffer;
    const auto rev32 = [&](MIR_reg_t x) { return v1(NE(rev32_16b(0, 0)), x); };
    // (rA|0) + rB, and its window offset aligned down to the quadword.
    const auto ea_of = [&] { return ra == 0 ? op2(MIR_MOV, R(g[rb])) : op3(MIR_ADD, R(g[ra]), R(g[rb])); };
    const auto quad_offset = [&](MIR_reg_t ea) { return op3(MIR_AND, R(window_offset(ea)), KU(~15ull)); };
    // A quadword from the window, as it lies (big-endian bytes), its own site.
    const auto load_quad = [&](MIR_reg_t off) {
        const u32 id_ = site(index);
        const MIR_reg_t q = VT();
        I2(MIR_VMOV, R(q), marked(MIR_new_mem_op(ctx, MIR_T_V128, 0, win, off, 1), id_));
        keep_alive(id_);
        return q;
    };
    // CR6 for a vector compare's record form: 8 where every element is true, 2 where none is.
    const auto record_cr6 = [&](MIR_reg_t m) {
        const MIR_reg_t all = op3(MIR_EQ, R(op3(MIR_AND, R(vtoi(NE(fmov_w_s(0, 0)), v1(NE(uminv_16b(0, 0)), m))), K(0xff))), K(0xff));
        const MIR_reg_t none = op3(MIR_EQ, R(op3(MIR_AND, R(vtoi(NE(fmov_w_s(0, 0)), v1(NE(umaxv_16b(0, 0)), m))), K(0xff))), K(0));
        st(MIR_T_U8, L.crf + 6, cpu, R(op3(MIR_OR, R(op3(MIR_LSH, R(all), K(3))), R(op3(MIR_LSH, R(none), K(1))))));
        cmp[6].valid = false;
    };
    // VSCR[SAT] |= where any byte of m is non-zero.
    const auto sat_if_any = [&](MIR_reg_t m) {
        const MIR_reg_t any = op3(MIR_NE, R(op3(MIR_AND, R(vtoi(NE(fmov_w_s(0, 0)), v1(NE(umaxv_16b(0, 0)), m))), K(0xff))), K(0));
        st(MIR_T_U32, L.vscr, cpu, R(op3(MIR_OR, R(ld(MIR_T_U32, L.vscr, cpu)), R(any))));
    };

    // Loads (lvebx, lvehx and lvewx load the whole aligned quadword: Xenia's choice, as ppc_vmx.cpp).
    // lvewx128 too (the interpreter's lvx_ into a VMX128 register, as lvx128).
    if (bid == op_id::lvx || bid == op_id::lvxl || bid == op_id::lvewx || (!v128 && (id == op_id::lvebx || id == op_id::lvehx))) {
        uses_vec = true;
        vset(d, rev32(load_quad(quad_offset(ea_of()))));
        return result::done;
    }
    if (bid == op_id::stvx || bid == op_id::stvxl) {
        uses_vec = true;
        const MIR_reg_t off = quad_offset(ea_of());
        const MIR_reg_t v = rev32(vget(d)); // made before the site
        const u32 id_ = site(index);
        I2(MIR_VMOV, marked(MIR_new_mem_op(ctx, MIR_T_V128, 0, win, off, 1), id_), R(v));
        keep_alive(id_);
        return result::done;
    }
    // lvsl/lvsr: the permute control, bytes sh + i (or 16 - sh + i) in big-endian order.
    if (bid == op_id::lvsl || bid == op_id::lvsr) {
        uses_vec = true;
        MIR_reg_t sh = op3(MIR_AND, R(ea_of()), K(15));
        if (bid == op_id::lvsr) sh = op3(MIR_SUB, K(16), R(sh));
        // Bytes 0..15 as the register holds them: each word's bytes reversed.
        vset(d, v2(NE(add_16b(0, 0, 0)), vconst(0x0405060700010203ull, 0x0c0d0e0f08090a0bull), vdup8(R(sh))));
        return result::done;
    }
    // lvlx/lvrx: the quadword's bytes from the address on, at the left (lvlx), or those before it, at
    // the right (lvrx); zeros elsewhere: a tbl with indices i + sh (lvlx) or i + sh - 16 (lvrx).
    if (bid == op_id::lvlx || bid == op_id::lvlxl || bid == op_id::lvrx || bid == op_id::lvrxl) {
        uses_vec = true;
        const MIR_reg_t ea = ea_of();
        MIR_reg_t sh = op3(MIR_AND, R(ea), K(15));
        if (base[2] == 'r') sh = op3(MIR_SUB, R(sh), K(16));
        const MIR_reg_t q = load_quad(quad_offset(ea));
        const MIR_reg_t idx = v2(NE(add_16b(0, 0, 0)), vconst(0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull), vdup8(R(sh)));
        vset(d, rev32(v2(NE(tbl_16b(0, 0, 0)), q, idx)));
        return result::done;
    }
    // Element-wise integer ops: one NEON op each (a VR's bytes lie each word reversed, which an
    // element-wise op does not see). A saturating one also sets VSCR[SAT] where any element
    // saturated: the wrapping result beside it, compared.
    if (!v128) {
        struct vop { op_id id; u32 enc, size, wrap; };
        static constexpr vop ops[] = {
            {op_id::vaddubm, buffer::V_ADD, 0, 0}, {op_id::vadduhm, buffer::V_ADD, 1, 0},
            {op_id::vsububm, buffer::V_SUB, 0, 0}, {op_id::vsubuhm, buffer::V_SUB, 1, 0}, {op_id::vsubuwm, buffer::V_SUB, 2, 0},
            {op_id::vaddubs, buffer::V_UQADD, 0, buffer::V_ADD}, {op_id::vadduhs, buffer::V_UQADD, 1, buffer::V_ADD},
            {op_id::vadduws, buffer::V_UQADD, 2, buffer::V_ADD}, {op_id::vaddsbs, buffer::V_SQADD, 0, buffer::V_ADD},
            {op_id::vaddshs, buffer::V_SQADD, 1, buffer::V_ADD}, {op_id::vaddsws, buffer::V_SQADD, 2, buffer::V_ADD},
            {op_id::vsububs, buffer::V_UQSUB, 0, buffer::V_SUB}, {op_id::vsubuhs, buffer::V_UQSUB, 1, buffer::V_SUB},
            {op_id::vsubuws, buffer::V_UQSUB, 2, buffer::V_SUB}, {op_id::vsubsbs, buffer::V_SQSUB, 0, buffer::V_SUB},
            {op_id::vsubshs, buffer::V_SQSUB, 1, buffer::V_SUB}, {op_id::vsubsws, buffer::V_SQSUB, 2, buffer::V_SUB},
            {op_id::vmaxub, buffer::V_UMAX, 0, 0}, {op_id::vmaxuh, buffer::V_UMAX, 1, 0}, {op_id::vmaxsb, buffer::V_SMAX, 0, 0},
            {op_id::vmaxsh, buffer::V_SMAX, 1, 0}, {op_id::vminub, buffer::V_UMIN, 0, 0}, {op_id::vminuh, buffer::V_UMIN, 1, 0},
            {op_id::vminsb, buffer::V_SMIN, 0, 0}, {op_id::vminsh, buffer::V_SMIN, 1, 0},
            {op_id::vavgub, buffer::V_URHADD, 0, 0}, {op_id::vavguh, buffer::V_URHADD, 1, 0}, {op_id::vavguw, buffer::V_URHADD, 2, 0},
            {op_id::vavgsb, buffer::V_SRHADD, 0, 0}, {op_id::vavgsh, buffer::V_SRHADD, 1, 0}, {op_id::vavgsw, buffer::V_SRHADD, 2, 0},
            {op_id::vcmpequb, buffer::V_CMEQ, 0, 0}, {op_id::vcmpequh, buffer::V_CMEQ, 1, 0}, {op_id::vcmpequw, buffer::V_CMEQ, 2, 0},
            {op_id::vcmpgtub, buffer::V_CMHI, 0, 0}, {op_id::vcmpgtuh, buffer::V_CMHI, 1, 0}, {op_id::vcmpgtuw, buffer::V_CMHI, 2, 0},
            {op_id::vcmpgtsb, buffer::V_CMGT, 0, 0}, {op_id::vcmpgtsh, buffer::V_CMGT, 1, 0}, {op_id::vcmpgtsw, buffer::V_CMGT, 2, 0},
        };
        for (const vop &o : ops) {
            if (id != o.id) continue;
            if (o.wrap && !L.vscr) return result::end_before;
            uses_vec = true;
            // (x and y are the VRs' own variables: everything read from them before vD is written,
            // which may be one of them.)
            const MIR_reg_t x = vget(va), y = vget(vb);
            const MIR_reg_t r = v2(NE(v3(o.enc, o.size, 0, 0, 0)), x, y);
            if (o.wrap) {
                const MIR_reg_t w = v2(NE(v3(o.wrap, o.size, 0, 0, 0)), x, y);
                sat_if_any(v1(NE(not_16b(0, 0)), v2(NE(v3(buffer::V_CMEQ, o.size, 0, 0, 0)), r, w)));
            }
            vset(d, r);
            if ((o.enc == buffer::V_CMEQ || o.enc == buffer::V_CMHI || o.enc == buffer::V_CMGT) && (op & 0x400)) record_cr6(r);
            return result::done;
        }
    }
    if (bid == op_id::vand || bid == op_id::vandc || bid == op_id::vor || bid == op_id::vnor || bid == op_id::vxor) {
        uses_vec = true;
        const MIR_reg_t x = vget(va), y = vget(vb);
        MIR_reg_t r;
        if (bid == op_id::vand) r = v2(NE(and_16b(0, 0, 0)), x, y);
        else if (bid == op_id::vandc) r = v2(NE(bic_16b(0, 0, 0)), x, y);
        else if (bid == op_id::vor) r = v2(NE(orr_16b(0, 0, 0)), x, y);
        else if (bid == op_id::vxor) r = v2(NE(eor_16b(0, 0, 0)), x, y);
        else r = v1(NE(not_16b(0, 0)), v2(NE(orr_16b(0, 0, 0)), x, y));
        vset(d, r);
        return result::done;
    }
    // vspltw: vB's word UIMM (Book I: the vA field; VMX128: bits 16-20) in every word.
    if (bid == op_id::vspltw) {
        uses_vec = true;
        const u32 element = ((op >> 16) & 31) % 4;
        vset(d, v1(NE(dup_4s_lane(0, 0, element)), vget(vb)));
        return result::done;
    }
    // vspltisw: SIMM (the same field, sign-extended) in every word.
    if (bid == op_id::vspltisw) {
        uses_vec = true;
        const i32 imm = static_cast<i32>(((op >> 16) & 31) << 27) >> 27;
        vset(d, vdup32(KU(static_cast<u32>(imm))));
        return result::done;
    }
    // vsel: vA's bits where vC's are clear, vB's where set (a bsl with vC as the mask); vsel128's mask
    // is vD's old value.
    if (bid == op_id::vsel) {
        uses_vec = true;
        const MIR_reg_t mask = vget(v128 ? d : (op >> 6) & 31);
        vset(d, v2t(NE(bsl_16b(0, 0, 0)), mask, vget(vb), vget(va)));
        return result::done;
    }
    // vcmpequw128 (cmp_eq on words), its record form's CR6 by bit 6.
    if (id == op_id::vcmpequw128) {
        uses_vec = true;
        const MIR_reg_t r = v2(NE(v3(buffer::V_CMEQ, 2, 0, 0, 0)), vget(va), vget(vb));
        vset(d, r);
        if (op & 0x40) record_cr6(r);
        return result::done;
    }
    // vmrghh/vmrglh/vmrghb/vmrglb: zip1 or zip2 in element order (rev32 there and back).
    if (bid == op_id::vmrghh || bid == op_id::vmrglh || bid == op_id::vmrghb || bid == op_id::vmrglb) {
        uses_vec = true;
        const bool bytes = base.back() == 'b';
        const auto order = [&](MIR_reg_t x) { return bytes ? rev32(x) : v1(NE(rev32_8h(0, 0)), x); };
        const MIR_reg_t r = v2(NE(v3(base[4] == 'h' ? buffer::V_ZIP1 : buffer::V_ZIP2, bytes ? 0 : 1, 0, 0, 0)), order(vget(va)), order(vget(vb)));
        vset(d, order(r));
        return result::done;
    }
    // vrlh/vrlb: each element rotated left by its vB element's low bits (n): ushl by n and n - w. (x86-64 has no
    // variable byte or halfword shift before AVX-512: vrlb the interpreter's there; vrlh through words, below.)
    if (bid == op_id::vrlb && X86_HOST) return result::end_before;
    // x86-64's vrlh: each word's two halfwords apart, each copied into both halves of a word (h:h), shifted left by its
    // own count as a word (AVX2's vpsllvd): the rotated halfword is then the word's upper half. Per halfword position,
    // so the same in any lane layout vA and vB share. (The kernel's 0x80131764: 86% of CoD2's exits at the end of a run.)
    if (bid == op_id::vrlh && X86_HOST) {
        uses_vec = true;
        const MIR_reg_t x = vget(va), b = vget(vb);
        const MIR_reg_t low_half = vconst(0x0000ffff0000ffffull, 0x0000ffff0000ffffull);
        const MIR_reg_t high_half = vconst(0xffff0000ffff0000ull, 0xffff0000ffff0000ull);
        const MIR_reg_t nibble = vconst(0x0000000f0000000full, 0x0000000f0000000full);
        const MIR_reg_t low2 = v2(NE(orr_16b(0, 0, 0)), v2(NE(and_16b(0, 0, 0)), x, low_half), v1(NE(shl_4s(0, 0, 16)), x));
        const MIR_reg_t high2 = v2(NE(orr_16b(0, 0, 0)), v2(NE(and_16b(0, 0, 0)), x, high_half), v1(NE(ushr_4s(0, 0, 16)), x));
        const MIR_reg_t n_low = v2(NE(and_16b(0, 0, 0)), b, nibble);
        const MIR_reg_t n_high = v2(NE(and_16b(0, 0, 0)), v1(NE(ushr_4s(0, 0, 16)), b), nibble);
        const MIR_reg_t low = v1(NE(ushr_4s(0, 0, 16)), v2(NE(ushl_4s(0, 0, 0)), low2, n_low));
        const MIR_reg_t high = v2(NE(and_16b(0, 0, 0)), v2(NE(ushl_4s(0, 0, 0)), high2, n_high), high_half);
        vset(d, v2(NE(orr_16b(0, 0, 0)), high, low));
        return result::done;
    }
    if (bid == op_id::vrlh || bid == op_id::vrlb) {
        uses_vec = true;
        const bool bytes = bid == op_id::vrlb;
        const u32 size = bytes ? 0 : 1, w = bytes ? 8 : 16;
        const auto dup = [&](u32 v) { return bytes ? vdup8(K(v)) : vdup16(K(v)); };
        const MIR_reg_t x = vget(va);
        const MIR_reg_t n = v2(NE(and_16b(0, 0, 0)), vget(vb), dup(w - 1));
        const MIR_reg_t left = v2(NE(v3(buffer::V_USHL, size, 0, 0, 0)), x, n);
        const MIR_reg_t back = v2(NE(v3(buffer::V_USHL, size, 0, 0, 0)), x, v2(NE(v3(buffer::V_SUB, size, 0, 0, 0)), n, dup(w)));
        vset(d, v2(NE(orr_16b(0, 0, 0)), left, back));
        return result::done;
    }
    // Word-lane integer ops: a register's lane i is its word i, so these are NEON's .4s forms.
    if (bid == op_id::vadduwm || bid == op_id::vmaxuw || bid == op_id::vminuw || bid == op_id::vmaxsw || bid == op_id::vminsw ||
        bid == op_id::vslw || bid == op_id::vsrw || bid == op_id::vsraw || bid == op_id::vmrghw || bid == op_id::vmrglw) {
        uses_vec = true;
        const MIR_reg_t x = vget(va), y = vget(vb);
        MIR_reg_t r;
        if (bid == op_id::vadduwm) r = v2(NE(add_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vmaxuw) r = v2(NE(umax_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vminuw) r = v2(NE(umin_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vmaxsw) r = v2(NE(smax_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vminsw) r = v2(NE(smin_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vmrghw) r = v2(NE(zip1_4s(0, 0, 0)), x, y);
        else if (bid == op_id::vmrglw) r = v2(NE(zip2_4s(0, 0, 0)), x, y);
        else {
            // By each word of vB modulo 32: its low five bits, negated for the right shifts.
            MIR_reg_t n = v2(NE(and_16b(0, 0, 0)), y, vdup32(K(31)));
            if (bid != op_id::vslw) n = v1(NE(neg_4s(0, 0)), n);
            r = bid == op_id::vsraw ? v2(NE(sshl_4s(0, 0, 0)), x, n) : v2(NE(ushl_4s(0, 0, 0)), x, n);
        }
        vset(d, r);
        return result::done;
    }
    // vpermwi128: word i of vD is word (PERM >> (6 - 2i)) & 3 of vB: a tbl with constant indices.
    if (id == op_id::vpermwi128) {
        uses_vec = true;
        const u32 perm = ((op >> 16) & 31) | (((op >> 6) & 7) << 5);
        u64 half[2] = {0, 0};
        for (u32 i = 0; i < 4; ++i) {
            const u32 w = (perm >> (6 - 2 * i)) & 3;
            for (u32 k = 0; k < 4; ++k) half[i / 2] |= static_cast<u64>(4 * w + k) << (8 * (4 * (i % 2) + k));
        }
        vset(d, v2(NE(tbl_16b(0, 0, 0)), vget(vb), vconst(half[0], half[1])));
        return result::done;
    }
    // vperm: byte i of vD is byte (vC's byte i & 31) of vA then vB, big-endian. The direct tier's
    // tbl2 needs its two table registers consecutive, which MIR does not promise: two tbls, vA's by
    // the index and vB's by the index - 16 (each out of range gives 0 where the other's is in), ORed.
    // vperm128 (VX128_2): the same, vC in bits 6-8 (v0-v7).
    if (bid == op_id::vperm) {
        uses_vec = true;
        const u32 vc = v128 ? (op >> 6) & 7 : (op >> 6) & 31;
        const MIR_reg_t idx = v2(NE(and_16b(0, 0, 0)), rev32(vget(vc)), vdup8(K(31)));
        const MIR_reg_t from_a = v2(NE(tbl_16b(0, 0, 0)), rev32(vget(va)), idx);
        const MIR_reg_t from_b = v2(NE(tbl_16b(0, 0, 0)), rev32(vget(vb)), v2(NE(v3(buffer::V_SUB, 0, 0, 0, 0)), idx, vdup8(K(16))));
        vset(d, rev32(v2(NE(orr_16b(0, 0, 0)), from_a, from_b)));
        return result::done;
    }
    // vslo/vsro: vA shifted by whole octets, (vB's byte 15 >> 3) & 15 of them, zeros in: a tbl of the
    // big-endian bytes with indices i + n or i - n (those out of range the zeros).
    if (bid == op_id::vslo || bid == op_id::vsro) {
        uses_vec = true;
        MIR_reg_t n = op3(MIR_AND, R(op3(MIR_URSH, R(vtoi(NE(umov_s3(0, 0)), vget(vb))), K(3))), K(15));
        if (bid == op_id::vsro) n = op2(MIR_NEG, R(n));
        const MIR_reg_t idx = v2(NE(add_16b(0, 0, 0)), vconst(0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull), vdup8(R(n)));
        vset(d, rev32(v2(NE(tbl_16b(0, 0, 0)), rev32(vget(va)), idx)));
        return result::done;
    }
    // vrlimi128: vB rotated left by z words, the words IMM selects (bit 3 word 0 ... bit 0 word 3)
    // put into vD.
    if (id == op_id::vrlimi128) {
        uses_vec = true;
        const u32 mask = (op >> 16) & 15, z = (op >> 6) & 3;
        MIR_reg_t b = vget(vb);
        if (z) b = v2(NE(ext_16b(0, 0, 0, 4 * z)), b, b);
        u64 lo = 0, hi = 0;
        if (mask & 8) lo |= 0xffffffffull;
        if (mask & 4) lo |= 0xffffffff00000000ull;
        if (mask & 2) hi |= 0xffffffffull;
        if (mask & 1) hi |= 0xffffffff00000000ull;
        vset(d, v2t(NE(bsl_16b(0, 0, 0)), vconst(lo, hi), b, vget(d)));
        return result::done;
    }
    // ---- The rest, ported with numbered slots (the direct tier's scratch numbers) ----
    // x.q[n] is slot n's current value; each op gives its destination slot a new MIR value, so a
    // sequence reads as the direct tier's. The *t forms read their destination (bsl, ins, xtn2,
    // fmla).
    struct slots {
        front &c;
        MIR_reg_t q[32]{};
        void o1(u32 e, u32 dd, u32 n) { q[dd] = c.v1(e, q[n]); }
        void o2(u32 e, u32 dd, u32 n, u32 m) { q[dd] = c.v2(e, q[n], q[m]); }
        void o1t(u32 e, u32 dd, u32 n) { q[dd] = c.v1t(e, q[dd], q[n]); }
        void o2t(u32 e, u32 dd, u32 n, u32 m) { q[dd] = c.v2t(e, q[dd], q[n], q[m]); }
        void o0(u32 e, u32 dd) { q[dd] = c.v0(e); }
        void splat(u32 dd, u32 value) { q[dd] = c.vdup32(c.KU(value)); }
    } x{*this};
    // A denormal lane to a zero of its sign (slots 28-31 scratch: 30 the exponent mask, 31 the sign).
    const auto flush = [&](u32 r) {
        x.splat(30, 0x7f800000u);
        x.splat(31, 0x80000000u);
        x.o2(NE(and_16b(0, 0, 0)), 29, r, 30);
        x.o1(NE(cmeq0_4s(0, 0)), 29, 29);
        x.o2(NE(and_16b(0, 0, 0)), 28, r, 31);
        x.o2t(NE(bsl_16b(0, 0, 0)), 29, 28, r);
        x.q[r] = x.q[29];
    };
    // VMX arithmetic rounds to nearest whatever FPSCR[RN] says: around it, the FPCR's mode cleared
    // where the chain runs another (and put back after).
    MIR_reg_t fpcr_kept{}, fpcr_mode{};
    const auto nearest_begin = [&] {
        fpcr_kept = T();
        put(MIR_new_insn(ctx, MIR_FPCTL, R(fpcr_kept)));
        fpcr_mode = op3(MIR_AND, R(fpcr_kept), KU(HOST_RMODE));
        const MIR_label_t skip = label();
        br3(MIR_BEQ, skip, R(fpcr_mode), K(0));
        put(MIR_new_insn(ctx, MIR_FPCTLSET, R(op3(MIR_AND, R(fpcr_kept), KU(~HOST_RMODE)))));
        bind(skip);
    };
    const auto nearest_end = [&] {
        const MIR_label_t skip = label();
        br3(MIR_BEQ, skip, R(fpcr_mode), K(0));
        put(MIR_new_insn(ctx, MIR_FPCTLSET, R(fpcr_kept)));
        bind(skip);
    };
    // Floating point (ppc_vmx.cpp's fp2/fp3 and the dot products), in non-Java mode: a denormal
    // input or result a zero of its sign (lane masks, after rounding, as the C code decides). The
    // multiply-adds round the product to single before adding.
    {
        enum { none, ADD, SUB, MUL, MADD, NMSUB, MSUM3, MSUM4, RECIP, RSQRT } k = none;
        u32 xa = va, ya = vb, za = vb;
        const u32 vc = (op >> 6) & 31;
        if (bid == op_id::vaddfp) k = ADD;
        else if (bid == op_id::vsubfp) k = SUB;
        else if (id == op_id::vmulfp128) k = MUL;
        else if (id == op_id::vmaddfp) k = MADD, xa = va, ya = vc, za = vb;
        else if (id == op_id::vnmsubfp) k = NMSUB, xa = va, ya = vc, za = vb;
        else if (id == op_id::vmaddfp128) k = MADD, xa = va, ya = vb, za = d;
        else if (id == op_id::vmaddcfp128) k = MADD, xa = va, ya = d, za = vb;
        else if (id == op_id::vnmsubfp128) k = NMSUB, xa = va, ya = vb, za = d;
        else if (id == op_id::vmsum3fp128) k = MSUM3;
        else if (id == op_id::vmsum4fp128) k = MSUM4;
        else if (bid == op_id::vrefp) k = RECIP, xa = vb, ya = vb;
        else if (bid == op_id::vrsqrtefp) k = RSQRT, xa = vb, ya = vb;
        if (k != none) {
            uses_vec = true;
            x.q[0] = vget(xa);
            x.q[1] = vget(ya);
            if (k == MADD || k == NMSUB) x.q[3] = vget(za);
            flush(0);
            flush(1);
            if (k == MADD || k == NMSUB) flush(3);
            nearest_begin();
            if (k == RECIP || k == RSQRT) {
                if (k == RSQRT) x.o1(NE(fsqrt_4s(0, 0)), 0, 0);
                x.o0(NE(fmov_4s_one(0)), 2);
                x.o2(NE(fdiv_4s(0, 0, 0)), 2, 2, 0);
            } else if (k == ADD) x.o2(NE(fadd_4s(0, 0, 0)), 2, 0, 1);
            else if (k == SUB) x.o2(NE(fsub_4s(0, 0, 0)), 2, 0, 1);
            else if (k == MUL) x.o2(NE(fmul_4s(0, 0, 0)), 2, 0, 1);
            else if (k == MADD || k == NMSUB) {
                x.o2(NE(fmul_4s(0, 0, 0)), 2, 0, 1);
                if (k == MADD) x.o2(NE(fadd_4s(0, 0, 0)), 2, 2, 3);
                else {
                    x.o1(NE(fneg_4s(0, 0)), 3, 3);
                    x.o2(NE(fadd_4s(0, 0, 0)), 2, 2, 3);
                    x.o1(NE(fneg_4s(0, 0)), 2, 2);
                }
            } else {
                // Each product flushed, a three-term sum's fourth +0; (p0 + p1) + (p2 + p3) splatted.
                x.o2(NE(fmul_4s(0, 0, 0)), 2, 0, 1);
                flush(2);
                if (k == MSUM3) x.q[2] = vfromit(NE(ins_s3(0, 0)), x.q[2], K(0));
                x.o2(NE(faddp_4s(0, 0, 0)), 2, 2, 2);
                x.o2(NE(faddp_4s(0, 0, 0)), 2, 2, 2);
                x.o1(NE(dup_4s_lane(0, 0, 0)), 2, 2);
            }
            nearest_end();
            flush(2);
            vset(d, x.q[2]);
            return result::done;
        }
    }
    // Float compares (each input flushed; NaN compares false), with the record form's CR6.
    if (bid == op_id::vcmpeqfp || bid == op_id::vcmpgefp || bid == op_id::vcmpgtfp) {
        uses_vec = true;
        x.q[0] = vget(va);
        x.q[1] = vget(vb);
        flush(0);
        flush(1);
        if (bid == op_id::vcmpeqfp) x.o2(NE(fcmeq_4s(0, 0, 0)), 2, 0, 1);
        else if (bid == op_id::vcmpgefp) x.o2(NE(fcmge_4s(0, 0, 0)), 2, 0, 1);
        else x.o2(NE(fcmgt_4s(0, 0, 0)), 2, 0, 1);
        vset(d, x.q[2]);
        if (op & (v128 ? 0x40u : 0x400u)) record_cr6(x.q[2]);
        return result::done;
    }
    // vrfin/vrfiz/vrfip/vrfim: each input's denormal a zero of its sign; no result is a denormal.
    if (bid == op_id::vrfin || bid == op_id::vrfiz || bid == op_id::vrfip || bid == op_id::vrfim) {
        uses_vec = true;
        x.q[0] = vget(vb);
        flush(0);
        const char m = base[4];
        if (m == 'n') x.o1(NE(frintn_4s(0, 0)), 2, 0);
        else if (m == 'z') x.o1(NE(frintz_4s(0, 0)), 2, 0);
        else if (m == 'p') x.o1(NE(frintp_4s(0, 0)), 2, 0);
        else x.o1(NE(frintm_4s(0, 0)), 2, 0);
        vset(d, x.q[2]);
        return result::done;
    }
    // vmaxfp/vminfp: each input's denormal a zero of its sign; a NaN operand gives that NaN quieted,
    // vA's first; +0 above -0 (the host's fmax and fmin for the rest).
    if (bid == op_id::vmaxfp || bid == op_id::vminfp) {
        uses_vec = true;
        x.q[0] = vget(va);
        x.q[1] = vget(vb);
        flush(0);
        flush(1);
        if (bid == op_id::vmaxfp) x.o2(NE(fmax_4s(0, 0, 0)), 2, 0, 1);
        else x.o2(NE(fmin_4s(0, 0, 0)), 2, 0, 1);
        x.o0(NE(movi_4s(0, 0x40, 16)), 5); // the quiet bit
        x.o2(NE(fcmeq_4s(0, 0, 0)), 3, 1, 1);
        x.o2(NE(orr_16b(0, 0, 0)), 4, 1, 5);
        x.o2t(NE(bsl_16b(0, 0, 0)), 3, 2, 4);
        x.o2(NE(fcmeq_4s(0, 0, 0)), 2, 0, 0);
        x.o2(NE(orr_16b(0, 0, 0)), 4, 0, 5);
        x.o2t(NE(bsl_16b(0, 0, 0)), 2, 3, 4);
        vset(d, x.q[2]);
        return result::done;
    }
    // vexptefp and vlogefp (and their VMX128 forms): ppc_vmx.cpp's estimate_exp2 and estimate_log2,
    // operation for operation: the inputs flushed, the polynomials' multiply-adds fused (fmla), the
    // special lanes chosen by masks, the result flushed.
    if (bid == op_id::vexptefp || bid == op_id::vlogefp) {
        uses_vec = true;
        const auto horner = [&](u32 q, u32 t, u32 c, std::initializer_list<u32> coefficients) {
            for (u32 kk : coefficients) {
                x.splat(c, kk);
                x.o2t(NE(fmla_4s(0, 0, 0)), c, q, t);
                std::swap(q, c);
            }
            return q;
        };
        const auto fbits = [](float f) { return std::bit_cast<u32>(f); };
        x.q[0] = vget(vb);
        flush(0);
        nearest_begin();
        u32 r;
        if (bid == op_id::vexptefp) {
            x.splat(6, fbits(0.5f));
            x.o2(NE(fadd_4s(0, 0, 0)), 1, 0, 6);
            x.o1(NE(frintm_4s(0, 0)), 1, 1); // n
            x.o2(NE(fsub_4s(0, 0, 0)), 2, 0, 1); // f
            x.splat(3, fbits(1.535336188319500E-4f));
            const u32 q = horner(3, 2, 4, {fbits(1.339887440266574E-3f), fbits(9.618437357674640E-3f), fbits(5.550332471162809E-2f),
                                           fbits(2.402264791363012E-1f), fbits(6.931472028550421E-1f), fbits(1.0f)});
            x.o1(NE(fcvtzs_4s(0, 0)), 1, 1);
            x.o1(NE(shl_4s(0, 0, 23)), 1, 1);
            x.o2(NE(add_4s(0, 0, 0)), q, q, 1); // p's exponent plus n
            x.splat(5, fbits(128.0f));
            x.o2(NE(fcmge_4s(0, 0, 0)), 5, 0, 5);
            x.splat(6, 0x7f800000u);
            x.o2t(NE(bsl_16b(0, 0, 0)), 5, 6, q); // x >= 128: +inf
            x.splat(6, fbits(-126.0f));
            x.o2(NE(fcmgt_4s(0, 0, 0)), 6, 6, 0);
            x.o2(NE(bic_16b(0, 0, 0)), 5, 5, 6); // x < -126: +0
            r = 5;
        } else {
            x.o1(NE(ushr_4s(0, 0, 23)), 1, 0);
            x.splat(7, 0xff);
            x.o2(NE(and_16b(0, 0, 0)), 1, 1, 7);
            x.splat(7, 127);
            x.o2(NE(sub_4s(0, 0, 0)), 1, 1, 7); // e
            x.splat(7, 0x007fffffu);
            x.o2(NE(and_16b(0, 0, 0)), 2, 0, 7);
            x.splat(7, 0x3f800000u);
            x.o2(NE(orr_16b(0, 0, 0)), 2, 2, 7); // the mantissa in [1, 2)
            x.splat(7, 0x3fb504f3u);
            x.o2(NE(fcmgt_4s(0, 0, 0)), 3, 2, 7); // above sqrt(2): halved, e + 1
            x.splat(7, 0x00800000u);
            x.o2(NE(and_16b(0, 0, 0)), 4, 3, 7);
            x.o2(NE(sub_4s(0, 0, 0)), 2, 2, 4);
            x.o2(NE(sub_4s(0, 0, 0)), 1, 1, 3);
            x.o1(NE(scvtf_4s(0, 0)), 1, 1);
            x.splat(7, fbits(1.0f));
            x.o2(NE(fsub_4s(0, 0, 0)), 3, 2, 7); // t
            x.o2(NE(fmul_4s(0, 0, 0)), 4, 3, 3); // z
            x.splat(5, fbits(7.0376836292E-2f));
            const u32 q = horner(5, 3, 6, {fbits(-1.1514610310E-1f), fbits(1.1676998740E-1f), fbits(-1.2420140846E-1f), fbits(1.4249322787E-1f),
                                           fbits(-1.6668057665E-1f), fbits(2.0000714765E-1f), fbits(-2.4999993993E-1f),
                                           fbits(3.3333331174E-1f)});
            x.o2(NE(fmul_4s(0, 0, 0)), q, 4, q); // z * q
            x.o2(NE(fmul_4s(0, 0, 0)), q, 3, q); // y = t * (z * q)
            x.splat(7, fbits(-0.5f));
            x.o2t(NE(fmla_4s(0, 0, 0)), q, 4, 7); // y + z * -0.5
            x.splat(7, fbits(0.44269504088896340736f));
            x.o2(NE(fmul_4s(0, 0, 0)), 8, q, 7); // w = y * LOG2EA
            x.o2t(NE(fmla_4s(0, 0, 0)), 8, 3, 7); // w + t * LOG2EA
            x.o2(NE(fadd_4s(0, 0, 0)), 8, 8, q);
            x.o2(NE(fadd_4s(0, 0, 0)), 8, 8, 3);
            x.o2(NE(fadd_4s(0, 0, 0)), 8, 8, 1); // + e
            x.splat(6, 0x7f800000u);
            x.o2(NE(fcmeq_4s(0, 0, 0)), 5, 0, 6);
            x.o2t(NE(bsl_16b(0, 0, 0)), 5, 6, 8); // +inf: +inf
            x.o0(NE(movi_4s(0, 0, 0)), 7);
            x.o2(NE(fcmeq_4s(0, 0, 0)), 6, 0, 7);
            x.splat(4, 0xff800000u);
            x.o2t(NE(bsl_16b(0, 0, 0)), 6, 4, 5); // a zero: -inf
            x.o2(NE(fcmgt_4s(0, 0, 0)), 5, 7, 0);
            x.splat(4, 0x7fc00000u);
            x.o2t(NE(bsl_16b(0, 0, 0)), 5, 4, 6); // below zero: the default NaN
            r = 5;
        }
        // A NaN: itself, quieted.
        x.o2(NE(fcmeq_4s(0, 0, 0)), 6, 0, 0);
        x.splat(7, 0x00400000u);
        x.o2(NE(orr_16b(0, 0, 0)), 7, 0, 7);
        x.o2t(NE(bsl_16b(0, 0, 0)), 6, r, 7);
        nearest_end();
        flush(6);
        vset(d, x.q[6]);
        return result::done;
    }
    // vctsxs/vctuxs: floats times 2^UIMM to words, toward zero, saturating, NaN 0. VSCR[SAT] where an
    // element saturated, judged on the input against the bounds scaled down.
    if (!v128 && (id == op_id::vctsxs || id == op_id::vctuxs) && L.vscr) {
        uses_vec = true;
        const bool sign = id == op_id::vctsxs;
        const u32 sc = (op >> 16) & 31;
        x.q[0] = vget(vb);
        x.o1(NE(fcvtz_4s(0, 0, sign, sc)), 1, 0);
        const auto pow2 = [](i32 ex) { return static_cast<u32>(127 + ex) << 23; };
        x.splat(2, pow2(sign ? 31 - static_cast<i32>(sc) : 32 - static_cast<i32>(sc)));
        x.o2(NE(fcmge_4s(0, 0, 0)), 2, 0, 2); // x >= the upper bound
        x.splat(3, (sign ? pow2(31 - static_cast<i32>(sc)) : pow2(-static_cast<i32>(sc))) | 0x80000000u);
        if (sign) x.o2(NE(fcmgt_4s(0, 0, 0)), 3, 3, 0); // x < -2^(31-s)
        else x.o2(NE(fcmge_4s(0, 0, 0)), 3, 3, 0);      // x <= -2^-s
        x.o2(NE(orr_16b(0, 0, 0)), 2, 2, 3);
        sat_if_any(x.q[2]);
        vset(d, x.q[1]); // after vB's last read (vD may be vB)
        return result::done;
    }
    // vcfsx/vcfux, and VMX128's vcsxwfp128/vcuxwfp128: words to floats scaled by 2^-UIMM.
    if ((!v128 && (id == op_id::vcfsx || id == op_id::vcfux)) || id == op_id::vcsxwfp128 || id == op_id::vcuxwfp128) {
        uses_vec = true;
        x.q[0] = vget(vb);
        nearest_begin();
        x.o1(NE(cvtf_4s(0, 0, id == op_id::vcfsx || id == op_id::vcsxwfp128, (op >> 16) & 31)), 1, 0);
        nearest_end();
        vset(d, x.q[1]);
        return result::done;
    }
    // Element-order ops: rev32 turns the storage into element order and back.
    if (!v128) {
        if (id == op_id::vupkhsh || id == op_id::vupklsh || id == op_id::vupkhsb || id == op_id::vupklsb) {
            uses_vec = true;
            const bool low = name[4] == 'l', bytes = name.back() == 'b';
            x.q[0] = vget(vb);
            if (bytes) {
                x.q[0] = rev32(x.q[0]);
                if (low) x.o1(NE(sxtl2_8h(0, 0)), 1, 0);
                else x.o1(NE(sxtl_8h(0, 0)), 1, 0);
                x.o1(NE(rev32_8h(0, 0)), 1, 1);
            } else {
                x.o1(NE(rev32_8h(0, 0)), 0, 0);
                if (low) x.o1(NE(sxtl2_4s(0, 0)), 1, 0);
                else x.o1(NE(sxtl_4s(0, 0)), 1, 0);
            }
            vset(d, x.q[1]);
            return result::done;
        }
        if (id == op_id::vpkuwum || id == op_id::vpkuhum) {
            uses_vec = true;
            x.q[0] = vget(va);
            x.q[1] = vget(vb);
            if (id == op_id::vpkuwum) {
                x.o1(NE(xtn_4h(0, 0)), 2, 0);
                x.o1t(NE(xtn2_8h(0, 0)), 2, 1);
                x.o1(NE(rev32_8h(0, 0)), 2, 2);
            } else {
                x.o1(NE(rev32_8h(0, 0)), 0, 0);
                x.o1(NE(rev32_8h(0, 0)), 1, 1);
                x.o1(NE(xtn_8b(0, 0)), 2, 0);
                x.o1t(NE(xtn2_16b(0, 0)), 2, 1);
                x.q[2] = rev32(x.q[2]);
            }
            vset(d, x.q[2]);
            return result::done;
        }
        if (id == op_id::vsplth || id == op_id::vspltb) {
            uses_vec = true;
            const u32 element = (op >> 16) & 31;
            if (id == op_id::vsplth) vset(d, v1(NE(dup_8h_lane(0, 0, (element & 7) ^ 1)), vget(vb)));
            else vset(d, v1(NE(dup_16b_lane(0, 0, (element & 15) ^ 3)), vget(vb)));
            return result::done;
        }
        if (id == op_id::vspltish || id == op_id::vspltisb) {
            uses_vec = true;
            const i32 imm = static_cast<i32>(((op >> 16) & 31) << 27) >> 27;
            const MIR_op_t v = KU(static_cast<u32>(imm));
            vset(d, id == op_id::vspltish ? vdup16(v) : vdup8(v));
            return result::done;
        }
    }
    // vpkswss: words to halfwords with signed saturation, vA's then vB's (element i at lane i ^ 1);
    // VSCR[SAT] where any narrowed value differs from its word.
    if (bid == op_id::vpkswss) {
        if (!L.vscr) return result::end_before;
        uses_vec = true;
        x.q[0] = vget(va);
        x.q[1] = vget(vb);
        x.o1(NE(sqxtn_4h(0, 0)), 2, 0);
        x.o1t(NE(sqxtn2_8h(0, 0)), 2, 1);
        x.o1(NE(sxtl_4s(0, 0)), 3, 2);
        x.o1(NE(sxtl2_4s(0, 0)), 4, 2);
        x.o2(NE(v3(buffer::V_CMEQ, 2, 0, 0, 0)), 3, 3, 0);
        x.o2(NE(v3(buffer::V_CMEQ, 2, 0, 0, 0)), 4, 4, 1);
        x.o2(NE(and_16b(0, 0, 0)), 3, 3, 4);
        sat_if_any(v1(NE(not_16b(0, 0)), x.q[3]));
        x.o1(NE(rev32_8h(0, 0)), 2, 2);
        vset(d, x.q[2]);
        return result::done;
    }
    // vsl/vsr: the whole register, one big-endian 128-bit number, shifted left or right by vB's
    // byte 15's low three bits, in two general registers.
    if (!v128 && (id == op_id::vsl || id == op_id::vsr)) {
        uses_vec = true;
        const MIR_reg_t ordered = rev32(vget(va)); // bytes in element order
        const MIR_reg_t hi = op2(MIR_BSWAP64, R(vtoi(NE(fmov_x_d(0, 0)), ordered)));  // bytes 0-7
        const MIR_reg_t lo = op2(MIR_BSWAP64, R(vtoi(NE(umov_d1(0, 0)), ordered)));   // bytes 8-15
        const MIR_reg_t n = op3(MIR_AND, R(vtoi(NE(umov_s3(0, 0)), vget(vb))), K(7));
        const MIR_reg_t back = op3(MIR_SUB, K(64), R(n));
        // The bits that cross the halves: none where n is 0 (a shift by 64 is not one).
        const MIR_reg_t cross_mask = op2(MIR_NEG, R(op3(MIR_NE, R(n), K(0))));
        MIR_reg_t h, l;
        if (id == op_id::vsl) {
            const MIR_reg_t cross = op3(MIR_AND, R(op3(MIR_URSH, R(lo), R(back))), R(cross_mask));
            h = op3(MIR_OR, R(op3(MIR_LSH, R(hi), R(n))), R(cross));
            l = op3(MIR_LSH, R(lo), R(n));
        } else {
            const MIR_reg_t cross = op3(MIR_AND, R(op3(MIR_LSH, R(hi), R(back))), R(cross_mask));
            l = op3(MIR_OR, R(op3(MIR_URSH, R(lo), R(n))), R(cross));
            h = op3(MIR_URSH, R(hi), R(n));
        }
        const MIR_reg_t q = vfromit(NE(ins_d1(0, 0)), vfromi(NE(fmov_d_x(0, 0)), R(op2(MIR_BSWAP64, R(h)))), R(op2(MIR_BSWAP64, R(l))));
        vset(d, rev32(q));
        return result::done;
    }
    // stvewx/stvehx: the word (halfword) of vS the address names, at the address aligned to 4 (2):
    // word i of 4 is its d half i >> 1, shifted by 32 where i is odd; halfword h is lane h ^ 1 of 8.
    if (bid == op_id::stvewx || id == op_id::stvehx) {
        uses_vec = true;
        const bool word = bid == op_id::stvewx;
        const MIR_reg_t ea = ea_of();
        const MIR_reg_t off = op3(MIR_AND, R(window_offset(ea)), KU(word ? ~3ull : ~1ull));
        const MIR_reg_t v = vget(d);
        const MIR_reg_t d0 = vtoi(NE(fmov_x_d(0, 0)), v), d1 = vtoi(NE(umov_d1(0, 0)), v);
        // The half: d1 where ea & 8.
        const MIR_reg_t pick = op2(MIR_NEG, R(op3(MIR_NE, R(op3(MIR_AND, R(ea), K(8))), K(0))));
        const MIR_reg_t half = op3(MIR_OR, R(op3(MIR_AND, R(d1), R(pick))), R(op3(MIR_AND, R(d0), R(op3(MIR_XOR, R(pick), K(-1))))));
        MIR_reg_t shift;
        if (word) shift = op3(MIR_LSH, R(op3(MIR_AND, R(ea), K(4))), K(3));
        else shift = op3(MIR_LSH, R(op3(MIR_XOR, R(op3(MIR_AND, R(op3(MIR_URSH, R(ea), K(1))), K(3))), K(1))), K(4));
        const MIR_reg_t value = op2(word ? MIR_BSWAP32 : MIR_BSWAP16, R(op3(MIR_URSH, R(half), R(shift))));
        const u32 id_ = site(index);
        I2(MIR_MOV, marked(MIR_new_mem_op(ctx, word ? MIR_T_U32 : MIR_T_U16, 0, win, off, 1), id_), R(value));
        keep_alive(id_);
        return result::done;
    }
    // stvlx/stvrx (ppc_vmx.cpp): vS's bytes from its start to the end of the address's quadword
    // (stvlx), or its last sh bytes (sh = ea & 15; none where 0) from the quadword's start (stvrx):
    // stores of 16, 8, 4, 2 and 1 bytes by the count's bits, never a byte outside them, each its
    // own site. All in one quadword: the first store faults where any would.
    if (bid == op_id::stvlx || bid == op_id::stvlxl || bid == op_id::stvrx || bid == op_id::stvrxl) {
        uses_vec = true;
        const MIR_reg_t ea = ea_of();
        const MIR_reg_t sh = op3(MIR_AND, R(ea), K(15));
        MIR_reg_t bytes = rev32(vget(d)); // its bytes in order
        MIR_reg_t at, count;
        if (base[3] == 'r') {
            // The count sh; the bytes from 16 - sh on to the front (a tbl by i + 16 - sh).
            at = op3(MIR_ADD, R(win), R(quad_offset(ea)));
            count = sh;
            const MIR_reg_t idx = v2(NE(add_16b(0, 0, 0)), vconst(0x0706050403020100ull, 0x0f0e0d0c0b0a0908ull),
                                     vdup8(R(op3(MIR_SUB, K(16), R(sh)))));
            bytes = v2(NE(tbl_16b(0, 0, 0)), bytes, idx);
        } else {
            at = op3(MIR_ADD, R(win), R(window_offset(ea)));
            count = op3(MIR_SUB, K(16), R(sh));
        }
        const MIR_label_t done = label(), not16 = label();
        br3(MIR_BEQ, not16, R(op3(MIR_AND, R(count), K(16))), K(0));
        {
            const u32 id_ = site(index);
            I2(MIR_VMOV, marked(VM(0, at), id_), R(bytes));
            keep_alive(id_);
            jmp(done);
        }
        bind(not16);
        MIR_reg_t lo = vtoi(NE(fmov_x_d(0, 0)), bytes);
        const MIR_reg_t hi = vtoi(NE(umov_d1(0, 0)), bytes);
        MIR_reg_t p = op2(MIR_MOV, R(at));
        for (u32 size : {8u, 4u, 2u, 1u}) {
            const MIR_label_t skip = label();
            br3(MIR_BEQ, skip, R(op3(MIR_AND, R(count), K(size))), K(0));
            const MIR_type_t ty = size == 8 ? MIR_T_I64 : size == 4 ? MIR_T_U32 : size == 2 ? MIR_T_U16 : MIR_T_U8;
            const u32 id_ = site(index);
            I2(MIR_MOV, marked(M(ty, 0, p), id_), R(lo));
            keep_alive(id_);
            if (size > 1) {
                I3(MIR_ADD, R(p), R(p), K(size));
                if (size == 8) I2(MIR_MOV, R(lo), R(hi));
                else I3(MIR_URSH, R(lo), R(lo), K(8 * size));
            }
            bind(skip);
        }
        bind(done);
        return result::done;
    }
    // vupkd3d128 (ppc_vmx.cpp's unpack_d3d), its Direct3D type in IMM's high three bits: D3DCOLOR,
    // NORMSHORT2/4 and FLOAT16_2/4 (the packed 10- and 20-bit formats are the interpreter's).
    if (id == op_id::vupkd3d128) {
        const u32 type = ((op >> 16) & 31) >> 2;
        if (type != 0 && type != 1 && type != 3 && type != 4 && type != 5) return result::end_before;
        uses_vec = true;
        x.q[0] = vget(vb);
        // The two-field forms' words 2 and 3: 0 and 1.0f, under the fields (ext with [0, 1.0f]).
        const auto two_fields = [&](u32 r) {
            x.q[6] = vfromi(NE(fmov_d_x(0, 0)), KU(0x3f80000000000000ull));
            x.o2(NE(ext_16b(0, 0, 0, 8)), r, r, 6);
        };
        if (type == 0) {
            // D3DCOLOR: word 3's bytes (16-23, 8-15, 0-7, 24-31) each the low byte of a word, | 1.0f.
            x.q[1] = vconst(0xFFFFFF0DFFFFFF0Eull, 0xFFFFFF0FFFFFFF0Cull);
            x.o2(NE(tbl_16b(0, 0, 0)), 2, 0, 1);
            x.o0(NE(fmov_4s_one(0)), 3);
            x.o2(NE(orr_16b(0, 0, 0)), 3, 2, 3);
        } else if (type == 1 || type == 4) {
            // NORMSHORT: 3.0f's bits plus each halfword sign-extended; -32768 a quiet NaN.
            x.o1(NE(rev32_8h(0, 0)), 1, 0);
            x.o1(NE(sxtl2_4s(0, 0)), 1, 1);
            x.o0(NE(fmov_4s_imm(0, 0x08)), 2); // 3.0f
            x.o2(NE(add_4s(0, 0, 0)), 3, 1, 2);
            x.splat(4, 0xFFFF8000u);
            x.o2(NE(v3(buffer::V_CMEQ, 2, 0, 0, 0)), 4, 1, 4);
            x.splat(5, 0x7fc00000u);
            x.o2t(NE(bsl_16b(0, 0, 0)), 4, 5, 3);
            if (type == 1) two_fields(4);
            x.q[3] = x.q[4];
        } else {
            // FLOAT16 (from_half, in integers): m = (h & 0x7fff) << 13; a normal's m + (112 << 23), an
            // infinity's or NaN's that plus as much again, a denormal's (m + (113 << 23)) as a float
            // less 2^-14 (exact); the sign over it.
            x.o1(NE(rev32_8h(0, 0)), 1, 0);
            x.o1(NE(uxtl2_4s(0, 0)), 1, 1);       // h
            x.o1(NE(shl_4s(0, 0, 17)), 2, 1);
            x.o1(NE(ushr_4s(0, 0, 4)), 2, 2);     // m
            x.o1(NE(ushr_4s(0, 0, 23)), 3, 2);    // the exponent field
            x.o1(NE(ushr_4s(0, 0, 15)), 4, 1);
            x.o1(NE(shl_4s(0, 0, 31)), 4, 4);     // the sign
            x.o0(NE(movi_4s(0, 0x38, 24)), 5);    // 112 << 23
            x.o2(NE(add_4s(0, 0, 0)), 6, 2, 5);   // a normal's
            x.o0(NE(movi_4s(0, 31, 0)), 7);
            x.o2(NE(v3(buffer::V_CMEQ, 2, 0, 0, 0)), 7, 3, 7);
            x.o2(NE(and_16b(0, 0, 0)), 7, 7, 5);
            x.o2(NE(add_4s(0, 0, 0)), 6, 6, 7);   // an infinity's or NaN's
            x.o0(NE(movi_4s(0, 0x80, 16)), 7);    // 1 << 23
            x.o2(NE(add_4s(0, 0, 0)), 1, 6, 7);
            x.o2(NE(add_4s(0, 0, 0)), 5, 5, 7);   // 2^-14
            x.o2(NE(fsub_4s(0, 0, 0)), 1, 1, 5);  // a denormal's
            x.o1(NE(cmeq0_4s(0, 0)), 3, 3);
            x.o2t(NE(bsl_16b(0, 0, 0)), 3, 1, 6);
            x.o2(NE(orr_16b(0, 0, 0)), 3, 3, 4);
            if (type == 3) two_fields(3);
        }
        vset(d, x.q[3]);
        return result::done;
    }
    // vpkd3d128 (ppc_vmx.cpp's pack_d3d, place_d3d), its type in IMM's high three bits, its placement
    // in IMM's low two (pack) and bits 6-7 (shift): D3DCOLOR, NORMSHORT2/4 and FLOAT16_2/4 (the packed
    // 10- and 20-bit formats, and pack 0, are the interpreter's).
    if (id == op_id::vpkd3d128) {
        const u32 imm = (op >> 16) & 31, type = imm >> 2, pack = imm & 3, shift = (op >> 6) & 3;
        if ((type != 0 && type != 1 && type != 3 && type != 4 && type != 5) || pack == 0) return result::end_before;
        uses_vec = true;
        x.q[0] = vget(vb);
        if (type == 3 || type == 5) {
            // FLOAT16 (to_half): fcvtn with the FPCR rounding toward zero; halves (s0, s1, s2, s3) to
            // lanes (5, 4, 7, 6), or FLOAT16_2's two to (7, 6).
            const MIR_reg_t kept = T();
            put(MIR_new_insn(ctx, MIR_FPCTL, R(kept)));
            put(MIR_new_insn(ctx, MIR_FPCTLSET, R(op3(MIR_OR, R(kept), KU(HOST_RMODE)))));
            x.o1(NE(fcvtn_4h(0, 0)), 2, 0);
            put(MIR_new_insn(ctx, MIR_FPCTLSET, R(kept)));
            x.o1(NE(rev32_8h(0, 0)), 2, 2);
            x.o0(NE(movi_4s(0, 0, 0)), 1);
            x.o2(NE(ext_16b(0, 0, 0, type == 5 ? 8 : 4)), 2, 1, 2);
        } else {
            // The clamp (x86's maxps then minps): m = f > lo ? f : lo, then m < hi ? m : hi (a NaN lo);
            // each field the low bits of a lane, gathered by a tbl.
            const bool color = type == 0;
            x.splat(1, color ? 0x40400000u : 0x403f8001u);
            x.splat(2, color ? 0x404000ffu : 0x40407fffu);
            x.o2(NE(fcmgt_4s(0, 0, 0)), 3, 0, 1);
            x.o2t(NE(bsl_16b(0, 0, 0)), 3, 0, 1);
            x.o2(NE(fcmgt_4s(0, 0, 0)), 4, 2, 3);
            x.o2t(NE(bsl_16b(0, 0, 0)), 4, 3, 2);
            const u64 high = color ? 0x0C000408FFFFFFFFull : type == 4 ? 0x09080D0C01000504ull : 0x01000504FFFFFFFFull;
            x.q[1] = vconst(~0ull, high);
            x.o2(NE(tbl_16b(0, 0, 0)), 2, 4, 1);
        }
        // The placement: p's words 2 and 3 into vD's as Xenia's permutes put them.
        x.q[3] = vget(d);
        if (pack == 1) x.o1t(NE(ins_s_lane(0, 3 - shift, 0, 3)), 3, 2);
        else if (shift < 3) {
            x.o1t(NE(ins_s_lane(0, 2 - shift, 0, 2)), 3, 2);
            x.o1t(NE(ins_s_lane(0, 3 - shift, 0, 3)), 3, 2);
        } else if (pack == 2) x.o1t(NE(ins_s_lane(0, 0, 0, 3)), 3, 2);
        else x.o1t(NE(ins_s_lane(0, 3, 0, 2)), 3, 2);
        vset(d, x.q[3]);
        return result::done;
    }
    // vsldoi: bytes sh..sh+15 of vA then vB, big-endian: an ext between rev32s.
    if (bid == op_id::vsldoi) {
        uses_vec = true;
        const u32 sh = (op >> 6) & 15;
        vset(d, rev32(v2(NE(ext_16b(0, 0, 0, sh)), rev32(vget(va)), rev32(vget(vb)))));
        return result::done;
    }
    // A VMX op without an inline form that only computes (not a load or store, not mtvscr, not the
    // D3D packs): the interpreter's own handler called (rule 1: a call, not an exit), its operands
    // and result through the register file: every dirty register written back first, and each VR
    // MIR holds read again after (the handler writes vD, and may write VSCR and CR6).
    if (name[0] == 'v' && !name.starts_with("vpkd") && !name.starts_with("vupkd") && e->exec &&
        !std::getenv("XBOX360_JIT_NO_VMX_CALLS")) {
        uses_vec = true;
        // vD's variable made now (its load at the entry, before this): read again after the call.
        // One made later would load at the entry, before the handler wrote it.
        vget(d);
        write_back();
        dirty = 0, fdirty = 0, vdirty[0] = vdirty[1] = 0;
        call(reinterpret_cast<const void *>(&interpret_from_mir), {core_itself(), KU(op), KU(reinterpret_cast<u64>(e->exec))});
        for (u32 k = 0; k < 128; ++k)
            if (vrv[k]) I2(MIR_VMOV, R(vrv[k]), VM(L.vr + 16 * k, cpu));
        cmp[6].valid = false;
        return result::done;
    }
    return result::end_before;
}
#undef NE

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
            std::fprintf(stderr, "[ppc-mir] native code's calls into C: %llu host calls, %llu VMX handlers\n",
                         static_cast<unsigned long long>(mir_host_calls.load()), static_cast<unsigned long long>(mir_interpreter_calls.load()));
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

// This thread's last compile's outcome (the watch's: the global tallies mix the compile threads').
thread_local const char *tl_outcome = "";
thread_local char tl_outcome_detail[160];
std::unique_ptr<native_block> compile_trace_mir(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout) {
    tl_outcome = "declined before compiling";
    tl_outcome_detail[0] = 0;
#if !defined(__aarch64__) && !defined(__x86_64__)
    return nullptr; // its pinned registers and preserve-none functions: AArch64's and x86-64's
#endif
    if (!L.ready || L.census || t.segments.empty() || t.segments[0].words.empty() || !ret_stub()) return nullptr;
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
    // XBOX360_JIT_MIR_WATCH=lo,hi (hex): each compile whose trace holds an instruction in [lo, hi), and how it ended
    // (made, or the tally a decline counted, and where it stopped).
    // (Several ranges: lo,hi;lo,hi.)
    static const std::vector<std::pair<u64, u64>> watch = [] {
        std::vector<std::pair<u64, u64>> ranges;
        const char *v = std::getenv("XBOX360_JIT_MIR_WATCH");
        while (v && *v) {
            char *end = nullptr;
            const u64 a = std::strtoull(v, &end, 16);
            u64 b = a + 4;
            if (end && *end == ',') b = std::strtoull(end + 1, &end, 16);
            ranges.emplace_back(a, b);
            v = end && *end == ';' ? end + 1 : nullptr;
        }
        return ranges;
    }();
    bool watched = false;
    for (const trace_segment &sg : t.segments)
        for (const auto &[lo, hi] : watch)
            watched = watched || ((sg.ea & 0xffffffffull) < hi && (sg.ea & 0xffffffffull) + 4 * sg.words.size() > lo);
    struct watch_report {
        bool on;
        u32 id;
        const trace &tr;
        u32 *ends;
        u64 before[6];
        static void read(u64 *v) {
            v[0] = g_tallies.made, v[1] = g_tallies.refused, v[2] = g_tallies.framed, v[3] = g_tallies.recipe, v[4] = g_tallies.moved,
            v[5] = g_tallies.empty;
        }
        ~watch_report() {
            if (!on) return;
            u64 after[6];
            read(after);
            static const char *const names[6]{"made", "MIR refused", "framed", "recipe", "moved", "empty"};
            (void)names;
            std::string what = std::string(tl_outcome) + (tl_outcome_detail[0] ? std::string(" (") + tl_outcome_detail + ")" : "");
            std::fprintf(stderr, "[ppc-mir] watch #%u at %08llx: %zu segments, %zu words first; %s; stopped before op %u; segments", id,
                         static_cast<unsigned long long>(tr.segments[0].ea & 0xffffffffull), tr.segments.size(), tr.segments[0].words.size(),
                         what.empty() ? "nothing counted" : what.c_str(), ends ? *ends : 0u);
            for (const trace_segment &sg : tr.segments)
                std::fprintf(stderr, " %08llx+%zu", static_cast<unsigned long long>(sg.ea & 0xffffffffull), sg.words.size());
            std::fprintf(stderr, "\n");
            // The first few watched compiles' code (XBOX360_JIT_MIR_WATCH_DIS=n: that many).
            static std::atomic<int> shown{0};
            static const int show = std::getenv("XBOX360_JIT_MIR_WATCH_DIS") ? std::atoi(std::getenv("XBOX360_JIT_MIR_WATCH_DIS")) : 0;
            if (shown.fetch_add(1) < show)
                for (const trace_segment &sg : tr.segments)
                    for (size_t i = 0; i < sg.words.size(); ++i) {
                        char text[96];
                        const u64 ea = (sg.ea & 0xffffffffull) + 4 * i;
                        PPC::disassemble(sg.words[i], static_cast<u32>(ea), text, sizeof text);
                        std::fprintf(stderr, "[ppc-mir]   %08llx %08x %s\n", static_cast<unsigned long long>(ea), sg.words[i], text);
                    }
        }
    } watch_out{watched, id, t, ends_at_op, {}};
    if (watched) watch_report::read(watch_out.before);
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
    // XBOX360_JIT_MIR_DUMP=-2: the first 12 free-running compiles with a specialized device access.
    bool spec_trace = false;
    for (const auto &ts : t.segments)
        for (const io_spec &sp : ts.specs) spec_trace = spec_trace || sp.kind != io_spec::NONE;
    static std::atomic<u32> spec_dumps{0};
    // XBOX360_JIT_MIR_DUMP_AT=address (hex): the compiles of the trace starting there (free running's numbers vary).
    static const u64 dump_at = [] {
        const char *v = std::getenv("XBOX360_JIT_MIR_DUMP_AT");
        return v && *v ? std::strtoull(v, nullptr, 16) : ~0ull;
    }();
    // XBOX360_JIT_MIR_DUMP_OP=name: the first 3 compiles of traces holding that instruction.
    static const char *const dump_op = std::getenv("XBOX360_JIT_MIR_DUMP_OP");
    static std::atomic<u32> dump_op_count{0};
    bool has_dump_op = false;
    if (dump_op)
        for (const trace_segment &sg : t.segments)
            for (u32 w : sg.words)
                if (const op_entry *oe = PPC::decode(w); oe && std::string_view(oe->name) == dump_op) has_dump_op = true;
    const bool dumping = (has_dump_op && dump_op_count.fetch_add(1) < 3) || dump_id == static_cast<i64>(id) ||
                         (dump_at != ~0ull && (t.segments[0].ea & 0xffffffffull) == dump_at) ||
                         (dump_id == -2 && free_layout && spec_trace && spec_dumps.fetch_add(1, std::memory_order_relaxed) < 12);
    // A dump in one piece (compile threads print at once): into memory, out to stderr at the end.
    struct dump_buffer {
        char *buf = nullptr;
        size_t len = 0;
        FILE *f = nullptr;
        ~dump_buffer() {
            if (!f) return;
#if defined(_WIN32)
            // No open_memstream in Windows' C runtime: a temporary file, read back whole.
            std::fflush(f);
            const long bytes = std::ftell(f);
            std::rewind(f);
            buf = static_cast<char *>(std::malloc(bytes > 0 ? static_cast<size_t>(bytes) : 1));
            len = bytes > 0 && buf ? std::fread(buf, 1, static_cast<size_t>(bytes), f) : 0;
#endif
            std::fclose(f);
            static std::mutex m;
            const std::lock_guard held(m);
            if (buf) std::fwrite(buf, 1, len, stderr);
            std::fflush(stderr);
            std::free(buf);
        }
    } dump;
#if defined(_WIN32)
    // Straight to stderr (a temporary file is a system call the WHP VM cannot make; compile threads' dumps may mix).
    (void)dumping;
#else
    if (dumping) dump.f = open_memstream(&dump.buf, &dump.len);
#endif
    FILE *const dump_out = dump.f ? dump.f : stderr;
    if (id < keep.first || id >= keep.second) return nullptr;

    // Two passes, as the direct tier's loops: a dry one for where native code ends, each segment's
    // count and the registers the loop writes; then the real one with them known.
    std::vector<u32> counts;
    u32 loop_written = 0, loop_fwritten = 0, ended_at = 0;
    u64 loop_vwritten[2] = {0, 0};
    bool vec_used = false;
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
            front c(L, sf, free_layout, guarded || fp_used || vec_used, dry);
            c.page = fp_used ? (vec_used ? G_FP_VEC : G_FP) : (vec_used ? G_VEC : G_EVENT);
            c.ctx = ctx, c.f = f, c.fn = f->u.func;
            std::copy(std::begin(protos), std::end(protos), std::begin(c.protos));
            c.counts = counts;
            c.fn->aarch64_preserve_none_p = TRUE; // (the x86-64 backend's preserve-none JRET too)
            // Copied into the pool behind its prologue (x86-64: no rel32 call, no absolute address).
            c.fn->x86_position_independent_p = TRUE;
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
            c.cpu = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "cpu", PIN_CPU);
            c.win = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "win", PIN_WIN);
            c.rs = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "rs", PIN_RS);
            // x23 the aperture, pinned for the CI's handlers this code jumps into (never written here).
            c.ap = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "ap", PIN_AP);
            // x15 the budget (exact). Free running it is no MIR value's either: a host's kick that
            // finds native code already leaving through the exit context zeroes x15 there
            // (jit_guards::kick_budget returns 0; emusyne-host's kick_by_budget), the direct tier's
            // budget register. A value of MIR's in x15 was lost at random (the guest's bugchecks in
            // free running, 2026-12-08).
            c.bud = MIR_new_global_func_reg(ctx, c.fn, MIR_T_I64, "bud", PIN_BUD);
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
            // XBOX360_GUEST_PROFILE: the trace's address in core::profile_pc (at the entry, each later
            // segment and each round of a loop), as the direct tier's.
            if (L.profile) c.st(MIR_T_U32, L.profile_pc, c.cpu, c.KU(t.segments[0].ea & 0xffffffffull));
            // A loop's GPRs here, before its head (each iteration reads what the last left); else each
            // where the trace first names it (load_named).
            c.lazy = !t.loops;
            if (!c.lazy)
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
            c.entry_at = c.head; // a VR's load goes before it
            c.trace_start = t.segments[0].ea;
            c.waits = waits_only(t);
            if (t.loops) { // the head's: what the loop writes, written back on any exit
                c.dirty = loop_written, c.fdirty = loop_fwritten;
                c.vdirty[0] = loop_vwritten[0], c.vdirty[1] = loop_vwritten[1];
                for (u32 k = 0; k < 128; ++k)
                    if (c.vdirty[k / 64] >> (k % 64) & 1) c.vget(k);
            }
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
                // XBOX360_JIT_MIR_NO_LOOPS=1: no back edges (a branch to the start leaves), to look for
                // a fault in free running's back-edge events.
                static const bool no_loops = std::getenv("XBOX360_JIT_MIR_NO_LOOPS") != nullptr;
                c.loop_back = t.loops && !c.has_follow && !no_loops;
                cia = ts.ea;
                segs.push_back({ts.ea, ts.physical, 0});
                if (s > 0 && L.profile) c.st(MIR_T_U32, L.profile_pc, c.cpu, c.KU(ts.ea & 0xffffffffull));
                if (s > 0 && (ts.ea >> 12) != (t.segments[s - 1].ea >> 12) && !t.mappings_followed) {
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
                if (free_layout && block_count && s < counts.size())
                    c.st(MIR_T_I64, L.rs_count, c.rs, c.R(c.op3(MIR_SUB, c.R(c.ld(MIR_T_I64, L.rs_count, c.rs)), c.K(counts[s]))));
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
                    c.cur_spec = io && i < ts.specs.size() ? ts.specs[i] : io_spec{};
                    c.load_named(ts.words[i]);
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
                std::fprintf(dump_out, "[ppc-mir] compile #%u pass %d:\n", id, pass);
                MIR_output_item(ctx, dump_out, f);
            }
            if (dry) {
                MIR_remove_module(ctx, module);
                if (n == 0) {
                    ++g_tallies.empty;
                    tl_outcome = "declined: empty";
                    if (ends_at_op) *ends_at_op = ended_at;
                    return nullptr;
                }
                counts.clear();
                for (const auto &sg : segs) counts.push_back(sg.n);
                loop_written = c.written;
                loop_fwritten = c.fwritten;
                loop_vwritten[0] = c.vwritten[0], loop_vwritten[1] = c.vwritten[1];
                fp_used = c.uses_fp;
                vec_used = c.uses_vec;
                continue;
            }
            // The real pass: generated, its sites from the markers, its code into the pool.
            MIR_load_module(ctx, module);
            MIR_link(ctx, MIR_set_gen_interface, nullptr);
            const u32 *code = static_cast<const u32 *>(c.fn->machine_code);
            const size_t len = c.fn->machine_code_len;
            sites = std::move(c.sites);
            // x86-64: position-independent as MIR made it (x86_position_independent_p); AArch64: no
            // pc-relative call or literal (plain_body).
            if (!code || !len || (!X86_HOST && !plain_body(code, len / 4))) {
                MIR_remove_module(ctx, module);
                ++g_tallies.framed;
                tl_outcome = "declined: framed";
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
            b.guarded = guarded || fp_used || vec_used;
            b.free_layout = free_layout;
            b.mir = true;
            b.links = std::move(c.links);
            if (!b.links.empty()) b.link_words = std::move(link_words);
            // The prologue before MIR's code, the direct tier's entry: exact, the budget's load
            // (ldr x15, [x22, #rs_budget]); then the guard where it has one (str xzr, [x22, #4096 *
            // (1 + G_EVENT)]). A link enters past the load, and past the guard where covered.
            std::vector<u8> bytes;
            const auto put32 = [&](u32 v) {
                for (int k = 0; k < 4; ++k) bytes.push_back(static_cast<u8>(v >> (8 * k)));
            };
            const bool prologue_guard = guarded || fp_used || vec_used;
            if (X86_HOST) {
                // mov rbx, [r14 + rs_budget]; mov qword [r14 + 4096 * (1 + page)], 0; free running, mov rax, [r12 + leave];
                // mov qword [r14 + rax + 4096 * (1 + page)], 0.
                if (!free_layout) bytes.insert(bytes.end(), {0x49, 0x8B, 0x9E}), put32(static_cast<u32>(L.rs_budget));
                if (prologue_guard && free_layout) {
                    bytes.insert(bytes.end(), {0x49, 0x8B, 0x84, 0x25}), put32(L.leave - static_cast<u32>(CPU_PAST));
                    bytes.insert(bytes.end(), {0x49, 0xC7, 0x84, 0x06}), put32(4096u * (1 + c.page)), put32(0);
                } else if (prologue_guard) bytes.insert(bytes.end(), {0x49, 0xC7, 0x86}), put32(4096u * (1 + c.page)), put32(0);
                // MIR's code at a 16-byte boundary, as MIR laid it out: its constants' SSE operands are aligned ones
                // (the pool's blocks are). The padding's NOPs run where the prologue does, and a link's entry past
                // the prologue lands in them.
                static constexpr u8 nops[9][9]{{0x90},
                                               {0x66, 0x90},
                                               {0x0F, 0x1F, 0x00},
                                               {0x0F, 0x1F, 0x40, 0x00},
                                               {0x0F, 0x1F, 0x44, 0x00, 0x00},
                                               {0x66, 0x0F, 0x1F, 0x44, 0x00, 0x00},
                                               {0x0F, 0x1F, 0x80, 0x00, 0x00, 0x00, 0x00},
                                               {0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00},
                                               {0x66, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00}};
                while (bytes.size() % 16) {
                    const size_t n = std::min<size_t>(9, 16 - bytes.size() % 16);
                    bytes.insert(bytes.end(), nops[n - 1], nops[n - 1] + n);
                }
            } else {
                if (!free_layout) put32(0xF9400000u | (static_cast<u32>(L.rs_budget / 8) << 10) | (22u << 5) | 15u);
                if (prologue_guard) put32(0xF9000000u | ((4096u * (1 + c.page) / 8) << 10) | (22u << 5) | 31u);
            }
            const u32 prologue = static_cast<u32>(bytes.size());
            bytes.insert(bytes.end(), reinterpret_cast<const u8 *>(code), reinterpret_cast<const u8 *>(code) + len);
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
                    if (x.mode == MIR_OP_VAR_MEM || y.mode == MIR_OP_VAR_MEM)
                        return x.mode == y.mode && x.u.var_mem.base == y.u.var_mem.base && x.u.var_mem.index == y.u.var_mem.index &&
                               x.u.var_mem.disp == y.u.var_mem.disp && x.u.var_mem.scale == y.u.var_mem.scale;
                    const bool xk = x.mode == MIR_OP_INT || x.mode == MIR_OP_UINT, yk = y.mode == MIR_OP_INT || y.mode == MIR_OP_UINT;
                    return xk && yk && x.u.u == y.u.u;
                };
                // An after-marker at the access's own offset (MIR folded the marked operand into an instruction past it):
                // the places exactly where the access is, the recipe itself.
                const recipe_seen *at_access = nullptr;
                for (const recipe_seen &r : markers.recipes)
                    if (r.id == a.id + front::AFTER && r.offset == a.offset) at_access = &r;
                if (at_access && at_access->where.size() == ps.order.size()) best = after = at_access;
                bool agree = best && after && best->where.size() == after->where.size();
                for (size_t k = 0; agree && k < best->where.size(); ++k) agree = same(best->where[k], after->where[k]);
                if (watch_out.on && best && !after) {
                    long nearest = -1;
                    for (const recipe_seen &r : markers.recipes)
                        if (r.id == a.id + front::AFTER) nearest = static_cast<long>(r.offset);
                    std::fprintf(stderr, "[ppc-mir] watch #%u: site %u has no after-marker past its access (recipe +%zu, access +%zu, "
                                         "an after-marker at +%ld)\n", id, a.id, static_cast<size_t>(best->offset), static_cast<size_t>(a.offset), nearest);
                }
                // (Watched: which key moved, from where to where.)
                if (!agree && watch_out.on && best && after && best->where.size() == after->where.size() && watch_out.id < 0x7fffffff) {
                    const auto where = [](const MIR_op_t &o) {
                        char b[48];
                        if (o.mode == MIR_OP_VAR) std::snprintf(b, sizeof b, "hr%u", static_cast<unsigned>(o.u.var));
                        else if (o.mode == MIR_OP_VAR_MEM) std::snprintf(b, sizeof b, "[hr%u%+lld]", static_cast<unsigned>(o.u.var_mem.base), static_cast<long long>(o.u.var_mem.disp));
                        else if (o.mode == MIR_OP_INT || o.mode == MIR_OP_UINT) std::snprintf(b, sizeof b, "#%llx", static_cast<unsigned long long>(o.u.u));
                        else std::snprintf(b, sizeof b, "mode%d", static_cast<int>(o.mode));
                        return std::string(b);
                    };
                    for (size_t k = 0; k < best->where.size(); ++k)
                        if (!same(best->where[k], after->where[k]))
                            std::fprintf(stderr, "[ppc-mir] watch #%u: site %u key %u %s -> %s (code +%zu, access +%zu, after +%zu)\n", id, a.id,
                                         k < sites[a.id].order.size() ? sites[a.id].order[k] : 999u, where(best->where[k]).c_str(),
                                         where(after->where[k]).c_str(), static_cast<size_t>(best->offset), static_cast<size_t>(a.offset),
                                         static_cast<size_t>(after->offset));
                }
                if (!best || best->where.size() != ps.order.size() || !agree) {
                    tl_outcome = best && best->where.size() == ps.order.size() ? "declined: a site's registers moved" : "declined: a site with no recipe";
                    std::snprintf(tl_outcome_detail, sizeof tl_outcome_detail, "site %u, instruction %u of segment %u", a.id, ps.instruction, ps.segment);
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
                    // MIR's hard registers: AArch64 x0-x30 then V0-V31 from 32; x86-64 rax-r15 then XMM0-15 from 16.
                    constexpr u32 FIRST_VECTOR = X86_HOST ? 16 : 32, VECTORS = X86_HOST ? 16 : 32, GPRS = X86_HOST ? 16 : 31;
                    // In the native frame (spilled): a slot at its base register (the stack or frame pointer).
                    const bool in_frame = w.mode == MIR_OP_VAR_MEM && w.u.var_mem.base < GPRS && w.u.var_mem.index == MIR_NON_VAR &&
                                          w.u.var_mem.disp >= INT32_MIN && w.u.var_mem.disp <= INT32_MAX;
                    if (r >= front::FKEY && in_frame) {
                        s.vslots.push_back({static_cast<u8>(r >= front::VKEY ? r - front::VKEY : r), static_cast<u8>(w.u.var_mem.base),
                                            static_cast<i32>(w.u.var_mem.disp)});
                        continue;
                    }
                    if (r < front::FKEY && in_frame) {
                        s.host[r] = site::STACK;
                        s.slots.push_back({static_cast<u8>(r), static_cast<u8>(w.u.var_mem.base), static_cast<i32>(w.u.var_mem.disp)});
                        continue;
                    }
                    if (r >= front::FKEY) {
                        if (w.mode != MIR_OP_VAR || w.u.var < FIRST_VECTOR || w.u.var >= FIRST_VECTOR + VECTORS || s.vcount >= sizeof s.vkey) {
                            tl_outcome = "declined: a site's FPR/VR not in a vector register or frame slot";
                            std::snprintf(tl_outcome_detail, sizeof tl_outcome_detail, "key %u, mode %d var %u base %u index %u disp %lld, %u vector keys", r,
                                          static_cast<int>(w.mode), w.mode == MIR_OP_VAR ? static_cast<unsigned>(w.u.var) : 0u,
                                          w.mode == MIR_OP_VAR_MEM ? static_cast<unsigned>(w.u.var_mem.base) : 0u,
                                          w.mode == MIR_OP_VAR_MEM ? static_cast<unsigned>(w.u.var_mem.index) : 0u,
                                          w.mode == MIR_OP_VAR_MEM ? static_cast<long long>(w.u.var_mem.disp) : 0ll, static_cast<unsigned>(s.vcount));
                            MIR_remove_module(ctx, module);
                            ++g_tallies.recipe;
                            return nullptr;
                        }
                        s.vkey[s.vcount] = static_cast<u8>(r >= front::VKEY ? r - front::VKEY : r);
                        s.vhost[s.vcount++] = static_cast<u8>(w.u.var - FIRST_VECTOR);
                        continue;
                    }
                    if (w.mode == MIR_OP_VAR && w.u.var < GPRS) s.host[r] = static_cast<u8>(w.u.var);
                    else if (w.mode == MIR_OP_INT || w.mode == MIR_OP_UINT) {
                        s.host[r] = site::CONSTANT;
                        s.constants.push_back({static_cast<u8>(r), w.u.u});
                    } else {
                        tl_outcome = "declined: a site's GPR not in a register, frame slot or constant";
                        std::snprintf(tl_outcome_detail, sizeof tl_outcome_detail, "key %u, mode %d", r, static_cast<int>(w.mode));
                        MIR_remove_module(ctx, module);
                        ++g_tallies.recipe;
                        return nullptr;
                    }
                }
                b.sites.push_back(std::move(s));
            }
            if (dumping) {
                std::fprintf(dump_out, "[ppc-mir] compile #%u code (%zu bytes, the prologue's first):", id, bytes.size());
                for (size_t k = 0; k < bytes.size(); ++k) std::fprintf(dump_out, "%s%02x", k % 32 ? " " : "\n  ", bytes[k]);
                std::fprintf(dump_out, "\n");
                for (const site &s : b.sites) {
                    std::fprintf(dump_out, "  site at +%u: segment %u instruction %u, dirty %llx:", s.code_offset, s.segment,
                                 s.instruction, static_cast<unsigned long long>(s.dirty));
                    for (u32 r = 0; r < 32; ++r) {
                        if (!(s.dirty >> r & 1)) continue;
                        if (s.host[r] == site::CONSTANT) {
                            for (const auto &[reg, value] : s.constants)
                                if (reg == r) std::fprintf(dump_out, " r%u=%#llx", r, static_cast<unsigned long long>(value));
                        } else
                            std::fprintf(dump_out, " r%u:x%u", r, s.host[r]);
                    }
                    std::fprintf(dump_out, "\n");
                }
            }
            if (!place_code(b, bytes.data(), bytes.size())) {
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
        tl_outcome = "refused by MIR";
        return nullptr;
    }
    if (ends_at_op) *ends_at_op = closed ? 0 : ended_at;
    ++g_tallies.made;
    tl_outcome = closed ? "made, a closed loop" : "made";
    {
        const op_entry *e = ended_at ? PPC::decode(ended_at) : nullptr;
        std::snprintf(tl_outcome_detail, sizeof tl_outcome_detail, "%u instructions, ends before %s", made->n, e && e->name ? e->name : "nothing");
    }
    if (log_made)
        std::fprintf(stderr, "[ppc-mir] #%u at %#llx: %u instructions, %zu segments%s, %zu sites\n", id,
                     static_cast<unsigned long long>(made->ea), made->n, made->segments.size(), t.loops ? ", a loop" : "",
                     made->sites.size());
    return made;
}

u64 native_run_host_call(core *c, u64 op, u64 cia, i64 *budget) { return host_call_from_mir(c, op, cia, budget); }
u64 native_run_handler(core *c, u64 op, u64 exec) { return interpret_from_mir(c, op, exec); }
bool trace_waits_only(const trace &t) { return waits_only(t); }

} // namespace PPC::jit
