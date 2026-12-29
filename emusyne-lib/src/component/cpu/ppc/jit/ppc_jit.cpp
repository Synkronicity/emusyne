#include <cstdio>
#include <atomic>
#include "ppc_jit.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <array>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_map>
#include <string_view>

#include "a64.h"
#include "helpers/jit_guards.h"
#include "helpers/report_unmodelled.h"
#include "component/cpu/ppc/ppc.h"
#include "helpers/mir_code_allocator.h"
#include "vendor/mir/mir-code-alloc.h"

// The PowerPC JIT's compiler: X360_PPC_JIT_DESIGN.md. The semantics are the cached interpreter's
// handlers' (ci/ppc_ci.cpp), instruction for instruction: the same names chosen the same way, the
// same results in the same order, so a run with native blocks is the CI's run exactly.
namespace PPC::jit {

u64 call_site_counts[CALL_SITES];
std::atomic<u32> call_site_next{0};
// XBOX360_JIT_FCMP_CHECK=1: native fcmpu's result and operands against the registers in memory
// (after its block's registers are written back), each difference printed (the first 64).
// =2: also every FPR the cache holds clean, against memory (a stale copy is a difference): `held`
// the guest FPRs stored after the two operands, in ascending order.
void check_fcmp_cache(core &c, u32 held, u64 cia, const u64 *seen) {
    static std::atomic<u32> told{0};
    u32 i = 2;
    for (u32 r = 0; r < 32; ++r)
        if ((held >> r) & 1) {
            if (seen[i] != c.regs.fpr[r] && told.fetch_add(1) < 64)
                std::fprintf(stderr, "[jit fcache] %08llx f%u cached %016llx, memory %016llx (thread %u)\n",
                             static_cast<unsigned long long>(cia), r, static_cast<unsigned long long>(seen[i]),
                             static_cast<unsigned long long>(c.regs.fpr[r]), static_cast<unsigned>(c.regs.pir));
            ++i;
        }
}
void check_fcmp(core &c, u32 op, u64 cia, const u64 *seen) {
    const u32 fa = (op >> 16) & 31, fb = (op >> 11) & 31, field = (op >> 23) & 7;
    const u64 A = c.regs.fpr[fa], B = c.regs.fpr[fb];
    const double a = std::bit_cast<double>(A), b = std::bit_cast<double>(B);
    const u32 cc = (a != a || b != b) ? 1 : a < b ? 8 : a > b ? 4 : 2;
    static std::atomic<u32> told{0};
    if ((cc != c.regs.crf[field] || A != seen[0] || B != seen[1]) && told.fetch_add(1) < 64)
        std::fprintf(stderr, "[jit fcmp] %08llx f%u f%u cr%u: native %x from %016llx %016llx, memory %x from %016llx %016llx (thread %u)\n",
                     static_cast<unsigned long long>(cia), fa, fb, field, c.regs.crf[field], static_cast<unsigned long long>(seen[0]),
                     static_cast<unsigned long long>(seen[1]), cc, static_cast<unsigned long long>(A), static_cast<unsigned long long>(B),
                     static_cast<unsigned>(c.regs.pir));
}
namespace {
using namespace a64;

// Pinned (section 5): the CPU, the window, the run state, and the aperture (the CI's handlers'
// fourth preserve-none argument: entered with it, every way out leaves it there). 31 is SP in an
// add/sub immediate and as an address's base.
constexpr u32 CPU = 20, WIN = 21, RS = 22, AP = 23, SP = 31;
// Scratch.
constexpr u32 T0 = 9, T1 = 10, T2 = 11, T3 = 12, T4 = 13, D0 = 16, D1 = 17;
// The budget (rule 1): the run state's, held in x15 while native code runs. A block's entry loads
// it (a link enters past that load, with it live), a charge is a subs on it, and every way out
// (an exit, the dispatch, a helper call, a fault, a guard's) stores it back.
constexpr u32 BUD = 15;
// Lazy CR: a compare's field held as the host's NZCV here (mrs) until something needs its byte.
constexpr u32 CRSNAP = 14;
// XBOX360_JIT_LAZY_CR=0: each compare builds its CR byte at once, as before 2026-12-12.
bool lazy_cr() {
    static const bool on = [] {
        const char *v = std::getenv("XBOX360_JIT_LAZY_CR");
        return !v || *v != '0';
    }();
    return on;
}
// The CR nibble (LT GT EQ in bits 3-1) for each NZCV (N 8, Z 4, C 2, V 1), four bits each: a
// signed compare's, an unsigned one's.
constexpr u64 cr_nibbles(bool is_signed) {
    u64 t = 0;
    for (u32 f = 0; f < 16; ++f) {
        const bool n = f & 8, z = f & 4, c = f & 2, v = f & 1;
        const bool lt = is_signed ? n != v : !c, gt = is_signed ? !z && n == v : c && !z;
        t |= static_cast<u64>((lt ? 8 : 0) | (gt ? 4 : 0) | (z ? 2 : 0)) << (4 * f);
    }
    return t;
}
// Instructions a pending CR field (compiler::cr_pending) stays pending over: emitted inline, with
// no call into C, no read or write of the CR's bytes in memory (a bc's read: cr_ready; a record
// form's write: cr_from_flags), and XER[SO] unchanged (no OE form). Anything else builds it first.
bool keeps_cr(op_id id, u32 op) {
    switch (id) {
        case op_id::add: case op_id::addc: case op_id::adde: case op_id::addze: case op_id::addme: case op_id::subf:
        case op_id::subfc: case op_id::subfe: case op_id::subfze: case op_id::subfme: case op_id::neg: case op_id::mullw:
        case op_id::mulld: case op_id::divw: case op_id::divwu: case op_id::divd: case op_id::divdu:
            return !((op >> 10) & 1); // OE: XER[SO]
        case op_id::addi: case op_id::addis: case op_id::addic: case op_id::addic_rc: case op_id::subfic: case op_id::mulli:
        case op_id::mulhw: case op_id::mulhwu: case op_id::mulhd: case op_id::mulhdu:
        case op_id::and_: case op_id::andc: case op_id::andi_rc: case op_id::andis_rc: case op_id::or_: case op_id::orc:
        case op_id::ori: case op_id::oris: case op_id::xor_: case op_id::xori: case op_id::xoris: case op_id::nand:
        case op_id::nor: case op_id::eqv: case op_id::extsb: case op_id::extsh: case op_id::extsw: case op_id::cntlzw:
        case op_id::cntlzd: case op_id::rlwinm: case op_id::rlwimi: case op_id::rlwnm: case op_id::rldicl: case op_id::rldicr:
        case op_id::rldic: case op_id::rldimi: case op_id::rldcl: case op_id::rldcr: case op_id::slw: case op_id::srw:
        case op_id::sraw: case op_id::srawi: case op_id::sld: case op_id::srd: case op_id::srad: case op_id::sradi:
        case op_id::lbz: case op_id::lbzu: case op_id::lbzx: case op_id::lbzux: case op_id::lhz: case op_id::lhzu:
        case op_id::lhzx: case op_id::lhzux: case op_id::lha: case op_id::lhau: case op_id::lhax: case op_id::lhaux:
        case op_id::lwz: case op_id::lwzu: case op_id::lwzx: case op_id::lwzux: case op_id::lwa: case op_id::lwax:
        case op_id::lwaux: case op_id::ld: case op_id::ldu: case op_id::ldx: case op_id::ldux: case op_id::lhbrx:
        case op_id::lwbrx: case op_id::ldbrx: case op_id::stb: case op_id::stbu: case op_id::stbx: case op_id::stbux:
        case op_id::sth: case op_id::sthu: case op_id::sthx: case op_id::sthux: case op_id::stw: case op_id::stwu:
        case op_id::stwx: case op_id::stwux: case op_id::std: case op_id::stdu: case op_id::stdx: case op_id::stdux:
        case op_id::sthbrx: case op_id::stwbrx: case op_id::stdbrx: case op_id::cmp: case op_id::cmpi: case op_id::cmpl:
        case op_id::cmpli: case op_id::b: case op_id::bc: case op_id::bclr: case op_id::bcctr:
            return true;
        default:
            return false;
    }
}
// XBOX360_JIT_CR_AS_WAS=1: a pending CR field written to memory before a branch reads it, by record forms at once, and before
// any FP or VMX instruction, as before 2026-12-28 (a test's).
bool cr_as_was() {
    static const bool off = std::getenv("XBOX360_JIT_CR_AS_WAS") != nullptr;
    return off;
}
// The FP and vector instructions it stays pending over: all but those that read or write a CR field (compares, record forms)
// or more than their registers (mtfsf and its kin). One that calls into C writes it first by itself (call_interpreter).
bool keeps_cr_unit(std::string_view name, u32 op) {
    if (cr_as_was() || name.empty()) return false;
    if (name.starts_with("lf") || name.starts_with("stf") || name.starts_with("lv") || name.starts_with("stv")) return true;
    if (name[0] == 'v') return !name.starts_with("vcmp");
    return name[0] == 'f' && !name.starts_with("fcmp") && !(op & 1);
}
// XBOX360_JIT_LOOK_AT_PAGES=1 (a test's): into another page, by a link or along a trace, only where the aperture has code for the
// address now. A page whose TLB entry was evicted has none until the miss is taken, which code the engine follows passes by: the one
// thing in which it differs from the cached interpreter's on the fixed clock (Far Cry 3 to 80 G cycles: with this nothing does).
bool looks_at_pages() {
    static const bool on = std::getenv("XBOX360_JIT_LOOK_AT_PAGES") != nullptr;
    return on;
}
// (Test switches, looked up once: the environment has a lock of its own on macOS, and a trace asks some of them for each segment.)
bool no_links() {
    static const bool on = std::getenv("XBOX360_JIT_NO_LINKS") != nullptr;
    return on;
}
bool no_vmx_calls() {
    static const bool on = std::getenv("XBOX360_JIT_NO_VMX_CALLS") != nullptr;
    return on;
}
// The guest GPRs' host registers, in order of assignment.
constexpr u32 POOL[] = {19, 24, 25, 26, 27, 28, 0, 1, 2, 3, 4, 5, 6, 7, 8};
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
bool access_of(op_id id, access &k) {
    struct row { op_id id; u32 size; bool sign, rev, store, ds, indexed, update; };
    static constexpr row rows[] = {
        {op_id::lbz, 1, false, false, false, false, false, false}, {op_id::lbzu, 1, false, false, false, false, false, true},
        {op_id::lbzx, 1, false, false, false, false, true, false}, {op_id::lbzux, 1, false, false, false, false, true, true},
        {op_id::lhz, 2, false, false, false, false, false, false}, {op_id::lhzu, 2, false, false, false, false, false, true},
        {op_id::lhzx, 2, false, false, false, false, true, false}, {op_id::lhzux, 2, false, false, false, false, true, true},
        {op_id::lha, 2, true, false, false, false, false, false}, {op_id::lhau, 2, true, false, false, false, false, true},
        {op_id::lhax, 2, true, false, false, false, true, false}, {op_id::lhaux, 2, true, false, false, false, true, true},
        {op_id::lwz, 4, false, false, false, false, false, false}, {op_id::lwzu, 4, false, false, false, false, false, true},
        {op_id::lwzx, 4, false, false, false, false, true, false}, {op_id::lwzux, 4, false, false, false, false, true, true},
        {op_id::lwa, 4, true, false, false, true, false, false}, {op_id::lwax, 4, true, false, false, false, true, false},
        {op_id::lwaux, 4, true, false, false, false, true, true},
        {op_id::ld, 8, false, false, false, true, false, false}, {op_id::ldu, 8, false, false, false, true, false, true},
        {op_id::ldx, 8, false, false, false, false, true, false}, {op_id::ldux, 8, false, false, false, false, true, true},
        {op_id::lhbrx, 2, false, true, false, false, true, false}, {op_id::lwbrx, 4, false, true, false, false, true, false},
        {op_id::ldbrx, 8, false, true, false, false, true, false},
        {op_id::stb, 1, false, false, true, false, false, false}, {op_id::stbu, 1, false, false, true, false, false, true},
        {op_id::stbx, 1, false, false, true, false, true, false}, {op_id::stbux, 1, false, false, true, false, true, true},
        {op_id::sth, 2, false, false, true, false, false, false}, {op_id::sthu, 2, false, false, true, false, false, true},
        {op_id::sthx, 2, false, false, true, false, true, false}, {op_id::sthux, 2, false, false, true, false, true, true},
        {op_id::stw, 4, false, false, true, false, false, false}, {op_id::stwu, 4, false, false, true, false, false, true},
        {op_id::stwx, 4, false, false, true, false, true, false}, {op_id::stwux, 4, false, false, true, false, true, true},
        {op_id::std, 8, false, false, true, true, false, false}, {op_id::stdu, 8, false, false, true, true, false, true},
        {op_id::stdx, 8, false, false, true, false, true, false}, {op_id::stdux, 8, false, false, true, false, true, true},
        {op_id::sthbrx, 2, false, true, true, false, true, false}, {op_id::stwbrx, 4, false, true, true, false, true, false},
        {op_id::stdbrx, 8, false, true, true, false, true, false},
    };
    for (const row &r : rows)
        if (id == r.id) {
            k = {r.size, r.sign, r.rev, r.store, r.ds, r.indexed, r.update};
            return true;
        }
    return false;
}

} // namespace

// hostcall from native code (compiler::emit): the machine's call, its cycles off the budget, as the
// CI's h_hostcall. 1 where it ran (the PC is where it goes on), 0 where the machine has none.
static u64 host_call_from_native(core *c, u64 op, u64 cia, i64 *budget, void *state) {
    u64 cycles;
    call_out();
    native_host_call = true;
    const bool ran = run_host_call(*c, static_cast<u32>(op), cia, cycles);
    native_host_call = false;
    if (ran) *budget -= static_cast<i64>(cycles);
    return called_out(state, ran);
}

bool describe_access(u32 op, access_desc &d) {
    const op_entry *e = PPC::decode(op);
    access k;
    if (!e || !access_of(e->id, k)) return false;
    d = {k.size, k.sign, k.rev, k.store, k.ds, k.indexed, k.update};
    return true;
}

namespace {
// A load or store at any offset, x17 the scratch where the scaled form does not reach.
void far_load(buffer &a, u32 rt, u32 rn, u32 off, u32 size) {
    if (buffer::fits(size, off)) return a.ldr_off(rt, rn, off, size);
    a.mov_imm(D1, off);
    a.ldr_reg(rt, rn, D1, size);
}
void far_store(buffer &a, u32 rt, u32 rn, u32 off, u32 size) {
    if (buffer::fits(size, off)) return a.str_off(rt, rn, off, size);
    a.mov_imm(D1, off);
    a.str_reg(rt, rn, D1, size);
}
constexpr u64 SRR1_FROM_MSR = 0xffffffff80000000ull | 0x07c00000ull | 0xffffull;
// The MSR an interrupt is taken with (core::deliver), in place in `msr`: hypervisor state where the LPCR's `lpes` is 0
// (0: always), else as it was. Spends x1 and x17.
void interrupt_msr(buffer &a, const layout &L, u32 msr, u64 lpes) {
    constexpr u64 CLEARED = MSR_IR | MSR_DR | MSR_EE | MSR_RI | MSR_PR | MSR_FP | MSR_VEC | MSR_FE0 | MSR_FE1 | MSR_BE | MSR_SE | MSR_PMM;
    a.mov_imm(1, ~CLEARED);
    a.and_(msr, msr, 1);
    a.orr_imm(msr, msr, MSR_SF);
    if (lpes) {
        far_load(a, 1, CPU, L.shared, 8);
        far_load(a, 1, 1, L.sh_lpcr_now, 4);
        const u32 as_it_was = a.tbnz(1, static_cast<u32>(std::countr_zero(lpes)));
        a.orr_imm(msr, msr, MSR_HV);
        a.bind(as_it_was, a.pos());
    } else a.orr_imm(msr, msr, MSR_HV);
    const u32 supervisor = a.tbz(msr, static_cast<u32>(std::countr_zero(MSR_HV)));
    a.and_imm(msr, msr, ~MSR_LE);
    a.bind(supervisor, a.pos());
}
} // namespace

// A mode change (sc, rfid, hrfid, mtmsr, mtmsrd, an interrupt let through), what ci::engine::go_on does for one without
// leaving native code, as ppc_x64.cpp's mode_stub: the new MSR in x9 and PC in x10, every guest register in memory, the
// budget or count back in the run state. With MSR[EE] set and an interrupt perhaps pending (irq_hint), this thread's
// vectors are looked at as the machine does (external_check): the highest above its priority is taken here, the mode then
// the interrupt's. The mode's entry (mode_entry) gives its translation context, made this thread's as
// host_mmu::select_context makes it, its aperture and window, and the run state its FP and VMX bits want; then on by the
// dispatch. The decrementer's, and an entry not good (any more), go to C with the MSR and PC stored (h_go_ee, h_go_mode).
// A kick (AArch64's move x22 to the exit context, or arm the active run state's pages: ci::engine::kick_budget) may come
// anywhere in here: the run state gone on in is made this thread's active one and x22 before the kick flag is looked at,
// and a kick seen there ends the chain; one after it finds x22 the active state, and the next block's guard leaves.
void *a64_mode_stub(const layout &L) {
    static void *const stub = [&L]() -> void * {
        buffer a;
        // x9 the MSR, x10 the PC; x8 the mode's entry, x0 the contexts' step, x3 this thread's record, x4 the context,
        // x5 the one it had, x6 the host thread's state, x7 the window, x2 the run state gone on in.
        constexpr u32 MSR = T0, PC = T1, E = 8, STEP = 0, REC = 3, CTX = 4, WAS = 5, TH = 6, WINDOW = 7, TO = 2;
        std::vector<u32> slow, slow_ee, closed, moved_since, kicked;
        const auto at = [](size_t offset) { return static_cast<u32>(offset); };
        const auto through = [&](void *p) {
            a.mov_imm(D1, reinterpret_cast<u64>(p));
            a.ldp(WIN, D0, D1, -16);
            a.br(D0);
        };
        const u32 top = a.pos();
        far_store(a, MSR, CPU, L.msr, 8);
        far_store(a, PC, CPU, L.pc, 8);
        closed.push_back(a.tbz(MSR, static_cast<u32>(std::countr_zero(MSR_EE))));
        if (L.irq_hint) {
            far_load(a, T2, CPU, L.irq_hint, 1);
            closed.push_back(a.cbz(T2));
            far_load(a, 0, CPU, L.irq_pending, 8);
            slow_ee.push_back(a.cbz(0, 0, true));
            // The hint cleared first (a full barrier), then what it stands for looked at: whatever comes after sets it again.
            far_store(a, ZR, CPU, L.irq_hint, 1);
            a.dmb_ish();
            far_load(a, T2, CPU, L.dec_pending, 1);
            slow_ee.push_back(a.cbnz(T2)); // (which sets it)
            a.ldr_off(T2, 0, 0, 8); // the vectors pending, low; those held back, high
            a.lsr_imm(T3, T2, 32);
            a.bic(T2, T2, T3, false);
            a.and_imm(T2, T2, 0xfffffffeu, false);
            closed.push_back(a.cbz(T2));
            a.clz(T3, T2, false);
            a.movz(T4, 31, 0, false);
            a.sub(T3, T4, T3, false); // the highest vector's number
            a.cmp_imm(T3, 31, false);
            closed.push_back(a.b_cond(EQ));
            a.lsl_imm(T4, T3, 2, false);
            far_load(a, 0, CPU, L.irq_priority, 8);
            a.ldr_off(1, 0, 0, 1);
            a.cmp(T4, 1, false);
            closed.push_back(a.b_cond(LS));
            // Taken (core::take_external_interrupt).
            a.movz(1, 1, 0, false);
            far_store(a, 1, CPU, L.irq_hint, 1);
            far_load(a, 0, CPU, L.irq_counts, 8);
            a.add(0, 0, T3, true, 3);
            a.ldr_off(1, 0, 0, 8);
            a.add_imm(1, 1, 1);
            a.str_off(1, 0, 0, 8);
            far_store(a, PC, CPU, L.srr0, 8);
            a.mov_imm(1, SRR1_FROM_MSR);
            a.and_(1, 1, MSR);
            far_store(a, 1, CPU, L.srr1, 8);
            interrupt_msr(a, L, MSR, LPCR_LPES0);
            far_load(a, 1, CPU, L.interrupts_taken, 8);
            a.add_imm(1, 1, 1);
            far_store(a, 1, CPU, L.interrupts_taken, 8);
            a.movz(PC, 0x500, 0);
            a.bind(a.b(), top); // (EE clear now)
        } else slow_ee.push_back(a.b());
        for (const u32 from : closed) a.bind(from, a.pos());
        // The mode's entry in x8: SF 63, HV 60, PR 14, IR 5, DR 4.
        a.lsr_imm(T2, MSR, 59), a.and_imm(T2, T2, 16);
        a.lsr_imm(T3, MSR, 57), a.and_imm(T3, T3, 8), a.orr(T2, T2, T3);
        a.lsr_imm(T3, MSR, 12), a.and_imm(T3, T3, 4), a.orr(T2, T2, T3);
        a.lsr_imm(T3, MSR, 4), a.and_imm(T3, T3, 3), a.orr(T2, T2, T3);
        far_load(a, E, CPU, L.modes, 8);
        slow.push_back(a.cbz(E, 0, true)); // (none: a test harness's core)
        a.add(E, E, T2, true, MODE_ENTRY_SHIFT);
        // Good still?
        a.mov_imm(STEP, reinterpret_cast<u64>(L.contexts_moved));
        a.ldr_off(1, STEP, 0, 8);
        a.ldr_off(T2, E, at(offsetof(mode_entry, moved)), 8);
        a.cmp(1, T2);
        slow.push_back(a.b_cond(NE));
        a.ldr_off(1, E, at(offsetof(mode_entry, changes_at)), 8);
        a.ldr_off(1, 1, 0, 8);
        a.ldr_off(T2, E, at(offsetof(mode_entry, changes)), 8);
        a.cmp(1, T2);
        slow.push_back(a.b_cond(NE));
        a.ldr_off(1, E, at(offsetof(mode_entry, stale_at)), 8);
        a.ldr_off(1, 1, 0, 1);
        slow.push_back(a.cbnz(1));
        // A PC above 4 GB: a key, where this mode folds one.
        a.lsr_imm(1, PC, 32);
        const u32 plain = a.cbz(1, 0, true);
        a.ldr_off(1, E, at(offsetof(mode_entry, fold_here)), 1);
        slow.push_back(a.cbz(1));
        a.mov_imm(1, ~0xff'7fff'ffffull);
        a.tst(PC, 1);
        slow.push_back(a.b_cond(NE));
        a.bind(plain, a.pos());
        // The context.
        a.ldr_off(REC, E, at(offsetof(mode_entry, record)), 8);
        a.ldr_off(CTX, E, at(offsetof(mode_entry, context)), 8);
        a.ldr_off(WAS, REC, 0, 8);
        a.cmp(WAS, CTX);
        const u32 same = a.b_cond(EQ);
        a.str_off(CTX, REC, 0, 8);
        a.dmb_ish(); // (this thread's the context's now: then whether one was given another key meanwhile)
        a.ldr_off(1, STEP, 0, 8);
        a.ldr_off(T2, E, at(offsetof(mode_entry, moved)), 8);
        a.cmp(1, T2);
        moved_since.push_back(a.b_cond(NE));
        for (u32 k = 0; k < sizeof(mode_entry::mirrors); k += 16)
            a.ldp(1, T2, E, static_cast<i32>(offsetof(mode_entry, mirrors) + k)), a.stp(1, T2, REC, static_cast<i32>(8 + k));
        a.mov_imm(1, reinterpret_cast<u64>(L.context_clock));
        a.ldr_off(1, 1, 0, 8);
        a.ldr_off(T2, E, at(offsetof(mode_entry, last_use)), 8);
        a.str_off(1, T2, 0, 8);
        a.bind(same, a.pos());
        // The host thread's state.
        a.ldr_off(TH, E, at(offsetof(mode_entry, thread)), 8);
        a.ldr_off(1, E, at(offsetof(mode_entry, key)), 8);
        far_store(a, 1, TH, L.th_key, 8);
        a.ldr_off(AP, E, at(offsetof(mode_entry, aperture)), 8);
        far_store(a, AP, TH, L.th_aperture, 8);
        a.ldr_off(WINDOW, E, at(offsetof(mode_entry, window)), 8);
        far_store(a, WINDOW, TH, L.th_window, 8);
        far_load(a, 1, TH, L.th_native_modes, 8);
        a.add_imm(1, 1, 1);
        far_store(a, 1, TH, L.th_native_modes, 8);
        // FPSCR[RN] other than the one the host's FPCR is in (mtfsf): the FPCR in it, FPCR.RMode (bits 22-23: nearest, up, down,
        // zero) from RN (nearest, zero, up, down), and the thread's record of both (ci::engine::enter's, chain_fpcr_back's).
        if (L.th_rounding) {
            far_load(a, T2, CPU, L.fpscr, 4);
            a.and_imm(T2, T2, 3, false);
            far_load(a, 1, TH, L.th_rounding, 4);
            a.cmp(T2, 1, false);
            const u32 same_rn = a.b_cond(EQ);
            far_store(a, T2, TH, L.th_rounding, 4);
            a.movz(T3, 0x9c, 0, false); // RMode of RN 3, 2, 1, 0: 10 01 11 00
            a.lsl_imm(T2, T2, 1, false);
            a.lsrv(T3, T3, T2, false);
            a.and_imm(T3, T3, 3, false);
            far_load(a, 1, TH, L.th_fpcr, 8);
            a.and_imm(1, 1, ~(3ull << 22));
            a.orr(1, 1, T3, true, 0, 22);
            far_store(a, 1, TH, L.th_fpcr, 8);
            a.msr_fpcr(1);
            a.bind(same_rn, a.pos());
        }
        // The run state: w1 = FP off | VMX off << 1 (ci::fp_off and vec_off).
        a.lsr_imm(1, MSR, static_cast<u32>(std::countr_zero(MSR_FP)));
        a.mvn(1, 1, false);
        a.and_imm(1, 1, 1, false);
        far_load(a, T2, CPU, L.fpscr, 4);
        a.tst_imm(T2, L.fp_off_bits, false);
        a.cset(T2, NE);
        a.orr(1, 1, T2, false);
        a.lsr_imm(T2, MSR, 9, false); // MSR[VEC] at VSCR[NJ]'s bit
        far_load(a, T3, CPU, L.vscr, 4);
        a.and_(T2, T2, T3, false);
        a.mvn(T2, T2, false);
        a.lsr_imm(T2, T2, 16, false);
        a.and_imm(T2, T2, 1, false);
        a.orr(1, 1, T2, false, 0, 1);
        a.add(TO, E, 1, true, 3);
        a.ldr_off(TO, TO, at(offsetof(mode_entry, states)), 8);
        // Its place in the new mode, before it is the chain's (a kick copies the active one whole).
        far_store(a, ZR, TO, L.rs_at, 8);
        far_store(a, AP, TO, L.rs_aperture, 8);
        far_store(a, WINDOW, TO, L.rs_window, 8);
        a.ldr_off(1, E, at(offsetof(mode_entry, fold)), 2);
        far_store(a, 1, TO, L.rs_fold, 2);
        a.cmp(TO, RS);
        const u32 keep = a.b_cond(EQ);
        for (const u32 field : {L.rs_budget, L.rs_ram, L.rs_m, RS_ENTRY_SP, RS_ENTRY_LR}) far_load(a, 1, RS, field, 8), far_store(a, 1, TO, field, 8);
        far_store(a, ZR, TO, L.rs_exit, 1);
        far_store(a, ZR, TO, L.rs_left_op, 4);
        far_store(a, TO, TH, L.th_active, 8);
        far_store(a, TO, TH, L.th_last, 8);
        a.mov(RS, TO);
        a.bind(keep, a.pos());
        // A kick since the chain was entered, or in here: out to the run loop, in the new mode.
        far_load(a, 1, TH, L.th_kicked, 1);
        kicked.push_back(a.cbnz(1));
        // The dispatch.
        a.add_uxtw(D1, AP, PC, 1);
        a.ldr_off(D1, D1, 0, 8);
        a.ldp(WIN, D0, D1, -16);
        a.br(D0);

        for (const u32 from : kicked) a.bind(from, a.pos());
        a.movz(1, L.exit_mode, 0, false);
        far_store(a, 1, RS, L.rs_exit, 1);
        a.ret();
        for (const u32 from : moved_since) a.bind(from, a.pos());
        a.str_off(WAS, REC, 0, 8);
        for (const u32 from : slow) a.bind(from, a.pos());
        through(L.go_mode);
        for (const u32 from : slow_ee) a.bind(from, a.pos());
        through(L.go_ee);
        return pool_keep(a.w.data(), a.w.size() * 4);
    }();
    return stub;
}

namespace {
// A VMX op the interpreter's handler may run from native code: computation only (not a load or a
// store, not mtvscr, which changes the context; not the D3D packs, whose unknown types stop).
bool pure_vmx(std::string_view n) {
    if (n.empty() || n[0] != 'v') return false;
    return n.substr(0, 4) != "vpkd" && n.substr(0, 5) != "vupkd";
}
struct compiler {
    const layout &L;
    bool sf;
    buffer a;
    // Guest register state: its host register, whether loaded (equal to memory), whether dirty.
    u8 host[32];
    u32 loaded{}, dirty{};
    // Host registers of the pool not holding a guest register; when none is free, the least
    // recently used guest register the current instruction does not touch is evicted.
    u32 free_count{POOL_SIZE};
    u8 free_regs[POOL_SIZE];
    u32 last_use[32]{};
    u32 clock{};
    u32 pinned{};
    bool uses_fp{}, uses_vec{};
    // Exits in the middle of the block, their budget refunds patched once the count is known:
    // (the add's position, the instruction after which it leaves).
    // (the add's position, the instruction after which it leaves, its segment).
    std::vector<std::array<u32, 3>> refunds;
    std::vector<site> sites;
    // Free running's layout (rule 1): no budget in native code (x15 unused). A block's one check is
    // its entry's guard store, to its class's page (G0 integer, G1 FP, G2 VMX, G3 both), which a
    // kick arms as well as an off context: time to exit. Back edges store to it too (8 bytes on, so
    // the handler knows one), their registers' map a site.
    bool free{};
    // A unit's guard before its first instruction, not at the block's entry (XBOX360_JIT_UNIT_GUARDS=0: at the entry, as before
    // 2026-12-24): one store to the unit's page (UNIT_GUARD) before the first FP instruction, one before the first VMX one and,
    // apart, before the first VMX load, store or move (MOVE_GUARD: those need MSR[VEC] alone, not VSCR[NJ]), as the x86-64
    // tier's. An entry guard for the units a block uses fired whether or not its path reached them: with the kernel turning
    // FP and VMX on lazily, at the first instruction that needs one, a block whose FP was on a path not taken left at its
    // entry every time it ran with the unit off (Mass Effect's loads: 870,000 such exits a second). `fp_on` and the rest: the
    // stores made so far on this path.
    bool unit_guards{}, fp_on{}, vec_on{}, vec_moves{};
    // Which kinds of store the block has on any of its paths (a side tail starts its own afresh): the check that each unit
    // its emitters use has its guard somewhere (compile_pass's inline_units).
    bool fp_seen{}, vec_seen{}, moves_seen{};
    void unit_guard(u32 op, u32 index) {
        const op_entry *e = PPC::decode(op);
        if (!e || !e->name) return;
        const std::string_view name = e->name;
        const u32 primary = op >> 26;
        const bool vec = primary == 4 || primary == 5 || primary == 6 || (primary == 31 && (name.starts_with("lv") || name.starts_with("stv"))),
                   fp = primary == 59 || primary == 63 || name.starts_with("lf") || name.starts_with("stf");
        const auto is = [&](std::initializer_list<std::string_view> starts) {
            return std::any_of(starts.begin(), starts.end(), [&](std::string_view s) { return name.starts_with(s); });
        };
        const bool moves = vec && is({"lv", "stv", "mfvscr", "mtvscr", "vor", "vand", "vxor", "vnor", "vsel", "vperm", "vsldoi", "vsplt", "vmrg"});
        if ((!vec && !fp) || (fp && fp_on) || (vec && vec_on) || (moves && vec_moves)) return;
        (fp ? fp_on : moves ? vec_moves : vec_on) = true;
        (fp ? fp_seen : moves ? moves_seen : vec_seen) = true;
        note_site(index);
        a.str_off(ZR, RS, 4096 * (1 + (vec ? G_VEC : G_FP)) + (moves ? MOVE_GUARD : UNIT_GUARD), 8);
    }
    bool went_round{};
    std::vector<u32> calls, call_slots;
    // The device access being emitted's specialization (io_spec), and how many the block has.
    io_spec cur_spec{};
    u16 specialized{};
    // Conditional branches by how they decide: on NZCV, on a CR bit (tbz/tbnz), on a register.
    u16 flag_branches{}, bit_branches{}, reg_branches{};
    // The trace being compiled: the segment under way; whether another follows the current one
    // and where it starts; whether the current one's branch to the trace's start is a native loop
    // (its label: the trace's entry, past its charge); the back edges' charges and guard stores
    // (patched with the first segment's count and the trace's guard).
    u32 seg{};
    // Links (rule 6): allowed in this segment; its page by address and in RAM; the slots so far.
    bool link_ok{};
    std::vector<native_block::link> links;
    bool has_follow{}, loop_back{};
    u64 follow_ea{}, trace_start{};
    u32 loop_label{};
    std::vector<u32> back_charges, back_refunds, back_census, back_guards, back_counts;
    // A loop's guest registers kept in host registers across its back edges (rule 1): loaded once
    // before its head (loop_pre), and the head's state (each one's host register, those dirty); a
    // back edge in that state goes round with no stores or loads, one in another writes them back
    // and goes round through the loads. The guest registers held and written (the dry pass's
    // findings for the real one), and whether a register was ever evicted.
    // The block has guard stores (entry and back edges): only where it may use FP or VMX, whose
    // contexts (G1-G3) a guard checks. Kicks take the budget instead (jit_guards::kick_budget).
    bool guarded{true};
    bool loop_keep{};
    u32 loop_pre{}, head_loaded{}, head_dirty{};
    u8 head_host[32]{};
    u32 touched{}, written{};
    bool evicted{};

    compiler(const layout &l, bool mode64) : L(l), sf(mode64) {
        std::memset(host, 0xff, sizeof host);
        vforget();
        for (u32 i = 0; i < POOL_SIZE; ++i) free_regs[i] = static_cast<u8>(POOL[POOL_SIZE - 1 - i]);
        if (L.census) use_r.assign(USE_KEYS, 0), use_w.assign(USE_KEYS, 0);
    }
    // The census (L.census): how often this block's code reads and writes each piece of guest state,
    // for choosing which to pin (the report weighs them by the block's entries and loop rounds):
    // GPRs 0-31, then the FPR/VR cache's keys (VRs at 32-159, FPRs at 160-191), CR fields 192-199,
    // LR 200, CTR 201, XER 202.
    static constexpr u32 USE_VKEY = use_key::VR, USE_CR = use_key::CR, USE_LR = use_key::LR, USE_CTR = use_key::CTR,
                         USE_XER = use_key::XER, USE_KEYS = use_key::COUNT;
    std::vector<u32> use_r, use_w;
    void use(u32 key, bool write) {
        if (L.census) ++(write ? use_w : use_r)[key];
    }
    // A call into C (blr D0, its arguments set), counted by kind under the census in the run state's
    // calls (0 a device's access, 1 the time base, 2 the interpreter's handler, 3 a host call). T4
    // is free here: scratch, and the call clobbers it.
    // After a call that gave the run state to go on in, or 1 (called_out): x22 written only for another, as a kick between the
    // call's return and here may have moved it itself.
    void go_on_in() {
        const u32 same = a.tbnz(0, 0);
        a.mov(RS, 0);
        a.bind(same, a.pos());
    }
    void call_c(u32 kind) {
        if (L.census) {
            a.ldr_off(T4, RS, L.rs_calls + 8 * kind, 8);
            a.add_imm(T4, T4, 1);
            a.str_off(T4, RS, L.rs_calls + 8 * kind, 8);
            // This call's own count (x12/x13: no argument's, the call clobbers them anyway).
            const u32 slot = call_site_next.fetch_add(1, std::memory_order_relaxed);
            if (slot < CALL_SITES) {
                a.mov_imm(T3, reinterpret_cast<u64>(&call_site_counts[slot]));
                a.ldr_off(T4, T3, 0, 8);
                a.add_imm(T4, T4, 1);
                a.str_off(T4, T3, 0, 8);
            }
            call_slots.push_back(slot < CALL_SITES ? slot : ~0u);
        }
        a.blr(D0);
    }

    // The registers the next instruction touches: kept from eviction while it is emitted.
    bool room(std::initializer_list<u32> regs) {
        pinned = 0;
        for (u32 r : regs) pinned |= 1u << r;
        ++clock;
        return true;
    }
    u32 hold(u32 r) {
        if (host[r] != 0xff) {
            last_use[r] = clock;
            return host[r];
        }
        touched |= 1u << r;
        if (!free_count) {
            evicted = true;
            u32 victim = 32;
            for (u32 g = 0; g < 32; ++g)
                if (host[g] != 0xff && !(pinned >> g & 1) && (victim == 32 || last_use[g] < last_use[victim])) victim = g;
            if (dirty >> victim & 1) a.str_off(host[victim], CPU, L.gpr + 8 * victim, 8);
            free_regs[free_count++] = host[victim];
            host[victim] = 0xff;
            loaded &= ~(1u << victim);
            dirty &= ~(1u << victim);
        }
        host[r] = free_regs[--free_count];
        last_use[r] = clock;
        return host[r];
    }
    // A guest register to read: loaded from the CPU on its first read.
    u32 R(u32 r) {
        use(r, false);
        const u32 h = hold(r);
        if (!(loaded >> r & 1)) {
            a.ldr_off(h, CPU, L.gpr + 8 * r, 8);
            loaded |= 1u << r;
        }
        return h;
    }
    // A guest register to write: no load; dirty from here.
    u32 W(u32 r) {
        use(r, true);
        const u32 h = hold(r);
        loaded |= 1u << r;
        dirty |= 1u << r;
        written |= 1u << r;
        return h;
    }
    void write_back() {
        cr_store();
        for (u32 r = 0; r < 32; ++r)
            if (dirty >> r & 1) a.str_off(host[r], CPU, L.gpr + 8 * r, 8);
        vflush();
    }
    // Nothing cached, as at a block's entry (memory holds everything: after a write_back). A side
    // tail starts so.
    void forget_all() {
        std::memset(host, 0xff, sizeof host);
        loaded = dirty = pinned = 0;
        free_count = POOL_SIZE;
        for (u32 i = 0; i < POOL_SIZE; ++i) free_regs[i] = static_cast<u8>(POOL[POOL_SIZE - 1 - i]);
        // (vforget keeps the dirty bits, for the caller's vclean: cleared here, memory holding all.)
        vforget();
        vr_dirty[0] = vr_dirty[1] = vr_dirty[2] = 0;
        cr_pending = -1;
        flags_field = pending_flags = -1;
        carry_pos = ~0u;
        pending_carry = false;
        d1_vbase = false;
        loop_keep = false;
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
        if (cr_pending == static_cast<i32>(field)) cr_pending = -1; // this byte supersedes it
        use(USE_CR + field, true);
        use(USE_XER, false);
        a.cset(T0, lt);
        a.cset(T1, gt);
        a.cset(T2, EQ);
        a.lsl_imm(T0, T0, 3, false);
        a.orr(T0, T0, T1, false, 0, 2);
        a.orr(T0, T0, T2, false, 0, 1);
        a.ldr_off(T1, CPU, L.xer, 4);
        a.orr(T0, T0, T1, false, 1, 31); // | xer >> 31
        a.str_off(T0, CPU, L.crf + field, 1);
        // Native flags (rule 1): none of the above sets NZCV, so it still holds the compare. Where
        // this is the last thing an instruction emits, a bc right after it on this field's LT, GT
        // or EQ takes its condition from the flags instead of the CR byte.
        flags_field = static_cast<i32>(field), flags_lt = lt, flags_gt = gt, flags_pos = a.pos();
    }
    // The instruction being emitted's address.
    u64 cia_now{};
    // XER[CA] in the host's C flag (rule 1): where a carrying instruction's code ends with C equal
    // to the CA it stored, the next instruction, if it reads CA, takes it from C.
    u32 carry_pos{~0u};
    bool pending_carry{};
    // The compare's field the flags still hold at an instruction's start (-1: none).
    i32 flags_field{-1}, pending_flags{-1};
    cond flags_lt{LT}, flags_gt{GT};
    u32 flags_pos{};
    // Lazy CR (2026-12-12): the field a compare set, held as its NZCV in CRSNAP rather than as the
    // CR byte (ten instructions a compare, most never read: the next compare writes the field
    // first), signed or not; -1 none. Its byte is built where something needs it: on every way out
    // (write_back, back_edge: there only, the state left as it is), before any instruction keeps_cr
    // does not list, before a bc reads its byte (cr_ready), and at a fault from the site's map.
    i32 cr_pending{-1};
    // The trace's side tails (jit::side_tail) a branch's static exit may go on into, and the exits
    // that do: (the b's position, the tail). Off (nullptr) while the tails themselves are compiled.
    const std::vector<side_tail> *tails{};
    std::vector<std::pair<u32, u32>> tail_jumps;
    bool cr_pending_signed{};
    // The pending field's byte to the register file (x16, x17 scratch: the dispatch's; no flags,
    // CRSNAP kept). The state as it was: for code on one way out, or before cr_sync drops it.
    void cr_store() {
        if (cr_pending < 0) return;
        a.lsr_imm(D0, CRSNAP, 26, false); // the NZCV nibble times 4
        a.mov_imm(D1, cr_nibbles(cr_pending_signed));
        a.lsrv(D1, D1, D0);
        a.and_imm(D1, D1, 0xe, false);
        a.ldr_off(D0, CPU, L.xer, 4);
        a.orr(D1, D1, D0, false, 1, 31); // | XER[SO]
        a.str_off(D1, CPU, L.crf + static_cast<u32>(cr_pending), 1);
        d1_vbase = false;
    }
    // ... and no longer pending (on the one way on).
    void cr_sync() {
        cr_store();
        cr_pending = -1;
    }
    // Before code reads field f's byte.
    void cr_ready(u32 f) {
        if (cr_pending == static_cast<i32>(f)) cr_sync();
    }
    // The field from here on the flags just set: kept in CRSNAP (an earlier pending value of it is dead: this one overwrites
    // it), and in NZCV for a bc right after (as cr_from_flags leaves them).
    void cr_lazy(u32 field, bool is_signed) {
        a.mrs_nzcv(CRSNAP);
        cr_pending = static_cast<i32>(field);
        cr_pending_signed = is_signed;
        flags_field = static_cast<i32>(field), flags_lt = is_signed ? LT : LO, flags_gt = is_signed ? GT : HI, flags_pos = a.pos();
    }
    // Rc=1: CR0 from the result, in the mode's width.
    void record(u32 v) {
        if (lazy_cr() && !cr_as_was()) { // pending, as a compare's (most are read by the next branch alone, or not at all)
            if (cr_pending > 0) cr_sync();
            use(USE_CR, true);
            a.cmp_imm(v, 0, sf);
            cr_lazy(0, true);
            return;
        }
        a.cmp_imm(v, 0, sf);
        cr_from_flags(0, LT, GT);
    }
    // The hypervisor's real mode (trace::keyed): its addresses without the key, which stays in the PC's upper word. One
    // trace serves every key: a PC written is its low word alone, a link's address takes the PC's key, a data address
    // with a key is folded where the chain folds them (effective), as the cached interpreter's keyed blocks do.
    bool keyed{};
    // The PC as an exit leaves it: `pc`, in keyed code its low word (the key above it stays).
    void store_pc(u32 scratch, u64 pc) {
        a.mov_imm(scratch, keyed ? pc & 0xffffffffull : pc);
        a.str_off(scratch, CPU, L.pc, keyed ? 4 : 8);
    }
    // `pc` as the PC holds it, into `to`: with its key in keyed code (`pc` below 2 GB there).
    void full_pc(u32 to, u64 pc) {
        if (!keyed) return a.mov_imm(to, pc);
        a.ldr_off(to, CPU, L.pc + 4, 4);
        a.lsl_imm(to, to, 32);
        orr_const(to, to, pc & 0xffffffffull);
    }
    // To a record of the CI's by its P (h_go_pc64), everything written back.
    void go_through(void *p) {
        budget_out();
        a.mov_imm(D1, reinterpret_cast<u64>(p));
        a.ldp(WIN, D0, D1, -16);
        a.br(D0);
        d1_vbase = false;
    }
    // Out of native code to the run loop: the budget back to the run state first.
    void leave() {
        budget_out();
        a.ret();
    }
    // ---- Mode changes (a64_mode_stub) ----
    // Whether sc, rfid, hrfid, mtmsr, mtmsrd and an interrupt let through go on in native code (the engine's chains go on
    // in place and the machine gives each mode's facts: layout::modes). XBOX360_JIT_MODES=0: the cached interpreter's.
    bool native_modes() const { return L.modes && a64_mode_stub(L); }
    // On in the mode of the MSR in T0 at the PC in T1, everything written back.
    void enter_mode() {
        budget_out();
        a.mov_imm(D0, reinterpret_cast<u64>(a64_mode_stub(L)));
        a.br(D0);
        d1_vbase = false;
    }
    // An interrupt let through, perhaps, with the next instruction at `next` (the registers written back): taken where it
    // is, natively where the machine lets native code ask for it (free running), else out for the loop to ask.
    void leave_ee(u64 next) {
        if (free && native_modes()) {
            if (L.irq_hint) {
                a.movz(T0, 1, 0, false);
                a.str_off(T0, CPU, L.irq_hint, 1);
            }
            a.ldr_off(T0, CPU, L.msr, 8);
            full_pc(T1, next);
            return enter_mode();
        }
        store_pc(T0, next);
        a.mov_imm(T0, L.exit_ee);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
    }
    // x15 out, before leaving native code or a call (which clobbers it). The exact layout's budget,
    // stored. Free running's count of what ran (run_state::count: native code's instructions and
    // its inline device accesses' cost, x15 counting down from 0 at each entry): added to the run
    // state's, D1 the scratch (the VR base is formed again after).
    void budget_out() {
        if (!free) {
            a.str_off(BUD, RS, L.rs_budget, 8);
            return;
        }
        if (!cycle_tally) return;
        a.ldr_off(D1, RS, L.rs_count, 8);
        a.add(D1, D1, BUD);
        a.str_off(D1, RS, L.rs_count, 8);
        d1_vbase = false;
    }
    // A device access done inline (a specialized cell, free running): its cost in the count (the
    // machine's path charges its own, in C).
    void device_count() {
        if (free && cycle_tally && L.device_cycles) a.sub_imm(BUD, BUD, L.device_cycles);
    }
    // ... and in again after a call: the budget reloaded; free running's count from 0.
    void budget_in() {
        if (!free) a.ldr_off(BUD, RS, L.rs_budget, 8);
        else if (cycle_tally) a.movz(BUD, 0, 0);
    }
    // XER[CA] from a host register holding 0 or 1. XER's word goes through a scratch the bit
    // isn't in (sraw and srad/sradi hand theirs over in T3).
    void set_ca(u32 bit) {
        use(USE_XER, true);
        const u32 x = bit == T3 ? T4 : T3;
        a.ldr_off(x, CPU, L.xer, 4);
        a.bfi(x, bit, 29, 1, false);
        a.str_off(x, CPU, L.xer, 4);
    }

    // The end of native code: to the block at a guest address (in D0 when dynamic), as the CI's
    // dispatch: the pc stored, its aperture slot's P loaded, [P-16] and [P-8] into x21 and x16.
    void dispatch_reg(bool check64) {
        a.str_off(D0, CPU, L.pc, 8);
        if (check64) {
            a.lsr_imm(T0, D0, 32);
            const u32 ok = a.cbz(T0, 0, true);
            u32 folded = ~0u;
            if (keyed) { // a key: dropped, where the chain folds PCs (ci::folds)
                a.ldr_off(T0, RS, L.rs_fold_pc, 1);
                const u32 no_fold = a.cbz(T0);
                a.mov_imm(T0, ~0xff'7fff'ffffull);
                a.tst(D0, T0);
                folded = a.b_cond(EQ);
                a.bind(no_fold, a.pos());
            }
            if (keyed && L.go_pc64) go_through(L.go_pc64);
            else {
                a.mov_imm(T0, L.exit_pc64);
                a.str_off(T0, RS, L.rs_exit, 1);
                leave();
            }
            a.bind(ok, a.pos());
            if (folded != ~0u) a.bind(folded, a.pos());
        }
        dispatch_tail();
    }
    // The aperture's slot for the pc in D0 (its low word: aperture + low word * 2, one add from the
    // pinned aperture), its P's [P-16] and [P-8] into x21 and x16, and on.
    void dispatch_tail() {
        if (free && cycle_tally) {
            // Free running: the count stays live in x15 into the target, entered 4 bytes in (a
            // direct block past its reset; any other entry a stub that adds it to the run state).
            a.add_uxtw(D1, AP, D0, 1);
            a.ldr_off(D1, D1, 0, 8);
            a.ldp(WIN, D0, D1, -16);
            a.add_imm(D0, D0, 4);
            a.br(D0);
            d1_vbase = false;
            return;
        }
        budget_out();
        a.add_uxtw(D1, AP, D0, 1);
        a.ldr_off(D1, D1, 0, 8);
        a.ldp(WIN, D0, D1, -16);
        a.br(D0);
    }
    // A static exit. To a block in the trace's first page (its code goes with this block's when the page does), or in another the
    // engine follows (trace::far_exits: it cuts the link where the code there goes, and drops this block where the mapping
    // changes), a link slot (rule 6): a `b` to the block's one way through the aperture (way_out) until the engine links it to
    // the target's native entry, which takes its own guard and charge. (From a trace's first segment into its own page alone
    // until 2026-12-28; the x86-64 tier's since 51a37fae8.) `absolute`: an absolute branch's target, which has no key: the PC's
    // goes (keyed code). `may_link` false: where the trace found the target's mapping changed.
    const trace *whole{};
    void dispatch(u64 target, bool may_tail = false, bool absolute = false, bool may_link = true) {
        // A branch's static exit to a side tail: on into its copy (compiled after the trace).
        if (may_tail && tails)
            for (u32 k = 0; k < tails->size(); ++k)
                if ((*tails)[k].ea == target) {
                    tail_jumps.push_back({a.b(), k});
                    return;
                }
        a.mov_imm(D0, target);
        a.str_off(D0, CPU, L.pc, keyed && !absolute ? 4 : 8);
        if (link_ok && may_link && !(keyed && absolute)) {
            const u32 at = static_cast<u32>(target & 0xfff);
            u32 physical = ~0u;
            if ((target >> 12) == (whole->segments[0].ea >> 12)) physical = (whole->segments[0].physical & ~0xfffu) | at;
            else
                for (const auto &[ea, there] : whole->far_exits)
                    if (ea == target) physical = there;
            if (looks_at_pages() && physical != ~0u && (target >> 12) != (whole->segments[0].ea >> 12)) {
                a.add_uxtw(D1, AP, D0, 1);
                a.ldr_off(D1, D1, 0, 8);
                a.ldr_off(T0, D1, 0, 8); // (code_tag; the miss record's 0)
                const u32 none = a.cbz(T0, 0, true);
                links.push_back({a.b(), target, physical});
                a.bind(none, a.pos());
                return dispatch_tail();
            }
            if (physical != ~0u) {
                links.push_back({a.b(), target, physical}); // (its target: way_out, at the end)
                return;
            }
        }
        dispatch_tail();
    }
    // The aperture's way for every link slot not linked, once in the block: the target in D0.
    u32 way_out() {
        if (links.empty()) return 0;
        const u32 at = a.pos();
        dispatch_tail();
        for (const auto &l : links) a.bind(l.offset, at);
        return at;
    }
    // ---- Exits out of the way ----
    // What a branch leaves the trace by, emitted at once (the registers' state is the branch's) and put aside, to go after the
    // trace's own code: that stays together, and passes no exit by a jump over it. (A third of a hot trace's code was exits, and
    // a fifth of native time in Far Cry 3 the wait for code after a jump.) `from`: the branch that goes there.
    struct piece {
        u32 from;
        std::vector<u32> code;
        std::vector<native_block::link> links; // their positions within the piece
        std::vector<std::pair<u32, u32>> tail_jumps;
    };
    std::vector<piece> pieces;
    u32 pieces_words{};
    template<class Exit> void aside(u32 from, Exit &&exit) {
        const u32 begin = a.pos();
        const size_t l = links.size(), t = tail_jumps.size(), others = refunds.size() + sites.size() + calls.size() + a.literal_q.size();
        exit();
        if (refunds.size() + sites.size() + calls.size() + a.literal_q.size() != others) __builtin_trap(); // (an exit has none: their positions would not follow)
        piece p{from, {a.w.begin() + begin, a.w.end()}, {links.begin() + static_cast<long>(l), links.end()}, {tail_jumps.begin() + static_cast<long>(t), tail_jumps.end()}};
        for (auto &x : p.links) x.offset -= begin;
        for (auto &x : p.tail_jumps) x.first -= begin;
        a.w.resize(begin);
        links.resize(l), tail_jumps.resize(t);
        pieces_words += static_cast<u32>(p.code.size());
        pieces.push_back(std::move(p));
        // XBOX360_JIT_EXITS_IN_LINE=1 (a test's): where they arise, jumped over.
        static const bool in_line = std::getenv("XBOX360_JIT_EXITS_IN_LINE") != nullptr;
        if (in_line) place_pieces(true);
    }
    void place_pieces(bool jumped_over) {
        if (pieces.empty()) return;
        const u32 over = jumped_over ? a.b() : 0;
        for (piece &p : pieces) {
            const u32 at = a.pos();
            a.w.insert(a.w.end(), p.code.begin(), p.code.end());
            for (auto &x : p.links) x.offset += at, links.push_back(x);
            for (auto &x : p.tail_jumps) x.first += at, tail_jumps.push_back(x);
            a.bind(p.from, at);
        }
        pieces.clear(), pieces_words = 0;
        if (jumped_over) a.bind(over, a.pos());
    }
    // Before each instruction: placed here where a tbz (+-8191 instructions) might not reach them later.
    void pieces_in_reach() {
        if (!pieces.empty() && a.pos() + pieces_words - pieces.front().from > 7000) place_pieces(true);
    }

    // The effective address of an access into T0 (the whole 64 bits), its window offset into T1. `whole` false: T0 not wanted
    // after it (no update, nothing looks at the address's own bits), so that a 32-bit program's comes in one instruction, the
    // 32-bit forms leaving the upper half zero, and not two.
    void effective(u32 op, const access &k, bool whole = true) {
        const u32 ra = f_ra(op), rb = f_rb(op);
        const bool zero = !k.update && ra == 0;
        static const bool two = std::getenv("XBOX360_JIT_WHOLE_EA") != nullptr; // (a test's: as before 2026-12-28)
        if (!sf && !whole && !two) {
            if (k.indexed) {
                if (zero) a.uxtw(T1, R(rb));
                else a.add(T1, R(ra), R(rb), false);
                return;
            }
            const i64 d = k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
            if (zero) a.mov_imm(T1, static_cast<u32>(d));
            else if (!d) a.uxtw(T1, R(ra));
            else if (d > 0 && d < 4096) a.add_imm(T1, R(ra), static_cast<u32>(d), false);
            else if (d < 0 && d > -4096) a.sub_imm(T1, R(ra), static_cast<u32>(-d), false);
            else {
                a.mov_imm(T4, static_cast<u32>(d));
                a.add(T1, R(ra), T4, false);
            }
            return;
        }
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
        else if (keyed) {
            // Keyed code's: below 4 GB as it is; above, its low word where the cached interpreter folds it (ci::folds has the
            // three forms and why: the chain folds, data relocation off, and a key alone, RAM's plain view, or its hashed or
            // encrypted one), else outside the window (as below).
            a.mov(T1, T0);
            a.lsr_imm(T2, T0, 32);
            const u32 low = a.cbz(T2, 0, true);
            std::vector<u32> outside, folds;
            a.ldr_off(T2, RS, L.rs_fold, 1);
            outside.push_back(a.cbz(T2));
            a.ldr_off(T2, CPU, L.msr, 8);
            outside.push_back(a.tbnz(T2, static_cast<u32>(std::countr_zero(MSR_DR))));
            a.mov_imm(T2, ~0xff'7fff'ffffull);
            a.tst(T0, T2);
            folds.push_back(a.b_cond(EQ));
            outside.push_back(a.tbz(T0, 63));
            a.tst_imm(T0, 0x7fff'ffff'e000'0000ull); // RAM's plain view
            folds.push_back(a.b_cond(EQ));
            a.mov_imm(T2, 0x7fff'fc00'8000'0000ull); // its hashed or encrypted view: bit 40 set
            a.tst(T0, T2);
            outside.push_back(a.b_cond(NE));
            folds.push_back(a.tbnz(T0, 40));
            for (const u32 from : outside) a.bind(from, a.pos());
            a.movz(T1, 1, 32);
            const u32 done = a.b();
            for (const u32 from : folds) a.bind(from, a.pos());
            a.uxtw(T1, T0);
            a.bind(done, a.pos());
            a.bind(low, a.pos());
        } else {
            // The address below 4 GB; above it, the window's never-mapped upper half (its start:
            // the access faults there as one above 4 GB). Three instructions, no branch.
            a.tst_imm(T0, 0xFFFFFFFF00000000ull);
            a.movz(T2, 1, 32);
            a.csel(T1, T0, T2, EQ);
        }
    }
    // An access's fault site. The FPRs and VRs the cache holds dirty stay in their NEON registers:
    // the site names their homes, and a fault writes them from the fault context's SIMD registers
    // (ci engine restore_vectors), so nothing is stored before the access (the owner, 2026-12-08).
    void note_site(u32 instruction) {
        site s{a.pos() * 4, static_cast<u16>(instruction), static_cast<u16>(seg), dirty, {}};
        std::memset(s.host, site::NONE, sizeof s.host);
        std::memcpy(s.host, host, sizeof host); // the GPRs' (this tier holds CR, LR, CTR and XER in memory)
        if (cr_pending >= 0) {
            // A lazy CR field: its byte from the fault context's CRSNAP (jit::site_cr).
            const u32 key = site::KEY_CR + static_cast<u32>(cr_pending);
            s.dirty |= 1ull << key;
            s.host[key] = site::COMPARE;
            site::compare k{};
            k.key = static_cast<u8>(key);
            k.a = static_cast<u8>(CRSNAP);
            k.is_signed = cr_pending_signed;
            k.nzcv = true;
            s.compares.push_back(k);
        }
        if (any_vdirty())
            for (u32 k = 0; k < VKEYS && s.vcount < VCOUNT; ++k)
                if (vdirty(k) && vr_host[k] != 0xff) {
                    s.vkey[s.vcount] = static_cast<u8>(k);
                    s.vhost[s.vcount] = vr_host[k];
                    ++s.vcount;
                }
        sites.push_back(s);
    }
    // A mid-block exit's refund of what it does not run (after instruction `last` of the segment),
    // patched once the count is known (free running: to its count, where the cycle tally keeps one).
    void refund(u32 last) {
        if (free && !cycle_tally) return;
        refunds.push_back({a.pos(), last, seg});
        a.add_imm(BUD, BUD, 0);
    }

    enum class result { done, end_before, end_after, follow };
    // A branch back to the trace's start: the registers to memory, the guard, the first segment's
    // charge (leaving at its start where the budget is spent), and on at the trace's entry.
    void back_edge() {
        // A pending CR field's byte first (the loop's head is compiled with none pending).
        cr_store();
        // Round in the head's state (its registers where it holds them, none dirty it does not
        // hold dirty): no stores or loads.
        bool keep = loop_keep && !(dirty & ~head_dirty);
        for (u32 r = 0; keep && r < 32; ++r)
            if ((head_loaded >> r & 1) && (host[r] != head_host[r] || !(loaded >> r & 1))) keep = false;
        if (!keep) write_back();
        else vflush(); // the loop's head starts with no VR cached
        if (L.census) {
            a.ldr_off(T0, RS, L.rs_native, 8);
            back_census.push_back(a.pos());
            a.add_imm(T0, T0, 0);
            a.str_off(T0, RS, L.rs_native, 8);
            // Its round (the block from the code's header, OWNER_BEFORE_CODE bytes before the first instruction).
            a.adr(T1, -static_cast<i32>(a.pos() * 4 + OWNER_BEFORE_CODE));
            a.ldr_off(T1, T1, 0, 8);
            a.ldr_off(T2, T1, rounds_offset(), 8);
            a.add_imm(T2, T2, 1);
            a.str_off(T2, T1, rounds_offset(), 8);
        }
        if (L.profile) {
            a.mov_imm(T0, trace_start & 0xffffffffu);
            a.str_off(T0, CPU, L.profile_pc, 4);
        }
        went_round = true;
        if (free) {
            // Free running: the block's guard (its page patched in at the end), as at its entry. A
            // kick's armed page stops the loop here, at its start, the registers it holds back to
            // memory by the handler from this site's map.
            note_site(0);
            back_guards.push_back(a.pos());
            a.str_off(ZR, RS, 4096 * (1 + G_EVENT) + 8, 8);
            // The round's count, after the guard (an event there leaves before the round runs).
            if (cycle_tally) back_counts.push_back(a.pos()), a.sub_imm(BUD, BUD, 0);
            const u32 jump = a.b();
            a.bind(jump, keep ? loop_label : loop_pre);
            return;
        }
        // No guard here: the context a guard checks cannot change inside a chain (what changes
        // MSR[FP/VEC], FPSCR[NI] or VSCR[NJ] ends it), and events take the budget (the charge
        // below).
        back_charges.push_back(a.pos());
        a.subs_imm(BUD, BUD, 0);
        const u32 ok = a.b_cond(PL);
        back_refunds.push_back(a.pos()); // spent: the charge given back, out at the loop's start
        a.add_imm(BUD, BUD, 0);
        if (keep) write_back();
        store_pc(T0, trace_start);
        a.mov_imm(T0, L.exit_budget);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(ok, a.pos());
        const u32 jump = a.b();
        a.bind(jump, keep ? loop_label : loop_pre);
    }
    // One instruction; end_before where it has no emitter (or no room).
    result emit(u32 op, u64 cia, u32 index);
    // A device's access (the CI's I/O cell): the layout's io_access helper, called with the guest
    // registers in memory; where it does not complete, out at the instruction for the interpreter.
    result emit_io(u32 op, u64 cia, u32 index) {
        access k;
        const op_entry *e = PPC::decode(op);
        static const bool no_call = std::getenv("XBOX360_JIT_NO_IO_CALL") != nullptr;
        if (no_call || !L.io_access || !e || !access_of(e->id, k)) return result::end_before;
        cr_sync(); // the device's call clobbers CRSNAP
        const u32 rd = f_rd(op), ra = f_ra(op);
        // Every guest register to memory; those in caller-saved host registers let go, and those the
        // helper writes there (rD of a load, an update form's rA) too.
        write_back();
        dirty = 0;
        vr_dirty[0] = vr_dirty[1] = vr_dirty[2] = 0;
        evicted = true; // a loop with a device access does not keep its registers
        for (u32 g = 0; g < 32; ++g) {
            if (host[g] == 0xff) continue;
            if (host[g] <= 8 || (!k.store && g == rd) || (k.update && g == ra)) {
                free_regs[free_count++] = host[g];
                host[g] = 0xff;
                loaded &= ~(1u << g);
            }
        }
        // A specialized cell (io_spec, free running): its address as the helper forms it, from the
        // registers in memory, against the one it was specialized at; where they match, the register's
        // word in host memory read (load-acquire) or, a task priority, written (store-release), with no
        // call, the registers' state as the call leaves it. Elsewhere, and where a task priority's
        // write would let a pending interrupt through, the machine's path below.
        u32 spec_done = ~0u;
        const io_spec spec = cur_spec;
        // The controller's other words by their offsets from the task priority's (one block).
        const auto offset_of = [&](const void *p) { return p ? static_cast<i64>(static_cast<const u8 *>(p) - static_cast<const u8 *>(spec.word)) : -1; };
        const i64 off_check = offset_of(spec.check), off_tally = offset_of(spec.tally);
        const bool iic_ok = (spec.kind == io_spec::READ || (off_check >= 0 && off_check < 4096 && off_check % 8 == 0)) &&
                            (!spec.tally || (off_tally >= 0 && off_tally < 4096 && off_tally % 4 == 0)) &&
                            ((spec.kind != io_spec::ACK && spec.kind != io_spec::EOI) || spec.tally);
        const bool shape_ok = spec.kind == io_spec::READ ? !k.store
                              : spec.kind == io_spec::ACK ? !k.store && !k.rev && !k.sign && k.size == 8
                                                          : k.store && !k.rev && k.size == 8;
        if (free && spec.kind != io_spec::NONE && shape_ok && iic_ok && (spec.count == 1 || std::has_single_bit(spec.ea_stride))) {
            const u32 rb = f_rb(op);
            if (ra == 0 && !k.update) a.movz(T0, 0, 0);
            else a.ldr_off(T0, CPU, L.gpr + 8 * ra, 8);
            if (k.indexed) {
                a.ldr_off(T1, CPU, L.gpr + 8 * rb, 8);
                a.add(T0, T0, T1);
            } else {
                add_const(T0, T0, k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op));
            }
            if (!sf) a.uxtw(T0, T0);
            a.mov_imm(T1, spec.ea);
            u32 other, other2 = ~0u;
            if (spec.count > 1) {
                // One of a run: the offset from the first, within the run and exactly on a register;
                // its index times the words' stride on to the first word.
                a.sub(T1, T0, T1);
                a.mov_imm(T2, static_cast<u64>(spec.count) * spec.ea_stride);
                a.cmp(T1, T2);
                other = a.b_cond(HS);
                // (The stride a power of two: the machine's runs are pages.)
                a.lsr_imm(T3, T1, static_cast<u32>(std::countr_zero(spec.ea_stride)));
                a.and_imm(T4, T1, spec.ea_stride - 1);
                other2 = a.cbnz(T4, 0, true); // not exactly on a register
                a.mov(T1, T3); // the index, for the signal
                a.mov_imm(T2, spec.word_stride);
                a.mul(T3, T3, T2);
                a.mov_imm(T2, reinterpret_cast<u64>(spec.word));
                a.add(T2, T2, T3);
            } else {
                a.cmp(T0, T1);
                other = a.b_cond(NE);
                a.mov_imm(T2, reinterpret_cast<u64>(spec.word));
            }
            u32 to_machine = ~0u;
            // An end of interrupt: one fewer in service (the thread's own count, so plain); with none,
            // the machine's path (it reports that).
            const auto end_of_interrupt = [&] {
                a.ldr_off(D0, T2, static_cast<u32>(off_tally), 4);
                to_machine = a.cbz(D0, 0, false);
                a.sub_imm(D0, D0, 1, false);
                a.str_off(D0, T2, static_cast<u32>(off_tally), 4);
            };
            if (spec.kind == io_spec::READ) {
                a.ldar(T3, T2, k.size == 8);
                if (k.rev) {
                    if (k.size == 4) a.rev32(T3, T3);
                    else if (k.size == 8) a.rev64(T3, T3);
                }
                if (k.sign && k.size == 4) a.sxtw(T3, T3);
                a.str_off(T3, CPU, L.gpr + 8 * rd, 8);
            } else if (spec.kind == io_spec::ACK) {
                // The highest pending vector not fresh (bit 0 is none: no vector 0) above the task
                // priority's low byte leaves pending (an atomic clear: other threads raise theirs at
                // the same time, atomically), one more in service; else 0x7C. Nothing it changes can
                // make a vector deliverable: the version stays.
                a.add_imm(T4, T2, static_cast<u32>(off_check));
                a.ldar(D1, T4);
                a.lsr_imm(D0, D1, 32);
                a.bic(D1, D1, D0, false);
                a.and_imm(D1, D1, 0xfffffffeu, false);
                a.movz(T3, 0x7c, 0);
                const u32 none = a.cbz(D1, 0, false);
                a.clz(D1, D1, false);
                a.movz(D0, 31, 0, false);
                a.sub(D1, D0, D1, false); // its bit
                a.ldar(D0, T2);
                a.and_imm(D0, D0, 0xff, false);
                a.lsl_imm(T4, D1, 2, false); // the vector
                a.cmp(T4, D0, false);
                const u32 low = a.b_cond(LS);
                a.mov(T3, T4);
                a.movz(D0, 1, 0, false);
                a.lslv(D0, D0, D1, false);
                a.add_imm(T4, T2, static_cast<u32>(off_check));
                a.stclrl_w(D0, T4);
                a.ldr_off(D0, T2, static_cast<u32>(off_tally), 4);
                a.add_imm(D0, D0, 1, false);
                a.str_off(D0, T2, static_cast<u32>(off_tally), 4);
                a.bind(none, a.pos());
                a.bind(low, a.pos());
                a.str_off(T3, CPU, L.gpr + 8 * rd, 8);
            } else if (spec.kind == io_spec::EOI) {
                end_of_interrupt();
            } else {
                if (spec.tally) end_of_interrupt(); // +0x68: an end of interrupt that sets the priority
                // The highest pending vector not fresh, above the new priority's low byte: let through.
                a.ldr_off(T3, CPU, L.gpr + 8 * rd, 8);
                a.add_imm(T4, T2, static_cast<u32>(off_check));
                a.ldar(D1, T4);
                a.lsr_imm(D0, D1, 32);
                a.bic(D1, D1, D0, false);
                const u32 none = a.cbz(D1);
                a.clz(D1, D1, false);
                a.movz(D0, 31, 0, false);
                a.sub(D1, D0, D1, false);
                a.lsl_imm(D1, D1, 2, false);
                a.and_imm(D0, T3, 0xff, false);
                a.cmp(D1, D0, false);
                const u32 through = a.b_cond(HI);
                a.bind(none, a.pos());
                a.stlr(T3, T2);
                if (k.update) a.str_off(T0, CPU, L.gpr + 8 * ra, 8);
                ++specialized;
                device_count();
                spec_done = a.b();
                // An interrupt let through: the write, the thread's version incremented (so the loop
                // looks at the controller again), and on after the instruction for it to be taken
                // (leave_ee, as mtmsrd's: natively free running, else by the loop), the registers
                // already in memory.
                a.bind(through, a.pos());
                device_count();
                a.stlr(T3, T2);
                if (k.update) a.str_off(T0, CPU, L.gpr + 8 * ra, 8);
                a.mov_imm(D0, reinterpret_cast<u64>(spec.signal));
                if (spec.count > 1) a.add(D0, D0, T1, true, 2);
                a.movz(T4, 1, 0, false);
                a.stadd_w(T4, D0);
                leave_ee(sf ? cia + 4 : ((cia + 4) & 0xffffffffull));
                a.bind(other, a.pos());
                if (other2 != ~0u) a.bind(other2, a.pos());
                if (to_machine != ~0u) a.bind(to_machine, a.pos());
                goto machine_path;
            }
            if (k.update) a.str_off(T0, CPU, L.gpr + 8 * ra, 8);
            ++specialized;
            device_count();
            spec_done = a.b();
            a.bind(other, a.pos());
            if (other2 != ~0u) a.bind(other2, a.pos());
            if (to_machine != ~0u) a.bind(to_machine, a.pos());
        }
    machine_path:
        // x30 (the run loop's return) kept over the call; sp stays 16-aligned.
        a.sub_imm(SP, SP, 16);
        a.str_off(30, SP, 0, 8);
        calls.push_back(op);
        a.mov(0, CPU);
        a.mov(1, RS);
        a.mov_imm(2, io_shape(op, {k.size, k.sign, k.rev, k.store, k.ds, k.indexed, k.update}, sf));
        a.mov_imm(D0, reinterpret_cast<u64>(L.io_access_on));
        budget_out();
        call_c(0);
        budget_in();
        vforget(); // the call clobbered v16-v31
        d1_vbase = false;
        a.ldr_off(30, SP, 0, 8);
        a.add_imm(SP, SP, 16);
        const u32 completed = a.cbnz(0, 0, true);
        refund(index - 1); // this instruction and everything after it
        store_pc(T0, cia);
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(completed, a.pos());
        go_on_in();
        if (spec_done != ~0u) a.bind(spec_done, a.pos());
        return result::done;
    }
    // The floating-point instructions (ppc_fpu.cpp's semantics; fp_named: f*, lf*, stf*), under the
    // block's G_FP guard.
    result emit_fp(u32 op, std::string_view name, op_id id, u32 index);
    // The vector unit's loads, stores, bitwise ops and permutes (ppc_vmx.cpp's), under G_VEC: a
    // vector register's four words lie as element 0 first, each word's bytes big-endian, so a
    // quadword is the bytes rev32'd.
    result emit_vmx(u32 op, std::string_view name, op_id id, u32 index);
    // The interpreter's own handler for op, called from native code (its operands and result
    // through the CPU's registers in memory), the host at nearest around it.
    result call_interpreter(u32 op, const op_entry *e);
    // A D3D pack or unpack without an inline form (NORMPACKED32/64): the interpreter's handler by a call where it knows the
    // type and placement (`known`; it stops at the rest, which native code could not see), else the block ends before it.
    // Dead Space 2's NORMPACKED32 loop (8258a1bc-8258a784) left native code ~540,000 times a second for them.
    result d3d_call(u32 op, bool known);
    // The vector registers' base (regs.vr need not be 16-aligned: vr128 is four u32s) into D1, and
    // a register's offset from it, a multiple of 16 that ldr/str q's scaled form takes exactly.
    void vbase() {
        add_const(D1, CPU, L.vr);
        d1_vbase = true;
    }
    static u32 vreg(u32 r) { return 16 * r; }
    // The vector-register cache (the register model's NEON half): v16-v27 hold guest VRs (keys
    // 0-127) and FPRs (keys 128-159) across a block's instructions. An emitter's operand read
    // (vld, fld) is a register move from its host register, loaded once; its result (vst, fst)
    // stays in one, dirty. Dirty ones go to memory at every way out (write_back), before a helper's
    // call (which clobbers v16-v31: the cache is forgotten after it), at a loop's back edge (the
    // loop's head starts with none) and at a trace's conditional branch (CoD2's, below). Never
    // before an access: its site names their homes and the fault handler writes them from the
    // fault context's SIMD registers (note_site).
    static constexpr u32 VFIRST = 16, VCOUNT = 12, VKEYS = 160, FKEY = 128;
    u8 vr_host[VKEYS];
    u8 vh_vr[VCOUNT];
    u32 vh_last[VCOUNT]{};
    u64 vr_dirty[3]{};
    u32 vclock{};
    bool d1_vbase{};
    bool any_vdirty() const { return vr_dirty[0] | vr_dirty[1] | vr_dirty[2]; }
    bool vdirty(u32 k) const { return vr_dirty[k >> 6] >> (k & 63) & 1; }
    // The VRs known to hold no denormal (keys 0-127): what an arithmetic instruction gave, flushed as every result is, and what
    // moves, splats and merges made of those. As operands they need no flush. A property of the value, wherever it is held: every
    // write takes it back (vset_dirty, vst's), and whoever knows better says so after it.
    u64 vr_flat[2]{};
    static bool no_flat() {
        static const bool off = std::getenv("XBOX360_JIT_VMX_AS_WAS") != nullptr; // (a test's: every flush, and the permutes, as before 2026-12-28)
        return off;
    }
    bool vflat(u32 k) const { return vr_flat[k >> 6] >> (k & 63) & 1; }
    void vset_flat(u32 k, bool on = true) {
        if (on && !no_flat()) vr_flat[k >> 6] |= 1ull << (k & 63);
    }
    // q's denormal lanes made zeros of their sign (v29 scratch), v30 and v31 as flush_constants leaves them: the smallest normal
    // number, and the sign bit. A lane below it in magnitude (a zero, a denormal; not a NaN) loses its low 31 bits.
    void flush_constants() {
        a.movi_4s(30, 0x80, 16);
        a.movi_4s(31, 0x80, 24);
    }
    void flush_lanes(u32 q) {
        a.facgt_4s(29, 30, q);
        a.bic_16b(29, 29, 31);
        a.bic_16b(q, q, 29);
    }
    void vset_dirty(u32 k, bool on) {
        if (on && k < FKEY) vr_flat[k >> 6] &= ~(1ull << (k & 63));
        if (on) vr_dirty[k >> 6] |= 1ull << (k & 63);
        else vr_dirty[k >> 6] &= ~(1ull << (k & 63));
    }
    void vbase_once() {
        if (!d1_vbase) vbase();
    }
    // A key's memory to or from host register h (a VR: 16 bytes from D1, an FPR: 8 from the CPU).
    void vmem(u32 h, u32 k, bool store) {
        if (k >= FKEY) {
            if (store) a.str_d(h, CPU, fpr(k - FKEY));
            else a.ldr_d(h, CPU, fpr(k - FKEY));
        } else {
            vbase_once();
            if (store) a.str_q(h, D1, 16 * k);
            else a.ldr_q(h, D1, 16 * k);
        }
    }
    u32 vhold(u32 k, bool load) {
        if (vr_host[k] != 0xff) {
            vh_last[vr_host[k] - VFIRST] = ++vclock;
            return vr_host[k];
        }
        u32 slot = VCOUNT;
        for (u32 i = 0; i < VCOUNT && slot == VCOUNT; ++i)
            if (vh_vr[i] == 0xff) slot = i;
        if (slot == VCOUNT) {
            slot = 0;
            for (u32 i = 1; i < VCOUNT; ++i)
                if (vh_last[i] < vh_last[slot]) slot = i;
            const u32 old = vh_vr[slot];
            if (vdirty(old)) {
                vmem(VFIRST + slot, old, true);
                vset_dirty(old, false);
            }
            vr_host[old] = 0xff;
        }
        vh_vr[slot] = static_cast<u8>(k);
        vr_host[k] = static_cast<u8>(VFIRST + slot);
        vh_last[slot] = ++vclock;
        if (load) vmem(VFIRST + slot, k, false);
        return VFIRST + slot;
    }
    void vld(u32 q, u32 r) {
        use(USE_VKEY + r, false);
        const u32 h = vhold(r, true);
        a.orr_16b(q, h, h);
    }
    void vst(u32 q, u32 r) {
        use(USE_VKEY + r, true);
        const u32 h = vhold(r, false);
        a.orr_16b(h, q, q);
        vset_dirty(r, true);
    }
    // The host register that holds VR r, to read; and the one that takes its new value (after any access that may fault: its
    // site is made with the old). At most three in one instruction: none takes another's place.
    u32 vsrc(u32 r) {
        use(USE_VKEY + r, false);
        return vhold(r, true);
    }
    u32 vdst(u32 r) {
        use(USE_VKEY + r, true);
        const u32 h = vhold(r, false);
        vset_dirty(r, true);
        return h;
    }
    void fld(u32 d, u32 r) { vld(d, FKEY + r); }
    void fst(u32 d, u32 r) { vst(d, FKEY + r); }
    // The dirty ones to memory, on a path that leaves (the state the code after it sees unchanged).
    // D1 is set here whatever it held, and the flag left as it was: this may be one side of a
    // branch, and the other side must not count on D1.
    void vflush() {
        if (!any_vdirty()) return;
        const bool was = d1_vbase;
        bool base = false;
        for (u32 k = 0; k < VKEYS; ++k) {
            if (!vdirty(k)) continue;
            if (k >= FKEY) a.str_d(vr_host[k], CPU, fpr(k - FKEY));
            else {
                if (!base) add_const(D1, CPU, L.vr), base = true;
                a.str_q(vr_host[k], D1, 16 * k);
            }
        }
        d1_vbase = was;
    }
    // ... and on the path that goes on: memory holds them from here (at an instruction's start,
    // before any branch in its code).
    void vclean() {
        vflush();
        vr_dirty[0] = vr_dirty[1] = vr_dirty[2] = 0;
    }
    // After a call: nothing cached (memory holds every one: vclean first).
    void vforget() {
        std::memset(vr_host, 0xff, sizeof vr_host);
        std::memset(vh_vr, 0xff, sizeof vh_vr);
        vr_flat[0] = vr_flat[1] = 0; // (the call may have written any)
    }
    // VMX arithmetic rounds to nearest whatever FPSCR[RN] says; a chain in another RN runs the host's
    // FPCR in that mode (ci::engine::enter): around a VMX op that rounds, nearest where it is not
    // (the FPCR kept in D0, whether it was changed in T4).
    void vmx_nearest_begin() {
        a.mrs_fpcr(D0);
        a.and_imm(T4, D0, 3ull << 22);
        const u32 skip = a.cbz(T4, 0, true);
        a.and_imm(T3, D0, ~(3ull << 22));
        a.msr_fpcr(T3);
        a.bind(skip, a.pos());
    }
    void vmx_nearest_end() {
        const u32 skip = a.cbz(T4, 0, true);
        a.msr_fpcr(D0);
        a.bind(skip, a.pos());
    }
    u32 fpr(u32 r) const { return L.fpr + 8 * r; }
    // CR1 for a record form: FPSCR's top four bits.
    void fp_record(u32 op) {
        if (!(op & 1)) return;
        a.ldr_off(T0, CPU, L.fpscr, 4);
        a.lsr_imm(T0, T0, 28, false);
        a.str_off(T0, CPU, L.crf + 1, 1);
    }
};

// XBOX360_JIT_NO_FLAGS: a bc always reads its CR bit from memory (to bisect the flags' reuse).
bool no_flag_fusion() {
    static const bool off = std::getenv("XBOX360_JIT_NO_FLAGS") != nullptr;
    return off;
}

// XBOX360_JIT_SKIP=name,name,...: native code stops before those instructions (to bisect an
// emitter against the CI).
bool skipped(std::string_view name) {
    static const std::string list = [] {
        const char *v = std::getenv("XBOX360_JIT_SKIP");
        return v ? "," + std::string(v) + "," : std::string();
    }();
    return !list.empty() && list.find("," + std::string(name) + ",") != std::string::npos;
}

compiler::result compiler::emit(u32 op, u64 cia, u32 index) {
    cia_now = cia;
    d1_vbase = false;
    pending_flags = flags_field >= 0 && a.pos() == flags_pos && !no_flag_fusion() ? flags_field : -1;
    flags_field = -1;
    pending_carry = a.pos() == carry_pos && !no_flag_fusion();
    carry_pos = ~0u;
    const op_entry *e = PPC::decode(op);
    if (!e) return result::end_before;
    const std::string_view name = e->name;
    const op_id id = e->id;
    if (skipped(name)) return result::end_before;
    if (cr_pending >= 0 && !keeps_cr(id, op) && !keeps_cr_unit(name, op)) cr_sync();
    // Nothing is stored before an access: a fault's handler writes the dirty FPRs and VRs back
    // from the NEON registers the abort vector saved, by the site's map (note_site: vkey/vhost).
    const bool rc = f_rc(op);
    const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
    const auto next_address = [&](u64 v) { return sf ? v : (v & 0xffffffffull); };

    // or r31,r31,r31, the very-low-priority hint at the top of the kernel's spin loops (its spin lock at 0x80070178, its
    // rendezvous' waits): where the machine says this thread's sibling on its host thread has work (core::spin_yield),
    // out after it with the chunk ended (an event exit), 2 noted for the machine, so the sibling runs rather than this
    // spinning out its slice. Else nothing: the hint is a no-op.
    if (op == 0x7ffffb78u) {
        // The console's thread gives its core up for 16 cycles (5 ns) here, and the spin counts round it were chosen with
        // that in every round: as many host pauses first as the machine asks for (layout::spin_pause). An isb: the one
        // instruction that takes time on Apple's cores (7.75 ns on an M4; yield and nop take none).
        for (u32 k = 0; k < L.spin_pause; ++k) a.put(0xd5033fdfu);
        if (L.spin_yield) {
            a.ldr_off(T1, CPU, L.spin_yield, 1);
            const u32 stay = a.cbz(T1);
            write_back();
            refund(index);
            a.movz(T1, 2, 0, false);
            a.str_off(T1, CPU, L.spin_yield, 1);
            store_pc(T0, next_address(cia + 4));
            a.mov_imm(T0, L.exit_event);
            a.str_off(T0, RS, L.rs_exit, 1);
            leave();
            a.bind(stay, a.pos());
        }
        return result::done;
    }
    // or rN,rN,rN for N of 1-3 and 5-7: the chip's thread priority hints (1 low, 2 medium, 3 high; 6, 5 and 7 between
    // and above). No-ops; the number is noted for the machine's census of how long threads run at each.
    if ((op & 0xfc0007ffu) == 0x7c000378u && rd == ra && ra == rb && rd >= 1 && rd <= 7 && rd != 4) {
        if (L.smt_priority) {
            a.movz(T1, rd, 0, false);
            a.str_off(T1, CPU, L.smt_priority, 1);
        }
        return result::done;
    }
    if (id == op_id::addi || id == op_id::addis) {
        if (!room({rd, ra})) return result::end_before;
        const i64 imm = id == op_id::addi ? f_simm(op) : static_cast<i64>(f_simm(op)) * 65536;
        if (ra == 0) {
            a.mov_imm(W(rd), static_cast<u64>(imm));
        } else {
            const u32 s = R(ra);
            add_const(W(rd), s, imm);
        }
        return result::done;
    }
    if (id == op_id::mulli) {
        if (!room({rd, ra})) return result::end_before;
        const u32 s = R(ra);
        a.mov_imm(T0, static_cast<u64>(static_cast<i64>(f_simm(op))));
        a.mul(W(rd), s, T0);
        return result::done;
    }
    if (id == op_id::subfic) {
        if (!room({rd, ra})) return result::end_before;
        const u32 s = R(ra);
        a.mov_imm(T0, static_cast<u64>(static_cast<i64>(f_simm(op))));
        // CA: no borrow of imm - rA, in the mode's width; the value in 64 bits.
        a.cmp(T0, s, sf);
        a.cset(T1, HS);
        a.sub(W(rd), T0, s);
        set_ca(T1);
        carry_pos = a.pos(); // C: the CA stored
        return result::done;
    }
    if (id == op_id::ori || id == op_id::oris || id == op_id::xori || id == op_id::xoris || id == op_id::andi_rc || id == op_id::andis_rc) {
        if (!room({rd, ra})) return result::end_before;
        const bool shifted = name.back() == 's' || id == op_id::andis_rc;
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
        if (id == op_id::and_) kind = AND;
        else if (id == op_id::andc) kind = ANDC;
        else if (id == op_id::or_) kind = OR;
        else if (id == op_id::orc) kind = ORC;
        else if (id == op_id::xor_) kind = XOR;
        else if (id == op_id::nand) kind = NAND;
        else if (id == op_id::nor) kind = NOR;
        else if (id == op_id::eqv) kind = EQV;
        else if (id == op_id::slw) kind = SLW;
        else if (id == op_id::srw) kind = SRW;
        else if (id == op_id::sld) kind = SLD;
        else if (id == op_id::srd) kind = SRD;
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
    if (id == op_id::extsb || id == op_id::extsh || id == op_id::extsw || id == op_id::cntlzw || id == op_id::cntlzd) {
        if (!room({rd, ra})) return result::end_before;
        const u32 s = R(rd);
        const u32 d = W(ra);
        if (id == op_id::extsb) a.sxtb(d, s);
        else if (id == op_id::extsh) a.sxth(d, s);
        else if (id == op_id::extsw) a.sxtw(d, s);
        else if (id == op_id::cntlzw) a.clz(d, s, false); // a 32-bit result clears the upper word
        else a.clz(d, s);
        if (rc) record(d);
        return result::done;
    }
    if (!f_oe(op) && (id == op_id::add || id == op_id::subf || id == op_id::mullw || id == op_id::mulld || id == op_id::neg)) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra);
        const u32 y = id == op_id::neg ? 0 : R(rb);
        const u32 d = W(rd);
        if (id == op_id::add) a.add(d, x, y);
        else if (id == op_id::subf) a.sub(d, y, x);
        else if (id == op_id::mullw) a.smull(d, x, y);
        else if (id == op_id::mulld) a.mul(d, x, y);
        else a.neg(d, x);
        if (rc) record(d);
        return result::done;
    }
    // The carrying adds: a + b + carry_in (ppc_ops.cpp's add3), CA from the mode's width: a 64-bit
    // carry, or the low words' (an adcs on the w registers). OE forms are the interpreter's.
    {
        enum operand { REG, NOT_REG, ZERO, ONES, IMM };
        struct row { op_id id; operand a, b; int carry_in; bool record_always; };
        static constexpr row rows[] = {
            {op_id::addc, REG, REG, 0, false}, {op_id::adde, REG, REG, -1, false}, {op_id::addze, REG, ZERO, -1, false},
            {op_id::addme, REG, ONES, -1, false}, {op_id::subfc, NOT_REG, REG, 1, false}, {op_id::subfe, NOT_REG, REG, -1, false},
            {op_id::subfze, NOT_REG, ZERO, -1, false}, {op_id::subfme, NOT_REG, ONES, -1, false},
            {op_id::addic, REG, IMM, 0, false}, {op_id::addic_rc, REG, IMM, 0, true},
        };
        for (const row &r : rows) {
            if (id != r.id) continue;
            const bool imm = r.b == IMM;
            if (!imm && f_oe(op)) return result::end_before;
            if (r.b == REG ? !room({rd, ra, rb}) : !room({rd, ra})) return result::end_before;
            const u32 x = R(ra);
            u32 xa = x;
            if (r.a == NOT_REG) a.mvn(T1, x), xa = T1;
            u32 yb = ZR;
            if (r.b == REG) yb = R(rb);
            else if (r.b == ONES) a.movn(T2, 0, 0), yb = T2;
            else if (r.b == IMM) a.mov_imm(T2, static_cast<u64>(static_cast<i64>(f_simm(op)))), yb = T2;
            // C = carry_in: from XER[CA] (bit 29), still in C from the instruction before, or a
            // constant. Nothing up to the adcs below sets the flags (the adc neither).
            if (r.carry_in < 0) {
                if (!pending_carry) {
                    a.ldr_off(T3, CPU, L.xer, 4);
                    a.ubfm(T3, T3, 29, 29, false);
                    a.cmp_imm(T3, 1, false);
                }
            } else if (r.carry_in == 1) a.cmp(ZR, ZR);
            else a.cmn_imm(ZR, 0);
            if (sf) {
                a.adcs(T0, xa, yb);
            } else {
                a.adc(T0, xa, yb);
                a.adcs(ZR, xa, yb, false);
            }
            a.cset(T4, HS);
            set_ca(T4);
            const u32 d = W(rd);
            a.mov(d, T0);
            // addic is a D-form: its bit 0 is the immediate's, not Rc (addic. is the opcode).
            if ((rc && !imm) || r.record_always) record(d);
            else carry_pos = a.pos(); // C: the CA stored
            return result::done;
        }
    }
    if (id == op_id::dcbt || id == op_id::dcbtst || id == op_id::dcbf || id == op_id::dcbst) {
        // The interpreter's no-op (no caches are modelled), reported as it reports it.
        report_unmodelled("ppc instruction run as a no-op (no caches are modelled)", e->name);
        return result::done;
    }
    if (!f_oe(op) && (id == op_id::mulhw || id == op_id::mulhwu || id == op_id::divw || id == op_id::divwu)) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra), y = R(rb);
        if (id == op_id::mulhw) {
            a.smull(T0, x, y);
            a.asr_imm(W(rd), T0, 32);
        } else if (id == op_id::mulhwu) {
            a.umull(T0, x, y);
            a.lsr_imm(W(rd), T0, 32);
        } else if (id == op_id::divwu) {
            a.udiv(W(rd), x, y, false); // by zero: 0, as the interpreter's
        } else {
            // By zero: 0 (the host's too); the most negative by -1: 0, not the host's overflow.
            a.sdiv(T0, x, y, false);
            a.mov_imm(T1, 0x80000000ull);
            a.cmp(x, T1, false);
            a.ccmn_imm(y, 1, 0, EQ, false);
            a.csel(W(rd), ZR, T0, EQ, false);
        }
        if (rc) record(host[rd]);
        return result::done;
    }
    // sraw: as srawi by rB's low six bits; above 31 every bit is the sign (CA: the sign).
    if (id == op_id::sraw) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 s = R(rd), b = R(rb);
        a.and_imm(T0, b, 63);
        a.movz(T1, 31, 0);
        a.cmp(T0, T1);
        a.csel(T1, T0, T1, LS);
        a.movn(T2, 0, 0, false);
        a.lslv(T2, T2, T1, false);   // ~mask, 32 bits
        a.bic(T3, s, T2, false);     // s & mask
        a.cmp_imm(T3, 0, false);
        a.cset(T3, NE);
        a.cmp_imm(T0, 31);
        a.cset(T4, HI);
        a.orr(T3, T3, T4, false);
        a.lsr_imm(T4, s, 31, false);
        a.and_(T3, T3, T4, false);
        a.asrv(T0, s, T1, false);
        set_ca(T3);
        const u32 d = W(ra);
        a.sxtw(d, T0);
        if (rc) record(d);
        return result::done;
    }
    if (!f_oe(op) && (id == op_id::divd || id == op_id::divdu)) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra), y = R(rb);
        if (id == op_id::divdu) a.udiv(W(rd), x, y); // by zero: 0
        else {
            a.sdiv(T0, x, y);
            a.mov_imm(T1, 0x8000000000000000ull);
            a.cmp(x, T1);
            a.ccmn_imm(y, 1, 0, EQ);
            a.csel(W(rd), ZR, T0, EQ);
        }
        if (rc) record(host[rd]);
        return result::done;
    }
    if (id == op_id::srad || id == op_id::sradi) {
        if (id == op_id::srad ? !room({rd, ra, rb}) : !room({rd, ra})) return result::end_before;
        const u32 s = R(rd);
        if (id == op_id::sradi) {
            const u32 n = rb | ((op & 2) << 4);
            if (n == 0) a.mov(T3, ZR, false);
            else {
                a.tst_imm(s, (n == 64 ? ~0ull : (1ull << n) - 1));
                a.cset(T3, NE);
                a.lsr_imm(T4, s, 63);
                a.and_(T3, T3, T4, false);
            }
            a.asr_imm(T0, s, n);
        } else {
            // n = rB & 127; above 63 every bit is the sign (CA: the sign).
            const u32 b = R(rb);
            a.and_imm(T0, b, 127);
            a.movz(T1, 63, 0);
            a.cmp(T0, T1);
            a.csel(T1, T0, T1, LS);
            a.movn(T2, 0, 0);
            a.lslv(T2, T2, T1);             // ~mask for n <= 63
            a.tst(s, T2);                   // s & ~(~mask) ... recomputed below
            a.bic(T3, s, T2);               // s & mask
            a.cmp_imm(T3, 0);
            a.cset(T3, NE);
            a.cmp(T0, T1);                  // n > 63
            a.cset(T4, HI);
            a.orr(T3, T3, T4, false);
            a.lsr_imm(T4, s, 63);
            a.and_(T3, T3, T4, false);
            a.asrv(T0, s, T1);
        }
        set_ca(T3);
        const u32 d = W(ra);
        a.mov(d, T0);
        if (rc) record(d);
        return result::done;
    }
    if (id == op_id::mtcrf) {
        if (!room({rd})) return result::end_before;
        const u32 fxm = (op >> 12) & 0xff, v = R(rd);
        for (u32 f = 0; f < 8; ++f)
            if (fxm & (0x80u >> f)) {
                a.ubfm(T0, v, 28 - 4 * f, 31 - 4 * f, false);
                a.str_off(T0, CPU, L.crf + f, 1);
            }
        return result::done;
    }
    // The traps: the condition (ppc_ops.cpp's trap_condition, words compared as their sign
    // extensions) computed here; where it holds, native code leaves at the trap, refunded, and the
    // interpreter runs it (the Program interrupt). Where it does not, nothing happens.
    if (id == op_id::tw || id == op_id::twi || id == op_id::td || id == op_id::tdi) {
        const bool imm = name.back() == 'i', dword = name[1] == 'd';
        if (imm ? !room({ra}) : !room({ra, rb})) return result::end_before;
        const u32 to = rd;
        if (!to) return result::done;
        const u32 x = R(ra);
        if (imm) {
            const i64 v = f_simm(op);
            if (v >= 0 && v < 4096) a.cmp_imm(x, static_cast<u32>(v), dword);
            else if (v < 0 && v > -4096) a.cmn_imm(x, static_cast<u32>(-v), dword);
            else a.mov_imm(T3, static_cast<u64>(v)), a.cmp(x, T3, dword);
        } else {
            a.cmp(x, R(rb), dword);
        }
        a.movz(T0, 0, 0, false);
        const cond conds[5] = {LT, GT, EQ, LO, HI};
        for (u32 i = 0; i < 5; ++i)
            if (to & (0x10u >> i)) a.cset(T1, conds[i]), a.orr(T0, T0, T1, false);
        const u32 fine = a.cbz(T0);
        write_back();
        refund(index - 1); // the trap and everything after it: refund n - index
        store_pc(T0, cia);
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(fine, a.pos());
        return result::done;
    }
    // The reservation (ppc_ops.cpp's reserve_load and store_conditional): the load-and-reserve
    // records the address (in the mode's width) and the value; the store-conditional, where its
    // thread holds the reservation on that address, swaps the value read for its own if memory still
    // holds it (one casal on the window: the machine's threaded path does the same compare and
    // swap). A device or a page the window cannot hold faults there and leaves for the interpreter.
    // (stdcx. was the interpreter's until 2026-12-05: its width was taken from the name's second
    // letter, a 't', so it swapped a word; the 1888 boot diverged at 0x80053AE8.)
    if (id == op_id::lwarx || id == op_id::ldarx || id == op_id::stwcx_rc || id == op_id::stdcx_rc) {
        if (PPC::reserve_check() || keyed || !room({rd, ra, rb})) return result::end_before; // (the check, and keyed code's: the interpreter's)
        const bool dword = id == op_id::ldarx || id == op_id::stdcx_rc;
        const u32 size = dword ? 8 : 4;
        access k{};
        k.size = size;
        k.indexed = true;
        effective(op, k, sf);
        const u32 key = sf ? T0 : T1; // ea_mode(ea)
        if (name[0] == 'l') {
            note_site(index);
            a.ldr_reg(T2, WIN, T1, size);
            if (dword) a.rev64(T2, T2);
            else a.rev32(T2, T2);
            a.mov(W(rd), T2);
            a.str_off(key, CPU, L.reserve_ea, 8);
            a.str_off(T2, CPU, L.reserve_value, 8);
            a.movz(T3, 1, 0, false);
            a.str_off(T3, CPU, L.reserved, 1);
            if (PPC::strong_order()) a.dmb_ish();
            return result::done;
        }
        const u32 v = R(rd);
        a.ldr_off(T2, CPU, L.reserved, 1);
        const u32 none = a.cbz(T2);
        a.ldr_off(T2, CPU, L.reserve_ea, 8);
        a.cmp(T2, key);
        const u32 other = a.b_cond(NE);
        a.add(T3, WIN, T1);
        a.ldr_off(T2, CPU, L.reserve_value, 8);
        if (dword) a.rev64(T2, T2), a.rev64(D0, v);
        else a.rev32(T2, T2), a.rev32(D0, v);
        a.mov(T4, T2);
        note_site(index);
        a.casal(T2, D0, T3, dword);
        a.cmp(T2, T4, dword);
        a.cset(T2, EQ);
        const u32 done = a.b();
        a.bind(none, a.pos());
        a.bind(other, a.pos());
        a.movz(T2, 0, 0, false);
        a.bind(done, a.pos());
        // The wake on store-conditionals (PPC::store_wake_mask, set before any block is built): a
        // successful one calls into C while a thread is parked on a polled word, with the address as the
        // reservation holds it. Everything the call may clobber that this code holds (the GPR cache's
        // x0-x8, T0-T4 with the store's result and address, the lazy CR in x14, the budget in x15, D1,
        // x30, v8-v31) is kept on the stack over it.
        if (PPC::store_wake_mask) {
            const u32 failed = a.cbz(T2);
            a.mov_imm(T3, reinterpret_cast<u64>(PPC::store_wake_mask));
            a.ldr_off(T3, T3, 0, 4);
            const u32 none_parked = a.cbz(T3);
            constexpr u32 FRAME = 528; // x0-x13, x14, x15, x17, x30 (144 bytes), q8-q31 (384)
            a.sub_imm(SP, SP, FRAME);
            a.stp(0, 1, SP, 0);
            a.stp(2, 3, SP, 16);
            a.stp(4, 5, SP, 32);
            a.stp(6, 7, SP, 48);
            a.stp(8, T0, SP, 64);
            a.stp(T1, T2, SP, 80);
            a.stp(T3, T4, SP, 96);
            a.stp(CRSNAP, BUD, SP, 112);
            a.stp(D1, 30, SP, 128);
            for (u32 q = 8; q < 32; ++q) a.str_q(q, SP, 144 + 16 * (q - 8));
            a.mov(1, key);
            a.mov_imm(0, reinterpret_cast<u64>(PPC::store_wake_ctx));
            a.mov_imm(D0, reinterpret_cast<u64>(PPC::store_wake));
            call_c(3);
            for (u32 q = 8; q < 32; ++q) a.ldr_q(q, SP, 144 + 16 * (q - 8));
            a.ldp(D1, 30, SP, 128);
            a.ldp(CRSNAP, BUD, SP, 112);
            a.ldp(T3, T4, SP, 96);
            a.ldp(T1, T2, SP, 80);
            a.ldp(8, T0, SP, 64);
            a.ldp(6, 7, SP, 48);
            a.ldp(4, 5, SP, 32);
            a.ldp(2, 3, SP, 16);
            a.ldp(0, 1, SP, 0);
            a.add_imm(SP, SP, FRAME);
            a.bind(none_parked, a.pos());
            a.bind(failed, a.pos());
        }
        a.str_off(ZR, CPU, L.reserved, 1);
        // CR0: EQ where stored, and SO.
        a.lsl_imm(T2, T2, 1, false);
        a.ldr_off(T1, CPU, L.xer, 4);
        a.orr(T2, T2, T1, false, 1, 31);
        a.str_off(T2, CPU, L.crf, 1);
        return result::done;
    }
    // dcbz (dcbz128 with bit 21): 32 (128) zero bytes at the address aligned down to them, as the
    // interpreter's 8-byte writes; all in one aligned block, so the first store faults where any
    // would.
    if (id == op_id::dcbz) {
        if (!room({ra, rb})) return result::end_before;
        const u32 size = (op & (1u << 21)) ? 128 : 32;
        access k{};
        k.size = 8;
        k.indexed = true;
        effective(op, k);
        a.and_imm(T1, T1, ~static_cast<u64>(size - 1));
        a.add(T1, WIN, T1);
        for (u32 off = 0; off < size; off += 16) {
            note_site(index);
            a.stp(ZR, ZR, T1, static_cast<i32>(off));
        }
        return result::done;
    }
    // isync (context_synchronize): a staged HRMOR takes effect there, a mapping change: out before it
    // for the interpreter where one is staged; else nothing to do.
    if (id == op_id::isync) {
        if (L.hrmor_staged == ~0u) return result::end_before;
        if (PPC::strong_order()) a.dmb_ish();
        load_far(T0, CPU, L.shared, 8);
        load_far(T0, T0, L.hrmor_staged, 1);
        const u32 none = a.cbz(T0);
        write_back();
        refund(index - 1); // this instruction and everything after it
        store_pc(T0, cia);
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(none, a.pos());
        return result::done;
    }
    // The SPRs that are only storage (no effect on the machine), read or written; DEC and PVR read.
    if (id == op_id::mfspr || id == op_id::mtspr) {
        struct row { u32 spr, off, size; bool write; };
        const row rows[] = {
            {1, L.xer, 4, true}, {18, L.dsisr, 8, true}, {19, L.dar, 8, true}, {22, L.dec, 4, false},
            {26, L.srr0, 8, true}, {27, L.srr1, 8, true}, {272, L.sprg, 8, true}, {273, L.sprg + 8, 8, true},
            {274, L.sprg + 16, 8, true}, {275, L.sprg + 24, 8, true}, {287, L.pvr, 4, false},
            {304, L.hsprg, 8, true}, {305, L.hsprg + 8, 8, true}, {314, L.hsrr0, 8, true}, {315, L.hsrr1, 8, true},
        };
        const u32 number = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
        // Free running, DEC follows the live time base (core::read_dec): its cell reads it.
        if (number == 22 && live_time_base) return result::end_before;
        // The TLB access registers: storage, but for 947's write (selects the entry) and 948's
        // (commits it), which stay the interpreter's.
        if (number >= 946 && number <= 951 && L.tlb_access) {
            const bool write = id == op_id::mtspr;
            if (write && (number == 947 || number == 948)) return result::end_before;
            if (!room({rd})) return result::end_before;
            const u32 off = L.tlb_access + 8 * (number - 946);
            if (write) {
                const u32 v = R(rd);
                if (buffer::fits(8, off)) a.str_off(v, CPU, off, 8);
                else a.mov_imm(T4, off), a.str_reg(v, CPU, T4, 8);
            } else load_far(W(rd), CPU, off, 8);
            return result::done;
        }
        // Reads of the thread pair's shared registers without effects: HID0/1/4/6, LPCR, LPIDR,
        // TSCR, TTR.
        if (id == op_id::mfspr) {
            u32 off = ~0u;
            if (number == 1008 || number == 1009 || number == 1012 || number == 1017)
                off = L.sh_hid == ~0u ? ~0u : L.sh_hid + 8 * (number == 1008 ? 0 : number == 1009 ? 1 : number == 1012 ? 4 : 6);
            else if (number == 318) off = L.sh_lpcr;
            else if (number == 319) off = L.sh_lpidr;
            else if (number == 921) off = L.sh_tscr;
            else if (number == 922) off = L.sh_ttr;
            if (off != ~0u) {
                if (!room({rd})) return result::end_before;
                load_far(T0, CPU, L.shared, 8);
                load_far(W(rd), T0, off, 8);
                return result::done;
            }
        }
        for (const row &r : rows) {
            if (r.spr != number || !r.off) continue;
            const bool write = id == op_id::mtspr;
            if (write && !r.write) return result::end_before;
            if (!room({rd})) return result::end_before;
            if (write) {
                const u32 v = R(rd);
                if (r.size == 4) a.str_off(v, CPU, r.off, 4); // the low word, as the u32 member takes it
                else a.str_off(v, CPU, r.off, 8);
            } else {
                const u32 dst = W(rd);
                load_far(dst, CPU, r.off, r.size); // a word zero-extended
            }
            return result::done;
        }
    }
    if (id == op_id::sync || id == op_id::eieio || id == op_id::tlbsync) {
        a.dmb_ish();
        return result::done;
    }
    // mtmsrd L=1: EE and RI from rS. Where EE is then set, the interpreter asks the machine for a
    // pending interrupt right after (core::run, ee_check): native code leaves at the next
    // instruction for the loop to ask the same, where the thread's irq_hint says one may be pending
    // (the kernel's spinlocks and IRQL changes set EE again each time: most find nothing).
    if (id == op_id::mtmsrd && ((op >> 16) & 1)) {
        if (!room({rd})) return result::end_before;
        const u32 v = R(rd);
        constexpr u64 EE_RI = MSR_EE | MSR_RI;
        a.ldr_off(T0, CPU, L.msr, 8);
        and_const(T0, T0, ~EE_RI);
        and_const(T1, v, EE_RI);
        a.orr(T0, T0, T1);
        a.str_off(T0, CPU, L.msr, 8);
        a.tst_imm(T0, MSR_EE);
        const u32 stay = a.b_cond(EQ);
        u32 quiet = ~0u;
        if (L.irq_hint) {
            a.ldr_off(T1, CPU, L.irq_hint, 1);
            quiet = a.cbz(T1);
        }
        write_back();
        refund(index);
        leave_ee(next_address(cia + 4));
        a.bind(stay, a.pos());
        if (quiet != ~0u) a.bind(quiet, a.pos());
        return result::done;
    }
    // mtmsr and mtmsrd L=0: on in this trace where only EE and RI change (an interrupt let through as mtmsrd L=1's), else
    // on in the new mode (a64_mode_stub).
    if (id == op_id::mtmsr || id == op_id::mtmsrd) {
        if (!native_modes() || (keyed && next_address(cia + 4) >> 31) || !room({rd})) return result::end_before;
        const u32 v = R(rd);
        constexpr u64 EE_RI = MSR_EE | MSR_RI;
        a.ldr_off(T0, CPU, L.msr, 8);
        if (id == op_id::mtmsrd) a.mov(T1, v);
        else { // the low word alone
            and_const(T1, T0, 0xffffffff00000000ull);
            a.uxtw(T2, v);
            a.orr(T1, T1, T2);
        }
        a.str_off(T1, CPU, L.msr, 8);
        a.eor(T2, T0, T1);
        and_const(T2, T2, ~EE_RI);
        const u32 same_mode = a.cbz(T2, 0, true);
        write_back();
        refund(index);
        a.ldr_off(T0, CPU, L.msr, 8);
        full_pc(T1, next_address(cia + 4));
        enter_mode();
        a.bind(same_mode, a.pos());
        a.tst_imm(T1, MSR_EE);
        const u32 stay = a.b_cond(EQ);
        u32 quiet = ~0u;
        if (L.irq_hint) {
            a.ldr_off(T2, CPU, L.irq_hint, 1);
            quiet = a.cbz(T2);
        }
        write_back();
        refund(index);
        leave_ee(next_address(cia + 4));
        a.bind(stay, a.pos());
        if (quiet != ~0u) a.bind(quiet, a.pos());
        return result::done;
    }
    // rfid and hrfid: the MSR and PC from the save and restore registers, on in that mode. A staged HRMOR (which they apply,
    // as isync does) is the interpreter's.
    if (id == op_id::rfid || id == op_id::hrfid) {
        if (!native_modes() || L.hrmor_staged == ~0u) return result::end_before;
        load_far(T0, CPU, L.shared, 8);
        load_far(T0, T0, L.hrmor_staged, 1);
        const u32 none_staged = a.cbz(T0);
        write_back();
        refund(index - 1); // this instruction too
        store_pc(T0, cia);
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(none_staged, a.pos());
        write_back();
        load_far(T0, CPU, id == op_id::rfid ? L.srr1 : L.hsrr1, 8);
        load_far(T1, CPU, id == op_id::rfid ? L.srr0 : L.hsrr0, 8);
        and_const(T1, T1, ~3ull);
        const u32 wide = a.tbnz(T0, 63);
        a.uxtw(T1, T1);
        a.bind(wide, a.pos());
        enter_mode();
        return result::end_after;
    }
    // sc: the System Call interrupt (core::deliver; ppc_ops.cpp op_sc), on in its mode at 0xC00.
    if (id == op_id::sc) {
        const u32 lev = (op >> 5) & 0x7f;
        if (!native_modes() || lev > 1 || (keyed && next_address(cia + 4) >> 31)) return result::end_before;
        write_back();
        full_pc(T1, next_address(cia + 4));
        far_store(a, T1, CPU, L.srr0, 8);
        a.ldr_off(T0, CPU, L.msr, 8);
        a.mov_imm(T2, SRR1_FROM_MSR);
        a.and_(T2, T2, T0);
        far_store(a, T2, CPU, L.srr1, 8);
        interrupt_msr(a, L, T0, lev ? 0 : LPCR_LPES1);
        far_load(a, T2, CPU, L.interrupts_taken, 8);
        a.add_imm(T2, T2, 1);
        far_store(a, T2, CPU, L.interrupts_taken, 8);
        a.movz(T1, 0xc00, 0);
        enter_mode();
        return result::end_after;
    }
    // The condition register's logical operations (ppc_ops.cpp): bit b of the CR is bit 3 - b % 4 of field b / 4's byte.
    if (id == op_id::crand || id == op_id::crandc || id == op_id::cror || id == op_id::crorc || id == op_id::crxor ||
        id == op_id::crnand || id == op_id::crnor || id == op_id::creqv) {
        const u32 bt = (op >> 21) & 31, ba = (op >> 16) & 31, bb = (op >> 11) & 31;
        a.ldr_off(T0, CPU, L.crf + (ba >> 2), 1);
        a.lsr_imm(T0, T0, 3 - (ba & 3), false);
        a.ldr_off(T1, CPU, L.crf + (bb >> 2), 1);
        a.lsr_imm(T1, T1, 3 - (bb & 3), false);
        switch (id) {
            case op_id::crand: a.and_(T0, T0, T1, false); break;
            case op_id::crandc: a.bic(T0, T0, T1, false); break;
            case op_id::cror: a.orr(T0, T0, T1, false); break;
            case op_id::crorc: a.orn(T0, T0, T1, false); break;
            case op_id::crxor: a.eor(T0, T0, T1, false); break;
            case op_id::crnand: a.and_(T0, T0, T1, false), a.mvn(T0, T0, false); break;
            case op_id::crnor: a.orr(T0, T0, T1, false), a.mvn(T0, T0, false); break;
            default: a.eon(T0, T0, T1, false); break; // creqv
        }
        a.ldr_off(T2, CPU, L.crf + (bt >> 2), 1);
        a.bfi(T2, T0, 3 - (bt & 3), 1, false);
        a.str_off(T2, CPU, L.crf + (bt >> 2), 1);
        return result::done;
    }
    if (id == op_id::mfmsr) {
        if (!room({rd})) return result::end_before;
        a.ldr_off(W(rd), CPU, L.msr, 8);
        return result::done;
    }
    if (id == op_id::mulhdu) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra), y = R(rb);
        const u32 d = W(rd);
        a.umulh(d, x, y);
        if (rc) record(d);
        return result::done;
    }
    if (id == op_id::mulhd) {
        if (!room({rd, ra, rb})) return result::end_before;
        const u32 x = R(ra), y = R(rb);
        const u32 d = W(rd);
        a.smulh(d, x, y);
        if (rc) record(d);
        return result::done;
    }
    if (id == op_id::srawi) {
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
    if (id == op_id::rlwinm || id == op_id::rlwnm || id == op_id::rlwimi) {
        const u32 mb = (op >> 6) & 31, me = (op >> 1) & 31, sh = rb;
        const u64 mask = mask64(mb + 32, me + 32);
        const bool by_rb = id == op_id::rlwnm, insert = id == op_id::rlwimi;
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
    if (id == op_id::rldicl || id == op_id::rldicr || id == op_id::rldic || id == op_id::rldimi || id == op_id::rldcl || id == op_id::rldcr) {
        const u32 sh = ((op >> 11) & 31) | ((op & 2) << 4);
        const u32 mb = ((op >> 6) & 31) | (op & 0x20);
        u64 mask;
        bool insert = false, by_rb = false;
        if (id == op_id::rldicl) mask = mask64(mb, 63);
        else if (id == op_id::rldicr) mask = mask64(0, mb);
        else if (id == op_id::rldic) mask = mask64(mb, 63 - sh);
        else if (id == op_id::rldimi) mask = mask64(mb, 63 - sh), insert = true;
        else if (id == op_id::rldcl) mask = mask64(mb, 63), by_rb = true;
        else mask = mask64(0, mb), by_rb = true;
        if (by_rb ? !room({rd, ra, rb}) : !room({rd, ra})) return result::end_before;
        const u32 s = R(rd);
        // rotl64 by sh or rB's low six bits: a right rotation by (64 - n) & 63.
        if (by_rb) {
            const u32 b = R(rb);
            a.neg(T0, b);
            a.and_imm(T0, T0, 63);
            a.rorv(T1, s, T0);
        } else {
            a.ror_imm(T1, s, (64 - sh) & 63);
        }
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
    if (id == op_id::mfcr) {
        if (!room({rd})) return result::end_before;
        // The eight fields, a byte each, assembled: field 0 the most significant nibble.
        a.movz(T0, 0, 0, false);
        for (u32 f = 0; f < 8; ++f) {
            a.ldr_off(T1, CPU, L.crf + f, 1);
            a.bfi(T0, T1, 28 - 4 * f, 4, false);
        }
        a.uxtw(W(rd), T0);
        return result::done;
    }
    if (id == op_id::cmpi || id == op_id::cmpli || id == op_id::cmp || id == op_id::cmpl) {
        const bool l = (op >> 21) & 1;
        const bool imm = id == op_id::cmpi || id == op_id::cmpli, logical = id == op_id::cmpl || id == op_id::cmpli;
        if (imm ? !room({ra}) : !room({ra, rb})) return result::end_before;
        // One snapshot register: another field pending has its byte built first (before this
        // compare's flags).
        const u32 bf = f_crf(op);
        if (lazy_cr() && cr_pending >= 0 && cr_pending != static_cast<i32>(bf)) cr_sync();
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
        if (!lazy_cr()) {
            cr_from_flags(bf, logical ? LO : LT, logical ? HI : GT);
            return result::done;
        }
        use(USE_CR + bf, true);
        cr_lazy(bf, !logical);
        return result::done;
    }
    const u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
    if (id == op_id::mftb && (spr == 268 || spr == 269)) {
        // Free running, the machine keeps the time base live (bus::time_base): its function called
        // from native code (rule 1: a call, not an exit; it was free running's commonest end, ~15k
        // a second), the guest registers in memory over it and those in caller-saved host
        // registers let go. On the fixed clock (live_time_base off) the shared one, loaded.
        // The live time base inline where the machine gave its sources (live_tb): what
        // bus::live_time_base computes, in scratch registers, no call and nothing written back.
        // now = the anchor's machine cycles + (cntvct - its counter) * the rate (0 before it);
        // live = the shared TB + (now > the timeline ? now / 64 - timeline / 64 : 0), never below
        // what this thread read last (tb_seen, stored). Plain loads: a timeline step between them
        // reads a step ahead or behind, as the C's acquire loads can.
        if (live_time_base && free && live_tb.anchor && L.tb_seen) {
            if (!room({rd})) return result::end_before;
            a.put(0xD53BE040u | T0); // mrs T0, cntvct_el0
            a.mov_imm(T1, reinterpret_cast<u64>(live_tb.anchor));
            a.ldp(T2, T3, T1, 0); // the anchor's counter, its machine cycles
            a.subs(T0, T0, T2);
            a.csel(T0, T0, ZR, HI);
            a.mov_imm(T4, live_tb.mc_per_tick_q32);
            a.mul(T2, T0, T4);
            a.umulh(T0, T0, T4);
            a.extr(T0, T0, T2, 32);
            a.add(T0, T0, T3); // now, in machine cycles
            a.mov_imm(T1, reinterpret_cast<u64>(live_tb.timeline));
            a.ldr_off(T1, T1, 0, 8);
            load_far(T2, CPU, L.shared, 8);
            load_far(T2, T2, L.tb, 8);
            a.cmp(T0, T1);
            a.lsr_imm(T0, T0, 6);
            a.lsr_imm(T1, T1, 6);
            a.sub(T0, T0, T1);
            a.csel(T0, T0, ZR, HI);
            a.add(T0, T0, T2);
            // tb_seen lies past a scaled offset's reach (core::tb_seen ~103 KB in): its address formed.
            add_const(T4, CPU, L.tb_seen);
            a.ldr_off(T1, T4, 0, 8);
            a.cmp(T0, T1);
            a.csel(T0, T0, T1, HS);
            a.str_off(T0, T4, 0, 8);
            if (spr == 269) a.lsr_imm(W(rd), T0, 32);
            else a.mov(W(rd), T0);
            return result::done;
        }
        if (live_time_base) {
            if (!free || !L.read_tb) return result::end_before;
            calls.push_back(op);
            write_back();
            vclean();
            dirty = 0;
            for (u32 g = 0; g < 32; ++g)
                if (host[g] != 0xff && host[g] <= 8) {
                    free_regs[free_count++] = host[g];
                    host[g] = 0xff;
                    loaded &= ~(1u << g);
                }
            evicted = true; // a loop with a call does not keep its registers
            a.sub_imm(SP, SP, 16);
            a.str_off(30, SP, 0, 8);
            a.mov(0, CPU);
            a.mov_imm(D0, reinterpret_cast<u64>(L.read_tb));
            budget_out();
            call_c(1);
            budget_in();
            a.ldr_off(30, SP, 0, 8);
            a.add_imm(SP, SP, 16);
            vforget();
            d1_vbase = false;
            room({rd});
            if (spr == 269) a.lsr_imm(W(rd), 0, 32);
            else a.mov(W(rd), 0);
            return result::done;
        }
        if (!room({rd})) return result::end_before;
        load_far(T0, CPU, L.shared, 8);
        load_far(T0, T0, L.tb, 8);
        if (spr == 269) a.lsr_imm(W(rd), T0, 32);
        else a.mov(W(rd), T0);
        return result::done;
    }
    if ((id == op_id::mfspr || id == op_id::mtspr) && (spr == 8 || spr == 9)) {
        if (!room({rd})) return result::end_before;
        use(spr == 8 ? USE_LR : USE_CTR, id == op_id::mtspr);
        const u32 at = spr == 8 ? L.lr : L.ctr;
        if (id == op_id::mfspr) a.ldr_off(W(rd), CPU, at, 8);
        else a.str_off(R(rd), CPU, at, 8);
        return result::done;
    }
    if (access k; access_of(id, k)) {
        if (k.indexed ? !room({rd, ra, rb}) : !room({rd, ra})) return result::end_before;
        effective(op, k, k.update);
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
            // The bytes turned straight into the register, but where a sign is still to come.
            const u32 d = W(rd), to = k.sign ? T2 : d;
            const bool turned = !k.rev && k.size > 1;
            if (turned) {
                if (k.size == 2) a.rev16(to, T2);
                else if (k.size == 4) a.rev32(to, T2);
                else a.rev64(to, T2);
            }
            if (k.sign && k.size == 2) a.sxth(d, T2);
            else if (k.sign && k.size == 4) a.sxtw(d, T2);
            else if (!turned) a.mov(d, T2);
        }
        if (k.update) a.mov(W(ra), T0);
        return result::done;
    }
    if (L.guards) {
        const result r = emit_fp(op, name, id, index);
        if (r != result::end_before || fp_named(id)) return r;
        const result v = emit_vmx(op, name, id, index);
        if (v != result::end_before) return v;
    }
    // hostcall (HOST_CALL): the machine's call from native code, as the x86 tiers call h_hypercall
    // for 0F FF; then on to the pc it set, as bclr goes on to LR. The guest registers to memory
    // first (the call reads and may write them); its cycles off the budget in the run state. Where
    // the machine has none, out to the interpreter at it, which stops there.
    if (id == op_id::hostcall) {
        if (has_follow) return result::end_before; // the trace builder ends a segment at it
        write_back();
        dirty = 0;
        vr_dirty[0] = vr_dirty[1] = vr_dirty[2] = 0;
        for (u32 g = 0; g < 32; ++g)
            if (host[g] != 0xff && host[g] <= 8) {
                free_regs[free_count++] = host[g];
                host[g] = 0xff;
                loaded &= ~(1u << g);
            }
        evicted = true;
        a.sub_imm(SP, SP, 16);
        a.str_off(30, SP, 0, 8);
        a.mrs_fpcr(T0);
        a.str_off(T0, SP, 8, 8);
        a.and_imm(T1, T0, ~(3ull << 22));
        a.msr_fpcr(T1);
        calls.push_back(op);
        a.mov(0, CPU);
        a.mov_imm(1, op);
        a.mov_imm(2, cia);
        a.add_imm(3, RS, L.rs_budget);
        a.mov(4, RS);
        a.mov_imm(D0, reinterpret_cast<u64>(&host_call_from_native));
        budget_out();
        call_c(3);
        budget_in();
        a.ldr_off(T0, SP, 8, 8);
        a.msr_fpcr(T0);
        a.ldr_off(30, SP, 0, 8);
        a.add_imm(SP, SP, 16);
        vforget();
        d1_vbase = false;
        const u32 ran = a.cbnz(0, 0, true);
        refund(index - 1); // the hostcall, for the interpreter
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(ran, a.pos());
        go_on_in();
        a.ldr_off(D0, CPU, L.pc, 8);
        dispatch_reg(sf);
        return result::end_after;
    }
    // Branches end the block.
    if (id == op_id::b || id == op_id::bc || id == op_id::bclr || id == op_id::bcctr) {
        const bool lk = op & 1, aa = op & 2;
        const u64 next = next_address(cia + 4);
        u64 target = 0;
        if (id == op_id::b) {
            const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((op & 0x03fffffc) << 6) >> 6));
            target = next_address(aa ? li : cia + li);
        } else if (id == op_id::bc) {
            const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xfffc)));
            target = next_address(aa ? bd : cia + bd);
        }
        if ((next >> 32) || (target >> 32)) return result::end_before;
        const u32 bo = (op >> 21) & 31, bi = (op >> 16) & 31;
        const u32 kind = id == op_id::b ? 3 : id == op_id::bc ? 0 : id == op_id::bclr ? 1 : 2;
        if (kind == 2 && !(bo & 4)) return result::end_before;
        // Keyed code (as ppc_x64.cpp's): left to the cached interpreter where an address written would need more than the
        // PC's key over a low word (one from 2 GB up), an absolute branch inside a trace, a conditional one to an absolute
        // address (which has no key), and a conditional or counted one that links.
        if (keyed && ((aa && (has_follow || target >> 31)) || next >> 31)) return result::end_before;
        if (keyed && ((kind == 0 && aa) || (lk && kind != 3 && (!(bo & 0x10) || (kind != 2 && !(bo & 4)))))) return result::end_before;
        // In a trace: the branch to the next segment (taken or not), or the loop's back edge. The
        // trace was built to match; where it does not, native code ends before the branch.
        // The loop's close: a branch to the start, or an unconditional return expected there.
        const bool back = loop_back && !has_follow && !lk && !(keyed && aa) &&
                          (((kind == 0 || kind == 3) && target == trace_start) || (kind == 1 && (bo & 0x14) == 0x14 && !keyed));
        if (has_follow) {
            const bool ok = kind == 3 ? follow_ea == target
                            : kind == 0 ? !lk && (follow_ea == target || follow_ea == next)
                            : kind == 1 ? !lk && (bo & 0x14) == 0x14
                                        : false;
            if (!ok) return result::end_before;
        }
        const bool trace_branch = has_follow || back;
        if (!trace_branch) write_back();
        else {
            // A trace's branch: the FPRs and VRs the cache holds dirty to memory here, on the way
            // both sides take, not on the side exit only. CoD2's screen-bounds loop (0x8238BF30:
            // fmr f0,f2; fcmpu cr6,f26,f0; bc) culled the courtyard by the truck in ~75% of frames
            // when f0 was stored only on the side exit, though the code emitted for both looks
            // equivalent (X360_NIGHT_2026-12-07.md; the cause not found). XBOX360_JIT_BRANCH_DIRTY=1:
            // as before, to look for it.
            static const bool dirty_exits = std::getenv("XBOX360_JIT_BRANCH_DIRTY") != nullptr;
            if (!dirty_exits) vclean();
        }
        if (kind == 3) {
            if (lk) full_pc(T0, next), a.str_off(T0, CPU, L.lr, 8);
            if (back) {
                back_edge();
                return result::end_after;
            }
            if (has_follow) return result::follow;
            dispatch(target, true, aa);
            return result::end_after;
        }
        const bool use_ctr = kind != 2 && !(bo & 4);
        const bool cond_always = bo & 0x10, cond_set = bo & 8;
        if (!cond_always) use(USE_CR + (bi >> 2), false);
        if (use_ctr) use(USE_CTR, false), use(USE_CTR, true);
        if (lk) use(USE_LR, true);
        // The dynamic target first (bclr reads LR before LK writes it), into T3.
        if (kind == 1 || kind == 2) {
            use(kind == 1 ? USE_LR : USE_CTR, false);
            a.ldr_off(T3, CPU, kind == 1 ? L.lr : L.ctr, 8);
            a.and_imm(T3, T3, ~3ull);
            if (!sf) a.uxtw(T3, T3);
        }
        // How the branch decides (rule 1, the host's own flags and bit tests). A bc to a fixed target
        // on one CR bit, no CTR: on the compare's NZCV where it still holds that field (one b.cond),
        // else on the bit of the CR byte (ldrb, tbz/tbnz). Otherwise taken = ctr_ok & cond_ok into
        // T0, and cbz/cbnz on it.
        // A field still pending from a compare further up (the console's compilers put other work between the two): on its
        // flags in CRSNAP, one bit of them where that decides (equal; below), else NZCV set from them again. It stays pending.
        bool fused = !cond_always && !use_ctr && pending_flags == static_cast<i32>(bi >> 2) && (bi & 3) != 3;
        const bool kept = !fused && !cond_always && !use_ctr && cr_pending == static_cast<i32>(bi >> 2) && (bi & 3) != 3 && !cr_as_was();
        bool on_flags = false, on_bit = false, set_when = cond_set;
        cond fcond = AL;
        u32 bit = 3 - (bi & 3), bit_in = T2;
        const bool kept_bit = kept && kind == 0 && ((bi & 3) == 2 || ((bi & 3) == 0 && !cr_pending_signed));
        if (kept && !kept_bit) a.msr_nzcv(CRSNAP), fused = true;
        if (fused) {
            if (kept) flags_lt = cr_pending_signed ? LT : LO, flags_gt = cr_pending_signed ? GT : HI;
            fcond = (bi & 3) == 0 ? flags_lt : (bi & 3) == 1 ? flags_gt : EQ;
            if (!cond_set) fcond = invert(fcond);
        }
        if (kind == 0 && fused) on_flags = true, ++flag_branches;
        else if (kept_bit) { // Z, or no carry
            on_bit = true, ++flag_branches;
            bit_in = CRSNAP, bit = (bi & 3) == 2 ? 30 : 29;
            if ((bi & 3) == 0) set_when = !cond_set;
        }
        else if (kind == 0 && !cond_always && !use_ctr) {
            on_bit = true, ++bit_branches;
            cr_ready(bi >> 2);
            a.ldr_off(T2, CPU, L.crf + (bi >> 2), 1);
        } else if (!cond_always || use_ctr) ++reg_branches;
        // Where the branch goes when `taken` is as asked.
        const auto branch_if = [&](bool taken) -> u32 {
            if (on_flags) return a.b_cond(taken ? fcond : invert(fcond));
            if (on_bit) return taken == set_when ? a.tbnz(bit_in, bit) : a.tbz(bit_in, bit);
            return taken ? a.cbnz(T0) : a.cbz(T0);
        };
        // A branch always taken that ends the block (an unconditional blr or bctr, a bc "always"):
        // straight out to its target, no condition formed and no fall-through (2026-12-12; it had
        // been taken = 1, cbnz, and a dispatch to the next address no path reached).
        const bool always_out = cond_always && !use_ctr && !has_follow && !back;
        if (!on_flags && !on_bit && !always_out) a.movz(T0, 1, 0, false);
        if (use_ctr) {
            a.ldr_off(T1, CPU, L.ctr, 8);
            a.sub_imm(T1, T1, 1);
            a.str_off(T1, CPU, L.ctr, 8);
            a.cmp_imm(T1, 0, sf);
            a.cset(T0, (bo & 2) ? EQ : NE);
        }
        if (on_flags || on_bit) {
            // Decided at the branch below.
        } else if (fused) {
            // The compare's flags, still in NZCV (cr_from_flags): one cset, no CR byte read.
            a.cset(T0, fcond);
        } else if (!cond_always) {
            cr_ready(bi >> 2);
            a.ldr_off(T1, CPU, L.crf + (bi >> 2), 1);
            a.lsr_imm(T1, T1, 3 - (bi & 3), false);
            a.and_imm(T1, T1, 1, false);
            if (!cond_set) a.eor_imm(T1, T1, 1, false);
            a.and_(T0, T0, T1, false);
        }
        if (lk) full_pc(T1, next), a.str_off(T1, CPU, L.lr, 8);
        if (back && kind == 1) {
            // Round again where LR is the start, else out to LR.
            a.mov_imm(T1, trace_start);
            a.cmp(T3, T1);
            const u32 out = a.b_cond(NE);
            back_edge();
            a.bind(out, a.pos());
            write_back();
            a.mov(D0, T3);
            dispatch_reg(sf);
            return result::end_after;
        }
        if (has_follow && kind == 1) {
            // A return the trace expects: on where LR is that address, else out to LR.
            a.mov_imm(T1, follow_ea);
            a.cmp(T3, T1);
            aside(a.b_cond(NE), [&] {
                write_back();
                a.mov(D0, T3);
                dispatch_reg(sf);
            });
            return result::follow;
        }
        if (has_follow) {
            // On the side the trace follows; out on the other.
            const bool taken = follow_ea == target;
            aside(branch_if(!taken), [&] {
                write_back();
                dispatch(taken ? next : target, true);
            });
            return result::follow;
        }
        if (back) {
            const u32 out = branch_if(false);
            back_edge();
            a.bind(out, a.pos());
            write_back();
            dispatch(next, true);
            return result::end_after;
        }
        if (always_out) {
            if (kind == 0) dispatch(target, true);
            else {
                a.mov(D0, T3);
                dispatch_reg(sf);
            }
            return result::end_after;
        }
        const u32 to_taken = branch_if(true);
        dispatch(next, true);
        a.bind(to_taken, a.pos());
        if (kind == 0) dispatch(target, true);
        else {
            a.mov(D0, T3);
            dispatch_reg(sf);
        }
        return result::end_after;
    }
    return result::end_before;
}

compiler::result compiler::emit_fp(u32 op, std::string_view name, op_id id, u32 index) {
    const u32 ft = f_rd(op), fa = f_ra(op), fb = f_rb(op), fc = (op >> 6) & 31;
    const u32 ra = f_ra(op), rb = f_rb(op);
    // mffs: the FPSCR into FRT's low word, its upper word 0 (no status bit is computed in either
    // tier, so the FPSCR is as stored); CR1 for the record form.
    if (id == op_id::mffs) {
        uses_fp = true;
        a.ldr_off(T0, CPU, L.fpscr, 4);
        a.fmov_d_x(0, T0);
        fst(0, ft);
        fp_record(op);
        return result::done;
    }
    // mtfsf (op_mtfsf): FPSCR's fields FLM selects from FRB's low word, then VX and FEX summarised.
    // An enable set: out before it, for the interpreter (which reports it). RN or NI changed: on
    // past it to the loop (exit mode), whose next chain takes the context the new modes want.
    if (id == op_id::mtfsf && L.exit_mode) {
        if (((op >> 25) & 1) || ((op >> 16) & 1)) return result::end_before;
        const u32 flm = (op >> 17) & 0xff;
        u32 mask = 0;
        for (u32 i = 0; i < 8; ++i)
            if ((flm >> (7 - i)) & 1) mask |= 0xfu << (4 * (7 - i));
        uses_fp = true;
        constexpr u32 VX = 1u << 29, FEX = 1u << 30, VX_ALL = 0x01f80700u, ENABLES = 0xf8u;
        a.ldr_off(T0, CPU, L.fpscr, 4);  // the old
        fld(0, fb);
        a.fmov_w_s(T1, 0);                // FRB's low word
        a.mov_imm(T2, mask);
        a.bic(T3, T0, T2, false);
        a.and_(T1, T1, T2, false);
        a.orr(T3, T3, T1, false);         // the new, before its summary
        a.mov_imm(T2, ~(VX | FEX));
        a.and_(T3, T3, T2, false);
        a.mov_imm(T2, VX_ALL);
        a.tst(T3, T2, false);
        a.cset(T1, NE, false);
        a.orr(T3, T3, T1, false, 0, 29);  // VX
        a.lsr_imm(T1, T3, 22, false);     // exception bits (VX OX UX ZX XX at 29-25) over their enables (7-3)
        a.and_(T1, T1, T3, false);
        a.tst_imm(T1, ENABLES, false);
        a.cset(T1, NE, false);
        a.orr(T3, T3, T1, false, 0, 30);  // FEX
        a.tst_imm(T3, ENABLES, false);
        const u32 plain = a.b_cond(EQ);
        write_back();
        refund(index - 1); // this instruction and everything after it
        store_pc(T0, sf ? cia_now : (cia_now & 0xffffffffull));
        a.mov_imm(T0, L.exit_interp);
        a.str_off(T0, RS, L.rs_exit, 1);
        leave();
        a.bind(plain, a.pos());
        a.str_off(T3, CPU, L.fpscr, 4);
        fp_record(op);
        a.eor(T0, T0, T3, false);
        a.tst_imm(T0, 7, false);
        const u32 same = a.b_cond(EQ);
        write_back();
        refund(index); // everything after it
        if (const u64 after = sf ? cia_now + 4 : ((cia_now + 4) & 0xffffffffull); native_modes() && L.th_rounding && !(keyed && after >> 31)) {
            // On through a64_mode_stub, which chooses the run state again (NI) and sets the host's FPCR (RN).
            a.ldr_off(T0, CPU, L.msr, 8);
            full_pc(T1, after);
            enter_mode();
        } else {
            store_pc(T0, sf ? cia_now + 4 : ((cia_now + 4) & 0xffffffffull));
            a.mov_imm(T0, L.exit_mode);
            a.str_off(T0, RS, L.rs_exit, 1);
            leave();
        }
        a.bind(same, a.pos());
        return result::done;
    }
    // Loads and stores: single (converted as the host converts) or double (the bits as they are).
    struct fp_access { op_id id; bool store, single, indexed, update; };
    static constexpr fp_access table[] = {
        {op_id::lfs, false, true, false, false}, {op_id::lfsu, false, true, false, true}, {op_id::lfsx, false, true, true, false},
        {op_id::lfsux, false, true, true, true}, {op_id::lfd, false, false, false, false}, {op_id::lfdu, false, false, false, true},
        {op_id::lfdx, false, false, true, false}, {op_id::lfdux, false, false, true, true}, {op_id::stfs, true, true, false, false},
        {op_id::stfsu, true, true, false, true}, {op_id::stfsx, true, true, true, false}, {op_id::stfsux, true, true, true, true},
        {op_id::stfd, true, false, false, false}, {op_id::stfdu, true, false, false, true}, {op_id::stfdx, true, false, true, false},
        {op_id::stfdux, true, false, true, true},
    };
    for (const fp_access &f : table) {
        if (id != f.id) continue;
        if (f.indexed ? !room({ra, rb}) : !room({ra})) return result::end_before;
        access k{};
        k.size = f.single ? 4 : 8;
        k.indexed = f.indexed;
        k.update = f.update;
        effective(op, k, f.update);
        uses_fp = true;
        if (f.store) {
            if (f.single) {
                fld(0, ft);
                a.fcvt_s_d(0, 0);
                a.fmov_w_s(T2, 0);
                a.rev32(T2, T2);
            } else {
                fld(0, ft);
                a.fmov_x_d(T2, 0);
                a.rev64(T2, T2);
            }
            note_site(index);
            a.str_reg(T2, WIN, T1, k.size);
        } else {
            note_site(index);
            a.ldr_reg(T2, WIN, T1, k.size);
            if (f.single) {
                a.rev32(T2, T2);
                a.fmov_s_w(0, T2);
                a.fcvt_d_s(0, 0);
                fst(0, ft);
            } else {
                a.rev64(T2, T2);
                a.fmov_d_x(0, T2);
                fst(0, ft);
            }
        }
        if (f.update) a.mov(W(ra), T0);
        return result::done;
    }
    // stfiwx: FRS's low word, as it is, at (rA|0) + rB.
    if (id == op_id::stfiwx) {
        if (!room({ra, rb})) return result::end_before;
        access k{};
        k.size = 4;
        k.indexed = true;
        effective(op, k, false);
        uses_fp = true;
        fld(0, ft);
        a.fmov_w_s(T2, 0); // its low word
        a.rev32(T2, T2);
        note_site(index);
        a.str_reg(T2, WIN, T1, 4);
        return result::done;
    }
    // Moves: the sign bit alone.
    if (id == op_id::fmr || id == op_id::fneg || id == op_id::fabs || id == op_id::fnabs) {
        uses_fp = true;
        fld(0, fb);
        if (id == op_id::fneg) a.fneg(0, 0);
        else if (id == op_id::fabs) a.fabs(0, 0);
        else if (id == op_id::fnabs) a.fabs(0, 0), a.fneg(0, 0);
        fst(0, ft);
        fp_record(op);
        return result::done;
    }
    // fsel: FRA >= 0 (a NaN is not; -0 is) picks FRC, else FRB.
    if (id == op_id::fsel) {
        uses_fp = true;
        fld(0, fa);
        fld(1, fc);
        fld(2, fb);
        a.fcmp_zero(0);
        a.fcsel(0, 1, 2, GE);
        fst(0, ft);
        fp_record(op);
        return result::done;
    }
    // Arithmetic: the host's double result, a single one rounded to single after, a negative
    // multiply-add's rounded result negated unless a NaN.
    {
        enum { none, ADD, SUB, MUL, DIV, SQRT, MADD, MSUB, RES, RSQRTE } k = none;
        bool single = false, negate = false;
        struct row { op_id id; int kind; bool single, negate; };
        static constexpr row rows[] = {
            {op_id::fadd, ADD, false, false}, {op_id::fadds, ADD, true, false}, {op_id::fsub, SUB, false, false}, {op_id::fsubs, SUB, true, false},
            {op_id::fmul, MUL, false, false}, {op_id::fmuls, MUL, true, false}, {op_id::fdiv, DIV, false, false}, {op_id::fdivs, DIV, true, false},
            {op_id::fsqrt, SQRT, false, false}, {op_id::fsqrts, SQRT, true, false}, {op_id::fres, RES, true, false},
            {op_id::frsqrte, RSQRTE, false, false}, {op_id::fmadd, MADD, false, false}, {op_id::fmadds, MADD, true, false},
            {op_id::fmsub, MSUB, false, false}, {op_id::fmsubs, MSUB, true, false}, {op_id::fnmadd, MADD, false, true},
            {op_id::fnmadds, MADD, true, true}, {op_id::fnmsub, MSUB, false, true}, {op_id::fnmsubs, MSUB, true, true},
        };
        for (const row &r : rows)
            if (id == r.id) k = static_cast<decltype(k)>(r.kind), single = r.single, negate = r.negate;
        if (k != none) {
            uses_fp = true;
            fld(0, fa);
            fld(1, fb);
            fld(2, fc);
            switch (k) {
                case ADD: a.fadd(3, 0, 1); break;
                case SUB: a.fsub(3, 0, 1); break;
                case MUL: a.fmul(3, 0, 2); break;
                case DIV: a.fdiv(3, 0, 1); break;
                case SQRT: a.fsqrt(3, 1); break;
                case MADD: a.fmadd(3, 0, 2, 1); break;  // a * c + b
                case MSUB: a.fnmsub(3, 0, 2, 1); break; // a * c - b
                case RES: a.fmov_d_one(4), a.fdiv(3, 4, 1); break;
                case RSQRTE: a.fsqrt(3, 1), a.fmov_d_one(4), a.fdiv(3, 4, 3); break;
                default: break;
            }
            if (single) a.fcvt_s_d(3, 3), a.fcvt_d_s(3, 3);
            if (negate) {
                a.fneg(4, 3);
                a.fcmp(3, 3);
                a.fcsel(3, 3, 4, VS);
            }
            fst(3, ft);
            fp_record(op);
            return result::done;
        }
    }
    if (id == op_id::frsp) {
        uses_fp = true;
        fld(0, fb);
        a.fcvt_s_d(0, 0);
        a.fcvt_d_s(0, 0);
        fst(0, ft);
        fp_record(op);
        return result::done;
    }
    if (id == op_id::fcfid) {
        uses_fp = true;
        fld(0, fb);
        a.fmov_x_d(T0, 0);
        a.scvtf_d_x(0, T0);
        fst(0, ft);
        fp_record(op);
        return result::done;
    }
    // To integer: saturating, a NaN 0x80000000 (word, nothing above) or the sign bit (doubleword);
    // a word result's upper word its sign extension.
    if (id == op_id::fctiw || id == op_id::fctiwz || id == op_id::fctid || id == op_id::fctidz) {
        uses_fp = true;
        const bool word = name[4] == 'w', zero = name.back() == 'z';
        fld(0, fb);
        // fctiw/fctid in FPSCR[RN]'s mode, which the host's FPCR follows in the chain: to an
        // integral value in it, then exact.
        if (!zero) a.frinti_d(0, 0);
        a.fcvtzs(T0, 0, !word);
        if (word) a.sxtw(T0, T0);
        a.mov_imm(T1, word ? 0x80000000ull : 0x8000000000000000ull);
        a.fcmp(0, 0);
        a.csel(T0, T1, T0, VS);
        a.fmov_d_x(1, T0);
        fst(1, ft);
        fp_record(op);
        return result::done;
    }
    // Compares: CR field BF and FPSCR[FPCC] (8 less, 4 greater, 2 equal, 1 unordered).
    if (id == op_id::fcmpu || id == op_id::fcmpo) {
        uses_fp = true;
        // XBOX360_JIT_FCMP_CALL=1: the interpreter's compare, called (to bisect).
        static const bool by_call = std::getenv("XBOX360_JIT_FCMP_CALL") != nullptr;
        if (by_call)
            if (const op_entry *e = PPC::decode(op); e && e->exec) return call_interpreter(op, e);
        fld(0, fa);
        fld(1, fb);
        a.fcmp(0, 1);
        a.cset(T0, MI);
        a.cset(T1, GT);
        a.cset(T2, EQ);
        a.cset(T3, VS);
        a.lsl_imm(T0, T0, 3, false);
        a.orr(T0, T0, T1, false, 0, 2);
        a.orr(T0, T0, T2, false, 0, 1);
        a.orr(T0, T0, T3, false);
        a.str_off(T0, CPU, L.crf + f_crf(op), 1);
        a.ldr_off(T1, CPU, L.fpscr, 4);
        a.bfi(T1, T0, 12, 4, false);
        a.str_off(T1, CPU, L.fpscr, 4);
        // XBOX360_JIT_FCMP_FLUSH=v: the FP and vector cache cleaned and forgotten after it; =g: the
        // dirty GPRs stored and counted clean (the host registers kept). To bisect.
        static const char *flush = std::getenv("XBOX360_JIT_FCMP_FLUSH");
        // XBOX360_JIT_FCMP_FLUSH_RANGE=lo,hi (hex): the flush only at sites in [lo, hi).
        static const std::pair<u64, u64> range = [] {
            const char *r = std::getenv("XBOX360_JIT_FCMP_FLUSH_RANGE");
            if (!r) return std::pair<u64, u64>{0, ~0ull};
            char *end = nullptr;
            const u64 lo = std::strtoull(r, &end, 16);
            return std::pair<u64, u64>{lo, end && *end == ',' ? std::strtoull(end + 1, nullptr, 16) : ~0ull};
        }();
        // XBOX360_JIT_FCMP_LIST=1: each native fcmpu site printed as it is compiled.
        static const bool list = std::getenv("XBOX360_JIT_FCMP_LIST") != nullptr;
        if (list) std::fprintf(stderr, "[jit fcmp site] %08llx\n", static_cast<unsigned long long>(cia_now));
        const bool in_range = cia_now >= range.first && cia_now < range.second;
        if (flush && flush[0] == 'v' && in_range) {
            vclean();
            vforget();
            d1_vbase = false;
        } else if (flush && flush[0] == 'c' && in_range) {
            vclean();
        } else if (flush && flush[0] == 'g') {
            for (u32 r = 0; r < 32; ++r)
                if (dirty >> r & 1) a.str_off(host[r], CPU, L.gpr + 8 * r, 8);
            dirty = 0;
        }
        static const bool check = std::getenv("XBOX360_JIT_FCMP_CHECK") != nullptr;
        if (check) {
            // The operands as native code compared them, on the stack for the check; =2 also every
            // FPR the cache holds clean.
            static const bool cache_check = std::getenv("XBOX360_JIT_FCMP_CHECK")[0] == '2';
            u32 held = 0;
            a.sub_imm(SP, SP, 304);
            a.str_d(0, SP, 16);
            a.str_d(1, SP, 24);
            if (cache_check) {
                u32 at = 32;
                for (u32 r = 0; r < 32; ++r)
                    if (vr_host[FKEY + r] != 0xff && !vdirty(FKEY + r)) {
                        a.str_d(vr_host[FKEY + r], SP, at);
                        at += 8;
                        held |= 1u << r;
                    }
            }
            write_back();
            dirty = 0;
            vr_dirty[0] = vr_dirty[1] = vr_dirty[2] = 0;
            for (u32 g = 0; g < 32; ++g)
                if (host[g] != 0xff && host[g] <= 8) {
                    free_regs[free_count++] = host[g];
                    host[g] = 0xff;
                    loaded &= ~(1u << g);
                }
            evicted = true;
            a.str_off(30, SP, 0, 8);
            a.mov(0, CPU);
            a.mov_imm(1, op);
            a.mov_imm(2, cia_now);
            a.add_imm(3, SP, 16);
            a.mov_imm(D0, reinterpret_cast<u64>(&check_fcmp));
            budget_out();
            a.blr(D0);
            if (cache_check && held) {
                a.mov(0, CPU);
                a.mov_imm(1, held);
                a.mov_imm(2, cia_now);
                a.add_imm(3, SP, 16);
                a.mov_imm(D0, reinterpret_cast<u64>(&check_fcmp_cache));
                a.blr(D0);
            }
            budget_in();
            a.ldr_off(30, SP, 0, 8);
            a.add_imm(SP, SP, 304);
            vforget();
            d1_vbase = false;
        }
        return result::done;
    }
    return result::end_before;
}

compiler::result compiler::emit_vmx(u32 op, std::string_view name, op_id id, u32 index) {
    const bool v128 = vmx128(id);
    const std::string_view base = v128 ? name.substr(0, name.size() - 3) : name; // for its letters, after an id matched
    const op_id bid = vmx_base(id);
    const u32 d = v128 ? (((op >> 21) & 31) | (((op >> 2) & 3) << 5)) : ((op >> 21) & 31);
    const u32 va = v128 ? (((op >> 16) & 31) | (((op >> 5) & 1) << 5) | (((op >> 10) & 1) << 6)) : ((op >> 16) & 31);
    const u32 vb = v128 ? (((op >> 11) & 31) | ((op & 3) << 5)) : ((op >> 11) & 31);
    const u32 ra = f_ra(op), rb = f_rb(op);
    // The effective address (rA|0) + rB, aligned down to its quadword, into T1 (the window offset).
    const auto quad_address = [&] {
        access k{};
        k.size = 16;
        k.indexed = true;
        effective(op, k, false);
        a.and_imm(T1, T1, ~15ull);
    };
    // Loads (lvebx, lvehx and lvewx load the whole aligned quadword: Xenia's choice, as ppc_vmx.cpp).
    // lvewx128 too (the interpreter's lvx_ into a VMX128 register, as lvx128).
    if (bid == op_id::lvx || bid == op_id::lvxl || bid == op_id::lvewx || (!v128 && (id == op_id::lvebx || id == op_id::lvehx))) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        quad_address();
        note_site(index);
        a.ldr_q_reg(0, WIN, T1);
        a.rev32_16b(vdst(d), 0);
        return result::done;
    }
    if (bid == op_id::stvx || bid == op_id::stvxl) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        quad_address();
        a.rev32_16b(0, vsrc(d));
        note_site(index);
        a.str_q_reg(0, WIN, T1);
        return result::done;
    }
    // lvsl/lvsr: the permute control, bytes sh + i (or 16 - sh + i) in big-endian order.
    if (bid == op_id::lvsl || bid == op_id::lvsr) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        access k{};
        k.size = 16;
        k.indexed = true;
        effective(op, k);
        a.and_imm(T2, T0, 15);
        if (bid == op_id::lvsr) a.neg(T2, T2), a.add_imm(T2, T2, 16);
        // Bytes 0..15 as the register holds them: each word's bytes reversed.
        a.ldr_q_literal(0, 0x0405060700010203ull, 0x0c0d0e0f08090a0bull);
        a.dup_16b_w(1, T2);
        a.add_16b(vdst(d), 0, 1);
        return result::done;
    }
    // Element-wise integer ops (rule 2): one NEON op each. The bytes of a VR lie each word
    // reversed, which an element-wise op does not see. A saturating one also sets VSCR[SAT] where
    // any element saturated: the wrapping result beside it, compared, without a branch.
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
            vbase();
            vld(0, va);
            vld(1, vb);
            a.v3(o.enc, o.size, 2, 0, 1);
            vst(2, d);
            // A compare's record form (Rc, 0x400: the decoder names it alike): CR6 from the
            // result, 8 where every element is true, 2 where none is (record_cr6).
            if (o.enc == buffer::V_CMEQ || o.enc == buffer::V_CMHI || o.enc == buffer::V_CMGT) {
                if (op & 0x400) {
                    a.uminv_16b(3, 2);
                    a.fmov_w_s(T0, 3);
                    a.cmp_imm(T0, 0xff, false);
                    a.cset(T0, EQ, false);
                    a.umaxv_16b(3, 2);
                    a.fmov_w_s(T1, 3);
                    a.cmp_imm(T1, 0, false);
                    a.cset(T1, EQ, false);
                    a.lsl_imm(T0, T0, 3, false);
                    a.orr(T0, T0, T1, false, 0, 1);
                    a.str_off(T0, CPU, L.crf + 6, 1);
                }
            }
            if (o.wrap) {
                a.v3(o.wrap, o.size, 3, 0, 1);
                a.v3(buffer::V_CMEQ, o.size, 3, 2, 3);
                a.uminv_16b(3, 3);
                a.fmov_w_s(T0, 3);
                a.cmp_imm(T0, 0xff, false);
                a.cset(T0, NE, false);
                a.ldr_off(T1, CPU, L.vscr, 4);
                a.orr(T1, T1, T0, false);
                a.str_off(T1, CPU, L.vscr, 4);
            }
            return result::done;
        }
    }
    // mfvscr (ppc_vmx.cpp): the VSCR in vD's last word, the rest 0.
    if (id == op_id::mfvscr && L.vscr) {
        uses_vec = true;
        a.eor_16b(0, 0, 0);
        a.ldr_off(T0, CPU, L.vscr, 4);
        a.ins_s3(0, T0);
        vst(0, d);
        return result::done;
    }
    // mtvscr: NJ and SAT from vB's last word. Another NJ is another mode (ci::vec_off): on through a64_mode_stub, which
    // chooses the run state again.
    if (const u64 after = sf ? cia_now + 4 : ((cia_now + 4) & 0xffffffffull); id == op_id::mtvscr && L.vscr && native_modes() && !(keyed && after >> 31)) {
        uses_vec = true;
        vld(0, vb);
        a.umov_s3(T0, 0);
        a.mov_imm(T1, 1u << 16 | 1);
        a.and_(T0, T0, T1, false);
        a.ldr_off(T1, CPU, L.vscr, 4);
        a.str_off(T0, CPU, L.vscr, 4);
        a.eor(T1, T1, T0, false);
        const u32 same_nj = a.tbz(T1, 16);
        write_back();
        refund(index);
        a.ldr_off(T0, CPU, L.msr, 8);
        full_pc(T1, after);
        enter_mode();
        a.bind(same_nj, a.pos());
        return result::done;
    }
    if (bid == op_id::vand || bid == op_id::vandc || bid == op_id::vor || bid == op_id::vnor || bid == op_id::vxor) {
        uses_vec = true;
        const bool zero = bid == op_id::vxor && va == vb, flat = zero || (bid == op_id::vor && va == vb && vflat(va)); // (a move)
        const u32 x = zero ? 0 : vsrc(va), y = zero ? 0 : vsrc(vb), to = vdst(d);
        if (zero) a.movi_4s(to, 0, 0);
        else if (bid == op_id::vand) a.and_16b(to, x, y);
        else if (bid == op_id::vandc) a.bic_16b(to, x, y);
        else if (bid == op_id::vor) a.orr_16b(to, x, y);
        else if (bid == op_id::vxor) a.eor_16b(to, x, y);
        else a.orr_16b(0, x, y), a.not_16b(to, 0);
        if (flat) vset_flat(d);
        return result::done;
    }
    // vspltw: vB's word UIMM (Book I: the vA field; VMX128: bits 16-20) in every word.
    if (bid == op_id::vspltw) {
        uses_vec = true;
        const u32 element = ((op >> 16) & 31) % 4;
        const u32 y = vsrc(vb);
        const bool flat = vflat(vb);
        a.dup_4s_lane(vdst(d), y, element);
        if (flat) vset_flat(d);
        return result::done;
    }
    // vspltisw: SIMM (the same field, sign-extended) in every word.
    // Float compares (fcmp: each input flushed in non-Java mode; NaN compares false), with the
    // record form's CR6.
    if (bid == op_id::vcmpeqfp || bid == op_id::vcmpgefp || bid == op_id::vcmpgtfp) {
        uses_vec = true;
        flush_constants();
        for (u32 r = 0; r < 2; ++r) {
            const u32 from = r == 0 ? va : vb;
            vld(r, from);
            if (!vflat(from)) flush_lanes(r);
        }
        if (bid == op_id::vcmpeqfp) a.fcmeq_4s(2, 0, 1);
        else if (bid == op_id::vcmpgefp) a.fcmge_4s(2, 0, 1);
        else a.fcmgt_4s(2, 0, 1);
        vst(2, d);
        if (op & (v128 ? 0x40u : 0x400u)) { // the record form (VMX128's Rc is bit 6)
            a.uminv_16b(3, 2);
            a.fmov_w_s(T0, 3);
            a.cmp_imm(T0, 0xff, false);
            a.cset(T0, EQ, false);
            a.umaxv_16b(3, 2);
            a.fmov_w_s(T1, 3);
            a.cmp_imm(T1, 0, false);
            a.cset(T1, EQ, false);
            a.lsl_imm(T0, T0, 3, false);
            a.orr(T0, T0, T1, false, 0, 1);
            a.str_off(T0, CPU, L.crf + 6, 1);
        }
        return result::done;
    }
    // vcmpbfp (and vcmpbfp128): each word's bit 31 when vA > vB (not within), bit 30 when vA < -vB, a
    // NaN setting both (the interpreter's cmpbfp_), the inputs flushed as fcmp's; the record form's
    // CR6 bit 1 (EQ's place) when every word was within bounds. Native, not a call into C: Rise of
    // the Tomb Raider's culling ran it some 220,000 times a second through the interpreter.
    if (bid == op_id::vcmpbfp) {
        uses_vec = true;
        flush_constants();
        for (u32 r = 0; r < 2; ++r) {
            const u32 from = r == 0 ? va : vb;
            vld(r, from);
            if (!vflat(from)) flush_lanes(r);
        }
        a.fcmge_4s(2, 1, 0);    // a <= b
        a.fneg_4s(28, 1);       // -b
        a.fcmge_4s(3, 0, 28);   // a >= -b
        a.bic_16b(2, 31, 2);    // 0x80000000 where not a <= b
        a.mov_imm(T0, 0x40000000u);
        a.dup_4s_w(30, T0);
        a.bic_16b(3, 30, 3);    // 0x40000000 where not a >= -b
        a.orr_16b(2, 2, 3);
        vst(2, d);
        if (op & (v128 ? 0x40u : 0x400u)) {
            a.umaxv_16b(3, 2);
            a.fmov_w_s(T1, 3);
            a.cmp_imm(T1, 0, false);
            a.cset(T1, EQ, false);
            a.lsl_imm(T1, T1, 1, false);
            a.str_off(T1, CPU, L.crf + 6, 1);
        }
        return result::done;
    }
    // vsel: vA's bits where vC's are clear, vB's where set (a bsl with vC as the mask); vsel128's
    // mask is vD's old value.
    if (bid == op_id::vsel) {
        uses_vec = true;
        vld(2, v128 ? d : (op >> 6) & 31);
        const u32 x = vsrc(va), y = vsrc(vb);
        a.bsl_16b(2, y, x);
        vst(2, d);
        return result::done;
    }
    // vcmpequw128 (cmp_eq on words), its record form's CR6 by bit 6.
    if (id == op_id::vcmpequw128) {
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.v3(buffer::V_CMEQ, 2, 2, 0, 1);
        vst(2, d);
        if (op & 0x40) {
            a.uminv_16b(3, 2);
            a.fmov_w_s(T0, 3);
            a.cmp_imm(T0, 0xff, false);
            a.cset(T0, EQ, false);
            a.umaxv_16b(3, 2);
            a.fmov_w_s(T1, 3);
            a.cmp_imm(T1, 0, false);
            a.cset(T1, EQ, false);
            a.lsl_imm(T0, T0, 3, false);
            a.orr(T0, T0, T1, false, 0, 1);
            a.str_off(T0, CPU, L.crf + 6, 1);
        }
        return result::done;
    }
    // vsl/vsr: the whole register, as one big-endian 128-bit number, shifted left or right by vB's
    // byte 15's low three bits (shift_bits), in two general registers.
    if (!v128 && (id == op_id::vsl || id == op_id::vsr)) {
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.rev32_16b(0, 0);                 // bytes in element order
        a.fmov_x_d(T0, 0);
        a.rev64(T0, T0);                   // bytes 0-7: the high half
        a.umov_d1(T1, 0);
        a.rev64(T1, T1);                   // bytes 8-15: the low half
        a.umov_s3(T2, 1);                  // vB's word 3; its byte 15 is the word's low byte
        a.and_imm(T2, T2, 7, false);       // n
        a.mov_imm(T3, 64);
        a.sub(T3, T3, T2, false);          // 64 - n (64 where n is 0: a shift of 0 there, masked below)
        a.cmp_imm(T2, 0, false);
        if (id == op_id::vsl) {
            a.lsrv(T4, T1, T3);            // the low half's bits into the high
            a.csel(T4, ZR, T4, EQ);
            a.lslv(T0, T0, T2);
            a.orr(T0, T0, T4);
            a.lslv(T1, T1, T2);
        } else {
            a.lslv(T4, T0, T3);            // the high half's bits into the low
            a.csel(T4, ZR, T4, EQ);
            a.lsrv(T1, T1, T2);
            a.orr(T1, T1, T4);
            a.lsrv(T0, T0, T2);
        }
        a.rev64(T0, T0);
        a.rev64(T1, T1);
        a.fmov_d_x(2, T0);
        a.ins_d1(2, T1);
        a.rev32_16b(2, 2);
        vst(2, d);
        return result::done;
    }
    // vctsxs/vctuxs: floats times 2^UIMM to words, toward zero, saturating, NaN 0 (ctx). VSCR[SAT]
    // where an element saturated: judged on the input against the bounds scaled down (a result
    // of -2^31 is not saturated), signed: x >= 2^(31-s) or x < -2^(31-s); unsigned: x >= 2^(32-s)
    // or x <= -2^-s. NaN compares false. A denormal input truncates to 0 either way.
    // vcfpsxws128 and vcfpuxws128 are the same (ppc_vmx.cpp's ctx, UIMM in the same bits).
    if (((!v128 && (id == op_id::vctsxs || id == op_id::vctuxs)) || id == op_id::vcfpsxws128 || id == op_id::vcfpuxws128) && L.vscr) {
        const bool sign = id == op_id::vctsxs || id == op_id::vcfpsxws128;
        const u32 s = (op >> 16) & 31;
        uses_vec = true;
        vld(0, vb);
        a.fcvtz_4s(1, 0, sign, s);
        vst(1, d);
        const auto pow2 = [](i32 e) { return static_cast<u32>(127 + e) << 23; };
        a.mov_imm(T0, pow2(sign ? 31 - static_cast<i32>(s) : 32 - static_cast<i32>(s)));
        a.dup_4s_w(2, T0);
        a.fcmge_4s(2, 0, 2); // x >= the upper bound
        a.mov_imm(T0, (sign ? pow2(31 - static_cast<i32>(s)) : pow2(-static_cast<i32>(s))) | 0x80000000u);
        a.dup_4s_w(3, T0);
        if (sign) a.fcmgt_4s(3, 3, 0); // x < -2^(31-s)
        else a.fcmge_4s(3, 3, 0);      // x <= -2^-s
        a.orr_16b(2, 2, 3);
        a.umaxv_16b(2, 2);
        a.fmov_w_s(T0, 2);
        a.cmp_imm(T0, 0, false);
        a.cset(T0, NE, false);
        a.ldr_off(T1, CPU, L.vscr, 4);
        a.orr(T1, T1, T0, false);
        a.str_off(T1, CPU, L.vscr, 4);
        return result::done;
    }
    // vcfsx/vcfux, and VMX128's vcsxwfp128/vcuxwfp128 (VX128_3: UIMM in the same bits): words to
    // floats scaled by 2^-UIMM (cfx: no result is denormal, so one rounding is the C code's two).
    if ((!v128 && (id == op_id::vcfsx || id == op_id::vcfux)) || id == op_id::vcsxwfp128 || id == op_id::vcuxwfp128) {
        uses_vec = true;
        vld(0, vb);
        vmx_nearest_begin();
        a.cvtf_4s(1, 0, id == op_id::vcfsx || id == op_id::vcsxwfp128, (op >> 16) & 31);
        vmx_nearest_end();
        vst(1, d);
        vset_flat(d);
        return result::done;
    }
    // Element-order ops (rule 2). A VR's halfword element i is NEON lane i ^ 1 and byte element i
    // lane i ^ 3 (each word's bytes reversed): rev32 turns the storage into element order and back.
    if (!v128) {
        if (id == op_id::vupkhsh || id == op_id::vupklsh || id == op_id::vupkhsb || id == op_id::vupklsb) {
            uses_vec = true;
            vbase();
            vld(0, vb);
            const bool low = name[4] == 'l', bytes = name.back() == 'b';
            if (bytes) {
                a.rev32_16b(0, 0);
                if (low) a.sxtl2_8h(1, 0);
                else a.sxtl_8h(1, 0);
                a.rev32_8h(1, 1);
            } else {
                a.rev32_8h(0, 0);
                if (low) a.sxtl2_4s(1, 0);
                else a.sxtl_4s(1, 0);
            }
            vst(1, d);
            return result::done;
        }
        if (id == op_id::vpkuwum || id == op_id::vpkuhum) {
            uses_vec = true;
            vbase();
            vld(0, va);
            vld(1, vb);
            if (id == op_id::vpkuwum) {
                a.xtn_4h(2, 0);
                a.xtn2_8h(2, 1);
                a.rev32_8h(2, 2);
            } else {
                a.rev32_8h(0, 0);
                a.rev32_8h(1, 1);
                a.xtn_8b(2, 0);
                a.xtn2_16b(2, 1);
                a.rev32_16b(2, 2);
            }
            vst(2, d);
            return result::done;
        }
        if (id == op_id::vsplth || id == op_id::vspltb) {
            uses_vec = true;
            vbase();
            vld(0, vb);
            const u32 element = (op >> 16) & 31;
            if (id == op_id::vsplth) a.dup_8h_lane(1, 0, (element & 7) ^ 1);
            else a.dup_16b_lane(1, 0, (element & 15) ^ 3);
            vst(1, d);
            return result::done;
        }
        if (id == op_id::vspltish || id == op_id::vspltisb) {
            uses_vec = true;
            vbase();
            const i32 imm = static_cast<i32>(((op >> 16) & 31) << 27) >> 27;
            a.mov_imm(T0, static_cast<u64>(static_cast<i64>(imm)));
            if (id == op_id::vspltish) a.dup_8h_w(0, T0);
            else a.dup_16b_w(0, T0);
            vst(0, d);
            return result::done;
        }
    }
    // vupkhsb128/vupklsb128: vA 0 the byte unpacks, 0x60 the halfword ones (ppc_vmx.cpp's
    // unpack128); any other vA the machine's (it stops there). Thread 4's in Dishonored's cell, ~29
    // million calls into C a run before.
    if (v128 && (bid == op_id::vupkhsb || bid == op_id::vupklsb) && (va == 0 || va == 0x60)) {
        uses_vec = true;
        vld(0, vb);
        const bool low = bid == op_id::vupklsb;
        if (va == 0) {
            a.rev32_16b(0, 0);
            if (low) a.sxtl2_8h(1, 0);
            else a.sxtl_8h(1, 0);
            a.rev32_8h(1, 1);
        } else {
            a.rev32_8h(0, 0);
            if (low) a.sxtl2_4s(1, 0);
            else a.sxtl_4s(1, 0);
        }
        vst(1, d);
        return result::done;
    }
    // vpkshus (and vpkshus128): signed halfwords to unsigned bytes, saturating, vA's then vB's (as
    // vpkuhum's element order). VSCR[SAT] where a halfword lay outside 0-255: its byte widened back
    // differs.
    if (bid == op_id::vpkshus && L.vscr) {
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.rev32_8h(0, 0);
        a.rev32_8h(1, 1);
        a.sqxtun_8b(2, 0);
        a.sqxtun2_16b(2, 1);
        a.uxtl_8h(3, 2);
        a.uxtl2_8h(4, 2);
        a.cmeq_8h(3, 3, 0);
        a.cmeq_8h(4, 4, 1);
        a.and_16b(3, 3, 4);
        a.uminv_16b(3, 3);
        a.fmov_w_s(T0, 3);
        a.cmp_imm(T0, 0xff, false);
        a.cset(T0, NE, false);
        a.ldr_off(T1, CPU, L.vscr, 4);
        a.orr(T1, T1, T0, false);
        a.str_off(T1, CPU, L.vscr, 4);
        a.rev32_16b(2, 2);
        vst(2, d);
        return result::done;
    }
    // Byte and halfword shifts by each element of vB modulo the element's bits (its low three or
    // four bits), negated for the right shifts: each lane against its own (the two registers'
    // lanes in the same order, so the storage order does not matter).
    if (!v128 && (id == op_id::vslb || id == op_id::vsrb || id == op_id::vsrab || id == op_id::vslh || id == op_id::vsrh ||
                  id == op_id::vsrah)) {
        const bool half = id == op_id::vslh || id == op_id::vsrh || id == op_id::vsrah;
        const bool left = id == op_id::vslb || id == op_id::vslh, arithmetic = id == op_id::vsrab || id == op_id::vsrah;
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.movz(T0, half ? 15 : 7, 0, false);
        if (half) a.dup_8h_w(2, T0);
        else a.dup_16b_w(2, T0);
        a.and_16b(1, 1, 2);
        if (!left) {
            if (half) a.neg_8h(1, 1);
            else a.neg_16b(1, 1);
        }
        if (half) {
            if (arithmetic) a.sshl_8h(0, 0, 1);
            else a.ushl_8h(0, 0, 1);
        } else {
            if (arithmetic) a.sshl_16b(0, 0, 1);
            else a.ushl_16b(0, 0, 1);
        }
        vst(0, d);
        return result::done;
    }
    if (bid == op_id::vspltisw) {
        uses_vec = true;
        const i32 imm = static_cast<i32>(((op >> 16) & 31) << 27) >> 27;
        if (imm >= 0) a.movi_4s(vdst(d), static_cast<u32>(imm), 0);
        else a.movi_4s(0, static_cast<u32>(~imm), 0), a.not_16b(vdst(d), 0);
        if (imm <= 0) vset_flat(d); // (zeros, or NaNs; 1 to 15 are denormals)
        return result::done;
    }
    // Floating point (ppc_vmx.cpp's fp2/fp3 and the dot products), in non-Java mode: a denormal
    // input or result a zero of its sign (VSCR[NJ] is part of the VEC context's condition, so
    // native code always flushes). The flush is lane masks, not the host's FZ mode, so where a
    // result is tiny is decided after rounding, as the C code decides it (and an FPCR write pair costs an M4 16 ns, a flush
    // under one: only a long loop would win by it). The multiply-adds round the product to single, flushed as any result
    // is, before adding.
    {
        enum { none, ADD, SUB, MUL, MADD, NMSUB, MSUM3, MSUM4, RECIP, RSQRT } k = none;
        // The operands: x, y, z for madd(x, y, z) = x * y + z.
        u32 x = va, y = vb, z = vb;
        const u32 vc = (op >> 6) & 31;
        if (bid == op_id::vaddfp) k = ADD;
        else if (bid == op_id::vsubfp) k = SUB;
        else if (id == op_id::vmulfp128) k = MUL;
        else if (id == op_id::vmaddfp) k = MADD, x = va, y = vc, z = vb;
        else if (id == op_id::vnmsubfp) k = NMSUB, x = va, y = vc, z = vb;
        else if (id == op_id::vmaddfp128) k = MADD, x = va, y = vb, z = d;
        else if (id == op_id::vmaddcfp128) k = MADD, x = va, y = d, z = vb;
        else if (id == op_id::vnmsubfp128) k = NMSUB, x = va, y = vb, z = d;
        else if (id == op_id::vmsum3fp128) k = MSUM3;
        else if (id == op_id::vmsum4fp128) k = MSUM4;
        // The estimates are the host's exact functions here (ppc_vmx.cpp): 1/x and 1/sqrt(x).
        else if (bid == op_id::vrefp) k = RECIP, x = vb, y = vb;
        else if (bid == op_id::vrsqrtefp) k = RSQRT, x = vb, y = vb;
        if (k != none) {
            uses_vec = true;
            vbase();
            flush_constants();
            // An operand: where it is held, or in v(q), flushed, where it may need it.
            const auto operand = [&](u32 q, u32 from) -> u32 {
                const u32 held = vsrc(from);
                if (vflat(from)) return held;
                a.orr_16b(q, held, held);
                flush_lanes(q);
                return q;
            };
            const u32 p = operand(0, x), m = y == x ? p : operand(1, y);
            vmx_nearest_begin();
            if (k == RECIP || k == RSQRT) {
                if (k == RSQRT) a.fsqrt_4s(0, p);
                a.fmov_4s_one(2);
                a.fdiv_4s(2, 2, k == RSQRT ? 0 : p);
            } else if (k == ADD) a.fadd_4s(2, p, m);
            else if (k == SUB) a.fsub_4s(2, p, m);
            else if (k == MUL) a.fmul_4s(2, p, m);
            else if (k == MADD || k == NMSUB) {
                const u32 add = operand(3, z);
                a.fmul_4s(2, p, m);
                flush_lanes(2);
                if (k == MADD) a.fadd_4s(2, 2, add);
                else a.fneg_4s(3, add), a.fadd_4s(2, 2, 3), a.fneg_4s(2, 2);
            } else {
                // Each product flushed, a three-term sum's fourth +0; (p0 + p1) + (p2 + p3) splatted.
                a.fmul_4s(2, p, m);
                flush_lanes(2);
                if (k == MSUM3) a.ins_s3(2, ZR);
                a.faddp_4s(2, 2, 2);
                a.faddp_4s(2, 2, 2);
                a.dup_4s_lane(2, 2, 0);
            }
            vmx_nearest_end();
            flush_lanes(2);
            vst(2, d);
            vset_flat(d);
            return result::done;
        }
    }
    // vexptefp and vlogefp (and their VMX128 forms): ppc_vmx.cpp's estimate_exp2 and estimate_log2,
    // operation for operation (rule 2, and rule 7's lockstep): the inputs flushed as fp1's, the
    // polynomials' multiply-adds fused (fmla), the special lanes chosen by masks, the result
    // flushed. Scratch v0-v8.
    if (bid == op_id::vexptefp || bid == op_id::vlogefp) {
        uses_vec = true;
        const auto splat = [&](u32 v, u32 value) {
            a.mov_imm(T0, value);
            a.dup_4s_w(v, T0);
        };
        // Horner's steps from v(q) with t in v(t), each coefficient splatted into v(c): q = q*t + c.
        const auto horner = [&](u32 q, u32 t, u32 c, std::initializer_list<u32> coefficients) {
            for (u32 k : coefficients) {
                splat(c, k);
                a.fmla_4s(c, q, t);
                std::swap(q, c);
            }
            return q;
        };
        const auto fbits = [](float f) { return std::bit_cast<u32>(f); };
        flush_constants();
        vld(0, vb);
        if (!vflat(vb)) flush_lanes(0);
        vmx_nearest_begin();
        u32 r;
        if (bid == op_id::vexptefp) {
            splat(6, fbits(0.5f));
            a.fadd_4s(1, 0, 6);
            a.frintm_4s(1, 1); // n
            a.fsub_4s(2, 0, 1); // f
            splat(3, fbits(1.535336188319500E-4f));
            const u32 q = horner(3, 2, 4, {fbits(1.339887440266574E-3f), fbits(9.618437357674640E-3f), fbits(5.550332471162809E-2f),
                                           fbits(2.402264791363012E-1f), fbits(6.931472028550421E-1f), fbits(1.0f)});
            a.fcvtzs_4s(1, 1);
            a.shl_4s(1, 1, 23);
            a.add_4s(q, q, 1); // p's exponent plus n
            splat(5, fbits(128.0f));
            a.fcmge_4s(5, 0, 5);
            splat(6, 0x7f800000u);
            a.bsl_16b(5, 6, q); // x >= 128: +inf
            splat(6, fbits(-126.0f));
            a.fcmgt_4s(6, 6, 0);
            a.bic_16b(5, 5, 6); // x < -126: +0
            r = 5;
        } else {
            a.ushr_4s(1, 0, 23);
            splat(7, 0xff);
            a.and_16b(1, 1, 7);
            splat(7, 127);
            a.sub_4s(1, 1, 7); // e
            splat(7, 0x007fffffu);
            a.and_16b(2, 0, 7);
            splat(7, 0x3f800000u);
            a.orr_16b(2, 2, 7); // the mantissa in [1, 2)
            splat(7, 0x3fb504f3u);
            a.fcmgt_4s(3, 2, 7); // above sqrt(2): halved, e + 1
            splat(7, 0x00800000u);
            a.and_16b(4, 3, 7);
            a.sub_4s(2, 2, 4);
            a.sub_4s(1, 1, 3);
            a.scvtf_4s(1, 1);
            splat(7, fbits(1.0f));
            a.fsub_4s(3, 2, 7); // t
            a.fmul_4s(4, 3, 3); // z
            splat(5, fbits(7.0376836292E-2f));
            const u32 q = horner(5, 3, 6, {fbits(-1.1514610310E-1f), fbits(1.1676998740E-1f), fbits(-1.2420140846E-1f), fbits(1.4249322787E-1f),
                                           fbits(-1.6668057665E-1f), fbits(2.0000714765E-1f), fbits(-2.4999993993E-1f),
                                           fbits(3.3333331174E-1f)});
            a.fmul_4s(q, 4, q); // z * q
            a.fmul_4s(q, 3, q); // y = t * (z * q)
            splat(7, fbits(-0.5f));
            a.fmla_4s(q, 4, 7); // y + z * -0.5
            splat(7, fbits(0.44269504088896340736f));
            a.fmul_4s(8, q, 7); // w = y * LOG2EA
            a.fmla_4s(8, 3, 7); // w + t * LOG2EA
            a.fadd_4s(8, 8, q);
            a.fadd_4s(8, 8, 3);
            a.fadd_4s(8, 8, 1); // + e
            splat(6, 0x7f800000u);
            a.fcmeq_4s(5, 0, 6);
            a.bsl_16b(5, 6, 8); // +inf: +inf
            a.movi_4s(7, 0, 0);
            a.fcmeq_4s(6, 0, 7);
            splat(4, 0xff800000u);
            a.bsl_16b(6, 4, 5); // a zero: -inf
            a.fcmgt_4s(5, 7, 0);
            splat(4, 0x7fc00000u);
            a.bsl_16b(5, 4, 6); // below zero: the default NaN
            r = 5;
        }
        // A NaN: itself, quieted.
        a.fcmeq_4s(6, 0, 0);
        splat(7, 0x00400000u);
        a.orr_16b(7, 0, 7);
        a.bsl_16b(6, r, 7);
        vmx_nearest_end();
        flush_lanes(6);
        vst(6, d);
        vset_flat(d);
        return result::done;
    }
    // lvlx/lvrx: the quadword's bytes from the address on, at the left (lvlx), or those before it,
    // at the right (lvrx); zeros elsewhere. A tbl of the quadword as it lies (big-endian order)
    // with indices i + sh (lvlx) or i + sh - 16 (lvrx): those out of range give the zeros.
    if (bid == op_id::lvlx || bid == op_id::lvlxl || bid == op_id::lvrx || bid == op_id::lvrxl) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        access k{};
        k.size = 16;
        k.indexed = true;
        effective(op, k);
        a.and_imm(T2, T0, 15);
        if (base[2] == 'r') a.sub_imm(T2, T2, 16);
        a.and_imm(T1, T1, ~15ull);
        note_site(index);
        a.ldr_q_reg(0, WIN, T1);
        a.ldr_q_literal(1, 0x0405060700010203ull, 0x0c0d0e0f08090a0bull); // each word's bytes the other way round, as a register holds them
        a.dup_16b_w(2, T2);
        a.add_16b(1, 1, 2);
        a.tbl_16b(vdst(d), 0, 1);
        return result::done;
    }
    // vmrghh/vmrglh/vmrghb/vmrglb: zip1 or zip2 in element order (rev32 there and back).
    if (bid == op_id::vmrghh || bid == op_id::vmrglh || bid == op_id::vmrghb || bid == op_id::vmrglb) {
        uses_vec = true;
        const bool bytes = base.back() == 'b';
        const auto order = [&](u32 r) {
            if (bytes) a.rev32_16b(r, r);
            else a.rev32_8h(r, r);
        };
        vld(0, va);
        vld(1, vb);
        order(0);
        order(1);
        a.v3(base[4] == 'h' ? buffer::V_ZIP1 : buffer::V_ZIP2, bytes ? 0 : 1, 2, 0, 1);
        order(2);
        vst(2, d);
        return result::done;
    }
    // vrlh/vrlb: each element rotated left by its vB element's low bits (n): x << n | x >> (w - n),
    // element-wise (the lanes' order is no matter): ushl by n and by n - w.
    if (bid == op_id::vrlh || bid == op_id::vrlb) {
        uses_vec = true;
        const bool bytes = bid == op_id::vrlb;
        const u32 size = bytes ? 0 : 1, w = bytes ? 8 : 16;
        vld(0, va);
        vld(1, vb);
        a.movz(T0, w - 1, 0, false);
        if (bytes) a.dup_16b_w(2, T0);
        else a.dup_8h_w(2, T0);
        a.and_16b(1, 1, 2);
        a.v3(buffer::V_USHL, size, 3, 0, 1);
        a.movz(T0, w, 0, false);
        if (bytes) a.dup_16b_w(2, T0);
        else a.dup_8h_w(2, T0);
        a.v3(buffer::V_SUB, size, 1, 1, 2);
        a.v3(buffer::V_USHL, size, 4, 0, 1);
        a.orr_16b(3, 3, 4);
        vst(3, d);
        return result::done;
    }
    // Word-lane integer ops: a register's lane i is its word i, so these are NEON's .4s forms.
    if (bid == op_id::vadduwm || bid == op_id::vmaxuw || bid == op_id::vminuw || bid == op_id::vmaxsw || bid == op_id::vminsw ||
        bid == op_id::vslw || bid == op_id::vsrw || bid == op_id::vsraw || bid == op_id::vmrghw || bid == op_id::vmrglw) {
        uses_vec = true;
        if (bid == op_id::vmrghw || bid == op_id::vmrglw) {
            const u32 x = vsrc(va), y = vsrc(vb);
            const bool flat = vflat(va) && vflat(vb);
            if (bid == op_id::vmrghw) a.zip1_4s(vdst(d), x, y);
            else a.zip2_4s(vdst(d), x, y);
            if (flat) vset_flat(d);
            return result::done;
        }
        vld(0, va);
        vld(1, vb);
        if (bid == op_id::vadduwm) a.add_4s(0, 0, 1);
        else if (bid == op_id::vmaxuw) a.umax_4s(0, 0, 1);
        else if (bid == op_id::vminuw) a.umin_4s(0, 0, 1);
        else if (bid == op_id::vmaxsw) a.smax_4s(0, 0, 1);
        else if (bid == op_id::vminsw) a.smin_4s(0, 0, 1);
        else {
            // By each word of vB modulo 32: its low five bits, negated for the right shifts.
            a.movz(T0, 31, 0, false);
            a.dup_4s_w(2, T0);
            a.and_16b(1, 1, 2);
            if (bid != op_id::vslw) a.neg_4s(1, 1);
            if (bid == op_id::vsraw) a.sshl_4s(0, 0, 1);
            else a.ushl_4s(0, 0, 1);
        }
        vst(0, d);
        return result::done;
    }
    // vpermwi128: word i of vD is word (PERM >> (6 - 2i)) & 3 of vB, PERM's low five bits in 16-20,
    // its high three in 6-8: a tbl with constant indices.
    if (id == op_id::vpermwi128) {
        uses_vec = true;
        const u32 perm = ((op >> 16) & 31) | (((op >> 6) & 7) << 5);
        const bool flat = vflat(vb);
        if (!no_flat()) { // a splat, a rotation, or the words that move one by one
            const auto word = [&](u32 i) { return (perm >> (6 - 2 * i)) & 3; };
            const u32 y = vsrc(vb);
            if (word(0) == word(1) && word(0) == word(2) && word(0) == word(3)) a.dup_4s_lane(vdst(d), y, word(0));
            else if (word(1) == ((word(0) + 1) & 3) && word(2) == ((word(0) + 2) & 3) && word(3) == ((word(0) + 3) & 3)) a.ext_16b(vdst(d), y, y, 4 * word(0));
            else {
                a.orr_16b(2, y, y);
                for (u32 i = 0; i < 4; ++i)
                    if (word(i) != i) a.ins_s_lane(2, i, y, word(i));
                vst(2, d);
            }
            if (flat) vset_flat(d);
            return result::done;
        }
        u64 half[2] = {0, 0};
        for (u32 i = 0; i < 4; ++i) {
            const u32 w = (perm >> (6 - 2 * i)) & 3;
            for (u32 k = 0; k < 4; ++k) half[i / 2] |= static_cast<u64>(4 * w + k) << (8 * (4 * (i % 2) + k));
        }
        vld(0, vb);
        a.mov_imm(T0, half[0]);
        a.mov_imm(T1, half[1]);
        a.fmov_d_x(1, T0);
        a.ins_d1(1, T1);
        a.tbl_16b(0, 0, 1);
        vst(0, d);
        return result::done;
    }
    // vperm: byte i of vD is byte (vC's byte i & 31) of vA then vB, big-endian: a two-register tbl
    // of the big-endian bytes. vperm128 (VX128_2): the same, vC in bits 6-8 (v0-v7).
    if (bid == op_id::vperm) {
        uses_vec = true;
        const u32 vc = v128 ? (op >> 6) & 7 : (op >> 6) & 31;
        // A register holds its bytes each word the other way round: byte i at i ^ 3, the control's as the operands' and the
        // result's. So the control's bytes as they lie, each index ^ 3, no operand turned.
        vld(0, va);
        vld(1, vb);
        const u32 control = vsrc(vc);
        a.movi_16b(3, 31);
        a.and_16b(2, control, 3);
        a.movi_16b(3, 3);
        a.eor_16b(2, 2, 3);
        a.tbl2_16b(vdst(d), 0, 2);
        return result::done;
    }
    // vslo/vsro: vA shifted by whole octets, (vB's byte 15 >> 3) & 15 of them, zeros in: a tbl of the
    // big-endian bytes with indices i + n or i - n (those out of range the zeros).
    if (bid == op_id::vslo || bid == op_id::vsro) {
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.umov_s3(T2, 1);
        a.ubfm(T2, T2, 3, 6, false);
        if (bid == op_id::vsro) a.neg(T2, T2, false);
        a.rev32_16b(0, 0);
        a.mov_imm(T3, 0x0706050403020100ull);
        a.mov_imm(T4, 0x0f0e0d0c0b0a0908ull);
        a.fmov_d_x(1, T3);
        a.ins_d1(1, T4);
        a.dup_16b_w(2, T2);
        a.add_16b(1, 1, 2);
        a.tbl_16b(0, 0, 1);
        a.rev32_16b(0, 0);
        vst(0, d);
        return result::done;
    }
    // stvewx: the word of vS the address names, at the address aligned to 4. Where the cache holds
    // vS, from its register (word i of 4 is its d half i >> 1, shifted by 32 where i is odd): a
    // dirty vS is not stored first. Else from its home.
    if (bid == op_id::stvewx) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        use(USE_VKEY + d, false);
        const u32 h = vr_host[d] != 0xff ? vhold(d, true) : 0xff;
        if (h == 0xff) vbase();
        access k{};
        k.size = 4;
        k.indexed = true;
        effective(op, k);
        a.and_imm(T1, T1, ~3ull);
        if (h != 0xff) {
            a.fmov_x_d(T2, h);
            a.umov_d1(T3, h);
            a.tst_imm(T0, 8);
            a.csel(T2, T3, T2, NE);
            a.and_imm(T3, T0, 4);
            a.lsl_imm(T3, T3, 3); // 32 for the half's upper word
            a.lsrv(T2, T2, T3);
        } else {
            a.ubfm(T2, T0, 2, 3, false); // (ea >> 2) & 3
            add_const(T3, D1, vreg(d));
            a.ldr_w_scaled(T2, T3, T2);
        }
        a.rev32(T2, T2);
        note_site(index);
        a.str_reg(T2, WIN, T1, 4);
        return result::done;
    }
    // stvlx/stvrx (ppc_vmx.cpp): vS's bytes from its start to the end of the address's quadword
    // (stvlx), or its last sh bytes (sh = ea & 15; none where 0) from the quadword's start (stvrx):
    // as stores of 16, 8, 4, 2 and 1 bytes by the count's bits, never a byte outside them (no
    // read-modify-write of another thread's bytes). All in one quadword: the first store faults
    // where any would.
    if (bid == op_id::stvlx || bid == op_id::stvlxl || bid == op_id::stvrx || bid == op_id::stvrxl) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        access k{};
        k.size = 16;
        k.indexed = true;
        effective(op, k);
        const u32 from = vsrc(d);
        a.and_imm(T2, T0, 15);
        a.rev32_16b(0, from); // its bytes in order
        std::vector<u32> done;
        if (base[3] == 'r') {
            // The last sh bytes to the aligned address: a tbl by i + 16 - sh brings them to the front. An aligned address: none.
            done.push_back(a.cbz(T2, 0, false));
            a.and_imm(T1, T1, ~15ull);
            a.ldr_q_literal(1, 0x1716151413121110ull, 0x1f1e1d1c1b1a1918ull);
            a.dup_16b_w(2, T2);
            a.v3(buffer::V_SUB, 0, 1, 1, 2);
            a.tbl_16b(0, 0, 1);
            a.add(T1, WIN, T1);
        } else {
            // The first 16 - sh to the address; an aligned one: the whole register.
            a.add(T1, WIN, T1);
            const u32 part = a.cbnz(T2, 0, false);
            note_site(index);
            a.str_q(0, T1, 0);
            done.push_back(a.b());
            a.bind(part, a.pos());
            a.neg(T2, T2, false); // (its low four bits, all that is looked at)
        }
        a.fmov_x_d(T3, 0);
        a.umov_d1(T4, 0);
        for (u32 size : {8u, 4u, 2u, 1u}) {
            const u32 skip = a.tbz(T2, static_cast<u32>(std::countr_zero(size)));
            note_site(index);
            a.str_off(T3, T1, 0, size);
            if (size > 1) {
                a.add_imm(T1, T1, size);
                if (size == 8) a.mov(T3, T4);
                else a.lsr_imm(T3, T3, 8 * size);
            }
            a.bind(skip, a.pos());
        }
        for (u32 at : done) a.bind(at, a.pos());
        return result::done;
    }
    // vpkuwus and vpkuhus (and their 128 forms): unsigned words to halfwords, or halfwords to bytes,
    // with unsigned saturation, vA's then vB's (the interpreter's pack<.., true>); VSCR[SAT] where a
    // narrowed value widened back differs from its element. Native, not calls into C (Rise of the
    // Tomb Raider: some 3,000 a second between them).
    if (bid == op_id::vpkuwus || bid == op_id::vpkuhus) {
        if (!L.vscr) return result::end_before;
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        if (bid == op_id::vpkuwus) {
            a.uqxtn_4h(2, 0);
            a.uqxtn2_8h(2, 1);
            a.uxtl_4s(3, 2);
            a.uxtl2_4s(4, 2);
            a.v3(buffer::V_CMEQ, 2, 3, 3, 0);
            a.v3(buffer::V_CMEQ, 2, 4, 4, 1);
        } else {
            a.rev32_8h(0, 0);
            a.rev32_8h(1, 1);
            a.uqxtn_8b(2, 0);
            a.uqxtn2_16b(2, 1);
            a.uxtl_8h(3, 2);
            a.uxtl2_8h(4, 2);
            a.cmeq_8h(3, 3, 0);
            a.cmeq_8h(4, 4, 1);
        }
        a.and_16b(3, 3, 4);
        a.uminv_16b(3, 3);
        a.fmov_w_s(T0, 3);
        a.cmp_imm(T0, 0xff, false);
        a.cset(T0, NE, false);
        a.ldr_off(T1, CPU, L.vscr, 4);
        a.orr(T1, T1, T0, false);
        a.str_off(T1, CPU, L.vscr, 4);
        if (bid == op_id::vpkuwus) a.rev32_8h(2, 2);
        else a.rev32_16b(2, 2);
        vst(2, d);
        return result::done;
    }
    // vpkswss: words to halfwords with signed saturation, vA's then vB's (element i at lane i ^ 1);
    // VSCR[SAT] where any narrowed value differs from its word.
    if (bid == op_id::vpkswss) {
        if (!L.vscr) return result::end_before;
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.sqxtn_4h(2, 0);
        a.sqxtn2_8h(2, 1);
        a.sxtl_4s(3, 2);
        a.sxtl2_4s(4, 2);
        a.v3(buffer::V_CMEQ, 2, 3, 3, 0);
        a.v3(buffer::V_CMEQ, 2, 4, 4, 1);
        a.and_16b(3, 3, 4);
        a.uminv_16b(3, 3);
        a.fmov_w_s(T0, 3);
        a.cmp_imm(T0, 0xff, false);
        a.cset(T0, NE, false);
        a.ldr_off(T1, CPU, L.vscr, 4);
        a.orr(T1, T1, T0, false);
        a.str_off(T1, CPU, L.vscr, 4);
        a.rev32_8h(2, 2);
        vst(2, d);
        return result::done;
    }
    // stvebx: the byte of vS the address names (element b at byte b ^ 3, as the words lie), at the address. Where the cache
    // holds vS, from its register (lane L = b ^ 3 of 16 is its d half L >> 3, shifted by 8 * (L & 7)), as stvehx. Just Cause 2
    // left native code for it ~430,000 times a second (its loop at 82ccf3d4).
    if (id == op_id::stvebx) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        use(USE_VKEY + d, false);
        const u32 h = vr_host[d] != 0xff ? vhold(d, true) : 0xff;
        if (h == 0xff) vbase();
        access k{};
        k.size = 1;
        k.indexed = true;
        effective(op, k);
        if (h != 0xff) {
            a.fmov_x_d(T2, h);
            a.umov_d1(T3, h);
            a.tst_imm(T0, 8);
            a.csel(T2, T3, T2, NE);
            a.ubfm(T3, T0, 0, 2, false); // ea & 7
            a.eor_imm(T3, T3, 3, false);
            a.lsl_imm(T3, T3, 3, false);
            a.lsrv(T2, T2, T3);
        } else {
            a.ubfm(T2, T0, 0, 3, false); // ea & 15
            a.eor_imm(T2, T2, 3, false);
            add_const(T3, D1, vreg(d));
            a.ldr_reg(T2, T3, T2, 1);
        }
        note_site(index);
        a.str_reg(T2, WIN, T1, 1);
        return result::done;
    }
    // stvehx: the halfword of vS the address names (element h at lane h ^ 1, as the words lie), at
    // the address aligned to 2. Where the cache holds vS, from its register (lane L = h ^ 1 of 8 is
    // its d half L >> 2, shifted by 16 * (L & 3)), as stvewx.
    if (id == op_id::stvehx) {
        if (!room({ra, rb})) return result::end_before;
        uses_vec = true;
        use(USE_VKEY + d, false);
        const u32 h = vr_host[d] != 0xff ? vhold(d, true) : 0xff;
        if (h == 0xff) vbase();
        access k{};
        k.size = 2;
        k.indexed = true;
        effective(op, k);
        a.and_imm(T1, T1, ~1ull);
        if (h != 0xff) {
            a.fmov_x_d(T2, h);
            a.umov_d1(T3, h);
            a.tst_imm(T0, 8);
            a.csel(T2, T3, T2, NE);
            a.ubfm(T3, T0, 1, 2, false); // (ea >> 1) & 3
            a.eor_imm(T3, T3, 1, false);
            a.lsl_imm(T3, T3, 4, false);
            a.lsrv(T2, T2, T3);
        } else {
            a.ubfm(T2, T0, 1, 3, false); // (ea >> 1) & 7
            a.eor_imm(T2, T2, 1, false);
            a.lsl_imm(T2, T2, 1, false);
            add_const(T3, D1, vreg(d));
            a.ldr_reg(T2, T3, T2, 2);
        }
        a.rev16(T2, T2);
        note_site(index);
        a.str_reg(T2, WIN, T1, 2);
        return result::done;
    }
    // vupkd3d128 (ppc_vmx.cpp's unpack_d3d), its Direct3D type in IMM's high three bits: D3DCOLOR,
    // NORMSHORT2/4 and FLOAT16_2/4 (the packed 10- and 20-bit formats are the interpreter's).
    if (id == op_id::vupkd3d128) {
        const u32 type = ((op >> 16) & 31) >> 2;
        if (type != 0 && type != 1 && type != 3 && type != 4 && type != 5) return d3d_call(op, type <= 6);
        uses_vec = true;
        vld(0, vb);
        // The two-field forms' words 2 and 3: 0 and 1.0f, under the fields (ext with [0, 1.0f]).
        const auto two_fields = [&](u32 r) {
            a.mov_imm(T0, 0x3f80000000000000ull);
            a.fmov_d_x(6, T0);
            a.ext_16b(r, r, 6, 8);
        };
        if (type == 0) {
            // D3DCOLOR: word 3's bytes (16-23, 8-15, 0-7, 24-31) each the low byte of a word, | 1.0f.
            a.mov_imm(T0, 0xFFFFFF0DFFFFFF0Eull);
            a.mov_imm(T1, 0xFFFFFF0FFFFFFF0Cull);
            a.fmov_d_x(1, T0);
            a.ins_d1(1, T1);
            a.tbl_16b(2, 0, 1);
            a.fmov_4s_one(3);
            a.orr_16b(3, 2, 3);
        } else if (type == 1 || type == 4) {
            // NORMSHORT: 3.0f's bits plus each halfword sign-extended (words 2 and 3's, high half
            // first); -32768 a quiet NaN.
            a.rev32_8h(1, 0);
            a.sxtl2_4s(1, 1);
            a.fmov_4s_imm(2, 0x08); // 3.0f
            a.add_4s(3, 1, 2);
            a.mov_imm(T0, 0xFFFF8000u);
            a.dup_4s_w(4, T0);
            a.v3(buffer::V_CMEQ, 2, 4, 1, 4);
            a.mov_imm(T0, 0x7fc00000u);
            a.dup_4s_w(5, T0);
            a.bsl_16b(4, 5, 3);
            if (type == 1) two_fields(4);
            a.orr_16b(3, 4, 4);
        } else {
            // FLOAT16 (from_half, in integers): m = (h & 0x7fff) << 13; a normal's m + (112 << 23),
            // an infinity's or NaN's that plus as much again, a denormal's (m + (113 << 23)) as a float
            // less 2^-14 (exact); the sign over it.
            a.rev32_8h(1, 0);
            a.uxtl2_4s(1, 1);       // h
            a.shl_4s(2, 1, 17);
            a.ushr_4s(2, 2, 4);     // m
            a.ushr_4s(3, 2, 23);    // the exponent field
            a.ushr_4s(4, 1, 15);
            a.shl_4s(4, 4, 31);     // the sign
            a.movi_4s(5, 0x38, 24); // 112 << 23
            a.add_4s(6, 2, 5);      // a normal's
            a.movi_4s(7, 31, 0);
            a.v3(buffer::V_CMEQ, 2, 7, 3, 7);
            a.and_16b(7, 7, 5);
            a.add_4s(6, 6, 7);      // an infinity's or NaN's
            a.movi_4s(7, 0x80, 16); // 1 << 23
            a.add_4s(1, 6, 7);
            a.add_4s(5, 5, 7);      // 2^-14
            a.fsub_4s(1, 1, 5);     // a denormal's
            a.cmeq0_4s(3, 3);
            a.bsl_16b(3, 1, 6);
            a.orr_16b(3, 3, 4);
            if (type == 3) two_fields(3);
        }
        vst(3, d);
        return result::done;
    }
    // vpkd3d128 (ppc_vmx.cpp's pack_d3d, place_d3d), its Direct3D type in IMM's high three bits,
    // its placement in IMM's low two (pack) and bits 6-7 (shift): D3DCOLOR, NORMSHORT2/4 and
    // FLOAT16_2/4 (the packed 10- and 20-bit formats, and pack 0, are the interpreter's).
    if (id == op_id::vpkd3d128) {
        const u32 imm = (op >> 16) & 31, type = imm >> 2, pack = imm & 3, shift = (op >> 6) & 3;
        if ((type != 0 && type != 1 && type != 3 && type != 4 && type != 5) || pack == 0) return d3d_call(op, type <= 6 && pack != 0);
        uses_vec = true;
        vld(0, vb);
        // The packed words into v2 (p: words 2 and 3, the rest 0).
        if (type == 3 || type == 5) {
            // FLOAT16 (to_half): fcvtn with the FPCR rounding toward zero (F16C's mode there); its
            // NaNs, overflows and denormals are to_half's. Halves (s0, s1, s2, s3) to lanes
            // (5, 4, 7, 6), or FLOAT16_2's two to (7, 6).
            a.mrs_fpcr(T0);
            a.orr_imm(T1, T0, 3ull << 22);
            a.msr_fpcr(T1);
            a.fcvtn_4h(2, 0);
            a.msr_fpcr(T0);
            a.rev32_8h(2, 2);
            a.movi_4s(1, 0, 0);
            a.ext_16b(2, 1, 2, type == 5 ? 8 : 4);
        } else {
            // The clamp (clamp_bias, x86's maxps then minps): m = f > lo ? f : lo, then m < hi ? m : hi
            // (a NaN lo); each field the low bits of a lane, gathered by a tbl.
            const bool color = type == 0;
            a.mov_imm(T0, color ? 0x40400000u : 0x403f8001u);
            a.dup_4s_w(1, T0);
            a.mov_imm(T0, color ? 0x404000ffu : 0x40407fffu);
            a.dup_4s_w(2, T0);
            a.fcmgt_4s(3, 0, 1);
            a.bsl_16b(3, 0, 1);
            a.fcmgt_4s(4, 2, 3);
            a.bsl_16b(4, 3, 2);
            const u64 high = color ? 0x0C000408FFFFFFFFull : type == 4 ? 0x09080D0C01000504ull : 0x01000504FFFFFFFFull;
            a.movn(T0, 0, 0);
            a.mov_imm(T1, high);
            a.fmov_d_x(1, T0);
            a.ins_d1(1, T1);
            a.tbl_16b(2, 4, 1);
        }
        // The placement: p's words 2 and 3 into vD's as Xenia's permutes put them.
        vld(3, d);
        if (pack == 1) a.ins_s_lane(3, 3 - shift, 2, 3);
        else if (shift < 3) {
            a.ins_s_lane(3, 2 - shift, 2, 2);
            a.ins_s_lane(3, 3 - shift, 2, 3);
        } else if (pack == 2) a.ins_s_lane(3, 0, 2, 3);
        else a.ins_s_lane(3, 3, 2, 2);
        vst(3, d);
        return result::done;
    }
    // vrfin/vrfiz/vrfip/vrfim (fp1 of nearbyint, trunc, ceil, floor): each input's denormal a zero
    // of its sign; no result is a denormal.
    if (bid == op_id::vrfin || bid == op_id::vrfiz || bid == op_id::vrfip || bid == op_id::vrfim) {
        uses_vec = true;
        vld(0, vb);
        a.mov_imm(T0, 0x7f800000u);
        a.dup_4s_w(30, T0);
        a.mov_imm(T0, 0x80000000u);
        a.dup_4s_w(31, T0);
        a.and_16b(29, 0, 30);
        a.cmeq0_4s(29, 29);
        a.and_16b(28, 0, 31);
        a.bsl_16b(29, 28, 0);
        const char m = base[4];
        if (m == 'n') a.frintn_4s(2, 29);
        else if (m == 'z') a.frintz_4s(2, 29);
        else if (m == 'p') a.frintp_4s(2, 29);
        else a.frintm_4s(2, 29);
        vst(2, d);
        return result::done;
    }
    // vmaxfp/vminfp (ppc_vmx.cpp's fmax_vmx, fmin_vmx), in non-Java mode: each input's denormal a
    // zero of its sign; a NaN operand gives that NaN quieted, vA's first; +0 above -0 (the host's
    // fmax and fmin, whose NaN choice differs, for the rest).
    if (bid == op_id::vmaxfp || bid == op_id::vminfp) {
        uses_vec = true;
        vld(0, va);
        vld(1, vb);
        a.mov_imm(T0, 0x7f800000u);
        a.dup_4s_w(30, T0);
        a.mov_imm(T0, 0x80000000u);
        a.dup_4s_w(31, T0);
        for (u32 r : {0u, 1u}) {
            a.and_16b(29, r, 30);
            a.cmeq0_4s(29, 29);
            a.and_16b(28, r, 31);
            a.bsl_16b(29, 28, r);
            a.orr_16b(r, 29, 29);
        }
        if (bid == op_id::vmaxfp) a.fmax_4s(2, 0, 1);
        else a.fmin_4s(2, 0, 1);
        // The NaN lanes: vB's quieted where vB is one, then vA's where vA is one.
        a.movi_4s(5, 0x40, 16); // the quiet bit
        a.fcmeq_4s(3, 1, 1);
        a.orr_16b(4, 1, 5);
        a.bsl_16b(3, 2, 4);
        a.fcmeq_4s(2, 0, 0);
        a.orr_16b(4, 0, 5);
        a.bsl_16b(2, 3, 4);
        vst(2, d);
        return result::done;
    }
    // vrlimi128: vB rotated left by z words, the words IMM selects (bit 3 word 0 ... bit 0 word 3)
    // put into vD.
    if (id == op_id::vrlimi128) {
        uses_vec = true;
        const u32 mask = (op >> 16) & 15, z = (op >> 6) & 3;
        if (!no_flat()) { // a rotation, or word by word
            const bool flat = (vflat(d) || mask == 15) && (vflat(vb) || !mask);
            const u32 y = vsrc(vb);
            if (mask == 15) a.ext_16b(vdst(d), y, y, 4 * z);
            else {
                vld(0, d);
                for (u32 i = 0; i < 4; ++i)
                    if (mask >> (3 - i) & 1) a.ins_s_lane(0, i, y, (i + z) & 3);
                vst(0, d);
            }
            if (flat) vset_flat(d);
            return result::done;
        }
        vld(0, d);
        vld(1, vb);
        if (z) a.ext_16b(1, 1, 1, 4 * z);
        u64 lo = 0, hi = 0;
        if (mask & 8) lo |= 0xffffffffull;
        if (mask & 4) lo |= 0xffffffff00000000ull;
        if (mask & 2) hi |= 0xffffffffull;
        if (mask & 1) hi |= 0xffffffff00000000ull;
        a.mov_imm(T0, lo);
        a.mov_imm(T1, hi);
        a.fmov_d_x(2, T0);
        a.ins_d1(2, T1);
        a.bsl_16b(2, 1, 0);
        vst(2, d);
        return result::done;
    }
    // vsldoi: bytes sh..sh+15 of vA then vB, big-endian: an ext between rev32s.
    if (bid == op_id::vsldoi) {
        uses_vec = true;
        const u32 sh = (op >> 6) & 15;
        if (!(sh & 3) && !no_flat()) { // whole words: as they lie
            const bool flat = vflat(va) && vflat(vb);
            const u32 x = vsrc(va), y = vsrc(vb);
            a.ext_16b(vdst(d), x, y, sh);
            if (flat) vset_flat(d);
            return result::done;
        }
        vld(0, va);
        vld(1, vb);
        a.rev32_16b(0, 0);
        a.rev32_16b(1, 1);
        a.ext_16b(0, 0, 1, sh);
        a.rev32_16b(0, 0);
        vst(0, d);
        return result::done;
    }
    // A VMX op without an inline form, that only computes (no memory, no VSCR write that would
    // change the context): the interpreter's own handler, called from native code, its operands and
    // result through the CPU's registers in memory, the host at nearest around it (VMX rounds so),
    // instead of leaving native code for it (rule 1: a call, not an exit).
    if (pure_vmx(name)) {
        const op_entry *e = PPC::decode(op);
        if (!e || !e->exec || no_vmx_calls()) return result::end_before;
        uses_vec = true;
        return call_interpreter(op, e);
    }
    return result::end_before;
}

compiler::result compiler::d3d_call(u32 op, bool known) {
    const op_entry *e = PPC::decode(op);
    if (!known || !e || !e->exec || no_vmx_calls()) return result::end_before;
    uses_vec = true;
    return call_interpreter(op, e);
}

compiler::result compiler::call_interpreter(u32 op, const op_entry *e) {
    {
        cr_sync(); // the call clobbers CRSNAP
        write_back();
        dirty = 0;
        vr_dirty[0] = vr_dirty[1] = vr_dirty[2] = 0;
        // The guest registers in caller-saved host registers let go (the call clobbers them); the op
        // writes none.
        for (u32 g = 0; g < 32; ++g)
            if (host[g] != 0xff && host[g] <= 8) {
                free_regs[free_count++] = host[g];
                host[g] = 0xff;
                loaded &= ~(1u << g);
            }
        evicted = true; // a loop with a call does not keep its registers
        a.sub_imm(SP, SP, 16);
        a.str_off(30, SP, 0, 8);
        a.mrs_fpcr(T0);
        a.str_off(T0, SP, 8, 8);
        a.and_imm(T1, T0, ~(3ull << 22));
        a.msr_fpcr(T1);
        calls.push_back(op);
        a.mov(0, CPU);
        a.mov_imm(1, op);
        a.mov_imm(D0, reinterpret_cast<u64>(e->exec));
        budget_out();
        call_c(2);
        budget_in();
        a.ldr_off(T0, SP, 8, 8);
        a.msr_fpcr(T0);
        a.ldr_off(30, SP, 0, 8);
        a.add_imm(SP, SP, 16);
        vforget();
        d1_vbase = false;
        return result::done;
    }
}

// ---- The code pool: chunks from the host's code allocator, bump-allocated, and freed blocks'
// memory reused by size class (64-byte classes up to 16 KB; larger ones only by exact size) ----
std::mutex pool_lock;
constexpr size_t CHUNK = 4u << 20, CLASS = 64, CLASSES = 256;
struct code_pool {
    std::vector<u8 *> free_by_class[CLASSES];
    std::vector<std::pair<size_t, u8 *>> free_large;
    u8 *chunk{}, *chunk_end{};
} pools[2];
u64 reused_allocations{}, freed_allocations{};

size_t rounded(size_t bytes) { return (bytes + CLASS - 1) & ~(CLASS - 1); }

u8 *code_alloc(size_t bytes, MIR_code_alloc *alloc, bool first = false) {
    // (First compiles in chunks of their own: most run a few times, and among the traces they spread those over more pages.)
    auto &[free_by_class, free_large, chunk, chunk_end] = pools[first];
    bytes = rounded(bytes);
    if (bytes / CLASS < CLASSES) {
        auto &list = free_by_class[bytes / CLASS];
        if (!list.empty()) {
            u8 *at = list.back();
            list.pop_back();
            ++reused_allocations;
            return at;
        }
    } else {
        for (size_t i = 0; i < free_large.size(); ++i)
            if (free_large[i].first == bytes) {
                u8 *at = free_large[i].second;
                free_large.erase(free_large.begin() + static_cast<long>(i));
                ++reused_allocations;
                return at;
            }
    }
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

// The lookup stubs are AArch64 code: none on other hosts.
#if defined(__aarch64__)
bool lookups_past_reset() { return cycle_tally; }
#else
bool lookups_past_reset() { return false; }
#endif

void *lookup_stub(void *target, u32 rs_count) {
    static std::mutex stubs_lock;
    static std::unordered_map<void *, void *> stubs;
    const std::lock_guard held(stubs_lock);
    if (auto found = stubs.find(target); found != stubs.end()) return found->second;
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
#if !defined(__aarch64__)
    alloc = nullptr; // AArch64 code
#endif
    if (!alloc || rs_count % 8 || rs_count >= 32768) return target;
    // 0: b 16 (the CI's dispatch, the run loop: on); 4: the count (x15) added to the run state's;
    // 16: ldr x16, the target (at 24); br x16. x16 and x17 are the dispatch's scratch.
    buffer a;
    const u32 on = a.b();
    a.ldr_off(D1, RS, rs_count, 8);
    a.add(D1, D1, BUD);
    a.str_off(D1, RS, rs_count, 8);
    a.bind(on, a.pos());
    a.put(0x58000000u | (2u << 5) | D0); // ldr x16, #8: the literal two words on
    a.br(D0);
    const u64 address = reinterpret_cast<u64>(target);
    a.put(static_cast<u32>(address));
    a.put(static_cast<u32>(address >> 32));
    const size_t bytes = 16 + a.w.size() * 4;
    u8 *mem;
    {
        const std::lock_guard pool_held(pool_lock);
        mem = code_alloc(bytes, alloc);
    }
    if (!mem) return target;
    const u64 header[2] = {0, 0};
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_WRITE_EXEC, alloc->user_data);
    std::memcpy(mem, header, 16);
    std::memcpy(mem + 16, a.w.data(), a.w.size() * 4);
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_READ_EXEC, alloc->user_data);
    else __builtin___clear_cache(reinterpret_cast<char *>(mem), reinterpret_cast<char *>(mem + bytes));
    void *stub = mem + 16;
    stubs[target] = stub;
    return stub;
}

namespace {
// A few words of fixed code into the pool (16 bytes at most).
void *pool_stub(std::initializer_list<u32> words) {
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (!alloc || words.size() > 4) return nullptr;
    u8 *mem;
    {
        const std::lock_guard held(pool_lock);
        mem = code_alloc(16, alloc);
    }
    if (!mem) return nullptr;
    if (alloc->mem_protect) alloc->mem_protect(mem, 16, PROT_WRITE_EXEC, alloc->user_data);
    std::memcpy(mem, words.begin(), words.size() * 4);
    if (alloc->mem_protect) alloc->mem_protect(mem, 16, PROT_READ_EXEC, alloc->user_data);
    __builtin___clear_cache(reinterpret_cast<char *>(mem), reinterpret_cast<char *>(mem) + 16);
    return mem;
}
// A few bytes of fixed code into the pool (16 at most).
[[maybe_unused]] void *pool_bytes_stub(std::initializer_list<u8> bytes) {
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (!alloc || bytes.size() > 16) return nullptr;
    u8 *mem;
    {
        const std::lock_guard held(pool_lock);
        mem = code_alloc(16, alloc);
    }
    if (!mem) return nullptr;
    if (alloc->mem_protect) alloc->mem_protect(mem, 16, PROT_WRITE_EXEC, alloc->user_data);
    std::memcpy(mem, bytes.begin(), bytes.size());
    if (alloc->mem_protect) alloc->mem_protect(mem, 16, PROT_READ_EXEC, alloc->user_data);
    return mem;
}
[[maybe_unused]] constexpr u8 disp_byte(u32 disp, unsigned n) { return static_cast<u8>(disp >> (8 * n)); }
constexpr u32 RS_SP_WORD = RS_ENTRY_SP / 8, RS_LR_WORD = RS_ENTRY_LR / 8;
static_assert(RS_ENTRY_SP % 8 == 0 && RS_ENTRY_LR == RS_ENTRY_SP + 8, "the entry words are a pair of u64s");
} // namespace

void *ret_stub() { return unwind_stub(); }

void *pool_keep(const void *code, size_t bytes) {
    static std::mutex kept_lock;
    static std::unordered_map<std::string, void *> kept;
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (!alloc || !code || !bytes) return nullptr;
    std::string key(static_cast<const char *>(code), bytes);
    const std::lock_guard held(kept_lock);
    if (auto found = kept.find(key); found != kept.end()) return found->second;
    u8 *mem;
    {
        const std::lock_guard pool_held(pool_lock);
        mem = code_alloc(bytes, alloc);
    }
    if (!mem) return nullptr;
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_WRITE_EXEC, alloc->user_data);
    std::memcpy(mem, code, bytes);
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_READ_EXEC, alloc->user_data);
    __builtin___clear_cache(reinterpret_cast<char *>(mem), reinterpret_cast<char *>(mem) + bytes);
    kept.emplace(std::move(key), mem);
    return mem;
}

#if defined(__x86_64__)
// x86-64 (preserve-none: the cell in r12, the CPU r13, the run state r14, the aperture r15, the handler rdi): the
// caller's rbp pushed, the chain's rsp (the return address of the call below on top) and rbp kept in the run state,
// the handler called; back (its own return, or the unwind stub's), the caller's rbp popped. Whatever the chain left in
// rbp, or a stale run state's restored (the run loop read its locals through a wrong rbp: a write to 0x41, 2026-12-21),
// the caller gets its own back.
void *entry_stub() {
    static void *stub = [] {
        std::vector<u8> code = {
            0x55,                                                                                                                       // push rbp
            0x48, 0x8D, 0x44, 0x24, 0xF8,                                                                                               // lea rax, [rsp-8]
            0x49, 0x89, 0x86, disp_byte(RS_ENTRY_SP, 0), disp_byte(RS_ENTRY_SP, 1), disp_byte(RS_ENTRY_SP, 2), disp_byte(RS_ENTRY_SP, 3), // mov [r14+sp], rax
            0x49, 0x89, 0xAE, disp_byte(RS_ENTRY_LR, 0), disp_byte(RS_ENTRY_LR, 1), disp_byte(RS_ENTRY_LR, 2), disp_byte(RS_ENTRY_LR, 3), // mov [r14+lr], rbp
            0xFF, 0xD7,                                                                                                                 // call rdi
            0x5D,                                                                                                                       // pop rbp
            0xC3,                                                                                                                       // ret
        };
        return pool_keep(code.data(), code.size());
    }();
    return stub;
}

void *unwind_stub() {
    static void *stub = pool_bytes_stub({
        0x49, 0x8B, 0xA6, disp_byte(RS_ENTRY_SP, 0), disp_byte(RS_ENTRY_SP, 1), disp_byte(RS_ENTRY_SP, 2), disp_byte(RS_ENTRY_SP, 3), // mov rsp, [r14+sp]
        0x49, 0x8B, 0xAE, disp_byte(RS_ENTRY_LR, 0), disp_byte(RS_ENTRY_LR, 1), disp_byte(RS_ENTRY_LR, 2), disp_byte(RS_ENTRY_LR, 3), // mov rbp, [r14+lr]
        0xC3,                                                                                                                        // ret
    });
    return stub;
}
#else
void *entry_stub() {
    static void *stub = pool_stub({
        0x910003F0u,                                              // mov x16, sp
        0xF9000000u | RS_SP_WORD << 10 | 22u << 5 | 16u,          // str x16, [x22, #entry_sp]
        0xF9000000u | RS_LR_WORD << 10 | 22u << 5 | 30u,          // str x30, [x22, #entry_lr]
        0xD61F0000u | 24u << 5,                                   // br x24
    });
    return stub;
}

void *unwind_stub() {
    static void *stub = pool_stub({
        0xF9400000u | RS_SP_WORD << 10 | 22u << 5 | 16u,          // ldr x16, [x22, #entry_sp]
        0x9100021Fu,                                              // mov sp, x16
        0xF9400000u | RS_LR_WORD << 10 | 22u << 5 | 30u,          // ldr x30, [x22, #entry_lr]
        0xD65F03C0u,                                              // ret
    });
    return stub;
}
#endif

bool can_link() { return g_jit_guards.code_writable; }

void put_before_code(native_block &b, u8 *mem) {
    const u64 header[2] = {b.ea, reinterpret_cast<u64>(&b)};
    std::memcpy(mem, header, 16);
    b.rec = new (mem + 16) native_block::p_record;
    b.rec->entry = b.code;
    b.rec->p[0] = code_tag(b.physical, b.sf);
}

void set_cells(native_block &b, const void *cells) {
    // (A word of data before the code. Where code memory is writable as it is, the VM's, nothing more: made executable again it had the
    // whole block's instruction cache invalidated a second time, under the engine's lock.)
    if (can_link()) return __atomic_store_n(&b.rec->cells, cells, __ATOMIC_RELEASE);
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (alloc && alloc->mem_protect) alloc->mem_protect(b.allocation, b.allocation_bytes, PROT_WRITE_EXEC, alloc->user_data);
    b.rec->cells = cells;
    if (alloc && alloc->mem_protect) alloc->mem_protect(b.allocation, b.allocation_bytes, PROT_READ_EXEC, alloc->user_data);
}

bool place_code(native_block &b, const void *code, size_t bytes) {
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (!alloc || !bytes) return false;
    const size_t total = BEFORE_CODE + bytes;
    u8 *mem;
    {
        const std::lock_guard held(pool_lock);
        mem = code_alloc(total, alloc, b.first);
    }
    if (!mem) return false;
    b.allocation = mem;
    b.allocation_bytes = static_cast<u32>(total);
    b.code = mem + BEFORE_CODE;
    b.code_bytes = static_cast<u32>(bytes);
    // Writable first: MIR's own code allocation may have left this thread's MAP_JIT pages
    // execute-only (a host process's code memory, as the Xenia harness's).
    if (alloc->mem_protect) alloc->mem_protect(mem, total, PROT_WRITE_EXEC, alloc->user_data);
    put_before_code(b, mem);
    std::memcpy(b.code, code, bytes);
    if (alloc->mem_protect) alloc->mem_protect(mem, total, PROT_READ_EXEC, alloc->user_data);
    else __builtin___clear_cache(reinterpret_cast<char *>(mem), reinterpret_cast<char *>(mem + total));
    return true;
}

bool lead_on(native_block &from, const native_block &to, bool leave) {
    // At its start, and past the guard, where links enter: each an instruction of 8 bytes or more, on 8 bytes of its own, so that
    // a thread runs either it or the jump.
    for (const u32 offset : {0u, 16u}) {
        u8 *const at = from.code + offset;
        const i64 distance = reinterpret_cast<i64>(leave && !offset ? from.code + from.spent : to.code) - reinterpret_cast<i64>(at + 5);
        if (distance != static_cast<i32>(distance) || reinterpret_cast<u64>(at) & 7) return false;
        const u64 jump = 0xe9ull | u64{static_cast<u32>(static_cast<i32>(distance))} << 8 | 0x001f0full << 40;
        __atomic_store_n(reinterpret_cast<u64 *>(at), jump, __ATOMIC_RELEASE);
    }
    return true;
}

bool link(native_block &b, u32 offset, const native_block &to) {
    static const bool dry = std::getenv("XBOX360_JIT_LINK_DRY") != nullptr;
    if (dry) return false;
    // Where to enter. Exact: always past the budget's load (live in x15); the guard skipped where
    // the source runs only in contexts the target's guard passes (its class at least the target's:
    // FP 1, VMX 2). Free running: always past the count's reset (live in x15); a forward link past
    // the guard too where it is covered so; a backward one at the guard, so every cycle of links has
    // one (time to exit). Layouts never mix. A MIR block's prologue is this layout too, less the
    // cycle tally's count (none links there).
    if (b.free_layout != to.free_layout) return false;
    if (b.keyed != to.keyed) return false; // (an exit without a key leaves the PC to the block it enters: dispatch)
    if (cycle_tally && (b.mir || to.mir)) return false;
    if (b.x64 && (offset & native_block::link::NOTE)) { // (entered as by the aperture: from its start)
        u8 *const at = b.code + (offset & ~native_block::link::NOTE);
        const i64 distance = reinterpret_cast<i64>(to.code) - reinterpret_cast<i64>(at + 4);
        if (distance != static_cast<i32>(distance)) return false;
        __atomic_store_n(reinterpret_cast<i32 *>(at), static_cast<i32>(distance), __ATOMIC_RELEASE);
        return true;
    }
    const bool covered = (b.page & to.page) == to.page;
    // The prologue's sizes: AArch64's words; a MIR block's on x86-64 its own (mir_prologue_*).
    const u32 budget_bytes = to.mir ? mir_prologue_budget_bytes() : 4, guard_bytes = to.mir ? word_kicks && to.free_layout ? to.guard_bytes : mir_prologue_guard_bytes(to.free_layout) : 4;
    u32 skip;
    if (!to.free_layout) skip = to.guarded && covered ? budget_bytes + guard_bytes : budget_bytes;
    else skip = (to.entry_guard && to.ea > b.ea && covered ? guard_bytes : 0) + (cycle_tally ? 4 : 0);
    const u8 *target = to.code + skip;
    // An x86-64 tier's exit: its jmp's displacement, written whole (an aligned word).
    if (b.x64) {
        u8 *const at = b.code + offset;
        const i64 distance = reinterpret_cast<i64>(target) - reinterpret_cast<i64>(at + 4);
        if (distance != static_cast<i32>(distance)) return false;
        __atomic_store_n(reinterpret_cast<i32 *>(at), static_cast<i32>(distance), __ATOMIC_RELEASE);
        return true;
    }
    // A MIR block's exit jumps to what its link word holds.
    if (b.mir) {
        if (!b.link_words) return false;
        __atomic_store_n(&b.link_words[offset], reinterpret_cast<u64>(target), __ATOMIC_RELEASE);
        return true;
    }
    u32 *slot = reinterpret_cast<u32 *>(b.code) + offset;
    const i64 delta = (reinterpret_cast<i64>(target) - reinterpret_cast<i64>(slot)) / 4;
    if (delta < -(1 << 25) || delta >= (1 << 25)) return false;
    __atomic_store_n(slot, 0x14000000u | (static_cast<u32>(delta) & 0x3ffffff), __ATOMIC_RELEASE);
    __builtin___clear_cache(reinterpret_cast<char *>(slot), reinterpret_cast<char *>(slot + 1));
    return true;
}

void unlink(native_block &b, u32 offset) {
    if (b.x64 && (offset & native_block::link::NOTE)) {
        u8 *const at = b.code + (offset & ~native_block::link::NOTE);
        __atomic_store_n(reinterpret_cast<i32 *>(at), static_cast<i32>(static_cast<const u8 *>(by_table_stub()) - (at + 4)), __ATOMIC_RELEASE);
    } else if (b.x64) __atomic_store_n(reinterpret_cast<i32 *>(b.code + offset), 0, __ATOMIC_RELEASE);
    else if (b.mir) {
        if (b.link_words) __atomic_store_n(&b.link_words[offset], u64{0}, __ATOMIC_RELEASE);
    } else {
        u32 *const slot = reinterpret_cast<u32 *>(b.code) + offset;
        __atomic_store_n(slot, 0x14000000u | ((b.way_out - offset) & 0x3ffffff), __ATOMIC_RELEASE); // b, to the way through the aperture
        __builtin___clear_cache(reinterpret_cast<char *>(slot), reinterpret_cast<char *>(slot + 1));
    }
}

// A key's place at a site, or a stop (a recipe that restored a wrong value silently would be worse).
static u64 site_place(const site &s, u32 key, u8 place, u64 constant, const u64 *gprs) {
    if (place < 31) return gprs[place];
    if (place == site::CONSTANT) return constant;
    if (place == site::STACK)
        for (const site::slot &slot : s.slots)
            if (slot.key == key) {
                u64 v;
                std::memcpy(&v, reinterpret_cast<const u8 *>(gprs[slot.base]) + slot.disp, 8);
                return v;
            }
    std::fprintf(stderr, "[ppc-jit] a fault site (instruction %u, segment %u) has key %u dirty with no place (%#x)\n", s.instruction,
                 s.segment, key, place);
    std::abort();
}

u64 site_value(const site &s, u32 key, const u64 *gprs) {
    const u8 place = s.host[key];
    if (place == site::CONSTANT) {
        for (const auto &[k, value] : s.constants)
            if (k == key) return value;
        std::fprintf(stderr, "[ppc-jit] a fault site (instruction %u, segment %u) names a constant for key %u it does not list\n",
                     s.instruction, s.segment, key);
        std::abort();
    }
    return site_place(s, key, place, 0, gprs);
}

u8 site_cr(const site &s, u32 field, const u64 *gprs, u32 xer) {
    const u32 key = site::KEY_CR + field;
    const u8 so = (xer >> 31) & 1;
    if (s.host[key] != site::COMPARE) return static_cast<u8>(site_value(s, key, gprs) & 0xf); // the tier's own byte
    for (const site::compare &c : s.compares) {
        if (c.key != key) continue;
        if (c.nzcv) {
            const u64 f = gprs[c.a] >> 28;
            const bool n = f & 8, z = f & 4, carry = f & 2, v = f & 1;
            const bool lt = c.is_signed ? n != v : !carry, gt = c.is_signed ? !z && n == v : carry && !z;
            return static_cast<u8>((lt ? 8 : 0) | (gt ? 4 : 0) | (z ? 2 : 0) | so);
        }
        const auto operand = [&](u8 place, u64 constant, u8 base, i32 disp) {
            u64 v;
            if (place == site::HOME) std::memcpy(&v, reinterpret_cast<const u8 *>(gprs[base]) + disp, 8);
            else v = site_place(s, key, place, constant, gprs);
            return !c.word ? v : c.is_signed ? static_cast<u64>(static_cast<i64>(static_cast<i32>(v))) : static_cast<u64>(static_cast<u32>(v));
        };
        const u64 a = operand(c.a, c.ka, c.base_a, c.disp_a), b = operand(c.b, c.kb, c.base_b, c.disp_b);
        const bool lt = c.is_signed ? static_cast<i64>(a) < static_cast<i64>(b) : a < b;
        const bool gt = c.is_signed ? static_cast<i64>(a) > static_cast<i64>(b) : a > b;
        return static_cast<u8>((lt ? 8 : 0) | (gt ? 4 : 0) | (a == b ? 2 : 0) | so);
    }
    std::fprintf(stderr, "[ppc-jit] a fault site (instruction %u, segment %u) names a compare for cr%u it does not list\n", s.instruction,
                 s.segment, field);
    std::abort();
}

const site *site_at(native_block &b, u64 pc) {
    const u64 start = reinterpret_cast<u64>(b.code);
    if (pc < start || pc >= start + b.code_bytes) return nullptr;
    if (b.source) first_sites(b);
    if (b.packed) unpack_sites(b);
    const u32 off = static_cast<u32>(pc - start);
    for (const site &s : b.sites)
        if (s.code_offset == off) return &s;
    return nullptr;
}

std::unique_ptr<native_block> compile(const layout &L, const std::vector<u32> &words, const std::vector<bool> &io, u64 ea,
                                      u32 physical, bool sf, u32 *ends_at_op, bool free_layout) {
    trace t;
    t.segments.push_back({ea, physical, words, io});
    return compile_trace(L, t, sf, ends_at_op, free_layout);
}

// What a loop's dry pass found (compile_trace): the guest registers its code held and wrote, and
// whether it had to evict one, or never went round.
struct loop_plan {
    u32 touched{}, written{};
    bool evicted{}, closed_loop{};
};

std::unique_ptr<native_block> compile_pass(const layout &L, const trace &t, bool sf, u32 *ends_at_op, const loop_plan *keep,
                                           loop_plan *dry, bool guarded, bool free_layout);

// An instruction FP's or VMX's emitter might take (a generous reading of its name, made once by
// tools/ppc_op_ids.py: a block without one needs no guard store).
bool maybe_fp_or_vec(u32 op) {
    const op_entry *e = PPC::decode(op);
    return e && fp_or_vec_named(e->id);
}

std::atomic<u64> side_tails_compiled{0};

bool side_tail_body(u32 op) {
    const op_entry *e = PPC::decode(op);
    if (!e || fp_or_vec_named(e->id)) return false;
    if (e->id == op_id::b || e->id == op_id::bc || e->id == op_id::bclr || e->id == op_id::bcctr) return false;
    // mtlr and mflr, mtctr and mfctr (an epilogue's LR from the stack).
    if (e->id == op_id::mtspr || e->id == op_id::mfspr) {
        const u32 spr = ((op >> 16) & 0x1f) | (((op >> 11) & 0x1f) << 5);
        return spr == 8 || spr == 9;
    }
    // Integer arithmetic and logic, compares, loads and stores (keeps_cr's list).
    return keeps_cr(e->id, op);
}

std::unique_ptr<native_block> compile_trace_direct(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout);

// The tiers (X360_PPC_MIR_TIER.md). XBOX360_JIT_MIR=1: both compiled, MIR's kept where it runs at
// least as much of the trace natively as this tier's (its first cut stops before FP, VMX and device
// accesses, which this tier runs). XBOX360_JIT_MIR=only: CI + MIR alone (a port's path), this tier
// only where MIR declines the trace outright.
std::unique_ptr<native_block> compile_trace(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout) {
    const int mir = mir_tier_mode();
    // Keyed traces: the x86-64 tier's, or this file's direct one (AArch64); MIR's carries no keys.
    if (t.keyed) {
        if (x64_tier()) return compile_trace_x64(L, t, sf, ends_at_op, free_layout);
#if defined(__aarch64__)
        // (The PC's halves, the run state's fold flags and the MSR within their accesses' reach.)
        const bool reach = buffer::fits(4, L.pc) && buffer::fits(4, L.pc + 4) && L.rs_fold < 4096 && L.rs_fold_pc < 4096 && buffer::fits(8, L.msr);
        return sf && reach ? compile_trace_direct(L, t, sf, ends_at_op, free_layout) : nullptr;
#else
        return nullptr;
#endif
    }
    // x86-64: its own emitter. MIR's block where that stops before an instruction it has no form for was tried too until 2026-12-26:
    // 24 to 37 ms a compile (this one's: some 0.05) for the few dozen of a game's traces it took further, past an icbi or a tlbiel;
    // it stops before the mtspr, mtvscr and mfvscr that end nearly all of them as well. XBOX360_JIT_MIR=both: so still.
    if (mir == 2 && x64_tier()) {
        u32 x64_end = 0;
        auto nb = compile_trace_x64(L, t, sf, &x64_end, free_layout);
        static const bool both = std::getenv("XBOX360_JIT_MIR") && std::string_view(std::getenv("XBOX360_JIT_MIR")) == "both";
        if (!both || (nb && !x64_end)) {
            if (ends_at_op) *ends_at_op = x64_end;
            return nb;
        }
        u32 mir_end = 0;
        auto m = compile_trace_mir(L, t, sf, &mir_end, free_layout);
        const bool take_mir = m && (!nb || m->n > nb->n);
        if (ends_at_op) *ends_at_op = take_mir || !nb ? mir_end : x64_end;
        return take_mir ? std::move(m) : std::move(nb);
    }
    if (mir == 2)
        if (auto nb = compile_trace_mir(L, t, sf, ends_at_op, free_layout)) return nb;
    u32 direct_end = 0;
    auto nb = compile_trace_direct(L, t, sf, &direct_end, free_layout);
    if (mir == 1 && nb) {
        u32 mir_end = 0;
        if (auto m = compile_trace_mir(L, t, sf, &mir_end, free_layout); m && m->n >= nb->n) {
            if (ends_at_op) *ends_at_op = mir_end;
            return m;
        }
    }
    if (ends_at_op) *ends_at_op = direct_end;
    return nb;
}

std::unique_ptr<native_block> compile_trace_direct(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout) {
#if !defined(__aarch64__)
    return nullptr; // the direct tier emits AArch64 code
#endif
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    if (!alloc || !L.ready || t.segments.empty() || t.segments[0].words.empty()) return nullptr;
    // XBOX360_JIT_DUMP_SITE=address (hex): a trace holding that address printed, instruction by
    // instruction, each time one is compiled (to read what native code was made from).
    static const u64 dump_at = [] {
        const char *v = std::getenv("XBOX360_JIT_DUMP_SITE");
        return v ? std::strtoull(v, nullptr, 16) : 0ull;
    }();
    bool dump_hit = false;
    if (dump_at) {
        bool hit = false;
        for (const trace_segment &ts : t.segments) hit |= dump_at >= ts.ea && dump_at < ts.ea + 4 * ts.words.size();
        dump_hit = hit;
        if (hit) {
            // One write, so traces compiled at once on other threads do not interleave.
            std::string out;
            char line[160];
            std::snprintf(line, sizeof line, "[jit dump] a trace of %zu segments%s:\n", t.segments.size(), t.loops ? ", a loop" : "");
            out += line;
            for (size_t s = 0; s < t.segments.size(); ++s) {
                const trace_segment &ts = t.segments[s];
                for (size_t i = 0; i < ts.words.size(); ++i) {
                    char text[96];
                    PPC::disassemble(ts.words[i], ts.ea + 4 * i, text, sizeof text);
                    std::snprintf(line, sizeof line, "[jit dump] s%zu %08llx %08x %s\n", s, static_cast<unsigned long long>(ts.ea + 4 * i), ts.words[i], text);
                    out += line;
                }
            }
            std::fputs(out.c_str(), stderr);
        }
    }
    // A loop: built once to learn its registers, then for real with them held across its back edges
    // where they all fit in the pool (XBOX360_JIT_NO_LOOP_REGS=1: never).
    static const bool no_loop_regs = std::getenv("XBOX360_JIT_NO_LOOP_REGS") != nullptr;
    // The exact layout, no FP or VMX anywhere in it: no guard stores (XBOX360_JIT_ALL_GUARDED=1:
    // every block has them, as before); kicks take the budget, which reaches every native block
    // alike. Free running's layout: every block has its guard, its one check.
    static const bool all_guarded = std::getenv("XBOX360_JIT_ALL_GUARDED") != nullptr;
    bool guarded = free_layout || all_guarded || !g_jit_guards.kick_budget;
    for (const trace_segment &ts : t.segments)
        for (u32 w : ts.words) guarded = guarded || maybe_fp_or_vec(w);
    const loop_plan *keep = nullptr;
    loop_plan plan;
    if (t.loops && !no_loop_regs) {
        compile_pass(L, t, sf, nullptr, nullptr, &plan, guarded, free_layout);
        if (plan.closed_loop && !plan.evicted && std::popcount(plan.touched) <= static_cast<int>(POOL_SIZE)) keep = &plan;
    }
    auto nb = compile_pass(L, t, sf, ends_at_op, keep, nullptr, guarded, free_layout);
    // XBOX360_JIT_DUMP_CODE=folder: with XBOX360_JIT_DUMP_SITE, the native code made for it too
    // (<first ea>_<n>.bin, for a disassembler).
    if (static const char *folder = std::getenv("XBOX360_JIT_DUMP_CODE"); dump_hit && folder && nb) {
        static std::atomic<u32> made{0};
        char path[512];
        std::snprintf(path, sizeof path, "%s/%08llx_%u.bin", folder, static_cast<unsigned long long>(t.segments[0].ea), made.fetch_add(1));
        if (FILE *f = std::fopen(path, "wb")) {
            std::fwrite(nb->code, 1, nb->code_bytes, f);
            std::fclose(f);
        }
    }
    return nb;
}

std::unique_ptr<native_block> compile_pass(const layout &L, const trace &t, bool sf, u32 *ends_at_op, const loop_plan *keep,
                                           loop_plan *dry, bool guarded, bool free_layout) {
    MIR_code_alloc *alloc = jsm::mir_code::allocator();
    compiler c(L, sf);
    c.keyed = t.keyed;
    c.guarded = guarded;
    c.free = free_layout;
    static const bool entry_units = std::getenv("XBOX360_JIT_UNIT_GUARDS") && std::getenv("XBOX360_JIT_UNIT_GUARDS")[0] == '0';
    c.unit_guards = guarded && !entry_units;
    buffer &a = c.a;
    // The entry. Exact: the budget into its register (a link enters one instruction on, the budget
    // live), the block's guard where it has one (its page patched in at the end), then the CI's
    // budget charge for the first segment. Free running: its count from 0 (a link enters one
    // instruction on, the count live), every block's guard, the first segment's count.
    u32 guard_at = ~0u, charge = ~0u, bail = ~0u;
    // Free running: no guard for a short block of integer instructions that leaves through bclr or
    // bcctr (a lone blr, an epilogue's few loads): its only way out is a lookup into a block with
    // one, so a kick waits a block at most, and it needs no FP or VMX context. (A blr whose LR is its
    // own address would spin with no guard: no compiler makes one.) XBOX360_JIT_ALL_GUARDS=1: every
    // block has one, as before 2026-12-12.
    bool no_guard = false;
    if (free_layout && t.segments.size() == 1 && !t.segments[0].words.empty() && t.segments[0].words.size() <= 4) {
        static const bool all_guards = std::getenv("XBOX360_JIT_ALL_GUARDS") != nullptr;
        const std::vector<u32> &w = t.segments[0].words;
        const op_entry *last = PPC::decode(w.back());
        // Unconditional (BO's "branch always": no fall-through, so no static exit that a cycle of
        // links could pass through), no LK.
        no_guard = !all_guards && last && (last->id == op_id::bclr || last->id == op_id::bcctr) && !(w.back() & 1) &&
                   ((w.back() >> 21) & 0x14) == 0x14;
        for (size_t i = 0; no_guard && i < w.size(); ++i) {
            const op_entry *e = PPC::decode(w[i]);
            const bool branch = e && (e->id == op_id::b || e->id == op_id::bc || e->id == op_id::bclr || e->id == op_id::bcctr);
            no_guard = e && keeps_cr(e->id, w[i]) && !(branch && i + 1 < w.size()) &&
                       !(i < t.segments[0].io.size() && t.segments[0].io[i]);
        }
    }
    if (free_layout) {
        if (cycle_tally) a.movz(BUD, 0, 0);
        if (!no_guard) guard_at = a.pos(), a.str_off(ZR, RS, 4096 * (1 + G_EVENT), 8);
        if (cycle_tally) charge = a.pos(), a.sub_imm(BUD, BUD, 0); // patched with the first segment's count
    } else {
        a.ldr_off(BUD, RS, L.rs_budget, 8);
        if (guarded) guard_at = a.pos(), a.str_off(ZR, RS, 4096 * (1 + G_EVENT), 8);
        charge = a.pos();
        a.subs_imm(BUD, BUD, 0); // patched with the first segment's count
        bail = a.b_cond(MI);
    }
    // The census: the instructions to run at rs_native, and this block's executions (the block from
    // the code's header, OWNER_BEFORE_CODE bytes before the first instruction).
    std::vector<std::pair<u32, u32>> census_adds; // (position, segment)
    if (L.census) {
        a.ldr_off(T0, RS, L.rs_native, 8);
        census_adds.push_back({a.pos(), 0});
        a.add_imm(T0, T0, 0);
        a.str_off(T0, RS, L.rs_native, 8);
        a.adr(T1, -static_cast<i32>(a.pos() * 4 + OWNER_BEFORE_CODE));
        a.ldr_off(T1, T1, 0, 8);
        a.ldr_off(T2, T1, executions_offset(), 8);
        a.add_imm(T2, T2, 1);
        a.str_off(T2, T1, executions_offset(), 8);
    }
    if (L.profile) {
        a.mov_imm(T0, t.segments[0].ea & 0xffffffffu);
        a.str_off(T0, CPU, L.profile_pc, 4);
    }
    // The window: x21 arrives holding the CI's cell pointer.
    a.ldr_off(WIN, RS, L.rs_window, 8);
    c.trace_start = t.segments[0].ea;
    c.whole = &t;
    c.loop_pre = c.loop_label = a.pos();
    if (!t.tails.empty()) c.tails = &t.tails;
    if (keep) {
        // The loop's registers loaded, those it writes dirty from here (written back wherever it
        // leaves); its head past the loads.
        for (u32 r = 0; r < 32; ++r)
            if (keep->touched >> r & 1) c.R(r);
        c.dirty = keep->written & keep->touched;
        c.loop_keep = true;
        c.head_loaded = c.loaded;
        c.head_dirty = c.dirty;
        std::memcpy(c.head_host, c.host, sizeof c.host);
        c.loop_label = a.pos();
    }
    std::vector<native_block::segment> segs;
    std::vector<std::pair<u32, u32>> seg_charges; // (position, segment)
    u32 n = 0;
    bool closed = false, stopped = false;
    u64 cia = t.segments[0].ea;
    for (u32 s = 0; s < t.segments.size() && !closed && !stopped; ++s) {
        const trace_segment &ts = t.segments[s];
        c.seg = s;
        c.has_follow = s + 1 < t.segments.size();
        c.follow_ea = c.has_follow ? t.segments[s + 1].ea : 0;
        c.loop_back = t.loops && !c.has_follow;
        c.link_ok = can_link() && !no_links();
        cia = ts.ea;
        segs.push_back({ts.ea, ts.physical, 0});
        c.d1_vbase = false; // the page check below takes D1
        if (s > 0 && (ts.ea >> 12) != (t.segments[s - 1].ea >> 12) && (!t.mappings_followed || looks_at_pages())) {
            // Into another page: on only where this context's slot there holds the code the trace
            // was built from (code_tag); else out through the dispatch, which takes the miss, the
            // TLB's fault or another block as the CI would.
            a.mov_imm(D0, ts.ea);
            a.add_uxtw(D1, AP, D0, 1);
            a.ldr_off(D1, D1, 0, 8);
            a.ldr_off(T0, D1, 0, 8);
            a.mov_imm(T1, code_tag(ts.physical, sf));
            a.cmp(T0, T1);
            c.aside(a.b_cond(NE), [&] {
                c.write_back();
                c.dispatch(ts.ea, false, false, false);
            });
        }
        if (s > 0 && !free_layout) {
            // The segment's charge, as a block's entry makes it; out at its start where the budget
            // is spent (the registers to memory).
            seg_charges.push_back({a.pos(), s});
            a.subs_imm(BUD, BUD, 0);
            const u32 ok = a.b_cond(PL);
            seg_charges.push_back({a.pos(), s}); // spent: the charge given back
            a.add_imm(BUD, BUD, 0);
            c.write_back();
            c.store_pc(T0, ts.ea);
            a.mov_imm(T0, L.exit_budget);
            a.str_off(T0, RS, L.rs_exit, 1);
            c.leave();
            a.bind(ok, a.pos());
        }
        if (s > 0 && free_layout && cycle_tally) {
            seg_charges.push_back({a.pos(), s});
            a.sub_imm(BUD, BUD, 0); // its count
        }
        if (s > 0 && L.census) {
            a.ldr_off(T0, RS, L.rs_native, 8);
            census_adds.push_back({a.pos(), s});
            a.add_imm(T0, T0, 0);
            a.str_off(T0, RS, L.rs_native, 8);
        }
        if (s > 0 && L.profile) {
            a.mov_imm(T0, ts.ea & 0xffffffffu);
            a.str_off(T0, CPU, L.profile_pc, 4);
        }
        // XBOX360_JIT_SEG_FORGET=1: each later segment starts with no FPR or VR cached, as a block's
        // entry does (to bisect: CoD2's screen-bounds loop, 0x8238BF34).
        static const bool seg_forget = std::getenv("XBOX360_JIT_SEG_FORGET") != nullptr;
        if (s > 0 && seg_forget) {
            c.vclean();
            c.vforget();
            c.d1_vbase = false;
        }
        for (u32 i = 0; i < ts.words.size(); ++i) {
            c.pieces_in_reach();
            const bool io = i < ts.io.size() && ts.io[i];
            c.cur_spec = io && i < ts.specs.size() ? ts.specs[i] : io_spec{};
            if (c.unit_guards) c.unit_guard(ts.words[i], i);
            const compiler::result r = io ? c.emit_io(ts.words[i], cia, i) : c.emit(ts.words[i], cia, i);
            if (r == compiler::result::end_before) {
                if (ends_at_op) *ends_at_op = ts.words[i];
                stopped = true;
                break;
            }
            ++n;
            ++segs[s].n;
            if (r == compiler::result::end_after) {
                closed = true;
                break;
            }
            cia = sf ? cia + 4 : ((cia + 4) & 0xffffffffull);
            if (r == compiler::result::follow) break;
        }
    }
    if (dry) {
        dry->touched = c.touched;
        dry->written = c.written;
        dry->evicted = c.evicted;
        dry->closed_loop = c.went_round;
        return nullptr;
    }
    if (n == 0) return nullptr;
    if (!closed) {
        // Native code stops before an instruction: on, through the aperture, to the block there.
        c.write_back();
        c.dispatch(cia);
    }
    c.place_pieces(false);
    // The side tails its exits go on into, out of line: each a segment of its own (its count, and
    // the exact layout's budget check, as a later segment's), from nothing cached (every exit wrote
    // its registers back), ending as its last instruction does. Their own exits dispatch.
    if (!c.tail_jumps.empty()) {
        c.tails = nullptr;
        std::vector<u32> tail_at(t.tails.size(), ~0u);
        for (const auto &[jump, k] : c.tail_jumps) {
            if (tail_at[k] == ~0u) {
                const side_tail &tl = t.tails[k];
                tail_at[k] = a.pos();
                c.forget_all();
                const u32 s = static_cast<u32>(segs.size());
                c.seg = s;
                c.has_follow = c.loop_back = false;
                c.follow_ea = 0;
                c.link_ok = can_link() && !no_links();
                segs.push_back({tl.ea, tl.physical, 0});
                if (!free_layout) {
                    seg_charges.push_back({a.pos(), s});
                    a.subs_imm(BUD, BUD, 0);
                    const u32 ok = a.b_cond(PL);
                    seg_charges.push_back({a.pos(), s}); // spent: the charge given back
                    a.add_imm(BUD, BUD, 0);
                    c.store_pc(T0, tl.ea);
                    a.mov_imm(T0, L.exit_budget);
                    a.str_off(T0, RS, L.rs_exit, 1);
                    c.leave();
                    a.bind(ok, a.pos());
                } else if (cycle_tally) {
                    seg_charges.push_back({a.pos(), s});
                    a.sub_imm(BUD, BUD, 0);
                }
                if (L.census) {
                    a.ldr_off(T0, RS, L.rs_native, 8);
                    census_adds.push_back({a.pos(), s});
                    a.add_imm(T0, T0, 0);
                    a.str_off(T0, RS, L.rs_native, 8);
                }
                if (L.profile) {
                    a.mov_imm(T0, tl.ea & 0xffffffffu);
                    a.str_off(T0, CPU, L.profile_pc, 4);
                }
                u64 tcia = tl.ea;
                bool tclosed = false;
                // Its units guarded afresh: it is reached from an exit anywhere on the path, before its stores or after.
                c.fp_on = c.vec_on = c.vec_moves = false;
                for (u32 i = 0; i < tl.words.size(); ++i) {
                    c.cur_spec = io_spec{};
                    if (c.unit_guards) c.unit_guard(tl.words[i], i);
                    const compiler::result r = c.emit(tl.words[i], tcia, i);
                    if (r == compiler::result::end_before) break;
                    ++segs[s].n;
                    if (r == compiler::result::end_after) {
                        tclosed = true;
                        break;
                    }
                    tcia = sf ? tcia + 4 : ((tcia + 4) & 0xffffffffull);
                }
                if (!tclosed) {
                    c.write_back();
                    c.dispatch(tcia);
                }
                ++side_tails_compiled;
                // XBOX360_JIT_TAIL_LOG=1: each tail as compiled, its block and instructions.
                static const bool tail_log = std::getenv("XBOX360_JIT_TAIL_LOG") != nullptr;
                if (tail_log) {
                    std::string line;
                    for (u32 i = 0; i < tl.words.size(); ++i) {
                        char text[96];
                        PPC::disassemble(tl.words[i], tl.ea + 4 * i, text, sizeof text);
                        line += std::string("; ") + text;
                    }
                    std::fprintf(stderr, "[jit tail] block %08llx (%s layout): tail %08llx, %u of %zu compiled%s\n",
                                 static_cast<unsigned long long>(t.segments[0].ea), free_layout ? "free" : "exact",
                                 static_cast<unsigned long long>(tl.ea), segs[s].n, tl.words.size(), line.c_str());
                }
            }
            a.bind(jump, tail_at[k]);
        }
    }
    // The charges (a segment's count), and the entry's bail: nothing has run, the CI's exit.
    const auto count = [](u32 v) { return (v & 0xfff) << 10; };
    if (charge != ~0u) a.patch(charge, a.w[charge] | count(segs[0].n));
    for (const auto &[at, s] : seg_charges) a.patch(at, a.w[at] | count(segs[s].n));
    for (const auto &[at, s] : census_adds) a.patch(at, a.w[at] | count(segs[s].n));
    for (u32 at : c.back_charges) a.patch(at, a.w[at] | count(segs[0].n));
    for (u32 at : c.back_refunds) a.patch(at, a.w[at] | count(segs[0].n));
    for (u32 at : c.back_census) a.patch(at, a.w[at] | count(segs[0].n));
    for (u32 at : c.back_counts) a.patch(at, a.w[at] | count(segs[0].n));
    // A mid-block exit's refund of what it did not run (free running: every entry, a link's too,
    // counts the first segment, so a refund never gives back what was not counted).
    for (const auto &r : c.refunds) a.patch(r[0], a.w[r[0]] | count(segs[r[2]].n - r[1] - 1)); // none free running without the tally
    if (!free_layout) {
        a.bind(bail, a.pos());
        const u32 bail_refund = a.pos();
        a.add_imm(BUD, BUD, 0);
        a.patch(bail_refund, a.w[bail_refund] | count(segs[0].n));
        a.mov_imm(T0, L.exit_budget);
        a.str_off(T0, RS, L.rs_exit, 1);
        c.leave();
    }

    // FP or VMX where the names said none: built again with guards (a safety net).
    if (!guarded && (c.uses_fp || c.uses_vec)) return compile_pass(L, t, sf, ends_at_op, keep, nullptr, true, free_layout);
    auto b = std::make_unique<native_block>();
    b->ea = t.segments[0].ea;
    b->physical = t.segments[0].physical;
    b->sf = sf;
    b->keyed = t.keyed;
    b->n = n;
    b->segments = std::move(segs);
    // Its units' guards inline where each unit it uses has one (a unit its emitters use that no store names, the entry's guard
    // for it, as before: a safety net).
    const bool inline_units = c.unit_guards && !(c.uses_fp && !c.fp_seen) && !(c.uses_vec && !c.vec_seen && !c.moves_seen);
    // XBOX360_JIT_UNIT_LOG=n (a debugging aid): the first n blocks whose units fell back to the entry's guard, and why.
    if (c.unit_guards && !inline_units) {
        static const long log_n = std::getenv("XBOX360_JIT_UNIT_LOG") ? std::strtol(std::getenv("XBOX360_JIT_UNIT_LOG"), nullptr, 10) : 0;
        static std::atomic<long> logged{0};
        if (logged.fetch_add(1, std::memory_order_relaxed) < log_n) {
            std::string words;
            for (const auto &sg : t.segments)
                for (size_t i = 0; i < sg.words.size() && i < 24; ++i) {
                    char text[96];
                    PPC::disassemble(sg.words[i], sg.ea + 4 * i, text, sizeof text);
                    words += std::string("; ") + text;
                }
            std::fprintf(stderr, "[jit units] block %08llx: entry guard kept (uses fp %d guarded %d, vec %d guarded %d/%d)%s\n",
                         static_cast<unsigned long long>(t.segments[0].ea), c.uses_fp, c.fp_seen, c.uses_vec, c.vec_seen, c.moves_seen, words.c_str());
        }
    }
    b->page = inline_units ? G_EVENT : c.uses_fp ? (c.uses_vec ? G_FP_VEC : G_FP) : (c.uses_vec ? G_VEC : G_EVENT);
    // The entry's one guard store, str xzr, [x22, #4096 * (1 + page)], and the back edges' (free
    // running's), 8 bytes on.
    const u32 guard = 0xF9000000u | ((4096 * (1 + b->page)) / 8) << 10 | RS << 5 | ZR;
    if (guarded && guard_at != ~0u) a.patch(guard_at, guard);
    for (u32 at : c.back_guards) a.patch(at, guard + (1u << 10));
    b->guarded = guarded;
    b->free_layout = free_layout;
    b->entry_guard = !free_layout || guard_at != ~0u;
    b->sites = std::move(c.sites);
    b->calls = std::move(c.calls);
    b->call_slots = std::move(c.call_slots);
    b->flag_branches = c.flag_branches, b->bit_branches = c.bit_branches, b->reg_branches = c.reg_branches;
    b->specialized = c.specialized;
    b->use_r = std::move(c.use_r);
    b->use_w = std::move(c.use_w);
    b->way_out = c.way_out();
    b->links = std::move(c.links);
    a.literals();
    const size_t bytes = BEFORE_CODE + a.w.size() * 4;
    u8 *mem;
    {
        const std::lock_guard held(pool_lock);
        mem = code_alloc(bytes, alloc);
    }
    if (!mem) return nullptr;
    b->allocation = mem;
    b->allocation_bytes = static_cast<u32>(bytes);
    b->code = mem + BEFORE_CODE;
    b->code_bytes = static_cast<u32>(a.w.size() * 4);
    // Writable first (a process host's pool is not while executable: the MIR tier's seam thunk copy
    // may have made it executable in this same compile, before it declined to this tier).
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_WRITE_EXEC, alloc->user_data);
    put_before_code(*b, mem);
    std::memcpy(b->code, a.w.data(), b->code_bytes);
    if (alloc->mem_protect) alloc->mem_protect(mem, bytes, PROT_READ_EXEC, alloc->user_data);
    else __builtin___clear_cache(reinterpret_cast<char *>(mem), reinterpret_cast<char *>(mem + bytes));
    return b;
}

u32 rounds_offset() {
    static const u32 offset = [] {
        native_block probe;
        return static_cast<u32>(reinterpret_cast<const u8 *>(&probe.rounds) - reinterpret_cast<const u8 *>(&probe));
    }();
    return offset;
}

u32 executions_offset() {
    static const u32 offset = [] {
        native_block probe;
        return static_cast<u32>(reinterpret_cast<const u8 *>(&probe.executions) - reinterpret_cast<const u8 *>(&probe));
    }();
    return offset;
}

native_block::~native_block() {
    if (!allocation) return;
    const size_t bytes = rounded(allocation_bytes);
    const std::lock_guard held(pool_lock);
    code_pool &p = pools[first];
    if (bytes / CLASS < CLASSES) p.free_by_class[bytes / CLASS].push_back(allocation);
    else p.free_large.push_back({bytes, allocation});
    ++freed_allocations;
}

void pool_counts(u64 &reused, u64 &freed) {
    const std::lock_guard held(pool_lock);
    reused = reused_allocations;
    freed = freed_allocations;
}

} // namespace PPC::jit
