// The PowerPC JIT's x86-64 tier: a trace as x86-64 code of its own, made into the same native_block the MIR tier makes
// (its prologue, pins, exits and fault sites), so the engine enters, links, faults and frees it alike. The semantics are
// the interpreter's (ppc_ops.cpp, ppc_fpu.cpp, ppc_vmx.cpp), instruction for instruction.
//
// Pins: r12 the window, r13 the CPU, r14 the run state, r15 the aperture, and on the fixed clock rbx the budget. rax, rcx,
// rdx and xmm0-3 are scratch; the other registers cache guest state, dirty until an exit, a call or an eviction:
// - GPRs, LR, CTR and XER[CA] in general registers, or as a constant known at compile time;
// - FPRs (the low doubleword) and VRs in xmm4-15. A VR lies as the register file keeps it: words in element order, each
//   host-endian;
// - a CR field as the compare that sets it, its byte made only where something reads it. An operand's register about to
//   be written goes to a scratch word of the run state (run_state::spill) first.
// Registers are evicted by their next use, known from a dry pass. Exits, and code few rounds reach, go after the trace,
// each from a copy of the state where it left.
//
// A loop is compiled twice: its first round from the entry, then the round that repeats, which starts from the state the
// first left (registers, constants, a pending compare), so the back edge moves nothing that already lies right.
//
// VMX arithmetic runs in an MXCSR of its own (nearest, denormals zero in and out: VMX's non-Java mode), switched to at the
// first such instruction and back before scalar FP, a call or an exit.
#include "helpers/emu_rdtsc.h"
#include "ppc_jit.h"
#include "x64.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <string_view>

#include "component/cpu/ppc/ci/ppc_ci.h"
#include "component/cpu/ppc/ppc.h"
#include "helpers/jit_guards.h"
#include "helpers/report_unmodelled.h"
#include "helpers/window_segment.h"

namespace PPC::ci {
struct run_state;
}

namespace PPC::jit {

#if defined(__x86_64__)
namespace {
using namespace x64;

// What compiled code calls in C it calls by Win64's convention on every system: arguments in rcx, rdx, r8 and r9 over 32 bytes of
// shadow space, and rsi, rdi and xmm6-15 kept, where it holds guest registers. On Windows that is each function's own; elsewhere it
// is entered through one compiled so (`Which`: one for each function, as two may be of a type).
template<int Which, typename R, typename... A> struct win64_entry {
#if defined(_WIN32)
    static const void *of(R (*f)(A...)) { return reinterpret_cast<const void *>(f); }
#else
    static inline std::atomic<R (*)(A...)> target{};
    [[gnu::ms_abi]] static R enter(A... a) { return target.load(std::memory_order_relaxed)(a...); }
    static const void *of(R (*f)(A...)) {
        target.store(f, std::memory_order_relaxed);
        return reinterpret_cast<const void *>(&enter);
    }
#endif
};
enum { IO_ACCESS, READ_TB, STORE_WAKE, HOST_CALL, HANDLER };
template<int Which, typename R, typename... A> const void *c_entry(R (*f)(A...)) { return win64_entry<Which, R, A...>::of(f); }
const void *io_access_entry(const layout &L) { return c_entry<IO_ACCESS>(reinterpret_cast<u32 (*)(core *, ci::run_state *, u64)>(L.io_access)); }
const void *read_tb_entry(const layout &L) { return c_entry<READ_TB>(reinterpret_cast<u64 (*)(core *)>(L.read_tb)); }

constexpr u8 WIN = R12, CPU = R13, RS = R14, AP = R15, BUD = RBX;
// Places by the core's own offsets: its register is past it (ci::CPU_BIAS).
constexpr mem at(u8 base, u32 disp = 0) { return place(base, base == CPU ? disp - static_cast<u32>(ci::CPU_BIAS) : disp); }
constexpr mem at(u8 base, u8 index, u8 scale, i32 disp) { return place(base, index, scale, base == CPU ? disp - ci::CPU_BIAS : disp); }
// Guest state in general registers, by the fault sites' keys.
constexpr u32 LR = site::KEY_LR, CTR = site::KEY_CTR, CA = site::KEY_CA, KEYS = site::KEYS;
// Guest state in vector registers: VRs 0-127, FPRs from here.
constexpr u32 FPR = 128, VKEYS = 160;
constexpr u32 FPCC = 8; // FPSCR[FPCC], beside the CR's eight fields
constexpr u32 COMPARE_SLOTS = 18, MXCSR_SLOT = 18, QUAD_SLOT = 20;
constexpr u32 VMX_MXCSR = 0x9fc0; // every exception masked, nearest, FTZ and DAZ
constexpr u64 REV32_LO = 0x0405060700010203ull, REV32_HI = 0x0c0d0e0f08090a0bull;
constexpr u64 ABOVE_4GB = 1ull << 32;

inline u32 f_rd(u32 op) { return (op >> 21) & 31; }
inline u32 f_ra(u32 op) { return (op >> 16) & 31; }
inline u32 f_rb(u32 op) { return (op >> 11) & 31; }
inline i64 f_simm(u32 op) { return static_cast<i16>(op & 0xffff); }
inline u64 mask64(u32 mb, u32 me) {
    const u64 from_mb = ~0ull >> mb, to_me = ~0ull << (63 - me);
    return mb <= me ? (from_mb & to_me) : (from_mb | to_me);
}
inline u64 bit(u32 k) { return 1ull << k; }

// A compare's operand: a guest register's current value, a constant, or a word of run_state::spill.
struct ref {
    enum kind_t : u8 { KEY, CONST, SLOT } kind{CONST};
    u8 n{};
    u64 v{};
    bool operator==(const ref &) const = default;
};
// A CR field: in memory; a byte known (SO, from XER, apart); or a compare of integers or of doubles not yet made a byte.
struct field {
    enum kind_t : u8 { MEM, VAL, CMP, FCMP } kind{MEM};
    u8 val{};
    bool sign{}, word{};
    ref a{}, b{};
    bool operator==(const field &) const = default;
};

struct state {
    u8 host[KEYS], key_of[16];
    u64 dirty{}, known{}, upper_zero{}; // by key: memory stale, the value a constant, its upper word zero
    u64 value[KEYS]{};
    field cr[9]{};
    u8 vhost[VKEYS], vkey_of[16];
    u64 vdirty[3]{};
    bool vmx_mode{}, mxcsr_saved{};
    // Calls the trace has followed and not yet come back from (the oldest first): noted for the returns only where it leaves.
    struct call { u64 ea; u32 physical; } calls[4]{};
    u8 calls_n{};
    state() {
        std::memset(host, NOREG, sizeof host), std::memset(key_of, NOREG, sizeof key_of);
        std::memset(vhost, NOREG, sizeof vhost), std::memset(vkey_of, NOREG, sizeof vkey_of);
    }
    bool vis_dirty(u32 k) const { return vdirty[k / 64] >> (k % 64) & 1; }
    void vset_dirty(u32 k, bool on) {
        if (on) vdirty[k / 64] |= bit(k % 64);
        else vdirty[k / 64] &= ~bit(k % 64);
    }
};

// The ways out taken (tier::count_exit).
struct exit_counts {
    enum kind_t : u32 { START, AHEAD, BEHIND, NEAR, FAR, DYNAMIC, NOTED, ENTRIES, KINDS };
    struct one { u64 trace{}, target{}, taken{}; u32 kind{}; u64 before{}; }; // (before: the window's start)
    std::deque<one> all;
    std::mutex lock;
    ~exit_counts() { tell("in all"); }
    // (The counts go on being taken meanwhile: a report.)
    void tell(const char *when) const {
        if (all.empty()) return;
        static constexpr const char *names[KINDS] = {"back to the trace's start", "ahead in the trace itself", "behind in it", "another block of its page",
                                                     "another page", "through a register (returns, calls)", "of them returns by a note", "entries"};
        u64 by[KINDS]{}, sum = 0;
        for (const one &e : all) by[e.kind] += e.taken - e.before, sum += e.kind != ENTRIES && e.kind != NOTED ? e.taken - e.before : 0;
        std::fprintf(stderr, "[ppc-x64 exits] %s: %llu taken of %zu;", when, static_cast<unsigned long long>(sum), all.size());
        for (u32 k = 0; k < KINDS; ++k)
            std::fprintf(stderr, " %s %llu (%.1f%%);", names[k], static_cast<unsigned long long>(by[k]), sum ? 100.0 * static_cast<double>(by[k]) / static_cast<double>(sum) : 0.0);
        std::fprintf(stderr, "\n");
        std::vector<const one *> v;
        for (const one &e : all)
            if (e.taken != e.before && e.kind != ENTRIES) v.push_back(&e);
        std::sort(v.begin(), v.end(), [](const one *x, const one *y) { return x->taken - x->before > y->taken - y->before; });
        for (size_t i = 0; i < v.size() && i < 60; ++i)
            std::fprintf(stderr, "[ppc-x64 exits]   %08llx -> %08llx %s: %llu\n", static_cast<unsigned long long>(v[i]->trace), static_cast<unsigned long long>(v[i]->target),
                         names[v[i]->kind], static_cast<unsigned long long>(v[i]->taken - v[i]->before));
    }
};
exit_counts g_exits;
bool exit_census() {
    static const bool on = std::getenv("XBOX360_JIT_X64_EXITS") != nullptr;
    return on;
}
u64 *exits_taken(u64 trace, u64 target, u32 kind) {
    const std::lock_guard held(g_exits.lock);
    g_exits.all.push_back({trace, target, 0, kind});
    return &g_exits.all.back().taken;
}

// The MSR an interrupt is taken with (core::deliver) in rcx, from the old one in rax: hypervisor state where the LPCR's `lpes` is 0
// (0: always), else as it was. Spends rdx.
void interrupt_msr(assembler &a, const layout &L, u64 lpes) {
    constexpr u64 CLEARED = MSR_IR | MSR_DR | MSR_EE | MSR_RI | MSR_PR | MSR_FP | MSR_VEC | MSR_FE0 | MSR_FE1 | MSR_BE | MSR_SE | MSR_PMM;
    a.mov_imm(RCX, ~CLEARED);
    a.alu(AND, true, RCX, RAX);
    a.mov_imm(RAX, MSR_SF | MSR_HV);
    if (lpes) {
        a.mov(true, RDX, at(CPU, L.shared));
        a.testi(false, at(RDX, L.sh_lpcr_now), static_cast<u32>(lpes));
        const u32 always = a.jcc8(CC_E);
        a.mov_imm(RAX, MSR_SF);
        a.bind8(always);
    }
    a.alu(OR, true, RCX, RAX);
    a.bt(true, RCX, std::countr_zero(MSR_HV));
    const u32 supervisor = a.jcc8(CC_AE);
    a.alui(AND, true, RCX, ~static_cast<i32>(MSR_LE));
    a.bind8(supervisor);
}
constexpr u64 SRR1_FROM_MSR = 0xffffffff80000000ull | 0x07c00000ull | 0xffffull;

// A mode change (sc, rfid, hrfid, mtmsr, mtmsrd), what ci::engine::go_on does for one without leaving native code: the new MSR
// in rcx and PC in rdx, every guest register in memory (the exact layout's budget in the run state). The mode's entry
// (mode_entry) gives its translation context, made this thread's as host_mmu::select_context makes it, its aperture and window,
// and the run state its FP and VMX bits want; then on by the dispatch. With MSR[EE] set and an interrupt perhaps pending
// (irq_hint), this thread's vectors are looked at as the machine does (external_check): the highest above its priority is taken
// here, the mode then the interrupt's. The decrementer's, and an entry not good (any more), go to C with the MSR and PC stored.
// The next block's entry has the guard that lets a kick in.
void *mode_stub(const layout &L) {
    static void *const stub = [&L]() -> void * {
        assembler a;
        label slow, slow_ee, moved_since, top, closed;
        const auto e = [](size_t offset) { return at(R8, static_cast<u32>(offset)); };
        const auto through = [&](void *p) {
            a.mov_imm(RCX, reinterpret_cast<u64>(p));
            a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
            a.jmp_to(at(RCX, static_cast<u32>(-8)));
        };
        a.bind(top);
        a.store(true, at(CPU, L.msr), RCX);
        a.store(true, at(CPU, L.pc), RDX);
        a.testi(false, RCX, static_cast<u32>(MSR_EE));
        if (L.irq_hint) {
            a.jcc(CC_E, closed);
            a.alui8(CMP, at(CPU, L.irq_hint), 0);
            a.jcc(CC_E, closed);
            a.mov(true, R8, at(CPU, L.irq_pending));
            a.test(true, R8, R8);
            a.jcc(CC_E, slow_ee);
            // The hint cleared first (a full barrier), then what it stands for looked at: whatever comes after sets it again.
            a.mov_imm(RAX, 0);
            a.op(0, 0, 0x86, false, RAX, at(CPU, L.irq_hint), 0, true); // xchg, a byte
            a.alui8(CMP, at(CPU, L.dec_pending), 0);
            a.jcc(CC_NE, slow_ee); // (which sets it)
            a.mov(true, RAX, at(R8));
            a.rorx(true, R9, RAX, 32);
            a.andn(false, RAX, R9, RAX);
            a.alui(AND, false, RAX, -2);
            a.jcc(CC_E, closed);
            a.lzcnt(false, R9, RAX);
            a.alui(XOR, false, R9, 31); // the highest vector's number
            a.alui(CMP, false, R9, 31);
            a.jcc(CC_E, closed);
            a.mov(false, R10, R9), a.shi(SHL, false, R10, 2);
            a.mov(true, R8, at(CPU, L.irq_priority));
            a.movzx8(RAX, at(R8));
            a.alu(CMP, false, R10, RAX);
            a.jcc(CC_BE, closed);
            // Taken (core::take_external_interrupt).
            a.store_imm8(at(CPU, L.irq_hint), 1);
            a.mov(true, R8, at(CPU, L.irq_counts));
            a.alui(ADD, true, at(R8, R9, 3, 0), 1);
            a.store(true, at(CPU, L.srr0), RDX);
            a.mov(true, RAX, RCX);
            a.mov_imm(RCX, SRR1_FROM_MSR);
            a.alu(AND, true, RCX, RAX);
            a.store(true, at(CPU, L.srr1), RCX);
            interrupt_msr(a, L, LPCR_LPES0);
            a.alui(ADD, true, at(CPU, L.interrupts_taken), 1);
            a.mov_imm(RDX, 0x500);
            a.jmp(top); // (EE clear now)
            a.bind(closed);
        } else a.jcc(CC_NE, slow_ee);
        // The mode's entry in r8: SF 63, HV 60, PR 14, IR 5, DR 4.
        a.rorx(true, RAX, RCX, 59), a.alui(AND, false, RAX, 16);
        a.rorx(true, R8, RCX, 57), a.alui(AND, false, R8, 8), a.alu(OR, false, RAX, R8);
        a.rorx(true, R8, RCX, 12), a.alui(AND, false, R8, 4), a.alu(OR, false, RAX, R8);
        a.rorx(true, R8, RCX, 4), a.alui(AND, false, R8, 3), a.alu(OR, false, RAX, R8);
        a.shi(SHL, false, RAX, MODE_ENTRY_SHIFT);
        a.mov(true, R8, at(CPU, L.modes));
        a.test(true, R8, R8); // (none: a test harness's core)
        a.jcc(CC_E, slow);
        a.alu(ADD, true, R8, RAX);
        // Good still?
        a.mov_imm(R9, reinterpret_cast<u64>(L.contexts_moved));
        a.mov(true, RAX, at(R9));
        a.alu(CMP, true, RAX, e(offsetof(mode_entry, moved)));
        a.jcc(CC_NE, slow);
        a.mov(true, R10, e(offsetof(mode_entry, changes_at)));
        a.mov(true, RAX, at(R10));
        a.alu(CMP, true, RAX, e(offsetof(mode_entry, changes)));
        a.jcc(CC_NE, slow);
        a.mov(true, R10, e(offsetof(mode_entry, stale_at)));
        a.alui8(CMP, at(R10), 0);
        a.jcc(CC_NE, slow);
        // A PC above 4 GB: a key, where this mode folds one.
        a.mov(true, RAX, RDX);
        a.shi(SHR, true, RAX, 32);
        const u32 plain = a.jcc8(CC_E);
        a.alui8(CMP, e(offsetof(mode_entry, fold_here)), 0);
        a.jcc(CC_E, slow);
        a.mov_imm(RAX, ~0xff'7fff'ffffull);
        a.test(true, RAX, RDX);
        a.jcc(CC_NE, slow);
        a.bind8(plain);
        // The context.
        a.mov(true, R10, e(offsetof(mode_entry, record)));
        a.mov(true, R11, e(offsetof(mode_entry, context)));
        a.mov(true, RSI, at(R10));
        a.alu(CMP, true, RSI, R11);
        label same;
        a.jcc(CC_E, same);
        a.op(0, 0, 0x87, true, R11, at(R10)); // xchg
        a.mov(true, RAX, at(R9));
        a.alu(CMP, true, RAX, e(offsetof(mode_entry, moved)));
        a.jcc(CC_NE, moved_since);
        for (u32 k = 0; k < sizeof(mode_entry::mirrors); k += 16)
            a.vload(0, e(offsetof(mode_entry, mirrors) + k)), a.vstore(at(R10, 8 + k), 0);
        a.mov_imm(RAX, reinterpret_cast<u64>(L.context_clock));
        a.mov(true, RAX, at(RAX));
        a.mov(true, RSI, e(offsetof(mode_entry, last_use)));
        a.store(true, at(RSI), RAX);
        a.bind(same);
        // The host thread's state.
        a.mov(true, R11, e(offsetof(mode_entry, thread)));
        a.mov(true, RAX, e(offsetof(mode_entry, key)));
        a.store(true, at(R11, L.th_key), RAX);
        a.mov(true, AP, e(offsetof(mode_entry, aperture)));
        a.store(true, at(R11, L.th_aperture), AP);
        a.mov(true, RSI, e(offsetof(mode_entry, window)));
        a.store(true, at(R11, L.th_window), RSI);
        a.alui(ADD, true, at(R11, L.th_native_modes), 1);
        // The run state: edi = FP off | VMX off << 1 (ci::fp_off and vec_off).
        a.mov(false, RDI, RCX), a.not_(false, RDI), a.shi(SHR, false, RDI, 13), a.alui(AND, false, RDI, 1);
        a.mov(false, RAX, at(CPU, L.fpscr)), a.alui(AND, false, RAX, static_cast<i32>(L.fp_off_bits));
        a.alui(ADD, false, RAX, 7), a.shi(SHR, false, RAX, 3), a.alu(OR, false, RDI, RAX); // 1 where any is set
        a.mov(false, RAX, RCX), a.shi(SHR, false, RAX, 9);  // MSR[VEC] at VSCR[NJ]'s bit
        a.alu(AND, false, RAX, at(CPU, L.vscr)), a.not_(false, RAX);
        a.shi(SHR, false, RAX, 16), a.alui(AND, false, RAX, 1);
        a.lea(false, RDI, at(RDI, RAX, 1, 0));
        a.mov(true, R9, at(R8, RDI, 3, static_cast<i32>(offsetof(mode_entry, states))));
        a.alu(CMP, true, R9, RS);
        label keep;
        a.jcc(CC_E, keep);
        for (u32 field : {L.rs_budget, L.rs_ram, L.rs_m, RS_ENTRY_SP, RS_ENTRY_LR}) a.mov(true, RAX, at(RS, field)), a.store(true, at(R9, field), RAX);
        a.store_imm8(at(R9, L.rs_exit), 0);
        a.store_imm(false, at(R9, L.rs_left_op), 0);
        a.store(true, at(R11, L.th_active), R9);
        a.store(true, at(R11, L.th_last), R9);
        a.mov(true, RS, R9);
        a.bind(keep);
        a.store_imm(true, at(RS, L.rs_at), 0);
        a.store(true, at(RS, L.rs_aperture), AP);
        a.store(true, at(RS, L.rs_window), RSI);
        if (g_window_segment != window_segment::none) a.write_base(g_window_segment == window_segment::gs, RSI);
        a.movzx16(RAX, e(offsetof(mode_entry, fold)));
        a.store16(at(RS, L.rs_fold), RAX);
        // The dispatch.
        a.mov(false, RAX, RDX);
        a.mov(true, RCX, at(AP, RAX, 1, 0));
        a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
        a.jmp_to(at(RCX, static_cast<u32>(-8)));

        a.bind(moved_since);
        a.store(true, at(R10), RSI);
        a.bind(slow);
        through(L.go_mode);
        a.bind(slow_ee);
        through(L.go_ee);
        return a.too_far ? nullptr : pool_keep(a.b.data(), a.b.size());
    }();
    return stub;
}

} // namespace
// XBOX360_RETURN_NOTES=2 (a test): each return by a note looked up in the aperture too. The same code; a note not linked yet; other
// native code, the last such one's address, the note's code and the aperture's; no native code there.
u64 note_checks[7]{};
static bool notes_checked() {
    static const bool on = std::getenv("XBOX360_RETURN_NOTES") && std::getenv("XBOX360_RETURN_NOTES")[0] == '2';
    return on;
}
const void *by_table_stub() {
    static const void *const stub = []() -> const void * {
        assembler a;
        a.mov(true, RCX, at(AP, RAX, 1, 0));
        a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
        a.jmp_to(at(RCX, static_cast<u32>(-8)));
        a.finish();
        return pool_keep(a.b.data(), a.b.size());
    }();
    return stub;
}
void exit_window(bool begins) {
    if (!exit_census()) return;
    const std::lock_guard held(g_exits.lock);
    if (begins)
        for (auto &e : g_exits.all) e.before = e.taken;
    else g_exits.tell("in the profile's window");
}
namespace {

// What a slow path's code is made by, once the trace's own is: a small lambda, kept in place.
struct closure {
    alignas(8) unsigned char held[112];
    void (*run)(void *){};
    template<class F>
    void set(const F &f) {
        static_assert(sizeof(F) <= sizeof held && alignof(F) <= 8 && std::is_trivially_copyable_v<F> && std::is_trivially_destructible_v<F>);
        new (held) F(f);
        run = [](void *p) { (*static_cast<F *>(p))(); };
    }
    void operator()() { run(held); }
};
// Things whose addresses stay while more are added, their memory kept when cleared.
template<class T, size_t EACH>
struct chunks {
    std::vector<std::unique_ptr<T[]>> blocks;
    size_t n{};
    T &add() {
        if (n == blocks.size() * EACH) blocks.push_back(std::make_unique<T[]>(EACH));
        T &t = (*this)[n];
        ++n;
        return t;
    }
    T &operator[](size_t i) { return blocks[i / EACH][i % EACH]; }
    [[nodiscard]] size_t size() const { return n; }
    void clear() { n = 0; }
};
// A place several ways come to, a trace's repeating round or a region's block: the state each way brings there, and what an
// earlier pass found that not all of them hold. (Of a region's block with one way in: the state that way has.)
struct join {
    label at;
    bool made{}, laid{};
    u8 units{}; // the units' guards every way there has stored (tier::units_on)
    u8 units_off{};
    u64 known_off{}, upper_off{}, dirty_on{}, vdirty_on[3]{};
    u32 cr_off{};
    state st;
    void forget() { units_off = 0, known_off = upper_off = dirty_on = vdirty_on[0] = vdirty_on[1] = vdirty_on[2] = 0, cr_off = 0; }
};
struct cold {
    label from;
    state st;
    u32 seg{}, now{};
    u64 cia{};
    closure f;
};
// A compile's, kept for the next one.
struct workspace {
    assembler a;
    chunks<cold, 32> colds;
    chunks<label, 64> labels;
    chunks<state, 8> kept;
    // Where each key is used: (key, instruction) as the first pass meets them; then by key, in order (from[k] to from[k + 1]),
    // with the place each key's last look ended at.
    std::vector<std::pair<u32, u32>> met;
    std::vector<u32> at;
    std::array<u32, KEYS + VKEYS + 1> from;
    std::array<u32, KEYS + VKEYS> last, look;
    std::vector<u8> sites; // packed_sites
    join loop;                // a trace's repeating round
    chunks<join, 16> joins;   // a region's blocks
    std::vector<u32> weights; // each key's, for a place (tier::weigh)
    std::vector<u8> depths;   // each instruction's block's (block_flow::depth)
    cold unkept; // for passes that are not the last one
    label spent; // (trace::first)
};
struct workspaces {
    std::mutex lock;
    std::vector<std::unique_ptr<workspace>> idle;
} g_workspaces;
struct held_workspace {
    std::unique_ptr<workspace> at;
    held_workspace() {
        {
            const std::lock_guard held(g_workspaces.lock);
            if (!g_workspaces.idle.empty()) at = std::move(g_workspaces.idle.back()), g_workspaces.idle.pop_back();
        }
        if (!at) at = std::make_unique<workspace>();
    }
    ~held_workspace() {
        const std::lock_guard held(g_workspaces.lock);
        g_workspaces.idle.push_back(std::move(at));
    }
    held_workspace(const held_workspace &) = delete;
    held_workspace &operator=(const held_workspace &) = delete;
};

// The fault sites of one compile as bytes, one after the other: few are ever asked for (native_block::packed), and a `site` is
// 224 bytes and up to three lists. Each: `head`; the host register of each dirty general key, in the keys' order (or
// site::CONSTANT); the values of those that are constants; the compares; the fcmps; the vector registers' keys, then theirs.
struct packed_sites {
    struct head {
        u64 dirty; // (the general keys; the CR fields' are the compares')
        u32 code_offset;
        u16 instruction, segment;
        u8 constants, compares, fp_compares, vectors;
    };
    std::vector<u8> &to;
    template<class T> void put(const T &v) {
        static_assert(std::is_trivially_copyable_v<T>);
        const size_t at = to.size();
        to.resize(at + sizeof(T));
        std::memcpy(to.data() + at, &v, sizeof(T));
    }
    static void unpack(const u8 *from, const u8 *end, std::vector<site> &out) {
        const auto take = [&](auto &v) { std::memcpy(&v, from, sizeof v), from += sizeof v; };
        while (from < end) {
            head h;
            take(h);
            site &x = out.emplace_back();
            x.code_offset = h.code_offset, x.instruction = h.instruction, x.segment = h.segment, x.dirty = h.dirty;
            std::memset(x.host, site::NONE, sizeof x.host);
            for (u64 left = h.dirty; left; left &= left - 1) take(x.host[std::countr_zero(left)]);
            if (h.constants)
                for (u64 left = h.dirty; left; left &= left - 1)
                    if (const u32 k = static_cast<u32>(std::countr_zero(left)); x.host[k] == site::CONSTANT) take(x.constants.emplace_back(static_cast<u8>(k), 0).second);
            for (u32 i = 0; i < h.compares; ++i) {
                site::compare &c = x.compares.emplace_back();
                take(c);
                x.host[c.key] = site::COMPARE, x.dirty |= bit(c.key);
            }
            for (u32 i = 0; i < h.fp_compares; ++i) take(x.fp_compares.emplace_back());
            x.vcount = h.vectors;
            for (u32 i = 0; i < h.vectors; ++i) take(x.vkey[i]);
            for (u32 i = 0; i < h.vectors; ++i) take(x.vhost[i]);
        }
    }
};

struct tier {
    enum class result { done, end_before, end_after, follow, back };

    const layout &L;
    const trace &t;
    const bool sf, free;
    const bool wakes; // a store-conditional that stored calls PPC::store_wake
    held_workspace holding;
    workspace &w = *holding.at;
    assembler &a = w.a;
    state s;

    // From the passes before: each segment's instructions, where each key is used (workspace::at), the guard page.
    std::vector<u32> counts;
    bool have_uses{}, uses_fp{}, uses_vec{}, fp_used{}, vec_used{}, went_back{}, final{}, peel{};
    u32 length{};
    guard page{G_EVENT};
    bool unit_guards{}, fp_on{}, vec_on{}, vec_moves{}; // the units' guards before their first instruction (UNIT_GUARD), those stored so far
    bool guarded{};

    // The loop's repeating round: the state at its head (w.loop).
    int round{};
    label head_at;
    bool again{}, weaken_all{};

    // A region's (trace::flow): its blocks' states, how many ways come to each, their first instructions; whether the code just
    // made runs into the next block.
    const bool region;
    chunks<join, 16> &joins = w.joins;
    std::vector<u16> ways;
    std::vector<u32> starts;
    bool falls{};
    std::vector<std::pair<u32, u32>> ways_in; // the ways in where calls return: their blocks, and where their code is

    // Where it is.
    u32 seg{}, now{}, ended_at{};
    u64 cia{};
    bool has_follow{}, loop_back{};
    u64 follow_ea{}, trace_start{};
    io_spec cur_spec{};
    std::vector<native_block::segment> segs;
    u32 n{};
    std::vector<u8> &sites = w.sites;
    std::vector<native_block::link> links;
    bool linking{};

    u16 locked{}, vlocked{};
    u32 stamp{};
    std::array<u32, KEYS + VKEYS> stamps{};

    chunks<cold, 32> &colds = w.colds;
    chunks<label, 64> &labels = w.labels;
    chunks<state, 8> &kept = w.kept;
    cold &unkept = w.unkept;

    // The segment whose base the window is (window_segment.h), 0 none: in 32-bit mode, where every address is a 32-bit sum.
    const u8 segment;

    tier(const layout &l, const trace &tr, bool mode64, bool free_layout)
        : L(l), t(tr), sf(mode64), free(free_layout), wakes(tr.sites_into ? tr.wakes : PPC::store_wake_mask != nullptr), region(!tr.flow.empty()), segment(mode64 || tr.keyed ? u8{0} : static_cast<u8>(g_window_segment)) {
        if (!t.first) w.met.clear(), w.last.fill(0);
        w.loop.forget();
        if (!region) return;
        ways.assign(t.flow.size(), 0), ways[0] = 1;
        joins.clear(), w.depths.clear();
        for (const block_flow &f : t.flow) {
            joins.add().forget();
            for (const i32 to : {f.taken, f.next})
                if (to >= 0) ++ways[static_cast<size_t>(to)];
        }
        for (size_t i = 1; i < t.flow.size(); ++i) ways[i] += t.flow[i].entry;
    }

    // ---- Registers ----
    u16 gpr_pool() const {
        const u16 base = 1u << RSI | 1u << RDI | 1u << RBP | 1u << R8 | 1u << R9 | 1u << R10 | 1u << R11;
        return free ? base | 1u << RBX : base; // (free running keeps no budget)
    }
    static constexpr u16 xmm_pool() { return 0xfff0; }
    void touch(u32 key) {
        stamps[key] = ++stamp;
        if (!final && w.last[key] != now + 1) w.last[key] = now + 1, w.met.emplace_back(key, now);
    }
    // How far off a key's next use is.
    u32 next_use(u32 key) const {
        if (!have_uses) return ~0u - stamps[key];
        // (From where the last look ended: the instructions are gone through in order but for the slow paths'.)
        const u32 first = w.from[key], end = w.from[key + 1];
        u32 i = w.look[key];
        while (i > first && w.at[i - 1] > now) --i;
        while (i < end && w.at[i] <= now) ++i;
        w.look[key] = i;
        if (i < end) return w.at[i];
        return went_back && first < end ? length + w.at[first] : ~0u;
    }
    // The first pass's uses by key.
    void sort_uses() {
        w.from.fill(0);
        for (const auto &[key, at] : w.met) ++w.from[key + 1];
        for (u32 k = 0; k < KEYS + VKEYS; ++k) w.from[k + 1] += w.from[k];
        std::copy_n(w.from.begin(), KEYS + VKEYS, w.look.begin());
        w.at.resize(w.met.size());
        for (const auto &[key, at] : w.met) w.at[w.look[key]++] = at;
        std::copy_n(w.from.begin(), KEYS + VKEYS, w.look.begin());
        have_uses = true;
    }
    u32 use_count(u32 key) const { return w.from[key + 1] - w.from[key]; }
    bool used_later(u32 key) const { return !have_uses || next_use(key) != ~0u; }

    mem gpr_at(u32 k) const { return at(CPU, k == LR ? L.lr : k == CTR ? L.ctr : L.gpr + 8 * k); }
    mem v_at(u32 k) const { return at(CPU, k >= FPR ? L.fpr + 8 * (k - FPR) : L.vr + 16 * k); }
    mem crf_at(u32 f) const { return at(CPU, L.crf + f); }
    mem slot(u32 i) const { return at(RS, L.rs_spill + 8 * i); }

    // A key's register to memory. (CA's, into XER, spends the register and the flags.)
    void store_key(u32 k, u8 r) {
        if (k != CA) return a.store(true, gpr_at(k), r);
        a.shi(SHL, false, r, 29);
        a.alui(AND, false, at(CPU, L.xer), static_cast<i32>(~(1u << 29)));
        a.alu_mem(OR, false, at(CPU, L.xer), r);
    }
    void store_known(u32 k, u64 v) {
        if (k == CA) {
            if (v) a.alui(OR, false, at(CPU, L.xer), 1 << 29);
            else a.alui(AND, false, at(CPU, L.xer), static_cast<i32>(~(1u << 29)));
        } else if (fits32(static_cast<i64>(v))) a.store_imm(true, gpr_at(k), static_cast<i32>(v));
        else a.mov_imm_flags(RAX, v), a.store(true, gpr_at(k), RAX);
    }
    void load_key(u32 k, u8 r) {
        if (k != CA) return a.mov(true, r, gpr_at(k));
        a.mov(false, r, at(CPU, L.xer));
        a.shi(SHR, false, r, 29);
        a.alui(AND, false, r, 1);
    }
    void bind_key(u32 k, u8 r) { s.host[k] = r, s.key_of[r] = static_cast<u8>(k); }
    void unbind_key(u32 k) {
        if (s.host[k] == NOREG) return;
        s.key_of[s.host[k]] = NOREG;
        s.host[k] = NOREG;
    }
    void evict(u8 r) {
        const u32 k = s.key_of[r];
        if (s.dirty & bit(k) && !(s.known & bit(k))) store_key(k, r), s.dirty &= ~bit(k);
        unbind_key(k);
    }
    // A register held for this instruction only.
    u8 alloc() {
        static constexpr u8 order[] = {RSI, RDI, RBX, RBP, R8, R9, R10, R11};
        const u16 pool = gpr_pool() & ~locked;
        u8 best = NOREG;
        u64 far = 0;
        for (u8 r : order) {
            if (!(pool >> r & 1)) continue;
            const u8 k = s.key_of[r];
            if (k == NOREG) {
                best = r;
                break;
            }
            const u64 d = 2ull * next_use(k) + (s.dirty & bit(k) && !(s.known & bit(k)) ? 0 : 1);
            if (best == NOREG || d > far) best = r, far = d;
        }
        if (s.key_of[best] != NOREG) evict(best);
        locked |= 1u << best;
        return best;
    }
    // The register holding a key's value.
    u8 use(u32 k) {
        touch(k);
        u8 h = s.host[k];
        if (h == NOREG) {
            h = alloc();
            if (s.known & bit(k)) a.mov_imm_flags(h, s.value[k]);
            else load_key(k, h);
            bind_key(k, h);
        }
        locked |= 1u << h;
        return h;
    }
    // The same, or the key's memory where nothing after this reads it.
    opnd rm(u32 k) {
        if (s.host[k] == NOREG && !(s.known & bit(k)) && !used_later(k)) return touch(k), opnd(gpr_at(k));
        return use(k);
    }
    // A key's register, the key about to be written from it: its old value stays there until commit().
    u8 pick(u32 k) {
        touch(k);
        before_write(k);
        u8 h = s.host[k];
        if (h == NOREG) h = alloc();
        locked |= 1u << h;
        return h;
    }
    void commit(u32 k, u8 h, bool upper_zero = false) {
        if (s.host[k] != h) unbind_key(k), bind_key(k, h);
        s.dirty |= bit(k);
        s.known &= ~bit(k);
        set_upper(k, upper_zero);
    }
    void set_upper(u32 k, bool zero) { s.upper_zero = zero ? s.upper_zero | bit(k) : s.upper_zero & ~bit(k); }
    // A register to write a key's new value to (sources used before this keep theirs until it is written).
    u8 def(u32 k, bool upper_zero = false) {
        const u8 h = pick(k);
        commit(k, h, upper_zero);
        return h;
    }
    void set_known(u32 k, u64 v) {
        touch(k);
        before_write(k);
        unbind_key(k);
        s.known |= bit(k), s.dirty |= bit(k);
        s.value[k] = v;
        set_upper(k, !(v >> 32));
    }
    bool is_known(u32 k) const { return s.known & bit(k); }
    bool upper(u32 k) const { return s.upper_zero & bit(k); }
    void copy(u32 to, u32 from) {
        if (to == from) return;
        if (is_known(from)) return touch(from), set_known(to, s.value[from]);
        const bool zero = upper(from);
        const u8 x = use(from), d = def(to, zero);
        a.mov(true, d, x);
    }

    // Before a key is written: a compare holding it keeps the old value in a scratch word. (Neither the flags nor a
    // general scratch register changes: xmm3 is this function's alone.)
    void before_write(u32 k) {
        const auto holds = [&](const ref &r) { return r.kind == ref::KEY && r.n == k; };
        bool any = false;
        for (const field &c : s.cr) any = any || ((c.kind == field::CMP || c.kind == field::FCMP) && (holds(c.a) || holds(c.b)));
        if (!any) return;
        ref to;
        if (k < KEYS && is_known(k)) to = {ref::CONST, 0, s.value[k]};
        else {
            u32 taken = 0;
            for (const field &c : s.cr) {
                if (c.a.kind == ref::SLOT) taken |= 1u << c.a.n;
                if (c.b.kind == ref::SLOT) taken |= 1u << c.b.n;
            }
            to = {ref::SLOT, static_cast<u8>(std::countr_one(taken)), 0};
            if (k >= FPR) {
                u8 x = s.vhost[k];
                if (x == NOREG) x = 3, a.vload64(3, v_at(k));
                a.vstore64(slot(to.n), x);
            } else if (s.host[k] != NOREG) a.store(true, slot(to.n), s.host[k]);
            else a.vload64(3, gpr_at(k)), a.vstore64(slot(to.n), 3);
        }
        for (field &c : s.cr) {
            if (holds(c.a)) c.a = to;
            if (holds(c.b)) c.b = to;
        }
    }

    // ---- Vector registers ----
    void vstore_key(u32 k, u8 x) {
        if (k >= FPR) a.vstore64(v_at(k), x);
        else a.vstore(v_at(k), x);
    }
    void vload_key(u32 k, u8 x) {
        if (k >= FPR) a.vload64(x, v_at(k));
        else a.vload(x, v_at(k));
    }
    void vbind(u32 k, u8 x) { s.vhost[k] = x, s.vkey_of[x] = static_cast<u8>(k); }
    void vunbind(u32 k) {
        if (s.vhost[k] == NOREG) return;
        s.vkey_of[s.vhost[k]] = NOREG;
        s.vhost[k] = NOREG;
    }
    u8 valloc() {
        u8 best = NOREG;
        u64 far = 0;
        for (u8 x = 4; x < 16; ++x) {
            if (vlocked >> x & 1) continue;
            const u8 k = s.vkey_of[x];
            if (k == NOREG) {
                best = x;
                break;
            }
            const u64 d = 2ull * next_use(KEYS + k) + (s.vis_dirty(k) ? 0 : 1);
            if (best == NOREG || d > far) best = x, far = d;
        }
        if (const u8 k = s.vkey_of[best]; k != NOREG) {
            if (s.vis_dirty(k)) vstore_key(k, best), s.vset_dirty(k, false);
            vunbind(k);
        }
        vlocked |= 1u << best;
        return best;
    }
    u8 vuse(u32 k) {
        touch(KEYS + k);
        u8 x = s.vhost[k];
        if (x == NOREG) x = valloc(), vload_key(k, x), vbind(k, x);
        vlocked |= 1u << x;
        return x;
    }
    u8 vpick(u32 k) {
        touch(KEYS + k);
        if (k >= FPR) before_write(k);
        u8 x = s.vhost[k];
        if (x == NOREG) x = valloc();
        vlocked |= 1u << x;
        return x;
    }
    void vcommit(u32 k, u8 x) {
        if (s.vhost[k] != x) vunbind(k), vbind(k, x);
        s.vset_dirty(k, true);
    }
    u8 vdef(u32 k) {
        const u8 x = vpick(k);
        vcommit(k, x);
        return x;
    }

    // ---- MXCSR ----
    void scalar_mode() {
        if (s.vmx_mode) a.vldmxcsr(slot(MXCSR_SLOT)), s.vmx_mode = false;
    }
    void vector_mode() {
        if (s.vmx_mode) return;
        if (!s.mxcsr_saved) a.vstmxcsr(slot(MXCSR_SLOT)), s.mxcsr_saved = true;
        a.vldmxcsr(a.k32(VMX_MXCSR));
        s.vmx_mode = true;
    }

    // ---- The condition register ----
    void set_compare(u32 f, ref x, ref y, bool sign, bool word) {
        for (ref *r : {&x, &y})
            if (r->kind == ref::KEY && is_known(r->n)) *r = {ref::CONST, 0, s.value[r->n]};
        if (x.kind == ref::CONST && y.kind == ref::CONST) {
            u64 p = x.v, q = y.v;
            if (word) {
                p = sign ? static_cast<u64>(static_cast<i64>(static_cast<i32>(p))) : static_cast<u32>(p);
                q = sign ? static_cast<u64>(static_cast<i64>(static_cast<i32>(q))) : static_cast<u32>(q);
            }
            const bool lt = sign ? static_cast<i64>(p) < static_cast<i64>(q) : p < q;
            s.cr[f] = {field::VAL, static_cast<u8>(p == q ? 2 : lt ? 8 : 4)};
            return;
        }
        s.cr[f] = {field::CMP, 0, sign, word, x, y};
    }
    static ref key(u32 k) { return {ref::KEY, static_cast<u8>(k), 0}; }
    static ref constant(u64 v) { return {ref::CONST, 0, v}; }
    // Rc=1: CR0 from the result, in the mode's width.
    void record(u32 k) { set_compare(0, key(k), constant(0), true, !sf); }

    // The operands of a field's compare into registers where they are used again.
    void ready(const field &c) {
        if (c.kind == field::FCMP) scalar_mode();
        for (const ref &r : {c.a, c.b}) {
            if (r.kind != ref::KEY) continue;
            if (r.n >= FPR) {
                if (used_later(KEYS + r.n) || s.vhost[r.n] != NOREG) vuse(r.n);
            } else if (used_later(r.n) || s.host[r.n] != NOREG) use(r.n);
        }
    }
    // The flags of a field's integer compare. (rax and rcx scratch.)
    void compare_flags(const field &c) {
        const bool w = !c.word;
        struct operand { bool k; u64 v; opnd o; };
        const auto resolve = [&](const ref &r) -> operand {
            if (r.kind == ref::CONST) return {true, r.v, RAX};
            if (r.kind == ref::SLOT) return {false, 0, slot(r.n)};
            if (is_known(r.n)) return {true, s.value[r.n], RAX};
            if (s.host[r.n] != NOREG) return {false, 0, s.host[r.n]};
            return {false, 0, gpr_at(r.n)};
        };
        operand x = resolve(c.a);
        const operand y = resolve(c.b);
        if (x.k) a.mov_imm(RAX, x.v), x = {false, 0, RAX};
        if (y.k) {
            const i64 v = c.word ? static_cast<i32>(y.v) : static_cast<i64>(y.v);
            if (!v && !x.o.is_mem) a.test(w, x.o.r, x.o.r);
            else if (fits32(v)) a.alui(CMP, w, x.o, static_cast<i32>(v));
            else a.mov_imm(RCX, static_cast<u64>(v)), a.op(0, 0, 0x39, w, RCX, x.o);
        } else if (x.o.is_mem && y.o.is_mem) a.mov(w, RAX, x.o), a.alu(CMP, w, RAX, y.o);
        else if (x.o.is_mem) a.op(0, 0, 0x39, w, y.o.r, x.o);
        else a.alu(CMP, w, x.o.r, y.o);
    }
    // The flags of a field's compare of doubles, as vucomisd a, b sets them (swapped: b, a).
    void compare_doubles(const field &c, bool swapped = false) {
        const auto resolve = [&](const ref &r) -> opnd {
            if (r.kind == ref::SLOT) return slot(r.n);
            return s.vhost[r.n] != NOREG ? opnd(s.vhost[r.n]) : opnd(v_at(r.n));
        };
        opnd x = resolve(swapped ? c.b : c.a);
        const opnd y = resolve(swapped ? c.a : c.b);
        if (x.is_mem) a.vload64(0, x.m), x = opnd(u8{0});
        a.vex(1, 1, 0x2e, false, false, x.r, 0, y);
    }
    // A pending field's byte into eax (rcx scratch).
    void field_byte(const field &c) {
        if (c.kind == field::FCMP) {
            compare_doubles(c);
            a.mov_imm_flags(RAX, 4);
            a.mov_imm_flags(RCX, 8), a.cmov(CC_B, false, RAX, RCX);
            a.mov_imm_flags(RCX, 2), a.cmov(CC_E, false, RAX, RCX);
            a.mov_imm_flags(RCX, 1), a.cmov(CC_P, false, RAX, RCX);
            return;
        }
        if (c.kind == field::VAL) a.mov_imm_flags(RAX, c.val);
        else {
            compare_flags(c);
            a.mov_imm_flags(RAX, 2);
            a.mov_imm_flags(RCX, 4), a.cmov(c.sign ? CC_G : CC_A, false, RAX, RCX);
            a.mov_imm_flags(RCX, 8), a.cmov(c.sign ? CC_L : CC_B, false, RAX, RCX);
        }
        a.mov(false, RCX, at(CPU, L.xer));
        a.shi(SHR, false, RCX, 31);
        a.alu(OR, false, RAX, RCX);
    }
    void store_fpcc() { // from eax
        a.shi(SHL, false, RAX, 12);
        a.mov(false, RCX, at(CPU, L.fpscr));
        a.alui(AND, false, RCX, static_cast<i32>(~0xf000u));
        a.alu(OR, false, RCX, RAX);
        a.store(false, at(CPU, L.fpscr), RCX);
    }
    // Every pending field chosen by `which` (bit f; bit 8 FPCC) into memory.
    void settle(u32 which) {
        for (u32 f = 0; f < 8; ++f) {
            if (!(which >> f & 1) || s.cr[f].kind == field::MEM) continue;
            if (s.cr[f].kind == field::FCMP) scalar_mode();
            field_byte(s.cr[f]);
            a.store8(crf_at(f), RAX);
            if (which >> FPCC & 1 && s.cr[FPCC].kind != field::MEM && s.cr[FPCC] == s.cr[f]) store_fpcc(), s.cr[FPCC] = {};
            s.cr[f] = {};
        }
        if (which >> FPCC & 1 && s.cr[FPCC].kind != field::MEM) scalar_mode(), field_byte(s.cr[FPCC]), store_fpcc(), s.cr[FPCC] = {};
    }
    // Jumps to l where CR bit bi is `want`. (The field's operands readied before; rax, rcx scratch.)
    void jump_bit(u32 bi, bool want, label &l) {
        const field &c = s.cr[bi >> 2];
        const u32 b = bi & 3;
        const auto jump = [&](u8 set) { a.jcc(want ? set : inverse(set), l); };
        if (c.kind == field::MEM) return a.testi8(crf_at(bi >> 2), static_cast<u8>(8 >> b)), jump(CC_NE);
        if (c.kind == field::FCMP) {
            compare_doubles(c, b == 0);
            if (b == 0 || b == 1) return jump(CC_A);
            if (b == 3) return jump(CC_P);
            if (!want) return a.jcc(CC_P, l), a.jcc(CC_NE, l);
            const u32 unordered = a.jcc8(CC_P);
            a.jcc(CC_E, l);
            return a.bind8(unordered);
        }
        if (b == 3) return a.testi(false, at(CPU, L.xer), 0x80000000u), jump(CC_NE);
        if (c.kind == field::VAL) {
            if (((c.val >> (3 - b)) & 1) == want) a.jmp(l);
            return;
        }
        compare_flags(c);
        jump(b == 2 ? CC_E : b == 0 ? (c.sign ? CC_L : CC_B) : (c.sign ? CC_G : CC_A));
    }

    // ---- Fault sites ----
    // Before an access's instruction: where each dirty piece of guest state is.
    void note_site(u32 instruction) {
        if (!final || (t.first && !t.sites_into)) return;
        packed_sites into{sites};
        const size_t start = sites.size();
        const u64 constants = s.dirty & s.known;
        into.put(packed_sites::head{s.dirty, a.pos(), static_cast<u16>(instruction), static_cast<u16>(seg), static_cast<u8>(std::popcount(constants)), 0, 0, 0});
        for (u64 left = s.dirty; left; left &= left - 1) {
            const u32 k = static_cast<u32>(std::countr_zero(left));
            into.put(constants & bit(k) ? site::CONSTANT : s.host[k]);
        }
        for (u64 left = constants; left; left &= left - 1) into.put(s.value[std::countr_zero(left)]);
        u8 compares = 0, fp_compares = 0, vectors = 0;
        struct place { u8 where, base; i32 disp; u64 v; };
        const auto resolve = [&](const ref &r) -> place {
            const auto home = [](const mem &m) { return place{site::HOME, m.base, m.disp, 0}; };
            if (r.kind == ref::CONST) return {site::CONSTANT, 0, 0, r.v};
            if (r.kind == ref::SLOT) return home(slot(r.n));
            if (r.n >= FPR) return s.vhost[r.n] != NOREG ? place{s.vhost[r.n], 0, 0, 0} : home(v_at(r.n));
            if (is_known(r.n)) return {site::CONSTANT, 0, 0, s.value[r.n]};
            return s.host[r.n] != NOREG ? place{s.host[r.n], 0, 0, 0} : home(gpr_at(r.n));
        };
        for (u32 f = 0; f < 9; ++f) {
            const field &c = s.cr[f];
            if (c.kind == field::MEM || c.kind == field::FCMP) continue;
            const place p = resolve(c.a), q = resolve(c.b);
            site::compare y;
            y.key = static_cast<u8>(site::KEY_CR + f);
            if (c.kind == field::VAL) y.a = y.b = site::CONSTANT, y.is_signed = true, y.ka = c.val == 4, y.kb = c.val == 8;
            else {
                y.a = p.where, y.b = q.where, y.is_signed = c.sign, y.word = c.word, y.ka = p.v, y.kb = q.v;
                y.base_a = p.base, y.base_b = q.base, y.disp_a = p.disp, y.disp_b = q.disp;
            }
            into.put(y), ++compares;
        }
        for (u32 f = 0; f < 9; ++f) {
            const field &c = s.cr[f];
            if (c.kind != field::FCMP) continue;
            const place p = resolve(c.a), q = resolve(c.b);
            into.put(site::fp_compare{static_cast<u8>(f), p.where, q.where, p.base, q.base, p.disp, q.disp}), ++fp_compares;
        }
        u8 held[16];
        for (u8 r = 0; r < 16; ++r)
            if (const u8 k = s.vkey_of[r]; k != NOREG && s.vis_dirty(k)) into.put(k), held[vectors++] = r;
        for (u8 i = 0; i < vectors; ++i) into.put(held[i]);
        packed_sites::head h;
        std::memcpy(&h, &sites[start], sizeof h);
        h.compares = compares, h.fp_compares = fp_compares, h.vectors = vectors;
        std::memcpy(&sites[start], &h, sizeof h);
    }

    // ---- Ways out ----
    // Code after the trace, from the state here. (Its label jumped to with nothing changed in between.)
    template<class F>
    cold &later(const F &f) {
        cold &c = final ? colds.add() : unkept;
        c.from.reset();
        if (final) c.st = s, c.seg = seg, c.now = now, c.cia = cia, c.f.set(f);
        return c;
    }
    label &make_label() {
        label &l = labels.add();
        l.reset();
        return l;
    }

    // All guest state into memory; what the registers hold stays (but CA's).
    void write_back() {
        scalar_mode();
        settle(0x1ff);
        for (u64 left = s.dirty; left; left &= left - 1) {
            const u32 k = static_cast<u32>(std::countr_zero(left));
            if (is_known(k)) store_known(k, s.value[k]);
            else store_key(k, s.host[k]);
            if (k == CA) unbind_key(k);
        }
        s.dirty = 0;
        for (u8 r = 4; r < 16; ++r)
            if (const u8 k = s.vkey_of[r]; k != NOREG && s.vis_dirty(k)) vstore_key(k, r), s.vset_dirty(k, false);
    }
    // After a call: no register holds anything (constants stand where the call writes no general register).
    void forget(bool constants) {
        state fresh;
        fresh.mxcsr_saved = s.mxcsr_saved;
        if (constants) {
            fresh.known = s.known, fresh.upper_zero = s.upper_zero & s.known;
            std::memcpy(fresh.value, s.value, sizeof s.value);
        }
        s = fresh;
    }
    void store_budget() {
        if (!free) a.store(true, at(RS, L.rs_budget), BUD);
    }
    void leave() {
        store_budget();
        a.jmp_to(a.k64(reinterpret_cast<u64>(ret_stub())));
    }
    // LR = the next instruction's address, with the PC's key in keyed code.
    void set_link(u64 next) {
        if (!t.keyed) return set_known(LR, next);
        const u8 d = def(LR);
        a.mov(false, d, at(CPU, L.pc + 4));
        a.shi(SHL, true, d, 32);
        a.alui(OR, true, d, static_cast<i32>(next));
    }
    void store_pc(u64 pc) {
        if (t.keyed) a.store_imm(false, at(CPU, L.pc), static_cast<i32>(pc)); // the low word: the key above it stays
        else if (fits32(static_cast<i64>(pc))) a.store_imm(true, at(CPU, L.pc), static_cast<i32>(pc));
        else a.mov_imm_flags(RAX, pc), a.store(true, at(CPU, L.pc), RAX);
    }
    void leave_with(u8 exit, u64 pc) {
        store_pc(pc);
        a.store_imm8(at(RS, L.rs_exit), exit);
        leave();
    }
    // The fixed clock's charge back for the instruction at `index` and all after it.
    void refund(u32 index) {
        if (seg >= counts.size() || counts[seg] <= index) return;
        const i32 left = static_cast<i32>(counts[seg] - index);
        if (!free) a.alui(ADD, true, BUD, left);
        else if (block_count) a.alui(ADD, true, at(RS, L.rs_count), left);
    }
    // To a record of the CI's by its P, everything written back and the pc stored.
    void go_through(void *p) {
        store_budget();
        a.mov_imm(RCX, reinterpret_cast<u64>(p));
        a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
        a.jmp_to(at(RCX, static_cast<u32>(-8)));
    }
    // An interrupt let through, perhaps: taken where it is, natively where the machine lets native code ask for it.
    void leave_ee(u64 pc) {
        if (free && native_modes()) {
            a.store_imm8(at(CPU, L.irq_hint), 1);
            full_pc(RDX, pc);
            a.mov(true, RCX, at(CPU, L.msr));
            return enter_mode();
        }
        if (!L.go_ee) return leave_with(L.exit_ee, pc);
        store_pc(pc);
        go_through(L.go_ee);
    }
    // ---- Mode changes ----
    bool native_modes() const { return L.modes && (!free || word_kicks) && mode_stub(L); }
    // `pc` as the PC holds it: with its key in keyed code.
    void full_pc(u8 to, u64 pc) {
        if (!t.keyed) return a.mov_imm_flags(to, pc);
        a.mov(false, to, at(CPU, L.pc + 4));
        a.shi(SHL, true, to, 32);
        a.alui(OR, true, to, static_cast<i32>(pc));
    }
    // On at the PC in rdx with the MSR in rcx, everything written back.
    void enter_mode() {
        store_budget();
        a.jmp_to(a.k64(reinterpret_cast<u64>(mode_stub(L))));
    }
    // mtmsr and mtmsrd (L=0): on in this trace where only EE and RI change, else in the new mode.
    result write_msr(u32 from, bool whole, u32 index) {
        constexpr u32 EE_RI = static_cast<u32>(MSR_EE | MSR_RI);
        if (!native_modes() || (t.keyed && next_address() >> 31)) return result::end_before;
        const u8 x = use(from);
        a.mov(true, RAX, at(CPU, L.msr));
        if (whole) a.mov(true, RCX, x);
        else { // the low word alone
            a.mov(true, RDX, RAX);
            a.shi(SHR, true, RDX, 32), a.shi(SHL, true, RDX, 32);
            a.mov(false, RCX, x);
            a.alu(OR, true, RCX, RDX);
        }
        a.store(true, at(CPU, L.msr), RCX);
        a.alu(XOR, true, RAX, RCX);
        a.alui(AND, true, RAX, static_cast<i32>(~EE_RI));
        a.jcc(CC_NE, later([this, index] {
                         refund(index + 1), write_back();
                         full_pc(RDX, next_address());
                         a.mov(true, RCX, at(CPU, L.msr));
                         enter_mode();
                     }).from);
        cold &c = later([this, index] { refund(index + 1), write_back(), leave_ee(next_address()); });
        a.testi(false, RCX, static_cast<u32>(MSR_EE));
        if (!L.irq_hint) return a.jcc(CC_NE, c.from), result::done;
        const u32 closed = a.jcc8(CC_E);
        a.op(0, 0, 0x80, false, CMP, at(CPU, L.irq_hint), 1), a.put8(0);
        a.jcc(CC_NE, c.from);
        a.bind8(closed);
        return result::done;
    }
    // The CI's dispatch: the aperture's record for the pc in rax (its low word).
    void dispatch_tail() {
        store_budget();
        a.mov(true, RCX, at(AP, RAX, 1, 0));
        a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
        a.jmp_to(at(RCX, static_cast<u32>(-8)));
    }
    // XBOX360_JIT_X64_EXITS=1 (a measurement): each way out counted as it is taken, by where it goes; the report at the end.
    void count_exit(u64 target, bool dynamic) {
        if (!final || !exit_census()) return;
        u32 from = 0, to = ~0u, n = 0;
        for (const auto &sg : t.segments)
            for (size_t i = 0; i < sg.words.size(); ++i, ++n) {
                const u64 at = sg.ea + 4 * i;
                if (at == cia) from = n;
                if (at == target && !dynamic) to = n;
            }
        const u32 kind = dynamic ? exit_counts::DYNAMIC : to == 0 ? exit_counts::START : to != ~0u && to > from ? exit_counts::AHEAD : to != ~0u ? exit_counts::BEHIND
                         : (target >> 12) == (trace_start >> 12) ? exit_counts::NEAR : exit_counts::FAR;
        a.mov_imm(RAX, reinterpret_cast<u64>(exits_taken(trace_start, dynamic ? cia : target, kind)));
        a.alui(ADD, true, at(RAX, 0), 1);
    }
    // To a constant address, everything written back; a block in the trace's first page linked straight to, and one in another where
    // the engine follows its page (trace::far_exits).
    // `absolute`: an absolute branch's target, which has no key: the PC's goes.
    void dispatch(u64 target, bool absolute = false) {
        note_calls();
        count_exit(target, false);
        const bool near = (target >> 12) == (trace_start >> 12);
        const auto far = near ? t.far_exits.end() : std::find_if(t.far_exits.begin(), t.far_exits.end(), [&](const auto &e) { return e.first == target; });
        const bool links_there = linking && final && (near || far != t.far_exits.end());
        // The PC for the aperture's way alone: the block a link enters has its address in the header before its code, for the one
        // thing there that asks before it writes the PC itself, its entry's guard (on_guard). A keyed exit writes it for its key.
        // XBOX360_JIT_LINKS_WRITE_PC=1 (a test switch): before every exit.
        static const bool always = std::getenv("XBOX360_JIT_LINKS_WRITE_PC") != nullptr;
        const bool late = links_there && !t.keyed && !always;
        if (absolute && t.keyed) a.store_imm(true, at(CPU, L.pc), static_cast<i32>(target));
        else if (!late) store_pc(target);
        if (links_there) {
            while ((a.pos() + 1) % 4) a.nops(4 - (a.pos() + 1) % 4);
            a.put8(0xe9);
            links.push_back({a.pos(), target, near ? (t.segments[0].physical & ~0xfffu) | static_cast<u32>(target & 0xfff) : far->second});
            a.put32(0); // to the next instruction until linked
        }
        if (late) store_pc(target);
        a.mov_imm_flags(RAX, target & 0xffffffffull);
        dispatch_tail();
    }
    // To the address in rdx, everything written back.
    void dispatch_dynamic(bool returns = false) {
        note_calls();
        count_exit(0, true);
        a.store(true, at(CPU, L.pc), RDX);
        a.mov(sf, RAX, RDX);
        if (sf) {
            a.mov(true, RCX, RDX);
            a.shi(SHR, true, RCX, 32);
            a.jcc(CC_NE, later([this] {
                if (t.keyed) { // a key: dropped, where the chain folds PCs
                    label &out = make_label();
                    a.op(0, 0, 0x80, false, CMP, at(RS, L.rs_fold_pc), 1), a.put8(0);
                    a.jcc(CC_E, out);
                    a.mov(true, RCX, a.k64(~0xff'7fff'ffffull));
                    a.test(true, RCX, RDX);
                    a.jcc(CC_NE, out);
                    a.mov(false, RAX, RDX);
                    dispatch_tail();
                    a.bind(out);
                }
                if (L.go_pc64) go_through(L.go_pc64);
                else a.store_imm8(at(RS, L.rs_exit), L.exit_pc64), leave();
            }).from);
        }
        if (returns && L.notes && !t.keyed) return_tail();
        else dispatch_tail();
    }
    // A return, everything written back and its pc in rax: by the newest note where that is this place's (core::notes).
    void return_tail() {
        store_budget();
        a.lea(true, R8, at(AP, RAX, 1, 0));
        a.movzx8(R10, at(CPU, L.note_at));
        a.alu(CMP, true, R8, at(CPU, R10, 0, static_cast<i32>(L.notes)));
        const u32 same = a.jcc8(CC_E);
        a.mov(true, RCX, at(R8));
        a.mov(true, WIN, at(RCX, static_cast<u32>(-16)));
        a.jmp_to(at(RCX, static_cast<u32>(-8)));
        a.bind8(same);
        if (final && exit_census()) {
            a.mov_imm(RCX, reinterpret_cast<u64>(exits_taken(trace_start, cia, exit_counts::NOTED)));
            a.alui(ADD, true, at(RCX, 0), 1);
        }
        a.mov(true, R9, at(CPU, R10, 0, static_cast<i32>(L.notes + 8)));
        a.lea(false, R10, at(R10, static_cast<u32>(-16)));
        a.store8(at(CPU, L.note_at), R10);
        if (notes_checked()) {
            // The code there against the aperture's: the same, not linked yet, or another (its place kept, and by the aperture).
            a.mov(true, RCX, at(R8));
            a.mov(true, R8, at(RCX, static_cast<u32>(-8)));
            a.mov_imm(R10, reinterpret_cast<u64>(&note_checks));
            a.alu(CMP, true, R8, R9);
            const u32 other = a.jcc8(CC_NE);
            a.alui(ADD, true, at(R10, 0), 1), a.jmp_to(R9);
            a.bind8(other);
            a.mov_imm(R11, reinterpret_cast<u64>(by_table_stub()));
            a.alu(CMP, true, R9, R11);
            const u32 wrong = a.jcc8(CC_NE);
            a.alui(ADD, true, at(R10, 8), 1), a.jmp_to(R9);
            a.bind8(wrong);
            // (The aperture's not native code: the CI's cells, or nothing there now.)
            a.mov(true, R11, R8), a.alu(XOR, true, R11, R9), a.shi(SHR, true, R11, 36);
            const u32 native = a.jcc8(CC_E);
            a.alui(ADD, true, at(R10, 48), 1), a.jmp_to(R9);
            a.bind8(native);
            a.alui(ADD, true, at(R10, 16), 1), a.store(true, at(R10, 24), RAX), a.store(true, at(R10, 32), R9), a.store(true, at(R10, 40), R8);
            a.jmp_to(at(RCX, static_cast<u32>(-8)));
            return;
        }
        a.jmp_to(R9);
    }
    // A call from here, the instruction after it where its caller goes on: known till the trace leaves or comes back.
    void called(u64 next) {
        if (!L.notes || t.keyed || (next >> 12) != (cia >> 12) || ((next >> 12) != (trace_start >> 12) && !t.mappings_followed)) return;
        if (s.calls_n == std::size(s.calls)) std::copy(s.calls + 1, s.calls + s.calls_n, s.calls), --s.calls_n;
        const trace_segment &sg = t.segments[seg];
        s.calls[s.calls_n++] = {next, sg.physical + static_cast<u32>(next - sg.ea)};
    }
    void came_back(u64 to) {
        if (s.calls_n && s.calls[s.calls_n - 1].ea == to) --s.calls_n;
    }
    // Those calls' notes, everything written back (rdx kept): each its place in the aperture and the host code there, which is by the
    // aperture until the engine links it.
    void note_calls() {
        for (u32 i = 0; i < s.calls_n; ++i) {
            const auto &[ea, physical] = s.calls[i];
            a.mov_imm(R8, ea);
            a.lea(true, R8, at(AP, R8, 1, 0));
            if (linking && final) {
                while ((a.pos() + 3) % 4) a.nops(4 - (a.pos() + 3) % 4);
                a.put8(0x4c), a.put8(0x8d), a.put8(0x0d); // lea r9, [rip + ...]
                links.push_back({a.pos() | native_block::link::NOTE, ea, physical});
                a.put32(0);
            } else a.mov_imm(R9, reinterpret_cast<u64>(by_table_stub()));
            a.movzx8(R10, at(CPU, L.note_at));
            a.alui(ADD, false, R10, 16), a.alui(AND, false, R10, 16 * (core::NOTES - 1));
            a.store8(at(CPU, L.note_at), R10);
            a.store(true, at(CPU, R10, 0, static_cast<i32>(L.notes)), R8);
            a.store(true, at(CPU, R10, 0, static_cast<i32>(L.notes + 8)), R9);
        }
        s.calls_n = 0;
    }
    void exit_to(u64 target, bool absolute = false) { write_back(), dispatch(target, absolute); }
    // Out at `pc` for the loop, the charge from `index` on given back.
    void out(u8 exit, u64 pc, u32 index) { refund(index), write_back(), leave_with(exit, pc); }
    u64 next_address() const { return sf ? cia + 4 : ((cia + 4) & 0xffffffffull); }

    // A call into C, its arguments set after everything was written back. The result in rax.
    void call(const void *f) {
        store_budget();
        a.alui(SUB, true, RSP, 40);
        a.mov_imm(RAX, reinterpret_cast<u64>(f));
        a.call(RAX);
        a.alui(ADD, true, RSP, 40);
        if (!free) a.mov(true, BUD, at(RS, L.rs_budget));
    }
    // A call that reads and writes no guest register, those cached in registers a callee may change kept over it.
    void call_keeping(const void *f) {
        const bool vector = s.vmx_mode;
        scalar_mode();
        a.alui(SUB, true, RSP, 104);
        for (u8 r = R8; r <= R11; ++r)
            if (s.key_of[r] != NOREG) a.store(true, at(RSP, 32 + 8 * (r - R8)), r);
        for (u8 x = 4; x < 6; ++x)
            if (s.vkey_of[x] != NOREG) a.vstore(at(RSP, 64 + 16 * (x - 4)), x);
        store_budget();
        a.mov_imm(RAX, reinterpret_cast<u64>(f));
        a.call(RAX);
        for (u8 r = R8; r <= R11; ++r)
            if (s.key_of[r] != NOREG) a.mov(true, r, at(RSP, 32 + 8 * (r - R8)));
        for (u8 x = 4; x < 6; ++x)
            if (s.vkey_of[x] != NOREG) a.vload(x, at(RSP, 64 + 16 * (x - 4)));
        a.alui(ADD, true, RSP, 104);
        if (!free) a.mov(true, BUD, at(RS, L.rs_budget));
        if (vector) vector_mode();
    }
    // Where the machine says this thread's sibling on its host thread has work (core::spin_yield), out at `pc`.
    void hand_over(u64 pc) {
        if (!L.spin_yield) return;
        a.op(0, 0, 0x80, false, CMP, at(CPU, L.spin_yield), 1), a.put8(1);
        a.jcc(CC_E, later([this, pc] {
                        a.store_imm8(at(CPU, L.spin_yield), 2);
                        write_back();
                        leave_with(L.exit_event, pc);
                    }).from);
    }

    // ---- Addresses ----
    // The window's memory at (rA or 0) + (rB or a displacement), aligned down to `align`. rcx (and in 64-bit mode rax)
    // scratch. `low`: the address's low four bits into edx.
    mem window(int ra, int rb, i64 disp, u32 align = 1, bool low = false) {
        if (segment) return in_segment(ra, rb, disp, align, low);
        if (rb >= 0 && is_known(static_cast<u32>(rb))) touch(static_cast<u32>(rb)), disp = static_cast<i64>(s.value[rb]), rb = -1;
        if (ra < 0 && rb >= 0) ra = rb, rb = -1; // (rA 0: the index by itself)
        if (ra >= 0 && is_known(static_cast<u32>(ra)) && (rb < 0 || fits32(static_cast<i64>(s.value[ra])))) {
            touch(static_cast<u32>(ra));
            disp += static_cast<i64>(s.value[ra]), ra = rb, rb = -1;
        }
        if (ra < 0) {
            const u64 ea = static_cast<u64>(disp);
            if (low) a.mov_imm_flags(RDX, ea & 15);
            if (t.keyed && ea >> 32) {
                a.mov_imm_flags(RCX, ea & ~static_cast<u64>(align - 1));
                fold_key();
                return at(WIN, RCX, 0, 0);
            }
            const u64 off = (sf ? (ea >> 32 ? ABOVE_4GB : ea) : (ea & 0xffffffffull)) & ~static_cast<u64>(align - 1);
            if (fits32(static_cast<i64>(off))) return at(WIN, static_cast<u32>(off));
            a.mov_imm_flags(RCX, off);
            return at(WIN, RCX, 0, 0);
        }
        const u8 x = use(static_cast<u32>(ra));
        if (rb < 0 && align == 1 && !low && upper(static_cast<u32>(ra)) && disp >= 0 && fits32(disp)) return at(WIN, x, 0, static_cast<i32>(disp));
        if (rb >= 0) a.lea(sf, RCX, at(x, use(static_cast<u32>(rb)), 0, 0));
        else if (!fits32(disp)) a.mov_imm(RCX, static_cast<u64>(disp)), a.alu(ADD, sf, RCX, x);
        else if (disp) a.lea(sf, RCX, at(x, static_cast<u32>(disp)));
        else a.mov(sf, RCX, x);
        if (low) a.mov(false, RDX, RCX), a.alui(AND, false, RDX, 15);
        if (align > 1) a.alui(AND, sf, RCX, -static_cast<i32>(align));
        if (t.keyed) fold_key();
        else if (sf) {
            a.mov(false, RAX, RCX);
            a.alu(CMP, true, RAX, RCX);
            a.cmov(CC_NE, true, RCX, a.k64(ABOVE_4GB));
        }
        return at(WIN, RCX, 0, 0);
    }
    // The same where the window is a segment's base (window_segment.h): the address as it is, its 32-bit sum the processor's.
    mem in_segment(int ra, int rb, i64 disp, u32 align, bool low) {
        const auto known = [&](int r) { return r >= 0 && is_known(static_cast<u32>(r)); };
        for (int *const r : {&ra, &rb})
            if (known(*r)) touch(static_cast<u32>(*r)), disp += static_cast<i64>(s.value[*r]), *r = -1;
        if (ra < 0) ra = rb, rb = -1;
        mem m;
        m.disp = static_cast<i32>(static_cast<u32>(disp)), m.seg = segment;
        if (ra >= 0) m.base = use(static_cast<u32>(ra));
        if (rb >= 0) m.index = use(static_cast<u32>(rb));
        if (ra < 0) {
            if (low) a.mov_imm_flags(RDX, static_cast<u32>(m.disp) & 15);
            m.disp &= -static_cast<i32>(align);
            return m;
        }
        if (!low && align == 1) return m;
        m.seg = 0;
        a.lea(false, RCX, m);
        if (low) a.mov(false, RDX, RCX), a.alui(AND, false, RDX, 15);
        if (align > 1) a.alui(AND, false, RCX, -static_cast<i32>(align));
        m = at(RCX), m.seg = segment;
        return m;
    }
    // An access's own host address into a register.
    void host_address(u8 to, const mem &m) {
        if (!m.seg) return a.lea(true, to, m);
        mem plain = m;
        plain.seg = 0;
        if (m.base == NOREG) a.mov_imm_flags(to, static_cast<u32>(m.disp));
        else a.lea(false, to, plain);
        a.alu(ADD, true, to, at(RS, L.rs_window));
    }
    // Keyed code's data address in rcx (rax spent), above 4 GB: its low word where the cached interpreter folds it (folds() in
    // ppc_ci.cpp has the three forms and why), else outside the window.
    void fold_key() {
        label &back = make_label();
        a.mov(false, RAX, RCX);
        a.alu(CMP, true, RAX, RCX);
        a.jcc(CC_NE, later([this, &back] {
                         label &folds = make_label(), &outside = make_label();
                         a.op(0, 0, 0x80, false, CMP, at(RS, L.rs_fold), 1), a.put8(0);
                         a.jcc(CC_E, outside);
                         a.testi(false, at(CPU, L.msr), static_cast<u32>(MSR_DR));
                         a.jcc(CC_NE, outside);
                         a.mov(true, RAX, a.k64(~0xff'7fff'ffffull));
                         a.test(true, RAX, RCX);
                         a.jcc(CC_E, folds);
                         a.test(true, RCX, RCX);
                         a.jcc(CC_NS, outside);
                         a.mov(true, RAX, a.k64(0x7fff'ffff'e000'0000ull)); // RAM's plain view
                         a.test(true, RAX, RCX);
                         a.jcc(CC_E, folds);
                         a.mov(true, RAX, a.k64(0x7fff'fc00'8000'0000ull)); // its hashed or encrypted view: bit 40 set
                         a.test(true, RAX, RCX);
                         a.jcc(CC_NE, outside);
                         a.mov(true, RAX, RCX);
                         a.shi(SHR, true, RAX, 40);
                         a.testi(false, RAX, 1);
                         a.jcc(CC_NE, folds);
                         a.bind(outside);
                         a.mov(true, RCX, a.k64(ABOVE_4GB));
                         a.jmp(back);
                         a.bind(folds);
                         a.alui(AND, false, RCX, 0x7fffffff);
                         a.jmp(back);
                     }).from);
        a.bind(back);
    }
    // An update form's rA, after its access.
    void update_base(u32 ra, int rb, i64 disp) {
        if (rb < 0 && is_known(ra)) return set_known(ra, s.value[ra] + static_cast<u64>(disp));
        const u8 x = use(ra), y = rb >= 0 ? use(static_cast<u32>(rb)) : NOREG, d = def(ra);
        if (rb >= 0) a.alu(ADD, true, d, y);
        else if (disp) a.alui(ADD, true, d, static_cast<i32>(disp));
        (void)x;
    }

    result access(u32 op, const access_desc &k, u32 index) {
        const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const int base = !k.update && ra == 0 ? -1 : static_cast<int>(ra), idx = k.indexed ? static_cast<int>(rb) : -1;
        const i64 disp = k.indexed ? 0 : k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
        if (k.store) {
            const bool zero = is_known(rd) && !s.value[rd] && k.size >= 4;
            const u8 v = zero ? NOREG : use(rd);
            const mem m = window(base, idx, disp);
            note_site(index);
            if (zero) touch(rd), a.store_imm(k.size == 8, m, 0);
            else if (k.size == 1) a.store8(m, v);
            else if (!k.rev) a.movbe_store(k.size, m, v);
            else if (k.size == 2) a.store16(m, v);
            else a.store(k.size == 8, m, v);
        } else {
            const mem m = window(base, idx, disp);
            const bool index_goes = k.update && k.indexed && rb == rd;
            if (index_goes) a.lea(true, RDX, at(use(ra), use(rb), 0, 0));
            const u8 d = pick(rd);
            note_site(index);
            if (k.size == 1) a.movzx8(d, m);
            else if (k.size == 2) {
                a.movzx16(d, m);
                if (!k.rev) a.ror16_8(d);
                if (k.sign) a.movsx16(d, d);
            } else {
                if (k.rev) a.mov(k.size == 8, d, m);
                else a.movbe_load(k.size, d, m);
                if (k.sign && k.size == 4) a.movsxd(d, d);
            }
            commit(rd, d, !k.sign && k.size < 8);
            if (index_goes) return a.mov(true, def(ra), RDX), result::done;
        }
        if (k.update) update_base(ra, idx, disp);
        return result::done;
    }

    // ---- Devices ----
    // A device's access: the machine's helper, the guest registers in memory. Free running, a register the machine keeps
    // in host memory (io_spec) read or written here where the address is the one it was specialized at; elsewhere the
    // helper, after the trace.
    result device(u32 op, u32 index) {
        access_desc k;
        if (!L.io_access || !describe_access(op, k)) return result::end_before;
        const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const io_spec spec = cur_spec;
        const auto offset_of = [&](const void *p) -> i64 {
            return p ? static_cast<i64>(static_cast<const u8 *>(p) - static_cast<const u8 *>(spec.word)) : -1;
        };
        const i64 off_check = offset_of(spec.check), off_tally = offset_of(spec.tally);
        const bool block_ok = (spec.kind == io_spec::READ || (off_check >= 0 && off_check < 4096 && off_check % 8 == 0)) &&
                              (!spec.tally || (off_tally >= 0 && off_tally < 4096 && off_tally % 4 == 0)) &&
                              ((spec.kind != io_spec::ACK && spec.kind != io_spec::EOI) || spec.tally);
        const bool shape_ok = spec.kind == io_spec::READ  ? !k.store
                              : spec.kind == io_spec::ACK ? !k.store && !k.rev && !k.sign && k.size == 8
                                                          : k.store && !k.rev && k.size == 8;
        const bool fast = free && spec.kind != io_spec::NONE && shape_ok && block_ok && !(spec.ea >> 32) &&
                          (spec.count == 1 || std::has_single_bit(spec.ea_stride));
        const auto call_machine = [this, op, k, index] {
            write_back();
            a.lea(true, RCX, at(CPU)), a.mov(true, RDX, RS), a.mov_imm(R8, io_shape(op, k, sf));
            call(io_access_entry(L));
            a.test(false, RAX, RAX);
            a.jcc(CC_E, later([this, index] { refund(index), leave_with(L.exit_interp, cia); }).from);
        };
        if (!fast) {
            call_machine();
            forget(true);
            if (!k.store) s.known &= ~bit(rd), s.upper_zero &= ~bit(rd);
            if (k.update) s.known &= ~bit(ra), s.upper_zero &= ~bit(ra);
            return result::done;
        }
        const int base = !k.update && ra == 0 ? -1 : static_cast<int>(ra), idx = k.indexed ? static_cast<int>(rb) : -1;
        const i64 disp = k.indexed ? 0 : k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
        label &resume = make_label();
        const size_t after = kept.size();
        kept.add() = {};
        // Everything the access takes a register for, before the path to the machine's copy of the state.
        const u8 x = base >= 0 ? use(static_cast<u32>(base)) : NOREG, y = idx >= 0 ? use(static_cast<u32>(idx)) : NOREG;
        const u8 v = k.store ? use(rd) : pick(rd), tmp = alloc();
        if (k.update) before_write(ra);
        cold &machine = later([this, call_machine, after, &resume] {
            call_machine();
            // What the trace holds in registers after the access, from memory.
            s = kept[after];
            const bool vector = s.vmx_mode;
            s.vmx_mode = false;
            for (u8 r = 0; r < 16; ++r)
                if (const u8 key = s.key_of[r]; key != NOREG) {
                    if (is_known(key)) a.mov_imm(r, s.value[key]);
                    else load_key(key, r);
                }
            for (u8 r = 4; r < 16; ++r)
                if (s.vkey_of[r] != NOREG) vload_key(s.vkey_of[r], r);
            if (vector) vector_mode();
            a.jmp(resume);
        });
        // The address into rcx, checked; the register's word in rdx; which of a run of them stays in tmp.
        if (x == NOREG && y == NOREG) a.mov_imm(RCX, static_cast<u64>(disp));
        else if (x != NOREG && y != NOREG) a.lea(sf, RCX, at(x, y, 0, 0));
        else if (y != NOREG) a.mov(sf, RCX, y);
        else a.lea(sf, RCX, at(x, static_cast<u32>(disp)));
        if (!sf && x == NOREG && y == NOREG) a.mov(false, RCX, RCX);
        a.mov_imm(RAX, spec.ea);
        if (spec.count > 1) {
            a.alu(SUB, true, RCX, RAX);
            a.alui(CMP, true, RCX, static_cast<i32>(spec.count * spec.ea_stride));
            a.jcc(CC_AE, machine.from);
            a.testi(false, RCX, spec.ea_stride - 1);
            a.jcc(CC_NE, machine.from);
            a.shi(SHR, false, RCX, static_cast<u32>(std::countr_zero(spec.ea_stride)));
            a.mov(false, tmp, RCX);
            a.imuli(true, RDX, RCX, static_cast<i32>(spec.word_stride));
            a.mov_imm(RAX, reinterpret_cast<u64>(spec.word));
            a.alu(ADD, true, RDX, RAX);
        } else {
            a.alu(CMP, true, RCX, RAX);
            a.jcc(CC_NE, machine.from);
            a.mov_imm(RDX, reinterpret_cast<u64>(spec.word));
        }
        const mem word = at(RDX, 0), check = at(RDX, static_cast<u32>(off_check)), tally = at(RDX, static_cast<u32>(off_tally));
        // The highest pending vector's bit number into eax; `none` where there is none.
        const auto highest = [&](bool skip_zero, label &none) {
            a.mov(true, RAX, check);
            a.mov(true, RCX, RAX), a.shi(SHR, true, RCX, 32), a.not_(false, RCX);
            a.alu(AND, false, RAX, RCX);
            if (skip_zero) a.alui(AND, false, RAX, -2);
            a.test(false, RAX, RAX);
            a.jcc(CC_E, none);
            a.lzcnt(false, RAX, RAX), a.alui(XOR, false, RAX, 31);
        };
        const auto end_of_interrupt = [&] {
            a.alui(CMP, false, tally, 0);
            a.jcc(CC_E, machine.from);
            a.alui(SUB, false, tally, 1);
        };
        if (spec.kind == io_spec::READ) {
            a.mov(k.size == 8, v, word);
            if (k.rev) a.bswap(k.size == 8, v);
            if (k.sign && k.size == 4) a.movsxd(v, v);
            commit(rd, v, !k.sign && k.size == 4);
        } else if (spec.kind == io_spec::ACK) {
            label &none = make_label(), &done = make_label();
            highest(true, none);
            a.movzx8(tmp, word);
            a.mov(false, RCX, RAX), a.shi(SHL, false, RCX, 2);
            a.alu(CMP, false, RCX, tmp);
            a.jcc(CC_BE, none);
            a.mov_imm(tmp, 1), a.shlx(false, tmp, tmp, RAX), a.not_(false, tmp);
            a.lock_alu(AND, false, check, tmp);
            a.alui(ADD, false, tally, 1);
            a.jmp(done);
            a.bind(none);
            a.mov_imm(RCX, 0x7c);
            a.bind(done);
            a.mov(false, v, RCX);
            commit(rd, v, true);
        } else if (spec.kind == io_spec::EOI) {
            end_of_interrupt();
        } else {
            if (spec.tally) end_of_interrupt();
            label &none = make_label();
            highest(false, none);
            a.shi(SHL, false, RAX, 2);
            a.movzx8(RCX, v);
            a.alu(CMP, false, RAX, RCX);
            // An interrupt let through: the write, the thread's version one up, and out after the instruction to take it.
            a.jcc(CC_A, later([this, spec, k, ra, idx, disp, v, tmp] {
                            a.store(true, at(RDX, 0), v);
                            a.mov_imm(RAX, reinterpret_cast<u64>(spec.signal));
                            if (spec.count > 1) a.lea(true, RAX, at(RAX, tmp, 2, 0));
                            a.put8(0xf0), a.alui(ADD, false, at(RAX, 0), 1);
                            if (k.update) update_base(ra, idx, disp);
                            write_back();
                            leave_ee(next_address());
                        }).from);
            a.bind(none);
            a.store(true, word, v);
        }
        if (k.update) update_base(ra, idx, disp);
        a.bind(resume);
        kept[after] = s;
        return result::done;
    }

    // ---- The reservation ----
    result reservation(u32 op, op_id id, u32 index) {
        if (PPC::reserve_check()) return result::end_before;
        const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const bool dword = id == op_id::ldarx || id == op_id::stdcx_rc, load = id == op_id::lwarx || id == op_id::ldarx;
        const int base = ra ? static_cast<int>(ra) : -1;
        // The address as the reservation keeps it: in the mode's width.
        const auto key_into = [&](u8 to) {
            if (base >= 0) a.lea(sf, to, at(use(ra), use(rb), 0, 0));
            else a.mov(sf, to, use(rb));
        };
        if (load) {
            key_into(RDX);
            const mem m = window(base, static_cast<int>(rb), 0);
            const u8 d = pick(rd);
            note_site(index);
            a.movbe_load(dword ? 8 : 4, d, m);
            commit(rd, d, !dword);
            a.store(true, at(CPU, L.reserve_ea), RDX);
            a.store(true, at(CPU, L.reserve_value), d);
            a.store_imm8(at(CPU, L.reserved), 1);
            return result::done;
        }
        // (Every register before the first branch: an eviction's store must not be on one path alone.)
        const u8 v = use(rd), stored = alloc(), value = alloc();
        key_into(RDX);
        const mem m = window(base, static_cast<int>(rb), 0);
        label &fail = make_label();
        a.mov_imm(stored, 0);
        a.op(0, 0, 0x80, false, CMP, at(CPU, L.reserved), 1), a.put8(0);
        a.jcc(CC_E, fail);
        a.alu(CMP, true, RDX, at(CPU, L.reserve_ea));
        a.jcc(CC_NE, fail);
        a.movbe_load(dword ? 8 : 4, RAX, at(CPU, L.reserve_value));
        a.mov(dword, value, v), a.bswap(dword, value);
        note_site(index);
        a.lock_cmpxchg(dword, m, value);
        a.setcc(CC_E, stored);
        a.bind(fail);
        if (wakes) {
            // A thread parked on a polled word is woken (PPC::store_wake), while any is.
            label &resume = make_label();
            cold &c = later([this, &resume] {
                a.mov_imm(RAX, reinterpret_cast<u64>(PPC::store_wake_mask));
                a.alui(CMP, false, at(RAX, 0), 0);
                a.jcc(CC_E, resume);
                a.mov_imm(RCX, reinterpret_cast<u64>(PPC::store_wake_ctx));
                call_keeping(c_entry<STORE_WAKE>(PPC::store_wake));
                a.jmp(resume);
            });
            a.test(false, stored, stored);
            // `stored` lives in a register no key owns: kept through memory over the call.
            a.store8(at(RS, L.rs_spill + 8 * (QUAD_SLOT + 2)), stored);
            a.jcc(CC_NE, c.from);
            a.bind(resume);
            a.movzx8(stored, at(RS, L.rs_spill + 8 * (QUAD_SLOT + 2)));
        }
        a.store_imm8(at(CPU, L.reserved), 0);
        a.mov(false, RAX, at(CPU, L.xer));
        a.shi(SHR, false, RAX, 31);
        a.lea(false, RAX, at(RAX, stored, 1, 0));
        a.store8(crf_at(0), RAX);
        s.cr[0] = {};
        return result::done;
    }

    // ---- Integer arithmetic ----
    // rA (or its complement) + rB (or a constant) + a carry in (0, 1, or 2: CA), CA from it in the mode's width.
    void add_carry(u32 rd, u32 ra, bool invert, int rb, i64 imm, int carry_in, bool rc) {
        const u8 x = use(ra), y = rb >= 0 ? use(static_cast<u32>(rb)) : NOREG;
        const u8 c = carry_in == 2 ? use(CA) : NOREG;
        const u8 ca = def(CA, true);
        if (invert && carry_in == 1) {
            // rB - rA: no borrow is the carry.
            if (y != NOREG) a.mov(true, RAX, y);
            else a.mov_imm(RAX, static_cast<u64>(imm));
            a.alu(CMP, sf, RAX, x);
            a.setcc(CC_AE, RCX);
            a.alu(SUB, true, RAX, x);
        } else if (carry_in == 0 && !invert) {
            if (y != NOREG) a.lea(true, RAX, at(x, y, 0, 0));
            else a.lea(true, RAX, at(x, static_cast<u32>(imm)));
            if (y == NOREG && !imm) a.mov_imm(RCX, 0);
            else a.alu(CMP, sf, RAX, x), a.setcc(CC_B, RCX);
        } else {
            a.mov(true, RAX, x);
            if (invert) a.not_(true, RAX);
            const auto with_carry = [&](bool w, u8 to) {
                a.bt(false, c, 0);
                if (y != NOREG) a.alu(ADC, w, to, y);
                else a.alui(ADC, w, to, static_cast<i32>(imm));
            };
            if (!sf) {
                a.mov(false, RDX, RAX);
                with_carry(false, RDX);
                a.setcc(CC_B, RCX);
                with_carry(true, RAX);
            } else {
                with_carry(true, RAX);
                a.setcc(CC_B, RCX);
            }
        }
        a.movzx8(ca, RCX);
        a.mov(true, def(rd), RAX);
        if (rc) record(rd);
    }

    // d &= m.
    void and_constant(u8 d, u64 m) {
        if (m == ~0ull) return;
        if (m == 0xffffffffull) a.mov(false, d, d);
        else if (!(m >> 32)) a.alui(AND, false, d, static_cast<i32>(m));
        else if (fits32(static_cast<i64>(m))) a.alui(AND, true, d, static_cast<i32>(m));
        else if (std::countr_one(m) == 64 - std::countl_zero(m)) { // its low bits
            const u32 k = static_cast<u32>(std::countl_zero(m));
            a.shi(SHL, true, d, k), a.shi(SHR, true, d, k);
        } else a.mov_imm(RCX, m), a.alu(AND, true, d, RCX);
    }

    result rotate(u32 op, op_id id, bool rc) {
        const u32 rs = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        if (id == op_id::rlwinm || id == op_id::rlwnm || id == op_id::rlwimi) {
            const u32 sh = rb, mb = (op >> 6) & 31, me = (op >> 1) & 31;
            const u64 m = mask64(mb + 32, me + 32);
            const u32 m32 = static_cast<u32>(m);
            const bool wraps = mb > me, by_register = id == op_id::rlwnm;
            if (id == op_id::rlwinm && is_known(rs)) {
                const u64 low = std::rotl(static_cast<u32>(s.value[rs]), static_cast<int>(sh));
                touch(rs), set_known(ra, (low | low << 32) & m);
            } else if (id == op_id::rlwinm && !wraps) {
                const u8 x = use(rs), d = def(ra, true);
                if (m32 == ~0u) {
                    if (sh) a.rorx(false, d, x, 32 - sh);
                    else a.mov(false, d, x);
                } else if (sh && m32 != ~0u << sh && m32 != ~0u >> (32 - sh)) a.rorx(false, d, x, 32 - sh), a.alui(AND, false, d, static_cast<i32>(m32));
                else {
                    if (d != x) a.mov(false, d, x);
                    if (!sh) a.alui(AND, false, d, static_cast<i32>(m32));
                    else if (m32 == ~0u << sh) a.shi(SHL, false, d, sh);
                    else a.shi(SHR, false, d, 32 - sh);
                }
            } else {
                const u8 x = use(rs);
                if (by_register) a.mov(false, RCX, use(rb)), a.mov(false, RAX, x), a.shcl(ROL, false, RAX);
                else if (sh) a.rorx(false, RAX, x, 32 - sh);
                else a.mov(false, RAX, x);
                if (wraps) a.mov(false, RCX, RAX), a.shi(SHL, true, RCX, 32), a.alu(OR, true, RAX, RCX);
                if (id == op_id::rlwimi) {
                    // rA's bits outside the mask: rA ^ ((rA ^ the rotate) & the mask).
                    const u8 y = use(ra);
                    const bool zero = upper(ra) && !wraps;
                    a.alu(XOR, wraps, RAX, y);
                    and_constant(RAX, m);
                    a.alu(XOR, true, def(ra, zero), RAX);
                } else {
                    and_constant(RAX, m);
                    a.mov(true, def(ra, !wraps), RAX);
                }
            }
        } else {
            const u32 sh = rb | ((op & 2) << 4), mb = ((op >> 6) & 31) | (op & 0x20);
            const bool by_register = id == op_id::rldcl || id == op_id::rldcr;
            const u64 m = id == op_id::rldicl || id == op_id::rldcl   ? mask64(mb, 63)
                          : id == op_id::rldicr || id == op_id::rldcr ? mask64(0, mb)
                                                                      : mask64(mb, 63 - sh);
            if (!by_register && id != op_id::rldimi && is_known(rs)) {
                touch(rs), set_known(ra, std::rotl(s.value[rs], static_cast<int>(sh)) & m);
            } else if (id == op_id::rldimi) {
                const u8 x = use(rs), y = use(ra);
                if (sh) a.rorx(true, RAX, x, 64 - sh);
                else a.mov(true, RAX, x);
                a.alu(XOR, true, RAX, y);
                and_constant(RAX, m);
                a.alu(XOR, true, def(ra), RAX);
            } else if (by_register) {
                a.mov(false, RCX, use(rb)), a.mov(true, RAX, use(rs)), a.shcl(ROL, true, RAX);
                and_constant(RAX, m);
                a.mov(true, def(ra, !(m >> 32)), RAX);
            } else {
                const u8 x = use(rs), d = def(ra, !(m >> 32));
                if (sh && m == ~0ull << sh) {
                    if (d != x) a.mov(true, d, x);
                    a.shi(SHL, true, d, sh);
                } else if (sh && m == ~0ull >> (64 - sh)) {
                    if (d != x) a.mov(true, d, x);
                    a.shi(SHR, true, d, 64 - sh);
                } else if (!sh && m == 0xffffffffull) a.mov(false, d, x);
                else {
                    if (sh) a.rorx(true, d, x, 64 - sh);
                    else if (d != x) a.mov(true, d, x);
                    and_constant(d, m);
                }
            }
        }
        if (rc) record(ra);
        return result::done;
    }

    result shift(u32 op, op_id id, bool rc) {
        const u32 rs = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        switch (id) {
            case op_id::slw: {
                const u8 x = use(rs), c = use(rb), d = def(ra, true);
                a.shlx(true, d, x, c), a.mov(false, d, d); // a count past 31 leaves nothing in the low word
                break;
            }
            case op_id::srw: {
                const u8 x = use(rs), c = use(rb);
                a.mov(false, RAX, x);
                a.shrx(true, def(ra, true), RAX, c);
                break;
            }
            case op_id::sld:
            case op_id::srd: {
                const u8 x = use(rs), c = use(rb);
                if (id == op_id::sld) a.shlx(true, RAX, x, c);
                else a.shrx(true, RAX, x, c);
                a.mov_imm(RCX, 0);
                a.testi(false, c, 64);
                a.cmov(CC_NE, true, RAX, RCX);
                a.mov(true, def(ra), RAX);
                break;
            }
            case op_id::sraw: {
                const u8 x = use(rs), c = use(rb), ca = def(CA, true);
                a.movsxd(RAX, x);
                a.sarx(true, RDX, RAX, c); // (a count past 31: all sign)
                a.shlx(true, RCX, RDX, c);
                a.alu(CMP, true, RCX, RAX); // a one bit lost
                a.setcc(CC_NE, RCX), a.movzx8(RCX, RCX);
                a.shi(SHR, true, RAX, 63), a.alu(AND, false, RCX, RAX);
                a.mov(false, ca, RCX);
                a.mov(true, def(ra), RDX);
                break;
            }
            case op_id::srad: { // (a count past 63: all sign, and a one bit lost where negative)
                const u8 x = use(rs), c = use(rb), ca = def(CA, true);
                a.mov(true, RAX, x);
                a.mov(true, RCX, RAX), a.shi(SAR, true, RCX, 63);
                a.sarx(true, RDX, RAX, c);
                a.testi(false, c, 64), a.cmov(CC_NE, true, RDX, RCX);
                a.shlx(true, RCX, RDX, c);
                a.alu(CMP, true, RCX, RAX);
                a.setcc(CC_NE, RCX), a.movzx8(RCX, RCX);
                a.bt(false, c, 6), a.alui(ADC, false, RCX, 0);
                a.neg(false, RCX), a.shi(SHR, false, RCX, 31); // any: 1
                a.shi(SHR, true, RAX, 63), a.alu(AND, false, RCX, RAX);
                a.mov(false, ca, RCX);
                a.mov(true, def(ra), RDX);
                break;
            }
            case op_id::srawi: {
                const u32 c = rb;
                const u8 x = use(rs);
                if (!c) set_known(CA, 0);
                else {
                    const u8 ca = def(CA, true);
                    a.mov(false, RCX, x);
                    a.alui(AND, false, RCX, static_cast<i32>(0x80000000u | ((1u << c) - 1)));
                    a.alui(CMP, false, RCX, INT32_MIN); // negative, and a one bit lost
                    a.setcc(CC_A, RCX), a.movzx8(ca, RCX);
                }
                const u8 d = def(ra);
                a.movsxd(d, x);
                if (c) a.shi(SAR, true, d, c);
                break;
            }
            case op_id::sradi: {
                const u32 c = rb | ((op & 2) << 4);
                const u8 x = use(rs);
                if (!c) {
                    set_known(CA, 0);
                    copy(ra, rs);
                    break;
                }
                const u8 ca = def(CA, true);
                a.mov(true, RAX, x), a.shi(SAR, true, RAX, c);
                a.mov(true, RCX, RAX), a.shi(SHL, true, RCX, c);
                a.alu(CMP, true, RCX, x);
                a.setcc(CC_NE, RCX), a.movzx8(RCX, RCX);
                a.mov(true, RDX, x), a.shi(SHR, true, RDX, 63), a.alu(AND, false, RCX, RDX);
                a.mov(false, ca, RCX);
                a.mov(true, def(ra), RAX);
                break;
            }
            default: return result::end_before;
        }
        if (rc) record(ra);
        return result::done;
    }

    result divide(u32 op, op_id id, bool rc) {
        const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const bool word = id == op_id::divw || id == op_id::divwu, sign = id == op_id::divw || id == op_id::divd;
        const u8 x = use(ra), y = use(rb);
        const bool w = !word;
        a.mov(w, RAX, x), a.mov(w, RCX, y);
        // Book I's undefined cases (by zero, the most negative by -1) give 0.
        a.test(w, RCX, RCX);
        const u32 by_zero = a.jcc8(CC_E);
        if (sign) {
            a.alui(CMP, w, RCX, -1);
            const u32 by_minus_one = a.jcc8(CC_E);
            a.cdq(w), a.muldiv(7, w, RCX);
            const u32 done = a.jmp8();
            a.bind8(by_minus_one);
            a.neg(w, RAX);
            const u32 fits = a.jcc8(CC_NO);
            a.bind8(by_zero);
            a.mov_imm(RAX, 0);
            a.bind8(done), a.bind8(fits);
        } else {
            a.mov_imm(RDX, 0), a.muldiv(6, w, RCX);
            const u32 done = a.jmp8();
            a.bind8(by_zero);
            a.mov_imm(RAX, 0);
            a.bind8(done);
        }
        a.mov(w, def(rd, word), RAX);
        if (rc) record(rd);
        return result::done;
    }

    result logical(u32 op, op_id id, bool rc) {
        const u32 rs = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const auto fold = [&](u64 p, u64 q) -> u64 {
            switch (id) {
                case op_id::and_: return p & q;
                case op_id::andc: return p & ~q;
                case op_id::or_: return p | q;
                case op_id::orc: return p | ~q;
                case op_id::xor_: return p ^ q;
                case op_id::nand: return ~(p & q);
                case op_id::nor: return ~(p | q);
                default: return ~(p ^ q);
            }
        };
        const bool copies = rs == rb && (id == op_id::and_ || id == op_id::or_);
        if (copies) copy(ra, rs);
        else if (rs == rb && (id == op_id::xor_ || id == op_id::andc)) set_known(ra, 0);
        else if (rs == rb && (id == op_id::eqv || id == op_id::orc)) set_known(ra, ~0ull);
        else if (is_known(rs) && is_known(rb)) touch(rs), touch(rb), set_known(ra, fold(s.value[rs], s.value[rb]));
        else if (rs == rb) { // nand, nor
            const u8 x = use(rs), d = def(ra);
            if (d != x) a.mov(true, d, x);
            a.not_(true, d);
        } else {
            const u8 x = use(rs), y = use(rb);
            const bool zx = upper(rs), zy = upper(rb);
            const bool is_and = id == op_id::and_ || id == op_id::nand, is_or = id == op_id::or_ || id == op_id::nor;
            const bool zero = id == op_id::and_ ? zx || zy : id == op_id::andc ? zx : (id == op_id::or_ || id == op_id::xor_) && zx && zy;
            if (id == op_id::andc) {
                a.andn(true, def(ra, zero), y, x);
            } else if (id == op_id::orc) {
                a.mov(true, RAX, y), a.not_(true, RAX), a.alu(OR, true, RAX, x);
                a.mov(true, def(ra), RAX);
            } else {
                const alu_op o = is_and ? AND : is_or ? OR : XOR;
                const u8 d = def(ra, zero);
                if (d == y) a.alu(o, true, d, x);
                else {
                    if (d != x) a.mov(true, d, x);
                    a.alu(o, true, d, y);
                }
                if (id == op_id::nand || id == op_id::nor || id == op_id::eqv) a.not_(true, d);
            }
        }
        if (rc) record(ra);
        return result::done;
    }

    result logical_immediate(u32 op, op_id id) {
        const u32 rs = f_rd(op), ra = f_ra(op);
        const bool shifted = id == op_id::andis_rc || id == op_id::oris || id == op_id::xoris;
        const u64 imm = shifted ? static_cast<u64>(op & 0xffff) << 16 : op & 0xffff;
        const bool is_and = id == op_id::andi_rc || id == op_id::andis_rc, is_or = id == op_id::ori || id == op_id::oris;
        if (is_known(rs)) {
            const u64 v = s.value[rs];
            touch(rs), set_known(ra, is_and ? v & imm : is_or ? v | imm : v ^ imm);
        } else if (is_and) {
            const u8 x = use(rs), d = def(ra, true);
            if (d != x) a.mov(false, d, x);
            a.alui(AND, false, d, static_cast<i32>(imm));
        } else if (!imm) copy(ra, rs);
        else {
            const bool zero = upper(rs);
            const u8 x = use(rs), d = def(ra, zero);
            const alu_op o = is_or ? OR : XOR;
            if (d != x) a.mov(true, d, x);
            if (fits32(static_cast<i64>(imm))) a.alui(o, true, d, static_cast<i32>(imm));
            else a.mov_imm(RAX, imm), a.alu(o, true, d, RAX);
        }
        if (is_and) record(ra);
        return result::done;
    }

    // ---- The condition register's instructions ----
    result cr_logical(u32 op, op_id id) {
        const u32 bt = f_rd(op), ba = f_ra(op), bb = f_rb(op);
        const mem to = crf_at(bt >> 2);
        const u8 m = static_cast<u8>(8 >> (bt & 3));
        settle(1u << (bt >> 2));
        if (ba == bb && (id == op_id::crxor || id == op_id::crandc)) return a.alui8(AND, to, static_cast<u8>(~m & 0xf)), result::done;
        if (ba == bb && (id == op_id::creqv || id == op_id::crorc)) return a.alui8(OR, to, m), result::done;
        settle(1u << (ba >> 2) | 1u << (bb >> 2));
        const auto load = [&](u8 r, u32 b) {
            a.movzx8(r, crf_at(b >> 2));
            if ((b & 3) != 3) a.shi(SHR, false, r, 3 - (b & 3));
        };
        load(RAX, ba), load(RCX, bb);
        if (id == op_id::crandc || id == op_id::crorc) a.not_(false, RCX);
        const bool is_and = id == op_id::crand || id == op_id::crandc || id == op_id::crnand;
        const bool is_or = id == op_id::cror || id == op_id::crorc || id == op_id::crnor;
        a.alu(is_and ? AND : is_or ? OR : XOR, false, RAX, RCX);
        if (id == op_id::crnand || id == op_id::crnor || id == op_id::creqv) a.not_(false, RAX);
        a.alui(AND, false, RAX, 1);
        if ((bt & 3) != 3) a.shi(SHL, false, RAX, 3 - (bt & 3));
        a.alui8(AND, to, static_cast<u8>(~m & 0xf));
        a.op(0, 0, 0x08, false, RAX, to, 0, true);
        return result::done;
    }

    // ---- Special registers ----
    result special_register(u32 op, bool write) {
        const u32 rd = f_rd(op), number = f_ra(op) | f_rb(op) << 5;
        if (number == 8 || number == 9) {
            const u32 k = number == 8 ? LR : CTR;
            if (write) copy(k, rd);
            else copy(rd, k);
            return result::done;
        }
        if (number == 1) {
            if (write) {
                settle(0xff); // a pending field's SO is XER's now
                unbind_key(CA), s.dirty &= ~bit(CA), s.known &= ~bit(CA);
                a.store(false, at(CPU, L.xer), use(rd));
                return result::done;
            }
            if (s.dirty & bit(CA)) {
                if (is_known(CA)) store_known(CA, s.value[CA]);
                else store_key(CA, s.host[CA]), unbind_key(CA);
                s.dirty &= ~bit(CA);
            }
            a.mov(false, def(rd, true), at(CPU, L.xer));
            return result::done;
        }
        // Those that are only storage, read or written; DEC and PVR read.
        struct row { u32 spr, off, size; bool write; };
        const row rows[] = {
            {18, L.dsisr, 8, true},     {19, L.dar, 8, true},        {22, L.dec, 4, false},       {26, L.srr0, 8, true},
            {27, L.srr1, 8, true},      {272, L.sprg, 8, true},      {273, L.sprg + 8, 8, true},  {274, L.sprg + 16, 8, true},
            {275, L.sprg + 24, 8, true}, {287, L.pvr, 4, false},     {304, L.hsprg, 8, true},     {305, L.hsprg + 8, 8, true},
            {314, L.hsrr0, 8, true},    {315, L.hsrr1, 8, true},
        };
        if (number == 22 && live_time_base) return result::end_before;
        if (number >= 946 && number <= 951 && L.tlb_access) {
            if (write && (number == 947 || number == 948)) return result::end_before;
            const mem m = at(CPU, L.tlb_access + 8 * (number - 946));
            if (write) a.store(true, m, use(rd));
            else a.mov(true, def(rd), m);
            return result::done;
        }
        if (!write) {
            u32 off = ~0u;
            if (number == 1008 || number == 1009 || number == 1012 || number == 1017)
                off = L.sh_hid == ~0u ? ~0u : L.sh_hid + 8 * (number == 1008 ? 0 : number == 1009 ? 1 : number == 1012 ? 4 : 6);
            else if (number == 318) off = L.sh_lpcr;
            else if (number == 319) off = L.sh_lpidr;
            else if (number == 921) off = L.sh_tscr;
            else if (number == 922) off = L.sh_ttr;
            if (off != ~0u) {
                a.mov(true, RAX, at(CPU, L.shared));
                a.mov(true, def(rd), at(RAX, off));
                return result::done;
            }
        }
        for (const row &r : rows) {
            if (r.spr != number || !r.off) continue;
            if (write && !r.write) return result::end_before;
            if (write) a.store(true, at(CPU, r.off), use(rd));
            else a.mov(r.size == 8, def(rd, r.size == 4), at(CPU, r.off));
            return result::done;
        }
        return result::end_before;
    }

    // ---- Branches ----
    result branch(u32 op, op_id id) {
        const bool lk = op & 1, aa = op & 2;
        const auto wrap = [&](u64 x) { return sf ? x : (x & 0xffffffffull); };
        const u64 next = wrap(cia + 4);
        u64 target = 0;
        if (id == op_id::b) {
            const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((op & 0x03fffffc) << 6) >> 6));
            target = wrap(aa ? li : cia + li);
        } else if (id == op_id::bc) {
            const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xfffc)));
            target = wrap(aa ? bd : cia + bd);
        }
        if ((next >> 32) || (target >> 32)) return result::end_before;
        const u32 bo = (op >> 21) & 31, bi = (op >> 16) & 31;
        enum { BC, BCLR, BCCTR, B } kind = id == op_id::b ? B : id == op_id::bc ? BC : id == op_id::bclr ? BCLR : BCCTR;
        if (kind == BCCTR && !(bo & 4)) return result::end_before;
        if (t.keyed && ((aa && (has_follow || target >> 31)) || next >> 31)) return result::end_before;
        const bool back = loop_back && !has_follow && !lk && !(t.keyed && aa) &&
                          (((kind == BC || kind == B) && target == trace_start) || (kind == BCLR && (bo & 0x14) == 0x14 && !t.keyed));
        if (has_follow) {
            const bool ok = kind == B    ? follow_ea == target
                            : kind == BC ? !lk && (follow_ea == target || follow_ea == next)
                                         : kind == BCLR && !lk && (bo & 0x14) == 0x14;
            if (!ok) return result::end_before;
        }
        if (kind == B) {
            if (lk) set_link(next);
            if (region) return go_on(t.flow[seg].taken, target), result::end_after;
            if (lk && target != next) called(next);
            if (back) return result::back;
            if (has_follow) return result::follow;
            exit_to(target, aa);
            return result::end_after;
        }
        const bool use_ctr = kind != BCCTR && !(bo & 4), conditional = !(bo & 0x10);
        // Left to the cached interpreter in keyed code: a conditional branch to an absolute address (which has no key), and one
        // that links (set_link changes the flags the condition may be in).
        if (t.keyed && ((kind == BC && aa) || (lk && (use_ctr || conditional)))) return result::end_before;
        const bool want_set = bo & 8;
        if (use_ctr) {
            const u8 c = use(CTR);
            a.alui(SUB, true, def(CTR), 1);
            (void)c;
        }
        if (conditional) ready(s.cr[bi >> 2]);
        // A return of a callee folded into the region: to the block after its call, whatever LR says (nothing there writes it).
        const i32 back_to = region && kind == BCLR && !lk ? there(t.flow[seg].taken) : -1;
        // The address a bclr or bcctr goes to, into rdx (before LK writes LR); known where LR is a constant.
        bool constant_target = false;
        if (back_to >= 0) target = t.segments[static_cast<size_t>(back_to)].ea, constant_target = true;
        else if (kind == BCLR || kind == BCCTR) {
            const u32 k = kind == BCLR ? LR : CTR;
            if (is_known(k)) {
                touch(k);
                target = wrap(s.value[k] & ~3ull);
                constant_target = !(target >> 32);
            }
            if (constant_target && t.keyed) a.mov_imm(RDX, target), constant_target = false; // (a full address: no key of the PC's)
            else if (!constant_target) a.mov(sf, RDX, rm(k)), a.alui(AND, sf, RDX, -4);
        } else constant_target = true;
        if (lk) set_link(next);
        // (One that calls only where its condition holds: not noted.)
        if (lk && !use_ctr && !conditional && !(constant_target && target == next) && !region) called(next);
        const bool returns = kind == BCLR && !lk;
        if (returns && constant_target) came_back(target);

        // Jumps to l where the branch is (or is not) taken.
        const auto jump_if = [&](bool taken, label &l) {
            const auto counter = [&](bool goes, label &to) {
                a.test(sf, s.host[CTR], s.host[CTR]);
                const u8 passes = (bo & 2) ? CC_E : CC_NE;
                a.jcc(goes ? passes : inverse(passes), to);
            };
            if (!use_ctr && !conditional) {
                if (taken) a.jmp(l);
                return;
            }
            if (taken && use_ctr && conditional) {
                label &stays = make_label();
                counter(false, stays);
                jump_bit(bi, want_set, l);
                a.bind(stays);
                return;
            }
            if (use_ctr) counter(taken, l);
            if (conditional) jump_bit(bi, want_set == taken, l);
        };
        // What the CR field is on the side a jump took or left.
        const auto learn = [&](state &st, bool taken) {
            field &c = st.cr[bi >> 2];
            if (use_ctr || !conditional || (bi & 3) == 3 || taken != want_set) return;
            if (c.kind == field::CMP) c = {field::VAL, static_cast<u8>(8 >> (bi & 3))};
        };
        const bool expected = returns && !use_ctr && !conditional && !has_follow && t.return_to != ~0ull;
        const auto go = [this, returns, expected](bool is_constant, u64 to) {
            write_back();
            if (is_constant) return dispatch(to);
            if (returns && s.calls_n) {
                // Out of a callee the trace followed a call into: back to that caller, most likely.
                const u64 caller = s.calls[s.calls_n - 1].ea;
                --s.calls_n;
                a.mov_imm(RAX, caller), a.alu(CMP, true, RDX, RAX);
                a.jcc(CC_NE, later([this] { dispatch_dynamic(); }).from);
                return dispatch(caller);
            }
            if (expected) {
                a.mov_imm(RAX, t.return_to), a.alu(CMP, true, RDX, RAX);
                a.jcc(CC_NE, later([this] { dispatch_dynamic(); }).from);
                return dispatch(t.return_to);
            }
            dispatch_dynamic(returns);
        };
        if (region) {
            const block_flow &f = t.flow[seg];
            if (!use_ctr && !conditional) {
                if (kind == BC || back_to >= 0) go_on(f.taken, target);
                else falls = false, go(constant_target, target);
                return result::end_after;
            }
            // The side that is not laid out next by a jump, the other by going on.
            const i32 taken = kind == BC ? there(f.taken) : back_to, on = there(f.next);
            const bool turned = taken >= 0 && static_cast<u32>(taken) == seg + 1;
            const bool side = !turned;
            if (const i32 to = turned ? on : taken; to < 0) {
                cold &c = turned ? later([this, next] { exit_to(next); }) : later([go, constant_target, target] { go(constant_target, target); });
                jump_if(side, c.from);
                learn(c.st, side);
            } else {
                const u32 block = static_cast<u32>(to);
                join &j = joins[block];
                const bool behind = block <= seg;
                state &was = kept.add();
                was = s;
                learn(s, side);
                if (!met(block)) hand_on(block, s);
                else if (!j.made && !behind) make_place(block);
                const bool straight = !met(block) || (!behind && stands(j));
                s = was;
                if (straight) jump_if(side, j.at);
                else {
                    cold &c = later([this, block, behind, units = units_on()] {
                        set_units(units);
                        arrive(block, behind);
                        a.jmp(joins[block].at);
                    });
                    jump_if(side, c.from);
                    learn(c.st, side);
                }
            }
            learn(s, !side);
            go_on(turned ? taken : on, turned ? target : next);
            return result::end_after;
        }
        if (back && kind == BCLR) {
            if (!(constant_target && target == trace_start)) {
                if (constant_target) a.mov_imm(RDX, target);
                a.mov_imm(RAX, trace_start), a.alu(CMP, true, RDX, RAX);
                a.jcc(CC_NE, later([go] { go(false, 0); }).from);
            }
            return result::back;
        }
        if (has_follow && kind == BCLR) {
            // A return the trace expects: on where LR is that address.
            came_back(follow_ea);
            if (!(constant_target && target == follow_ea)) {
                if (constant_target) a.mov_imm(RDX, target);
                a.mov_imm(RAX, follow_ea), a.alu(CMP, true, RDX, RAX);
                a.jcc(CC_NE, later([go] { go(false, 0); }).from);
            }
            return result::follow;
        }
        if (has_follow || back) {
            const bool stays = back || follow_ea == target; // on where it is taken
            const u64 off = stays ? next : target;
            cold &c = later([go, off] { go(true, off); });
            jump_if(!stays, c.from);
            learn(c.st, !stays);
            learn(s, stays);
            return back ? result::back : result::follow;
        }
        if (!use_ctr && !conditional) {
            go(constant_target, target);
            return result::end_after;
        }
        cold &c = later([go, constant_target, target] { go(constant_target, target); });
        jump_if(true, c.from);
        learn(c.st, true);
        learn(s, false);
        exit_to(next);
        return result::end_after;
    }

    // ---- Every instruction but FP's and VMX's ----
    result emit(u32 op, u32 index) {
        const op_entry *e = PPC::decode(op);
        if (!e || !e->name || skipped(e->name, cia)) return result::end_before;
        const op_id id = e->id;
        const u32 rd = f_rd(op), ra = f_ra(op), rb = f_rb(op);
        const bool rc = op & 1, oe = (op >> 10) & 1;
        if (op == 0x7ffffb78u) { // or r31,r31,r31: the lowest thread priority, at the top of the kernel's spin loops
            // The console's thread gives its core up for 16 cycles here, and the spin counts around it were chosen with that
            // in every round. So many PAUSEs as the machine asks for (layout::spin_pause), then the hand-over as it was.
            for (u32 k = 0; k < L.spin_pause; ++k) a.put8(0xF3), a.put8(0x90);
            if (free) hand_over(next_address());
            return result::done;
        }
        if (access_desc k; describe_access(op, k)) return access(op, k, index);
        switch (id) {
            case op_id::b: case op_id::bc: case op_id::bclr: case op_id::bcctr: return branch(op, id);

            case op_id::addi:
            case op_id::addis: {
                const i64 imm = id == op_id::addi ? f_simm(op) : static_cast<i64>(static_cast<u64>(f_simm(op)) << 16);
                if (!ra) return set_known(rd, static_cast<u64>(imm)), result::done;
                if (is_known(ra)) return touch(ra), set_known(rd, s.value[ra] + static_cast<u64>(imm)), result::done;
                if (!imm) return copy(rd, ra), result::done;
                const u8 x = use(ra), d = def(rd);
                if (d == x) a.alui(ADD, true, d, static_cast<i32>(imm));
                else a.lea(true, d, at(x, static_cast<u32>(imm)));
                return result::done;
            }
            case op_id::addic:
            case op_id::addic_rc: return add_carry(rd, ra, false, -1, f_simm(op), 0, id == op_id::addic_rc), result::done;
            case op_id::subfic: return add_carry(rd, ra, true, -1, f_simm(op), 1, false), result::done;
            case op_id::mulli: {
                const u8 x = use(ra);
                a.imuli(true, def(rd), x, static_cast<i32>(f_simm(op)));
                return result::done;
            }
            case op_id::add: {
                if (oe) return result::end_before;
                if (is_known(ra) && is_known(rb)) touch(ra), touch(rb), set_known(rd, s.value[ra] + s.value[rb]);
                else {
                    const u8 x = use(ra), y = use(rb), d = def(rd);
                    if (d == x) a.alu(ADD, true, d, y);
                    else if (d == y) a.alu(ADD, true, d, x);
                    else a.lea(true, d, at(x, y, 0, 0));
                }
                if (rc) record(rd);
                return result::done;
            }
            case op_id::subf: {
                if (oe) return result::end_before;
                const u8 x = use(ra), y = use(rb), d = def(rd);
                if (d == y) a.alu(SUB, true, d, x);
                else if (d == x) a.neg(true, d), a.alu(ADD, true, d, y);
                else a.mov(true, d, y), a.alu(SUB, true, d, x);
                if (rc) record(rd);
                return result::done;
            }
            case op_id::neg: {
                if (oe) return result::end_before;
                const u8 x = use(ra), d = def(rd);
                if (d != x) a.mov(true, d, x);
                a.neg(true, d);
                if (rc) record(rd);
                return result::done;
            }
            case op_id::addc: if (oe) return result::end_before; return add_carry(rd, ra, false, static_cast<int>(rb), 0, 0, rc), result::done;
            case op_id::adde: if (oe) return result::end_before; return add_carry(rd, ra, false, static_cast<int>(rb), 0, 2, rc), result::done;
            case op_id::addze: if (oe) return result::end_before; return add_carry(rd, ra, false, -1, 0, 2, rc), result::done;
            case op_id::addme: if (oe) return result::end_before; return add_carry(rd, ra, false, -1, -1, 2, rc), result::done;
            case op_id::subfc: if (oe) return result::end_before; return add_carry(rd, ra, true, static_cast<int>(rb), 0, 1, rc), result::done;
            case op_id::subfe: if (oe) return result::end_before; return add_carry(rd, ra, true, static_cast<int>(rb), 0, 2, rc), result::done;
            case op_id::subfze: if (oe) return result::end_before; return add_carry(rd, ra, true, -1, 0, 2, rc), result::done;
            case op_id::subfme: if (oe) return result::end_before; return add_carry(rd, ra, true, -1, -1, 2, rc), result::done;
            case op_id::mullw:
            case op_id::mulld: {
                if (oe) return result::end_before;
                const u8 x = use(ra), y = use(rb);
                if (id == op_id::mullw) {
                    a.movsxd(RAX, x), a.movsxd(RCX, y), a.imul(true, RAX, RCX);
                    a.mov(true, def(rd), RAX);
                } else {
                    a.mov(true, RAX, x), a.imul(true, RAX, y);
                    a.mov(true, def(rd), RAX);
                }
                if (rc) record(rd);
                return result::done;
            }
            case op_id::mulhw:
            case op_id::mulhwu: {
                const u8 x = use(ra), y = use(rb);
                const bool sign = id == op_id::mulhw;
                if (sign) a.movsxd(RAX, x), a.movsxd(RCX, y);
                else a.mov(false, RAX, x), a.mov(false, RCX, y);
                a.imul(true, RAX, RCX);
                a.shi(sign ? SAR : SHR, true, RAX, 32);
                a.mov(true, def(rd, !sign), RAX);
                if (rc) record(rd);
                return result::done;
            }
            case op_id::mulhd:
            case op_id::mulhdu: {
                const u8 x = use(ra), y = use(rb);
                a.mov(true, RAX, x), a.muldiv(id == op_id::mulhd ? 5 : 4, true, y);
                a.mov(true, def(rd), RDX);
                if (rc) record(rd);
                return result::done;
            }
            case op_id::divw: case op_id::divwu: case op_id::divd: case op_id::divdu:
                return oe ? result::end_before : divide(op, id, rc);
            case op_id::cntlzw:
            case op_id::cntlzd: {
                const u8 x = use(rd);
                a.lzcnt(id == op_id::cntlzd, def(ra, true), x);
                if (rc) record(ra);
                return result::done;
            }
            case op_id::andi_rc: case op_id::andis_rc: case op_id::ori: case op_id::oris: case op_id::xori: case op_id::xoris:
                return logical_immediate(op, id);
            case op_id::and_: case op_id::andc: case op_id::or_: case op_id::orc: case op_id::xor_: case op_id::nand: case op_id::nor:
            case op_id::eqv: return logical(op, id, rc);
            case op_id::extsb:
            case op_id::extsh:
            case op_id::extsw: {
                const u8 x = use(rd), d = def(ra);
                if (id == op_id::extsb) a.movsx8(d, x);
                else if (id == op_id::extsh) a.movsx16(d, x);
                else a.movsxd(d, x);
                if (rc) record(ra);
                return result::done;
            }
            case op_id::cmpi: case op_id::cmpli: case op_id::cmp: case op_id::cmpl: {
                const bool wide = (op >> 21) & 1, sign = id == op_id::cmpi || id == op_id::cmp;
                touch(ra);
                ref y;
                if (id == op_id::cmpi) y = constant(static_cast<u64>(f_simm(op)));
                else if (id == op_id::cmpli) y = constant(op & 0xffff);
                else touch(rb), y = key(rb);
                set_compare((op >> 23) & 7, key(ra), y, sign, !wide);
                return result::done;
            }
            case op_id::rlwinm: case op_id::rlwnm: case op_id::rlwimi: case op_id::rldicl: case op_id::rldicr: case op_id::rldic:
            case op_id::rldimi: case op_id::rldcl: case op_id::rldcr: return rotate(op, id, rc);
            case op_id::slw: case op_id::srw: case op_id::sld: case op_id::srd: case op_id::sraw: case op_id::srawi: case op_id::srad:
            case op_id::sradi:
                return shift(op, id, rc);

            case op_id::crand: case op_id::crandc: case op_id::cror: case op_id::crorc: case op_id::crxor: case op_id::crnand:
            case op_id::crnor: case op_id::creqv: return cr_logical(op, id);
            case op_id::mcrf: {
                const u32 to = (op >> 23) & 7, from = (op >> 18) & 7;
                if (to == from) return result::done;
                if (s.cr[from].kind == field::MEM) a.movzx8(RAX, crf_at(from)), a.store8(crf_at(to), RAX);
                s.cr[to] = s.cr[from];
                return result::done;
            }
            case op_id::mfcr: {
                settle(0xff);
                a.movbe_load(8, RAX, crf_at(0)); // field 0's byte the highest
                a.alu(AND, true, RAX, a.k64(0x0f0f0f0f0f0f0f0full));
                const auto gather = [&](u32 k, u64 m) {
                    a.mov(true, RCX, RAX), a.shi(SHR, true, RCX, k), a.alu(OR, true, RAX, RCX);
                    if (m) a.alu(AND, true, RAX, a.k64(m));
                };
                gather(4, 0x00ff00ff00ff00ffull), gather(8, 0x0000ffff0000ffffull), gather(16, 0);
                a.mov(false, def(rd, true), RAX);
                return result::done;
            }
            case op_id::mtcrf: {
                const u32 fxm = (op >> 12) & 0xff;
                const u8 x = use(rd);
                for (u32 f = 0; f < 8; ++f) {
                    if (!(fxm & (0x80u >> f))) continue;
                    a.mov(false, RAX, x);
                    if (f != 7) a.shi(SHR, false, RAX, 28 - 4 * f);
                    a.alui(AND, false, RAX, 0xf);
                    a.store8(crf_at(f), RAX);
                    s.cr[f] = {};
                }
                return result::done;
            }

            case op_id::lwarx: case op_id::ldarx: case op_id::stwcx_rc: case op_id::stdcx_rc:
                if (t.keyed) return result::end_before;
                return reservation(op, id, index);
            case op_id::hostcall: {
                if (has_follow) return result::end_before;
                write_back();
                forget(false);
                a.lea(true, RCX, at(CPU)), a.mov_imm(RDX, op), full_pc(R8, cia), a.lea(true, R9, at(RS, L.rs_budget));
                call(c_entry<HOST_CALL>(&native_run_host_call));
                a.test(true, RAX, RAX);
                a.jcc(CC_E, later([this, index] { out(L.exit_interp, cia, index); }).from);
                a.mov(true, RDX, at(CPU, L.pc));
                dispatch_dynamic();
                return result::end_after;
            }
            case op_id::mftb: {
                const u32 spr = ra | rb << 5;
                if ((spr != 268 && spr != 269) || (live_time_base && (!free || !L.read_tb))) return result::end_before;
                if (live_time_base) a.lea(true, RCX, at(CPU)), call_keeping(read_tb_entry(L));
                else a.mov(true, RAX, at(CPU, L.shared)), a.mov(true, RAX, at(RAX, L.tb));
                if (spr == 269) a.shi(SHR, true, RAX, 32);
                a.mov(true, def(rd, spr == 269), RAX);
                return result::done;
            }
            case op_id::mfspr: return special_register(op, false);
            case op_id::mtspr: return special_register(op, true);

            // A trap: where its condition holds, out before it for the interpreter to take the interrupt.
            case op_id::tw: case op_id::twi: case op_id::td: case op_id::tdi: {
                if (!rd) return result::done;
                const bool imm = id == op_id::twi || id == op_id::tdi, w = id == op_id::td || id == op_id::tdi;
                const u8 x = use(ra), y = imm ? NOREG : use(rb);
                cold &c = later([this, index] { out(L.exit_interp, cia, index); });
                if (imm) a.alui(CMP, w, x, static_cast<i32>(f_simm(op)));
                else a.alu(CMP, w, x, y);
                static constexpr u8 conditions[5] = {CC_L, CC_G, CC_E, CC_B, CC_A};
                for (u32 i = 0; i < 5; ++i)
                    if (rd & (0x10u >> i)) a.jcc(conditions[i], c.from);
                return result::done;
            }
            case op_id::mfmsr: return a.mov(true, def(rd), at(CPU, L.msr)), result::done;
            // mtmsrd L=1: EE and RI from rS; out after it where EE is set and an interrupt may be pending.
            case op_id::mtmsrd: {
                if (!((op >> 16) & 1)) return write_msr(rd, true, index);
                constexpr u32 EE_RI = static_cast<u32>(MSR_EE | MSR_RI);
                const u8 x = use(rd);
                a.mov(true, RAX, at(CPU, L.msr));
                a.alui(AND, true, RAX, static_cast<i32>(~EE_RI));
                a.mov(false, RCX, x), a.alui(AND, false, RCX, static_cast<i32>(EE_RI));
                a.alu(OR, true, RAX, RCX);
                a.store(true, at(CPU, L.msr), RAX);
                cold &c = later([this, index] { refund(index + 1), write_back(), leave_ee(next_address()); });
                a.testi(false, RCX, static_cast<u32>(MSR_EE));
                if (!L.irq_hint) return a.jcc(CC_NE, c.from), result::done;
                const u32 closed = a.jcc8(CC_E);
                a.op(0, 0, 0x80, false, CMP, at(CPU, L.irq_hint), 1), a.put8(0);
                a.jcc(CC_NE, c.from);
                a.bind8(closed);
                return result::done;
            }
            // The rest of what changes the MSR: on in the new mode through mode_stub, all of it native.
            case op_id::mtmsr: return write_msr(rd, false, index);
            case op_id::rfid: case op_id::hrfid: {
                if (!native_modes()) return result::end_before;
                a.mov(true, RAX, at(CPU, L.shared)); // as isync
                a.op(0, 0, 0x80, false, CMP, at(RAX, L.hrmor_staged), 1), a.put8(0);
                a.jcc(CC_NE, later([this, index] { out(L.exit_interp, cia, index); }).from);
                write_back();
                a.mov(true, RCX, at(CPU, id == op_id::rfid ? L.srr1 : L.hsrr1));
                a.mov(true, RDX, at(CPU, id == op_id::rfid ? L.srr0 : L.hsrr0));
                a.alui(AND, true, RDX, -4);
                a.test(true, RCX, RCX); // SF
                const u32 wide = a.jcc8(CC_S);
                a.mov(false, RDX, RDX);
                a.bind8(wide);
                enter_mode();
                return result::end_after;
            }
            // The System Call interrupt (core::deliver).
            case op_id::sc: {
                const u32 lev = (op >> 5) & 0x7f;
                if (!native_modes() || lev > 1 || (t.keyed && next_address() >> 31)) return result::end_before;
                write_back();
                full_pc(RDX, next_address());
                a.store(true, at(CPU, L.srr0), RDX);
                a.mov(true, RAX, at(CPU, L.msr));
                a.mov_imm(RCX, SRR1_FROM_MSR);
                a.alu(AND, true, RCX, RAX);
                a.store(true, at(CPU, L.srr1), RCX);
                interrupt_msr(a, L, lev ? 0 : LPCR_LPES1);
                a.alui(ADD, true, at(CPU, L.interrupts_taken), 1);
                a.mov_imm(RDX, 0xc00);
                enter_mode();
                return result::end_after;
            }
            case op_id::isync: {
                if (L.hrmor_staged == ~0u) return result::end_before;
                a.mov(true, RAX, at(CPU, L.shared));
                a.op(0, 0, 0x80, false, CMP, at(RAX, L.hrmor_staged), 1), a.put8(0);
                a.jcc(CC_NE, later([this, index] { out(L.exit_interp, cia, index); }).from);
                return result::done;
            }
            // x86-64 keeps every order but a store's with a later load: the heavyweight sync's alone needs an instruction.
            case op_id::sync:
                if (((op >> 21) & 3) != 1) a.full_barrier();
                return result::done;
            case op_id::eieio: return result::done;
            case op_id::tlbsync: return a.full_barrier(), result::done;
            case op_id::dcbt: case op_id::dcbtst: case op_id::dcbf: case op_id::dcbst:
                report_unmodelled("ppc instruction run as a no-op (no caches are modelled)", e->name);
                return result::done;
            case op_id::dcbz: {
                const u32 size = (op & (1u << 21)) ? 128 : 32;
                mem m = window(ra ? static_cast<int>(ra) : -1, static_cast<int>(rb), 0, size);
                a.v3(0, 0x57, 0, 0, 0);
                for (u32 d = 0; d < size; d += 16, m.disp += 16) note_site(index), a.vstore(m, 0);
                return result::done;
            }
            default: break;
        }
        if (!L.guards) return result::end_before;
        const result r = floating(op, id, index);
        return r == result::end_before ? vector(op, e, index) : r;
    }

    // ---- Scalar floating point ----
    // The host's results, in FPSCR[RN]'s mode (engine::enter); no FPSCR status bits, as in the interpreter.
    void fp_record(u32 op) {
        if (!(op & 1)) return;
        a.mov(false, RAX, at(CPU, L.fpscr));
        a.shi(SHR, false, RAX, 28);
        a.store8(crf_at(1), RAX);
        s.cr[1] = {};
    }
    void to_single(u8 d, u8 x) { a.v3(3, 0x5a, 0, x, x), a.v3(2, 0x5a, d, 0, u8{0}); }

    result floating(u32 op, op_id id, u32 index) {
        const u32 ft = FPR + f_rd(op), fa = FPR + f_ra(op), fb = FPR + f_rb(op), fc = FPR + ((op >> 6) & 31);
        const u32 ra = f_ra(op), rb = f_rb(op);
        enum { ADDF, SUBF, MULF, DIVF, SQRTF, MADD, MSUB, RES, RSQRTE } kind = ADDF;
        bool single = false, negate = false;
        switch (id) {
            case op_id::lfs: case op_id::lfsu: case op_id::lfsx: case op_id::lfsux:
            case op_id::lfd: case op_id::lfdu: case op_id::lfdx: case op_id::lfdux:
            case op_id::stfs: case op_id::stfsu: case op_id::stfsx: case op_id::stfsux:
            case op_id::stfd: case op_id::stfdu: case op_id::stfdx: case op_id::stfdux: {
                uses_fp = true;
                const bool load = id == op_id::lfs || id == op_id::lfsu || id == op_id::lfsx || id == op_id::lfsux || id == op_id::lfd ||
                                  id == op_id::lfdu || id == op_id::lfdx || id == op_id::lfdux;
                const bool is_single = id == op_id::lfs || id == op_id::lfsu || id == op_id::lfsx || id == op_id::lfsux || id == op_id::stfs ||
                                       id == op_id::stfsu || id == op_id::stfsx || id == op_id::stfsux;
                const bool update = id == op_id::lfsu || id == op_id::lfsux || id == op_id::lfdu || id == op_id::lfdux || id == op_id::stfsu ||
                                    id == op_id::stfsux || id == op_id::stfdu || id == op_id::stfdux;
                const bool indexed = (op >> 26) == 31;
                const int base = !update && ra == 0 ? -1 : static_cast<int>(ra), idx = indexed ? static_cast<int>(rb) : -1;
                const i64 disp = indexed ? 0 : f_simm(op);
                if (is_single) scalar_mode();
                if (load) {
                    const mem m = window(base, idx, disp);
                    const u8 d = vpick(ft);
                    note_site(index);
                    a.movbe_load(is_single ? 4 : 8, RAX, m);
                    if (is_single) a.vmovd_to(0, RAX), a.v3(2, 0x5a, d, 0, u8{0});
                    else a.vmovq_to(d, RAX);
                    vcommit(ft, d);
                } else {
                    const u8 x = vuse(ft);
                    const mem m = window(base, idx, disp);
                    if (is_single) a.v3(3, 0x5a, 0, x, x), a.vmovd_from(RAX, 0);
                    else a.vmovq_from(RAX, x);
                    note_site(index);
                    a.movbe_store(is_single ? 4 : 8, m, RAX);
                }
                if (update) update_base(ra, idx, disp);
                return result::done;
            }
            case op_id::stfiwx: {
                uses_fp = true;
                const u8 x = vuse(ft);
                const mem m = window(ra ? static_cast<int>(ra) : -1, static_cast<int>(rb), 0);
                a.vmovd_from(RAX, x);
                note_site(index);
                a.movbe_store(4, m, RAX);
                return result::done;
            }
            case op_id::fmr: case op_id::fneg: case op_id::fabs: case op_id::fnabs: {
                uses_fp = true;
                const u8 x = vuse(fb), d = vdef(ft);
                constexpr u64 SIGN = 1ull << 63;
                if (id == op_id::fmr) a.vcopy(d, x);
                else if (id == op_id::fneg) a.v3(1, 0x57, d, x, a.k64(SIGN));
                else if (id == op_id::fabs) a.v3(1, 0x54, d, x, a.k64(~SIGN));
                else a.v3(1, 0x56, d, x, a.k64(SIGN));
                fp_record(op);
                return result::done;
            }
            case op_id::fsel: {
                uses_fp = true;
                scalar_mode();
                const u8 x = vuse(fa), y = vuse(fb), z = vuse(fc);
                a.v3(0, 0x57, 0, 0, u8{0});
                a.v3i(3, 0xc2, 1, 0, x, 0x12); // 0 <= FRA, ordered
                a.v3a(0x4b, vdef(ft), y, z, 1 << 4);
                fp_record(op);
                return result::done;
            }
            case op_id::fadd: kind = ADDF; break;
            case op_id::fadds: kind = ADDF, single = true; break;
            case op_id::fsub: kind = SUBF; break;
            case op_id::fsubs: kind = SUBF, single = true; break;
            case op_id::fmul: kind = MULF; break;
            case op_id::fmuls: kind = MULF, single = true; break;
            case op_id::fdiv: kind = DIVF; break;
            case op_id::fdivs: kind = DIVF, single = true; break;
            case op_id::fsqrt: kind = SQRTF; break;
            case op_id::fsqrts: kind = SQRTF, single = true; break;
            case op_id::fres: kind = RES, single = true; break;
            case op_id::frsqrte: kind = RSQRTE; break;
            case op_id::fmadd: kind = MADD; break;
            case op_id::fmadds: kind = MADD, single = true; break;
            case op_id::fmsub: kind = MSUB; break;
            case op_id::fmsubs: kind = MSUB, single = true; break;
            case op_id::fnmadd: kind = MADD, negate = true; break;
            case op_id::fnmadds: kind = MADD, single = negate = true; break;
            case op_id::fnmsub: kind = MSUB, negate = true; break;
            case op_id::fnmsubs: kind = MSUB, single = negate = true; break;
            case op_id::frsp: {
                uses_fp = true;
                scalar_mode();
                const u8 x = vuse(fb);
                to_single(vdef(ft), x);
                fp_record(op);
                return result::done;
            }
            case op_id::fcfid: {
                uses_fp = true;
                scalar_mode();
                a.vmovq_from(RAX, vuse(fb));
                a.v3(0, 0x57, 0, 0, u8{0});
                a.vex(3, 1, 0x2a, true, false, vdef(ft), 0, RAX);
                fp_record(op);
                return result::done;
            }
            case op_id::fctiw: case op_id::fctiwz: case op_id::fctid: case op_id::fctidz: {
                uses_fp = true;
                scalar_mode();
                const bool word = id == op_id::fctiw || id == op_id::fctiwz, zero = id == op_id::fctiwz || id == op_id::fctidz;
                const u8 x = vuse(fb), d = vdef(ft);
                // (d may be x: written only after the slow path has read it.)
                a.vex(3, 1, zero ? 0x2c : 0x2d, true, false, RAX, 0, x);
                label &resume = make_label();
                // Out of range: saturated; a NaN the most negative, a word's with nothing above it.
                cold &c = later([this, word, x, &resume] {
                    label &nan = make_label();
                    a.vex(1, 1, 0x2e, false, false, x, 0, x);
                    a.jcc(CC_P, nan);
                    a.v3(0, 0x57, 0, 0, u8{0});
                    a.vex(1, 1, 0x2e, false, false, 0, 0, x); // 0 > x
                    a.mov_imm_flags(RAX, word ? static_cast<u64>(static_cast<i64>(INT32_MIN)) : 1ull << 63);
                    a.jcc(CC_A, resume);
                    a.mov_imm(RAX, word ? INT32_MAX : static_cast<u64>(INT64_MAX));
                    a.jmp(resume);
                    a.bind(nan);
                    a.mov_imm(RAX, word ? 0x80000000ull : 1ull << 63);
                    a.jmp(resume);
                });
                if (word) a.movsxd(RCX, RAX), a.alu(CMP, true, RCX, RAX), a.jcc(CC_NE, c.from);
                else a.alui(CMP, true, RAX, 1), a.jcc(CC_O, c.from);
                a.bind(resume);
                a.vmovq_to(d, RAX);
                fp_record(op);
                return result::done;
            }
            case op_id::fcmpu:
            case op_id::fcmpo: {
                uses_fp = true;
                touch(KEYS + fa), touch(KEYS + fb);
                s.cr[(op >> 23) & 7] = s.cr[FPCC] = {field::FCMP, 0, false, false, key(fa), key(fb)};
                return result::done;
            }
            case op_id::mffs: {
                uses_fp = true;
                settle(1u << FPCC);
                a.mov(false, RAX, at(CPU, L.fpscr));
                a.vmovd_to(vdef(ft), RAX);
                fp_record(op);
                return result::done;
            }
            // mtfsf: the fields FLM selects, VX and FEX summarised. An enable set: the interpreter's. NI changed: out after it, the
            // next chain's context by the new one. RN alone: the host's MXCSR in the new mode, and on (Far Cry 3 sets it and puts it
            // back some 40,000 times a second as it rounds, each one the chain's end before).
            case op_id::mtfsf: {
                if (!L.exit_mode || ((op >> 25) & 1) || ((op >> 16) & 1)) return result::end_before;
                uses_fp = true;
                const u32 flm = (op >> 17) & 0xff;
                u32 mask = 0;
                for (u32 i = 0; i < 8; ++i)
                    if ((flm >> (7 - i)) & 1) mask |= 0xfu << (4 * (7 - i));
                constexpr u32 VX = 1u << 29, FEX = 1u << 30, VX_ALL = 0x01f80700u, ENABLES = 0xf8u;
                settle(1u << FPCC);
                const u8 x = vuse(fb);
                a.mov(false, RCX, at(CPU, L.fpscr));
                a.vmovd_from(RAX, x);
                a.alui(AND, false, RAX, static_cast<i32>(mask));
                a.mov(false, RDX, RCX), a.alui(AND, false, RDX, static_cast<i32>(~mask));
                a.alu(OR, false, RAX, RDX);
                a.alui(AND, false, RAX, static_cast<i32>(~(VX | FEX)));
                a.testi(false, RAX, VX_ALL);
                const u32 no_vx = a.jcc8(CC_E);
                a.alui(OR, false, RAX, static_cast<i32>(VX));
                a.bind8(no_vx);
                a.mov(false, RDX, RAX), a.shi(SHR, false, RDX, 22), a.alu(AND, false, RDX, RAX);
                a.testi(false, RDX, ENABLES);
                const u32 no_fex = a.jcc8(CC_E);
                a.alui(OR, false, RAX, static_cast<i32>(FEX));
                a.bind8(no_fex);
                a.testi(false, RAX, ENABLES);
                a.jcc(CC_NE, later([this, index] { out(L.exit_interp, cia, index); }).from);
                a.store(false, at(CPU, L.fpscr), RAX);
                a.alu(XOR, false, RCX, RAX);
                fp_record(op);
                a.testi(false, RCX, 7);
                if (!L.rs_thread || !L.th_rounding) {
                    a.jcc(CC_NE, later([this, index] { out(L.exit_mode, next_address(), index + 1); }).from);
                    return result::done;
                }
                const u32 same = a.jcc8(CC_E);
                a.testi(false, RCX, 4);
                a.jcc(CC_NE, later([this, index] { out(L.exit_mode, next_address(), index + 1); }).from);
                // The thread's record of both, as engine::enter's; and the slot VMX's arithmetic goes back to it from.
                a.mov(true, RDX, at(RS, L.rs_thread));
                a.mov(false, RAX, at(CPU, L.fpscr)), a.alui(AND, false, RAX, 3);
                a.store(false, at(RDX, L.th_rounding), RAX);
                a.lea(false, RAX, at(RAX, RAX, 1, 0)); // MXCSR.RC (nearest, down, up, zero) is 3 RN (nearest, zero, up, down) modulo 4
                a.alui(AND, false, RAX, 3), a.shi(SHL, false, RAX, 13);
                a.mov(false, RCX, at(RDX, L.th_fpcr)), a.alui(AND, false, RCX, ~(3 << 13));
                a.alu(OR, false, RAX, RCX);
                a.store(true, at(RDX, L.th_fpcr), RAX);
                if (s.mxcsr_saved) a.store(false, slot(MXCSR_SLOT), RAX);
                if (!s.vmx_mode) a.vldmxcsr(at(RDX, L.th_fpcr));
                a.bind8(same);
                return result::done;
            }
            default: return result::end_before;
        }
        // Arithmetic: the host's double result, a single one rounded to single after it; a negative multiply-add's negated
        // unless a NaN.
        uses_fp = true;
        scalar_mode();
        const bool takes_a = kind != SQRTF && kind != RES && kind != RSQRTE, fused = kind == MADD || kind == MSUB;
        const u8 x = takes_a ? vuse(fa) : NOREG, y = kind != MULF ? vuse(fb) : NOREG, z = kind == MULF || fused ? vuse(fc) : NOREG;
        const u8 d = vdef(ft);
        u8 v = d;
        switch (kind) {
            case ADDF: a.v3(3, 0x58, d, x, y); break;
            case SUBF: a.v3(3, 0x5c, d, x, y); break;
            case MULF: a.v3(3, 0x59, d, x, z); break;
            case DIVF: a.v3(3, 0x5e, d, x, y); break;
            case SQRTF: a.v3(3, 0x51, d, y, y); break;
            case RES:
            case RSQRTE:
                a.vload64(0, a.k64(std::bit_cast<u64>(1.0)));
                if (kind == RSQRTE) a.v3(3, 0x51, 1, y, y), a.v3(3, 0x5e, d, 0, u8{1});
                else a.v3(3, 0x5e, d, 0, y);
                break;
            default: {
                const u32 minus = kind == MSUB ? 2 : 0;
                if (d == x) a.fma(0xa9 + minus, true, d, z, y);      // d = z * d + y
                else if (d == z) a.fma(0xa9 + minus, true, d, x, y); // d = x * d + y
                else {
                    if (d != y) a.vcopy(d, y);
                    a.fma(0xb9 + minus, true, d, x, z); // d = x * z + d
                }
            }
        }
        if (single) to_single(d, v);
        if (negate) {
            a.v3i(3, 0xc2, 1, d, d, 3);                       // a NaN's lane
            a.v3(1, 0x55, 1, 1, a.k64(1ull << 63));           // else the sign
            a.v3(1, 0x57, d, d, u8{1});
        }
        fp_record(op);
        return result::done;
    }

    // ---- VMX ----
    // A VR's word i is lane i; its byte i lies at i ^ 3 and its halfword i in lane i ^ 1. Ops on whole elements need no
    // more than that; the others work through byte shuffles that account for it.
    opnd vrm(u32 k) {
        if (s.vhost[k] == NOREG && !used_later(KEYS + k)) return touch(KEYS + k), opnd(v_at(k));
        return vuse(k);
    }
    mem rev32() { return a.k128(REV32_LO, REV32_HI); }
    void dup8(u8 x, u8 gpr) { a.vmovd_to(x, gpr), a.v38(0x78, x, 0, x); }
    // A byte shuffle's control: f(p) for each byte p.
    template<class F> mem control(F &&f) {
        u64 half[2]{};
        for (u32 p = 0; p < 16; ++p) half[p / 8] |= static_cast<u64>(static_cast<u8>(f(p))) << (8 * (p % 8));
        return a.k128(half[0], half[1]);
    }
    // CR6 of a vector compare's record form: 8 where every element is true, 2 where none is.
    void record_cr6(u8 x) {
        a.vex(1, 1, 0xd7, false, false, RAX, 0, x);
        a.mov_imm(RCX, 0), a.mov_imm(RDX, 8);
        a.alui(CMP, false, RAX, 0xffff);
        a.cmov(CC_E, false, RCX, RDX);
        a.mov_imm(RDX, 2);
        a.test(false, RAX, RAX);
        a.cmov(CC_E, false, RCX, RDX);
        a.store8(crf_at(6), RCX);
        s.cr[6] = {};
    }
    // VSCR[SAT] set where x and y differ (or, y none, where x has a bit set).
    void saturated(u8 x, u8 y = NOREG) {
        if (y != NOREG) {
            a.v3(1, 0x74, x, x, y);
            a.vex(1, 1, 0xd7, false, false, RAX, 0, x);
            a.alui(CMP, false, RAX, 0xffff);
        } else a.vex(1, 2, 0x17, false, false, x, 0, x); // vptest
        a.setcc(CC_NE, RAX);
        a.op(0, 0, 0x08, false, RAX, at(CPU, L.vscr), 0, true);
    }
    void vconstant(u32 k, u64 lo, u64 hi) {
        const u8 d = vdef(k);
        if (!lo && !hi) a.v3(0, 0x57, d, d, d);
        else if (!~lo && !~hi) a.v3(1, 0x76, d, d, d);
        else a.vload(d, a.k128(lo, hi));
    }
    result float_two(u32 code, u32 vd, u32 va, u32 vb) {
        uses_vec = true;
        vector_mode();
        const u8 x = vuse(va);
        const opnd y = vrm(vb);
        a.v3(0, code, vdef(vd), x, y);
        return result::done;
    }

    result vector(u32 op, const op_entry *e, u32 index) {
        const std::string_view name = e->name;
        if (name[0] != 'v' && !name.starts_with("lv") && !name.starts_with("stv")) return result::end_before;
        const op_id id = e->id;
        const bool v128 = vmx128(id);
        const op_id bid = vmx_base(id);
        const u32 vd = v128 ? (((op >> 21) & 31) | (((op >> 2) & 3) << 5)) : ((op >> 21) & 31);
        const u32 va = v128 ? (((op >> 16) & 31) | (((op >> 5) & 1) << 5) | (((op >> 10) & 1) << 6)) : ((op >> 16) & 31);
        const u32 vb = v128 ? (((op >> 11) & 31) | ((op & 3) << 5)) : ((op >> 11) & 31);
        const u32 ra = f_ra(op), rb = f_rb(op), imm5 = (op >> 16) & 31;
        const int base = ra ? static_cast<int>(ra) : -1, idx = static_cast<int>(rb);
        const bool records = op & (v128 ? 0x40u : 0x400u);
        constexpr u64 ONES = ~0ull;
        const auto fbits = [](float f) { return std::bit_cast<u32>(f); };
        // Bitwise and element-wise ops of one instruction.
        const auto two = [&](u32 map, u32 code, u32 x, u32 y) {
            uses_vec = true;
            const u8 p = vuse(x);
            const opnd q = vrm(y);
            a.vex(1, map, code, false, false, vdef(vd), p, q);
            return result::done;
        };
        const auto shuffle_words = [&](u32 x, u32 imm) {
            uses_vec = true;
            const opnd q = vrm(x);
            a.v3i(1, 0x70, vdef(vd), 0, q, imm);
            return result::done;
        };
        const auto shuffle_bytes = [&](u32 x, const mem &c) {
            uses_vec = true;
            const u8 p = vuse(x);
            a.v38(0x00, vdef(vd), p, c);
            return result::done;
        };

        switch (bid) {
            // ---- Loads and stores ----
            // (lvebx, lvehx and lvewx load the whole aligned quadword, as ppc_vmx.cpp.)
            case op_id::lvebx: case op_id::lvehx:
                if (v128) return result::end_before;
                [[fallthrough]];
            case op_id::lvx: case op_id::lvxl: case op_id::lvewx: {
                uses_vec = true;
                const mem m = window(base, idx, 0, 16);
                const u8 d = vpick(vd);
                note_site(index);
                a.vload(d, m);
                a.v38(0x00, d, d, rev32());
                vcommit(vd, d);
                return result::done;
            }
            case op_id::stvx: case op_id::stvxl: {
                uses_vec = true;
                const u8 x = vuse(vd);
                a.v38(0x00, 0, x, rev32());
                const mem m = window(base, idx, 0, 16);
                note_site(index);
                a.vstore(m, 0);
                return result::done;
            }
            // The permute control: bytes sh + i, or 16 - sh + i.
            case op_id::lvsl: case op_id::lvsr: {
                uses_vec = true;
                if (base >= 0) a.lea(false, RCX, at(use(ra), use(rb), 0, 0));
                else a.mov(false, RCX, use(rb));
                a.alui(AND, false, RCX, 15);
                if (bid == op_id::lvsr) a.neg(false, RCX), a.alui(ADD, false, RCX, 16);
                dup8(0, RCX);
                a.v3(1, 0xfc, vdef(vd), 0, rev32());
                return result::done;
            }
            // The quadword's bytes from the address on, at the left; or those before it, at the right; zeros elsewhere.
            case op_id::lvlx: case op_id::lvlxl: case op_id::lvrx: case op_id::lvrxl: {
                uses_vec = true;
                const bool left = bid == op_id::lvlx || bid == op_id::lvlxl;
                const mem m = window(base, idx, 0, 16, true);
                a.alui(ADD, false, RDX, left ? 0x70 : -16); // bit 7 set where the byte is outside: a zero
                dup8(1, RDX);
                a.v3(1, 0xfc, 1, 1, rev32());
                const u8 d = vpick(vd);
                note_site(index);
                a.vload(d, m);
                a.v38(0x00, d, d, u8{1});
                vcommit(vd, d);
                return result::done;
            }
            // The element the address names, at the address aligned to it.
            case op_id::stvewx: case op_id::stvehx: case op_id::stvebx: {
                if (v128 && bid != op_id::stvewx) return result::end_before;
                uses_vec = true;
                const u32 size = bid == op_id::stvewx ? 4 : bid == op_id::stvehx ? 2 : 1;
                const u8 x = vuse(vd);
                const mem m = window(base, idx, 0, size, true);
                a.vstore(slot(QUAD_SLOT), x);
                if (size == 4) a.alui(AND, false, RDX, 12);
                else if (size == 2) a.alui(AND, false, RDX, 14), a.alui(XOR, false, RDX, 2);
                else a.alui(XOR, false, RDX, 3);
                const mem element = at(RS, RDX, 0, static_cast<i32>(L.rs_spill + 8 * QUAD_SLOT));
                if (size == 4) a.mov(false, RAX, element);
                else if (size == 2) a.movzx16(RAX, element);
                else a.movzx8(RAX, element);
                note_site(index);
                if (size == 1) a.store8(m, RAX);
                else a.movbe_store(size, m, RAX);
                return result::done;
            }
            // vS's bytes from its start to the end of the address's quadword (stvlx), or its last sh bytes from the
            // quadword's start (stvrx, none where sh is 0): stores by the count's bits, never a byte outside them.
            case op_id::stvlx: case op_id::stvlxl: case op_id::stvrx: case op_id::stvrxl: {
                uses_vec = true;
                const bool left = bid == op_id::stvlx || bid == op_id::stvlxl;
                const u8 x = vuse(vd);
                const mem m = window(base, idx, 0, left ? 1 : 16, true);
                host_address(RCX, m);
                if (left) {
                    a.v38(0x00, 0, x, rev32());
                    a.neg(false, RDX), a.alui(ADD, false, RDX, 16);
                } else {
                    a.mov(false, RAX, RDX), a.neg(false, RAX), a.alui(ADD, false, RAX, 16);
                    dup8(1, RAX);
                    a.v3(1, 0xfc, 1, 1, control([](u32 p) { return p; }));
                    a.v3(1, 0xef, 1, 1, a.k8(3));
                    a.v38(0x00, 0, x, u8{1});
                }
                u32 done = 0;
                if (left) {
                    a.testi(false, RDX, 16);
                    const u32 less = a.jcc8(CC_E);
                    note_site(index);
                    a.vstore(at(RCX), 0);
                    done = a.jmp8();
                    a.bind8(less);
                }
                for (u32 size : {8u, 4u, 2u, 1u}) {
                    a.testi(false, RDX, size);
                    const u32 skip = a.jcc8(CC_E);
                    if (size < 4) a.vmovd_from(RAX, 0);
                    note_site(index);
                    if (size == 8) a.vstore64(at(RCX), 0);
                    else if (size == 4) a.vstore32(at(RCX), 0);
                    else if (size == 2) a.store16(at(RCX), RAX);
                    else a.store8(at(RCX), RAX);
                    if (size > 1) a.vshift_imm(0x73, 3, 0, 0, size), a.alui(ADD, true, RCX, static_cast<i32>(size));
                    a.bind8(skip);
                }
                if (left) a.bind8(done);
                return result::done;
            }

            // ---- Bits ----
            case op_id::vand: return two(1, 0xdb, va, vb);
            case op_id::vandc: return two(1, 0xdf, vb, va);
            case op_id::mfvscr: {
                if (!L.vscr) break;
                uses_vec = true;
                const u8 d = vdef(vd);
                a.vload32(d, at(CPU, L.vscr));
                a.vshift_imm(0x73, 7, d, d, 12); // its last word
                return result::done;
            }
            // Another NJ is another mode (ci::vec_off): out through mode_stub, which chooses the run state again.
            case op_id::mtvscr: {
                if (!L.vscr || !native_modes()) break;
                uses_vec = true;
                a.vex(1, 3, 0x16, false, false, vuse(vb), 0, RCX, 1), a.put8(3); // vpextrd
                a.alui(AND, false, RCX, 1 << 16 | 1);
                a.mov(false, RAX, at(CPU, L.vscr));
                a.store(false, at(CPU, L.vscr), RCX);
                a.alu(XOR, false, RAX, RCX);
                a.testi(false, RAX, 1u << 16);
                a.jcc(CC_NE, later([this, index] {
                                 refund(index + 1), write_back();
                                 full_pc(RDX, next_address());
                                 a.mov(true, RCX, at(CPU, L.msr));
                                 enter_mode();
                             }).from);
                return result::done;
            }
            case op_id::vor:
                if (va == vb) {
                    uses_vec = true;
                    const u8 x = vuse(va);
                    a.vcopy(vdef(vd), x);
                    return result::done;
                }
                return two(1, 0xeb, va, vb);
            case op_id::vxor:
                if (va == vb) return uses_vec = true, vconstant(vd, 0, 0), result::done;
                return two(1, 0xef, va, vb);
            case op_id::vnor: {
                uses_vec = true;
                const u8 x = vuse(va);
                const opnd y = vrm(vb);
                a.v3(1, 0xeb, 0, x, y);
                a.v3(1, 0xef, vdef(vd), 0, a.k64(ONES));
                return result::done;
            }
            // vA's bits where the mask's are clear, vB's where set; vsel128's mask is vD's old value.
            case op_id::vsel: {
                uses_vec = true;
                const u8 m = vuse(v128 ? vd : (op >> 6) & 31), x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, m, y);
                a.v3(1, 0xdf, 1, m, x);
                a.v3(1, 0xeb, vdef(vd), 0, u8{1});
                return result::done;
            }

            // ---- Elements ----
            case op_id::vaddubm: if (v128) break; return two(1, 0xfc, va, vb);
            case op_id::vadduhm: if (v128) break; return two(1, 0xfd, va, vb);
            case op_id::vadduwm: return two(1, 0xfe, va, vb);
            case op_id::vsububm: if (v128) break; return two(1, 0xf8, va, vb);
            case op_id::vsubuhm: if (v128) break; return two(1, 0xf9, va, vb);
            case op_id::vsubuwm: if (v128) break; return two(1, 0xfa, va, vb);
            case op_id::vmaxub: if (v128) break; return two(1, 0xde, va, vb);
            case op_id::vmaxsh: if (v128) break; return two(1, 0xee, va, vb);
            case op_id::vmaxsb: if (v128) break; return two(2, 0x3c, va, vb);
            case op_id::vmaxuh: if (v128) break; return two(2, 0x3e, va, vb);
            case op_id::vmaxsw: return two(2, 0x3d, va, vb);
            case op_id::vmaxuw: return two(2, 0x3f, va, vb);
            case op_id::vminub: if (v128) break; return two(1, 0xda, va, vb);
            case op_id::vminsh: if (v128) break; return two(1, 0xea, va, vb);
            case op_id::vminsb: if (v128) break; return two(2, 0x38, va, vb);
            case op_id::vminuh: if (v128) break; return two(2, 0x3a, va, vb);
            case op_id::vminsw: return two(2, 0x39, va, vb);
            case op_id::vminuw: return two(2, 0x3b, va, vb);
            case op_id::vavgub: if (v128) break; return two(1, 0xe0, va, vb);
            case op_id::vavguh: if (v128) break; return two(1, 0xe3, va, vb);
            case op_id::vavgsb: case op_id::vavgsh: {
                if (v128) break;
                uses_vec = true;
                const mem sign = bid == op_id::vavgsb ? a.k8(0x80) : a.k32(0x80008000u);
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xef, 0, x, sign), a.v3(1, 0xef, 1, y, sign);
                a.v3(1, bid == op_id::vavgsb ? 0xe0 : 0xe3, 0, 0, u8{1});
                a.v3(1, 0xef, vdef(vd), 0, sign);
                return result::done;
            }
            case op_id::vavguw: case op_id::vavgsw: { // (a | b) - ((a ^ b) >> 1)
                if (v128) break;
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xeb, 0, x, y), a.v3(1, 0xef, 1, x, y);
                a.vshift_imm(0x72, bid == op_id::vavguw ? 2 : 4, 1, 1, 1);
                a.v3(1, 0xfa, vdef(vd), 0, u8{1});
                return result::done;
            }
            // The saturating sums and differences, VSCR[SAT] where the wrapping one differs.
            case op_id::vaddubs: case op_id::vadduhs: case op_id::vaddsbs: case op_id::vaddshs: case op_id::vsububs: case op_id::vsubuhs:
            case op_id::vsubsbs: case op_id::vsubshs: case op_id::vadduws: case op_id::vsubuws: case op_id::vaddsws: case op_id::vsubsws: {
                if (v128 || !L.vscr) break;
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                struct row { op_id id; u8 saturating, wrapping; };
                static constexpr row rows[] = {
                    {op_id::vaddubs, 0xdc, 0xfc}, {op_id::vadduhs, 0xdd, 0xfd}, {op_id::vaddsbs, 0xec, 0xfc}, {op_id::vaddshs, 0xed, 0xfd},
                    {op_id::vsububs, 0xd8, 0xf8}, {op_id::vsubuhs, 0xd9, 0xf9}, {op_id::vsubsbs, 0xe8, 0xf8}, {op_id::vsubshs, 0xe9, 0xf9},
                    {op_id::vadduws, 0, 0xfe},    {op_id::vsubuws, 0, 0xfa},    {op_id::vaddsws, 0, 0xfe},    {op_id::vsubsws, 0, 0xfa},
                };
                const row *r = rows;
                while (r->id != bid) ++r;
                a.v3(1, r->wrapping, 1, x, y);
                if (r->saturating) a.v3(1, r->saturating, 0, x, y);
                else if (bid == op_id::vadduws) {
                    a.v3(1, 0xef, 0, y, a.k64(ONES));
                    a.v38(0x3b, 0, 0, x); // min(a, ~b) + b
                    a.v3(1, 0xfe, 0, 0, y);
                } else if (bid == op_id::vsubuws) {
                    a.v38(0x3f, 0, x, y); // max(a, b) - b
                    a.v3(1, 0xfa, 0, 0, y);
                } else {
                    // Overflowed (the sign's bit of a word): the largest value of a's sign.
                    a.v3(1, 0xef, 2, x, u8{1});
                    a.v3(1, 0xef, 3, bid == op_id::vaddsws ? y : x, bid == op_id::vaddsws ? u8{1} : y);
                    a.v3(1, 0xdb, 2, 2, u8{3});
                    a.vshift_imm(0x72, 4, 3, x, 31);
                    a.v3(1, 0xef, 3, 3, a.k32(0x7fffffffu));
                    a.v3a(0x4a, 0, 1, u8{3}, 2 << 4);
                }
                const u8 d = vdef(vd);
                a.vcopy(d, 0);
                saturated(1, d);
                return result::done;
            }
            case op_id::vcmpequb: case op_id::vcmpequh: case op_id::vcmpequw: case op_id::vcmpgtsb: case op_id::vcmpgtsh: case op_id::vcmpgtsw:
            case op_id::vcmpgtub: case op_id::vcmpgtuh: case op_id::vcmpgtuw: {
                if (v128 && id != op_id::vcmpequw128) break;
                const bool equal = bid == op_id::vcmpequb || bid == op_id::vcmpequh || bid == op_id::vcmpequw;
                const bool sign = bid == op_id::vcmpgtsb || bid == op_id::vcmpgtsh || bid == op_id::vcmpgtsw;
                const u32 size = bid == op_id::vcmpequb || bid == op_id::vcmpgtsb || bid == op_id::vcmpgtub   ? 0
                                 : bid == op_id::vcmpequh || bid == op_id::vcmpgtsh || bid == op_id::vcmpgtuh ? 1
                                                                                                              : 2;
                if (equal || sign) two(1, (equal ? 0x74 : 0x64) + size, va, vb);
                else {
                    uses_vec = true;
                    const mem top = size == 0 ? a.k8(0x80) : size == 1 ? a.k32(0x80008000u) : a.k32(0x80000000u);
                    const u8 x = vuse(va), y = vuse(vb);
                    a.v3(1, 0xef, 0, x, top), a.v3(1, 0xef, 1, y, top);
                    a.v3(1, 0x64 + size, vdef(vd), 0, u8{1});
                }
                if (records) record_cr6(s.vhost[vd]);
                return result::done;
            }

            // ---- Shifts ----
            case op_id::vslw: case op_id::vsrw: case op_id::vsraw: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, y, a.k32(31));
                a.v38(bid == op_id::vslw ? 0x47 : bid == op_id::vsrw ? 0x45 : 0x46, vdef(vd), x, u8{0});
                return result::done;
            }
            case op_id::vrlw: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, y, a.k32(31));
                a.vload(1, a.k32(32)), a.v3(1, 0xfa, 1, 1, u8{0});
                a.v38(0x47, 0, x, u8{0}), a.v38(0x45, 1, x, u8{1});
                a.v3(1, 0xeb, vdef(vd), 0, u8{1});
                return result::done;
            }
            // Each word's two halfwords apart, each shifted as a word by its own count.
            case op_id::vslh: case op_id::vsrh: case op_id::vsrah: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, y, a.k32(15));
                a.vshift_imm(0x72, 2, 1, y, 16), a.v3(1, 0xdb, 1, 1, a.k32(15));
                if (bid == op_id::vslh) {
                    a.v38(0x47, 2, x, u8{0});
                    a.v3(1, 0xdb, 3, x, a.k32(0xffff0000u)), a.v38(0x47, 3, 3, u8{1});
                } else if (bid == op_id::vsrh) {
                    a.v3(1, 0xdb, 2, x, a.k32(0x0000ffffu)), a.v38(0x45, 2, 2, u8{0});
                    a.v38(0x45, 3, x, u8{1});
                } else {
                    a.vshift_imm(0x72, 6, 2, x, 16), a.v38(0x46, 2, 2, u8{0}), a.vshift_imm(0x72, 2, 2, 2, 16);
                    a.v38(0x46, 3, x, u8{1});
                }
                a.v3a(0x0e, vdef(vd), 2, u8{3}, 0xaa);
                return result::done;
            }

            // ---- Halfword products ----
            // The even elements are the words' upper halves, the odd ones their lower.
            case op_id::vmulesh: case op_id::vmulosh: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, x, a.k32(bid == op_id::vmulesh ? 0xffff0000u : 0x0000ffffu));
                a.v3(1, 0xf5, vdef(vd), 0, y);
                return result::done;
            }
            case op_id::vmuleuh: case op_id::vmulouh: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                if (bid == op_id::vmuleuh) a.vshift_imm(0x72, 2, 0, x, 16), a.vshift_imm(0x72, 2, 1, y, 16);
                else a.v3(1, 0xdb, 0, x, a.k32(0x0000ffffu)), a.v3(1, 0xdb, 1, y, a.k32(0x0000ffffu));
                a.v38(0x40, vdef(vd), 0, u8{1});
                return result::done;
            }
            case op_id::vmladduhm: case op_id::vmsumshm: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb), z = vuse((op >> 6) & 31);
                a.v3(1, bid == op_id::vmladduhm ? 0xd5 : 0xf5, 0, x, y);
                a.v3(1, bid == op_id::vmladduhm ? 0xfd : 0xfe, vdef(vd), 0, z);
                return result::done;
            }
            // (vA * vB, with 0x4000 added for the rounding one) >> 15, and vC, saturating: each word's halves apart, as words.
            case op_id::vmhaddshs: case op_id::vmhraddshs: {
                if (!L.vscr) break;
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb), z = vuse((op >> 6) & 31);
                a.v3(1, 0xdb, 0, x, a.k32(0x0000ffffu)), a.v3(1, 0xf5, 0, 0, y);
                a.v3(1, 0xdb, 1, x, a.k32(0xffff0000u)), a.v3(1, 0xf5, 1, 1, y);
                if (bid == op_id::vmhraddshs) a.v3(1, 0xfe, 0, 0, a.k32(0x4000)), a.v3(1, 0xfe, 1, 1, a.k32(0x4000));
                a.vshift_imm(0x72, 4, 0, 0, 15), a.vshift_imm(0x72, 4, 1, 1, 15);
                a.vshift_imm(0x72, 6, 2, z, 16), a.vshift_imm(0x72, 4, 2, 2, 16), a.v3(1, 0xfe, 0, 0, u8{2});
                a.vshift_imm(0x72, 4, 2, z, 16), a.v3(1, 0xfe, 1, 1, u8{2});
                a.v3(1, 0xfe, 2, 0, a.k32(0x8000)), a.v3(1, 0xfe, 3, 1, a.k32(0x8000));
                a.v3(1, 0xeb, 2, 2, u8{3}), a.vshift_imm(0x72, 2, 2, 2, 16);
                a.v3(1, 0x6b, 0, 0, u8{1});
                a.vshift_imm(0x73, 3, 1, 0, 8);
                a.v3(1, 0x61, vdef(vd), 0, u8{1});
                saturated(2);
                return result::done;
            }
            // Each word's two halfwords apart, each in both halves of a word, shifted left by its own count: the rotated
            // halfword is the word's upper half.
            case op_id::vrlh: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, 0xdb, 0, y, a.k32(15));
                a.vshift_imm(0x72, 2, 1, y, 16), a.v3(1, 0xdb, 1, 1, a.k32(15));
                a.v38(0x00, 2, x, control([](u32 p) { return (p & ~3u) | (p & 1); }));
                a.v38(0x00, 3, x, control([](u32 p) { return (p & ~3u) | 2 | (p & 1); }));
                a.v38(0x47, 0, 2, u8{0}), a.v38(0x47, 1, 3, u8{1});
                a.vshift_imm(0x72, 2, 0, 0, 16);
                a.v3a(0x0e, vdef(vd), 0, u8{1}, 0xaa);
                return result::done;
            }
            // Whole octets, (vB's byte 15 >> 3) & 15 of them.
            case op_id::vslo: case op_id::vsro: {
                uses_vec = true;
                const bool left = bid == op_id::vslo;
                const u8 x = vuse(va), y = vuse(vb);
                a.v38(0x00, 0, y, a.k8(12));
                a.vshift_imm(0x71, 2, 0, 0, 3), a.v3(1, 0xdb, 0, 0, a.k8(15));
                if (left) a.v3(1, 0xfc, 0, 0, control([](u32 p) { return (p ^ 3) + 0x70; }));
                else a.vload(1, rev32()), a.v3(1, 0xf8, 0, 1, u8{0});
                a.v3(1, 0xef, 0, 0, a.k8(3));
                a.v38(0x00, vdef(vd), x, u8{0});
                return result::done;
            }
            // The register as one number, by vB's low three bits.
            case op_id::vsl: case op_id::vsr: {
                if (v128) break;
                uses_vec = true;
                const bool left = bid == op_id::vsl;
                const u8 x = vuse(va), y = vuse(vb);
                const u32 along = left ? 0x47 : 0x45, across = left ? 0x45 : 0x47;
                a.v3i(1, 0x70, 0, 0, x, 0xb1);
                a.v3i(1, 0x70, 1, 0, y, 0xff), a.v3(1, 0xdb, 1, 1, a.k64(7));
                a.vload(2, a.k64(64)), a.v3(1, 0xfb, 2, 2, u8{1});
                a.vshift_imm(0x73, left ? 3 : 7, 3, 0, 8);
                a.vex(1, 2, along, true, false, 0, 0, u8{1});
                a.vex(1, 2, across, true, false, 3, 3, u8{2});
                a.v3(1, 0xeb, 0, 0, u8{3});
                a.v3i(1, 0x70, vdef(vd), 0, u8{0}, 0xb1);
                return result::done;
            }

            // ---- Permutes ----
            case op_id::vspltw: return shuffle_words(vb, (imm5 % 4) * 0x55);
            case op_id::vsplth: if (v128) break; return shuffle_bytes(vb, control([&](u32 p) { return 2 * ((imm5 & 7) ^ 1) + (p & 1); }));
            case op_id::vspltb: if (v128) break; return shuffle_bytes(vb, a.k8(static_cast<u8>((imm5 & 15) ^ 3)));
            case op_id::vspltisw: case op_id::vspltish: case op_id::vspltisb: {
                if (v128 && bid != op_id::vspltisw) break;
                uses_vec = true;
                const u32 v = static_cast<u32>(static_cast<i32>(imm5 << 27) >> 27);
                const u32 w = bid == op_id::vspltisw ? v : bid == op_id::vspltish ? (v & 0xffff) * 0x10001u : (v & 0xff) * 0x01010101u;
                const u64 q = static_cast<u64>(w) << 32 | w;
                vconstant(vd, q, q);
                return result::done;
            }
            case op_id::vmrghw: return two(1, 0x62, va, vb);
            case op_id::vmrglw: return two(1, 0x6a, va, vb);
            case op_id::vmrghh: case op_id::vmrglh: case op_id::vmrghb: case op_id::vmrglb: {
                uses_vec = true;
                const u32 code = bid == op_id::vmrghh ? 0x61 : bid == op_id::vmrglh ? 0x69 : bid == op_id::vmrghb ? 0x60 : 0x68;
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(1, code, 0, y, x);
                a.v3i(1, 0x70, vdef(vd), 0, u8{0}, 0xb1);
                return result::done;
            }
            case op_id::vpermwi128: {
                const u32 perm = imm5 | (((op >> 6) & 7) << 5);
                return shuffle_words(vb, ((perm >> 6) & 3) | ((perm >> 4) & 3) << 2 | ((perm >> 2) & 3) << 4 | (perm & 3) << 6);
            }
            // Byte i of vD is byte (vC's byte i & 31) of vA then vB.
            case op_id::vperm: {
                uses_vec = true;
                const u8 c = vuse(v128 ? (op >> 6) & 7 : (op >> 6) & 31), x = vuse(va), y = vuse(vb);
                a.v3(1, 0xef, 0, c, a.k8(3)), a.v3(1, 0xdb, 0, 0, a.k8(31));
                if (va == vb) return a.v38(0x00, vdef(vd), x, u8{0}), result::done;
                a.v38(0x00, 1, x, u8{0}), a.v38(0x00, 2, y, u8{0});
                a.vshift_imm(0x71, 6, 0, 0, 3); // the index's bit 4 to its byte's top
                a.v3a(0x4c, vdef(vd), 1, u8{2}, 0 << 4);
                return result::done;
            }
            // Bytes sh to sh + 15 of vA then vB.
            case op_id::vsldoi: {
                uses_vec = true;
                const u32 sh = (op >> 6) & 15;
                if (va == vb && !(sh & 3)) return shuffle_words(va, (0xe4e4u >> (sh / 2)) & 0xff);
                const u8 x = vuse(va), y = vuse(vb);
                if (!(sh & 3)) return a.v3a(0x0f, vdef(vd), y, x, sh), result::done;
                if (va == vb) return shuffle_bytes(va, control([&](u32 p) { return (((p ^ 3) + sh) & 15) ^ 3; }));
                const auto part = [&](u32 from) {
                    return control([&](u32 p) {
                        const u32 from_a = (p ^ 3) + sh - from;
                        return from_a < 16 ? from_a ^ 3 : 0x80;
                    });
                };
                a.v38(0x00, 0, x, part(0)), a.v38(0x00, 1, y, part(16));
                a.v3(1, 0xeb, vdef(vd), 0, u8{1});
                return result::done;
            }
            // vB rotated left by z words, those of its words IMM selects put into vD.
            case op_id::vrlimi128: {
                uses_vec = true;
                const u32 mask = (op >> 16) & 15, z = (op >> 6) & 3;
                const u32 lanes = (mask >> 3 & 1) | (mask >> 1 & 2) | (mask << 1 & 4) | (mask << 3 & 8);
                const u8 y = vuse(vb);
                u8 v = y;
                if (z) a.v3i(1, 0x70, 0, 0, y, (0xe4e4u >> (2 * z)) & 0xff), v = 0;
                if (lanes == 15) return a.vcopy(vdef(vd), v), result::done;
                const u8 old = vuse(vd);
                a.v3a(0x02, vdef(vd), old, v, lanes);
                return result::done;
            }
            // Elements 0-3 (or the low half's), signed, to twice the width.
            // (VMX128's two: the bytes, or with vA 0x60 the halfwords.)
            case op_id::vupkhsh: case op_id::vupklsh: case op_id::vupkhsb: case op_id::vupklsb: {
                if (v128 && va != 0 && va != 0x60) break;
                uses_vec = true;
                const bool low = bid == op_id::vupklsh || bid == op_id::vupklsb;
                const bool bytes = (bid == op_id::vupkhsb || bid == op_id::vupklsb) && !(v128 && va);
                const u8 x = vuse(vb);
                const u8 d = vdef(vd);
                if (bytes) a.v38(0x00, 0, x, control([&](u32 p) { return p < 8 ? ((p ^ 1) + (low ? 8 : 0)) ^ 3 : 0x80; }));
                else a.v38(0x00, 0, x, control([&](u32 p) { return p < 8 ? 2 * ((p / 2 + (low ? 4 : 0)) ^ 1) + (p & 1) : 0x80; }));
                a.v38(bytes ? 0x20 : 0x23, d, 0, u8{0});
                return result::done;
            }
            // vA's then vB's elements, each its low half.
            case op_id::vpkuwum: case op_id::vpkuhum: {
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                const mem c = bid == op_id::vpkuwum ? control([](u32 p) { return p < 8 ? 4 * ((p / 2) ^ 1) + (p & 1) : 0x80; })
                                                    : control([](u32 p) { return p < 8 ? 2 * ((p ^ 3) ^ 1) : 0x80; });
                a.v38(0x00, 0, x, c), a.v38(0x00, 1, y, c);
                a.v3(1, 0x6c, vdef(vd), 0, u8{1});
                return result::done;
            }
            // The others that saturate: out of range where the bits above the result's are not clear (a signed byte's once 0x80 is
            // added). The host packs signed elements, so unsigned ones are brought to the result's largest first.
            case op_id::vpkshss: case op_id::vpkshus: case op_id::vpkswus: case op_id::vpkuhus: case op_id::vpkuwus: {
                if (!L.vscr) break;
                uses_vec = true;
                const bool words = bid == op_id::vpkswus || bid == op_id::vpkuwus;
                u8 x = vuse(va), y = vuse(vb);
                if (bid == op_id::vpkshss) {
                    a.v3(1, 0xfd, 1, x, a.k32(0x00800080u)), a.v3(1, 0xfd, 2, y, a.k32(0x00800080u));
                    a.v3(1, 0xeb, 1, 1, u8{2});
                } else a.v3(1, 0xeb, 1, x, y);
                a.v3(1, 0xdb, 1, 1, a.k32(words ? 0xffff0000u : 0xff00ff00u));
                if (bid == op_id::vpkuhus || bid == op_id::vpkuwus) {
                    const mem most = a.k32(words ? 0x0000ffffu : 0x00ff00ffu);
                    a.v38(words ? 0x3b : 0x3a, 0, x, most), a.v38(words ? 0x3b : 0x3a, 2, y, most);
                    x = 0, y = 2;
                }
                if (words) a.v38(0x2b, 0, x, y);
                else a.v3(1, bid == op_id::vpkshss ? 0x63 : 0x67, 0, x, y);
                a.v38(0x00, vdef(vd), 0, control([](u32 p) { return p ^ 2; }));
                saturated(1);
                return result::done;
            }
            case op_id::vpkswss: {
                if (!L.vscr) break;
                uses_vec = true;
                const u8 x = vuse(va), y = vuse(vb);
                // Outside a halfword's range: a bit left above it once 0x8000 is added.
                a.v3(1, 0xfe, 1, x, a.k32(0x8000)), a.v3(1, 0xfe, 2, y, a.k32(0x8000));
                a.v3(1, 0xeb, 1, 1, u8{2});
                a.vshift_imm(0x72, 2, 1, 1, 16);
                a.v3(1, 0x6b, 0, x, y);
                a.v38(0x00, vdef(vd), 0, control([](u32 p) { return p ^ 2; }));
                saturated(1);
                return result::done;
            }

            // ---- Floating point (non-Java mode: vector_mode()'s MXCSR) ----
            case op_id::vaddfp: return float_two(0x58, vd, va, vb);
            case op_id::vsubfp: return float_two(0x5c, vd, va, vb);
            case op_id::vmulfp128: return float_two(0x59, vd, va, vb);
            // The product rounded to single, then the sum.
            case op_id::vmaddfp: case op_id::vnmsubfp: case op_id::vmaddcfp128: {
                uses_vec = true;
                vector_mode();
                const u32 vc = (op >> 6) & 31;
                const u32 ky = id == op_id::vmaddcfp128 ? vd : v128 ? vb : vc, kz = id == op_id::vmaddcfp128 ? vb : v128 ? vd : vb;
                const u8 x = vuse(va), y = vuse(ky), z = vuse(kz);
                a.v3(0, 0x59, 0, x, y);
                if (bid != op_id::vnmsubfp) return a.v3(0, 0x58, vdef(vd), 0, z), result::done;
                a.v3(0, 0x57, 1, z, a.k32(0x80000000u));
                a.v3(0, 0x58, 0, 0, u8{1});
                a.v3(0, 0x57, vdef(vd), 0, a.k32(0x80000000u));
                return result::done;
            }
            case op_id::vmsum3fp128: case op_id::vmsum4fp128: {
                uses_vec = true;
                vector_mode();
                const u8 x = vuse(va);
                const opnd y = vrm(vb);
                a.v3(0, 0x59, 0, x, y);
                if (id == op_id::vmsum3fp128) a.v3(0, 0x57, 1, 1, u8{1}), a.v3a(0x02, 0, 0, u8{1}, 8); // a fourth +0
                a.v3i(1, 0x70, 1, 0, u8{0}, 0xf5);
                a.v3(0, 0x58, 0, 0, u8{1}); // p0 + p1, p2 + p3 in lanes 0 and 2
                a.v3i(1, 0x70, 1, 0, u8{0}, 0xaa);
                a.v3(2, 0x58, 0, 0, u8{1});
                a.v3i(1, 0x70, vdef(vd), 0, u8{0}, 0);
                return result::done;
            }
            case op_id::vrefp: case op_id::vrsqrtefp: {
                uses_vec = true;
                vector_mode();
                u8 x = vuse(vb);
                if (bid == op_id::vrsqrtefp) a.v3(0, 0x51, 0, 0, x), x = 0;
                a.vload(1, a.k32(fbits(1.0f)));
                a.v3(0, 0x5e, vdef(vd), 1, x);
                return result::done;
            }
            case op_id::vcmpeqfp: case op_id::vcmpgefp: case op_id::vcmpgtfp: {
                uses_vec = true;
                vector_mode();
                const u8 x = vuse(va), y = vuse(vb);
                if (bid == op_id::vcmpeqfp) a.v3i(0, 0xc2, vdef(vd), x, y, 0);
                else a.v3i(0, 0xc2, vdef(vd), y, x, bid == op_id::vcmpgefp ? 0x12 : 0x11);
                if (records) record_cr6(s.vhost[vd]);
                return result::done;
            }
            // Bit 0 where a > b, bit 1 where a < -b, both for a NaN; recorded, EQ's place where all are within.
            case op_id::vcmpbfp: {
                uses_vec = true;
                vector_mode();
                const u8 x = vuse(va), y = vuse(vb);
                a.v3(0, 0x57, 1, y, a.k32(0x80000000u));
                a.v3i(0, 0xc2, 0, x, y, 6), a.v3i(0, 0xc2, 1, x, u8{1}, 9); // not <=, not >=
                a.vshift_imm(0x72, 6, 0, 0, 31), a.vshift_imm(0x72, 6, 1, 1, 31), a.vshift_imm(0x72, 2, 1, 1, 1);
                const u8 d = vdef(vd);
                a.v3(1, 0xeb, d, 0, u8{1});
                if (records) {
                    a.vex(1, 2, 0x17, false, false, d, 0, d);
                    a.setcc(CC_E, RAX), a.movzx8(RAX, RAX), a.alu(ADD, false, RAX, RAX);
                    a.store8(crf_at(6), RAX);
                    s.cr[6] = {};
                }
                return result::done;
            }
            case op_id::vrfin: case op_id::vrfiz: case op_id::vrfip: case op_id::vrfim: {
                uses_vec = true;
                vector_mode();
                const opnd x = vrm(vb);
                a.v3a(0x08, vdef(vd), 0, x, bid == op_id::vrfin ? 8 : bid == op_id::vrfim ? 9 : bid == op_id::vrfip ? 10 : 11);
                return result::done;
            }
            // A NaN operand gives that NaN, vA's first; +0 above -0. (Times 1: denormals to zeros and NaNs quieted.)
            case op_id::vmaxfp: case op_id::vminfp: {
                uses_vec = true;
                vector_mode();
                const bool most = bid == op_id::vmaxfp;
                const u8 x = vuse(va), y = vuse(vb);
                const mem one = a.k32(fbits(1.0f));
                a.v3(0, 0x59, 0, x, one), a.v3(0, 0x59, 1, y, one);
                a.v3(0, most ? 0x5f : 0x5d, 2, 0, u8{1}), a.v3(0, most ? 0x5f : 0x5d, 3, 1, u8{0});
                a.v3(0, most ? 0x54 : 0x56, 2, 2, u8{3});
                a.v3i(0, 0xc2, 3, 1, u8{1}, 3), a.v3a(0x4a, 2, 2, u8{1}, 3 << 4);
                a.v3i(0, 0xc2, 3, 0, u8{0}, 3), a.v3a(0x4a, vdef(vd), 2, u8{0}, 3 << 4);
                return result::done;
            }
            // Floats times 2^UIMM to words, toward zero, saturating (VSCR[SAT]), a NaN 0.
            case op_id::vctsxs: case op_id::vctuxs: case op_id::vcfpsxws128: case op_id::vcfpuxws128: {
                if (!L.vscr) break;
                uses_vec = true;
                vector_mode();
                const bool sign = id == op_id::vctsxs || id == op_id::vcfpsxws128;
                const u8 x = vuse(vb);
                a.v3(0, 0x59, 0, x, a.k32((127 + imm5) << 23));
                if (sign) {
                    a.vload(1, a.k32(fbits(2147483648.0f)));
                    a.v3i(0, 0xc2, 1, 1, u8{0}, 0x12);                        // from 2^31 up
                    a.v3i(0, 0xc2, 2, 0, a.k32(fbits(-2147483648.0f)), 0x11); // below -2^31
                    a.v3(1, 0xeb, 2, 2, u8{1});
                    a.v3(2, 0x5b, 3, 0, u8{0});
                    a.v3(1, 0xef, 1, 1, u8{3});
                    a.v3i(0, 0xc2, 3, 0, u8{0}, 7);
                    a.v3(1, 0xdb, vdef(vd), 1, u8{3});
                } else {
                    a.vload(1, a.k32(fbits(4294967296.0f)));
                    a.v3i(0, 0xc2, 1, 1, u8{0}, 0x12);                // from 2^32 up
                    a.v3i(0, 0xc2, 2, 0, a.k32(fbits(-1.0f)), 0x12);  // to -1
                    a.v3(1, 0xeb, 2, 2, u8{1});
                    a.v3(0, 0x57, 3, 3, u8{3}), a.v3(0, 0x5f, 0, 0, u8{3}); // not below 0; a NaN 0
                    a.vload(3, a.k32(fbits(2147483648.0f)));
                    a.v3i(0, 0xc2, 3, 3, u8{0}, 0x12); // from 2^31 up: 2^31 less, then its bit
                    const u8 d = vdef(vd);
                    a.v3(1, 0xdb, d, 3, a.k32(fbits(2147483648.0f)));
                    a.v3(0, 0x5c, 0, 0, d);
                    a.v3(2, 0x5b, 0, 0, u8{0});
                    a.vshift_imm(0x72, 6, 3, 3, 31);
                    a.v3(1, 0xef, 0, 0, u8{3});
                    a.v3(1, 0xeb, d, 0, u8{1});
                }
                saturated(2);
                return result::done;
            }
            // Words to floats, times 2^-UIMM.
            case op_id::vcfsx: case op_id::vcfux: case op_id::vcsxwfp128: case op_id::vcuxwfp128: {
                uses_vec = true;
                vector_mode();
                const u8 x = vuse(vb);
                const u8 d = vdef(vd);
                if (id == op_id::vcfsx || id == op_id::vcsxwfp128) a.v3(0, 0x5b, 0, 0, x);
                else {
                    // Its halves, each exact: the sum rounds once.
                    a.vshift_imm(0x72, 2, 1, x, 16);
                    a.v3(1, 0xdb, 0, x, a.k32(0xffff));
                    a.v3(0, 0x5b, 0, 0, u8{0}), a.v3(0, 0x5b, 1, 0, u8{1});
                    a.v3(0, 0x59, 1, 1, a.k32(fbits(65536.0f)));
                    a.v3(0, 0x58, 0, 0, u8{1});
                }
                if (imm5) a.v3(0, 0x59, d, 0, a.k32((127 - imm5) << 23));
                else a.vcopy(d, 0);
                return result::done;
            }

            // ---- Direct3D's vertex formats (ppc_vmx.cpp's unpack_d3d and pack_d3d) ----
            // D3DCOLOR, NORMSHORT2/4 and FLOAT16_2/4; the packed 10- and 20-bit formats are the interpreter's.
            case op_id::vupkd3d128: {
                const u32 type = imm5 >> 2;
                if (type != 0 && type != 1 && type != 3 && type != 4 && type != 5) return result::end_before;
                uses_vec = true;
                const u8 x = vuse(vb), d = vdef(vd);
                if (type == 0) {
                    a.v38(0x00, 0, x, a.k128(0xFFFFFF0DFFFFFF0Eull, 0xFFFFFF0FFFFFFF0Cull));
                    a.v3(1, 0xeb, d, 0, a.k32(fbits(1.0f)));
                    return result::done;
                }
                const mem halves = control([](u32 p) { return p < 8 ? 2 * ((p / 2 + 4) ^ 1) + (p & 1) : 0x80; });
                a.v38(0x00, 0, x, halves);
                if (type == 1 || type == 4) {
                    // 3.0's bits plus the halfword; -32768 a quiet NaN.
                    a.v38(0x23, 0, 0, u8{0});
                    a.v3(1, 0x76, 1, 0, a.k32(0xffff8000u));
                    a.v3(1, 0xfe, 0, 0, a.k32(fbits(3.0f)));
                    a.v3a(0x4a, 0, 0, a.k32(0x7fc00000u), 1 << 4);
                } else a.v38(0x13, 0, 0, u8{0});
                if (type == 1 || type == 3) a.v3(1, 0x6d, d, 0, a.k64(0x3f80000000000000ull)); // words 2 and 3: 0 and 1
                else a.vcopy(d, 0);
                return result::done;
            }
            case op_id::vpkd3d128: {
                const u32 type = imm5 >> 2, pack = imm5 & 3, shift = (op >> 6) & 3;
                if ((type != 0 && type != 1 && type != 3 && type != 4 && type != 5) || pack == 0) return result::end_before;
                uses_vec = true;
                const u8 x = vuse(vb), old = vuse(vd);
                if (type == 3 || type == 5) {
                    a.vex(1, 3, 0x1d, false, false, x, 0, u8{0}, 1), a.put8(3); // vcvtps2ph, toward zero
                    a.v3i(3, 0x70, 0, 0, u8{0}, 0xb1);
                    a.vshift_imm(0x73, 7, 0, 0, type == 5 ? 8 : 12);
                } else {
                    const bool color = type == 0;
                    a.v3(0, 0x5f, 0, x, a.k32(color ? 0x40400000u : 0x403f8001u));
                    a.v3(0, 0x5d, 0, 0, a.k32(color ? 0x404000ffu : 0x40407fffu));
                    a.v38(0x00, 0, 0, a.k128(ONES, color ? 0x0C000408FFFFFFFFull : type == 4 ? 0x09080D0C01000504ull : 0x01000504FFFFFFFFull));
                }
                // Its words 2 and 3 into vD's.
                u32 lanes = 0, from = 0xe4;
                const auto place = [&](u32 to, u32 source) { lanes |= 1u << to, from = (from & ~(3u << (2 * to))) | source << (2 * to); };
                if (pack == 1) place(3 - shift, 3);
                else if (shift < 3) place(2 - shift, 2), place(3 - shift, 3);
                else if (pack == 2) place(0, 3);
                else place(3, 2);
                if (from != 0xe4) a.v3i(1, 0x70, 0, 0, u8{0}, from);
                a.v3a(0x02, vdef(vd), old, u8{0}, lanes);
                return result::done;
            }
            default: break;
        }
        // Any other that only computes: the interpreter's own handler, the registers in memory.
        if (name[0] != 'v' || name.starts_with("vpkd") || name.starts_with("vupkd") || !e->exec) return result::end_before;
        uses_vec = true;
        write_back();
        a.lea(true, RCX, at(CPU)), a.mov_imm(RDX, op), a.mov_imm(R8, reinterpret_cast<u64>(e->exec));
        if (final) handled.push_back(op);
        call(c_entry<HANDLER>(&native_run_handler));
        forget(true);
        return result::done;
    }

    // ---- The trace ----
    // The trace's code once: its segments, each a run of instructions to a branch it follows.
    result body() {
        n = 0;
        segs.clear();
        now = 0;
        for (u32 i = 0; i < t.segments.size(); ++i) {
            const trace_segment &ts = t.segments[i];
            seg = i;
            has_follow = i + 1 < t.segments.size();
            follow_ea = has_follow ? t.segments[i + 1].ea : 0;
            loop_back = t.loops && !has_follow;
            cia = ts.ea;
            segs.push_back({ts.ea, ts.physical, 0});
            locked = vlocked = 0;
            if (i > 0) {
                if (L.profile) a.store_imm(false, at(CPU, L.profile_pc), static_cast<i32>(ts.ea));
                if ((ts.ea >> 12) != (t.segments[i - 1].ea >> 12) && !t.mappings_followed) {
                    // Into another page: on only where this context's slot there holds the code the trace was built from.
                    const u64 tag = code_tag(ts.physical, sf);
                    a.mov_imm(RAX, ts.ea & 0xffffffffull);
                    a.mov(true, RAX, at(AP, RAX, 1, 0));
                    if (fits32(static_cast<i64>(tag))) a.alui(CMP, true, at(RAX, 0), static_cast<i32>(tag));
                    else a.mov_imm(RCX, tag), a.op(0, 0, 0x39, true, RCX, at(RAX, 0));
                    a.jcc(CC_NE, later([this, ea = ts.ea] { exit_to(ea); }).from);
                }
                if (!free) charge(i, ts.ea);
                else count_block(i);
            }
            for (u32 k = 0; k < ts.words.size(); ++k) {
                const bool io = k < ts.io.size() && ts.io[k];
                cur_spec = io && k < ts.specs.size() ? ts.specs[k] : io_spec{};
                locked = vlocked = 0;
                if (unit_guards) unit_guard(ts.words[k], k);
                const result r = io ? device(ts.words[k], k) : emit(ts.words[k], k);
                if (r == result::end_before) {
                    ended_at = ts.words[k];
                    if (n) exit_to(cia);
                    return r;
                }
                ++n, ++segs[i].n, ++now;
                if (r == result::end_after || r == result::back) return r;
                cia = next_address();
                if (r == result::follow) break;
            }
        }
        // The last segment ran to its end: on, through the aperture, to the block after it.
        ended_at = 0;
        exit_to(cia);
        return result::end_before;
    }
    // Which unit an instruction needs, by its name, worked out once for each.
    enum : u8 { UNIT_VEC = 1, UNIT_FP = 2, UNIT_MOVES = 4, UNIT_KNOWN = 0x80 }; // MOVES: VMX's that round nothing
    static u8 unit_kind(const op_entry &e) {
        static std::array<std::atomic<u8>, static_cast<size_t>(op_id::count)> kinds{};
        auto &at = kinds[static_cast<size_t>(e.id)];
        if (const u8 k = at.load(std::memory_order_relaxed)) return k;
        const std::string_view name = e.name;
        const auto is = [&](std::initializer_list<std::string_view> starts) {
            return std::any_of(starts.begin(), starts.end(), [&](std::string_view s) { return name.starts_with(s); });
        };
        const u32 primary = e.match >> 26;
        const bool vec = primary == 4 || primary == 5 || primary == 6 || (primary == 31 && is({"lv", "stv"})), fp = primary == 59 || primary == 63 || is({"lf", "stf"});
        const bool moves = vec && is({"lv", "stv", "mfvscr", "mtvscr", "vor", "vand", "vxor", "vnor", "vsel", "vperm", "vsldoi", "vsplt", "vmrg"});
        const u8 k = UNIT_KNOWN | (vec ? UNIT_VEC : 0) | (fp ? UNIT_FP : 0) | (moves ? UNIT_MOVES : 0);
        at.store(k, std::memory_order_relaxed);
        return k;
    }
    // Before the trace's first instruction of the FPU's or VMX's: a store to its guard's page, which faults with the unit off
    // (or FPSCR[NI], VSCR[NJ] not as native code has them); the fault puts the registers back and takes the interrupt there.
    void unit_guard(u32 op, u32 index) {
        const op_entry *e = decode(op);
        if (!e || !e->name) return;
        const u8 kind = unit_kind(*e);
        const bool vec = kind & UNIT_VEC, fp = kind & UNIT_FP, moves = kind & UNIT_MOVES;
        if ((!vec && !fp) || (fp && fp_on) || (vec && vec_on) || (moves && vec_moves)) return;
        (fp ? fp_on : moves ? vec_moves : vec_on) = true;
        note_site(index);
        a.put8(0x49), a.put8(0xc7), a.put8(0x86), a.put32(4096u * (1 + (vec ? G_VEC : G_FP)) + (moves ? MOVE_GUARD : UNIT_GUARD)), a.put32(0);
    }
    // Free running, a segment's instructions into the thread's count, where they are counted (block_count).
    void count_block(u32 index) {
        if (block_count && index < counts.size()) a.alui(SUB, true, at(RS, L.rs_count), static_cast<i32>(counts[index]));
    }
    // A segment's charge on the fixed clock; out at its start where the budget is spent.
    void charge(u32 index, u64 ea) {
        const i32 cost = index < counts.size() ? static_cast<i32>(counts[index]) : 0;
        a.alui(SUB, true, BUD, cost);
        a.jcc(CC_S, later([this, cost, ea] {
                        a.alui(ADD, true, BUD, cost);
                        write_back();
                        leave_with(L.exit_budget, ea);
                    }).from);
    }

    // The state the repeating round starts from: what the first round left, less what does not hold each round, the keys
    // the loop uses most in registers.
    //
    // A region's block `at`: for a place in a loop the keys that loop uses most; for one only passed those of them in registers
    // as the first way comes, the others brought there where they are used.
    void make_head(join &j, u32 at = NO_BLOCK) {
        s.calls_n = 0; // (each round's own: a note is not made as the loop goes round)
        state &head = j.st;
        head = s;
        if (weaken_all) j.known_off = j.upper_off = j.dirty_on = ~0ull, j.cr_off = 0x1ff, j.vdirty_on[0] = j.vdirty_on[1] = j.vdirty_on[2] = ~0ull;
        const auto &[known_off, upper_off, dirty_on, vdirty_on, cr_off] = std::tie(j.known_off, j.upper_off, j.dirty_on, j.vdirty_on, j.cr_off);
        const bool passed = at != NO_BLOCK && !(t.flow[at].head && have_uses);
        if (at != NO_BLOCK) weigh(at);
        const auto weight = [&](u32 k) { return at != NO_BLOCK ? w.weights[k] : use_count(k); };
        head.known &= ~known_off;
        head.upper_zero &= ~upper_off;
        for (u32 f = 0; f < 9; ++f)
            if (cr_off >> f & 1) head.cr[f] = {};
        const auto most_used = [&](u32 first, u32 count, u32 limit, auto &&skip) {
            std::vector<u32> keys;
            for (u32 k = 0; k < count; ++k)
                if (weight(first + k) && !skip(k)) keys.push_back(k);
            std::stable_sort(keys.begin(), keys.end(), [&](u32 x, u32 y) { return weight(first + x) > weight(first + y); });
            if (keys.size() > limit) keys.resize(limit);
            return keys;
        };
        const u16 pool = gpr_pool();
        const auto keys = most_used(0, KEYS, static_cast<u32>(std::popcount(pool)) - (passed ? 1 : 2),
                                    [&](u32 k) { return is_in(head.known, k) || (passed && s.host[k] == NOREG); });
        std::memset(head.host, NOREG, sizeof head.host), std::memset(head.key_of, NOREG, sizeof head.key_of);
        u16 taken = 0;
        for (u32 k : keys)
            if (s.host[k] != NOREG) taken |= 1u << s.host[k];
        u64 held = 0;
        for (u32 k : keys) {
            u8 r = s.host[k];
            if (r == NOREG) {
                r = static_cast<u8>(std::countr_zero(static_cast<u32>(pool & ~taken)));
                taken |= 1u << r;
            }
            head.host[k] = r, head.key_of[r] = static_cast<u8>(k);
            held |= bit(k);
        }
        head.dirty = (s.dirty | dirty_on) & (head.known | held);
        const auto vkeys = most_used(KEYS, VKEYS, passed ? 11 : 9, [&](u32 k) { return passed && s.vhost[k] == NOREG; });
        std::memset(head.vhost, NOREG, sizeof head.vhost), std::memset(head.vkey_of, NOREG, sizeof head.vkey_of);
        head.vdirty[0] = head.vdirty[1] = head.vdirty[2] = 0;
        u16 vtaken = 0;
        for (u32 k : vkeys)
            if (s.vhost[k] != NOREG) vtaken |= 1u << s.vhost[k];
        for (u32 k : vkeys) {
            u8 x = s.vhost[k];
            if (x == NOREG) {
                x = static_cast<u8>(std::countr_zero(static_cast<u32>(xmm_pool() & ~vtaken)));
                vtaken |= 1u << x;
            }
            head.vhost[k] = x, head.vkey_of[x] = static_cast<u8>(k);
            head.vset_dirty(k, s.vis_dirty(k) || (vdirty_on[k / 64] >> (k % 64) & 1));
        }
    }
    static bool is_in(u64 set, u32 k) { return set >> k & 1; }

    // The state here made the head's; false (and what to give up noted) where it cannot be.
    bool reach_head(join &j) {
        const state &head = j.st;
        const auto &[known_off, upper_off, dirty_on, vdirty_on, cr_off] = std::tie(j.known_off, j.upper_off, j.dirty_on, j.vdirty_on, j.cr_off);
        bool off = false;
        for (u32 k = 0; k < KEYS; ++k) {
            if (is_in(head.known, k) && !(is_known(k) && s.value[k] == head.value[k])) known_off |= bit(k), off = true;
            if (is_in(head.known, k) && is_in(s.dirty, k) && !is_in(head.dirty, k)) dirty_on |= bit(k), off = true;
            if (is_in(head.upper_zero, k) && !upper(k)) upper_off |= bit(k), off = true;
            if (head.host[k] != NOREG && is_in(s.dirty, k) && !is_in(head.dirty, k)) dirty_on |= bit(k), off = true;
        }
        for (u32 f = 0; f < 9; ++f)
            if (head.cr[f].kind != field::MEM && !(head.cr[f] == s.cr[f])) cr_off |= 1u << f, off = true;
        for (u32 k = 0; k < VKEYS; ++k)
            if (head.vhost[k] != NOREG && s.vis_dirty(k) && !head.vis_dirty(k)) vdirty_on[k / 64] |= bit(k % 64), off = true;
        again |= off;
        if (off) return false;

        u32 pending = 0;
        for (u32 f = 0; f < 9; ++f)
            if (head.cr[f].kind == field::MEM && s.cr[f].kind != field::MEM) pending |= 1u << f;
        if (pending) settle(pending);
        for (u64 left = s.dirty; left; left &= left - 1) {
            const u32 k = static_cast<u32>(std::countr_zero(left));
            if (head.host[k] != NOREG || is_in(head.known, k)) continue;
            if (is_known(k)) store_known(k, s.value[k]);
            else store_key(k, s.host[k]);
            unbind_key(k);
            s.dirty &= ~bit(k);
        }
        for (u8 r = 4; r < 16; ++r)
            if (const u8 k = s.vkey_of[r]; k != NOREG && s.vis_dirty(k) && head.vhost[k] == NOREG) vstore_key(k, r), s.vset_dirty(k, false);
        move_all(head.key_of, s.host, RAX, [&](u8 d, u8 x) { a.mov(true, d, x); },
                 [&](u32 k, u8 d) {
                     if (is_known(k)) a.mov_imm(d, s.value[k]);
                     else load_key(k, d);
                 });
        move_all(head.vkey_of, s.vhost, 0, [&](u8 d, u8 x) { a.vcopy(d, x); }, [&](u32 k, u8 d) { vload_key(k, d); });
        if (head.vmx_mode) vector_mode();
        else scalar_mode();
        // (One of a region's ways may never have needed the host's MXCSR kept, as another has.)
        if (head.mxcsr_saved && !s.mxcsr_saved) a.vstmxcsr(slot(MXCSR_SLOT));
        s = head;
        return true;
    }
    // Each key where the head has it, from the register it is in now, or loaded.
    template<class Move, class Load> void move_all(const u8 (&to)[16], const u8 *from, u8 scratch, Move &&move, Load &&load) {
        u8 source[16];
        for (u8 d = 0; d < 16; ++d) {
            source[d] = to[d] == NOREG ? NOREG : from[to[d]];
            if (source[d] == d) source[d] = NOREG;
        }
        const auto is_source = [&](u8 r) {
            for (u8 x : source)
                if (x == r) return true;
            return false;
        };
        for (;;) {
            bool any = false, moved = false;
            u8 waiting = NOREG;
            for (u8 d = 0; d < 16; ++d) {
                if (source[d] == NOREG) continue;
                any = true;
                if (is_source(d)) {
                    waiting = d;
                    continue;
                }
                move(d, source[d]);
                source[d] = NOREG;
                moved = true;
            }
            if (!any) break;
            if (moved) continue;
            // A cycle: one of its registers' values aside.
            move(scratch, waiting);
            for (u8 &x : source)
                if (x == waiting) x = scratch;
        }
        for (u8 d = 0; d < 16; ++d)
            if (to[d] != NOREG && from[to[d]] == NOREG) load(to[d], d);
    }

    // Round to the head again: free running the guard's store (its page's address plus core::leave_ask, 8 bytes in), on
    // the fixed clock the head's charge.
    void go_round() {
        if (free && waits) hand_over(trace_start);
        if (!reach_head(w.loop)) return;
        if (free) {
            a.mov(true, RAX, at(CPU, L.leave));
            note_site(0);
            a.store(true, at(RS, RAX, 0, static_cast<i32>(4096 * page + 8)), RAX);
        }
        a.jmp(head_at);
    }
    // ---- Regions (trace::flow) ----
    static constexpr u32 NO_BLOCK = ~0u;
    // The units' guards stored on the way here, as a word (join::units).
    u8 units_on() const { return static_cast<u8>(fp_on | vec_on << 1 | vec_moves << 2); }
    void set_units(u8 u) { fp_on = u & 1, vec_on = u >> 1 & 1, vec_moves = u >> 2 & 1; }
    // Whether more than one way comes to a block: its state is then the same by each.
    bool met(u32 block) const { return ways[block] > 1; }
    // How much each key is used from a block on (w.weights): in its innermost loop, the deeper the more; past that, a little.
    void weigh(u32 at) {
        w.weights.assign(KEYS + VKEYS, 0);
        if (!have_uses) {
            for (u32 k = 0; k < KEYS; ++k) w.weights[k] = s.host[k] != NOREG;
            for (u32 k = 0; k < VKEYS; ++k) w.weights[KEYS + k] = s.vhost[k] != NOREG;
            return;
        }
        const u32 count = static_cast<u32>(t.flow.size()), depth = t.flow[at].depth;
        u32 first = at, last = at + 1;
        if (depth)
            while (first && !(t.flow[first].head && t.flow[first].depth == depth) && t.flow[first - 1].depth >= depth) --first;
        while (last < count && t.flow[last].depth >= depth) ++last;
        const u32 from = starts[first], to = last < count ? starts[last] : length;
        for (u32 k = 0; k < KEYS + VKEYS; ++k) {
            if (k < KEYS && !is_in(t.flow[at].live, k)) continue;
            for (u32 i = w.from[k]; i < w.from[k + 1]; ++i) {
                const u32 use = w.at[i];
                if (use >= from && use < w.depths.size()) w.weights[k] += use < to ? 16u << 2 * std::min<u32>(w.depths[use] - depth, 3) : 1;
            }
        }
    }
    // Whether the state here is a place's as it is: nothing to move, store or load on the way.
    bool stands(const join &j) const {
        const state &h = j.st;
        if (s.dirty & ~h.dirty || s.vmx_mode != h.vmx_mode || (h.mxcsr_saved && !s.mxcsr_saved) || h.known & ~s.known || h.upper_zero & ~s.upper_zero || j.units & ~units_on()) return false;
        for (u32 k = 0; k < KEYS; ++k) {
            if (h.host[k] != NOREG && s.host[k] != h.host[k]) return false;
            if (is_in(h.known, k) && s.value[k] != h.value[k]) return false;
            if (is_in(s.dirty, k) && h.host[k] == NOREG && !is_in(h.known, k)) return false;
        }
        for (u32 f = 0; f < 9; ++f)
            if (!(s.cr[f] == h.cr[f])) return false;
        for (u32 k = 0; k < VKEYS; ++k)
            if (s.vis_dirty(k) ? !h.vis_dirty(k) || h.vhost[k] != s.vhost[k] : h.vhost[k] != NOREG && h.vhost[k] != s.vhost[k]) return false;
        return true;
    }
    // Whether the way back to a block from here is round a loop that only waits: its blocks, laid out together, a trace of their own.
    bool round_waits(u32 block) const {
        trace round;
        round.loops = true;
        round.segments.assign(t.segments.begin() + block, t.segments.begin() + seg + 1);
        return trace_waits_only(round);
    }
    void make_place(u32 block) {
        join &j = joins[block];
        make_head(j, block);
        j.units = units_on() & ~j.units_off, j.made = true;
    }
    // The state here made that of a place ways meet at; back to one laid out already, by the guard a loop's round has.
    void arrive(u32 block, bool back) {
        join &j = joins[block];
        locked = vlocked = 0;
        if (back && free && round_waits(block)) hand_over(t.segments[block].ea);
        if (!j.made) make_place(block);
        if (const u8 missing = j.units & ~units_on()) j.units_off |= missing, again = true;
        if (!reach_head(j)) s = j.st; // (not to be: on, to find what else does not hold)
        set_units(j.units);
        if (!back || !free) return; // (on the fixed clock each block's charge lets the thread out)
        a.mov(true, RAX, at(CPU, L.leave));
        const u32 here = std::exchange(seg, block);
        note_site(0);
        seg = here;
        a.store(true, at(RS, RAX, 0, static_cast<i32>(4096 * page + 8)), RAX);
    }
    // The state here is a block's that nothing else comes to.
    void hand_on(u32 block, const state &st) {
        join &j = joins[block];
        j.st = st, j.units = units_on(), j.made = true;
    }
    // A way back to a block that was not laid out (the ways there before it ended early): out of the region.
    i32 there(i32 to) { return to >= 0 && to <= static_cast<i32>(seg) && !joins[static_cast<size_t>(to)].laid ? -1 : to; }
    // On from here, to a block or out to `ea`.
    void go_on(i32 to, u64 ea) {
        falls = false;
        to = there(to);
        if (to < 0) return exit_to(ea);
        const u32 block = static_cast<u32>(to);
        if (block == seg + 1) return falls = true, void();
        if (met(block)) arrive(block, block <= seg);
        else hand_on(block, s);
        a.jmp(joins[block].at);
    }
    // One pass over a region.
    result region_body() {
        n = 0, now = 0;
        segs.clear();
        for (size_t i = 0; i < joins.size(); ++i) joins[i].made = joins[i].laid = false, joins[i].at.reset();
        has_follow = loop_back = false;
        falls = true;
        if (!have_uses) starts.clear(), w.depths.clear();
        for (u32 i = 0; i < t.segments.size(); ++i) {
            const trace_segment &ts = t.segments[i];
            seg = i, cia = ts.ea;
            segs.push_back({ts.ea, ts.physical, 0});
            if (!have_uses) starts.push_back(now);
            join &j = joins[i];
            if (falls && met(i)) arrive(i, false);
            else if (!falls) {
                if (!j.made && !(i && t.flow[i].entry)) continue; // (nothing comes to it: what did ended before)
                if (!j.made) s = {}, set_units(0), make_place(i); // (a call's return alone)
                s = j.st, set_units(j.units);
            }
            if (met(i) || !falls) a.bind(j.at);
            falls = false, j.laid = true;
            locked = vlocked = 0;
            if (!free) charge(i, ts.ea);
            else count_block(i);
            if (L.profile) a.store_imm(false, at(CPU, L.profile_pc), static_cast<i32>(ts.ea));
            if (!i && final && exit_census()) {
                a.mov_imm(RAX, reinterpret_cast<u64>(exits_taken(trace_start, trace_start, exit_counts::ENTRIES)));
                a.alui(ADD, true, at(RAX, 0), 1);
            }
            result r = result::done;
            for (u32 k = 0; k < ts.words.size(); ++k) {
                const bool io = k < ts.io.size() && ts.io[k];
                cur_spec = io && k < ts.specs.size() ? ts.specs[k] : io_spec{};
                locked = vlocked = 0;
                if (unit_guards) unit_guard(ts.words[k], k);
                r = io ? device(ts.words[k], k) : emit(ts.words[k], k);
                if (r == result::end_before) {
                    if (!ended_at) ended_at = ts.words[k];
                    if (n) exit_to(cia);
                    break;
                }
                ++n, ++segs[i].n, ++now;
                if (!have_uses) w.depths.push_back(t.flow[i].depth);
                if (r == result::end_after) break;
                cia = next_address();
            }
            if (!n) return result::end_before;
            if (r == result::done) go_on(t.flow[i].next, cia);
        }
        return result::end_after;
    }

    bool waits{};
    std::vector<u32> handled; // the instructions left to the interpreter's handlers (for the report)

    void begin_round() {
        if (final && exit_census()) {
            a.mov_imm(RAX, reinterpret_cast<u64>(exits_taken(trace_start, trace_start, exit_counts::ENTRIES)));
            a.alui(ADD, true, at(RAX, 0), 1);
        }
        if (!free) charge(0, trace_start);
        else count_block(0);
        if (L.profile) a.store_imm(false, at(CPU, L.profile_pc), static_cast<i32>(trace_start));
    }

    // The MIR tier's bytes (link() enters past either part): the budget's load, the guard's store.
    u8 guard_bytes{};
    void prologue() {
        if (!free) a.put8(0x49), a.put8(0x8b), a.put8(0x9e), a.put32(L.rs_budget);
        if (guarded && free) {
            // (By a SIB byte it needs not: 8 bytes, as a first compile's first instruction is to be, lead_on.)
            a.put8(0x49), a.put8(0x8b), a.put8(0x84), a.put8(0x25), a.put32(L.leave - static_cast<u32>(ci::CPU_BIAS));
            a.store(true, at(RS, RAX, 0, static_cast<i32>(4096 * page)), RAX);
            guard_bytes = page ? 16 : 12;
        } else if (guarded) a.put8(0x49), a.put8(0xc7), a.put8(0x86), a.put32(4096u * (1 + page)), a.put32(0);
    }
    // A region's ways in where its calls return, after all else, each behind room for a header (put_before_code).
    void make_ways_in() {
        ways_in.clear();
        for (u32 i = 1; i < t.flow.size(); ++i) {
            // (One that ended before its first instruction goes to its own address: round to itself for ever, were its way in there.)
            if (!t.flow[i].entry || !joins[i].laid || !segs[i].n) continue;
            a.nops((0u - a.pos()) & 15);
            for (u32 k = 0; k < BEFORE_CODE / 4; ++k) a.put32(0);
            ways_in.push_back({i, a.pos()});
            prologue();
            if (!segment) a.mov(true, WIN, at(RS, L.rs_window));
            s = {}, set_units(0), seg = i, cia = t.segments[i].ea;
            arrive(i, false);
            a.jmp(joins[i].at);
        }
    }

    // One pass over the whole block.
    result run() {
        a.reset(!final);
        s = {};
        colds.clear(), labels.clear(), kept.clear(), sites.clear(), links.clear(), handled.clear();
        head_at = {};
        again = false;
        uses_fp = uses_vec = fp_on = vec_on = vec_moves = false;
        seg = 0;
        trace_start = t.segments[0].ea;
        prologue();
        if (t.first) {
            a.nops((0u - a.pos()) & 7);                                          // (the next instruction on 8 bytes: lead_on)
            a.put8(0x48), a.put8(0xb8), a.put64(reinterpret_cast<u64>(t.first)); // rax, whatever the address 10 bytes
            a.alui(SUB, false, at(RAX), 1);
            w.spent.reset();
            a.jcc(CC_S, w.spent);
        }
        if (!segment) a.mov(true, WIN, at(RS, L.rs_window)); // (r12 arrives holding the CI's cells)
        round = 0;
        if (t.loops && !peel) w.loop.st = s, a.bind(head_at);
        if (!region) begin_round();
        result r = region ? region_body() : body();
        if (r == result::back) {
            if (!have_uses) went_back = true;
            if (peel) {
                make_head(w.loop);
                if (!reach_head(w.loop)) return r;
                a.bind(head_at);
                round = 1;
                begin_round();
                r = body();
            }
            go_round();
            if (again) return r;
        }
        if (!final) return r;
        if (t.first) a.bind(w.spent), leave_with(t.first_exit, trace_start);
        for (size_t i = 0; i < colds.size(); ++i) {
            cold &c = colds[i];
            s = c.st, seg = c.seg, now = c.now, cia = c.cia;
            locked = vlocked = 0;
            a.bind(c.from);
            c.f();
        }
        if (region) make_ways_in();
        a.finish();
        return r;
    }

    static bool skipped(std::string_view name, u64 at) {
        // XBOX360_JIT_X64_SKIP=name,name...: those instructions left to the MIR tier (bisecting); with
        // XBOX360_JIT_X64_SKIP_AT=lo-hi (hex) only the ones at those addresses, each printed.
        static const std::string list = [] {
            const char *v = std::getenv("XBOX360_JIT_X64_SKIP");
            return v ? "," + std::string(v) + "," : std::string();
        }();
        if (list.empty() || list.find("," + std::string(name) + ",") == std::string::npos) return false;
        static const std::pair<u64, u64> range = [] {
            const char *v = std::getenv("XBOX360_JIT_X64_SKIP_AT");
            char *end = nullptr;
            const u64 lo = v ? std::strtoull(v, &end, 16) : 0;
            return std::pair<u64, u64>{lo, v && *end == '-' ? std::strtoull(end + 1, nullptr, 16) : 0};
        }();
        if (!range.second) return true;
        const bool in = (at & 0xffffffffull) >= range.first && (at & 0xffffffffull) < range.second;
        std::fprintf(stderr, "[ppc-x64-skip] %08llx %s\n", static_cast<unsigned long long>(at & 0xffffffffull), in ? "skipped" : "here");
        return in;
    }
};
} // namespace

bool x64_tier() {
    static const bool on = [] {
        const char *v = std::getenv("XBOX360_JIT_X64");
        if (v && *v == '0') return false;
        return __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma") && __builtin_cpu_supports("bmi") && __builtin_cpu_supports("bmi2") &&
               __builtin_cpu_supports("movbe") && __builtin_cpu_supports("lzcnt") && __builtin_cpu_supports("f16c");
    }();
    return on;
}

namespace {
// What this tier made, for XBOX360_JIT_X64_REPORT at the end of a run.
struct tallies {
    std::atomic<u64> blocks{}, instructions{}, bytes{}, ticks{}, unsettled{}, called{};
    // By op_id, 0 a word the decoder has no entry for.
    std::array<std::atomic<u32>, static_cast<size_t>(op_id::count)> ends{}, handlers{};
    ~tallies() {
        if (!std::getenv("XBOX360_JIT_X64_REPORT")) return;
        const u64 n = instructions.load();
        std::fprintf(stderr, "[ppc-x64] made %llu blocks, %llu instructions in %llu bytes (%.1f each) in %.1f ms; %llu given up on\n",
                     static_cast<unsigned long long>(blocks.load()), static_cast<unsigned long long>(n), static_cast<unsigned long long>(bytes.load()),
                     n ? static_cast<double>(bytes.load()) / static_cast<double>(n) : 0.0, 1e3 * static_cast<double>(ticks.load()) / static_cast<double>(std::max<u64>(emu_rdtsc_hz(), 1)),
                     static_cast<unsigned long long>(unsettled.load()));
        const auto list = [](const char *title, const std::array<std::atomic<u32>, static_cast<size_t>(op_id::count)> &m) {
            std::vector<std::pair<u32, size_t>> v;
            for (size_t id = 0; id < m.size(); ++id)
                if (m[id]) v.push_back({m[id], id});
            std::sort(v.rbegin(), v.rend());
            std::fprintf(stderr, "[ppc-x64] %s:", title);
            for (size_t i = 0; i < v.size() && i < 30; ++i) std::fprintf(stderr, " %s %u", v[i].second ? op_id_names[v[i].second] : "(unknown)", v[i].first);
            std::fprintf(stderr, "\n");
        };
        list("stopped before", ends);
        list("the interpreter's by a call", handlers);
    }
};
tallies g_made;
void tally(std::array<std::atomic<u32>, static_cast<size_t>(op_id::count)> tallies::*list, u32 op) {
    const op_entry *e = decode(op);
    (g_made.*list)[e ? static_cast<size_t>(e->id) : 0].fetch_add(1, std::memory_order_relaxed);
}
} // namespace

static const layout *first_layout = nullptr; // (the engine's, one for all)
void first_sites(native_block &b) {
    const std::unique_ptr<u32[]> from = std::move(b.source);
    trace t;
    i32 runs = 0;
    t.first = &runs, t.sites_into = &b.sites, t.wakes = from[0] >> 31;
    const u32 count = from[0] & 0x7fffffff;
    trace_segment &g = t.segments.emplace_back();
    g.ea = b.ea, g.physical = b.physical;
    g.words.assign(&from[1], &from[1] + count);
    for (u32 i = 0; i < count; ++i) g.io.push_back(from[1 + count + i / 32] >> (i & 31) & 1);
    u32 bytes = 0;
    compile_trace_x64(*first_layout, t, b.sf, &bytes, true);
    if (bytes != b.code_bytes) {
        std::fprintf(stderr, "[ppc-x64] the block at %08llx, made again for its fault sites, is %u bytes and not %u\n",
                     static_cast<unsigned long long>(b.ea), bytes, b.code_bytes);
        std::abort();
    }
}

void unpack_sites(native_block &b) {
    packed_sites::unpack(b.packed.get(), b.packed.get() + b.packed_bytes, b.sites);
    b.packed.reset();
}

std::unique_ptr<native_block> compile_trace_x64(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout) {
    struct timed {
        const u64 start = emu_rdtsc();
        ~timed() { g_made.ticks.fetch_add(emu_rdtsc() - start, std::memory_order_relaxed); }
    } const timing;
    if (!L.ready || L.census || !L.rs_spill || (cycle_tally && free_layout) || t.segments.empty() || t.segments[0].words.empty() || !ret_stub()) return nullptr;
    // XBOX360_JIT_X64_KEEP=a,b: only this tier's compiles a to b - 1, the rest MIR's (bisecting, with XBOX360_JIT_SYNC=1).
    static std::atomic<u32> serial{0};
    static const std::pair<u32, u32> keep = [] {
        const char *v = std::getenv("XBOX360_JIT_X64_KEEP");
        if (!v || !*v) return std::pair<u32, u32>{0, ~0u};
        char *end = nullptr;
        const u32 from = static_cast<u32>(std::strtoul(v, &end, 0));
        return std::pair<u32, u32>{from, end && *end == ',' ? static_cast<u32>(std::strtoul(end + 1, nullptr, 0)) : from + 1};
    }();
    const u32 id = serial.fetch_add(1, std::memory_order_relaxed);
    if (id < keep.first || id >= keep.second) return nullptr;

    // XBOX360_JIT_X64_LEAVE=name:lo-hi (hex): the traces that start in lo to hi with an instruction of that name in them left
    // to MIR, each printed (to bisect by where the code is).
    struct leave_range { std::string name; u64 lo{}, hi{}; };
    static const leave_range leave = [] {
        leave_range r;
        const char *v = std::getenv("XBOX360_JIT_X64_LEAVE"), *colon = v ? std::strchr(v, ':') : nullptr;
        if (!colon) return r;
        r.name.assign(v, colon);
        char *end = nullptr;
        r.lo = std::strtoull(colon + 1, &end, 16);
        if (*end == '-') r.hi = std::strtoull(end + 1, nullptr, 16);
        return r;
    }();
    if (!leave.name.empty())
        for (const auto &sg : t.segments)
            for (u32 w : sg.words) {
                const op_entry *e = decode(w);
                if (!e || !e->name || leave.name != e->name) continue;
                const u64 at = t.segments[0].ea & 0xffffffffull;
                const bool left = at >= leave.lo && at < leave.hi;
                std::fprintf(stderr, "[ppc-x64-leave] %08llx %s%s\n", static_cast<unsigned long long>(at), left ? "MIR" : "here", t.loops ? " loops" : "");
                if (left) return nullptr;
                goto kept;
            }
kept:

    // A region: its blocks in one page or followed as the MMU changes, its flow within it.
    if (!t.flow.empty()) {
        if (t.keyed || t.loops || t.first || t.flow.size() != t.segments.size()) return nullptr;
        for (size_t i = 0; i < t.flow.size(); ++i) {
            if (t.segments[i].words.empty() || (!t.mappings_followed && t.segments[i].ea >> 12 != t.segments[0].ea >> 12)) return nullptr;
            for (const i32 to : {t.flow[i].taken, t.flow[i].next})
                if (to >= static_cast<i32>(t.flow.size())) return nullptr;
        }
    }
    tier c(L, t, sf, free_layout);
    // Where native code ends, each segment's count and where each key is used.
    c.guarded = free_layout || !g_jit_guards.kick_budget;
    tier::result r{};
    if (t.first) {
        // In one pass: the registers' next uses not known (the one used longest ago goes), a guard before the first instruction of
        // either unit, its exits through the aperture: most of these blocks run a few times, and a link costs more to make.
        if (!free_layout) return nullptr;
        c.final = c.unit_guards = true;
        r = c.run();
        if (t.sites_into) {
            packed_sites::unpack(c.sites.data(), c.sites.data() + c.sites.size(), *t.sites_into), *ends_at_op = c.a.pos();
            return nullptr;
        }
        if (r == tier::result::end_before && c.ended_at) tally(&tallies::ends, c.ended_at);
        if (!c.n) return nullptr;
    } else {
        c.waits = t.flow.empty() && trace_waits_only(t);
        if (c.run() == tier::result::end_before && c.ended_at) tally(&tallies::ends, c.ended_at);
        if (!c.n) {
            if (ends_at_op) *ends_at_op = c.ended_at;
            return nullptr;
        }
        c.length = c.n;
        for (const auto &sg : c.segs) c.counts.push_back(sg.n);
        c.fp_used = c.uses_fp, c.vec_used = c.uses_vec;
        // XBOX360_JIT_X64_UNIT_GUARDS=0: one guard at the trace's entry for the units it uses, as before 2026-12-22.
        static const bool entry_only = std::getenv("XBOX360_JIT_X64_UNIT_GUARDS") && std::getenv("XBOX360_JIT_X64_UNIT_GUARDS")[0] == '0';
        c.unit_guards = !entry_only && (c.fp_used || c.vec_used);
        if (!c.unit_guards) {
            c.guarded = c.guarded || c.fp_used || c.vec_used;
            c.page = c.fp_used ? (c.vec_used ? G_FP_VEC : G_FP) : (c.vec_used ? G_VEC : G_EVENT);
        }
        c.sort_uses();
        c.final = true;
        static const bool no_links = std::getenv("XBOX360_JIT_NO_LINKS") != nullptr;
        c.linking = can_link() && !no_links && !cycle_tally;
        // A loop's repeating round apart from its first, where it is not too long to have twice.
        constexpr u32 PEEL_MAX = 300;
        c.peel = c.went_back && c.length <= PEEL_MAX;
        for (size_t i = 0; i < t.flow.size(); ++i) // (next_use: a region's loops go round to their first uses)
            c.went_back |= (t.flow[i].taken >= 0 && t.flow[i].taken <= static_cast<i32>(i)) || (t.flow[i].next >= 0 && t.flow[i].next <= static_cast<i32>(i));
        for (u32 tries = 0; tries < 8; ++tries) {
            c.weaken_all = tries >= 5;
            r = c.run();
            if (!c.again) break;
        }
    }
    if (c.unit_guards && !c.region && ((c.uses_fp && !c.fp_on) || (c.uses_vec && !c.vec_on && !c.vec_moves))) {
        std::fprintf(stderr, "[ppc-x64] the trace at %08llx uses a unit no guard names: left to the cached interpreter\n",
                     static_cast<unsigned long long>(t.segments[0].ea));
        return nullptr;
    }
    if (c.again || c.a.too_far) {
        g_made.unsettled.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
    }

    auto made = std::make_unique<native_block>();
    native_block &b = *made;
    b.keyed = t.keyed;
    b.first = t.first != nullptr;
    b.ea = t.segments[0].ea;
    b.physical = t.segments[0].physical;
    b.sf = sf;
    b.n = c.n;
    b.segments = std::move(c.segs);
    b.page = c.page, b.guard_bytes = c.guard_bytes;
    b.guarded = c.guarded;
    b.free_layout = free_layout;
    b.mir = b.x64 = true;
    b.region = c.region;
    if (!c.sites.empty()) {
        b.packed_bytes = static_cast<u32>(c.sites.size());
        b.packed = std::make_unique_for_overwrite<u8[]>(c.sites.size());
        std::memcpy(b.packed.get(), c.sites.data(), c.sites.size());
    }
    if (t.first) {
        const trace_segment &g = t.segments[0];
        const u32 count = static_cast<u32>(g.words.size());
        b.source = std::make_unique<u32[]>(1 + count + (count + 31) / 32);
        b.source[0] = count | (c.wakes ? 1u << 31 : 0);
        std::memcpy(&b.source[1], g.words.data(), 4 * count);
        for (u32 i = 0; i < count; ++i)
            if (g.io[i]) b.source[1 + count + i / 32] |= 1u << (i & 31);
        first_layout = &L;
        b.spent = static_cast<u32>(c.w.spent.at);
    }
    b.links = std::move(c.links);
    // XBOX360_JIT_X64_DUMP_AT=address,address (hex): the code of the traces starting there, as bytes.
    static const std::vector<u64> dump_at = [] {
        std::vector<u64> out;
        const char *v = std::getenv("XBOX360_JIT_X64_DUMP_AT");
        for (char *end = nullptr; v && *v; v = *end == ',' ? end + 1 : nullptr) {
            out.push_back(std::strtoull(v, &end, 16));
            if (end == v) break;
        }
        return out;
    }();
    if (std::find(dump_at.begin(), dump_at.end(), b.ea & 0xffffffffull) != dump_at.end()) {
        std::string text;
        char hex[4];
        for (u8 v : c.a.b) std::snprintf(hex, sizeof hex, "%02x", v), text += hex;
        std::fprintf(stderr, "[ppc-x64] %#llx: %u instructions, %zu bytes, %u of its fault sites%s; segments", static_cast<unsigned long long>(b.ea), b.n, c.a.b.size(),
                     b.packed_bytes, t.loops ? ", loops" : "");
        for (const auto &sg : b.segments) std::fprintf(stderr, " %llx+%u", static_cast<unsigned long long>(sg.ea), sg.n);
        std::fprintf(stderr, "\n");
        for (size_t k = 0; k < b.segments.size() && k < t.segments.size(); ++k)
            for (u32 i = 0; i < b.segments[k].n && i < t.segments[k].words.size(); ++i) {
                char line[96];
                disassemble(t.segments[k].words[i], t.segments[k].ea + 4ull * i, line, sizeof line);
                std::fprintf(stderr, "[ppc-x64-guest] %08llx %08x %s%s\n", static_cast<unsigned long long>(t.segments[k].ea + 4ull * i),
                             t.segments[k].words[i], line, t.segments[k].io[i] ? " (device)" : "");
            }
        std::fprintf(stderr, "[ppc-x64-code] %s\n", text.c_str());
    }
    if (!place_code(b, c.a.b.data(), c.a.b.size())) return nullptr;
    for (const auto &[block, offset] : c.ways_in) {
        auto way = std::make_unique<native_block>();
        way->ea = t.segments[block].ea, way->physical = t.segments[block].physical, way->sf = sf;
        way->n = b.segments[block].n, way->segments = b.segments; // (all of it: gone where any of it is written)
        way->page = b.page, way->guard_bytes = b.guard_bytes, way->guarded = b.guarded, way->free_layout = b.free_layout, way->mir = way->x64 = way->region = true;
        way->code = b.code + offset;
        g_jit_guards.code_writable ? put_before_code(*way, b.code + offset - BEFORE_CODE) : way.reset();
        if (way) b.ways_in.push_back(std::move(way));
    }
    for (const auto &l : b.links)
        if (l.offset & native_block::link::NOTE) unlink(b, l.offset); // (by_table_stub's place from here)
    if (ends_at_op) *ends_at_op = r == tier::result::end_before ? c.ended_at : 0;
    for (u32 op : c.handled) tally(&tallies::handlers, op);
    g_made.blocks.fetch_add(1, std::memory_order_relaxed);
    g_made.instructions.fetch_add(b.n, std::memory_order_relaxed);
    g_made.bytes.fetch_add(b.code_bytes, std::memory_order_relaxed);
    return made;
}

#else
bool x64_tier() { return false; }
void exit_window(bool) {}
u64 note_checks[7]{};
const void *by_table_stub() { return nullptr; }
std::unique_ptr<native_block> compile_trace_x64(const layout &, const trace &, bool, u32 *, bool) { return nullptr; }
void first_sites(native_block &) {}
void unpack_sites(native_block &) {}
#endif

} // namespace PPC::jit
