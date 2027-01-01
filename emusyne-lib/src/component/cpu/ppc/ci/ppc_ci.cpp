#include "helpers/emu_rdtsc.h"
#include "ppc_ci.h"
#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "ppc_ci_fault.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "helpers/window_segment.h"
#include "helpers/jit_guards.h"

#if defined(__APPLE__)
#define PPC_CI_SETJMP(buffer) _setjmp(buffer)
#define PPC_CI_LONGJMP(buffer) _longjmp(buffer, 1)
#elif defined(_WIN32)
// Windows keeps no signal mask: setjmp's jump is sigsetjmp(buffer, 0)'s.
#define PPC_CI_SETJMP(buffer) setjmp(buffer)
#define PPC_CI_LONGJMP(buffer) longjmp(buffer, 1)
#else
#define PPC_CI_SETJMP(buffer) sigsetjmp(buffer, 0)
#define PPC_CI_LONGJMP(buffer) siglongjmp(buffer, 1)
#endif

#include <algorithm>
#include <limits>
#include <atomic>
#include <chrono>
#include <array>
#include <unordered_map>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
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
#define CI_ARGS PPC_CI_ORDER(cpu_at cpu, const cell *c, run_state *rs, u8 *ap)
// On to the next cell, or the one after an extension cell.
#define CI_NEXT CI_TAIL c[1].fn(PPC_CI_ORDER(cpu, c + 1, rs, ap))
#define CI_NEXT2 CI_TAIL c[2].fn(PPC_CI_ORDER(cpu, c + 2, rs, ap))

// Key folding (the owner's choice, 2026-12-07: the key travels with the PC). The hypervisor runs
// in real mode through RAM's hashed view, whose EA bits 32-39 are a key the memory controller takes
// and the emulator does not (xbox360_memory.cpp classify: every key is the same RAM): its SHA-1 at
// 0x4_0002_27xx, its stack at 0x6_0003_xxxx, its TOC at 0x2_0000_0000. Such an address (bits 31
// and 40-63 clear, the access's relocation off) is dispatched and accessed through the 32-bit
// aperture and window by its low word; the PC keeps the key. Blocks built in real mode (keyed:
// engine::build) put the entry PC's upper word back into what they write to the PC and LR (key_of;
// an absolute branch's target has none), so one block serves every key.
constexpr u64 KEY_BITS = 0xff'0000'0000ull;
// Only where the machine says the key changes nothing (rs->fold, machine::fold_keys): on the 360 an
// address below 256 MB can go through a TLB entry in real mode (CB and CD's), which a keyed one
// never does, and HRMOR outside RAM's views makes a keyed address a device's.
// Data also folds from an absolute real address (bit 63: HRMOR not applied) in RAM's hashed or
// encrypted view (physical bits 40-41 01 or 11, xbox360_memory.cpp classify), its key in bits 32-39:
// the same RAM as the low word under the gate (HRMOR in a RAM view, no VSID-0 entry). Seen among the
// hypervisor's slow pages in Mirror's Edge (0x8000_017a_0300_f000, 2026-12-12); its page-zeroing
// loop's (0x3D0) are keyed ones, which the gate's place in engine::run had kept from folding.
constexpr u64 ABSOLUTE_VIEW_FREE = 0x7fff'fc00'8000'0000ull; // bits 42-62 and 31 clear
// And from an absolute real address in RAM's plain view (bit 63, bits 29-62 clear: RAM's first 512 MB
// at the low word), which the low word under the gate reaches through HRMOR's view of the same RAM.
// Most of the hypervisor's slow accesses in a game were these (Mirror's Edge, 2026-12-13: its page
// zeroing loop's dcbzl at 0x3D0 through 0x8000_0000_05xx_xxxx, ~145,000 exits to the interpreter a
// second over the machine).
constexpr u64 ABSOLUTE_PLAIN_FREE = 0x7fff'ffff'e000'0000ull; // bits 29-62 clear
inline bool folds(u64 address, u64 msr, u64 relocation, const run_state *rs) {
    if (msr & relocation) return false;
    if (relocation == MSR_IR) return rs->fold_pc && !(address & ~(KEY_BITS | 0x7fffffffull));
    return rs->fold && (!(address & ~(KEY_BITS | 0x7fffffffull)) ||
                        ((address >> 63) && !(address & ABSOLUTE_VIEW_FREE) && ((address >> 40) & 1)) ||
                        ((address >> 63) && !(address & ABSOLUTE_PLAIN_FREE)));
}
// The PC's upper word at a block's entry (the PC is not changed inside a block): the key, or 0 (a
// block not entered through a fold).
inline u64 key_of(const core *cpu) { return cpu->regs.pc & ~0xffffffffull; }
PPC_CI_CC void h_go_pc64(CI_ARGS);
const cell *guarded_miss();
// On in place from engine::go_on's answer.
#define CI_GO_ON(on) CI_TAIL reinterpret_cast<handler>((on).p[-1])(PPC_CI_ORDER(cpu, reinterpret_cast<const cell *>((on).p[-2]), (on).rs, (on).ap))
// Through the aperture to the block at `next`, by its low word (its upper word checked first when
// CHECK, a runtime target in 64-bit mode: a key folded, anything else out to the interpreter).
#define CI_DISPATCH(next_value, CHECK)                                                                     \
    do {                                                                                                   \
        const u64 next_ = (next_value);                                                                    \
        cpu->regs.pc = next_;                                                                              \
        if constexpr (CHECK) {                                                                             \
            if ((next_ >> 32) && !folds(next_, cpu->regs.msr, MSR_IR, rs)) [[unlikely]]                    \
                CI_TAIL h_go_pc64(PPC_CI_ORDER(cpu, c, rs, ap));                                                         \
        }                                                                                                  \
        void *const *p_ = *reinterpret_cast<void *const *const *>(ap +                                   \
                                                                   (static_cast<u64>(static_cast<u32>(next_)) << 1)); \
        CI_TAIL reinterpret_cast<handler>(p_[-1])(PPC_CI_ORDER(cpu, reinterpret_cast<const cell *>(p_[-2]), rs, ap));    \
    } while (0)

// As CI_DISPATCH, through a static branch's link cell (rule 7: the CI links its blocks as the JIT
// does): its raw value the target block's P once filled; 0 where the target is in the block's own
// page and not linked yet (filled at this dispatch, engine::link_fill); 1 where it never links.
#define CI_DISPATCH_LINK(next_value, LINK)                                                                 \
    do {                                                                                                   \
        const u64 next_ = (next_value);                                                                    \
        cpu->regs.pc = next_;                                                                              \
        cell *const l_ = const_cast<cell *>(LINK);                                                         \
        const u64 linked_ = __atomic_load_n(&l_->p.raw, __ATOMIC_ACQUIRE);                                \
        void *const *p_;                                                                                   \
        if (linked_ > 1) p_ = reinterpret_cast<void *const *>(linked_);                                    \
        else {                                                                                             \
            p_ = *reinterpret_cast<void *const *const *>(ap + (static_cast<u64>(static_cast<u32>(next_)) << 1)); \
            if (!linked_) [[unlikely]] engine::link_fill(l_, p_);                                         \
        }                                                                                                  \
        CI_TAIL reinterpret_cast<handler>(p_[-1])(PPC_CI_ORDER(cpu, reinterpret_cast<const cell *>(p_[-2]), rs, ap));    \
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
inline void set_crf(core *cpu, u32 field, u32 v) { cpu->regs.crf[field] = static_cast<u8>(v); }
// Rc=1: CR0 from the result in the mode's width.
template<bool SF> inline void record(core *cpu, u64 r) {
    const i64 v = SF ? static_cast<i64>(r) : static_cast<i64>(static_cast<i32>(r));
    set_crf(cpu, 0, compare(v, 0) | so(cpu));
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

// The JIT's tiering (X360_PPC_JIT_DESIGN.md section 6): the block's entries counted in its entry
// cell's spare word; at HOT the chain leaves before running anything (the pc is the block's), and
// the loop queues the block or publishes its native code.
PPC_CI_CC void h_entry_hot(CI_ARGS) {
    u32 &count = const_cast<cell *>(c)->p.entry.unused;
    // Again every 65536 entries past it: a hot exit some path dropped is taken up again (the loop does nothing more
    // for a block already tried; one exit in 65536).
    if (++count == engine::HOT || (count & 0xffff) == 0) [[unlikely]] {
        rs->exit = exit_kind::hot;
        return;
    }
    CI_TAIL h_entry(PPC_CI_ORDER(cpu, c, rs, ap));
}

// XBOX360_KEY_STATS=1: a keyed block's entry, its first key kept in the cell after (key + 1; bit 63
// once it has counted a second), each entry under another key counted.
std::atomic<u64> g_key_entries{0}, g_key_blocks{0};
PPC_CI_CC void h_entry_key(CI_ARGS) {
    u64 &slot = const_cast<cell *>(c)[1].p.raw;
    const u64 key = (cpu->regs.pc >> 32) + 1;
    u64 seen = __atomic_load_n(&slot, __ATOMIC_RELAXED);
    if (!seen && __atomic_compare_exchange_n(&slot, &seen, key, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) seen = key;
    if ((seen & ~(1ull << 63)) != key) {
        g_key_entries.fetch_add(1, std::memory_order_relaxed);
        if (!(seen >> 63) && __atomic_compare_exchange_n(&slot, &seen, seen | 1ull << 63, false, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            g_key_blocks.fetch_add(1, std::memory_order_relaxed);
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

// The verify build: the block's source words, against RAM, at every entry. The extension cell holds
// the block.
PPC_CI_CC void h_entry_verify(CI_ARGS) {
    const block *b = reinterpret_cast<const block *>(c[1].p.raw);
    for (u32 i = 0; i < b->words.size(); ++i) {
        u32 v;
        std::memcpy(&v, rs->ram + b->physical + 4 * i, 4);
        if (std::byteswap(v) != b->words[i]) {
            cpu->regs.pc = b->ea | key_of(cpu);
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

// An instruction this CI has no handler for: the interpreter runs it, in place where the chain can go on after it.
PPC_CI_CC void h_interp(CI_ARGS) {
    cpu->regs.pc = c->p.exit.next | key_of(cpu);
    rs->at = c;
    if (rs->budget > 0 && engine::in_place()) {
        engine::step_in_place(*cpu, rs);
        if (const auto on = engine::go_on(*cpu, rs, exit_kind::interp); on.p) CI_GO_ON(on);
        rs->exit = exit_kind::mode; // run already: the loop takes up what it changed
        return;
    }
    rs->exit = exit_kind::interp;
}

// A PC above 4 GB this run state does not fold: the hypervisor's real mode with FP or VEC off, whose keyed PCs the loop took
// for it at every such branch; on in place where they fold, else out.
PPC_CI_CC void h_go_pc64(CI_ARGS) {
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::pc64); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::pc64;
}
// Native code let an interrupt through (mtmsrd set EE with one perhaps pending, or a task priority write uncovered one):
// the machine asked here, whatever the hint says, and on.
PPC_CI_CC void h_go_ee(CI_ARGS) {
    cpu->ee_check = true;
    cpu->hint_interrupt();
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::ee); on.p) CI_GO_ON(on);
    if (cpu->ee_check) {
        cpu->ee_check = false;
        rs->exit = exit_kind::ee;
    } else rs->exit = exit_kind::mode;
}

// Native code changed the MSR and the PC and could not enter the new mode by itself (jit::mode_entry not filled or no longer good).
PPC_CI_CC void h_go_mode(CI_ARGS) {
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::mode); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::mode;
}

// The page's end: on to the next block.
PPC_CI_CC void h_fallthrough(CI_ARGS) { CI_DISPATCH(c->p.exit.next | key_of(cpu), false); }

PPC_CI_CC void h_miss(CI_ARGS) {
    if (rs->budget > 0 && engine::in_place() && engine::fill_in_place(*cpu, rs)) {
        if (const auto on = engine::go_on(*cpu, rs, exit_kind::miss); on.p) CI_GO_ON(on);
        rs->exit = exit_kind::mode;
        return;
    }
    rs->exit = exit_kind::miss;
}
// A native block stopped at its entry's guard with FP or VEC off (on_guard sends it here, nothing of it run): the CI's cells of
// it run instead, whose interpreted instruction takes the unavailable interrupt.
PPC_CI_CC void h_guarded(CI_ARGS) {
    void *const *const p = *reinterpret_cast<void *const *const *>(ap + (static_cast<u64>(static_cast<u32>(cpu->regs.pc)) << 1));
    const cell *const cells = reinterpret_cast<const cell *>(p[-2]);
    if (cells == guarded_miss()) [[unlikely]] { // its block went meanwhile
        rs->exit = exit_kind::guard;
        return;
    }
    engine::note_guarded();
    CI_TAIL h_entry(PPC_CI_ORDER(cpu, cells, rs, ap));
}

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
    set_crf(cpu, c->p.r.crf, compare(x, y) | so(cpu));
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
    set_crf(cpu, c->p.r.crf, compare_u(x, y) | so(cpu));
    CI_NEXT;
}

// ---- Loads and stores, through the data window ----

// The forms: D (rA|0 + d), X (rA|0 + rB), and their update forms (rA + ..., rA written after).
enum form : u8 { F_D, F_D0, F_X, F_X0, F_DU, F_XU };

// The whole 64-bit effective address: an update form writes it to rA in either mode (Book I
// 1.12.3); 32-bit mode drops its upper word only for the access (window_offset, access_address).
template<form F> inline u64 effective(core *cpu, const cell *c) {
    const u64 base = (F == F_D0 || F == F_X0) ? 0 : gpr(cpu, c->p.r.ra);
    const bool indexed = F == F_X || F == F_X0 || F == F_XU;
    return base + (indexed ? gpr(cpu, c->p.r.rb) : static_cast<u64>(static_cast<i64>(c->p.r.imm)));
}
template<bool SF> inline u64 access_address(u64 ea) { return SF ? ea : zext32(ea); }
// The window offset: the address itself below 4 GB; above it a keyed real-mode address's low word
// (folds), anything else in the reserved upper half that is never mapped.
template<bool SF> inline u64 window_offset(const core *cpu, const run_state *rs, u64 ea) {
    if constexpr (!SF) return zext32(ea);
    else {
        if (!(ea >> 32)) [[likely]] return ea;
        return folds(ea, cpu->regs.msr, MSR_DR, rs) ? (ea & 0x7fffffffull) : (zext32(ea) | 1ull << 32);
    }
}
template<u32 SIZE> inline u64 swap(u64 v) {
    if constexpr (SIZE == 1) return v;
    else if constexpr (SIZE == 2) return std::byteswap(static_cast<u16>(v));
    else if constexpr (SIZE == 4) return std::byteswap(static_cast<u32>(v));
    else return std::byteswap(v);
}
template<u32 SIZE> inline u64 extend(u64 v) {
    if constexpr (SIZE == 1) return static_cast<u64>(static_cast<i64>(static_cast<i8>(v)));
    else if constexpr (SIZE == 2) return static_cast<u64>(static_cast<i64>(static_cast<i16>(v)));
    else if constexpr (SIZE == 4) return sext32(v);
    else return v;
}

// REV: the byte-reversed forms, whose value is the bytes as they lie, read as little-endian.
template<u32 SIZE, bool SIGN, bool REV, form F, bool SF> PPC_CI_CC void h_load(CI_ARGS) {
    const u64 ea = effective<F>(cpu, c);
    const u64 raw = fault_map::load<SIZE>(cpu, c, rs->window + window_offset<SF>(cpu, rs, ea));
    const u64 v = REV ? raw : swap<SIZE>(raw);
    gpr(cpu, c->p.r.rd) = SIGN ? extend<SIZE>(v) : v;
    if constexpr (F == F_DU || F == F_XU) gpr(cpu, c->p.r.ra) = ea;
    CI_NEXT;
}
template<u32 SIZE, bool REV, form F, bool SF> PPC_CI_CC void h_store(CI_ARGS) {
    const u64 ea = effective<F>(cpu, c);
    const u64 v = gpr(cpu, c->p.r.rd);
    fault_map::store<SIZE>(cpu, c, rs->window + window_offset<SF>(cpu, rs, ea), REV ? v : swap<SIZE>(v));
    if constexpr (F == F_DU || F == F_XU) gpr(cpu, c->p.r.ra) = ea;
    CI_NEXT;
}

// dcbz (dcbz128 with bit 21): 32 (128) zero bytes at the address aligned down to them, as the
// interpreter's (op_dcbz), a doubleword at a time through the window. The block lies in one page, so
// only the first store can fault, before any byte is written: a slow access leaves for the
// interpreter at the instruction (it is not io_capable, so never demoted). The hypervisor's page
// zeroing loop (dcbzl at 0x3D0, real mode, so the CI's) was 57% of the exits to the interpreter on
// Dishonored's boat ride.
template<u32 BYTES, form F, bool SF> PPC_CI_CC void h_dcbz(CI_ARGS) {
    const u64 ea = effective<F>(cpu, c) & ~static_cast<u64>(BYTES - 1);
    u8 *const at = rs->window + window_offset<SF>(cpu, rs, ea);
    for (u32 i = 0; i < BYTES; i += 8) fault_map::store<8>(cpu, c, at + i, 0);
    CI_NEXT;
}

// A device's access in the chain (an instruction seen to take the slow path): the machine's own
// path, called. Where the translation faults, or the access stopped the machine, the chain leaves
// at the instruction (the extension cell: its address, and the instructions from it on, refunded),
// as the interpreter leaves its loop.
PPC_CI_CC void h_io_exit(CI_ARGS) {
    rs->budget += c[1].p.exit.refund;
    cpu->regs.pc = c[1].p.exit.next | key_of(cpu);
    rs->at = c;
    rs->exit = exit_kind::interp;
}
// A device's access from a chain, its code run with the host in round to nearest (a chain in another
// FPSCR[RN] runs the host in that mode: engine::enter), as it runs outside chains.
struct nearest_scope {
#if defined(__aarch64__)
    u64 saved{};
    nearest_scope() {
        asm volatile("mrs %0, fpcr" : "=r"(saved));
        if (saved & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(saved & ~(3ull << 22)));
    }
    ~nearest_scope() {
        if (saved & (3ull << 22)) asm volatile("msr fpcr, %0" ::"r"(saved));
    }
#elif defined(__x86_64__)
    u32 saved{};
    nearest_scope() {
        asm volatile("stmxcsr %0" : "=m"(saved));
        if (saved & (3u << 13)) {
            const u32 nearest = saved & ~(3u << 13);
            asm volatile("ldmxcsr %0" ::"m"(nearest));
        }
    }
    ~nearest_scope() {
        if (saved & (3u << 13)) asm volatile("ldmxcsr %0" ::"m"(saved));
    }
#endif
};
// Free running, what one device access costs in the thread's tally of cycles emulated (not its time
// base, which keeps to the wall clock): realistic polls, so the tally says how near 3.2 GHz the
// thread's work runs (XBOX360_DEVICE_CYCLES; engine::run sets it). How many were charged.
u32 device_cycles = 320;
std::atomic<u64> device_charges{};
inline void charge_device(run_state *rs) {
    if (!jit::cycle_tally) return;
    const engine_thread_state &t = engine::thread_state();
    if (!t.self || !t.self->free_running) return;
    rs->count -= device_cycles;
    device_charges.fetch_add(1, std::memory_order_relaxed);
}
[[gnu::noinline]] bool io_read_nearest(run_state *rs, core &c, u64 at, u32 size, u64 &raw) {
    charge_device(rs);
    const nearest_scope nearest;
    return rs->m->io_read(rs->m->opaque, c, at, size, raw);
}
[[gnu::noinline]] bool io_write_nearest(run_state *rs, core &c, u64 at, u32 size, u64 value) {
    charge_device(rs);
    const nearest_scope nearest;
    return rs->m->io_write(rs->m->opaque, c, at, size, value);
}
template<u32 SIZE, bool SIGN, bool REV, form F, bool SF> PPC_CI_CC void h_io_load(CI_ARGS) {
    const u64 ea = effective<F>(cpu, c);
    u64 raw;
    if (!io_read_nearest(rs, *cpu, access_address<SF>(ea), SIZE, raw)) [[unlikely]] CI_TAIL h_io_exit(PPC_CI_ORDER(cpu, c, rs, ap));
    if (cpu->stopped) [[unlikely]] {
        // The machine refused the access: the instruction did not complete, as the interpreter has it.
        rs->budget += c[1].p.exit.refund;
        cpu->regs.pc = c[1].p.exit.next | key_of(cpu);
        rs->exit = exit_kind::interp;
        return;
    }
    // The machine's value is the bytes read as one big-endian number.
    const u64 v = REV ? swap<SIZE>(raw) : raw;
    gpr(cpu, c->p.r.rd) = SIGN ? extend<SIZE>(v) : v;
    if constexpr (F == F_DU || F == F_XU) gpr(cpu, c->p.r.ra) = ea;
    CI_NEXT2;
}
template<u32 SIZE, bool REV, form F, bool SF> PPC_CI_CC void h_io_store(CI_ARGS) {
    const u64 ea = effective<F>(cpu, c);
    const u64 v = gpr(cpu, c->p.r.rd);
    // As the interpreter hands it over: the whole register (the machine writes its low bytes).
    const u64 value = REV ? swap<SIZE>(v) : v;
    if (!io_write_nearest(rs, *cpu, access_address<SF>(ea), SIZE, value)) [[unlikely]] CI_TAIL h_io_exit(PPC_CI_ORDER(cpu, c, rs, ap));
    if (cpu->stopped) [[unlikely]] {
        rs->budget += c[1].p.exit.refund;
        cpu->regs.pc = c[1].p.exit.next | key_of(cpu);
        rs->exit = exit_kind::interp;
        return;
    }
    if constexpr (F == F_DU || F == F_XU) gpr(cpu, c->p.r.ra) = ea;
    CI_NEXT2;
}

// The JIT's device access (jit::layout::io_access): h_io_load's and h_io_store's work, called from
// native code with the guest registers in memory. 1 where it completed; 0 where the translation
// faulted or the machine refused it, the instruction then left to the interpreter.
// The JIT's free running mftb (jit::layout::read_tb): the machine's live time base.
u64 jit_read_tb(core *cpu) { return cpu->read_tb(); }

u32 jit_io_access(core *cpu, run_state *rs, u64 shape) {
    const u32 rd = (shape >> 16) & 31, ra = (shape >> 21) & 31, rb = (shape >> 26) & 31, size = (shape >> 31) & 15;
    const bool sign = shape >> 35 & 1, rev = shape >> 36 & 1, store = shape >> 37 & 1, indexed = shape >> 38 & 1,
               update = shape >> 39 & 1, zero = shape >> 40 & 1, sf = shape >> 41 & 1;
    const u64 base = zero ? 0 : cpu->regs.gpr[ra];
    const u64 ea = base + (indexed ? cpu->regs.gpr[rb] : static_cast<u64>(static_cast<i64>(static_cast<i16>(shape & 0xffff))));
    const u64 at = sf ? ea : zext32(ea);
    const jit::access_desc k{size, sign, rev, store, false, indexed, update};
    const auto reversed = [&](u64 v) {
        return k.size == 2 ? swap<2>(v) : k.size == 4 ? swap<4>(v) : k.size == 8 ? swap<8>(v) : v;
    };
    if (k.store) {
        const u64 v = cpu->regs.gpr[rd];
        if (!io_write_nearest(rs, *cpu, at, k.size, k.rev ? reversed(v) : v) || cpu->stopped) return 0;
    } else {
        u64 raw;
        if (!io_read_nearest(rs, *cpu, at, k.size, raw) || cpu->stopped) return 0;
        u64 v = k.rev ? reversed(raw) : raw;
        if (k.sign) v = k.size == 2 ? extend<2>(v) : k.size == 4 ? extend<4>(v) : v;
        cpu->regs.gpr[rd] = v;
    }
    if (k.update) cpu->regs.gpr[ra] = ea;
    return 1;
}

// The same for the direct tier, which goes on in the run state it is given (jit::called_out).
u64 jit_io_access_on(core *cpu, run_state *rs, u64 shape) {
    jit::call_out();
    const bool done = jit_io_access(cpu, rs, shape);
    return jit::called_out(rs, done);
}

// ---- Special registers ----

template<bool UPPER> PPC_CI_CC void h_mftb(CI_ARGS) {
    const u64 tb = cpu->read_tb();
    gpr(cpu, c->p.r.rd) = UPPER ? tb >> 32 : tb;
    CI_NEXT;
}
PPC_CI_CC void h_mflr(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.lr; CI_NEXT; }
PPC_CI_CC void h_mfctr(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.ctr; CI_NEXT; }
PPC_CI_CC void h_mtlr(CI_ARGS) { cpu->regs.lr = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mtctr(CI_ARGS) { cpu->regs.ctr = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mfcr(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.cr_value(); CI_NEXT; }
// mtcrf (and mtocrf): the fields FXM names, its mask in imm.
PPC_CI_CC void h_mtcrf(CI_ARGS) {
    const u32 mask = static_cast<u32>(c->p.r.imm);
    cpu->regs.set_cr_value((cpu->regs.cr_value() & ~mask) | (static_cast<u32>(gpr(cpu, c->p.r.rd)) & mask));
    CI_NEXT;
}
// The CR's logical instructions (their bits' numbers in rd, ra, rb) and mcrf (its fields in rd, ra), as ppc_ops.cpp's. The
// hypervisor's keyed code stays the CI's (specialise's `keyed`), and its hash loops are full of them: each had been a trip to the
// interpreter, 80% of them all in Red Dead Redemption's town.
enum class cr_op : u8 { and_, andc, or_, orc, xor_, nand, nor, eqv };
template<cr_op OP> PPC_CI_CC void h_cr_logical(CI_ARGS) {
    const auto bit = [&](u32 n) { return (cpu->regs.crf[n >> 2] >> (3 - (n & 3)) & 1) != 0; };
    const bool a = bit(c->p.r.ra), b = bit(c->p.r.rb);
    bool v;
    if constexpr (OP == cr_op::and_) v = a && b;
    else if constexpr (OP == cr_op::andc) v = a && !b;
    else if constexpr (OP == cr_op::or_) v = a || b;
    else if constexpr (OP == cr_op::orc) v = a || !b;
    else if constexpr (OP == cr_op::xor_) v = a != b;
    else if constexpr (OP == cr_op::nand) v = !(a && b);
    else if constexpr (OP == cr_op::nor) v = !(a || b);
    else v = a == b;
    const u8 m = static_cast<u8>(1u << (3 - (c->p.r.rd & 3)));
    u8 &f = cpu->regs.crf[c->p.r.rd >> 2];
    f = v ? static_cast<u8>(f | m) : static_cast<u8>(f & ~m);
    CI_NEXT;
}
PPC_CI_CC void h_mcrf(CI_ARGS) { cpu->regs.crf[c->p.r.rd] = cpu->regs.crf[c->p.r.ra]; CI_NEXT; }
// dcbt, dcbtst, dcbf, dcbst: no caches are modelled (reported once, as the block is built).
PPC_CI_CC void h_no_cache(CI_ARGS) { CI_NEXT; }
// SPRs that are only storage (core::read_spr and write_spr do no more than move the field): a
// thread's own, or (read only) the core pair's shared. The hypervisor's vectors move these at every
// interrupt and call; each had left the CI for the interpreter.
template<u64 regs_t::*F> PPC_CI_CC void h_mfspr_own(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.*F; CI_NEXT; }
template<u64 regs_t::*F> PPC_CI_CC void h_mtspr_own(CI_ARGS) { cpu->regs.*F = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mfsprg(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.sprg[c->p.r.imm]; CI_NEXT; }
PPC_CI_CC void h_mtsprg(CI_ARGS) { cpu->regs.sprg[c->p.r.imm] = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mfhsprg(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.hsprg[c->p.r.imm]; CI_NEXT; }
PPC_CI_CC void h_mthsprg(CI_ARGS) { cpu->regs.hsprg[c->p.r.imm] = gpr(cpu, c->p.r.rd); CI_NEXT; }
PPC_CI_CC void h_mftlba(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->regs.tlb_access[c->p.r.imm]; CI_NEXT; }
PPC_CI_CC void h_mttlba(CI_ARGS) { cpu->regs.tlb_access[c->p.r.imm] = gpr(cpu, c->p.r.rd); CI_NEXT; }
// TLB_Index (947): kept, then the entry it names read into TLB_VPN and TLB_RPN (core::tlb_select, a
// read of the shared TLB), as the interpreter's write_spr. The hypervisor's software TLB reload
// writes it on every miss: 11% of the interpreter's exits at Dishonored's boat.
PPC_CI_CC void h_mttlb_index(CI_ARGS) {
    cpu->regs.tlb_access[1] = gpr(cpu, c->p.r.rd);
    cpu->tlb_select();
    CI_NEXT;
}
// TLB_VPN (948): kept, then the entry TLB_Index names committed (core::tlb_commit), as the
// interpreter's write_spr; the hypervisor's software TLB reload writes it on every miss (12% of the
// interpreter's exits at Dishonored's boat). The commit's notices reach the machine (its pages
// revoked, or a new generation) and the engine (device specializations). The block ends here and
// the chain leaves for the run loop (exit_kind::mode: nothing interpreted), the PC at the next
// instruction, so that the loop takes up what the commit changed: the context's key, the epoch, the
// specializations, and the layer's window, which can move between views (a chain that went on
// dispatching kept the old one: Dishonored's kernel took an access violation, 2026-12-10).
PPC_CI_CC void h_mttlb_vpn(CI_ARGS) {
    cpu->regs.tlb_access[2] = gpr(cpu, c->p.r.rd);
    cpu->tlb_commit();
    cpu->regs.pc = c[1].p.exit.next | key_of(cpu);
    rs->at = c;
    rs->left_op = 0x7c14eba6; // mtspr 948
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::mode); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::mode;
}
// An instruction that changes the MSR (rfid, hrfid, sc with LEV 0 or 1, mtmsr, mtmsrd), run in place
// by the interpreter's own function (its table entry's, kept in the cell) with CIA and the PC as
// core::run sets them, then the block ends and the chain leaves for the run loop: the context the
// loop selects next follows the new MSR, and where EE is now set the machine is asked first for a
// pending interrupt (exit_kind::ee), as core::run asks after the instruction. None of them accesses
// memory, so none faults; nothing is fetched or decoded again. The hypervisor's returns (rfid at
// 0x11F0, 0xA0C, 0x578), the kernel's system calls (sc at 0x8007613C) and its mtmsr (0x8007545C) had
// been ~45% of the interpreter's exits at Dishonored's boat. The extension cell: the word and its
// address.
PPC_CI_CC void h_msr_leave(CI_ARGS) {
    const u64 here = c[1].p.jump.next | key_of(cpu);
    cpu->cia = here;
    cpu->regs.pc = cpu->next_address(here + 4);
    reinterpret_cast<exec_fn>(c->p.raw)(*cpu, c[1].p.jump.target);
    rs->at = c;
    rs->left_op = c[1].p.jump.target;
    if (const auto on = engine::go_on(*cpu, rs, cpu->ee_check ? exit_kind::ee : exit_kind::mode); on.p) CI_GO_ON(on);
    if (cpu->ee_check) {
        cpu->ee_check = false;
        rs->exit = exit_kind::ee;
    } else rs->exit = exit_kind::mode;
}
// An instruction of registers alone (the FPU's and VMX's arithmetic, moves of their status, the decrementer, icbi), run in place
// by the interpreter's own function, as h_msr_leave does but with the block going on after it: nothing fetched or decoded.
// Where it took an interrupt (its unit off: the kernel switches both lazily) or changed a mode chains are entered by (the
// rounding, FPSCR[NI], VSCR[NJ]), the rest of the block's charge comes back and the chain goes on from there. The cell holds
// the function and, in its top 16 bits, that charge; the extension the word and its address.
constexpr u64 EXEC_FN = 0xffff'ffff'ffffull;
inline u32 chain_modes(const core *cpu) { return (cpu->regs.fpscr & 7) | ((cpu->regs.vscr >> 16) & 1) << 3; }
PPC_CI_CC void h_exec(CI_ARGS) {
    const u64 entered = cpu->regs.pc, here = c[1].p.jump.next | key_of(cpu), next = cpu->next_address(here + 4);
    const u32 modes = chain_modes(cpu);
    cpu->cia = here;
    cpu->regs.pc = next;
    {
        const nearest_scope nearest;
        reinterpret_cast<exec_fn>(c->p.raw & EXEC_FN)(*cpu, c[1].p.jump.target);
    }
    if (cpu->regs.pc == next && chain_modes(cpu) == modes) [[likely]] {
        cpu->regs.pc = entered;
        CI_NEXT2;
    }
    rs->budget += static_cast<i64>(c->p.raw >> 48);
    rs->at = c;
    if (const auto on = engine::go_on(*cpu, rs, cpu->regs.pc == next ? exit_kind::mode : exit_kind::none); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::mode;
}
// A load or store of the FPU's or VMX's: with the unit off its unavailable interrupt, else the interpreter's (h_interp).
template<u64 UNIT, u32 VECTOR> PPC_CI_CC void h_unit_memory(CI_ARGS) {
    if ((cpu->regs.msr & UNIT) || rs->budget <= 0 || !engine::in_place()) CI_TAIL h_interp(PPC_CI_ORDER(cpu, c, rs, ap));
    const u64 here = c->p.exit.next | key_of(cpu);
    cpu->cia = here;
    cpu->regs.pc = cpu->next_address(here + 4);
    cpu->interrupt(VECTOR, here, 0);
    --rs->budget;
    rs->at = c;
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::none); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::mode;
}
PPC_CI_CC void h_mfhid(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->shared->hid[c->p.r.imm]; CI_NEXT; }
template<u64 core_shared::*F> PPC_CI_CC void h_mfspr_shared(CI_ARGS) { gpr(cpu, c->p.r.rd) = cpu->shared->*F; CI_NEXT; }
// sync (lwsync, ptesync), eieio: a host fence, as the interpreter's op_sync.
PPC_CI_CC void h_sync(CI_ARGS) {
    std::atomic_thread_fence(std::memory_order_seq_cst);
    CI_NEXT;
}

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
        const u64 bit = (cpu->regs.crf[c->p.bc.field] >> c->p.bc.bit_shift) & 1;
        return COND == COND_SET ? bit : bit ^ 1;
    }
}

// b: its link cell c[2]; bc: c[2] taken, c[3] not. KEY (a keyed block's): the entry PC's key put
// back into the return address, the next instruction's address and a relative target (an absolute
// one, AA, has none).
template<bool KEY> inline u64 key_here(const core *cpu) { return KEY ? key_of(cpu) : 0; }
template<bool KEY> inline u64 key_target(const cell *c, u64 key) { return KEY && !c->p.bc.absolute ? key : 0; }
template<bool LK, bool KEY> PPC_CI_CC void h_b(CI_ARGS) {
    const u64 key = key_here<KEY>(cpu);
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next | key;
    CI_DISPATCH_LINK(c[1].p.jump.target | key_target<KEY>(c, key), &c[2]);
}
template<bool SF, ctr_mode CTR, cond_mode COND, bool LK, bool KEY> PPC_CI_CC void h_bc(CI_ARGS) {
    const u64 key = key_here<KEY>(cpu);
    const u64 taken = ctr_ok<SF, CTR>(cpu) & cond_ok<COND>(cpu, c);
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next | key;
    CI_DISPATCH_LINK(taken ? c[1].p.jump.target | key_target<KEY>(c, key) : c[1].p.jump.next | key, &c[taken ? 2 : 3]);
}
template<bool SF, ctr_mode CTR, cond_mode COND, bool LK, bool KEY> PPC_CI_CC void h_bclr(CI_ARGS) {
    const u64 key = key_here<KEY>(cpu);
    const u64 target = SF ? cpu->regs.lr & ~3ull : zext32(cpu->regs.lr & ~3ull);
    const u64 taken = ctr_ok<SF, CTR>(cpu) & cond_ok<COND>(cpu, c);
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next | key;
    CI_DISPATCH(taken ? target : c[1].p.jump.next | key, SF);
}
template<bool SF, cond_mode COND, bool LK, bool KEY> PPC_CI_CC void h_bcctr(CI_ARGS) {
    const u64 key = key_here<KEY>(cpu);
    const u64 target = SF ? cpu->regs.ctr & ~3ull : zext32(cpu->regs.ctr & ~3ull);
    const u64 taken = cond_ok<COND>(cpu, c);
    if constexpr (LK) cpu->regs.lr = c[1].p.jump.next | key;
    CI_DISPATCH(taken ? target : c[1].p.jump.next | key, SF);
}

// hostcall: the machine's call from the block (run_host_call, as the x86 tiers' 0F FF), then on to
// the pc it set, as bclr goes on to LR (its upper word checked in 64-bit mode). Where the machine
// has no such call, the interpreter runs it (and stops). The call's cycles come off the budget, as
// the instructions it stands for would have. The extension cell: the word and its address.
template<bool SF> PPC_CI_CC void h_hostcall(CI_ARGS) {
    u64 cycles;
    if (!run_host_call(*cpu, c[1].p.jump.target, c[1].p.jump.next | key_of(cpu), cycles)) [[unlikely]] {
        rs->at = c;
        rs->exit = exit_kind::interp;
        return;
    }
    rs->budget -= static_cast<i64>(cycles); // the run loop counts it as run
    CI_DISPATCH(cpu->regs.pc, SF);
}

// ---- The miss record: what an empty slot holds ----

const cell miss_cell{&h_miss, {}};
// Its entry a lookup stub once the JIT's lookups enter 4 bytes in (engine::entry_of).
block::p_record miss_record{&miss_cell, &h_miss, {0, 0}};
const cell *guarded_miss() { return &miss_cell; }
// Native code stopped at a guard because its thread was asked to leave (jit::ask_leave), its registers the core's and nothing
// of the block at the pc run: its interrupts taken in place where that is all, else out for the loop's caller.
PPC_CI_CC void h_asked(PPC_CI_ORDER(cpu_at cpu, const cell *, run_state *rs, u8 *)) {
    engine::chain_fpcr_back(); // (a loop's guard may stop in VMX's MXCSR)
    if (rs->budget > 0 && cpu->mem.asked_in_place && cpu->mem.asked_in_place(cpu->mem.ctx, *cpu)) {
        if (const auto on = engine::go_on(*cpu, rs, exit_kind::event); on.p) CI_GO_ON(on);
        rs->exit = exit_kind::mode;
        return;
    }
    rs->exit = exit_kind::event;
}
// A trace stopped at its guard before the first instruction of a unit (on_guard; the registers are the core's, the pc its): the
// unit's unavailable interrupt. With the unit on (FPSCR[NI], VSCR[NJ]) the loop's guard case runs it.
template<u64 UNIT, u32 VECTOR> PPC_CI_CC void h_unit_off(PPC_CI_ORDER(cpu_at cpu, const cell *, run_state *rs, u8 *)) {
    engine::chain_fpcr_back(); // (VMX's traces run in an MXCSR of their own)
    rs->at = nullptr;
    if ((cpu->regs.msr & UNIT) || rs->budget <= 0) {
        rs->exit = exit_kind::guard;
        return;
    }
    const u64 here = cpu->regs.pc;
    cpu->cia = here;
    cpu->regs.pc = cpu->next_address(here + 4);
    cpu->interrupt(VECTOR, here, 0);
    --rs->budget;
    engine::note_unit_trap();
    if (const auto on = engine::go_on(*cpu, rs, exit_kind::none); on.p) CI_GO_ON(on);
    rs->exit = exit_kind::mode;
}
block::p_record go_pc64_record{&miss_cell, &h_go_pc64, {0, 0}}, go_ee_record{&miss_cell, &h_go_ee, {0, 0}},
    go_mode_record{&miss_cell, &h_go_mode, {0, 0}};

// ---- Choosing a handler: the instruction's table entry names it; its fields fill the cell ----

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

template<u32 SIZE, bool SIGN, bool REV, form F> handler pick_load(bool sf) {
    return sf ? &h_load<SIZE, SIGN, REV, F, true> : &h_load<SIZE, SIGN, REV, F, false>;
}
template<u32 SIZE, bool SIGN, bool REV> handler pick_load_form(form f, bool sf) {
    switch (f) {
        case F_D: return pick_load<SIZE, SIGN, REV, F_D>(sf);
        case F_D0: return pick_load<SIZE, SIGN, REV, F_D0>(sf);
        case F_X: return pick_load<SIZE, SIGN, REV, F_X>(sf);
        case F_X0: return pick_load<SIZE, SIGN, REV, F_X0>(sf);
        case F_DU: return pick_load<SIZE, SIGN, REV, F_DU>(sf);
        case F_XU: return pick_load<SIZE, SIGN, REV, F_XU>(sf);
    }
    return nullptr;
}
template<u32 SIZE, bool REV, form F> handler pick_store(bool sf) {
    return sf ? &h_store<SIZE, REV, F, true> : &h_store<SIZE, REV, F, false>;
}
template<u32 SIZE, bool REV> handler pick_store_form(form f, bool sf) {
    switch (f) {
        case F_D: return pick_store<SIZE, REV, F_D>(sf);
        case F_D0: return pick_store<SIZE, REV, F_D0>(sf);
        case F_X: return pick_store<SIZE, REV, F_X>(sf);
        case F_X0: return pick_store<SIZE, REV, F_X0>(sf);
        case F_DU: return pick_store<SIZE, REV, F_DU>(sf);
        case F_XU: return pick_store<SIZE, REV, F_XU>(sf);
    }
    return nullptr;
}

// A load or store by its table name: size, sign, byte order, form. Unknown names: false.
struct access_kind {
    u32 size{};
    bool sign{}, rev{}, store{}, ds{};
    char shape{}; // 'd' displacement, 'x' indexed
    bool update{};
};
bool access_of(op_id id, access_kind &k) {
    struct row { op_id id; u32 size; bool sign, rev, store, ds; char shape; bool update; };
    static constexpr row rows[] = {
        {op_id::lbz, 1, false, false, false, false, 'd', false}, {op_id::lbzu, 1, false, false, false, false, 'd', true},
        {op_id::lbzx, 1, false, false, false, false, 'x', false}, {op_id::lbzux, 1, false, false, false, false, 'x', true},
        {op_id::lhz, 2, false, false, false, false, 'd', false}, {op_id::lhzu, 2, false, false, false, false, 'd', true},
        {op_id::lhzx, 2, false, false, false, false, 'x', false}, {op_id::lhzux, 2, false, false, false, false, 'x', true},
        {op_id::lha, 2, true, false, false, false, 'd', false}, {op_id::lhau, 2, true, false, false, false, 'd', true},
        {op_id::lhax, 2, true, false, false, false, 'x', false}, {op_id::lhaux, 2, true, false, false, false, 'x', true},
        {op_id::lwz, 4, false, false, false, false, 'd', false}, {op_id::lwzu, 4, false, false, false, false, 'd', true},
        {op_id::lwzx, 4, false, false, false, false, 'x', false}, {op_id::lwzux, 4, false, false, false, false, 'x', true},
        {op_id::lwa, 4, true, false, false, true, 'd', false}, {op_id::lwax, 4, true, false, false, false, 'x', false},
        {op_id::lwaux, 4, true, false, false, false, 'x', true},
        {op_id::ld, 8, false, false, false, true, 'd', false}, {op_id::ldu, 8, false, false, false, true, 'd', true},
        {op_id::ldx, 8, false, false, false, false, 'x', false}, {op_id::ldux, 8, false, false, false, false, 'x', true},
        {op_id::lhbrx, 2, false, true, false, false, 'x', false}, {op_id::lwbrx, 4, false, true, false, false, 'x', false},
        {op_id::ldbrx, 8, false, true, false, false, 'x', false},
        {op_id::stb, 1, false, false, true, false, 'd', false}, {op_id::stbu, 1, false, false, true, false, 'd', true},
        {op_id::stbx, 1, false, false, true, false, 'x', false}, {op_id::stbux, 1, false, false, true, false, 'x', true},
        {op_id::sth, 2, false, false, true, false, 'd', false}, {op_id::sthu, 2, false, false, true, false, 'd', true},
        {op_id::sthx, 2, false, false, true, false, 'x', false}, {op_id::sthux, 2, false, false, true, false, 'x', true},
        {op_id::stw, 4, false, false, true, false, 'd', false}, {op_id::stwu, 4, false, false, true, false, 'd', true},
        {op_id::stwx, 4, false, false, true, false, 'x', false}, {op_id::stwux, 4, false, false, true, false, 'x', true},
        {op_id::std, 8, false, false, true, true, 'd', false}, {op_id::stdu, 8, false, false, true, true, 'd', true},
        {op_id::stdx, 8, false, false, true, false, 'x', false}, {op_id::stdux, 8, false, false, true, false, 'x', true},
        {op_id::sthbrx, 2, false, true, true, false, 'x', false}, {op_id::stwbrx, 4, false, true, true, false, 'x', false},
        {op_id::stdbrx, 8, false, true, true, false, 'x', false},
    };
    for (const row &r : rows)
        if (id == r.id) {
            k = {r.size, r.sign, r.rev, r.store, r.ds, r.shape, r.update};
            return true;
        }
    return false;
}

template<u32 SIZE, bool SIGN, bool REV> handler pick_io_load_form(form f, bool sf) {
#define IO_L(FF) (sf ? &h_io_load<SIZE, SIGN, REV, FF, true> : &h_io_load<SIZE, SIGN, REV, FF, false>)
    switch (f) {
        case F_D: return IO_L(F_D);
        case F_D0: return IO_L(F_D0);
        case F_X: return IO_L(F_X);
        case F_X0: return IO_L(F_X0);
        case F_DU: return IO_L(F_DU);
        case F_XU: return IO_L(F_XU);
    }
#undef IO_L
    return nullptr;
}
template<u32 SIZE, bool REV> handler pick_io_store_form(form f, bool sf) {
#define IO_S(FF) (sf ? &h_io_store<SIZE, REV, FF, true> : &h_io_store<SIZE, REV, FF, false>)
    switch (f) {
        case F_D: return IO_S(F_D);
        case F_D0: return IO_S(F_D0);
        case F_X: return IO_S(F_X);
        case F_X0: return IO_S(F_X0);
        case F_DU: return IO_S(F_DU);
        case F_XU: return IO_S(F_XU);
    }
#undef IO_S
    return nullptr;
}

// Picks among the RC and SF instantiations.
#define PICK_RC_SF(T, ...)                                                                                 \
    (rc ? (sf ? &T<__VA_ARGS__ __VA_OPT__(, ) true, true> : &T<__VA_ARGS__ __VA_OPT__(, ) true, false>)    \
        : (sf ? &T<__VA_ARGS__ __VA_OPT__(, ) false, true> : &T<__VA_ARGS__ __VA_OPT__(, ) false, false>))

struct built {
    cell first{}, extension{};
    bool uses_extension{}, terminator{}, charge_back{}; // charge_back: h_exec's, the charge of what follows it in the top of its raw
    // A static branch's link cells after the extension (b one, bc two): 0 linkable (its target in
    // the block's page), 1 never.
    u32 links{};
    u64 link_init[2]{};
};

template<bool SF, ctr_mode CTR, cond_mode COND, bool KEY>
handler pick_bc_key(u32 kind, bool lk) {
    if (kind == 0) return lk ? &h_bc<SF, CTR, COND, true, KEY> : &h_bc<SF, CTR, COND, false, KEY>;
    if (kind == 1) return lk ? &h_bclr<SF, CTR, COND, true, KEY> : &h_bclr<SF, CTR, COND, false, KEY>;
    if constexpr (CTR == CTR_NONE) return lk ? &h_bcctr<SF, COND, true, KEY> : &h_bcctr<SF, COND, false, KEY>;
    return nullptr;
}
// Keyed blocks are 64-bit mode's only (folds needs a 64-bit address).
template<bool SF, ctr_mode CTR, cond_mode COND>
handler pick_bc(u32 kind, bool lk, bool keyed) {
    if constexpr (SF)
        if (keyed) return pick_bc_key<SF, CTR, COND, true>(kind, lk);
    return pick_bc_key<SF, CTR, COND, false>(kind, lk);
}
template<bool SF> handler pick_bc_modes(u32 bo, u32 kind, bool lk, bool keyed) {
    const bool use_ctr = kind != 2 && !(bo & 4);
    const ctr_mode ctr = !use_ctr ? CTR_NONE : (bo & 2) ? CTR_Z : CTR_NZ;
    const cond_mode cond = (bo & 0x10) ? COND_ALWAYS : (bo & 8) ? COND_SET : COND_CLEAR;
#define PICK_COND(CTRV)                                                                                     \
    (cond == COND_ALWAYS ? pick_bc<SF, CTRV, COND_ALWAYS>(kind, lk, keyed)                                  \
                         : cond == COND_SET ? pick_bc<SF, CTRV, COND_SET>(kind, lk, keyed) : pick_bc<SF, CTRV, COND_CLEAR>(kind, lk, keyed))
    return ctr == CTR_NONE ? PICK_COND(CTR_NONE) : ctr == CTR_NZ ? PICK_COND(CTR_NZ) : PICK_COND(CTR_Z);
#undef PICK_COND
}

// The cell for op at cia, or false where this CI has none (the interpreter runs it).
// Whether an instruction can be an I/O cell: a plain integer load or store (access_of's), where the
// CI's fast accesses are on. Only these are demoted (engine::demote) or built as I/O cells: an I/O
// flag on anything else (an FP, VMX or cache instruction that reached a device, or another
// instruction now at that physical address) would have its extension slot taken from the next
// instruction's cell, whose operands build then overwrote with a refund (CoD2's script compile
// error, 2026-12-06).
bool io_capable(u32 op) {
    const op_entry *e = decode(op);
    access_kind k;
    return e && fault_map::available && access_of(e->id, k);
}

bool specialise(u32 op, u64 cia, bool sf, built &out, bool io = false, bool keyed = false) {
    const op_entry *e = decode(op);
    if (!e) return false;
    const std::string_view name = e->name;
    const op_id id = e->id;
    cell &c = out.first;
    const bool rc = f_rc(op);
    const auto r3 = [&](u32 rd, u32 ra, u32 rb) {
        c.p.r.rd = static_cast<u8>(rd);
        c.p.r.ra = static_cast<u8>(ra);
        c.p.r.rb = static_cast<u8>(rb);
    };
    const auto next_address = [&](u64 ea) { return sf ? ea : (ea & 0xffffffffull); };

    if (id == op_id::hostcall) {
        c.fn = sf ? &h_hostcall<true> : &h_hostcall<false>;
        out.extension.p.jump.target = op;
        out.extension.p.jump.next = static_cast<u32>(cia);
        out.uses_extension = true;
        out.terminator = true;
        return true;
    }
    if (id == op_id::addi || id == op_id::addis) {
        r3(f_rd(op), f_ra(op), 0);
        c.p.r.imm = id == op_id::addi ? f_simm(op) : static_cast<i32>(static_cast<u32>(f_simm(op)) << 16);
        if (id == op_id::addis && static_cast<i64>(static_cast<i32>(c.p.r.imm)) != static_cast<i64>(f_simm(op)) * 65536)
            return false; // the shifted immediate does not fit 32 bits signed (it always does: -2^31..2^31-2^16)
        c.fn = f_ra(op) ? &h_addi<false> : &h_addi<true>;
        return true;
    }
    if (id == op_id::mulli) {
        r3(f_rd(op), f_ra(op), 0);
        c.p.r.imm = f_simm(op);
        c.fn = &h_mulli;
        return true;
    }
    if (id == op_id::subfic) {
        r3(f_rd(op), f_ra(op), 0);
        c.p.r.imm = f_simm(op);
        c.fn = sf ? &h_subfic<true> : &h_subfic<false>;
        return true;
    }
    if (id == op_id::ori || id == op_id::oris || id == op_id::xori || id == op_id::xoris || id == op_id::andi_rc || id == op_id::andis_rc) {
        r3(f_rd(op), f_ra(op), 0);
        const bool shifted = name.back() == 's' || id == op_id::andis_rc;
        c.p.r.imm = static_cast<i32>(shifted ? f_uimm(op) << 16 : f_uimm(op));
        if (name[0] == 'o') c.fn = &h_logic_imm<op_or, false, false>;
        else if (name[0] == 'x') c.fn = &h_logic_imm<op_xor, false, false>;
        else c.fn = sf ? &h_logic_imm<op_and, true, true> : &h_logic_imm<op_and, true, false>;
        return true;
    }
    {
        handler h = nullptr;
        if (id == op_id::and_) h = PICK_RC_SF(h_logic, op_and);
        else if (id == op_id::andc) h = PICK_RC_SF(h_logic, op_andc);
        else if (id == op_id::or_) h = PICK_RC_SF(h_logic, op_or);
        else if (id == op_id::orc) h = PICK_RC_SF(h_logic, op_orc);
        else if (id == op_id::xor_) h = PICK_RC_SF(h_logic, op_xor);
        else if (id == op_id::nand) h = PICK_RC_SF(h_logic, op_nand);
        else if (id == op_id::nor) h = PICK_RC_SF(h_logic, op_nor);
        else if (id == op_id::eqv) h = PICK_RC_SF(h_logic, op_eqv);
        else if (id == op_id::slw) h = PICK_RC_SF(h_logic, op_slw);
        else if (id == op_id::srw) h = PICK_RC_SF(h_logic, op_srw);
        else if (id == op_id::sld) h = PICK_RC_SF(h_logic, op_sld);
        else if (id == op_id::srd) h = PICK_RC_SF(h_logic, op_srd);
        if (h) {
            r3(f_rd(op), f_ra(op), f_rb(op));
            c.fn = h;
            return true;
        }
        if (id == op_id::extsb) h = PICK_RC_SF(h_logic1, op_extsb);
        else if (id == op_id::extsh) h = PICK_RC_SF(h_logic1, op_extsh);
        else if (id == op_id::extsw) h = PICK_RC_SF(h_logic1, op_extsw);
        else if (id == op_id::cntlzw) h = PICK_RC_SF(h_logic1, op_cntlzw);
        else if (id == op_id::cntlzd) h = PICK_RC_SF(h_logic1, op_cntlzd);
        if (h) {
            r3(f_rd(op), f_ra(op), 0);
            c.fn = h;
            return true;
        }
        // XO forms, only without OE (OE sets OV and SO: the interpreter's).
        if (!f_oe(op)) {
            if (id == op_id::add) h = PICK_RC_SF(h_xo, op_add);
            else if (id == op_id::subf) h = PICK_RC_SF(h_xo, op_subf);
            else if (id == op_id::mullw) h = PICK_RC_SF(h_xo, op_mullw);
            else if (id == op_id::mulld) h = PICK_RC_SF(h_xo, op_mulld);
            else if (id == op_id::neg) h = PICK_RC_SF(h_neg);
        }
        if (id == op_id::mulhdu) h = PICK_RC_SF(h_xo, op_mulhdu);
        if (h) {
            r3(f_rd(op), f_ra(op), f_rb(op));
            c.fn = h;
            return true;
        }
    }
    if (id == op_id::srawi) {
        r3(f_rd(op), f_ra(op), (op >> 11) & 31);
        c.fn = PICK_RC_SF(h_srawi);
        return true;
    }
    if (id == op_id::rlwinm || id == op_id::rlwnm || id == op_id::rlwimi) {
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
        c.fn = id == op_id::rlwinm ? PICK_ROT(h_rlwinm) : id == op_id::rlwnm ? PICK_ROT(h_rlwnm) : PICK_ROT(h_rlwimi);
#undef PICK_ROT
        return true;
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
    if (id == op_id::cmpi || id == op_id::cmpli || id == op_id::cmp || id == op_id::cmpl) {
        const bool l = (op >> 21) & 1;
        r3(0, f_ra(op), f_rb(op));
        c.p.r.crf = static_cast<u8>(f_crf(op));
        if (id == op_id::cmpi) c.p.r.imm = f_simm(op), c.fn = l ? &h_cmp<true, true> : &h_cmp<false, true>;
        else if (id == op_id::cmp) c.fn = l ? &h_cmp<true, false> : &h_cmp<false, false>;
        else if (id == op_id::cmpli) c.p.r.imm = static_cast<i32>(f_uimm(op)), c.fn = l ? &h_cmpl<true, true> : &h_cmpl<false, true>;
        else c.fn = l ? &h_cmpl<true, false> : &h_cmpl<false, false>;
        return true;
    }
    const u32 spr = ((op >> 16) & 31) | (((op >> 11) & 31) << 5);
    if (id == op_id::mftb && (spr == 268 || spr == 269)) {
        r3(f_rd(op), 0, 0);
        c.fn = spr == 269 ? &h_mftb<true> : &h_mftb<false>;
        return true;
    }
    if ((id == op_id::mfspr || id == op_id::mtspr) && (spr == 8 || spr == 9)) {
        r3(f_rd(op), 0, 0);
        c.fn = id == op_id::mfspr ? (spr == 8 ? &h_mflr : &h_mfctr) : (spr == 8 ? &h_mtlr : &h_mtctr);
        return true;
    }
    if (id == op_id::mfcr) {
        r3(f_rd(op), 0, 0);
        c.fn = &h_mfcr;
        return true;
    }
    if (id == op_id::mtcrf) {
        r3(f_rd(op), 0, 0);
        const u32 fxm = (op >> 12) & 0xff;
        u32 mask = 0;
        for (u32 f = 0; f < 8; ++f)
            if (fxm & (0x80u >> f)) mask |= 0xf0000000u >> (f * 4);
        c.p.r.imm = static_cast<i32>(mask);
        c.fn = &h_mtcrf;
        return true;
    }
    if (id == op_id::sync || id == op_id::eieio) {
        c.fn = &h_sync;
        return true;
    }
    {
        handler h = nullptr;
        switch (id) {
            case op_id::crand: h = &h_cr_logical<cr_op::and_>; break;
            case op_id::crandc: h = &h_cr_logical<cr_op::andc>; break;
            case op_id::cror: h = &h_cr_logical<cr_op::or_>; break;
            case op_id::crorc: h = &h_cr_logical<cr_op::orc>; break;
            case op_id::crxor: h = &h_cr_logical<cr_op::xor_>; break;
            case op_id::crnand: h = &h_cr_logical<cr_op::nand>; break;
            case op_id::crnor: h = &h_cr_logical<cr_op::nor>; break;
            case op_id::creqv: h = &h_cr_logical<cr_op::eqv>; break;
            default: break;
        }
        if (h) {
            r3(f_rd(op), f_ra(op), f_rb(op));
            c.fn = h;
            return true;
        }
    }
    if (id == op_id::mcrf) {
        r3((op >> 23) & 7, (op >> 18) & 7, 0);
        c.fn = &h_mcrf;
        return true;
    }
    if (id == op_id::dcbt || id == op_id::dcbtst || id == op_id::dcbf || id == op_id::dcbst) {
        report_unmodelled("ppc instruction run as a no-op (no caches are modelled)", e->name);
        c.fn = &h_no_cache;
        return true;
    }
    if (id == op_id::rfid || id == op_id::hrfid || id == op_id::mtmsr || id == op_id::mtmsrd || (id == op_id::sc && ((op >> 5) & 0x7f) <= 1)) {
        c.fn = &h_msr_leave;
        c.p.raw = reinterpret_cast<u64>(e->exec);
        out.extension.p.jump.target = op;
        out.extension.p.jump.next = static_cast<u32>(cia);
        out.uses_extension = true;
        out.terminator = true;
        return true;
    }
    if (id == op_id::dcbz && fault_map::available) {
        const bool zero = f_ra(op) == 0, line = (op >> 21) & 1;
        r3(0, f_ra(op), f_rb(op));
        c.p.r.imm = 0;
        c.fn = line ? (zero ? (sf ? &h_dcbz<128, F_X0, true> : &h_dcbz<128, F_X0, false>) : (sf ? &h_dcbz<128, F_X, true> : &h_dcbz<128, F_X, false>))
                    : (zero ? (sf ? &h_dcbz<32, F_X0, true> : &h_dcbz<32, F_X0, false>) : (sf ? &h_dcbz<32, F_X, true> : &h_dcbz<32, F_X, false>));
        return true;
    }
    if (id == op_id::mfspr || id == op_id::mtspr) {
        // Storage SPRs (core::read_spr, write_spr), TLB_Index (947), whose write selects an entry to
        // read (h_mttlb_index), and TLB_VPN (948), whose write commits it (h_mttlb_vpn, the block's
        // end: mappings may change under it). Not: those reported (946, 950, 951, HIDs, LPCR...),
        // DEC, XER.
        const bool write = id == op_id::mtspr;
        handler h = nullptr;
        i32 index = 0;
        switch (spr) {
            case 18: h = write ? &h_mtspr_own<&regs_t::dsisr> : &h_mfspr_own<&regs_t::dsisr>; break;
            case 19: h = write ? &h_mtspr_own<&regs_t::dar> : &h_mfspr_own<&regs_t::dar>; break;
            case 26: h = write ? &h_mtspr_own<&regs_t::srr0> : &h_mfspr_own<&regs_t::srr0>; break;
            case 27: h = write ? &h_mtspr_own<&regs_t::srr1> : &h_mfspr_own<&regs_t::srr1>; break;
            case 314: h = write ? &h_mtspr_own<&regs_t::hsrr0> : &h_mfspr_own<&regs_t::hsrr0>; break;
            case 315: h = write ? &h_mtspr_own<&regs_t::hsrr1> : &h_mfspr_own<&regs_t::hsrr1>; break;
            case 272: case 273: case 274: case 275: index = static_cast<i32>(spr - 272), h = write ? &h_mtsprg : &h_mfsprg; break;
            case 304: case 305: index = static_cast<i32>(spr - 304), h = write ? &h_mthsprg : &h_mfhsprg; break;
            case 946: case 947: case 948: case 949: case 950: case 951:
                index = static_cast<i32>(spr - 946);
                h = !write ? &h_mftlba : spr == 949 ? &h_mttlba : spr == 947 ? &h_mttlb_index : nullptr;
                if (write && spr == 948) {
                    r3(f_rd(op), 0, 0);
                    c.fn = &h_mttlb_vpn;
                    out.extension.p.exit.next = static_cast<u32>(next_address(cia + 4));
                    out.uses_extension = true;
                    out.terminator = true;
                    return true;
                }
                break;
            case 1008: case 1009: case 1012: case 1017:
                index = spr == 1008 ? 0 : spr == 1009 ? 1 : spr == 1012 ? 4 : 6;
                h = write ? nullptr : &h_mfhid;
                break;
            case 318: h = write ? nullptr : &h_mfspr_shared<&core_shared::lpcr>; break;
            case 319: h = write ? nullptr : &h_mfspr_shared<&core_shared::lpidr>; break;
            case 921: h = write ? nullptr : &h_mfspr_shared<&core_shared::tscr>; break;
            case 922: h = write ? nullptr : &h_mfspr_shared<&core_shared::ttr>; break;
            default: break;
        }
        if (h) {
            r3(f_rd(op), 0, 0);
            c.p.r.imm = index;
            c.fn = h;
            return true;
        }
    }
    if (access_kind k; fault_map::available && access_of(id, k)) {
        // The interpreter's forms exactly: the update forms add to rA itself (no rA|0), and write
        // rA after rD.
        const bool zero = !k.update && f_ra(op) == 0;
        const form f = k.shape == 'd' ? (k.update ? F_DU : zero ? F_D0 : F_D) : (k.update ? F_XU : zero ? F_X0 : F_X);
        r3(f_rd(op), f_ra(op), f_rb(op));
        c.p.r.imm = k.ds ? static_cast<i16>(op & 0xfffc) : f_simm(op);
        handler h = nullptr;
        if (io) {
            // The extension cell (its address and refund) is filled in by build.
            out.uses_extension = true;
            if (!k.store) {
                if (k.size == 1) h = pick_io_load_form<1, false, false>(f, sf);
                else if (k.size == 2) h = k.rev ? pick_io_load_form<2, false, true>(f, sf)
                                       : k.sign ? pick_io_load_form<2, true, false>(f, sf) : pick_io_load_form<2, false, false>(f, sf);
                else if (k.size == 4) h = k.rev ? pick_io_load_form<4, false, true>(f, sf)
                                       : k.sign ? pick_io_load_form<4, true, false>(f, sf) : pick_io_load_form<4, false, false>(f, sf);
                else h = k.rev ? pick_io_load_form<8, false, true>(f, sf) : pick_io_load_form<8, false, false>(f, sf);
            } else {
                if (k.size == 1) h = pick_io_store_form<1, false>(f, sf);
                else if (k.size == 2) h = k.rev ? pick_io_store_form<2, true>(f, sf) : pick_io_store_form<2, false>(f, sf);
                else if (k.size == 4) h = k.rev ? pick_io_store_form<4, true>(f, sf) : pick_io_store_form<4, false>(f, sf);
                else h = k.rev ? pick_io_store_form<8, true>(f, sf) : pick_io_store_form<8, false>(f, sf);
            }
            c.fn = h;
            return h != nullptr;
        }
        if (!k.store) {
            if (k.size == 1) h = pick_load_form<1, false, false>(f, sf);
            else if (k.size == 2) h = k.rev ? pick_load_form<2, false, true>(f, sf)
                                   : k.sign ? pick_load_form<2, true, false>(f, sf) : pick_load_form<2, false, false>(f, sf);
            else if (k.size == 4) h = k.rev ? pick_load_form<4, false, true>(f, sf)
                                   : k.sign ? pick_load_form<4, true, false>(f, sf) : pick_load_form<4, false, false>(f, sf);
            else h = k.rev ? pick_load_form<8, false, true>(f, sf) : pick_load_form<8, false, false>(f, sf);
        } else {
            if (k.size == 1) h = pick_store_form<1, false>(f, sf);
            else if (k.size == 2) h = k.rev ? pick_store_form<2, true>(f, sf) : pick_store_form<2, false>(f, sf);
            else if (k.size == 4) h = k.rev ? pick_store_form<4, true>(f, sf) : pick_store_form<4, false>(f, sf);
            else h = k.rev ? pick_store_form<8, true>(f, sf) : pick_store_form<8, false>(f, sf);
        }
        c.fn = h;
        return h != nullptr;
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
        if ((next >> 32) || (target >> 32)) return false;
        out.extension.p.jump.target = static_cast<u32>(target);
        out.extension.p.jump.next = static_cast<u32>(next);
        out.uses_extension = out.terminator = true;
        // Rule 7: a static branch's link cells; a target in this instruction's own page links (the
        // same physical page, so the same block in every context, dropped with this one).
        static const bool no_links = test_env("XBOX360_CI_NO_LINKS") != nullptr;
        const auto link_init = [&](u64 to) { return !no_links && (to >> 12) == (cia >> 12) ? 0ull : 1ull; };
        out.link_init[0] = link_init(target);
        out.link_init[1] = link_init(next);
        c.p.bc.absolute = aa;
        if (id == op_id::b) {
            c.fn = keyed ? (lk ? &h_b<true, true> : &h_b<false, true>) : (lk ? &h_b<true, false> : &h_b<false, false>);
            out.links = 1;
            return true;
        }
        if (id == op_id::bc) out.links = 2;
        const u32 bo = (op >> 21) & 31, bi = (op >> 16) & 31;
        c.p.bc.field = static_cast<u8>(bi >> 2);
        c.p.bc.bit_shift = static_cast<u8>(3 - (bi & 3));
        const u32 kind = id == op_id::bc ? 0 : id == op_id::bclr ? 1 : 2;
        // bcctr that decrements CTR is an invalid form: the interpreter's.
        if (kind == 2 && !(bo & 4)) return false;
        c.fn = sf ? pick_bc_modes<true>(bo, kind, lk, keyed) : pick_bc_modes<false>(bo, kind, lk, false);
        return c.fn != nullptr;
    }
    const bool place = engine::in_place();
    // XBOX360_EXEC_CELLS=1 (a test switch): the register-only instructions below get their cell where chains do not go on in
    // place too; it continues the block (CI_NEXT2) unless the instruction changed the PC or a mode chains are entered by, and
    // only then needs going on in place (without it, the chain leaves there). With going on in place off on macOS they are
    // exits each (Mass Effect's icbi and tlbiel, Red Dead's FP and VMX). Off by default for now: it opens the same timing race
    // as going on in place and faults at the site (Skyrim stood still 1 of 6, Tomb Raider 1 of 4 at frame 2,775, 2026-12-24).
    static const bool exec_cells = test_env("XBOX360_EXEC_CELLS") && test_env("XBOX360_EXEC_CELLS")[0] == '1';
    if (!place && !exec_cells) return false;
    const auto whole = [&](handler h) {
        c.fn = h;
        c.p.raw = reinterpret_cast<u64>(e->exec);
        out.extension.p.jump.target = op;
        out.extension.p.jump.next = static_cast<u32>(cia);
        out.uses_extension = true;
    };
    const u32 primary = op >> 26;
    const bool memory = name.starts_with("lv") || name.starts_with("stv") || name.starts_with("lf") || name.starts_with("stf");
    if ((!memory && (primary == 4 || primary == 5 || primary == 6 || primary == 59 || primary == 63)) || id == op_id::icbi ||
        ((id == op_id::mtspr || id == op_id::mfspr) && spr == 22)) {
        whole(&h_exec);
        out.charge_back = true;
        return true;
    }
    if (!place) return false;
    // Those that change translations: the chain goes on from the next instruction as after a change of mode.
    if (id == op_id::tlbiel || id == op_id::tlbie || id == op_id::slbie || id == op_id::slbia || id == op_id::slbmte) {
        whole(&h_msr_leave);
        out.terminator = true;
        return true;
    }
    return false;
}
// The unit a load or store of the FPU's or VMX's needs, for its interpreter cell.
handler interp_cell(u32 op) {
    const op_entry *e = decode(op);
    const std::string_view name = e ? e->name : "";
    if (name.starts_with("lf") || name.starts_with("stf")) return &h_unit_memory<MSR_FP, VEC_FP_UNAVAILABLE>;
    if (name.starts_with("lv") || name.starts_with("stv")) return &h_unit_memory<MSR_VEC, VEC_VMX_UNAVAILABLE>;
    return &h_interp;
}

inline u32 load_be32(const u8 *p) {
    u32 v;
    std::memcpy(&v, p, 4);
    return std::byteswap(v);
}

static u64 steady_ns() { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count()); }
// A compile's host time, added to engine::compile_ns when it ends. By the processor's own counter: the steady clock leaves the
// VM for the host on every read (Apple's: two a build, ~5,700 a second in Mirror's Edge, most of the VM's exits there besides
// throws' unwinding; in a WHP guest 5 us a read, two for a build of 3).
struct compile_timer {
    std::atomic<u64> &into;
    const u64 from = emu_rdtsc();
    ~compile_timer() { into.fetch_add(static_cast<u64>(static_cast<double>(emu_rdtsc() - from) * ns_a_tick()), std::memory_order_relaxed); }
    static double ns_a_tick() {
        static const double ns = 1e9 / static_cast<double>(std::max<u64>(emu_rdtsc_hz(), 1));
        return ns;
    }
};

} // namespace

void *engine::miss_p() { return &miss_record.p[0]; }
void *engine::go_pc64_p() { return &go_pc64_record.p[0]; }
void *engine::go_ee_p() { return &go_ee_record.p[0]; }
void *engine::go_mode_p() { return &go_mode_record.p[0]; }

// A P's entry for a handler: as it is, or, where native code's lookups enter 4 bytes in with the
// cycle count live (jit::lookups_past_reset), its lookup stub (made once a handler).
void *engine::entry_of(void *fn) {
    if (!jit || !jit::lookups_past_reset()) return fn;
    static const u32 count_at = [] {
        static run_state probe;
        return static_cast<u32>(reinterpret_cast<const u8 *>(&probe.count) - reinterpret_cast<const u8 *>(&probe));
    }();
    if (miss_record.entry == &h_miss)
        miss_record.entry = reinterpret_cast<handler>(jit::lookup_stub(reinterpret_cast<void *>(&h_miss), count_at));
    return jit::lookup_stub(fn, count_at);
}

// XBOX360_CI_WATCH=lo,hi (hex): blocks built there and their HOT exits printed (at most 200 lines).
static bool ci_watched(u64 ea) {
    static const std::pair<u64, u64> range = [] {
        const char *v = test_env("XBOX360_CI_WATCH");
        if (!v || !*v) return std::pair<u64, u64>{1, 0};
        char *end = nullptr;
        const u64 a = std::strtoull(v, &end, 16);
        return std::pair<u64, u64>{a, end && *end == ',' ? std::strtoull(end + 1, nullptr, 16) : a + 4};
    }();
    // XBOX360_CI_WATCH_SKIP=n: the first n watched events passed over (a later part of the run).
    static const long long skip = test_env("XBOX360_CI_WATCH_SKIP") ? std::atoll(test_env("XBOX360_CI_WATCH_SKIP")) : 0;
    static std::atomic<long long> said{0};
    const u64 low = ea & 0xffffffffull;
    if (low < range.first || low >= range.second) return false;
    const long long n = said.fetch_add(1, std::memory_order_relaxed);
    return n >= skip && n < skip + 200;
}

// XBOX360_CI_WATCH_JOB=address (hex): that block's compile jobs, what each returned and what adopt did.
static bool job_watched(u64 ea) {
    static const u64 at = test_env("XBOX360_CI_WATCH_JOB") ? std::strtoull(test_env("XBOX360_CI_WATCH_JOB"), nullptr, 16) : ~0ull;
    return (ea & 0xffffffffull) == (at & 0xffffffffull);
}

block *engine::build(core &c, u64 ea, u32 physical, bool sf) {
    const compile_timer timed{compile_ns};
    const compile_timer first_run_timed{build_ns};
    const u8 *ram = m.ram(m.opaque);
    if (!ram) return nullptr;
    note_built(physical >> 12);
    // Real mode in 64-bit mode: a keyed block, built at the key-folded address (its low word: the
    // caller's PC folds, or is below 4 GB), its branches and exits carrying the entry PC's key.
    const bool keyed = sf && !(c.regs.msr & MSR_IR) && m.fold_keys;
    if (keyed) ea &= 0xffffffffull;
    // (Under the engine's lock: kept from one block to the next.)
    auto &[cells, words, cell_instruction, io_extensions, charged_back, io_flags] = building;
    cells.clear(), words.clear(), cell_instruction.clear(), io_extensions.clear(), charged_back.clear(), io_flags.clear();
    cells.push_back({&h_entry, {}});
    cell_instruction.push_back(0);
    if (verify || (keyed && key_stats)) cells.push_back({}), cell_instruction.push_back(0);
    u32 n = 0;
    u64 at = ea;
    bool ended = false, interp_end = false;
    // A block stays inside its 4 KB page.
    while (!ended) {
        const u32 offset = static_cast<u32>(at - ea);
        if (((physical + offset) & 0xfff) == 0 && offset) {
            cell exit{&h_fallthrough, {}};
            exit.p.exit.next = static_cast<u32>(at);
            cells.push_back(exit);
            cell_instruction.push_back(static_cast<u16>(n));
            break;
        }
        const u32 op = load_be32(ram + physical + offset);
        built b;
        const bool flagged = io_page(physical + offset) && io_instructions.contains(physical + offset), io = flagged && io_capable(op);
        if (flagged && !io) {
            // XBOX360_DEMOTE_TRACE=1: a flag left on an instruction that cannot be an I/O cell.
            static const bool trace = test_env("XBOX360_DEMOTE_TRACE") != nullptr;
            static std::unordered_set<u32> said;
            if (trace && said.insert(physical + offset).second) {
                const op_entry *e = decode(op);
                std::fprintf(stderr, "[demote] flag on %08x ignored: %08x %s at %08llx\n", physical + offset, op, e ? e->name : "?",
                             static_cast<unsigned long long>(at));
            }
        }
        if ((io && !(m.io_read && m.io_write)) || !specialise(op, at, sf, b, io, keyed)) {
            cell exit{io ? &h_interp : interp_cell(op), {}};
            exit.p.exit.next = static_cast<u32>(at);
            cells.push_back(exit);
            cell_instruction.push_back(static_cast<u16>(n));
            ++stats.interp_cells;
            interp_end = true;
            break;
        }
        words.push_back(op);
        io_flags.push_back(io);
        cells.push_back(b.first);
        cell_instruction.push_back(static_cast<u16>(n));
        if (io) {
            b.extension.p.exit.next = static_cast<u32>(at);
            b.extension.p.exit.refund = n; // for now the index: build turns it into the refund
            io_extensions.push_back(cells.size());
            ++stats.io_cells;
        }
        if (b.charge_back) charged_back.emplace_back(cells.size() - 1, n);
        if (b.uses_extension) cells.push_back(b.extension), cell_instruction.push_back(static_cast<u16>(n));
        for (u32 k = 0; k < b.links; ++k) {
            cell l{};
            l.p.raw = b.link_init[k];
            cells.push_back(l);
            cell_instruction.push_back(static_cast<u16>(n));
        }
        ++n;
        ended = b.terminator;
        at += 4;
        if (!sf) at &= 0xffffffffull;
        if (at >> 32) {
            cell exit{&h_interp, {}};
            exit.p.exit.next = 0;
            // Unreachable: a block starts below 4 GB and stops at its page's end.
            cells.push_back(exit);
            cell_instruction.push_back(static_cast<u16>(n));
            break;
        }
    }
    (void)c;
    // The JIT's input: the CI's words, and where the CI stopped at an instruction it leaves to the
    // interpreter, the words after it up to the page's end or a branch (the JIT emits what it can of
    // them: X360_PPC_JIT_DESIGN.md section 1).
    std::vector<u32> jit_words(words.begin(), words.end());
    std::vector<bool> jit_io(io_flags.begin(), io_flags.end());
    if (jit && interp_end) {
        for (u32 k = 0; k < 128; ++k) {
            const u32 offset = static_cast<u32>(at - ea);
            if (k && ((physical + offset) & 0xfff) == 0) break;
            const u32 op = load_be32(ram + physical + offset);
            jit_words.push_back(op);
            jit_io.push_back(io_page(physical + offset) && io_instructions.contains(physical + offset) && io_capable(op));
            const u32 primary = op >> 26;
            if (primary == 18 || primary == 16 || (primary == 19 && (((op >> 1) & 0x3ff) == 16 || ((op >> 1) & 0x3ff) == 528)))
                break;
            at += 4;
            if (!sf) at &= 0xffffffffull;
            if (at >> 32) break;
        }
    }
    if (ci_watched(ea))
        std::fprintf(stderr, "[ci-watch] built %08llx: %u instructions in cells, %zu words for the JIT, %s, first cell %s\n",
                     static_cast<unsigned long long>(ea), n, jit_words.size(), interp_end ? "ends at an interpreter cell" : "ends by itself",
                     cells.size() > 1 && cells[1].fn == &h_interp ? "interp" : "other");
    auto b = std::make_unique<block>();
    b->ea = ea;
    b->physical = physical;
    b->n = n;
    b->sf = sf;
    b->words.assign(words.begin(), words.end());
    b->io.assign(io_flags.begin(), io_flags.end());
    b->jit_words = std::move(jit_words);
    b->jit_io = std::move(jit_io);
    b->cells = std::make_unique<cell[]>(cells.size());
    b->cell_count = cells.size();
    b->cell_instruction.assign(cell_instruction.begin(), cell_instruction.end());
    std::memcpy(static_cast<void *>(b->cells.get()), cells.data(), cells.size() * sizeof(cell));
    b->cells[0].p.entry.n = n;
    // Free running, the machine's idle loop (machine::charged) charged 256 times over: a chunk
    // spinning there ends after a dozen rounds, not FREE_CHUNK instructions of the CI's, and its
    // turn parks the thread. Each chunk still runs a round, so a loop about to leave does.
    if (charged(ea) && io_extensions.empty()) b->cells[0].p.entry.n = n * 256;
    for (const auto &[at_cell, place] : charged_back) b->cells[at_cell].p.raw |= static_cast<u64>(n - place - 1) << 48;
    // An I/O cell's refund: the instructions from it to the block's end, counted at its entry.
    for (size_t at_cell : io_extensions) b->cells[at_cell].p.exit.refund = n - b->cells[at_cell].p.exit.refund;
    if (verify) {
        b->cells[0].fn = &h_entry_verify;
        b->cells[1].p.raw = reinterpret_cast<u64>(b.get());
    } else if (keyed && key_stats) b->cells[0].fn = &h_entry_key;
    else if (jit && (!jit_sync || jit_sync_hot) && (!keyed || keyed_native(b->ea))) b->cells[0].fn = &h_entry_hot;
    // A keyed block stays the CI's where the tier does not carry keys.
    b->keyed = keyed;
    b->native_tried = keyed && !keyed_native(b->ea);
    stats.keyed_blocks += keyed;
    b->serial = next_serial++;
    b->rec.cells = b->cells.get();
    b->rec.entry = reinterpret_cast<handler>(entry_of(reinterpret_cast<void *>(b->cells[0].fn)));
    b->rec.p[0] = jit::code_tag(physical, sf);
    ++stats.blocks_built;
    stats.cells_built += cells.size();
    block *raw = b.get();
    const u64 store_key = (static_cast<u64>(static_cast<u32>(ea)) << 32) | physical | (sf ? 1ull << 31 : 0);
    by_page[physical >> 12].push_back(raw);
    by_cells[reinterpret_cast<uintptr_t>(raw->cells.get())] = raw;
    blocks[store_key] = std::move(b);
    return raw;
}

// A block that does not fit the slice: the interpreter finishes the slice exactly. Free running,
// where counts need not be exact, the slice just ends there (the block's pc stored, nothing of it
// run): the interpreter, a tenth of the CI's speed, ran ~2M instructions a second of the idle
// loop's otherwise, whose block charges 256 times its count.
void engine::finish_slice(core &c, run_state &rs) {
    if (free_running) {
        rs.budget = 0;
        return;
    }
    // Spent past zero (a host call's cycles come off unchecked): nothing left to run. As a count it would be ~2^64.
    if (rs.budget <= 0) return;
    const u64 n = c.run(static_cast<u64>(rs.budget));
    tls.hot.interpreted += n;
    rs.budget -= static_cast<i64>(n);
}

// XBOX360_FAULT_VERIFY=1 (a test switch): a native access the guest's translation refuses leaves for the interpreter as
// before faults were taken at the site, and its run of the instruction is checked against what the site would have
// raised: a storage interrupt at that instruction, DAR the native access's address (=12: every register, against the site's
// own delivery, with XBOX360_FAULT_DIRECT=1). What differs is printed.
static bool fault_verify() {
    static const bool on = test_env("XBOX360_FAULT_VERIFY") && test_env("XBOX360_FAULT_VERIFY")[0] == '1';
    return on;
}
static thread_local struct { u64 pc; u64 ea; u32 word; bool write, armed, delivered; } fault_check{};
static thread_local regs_t fault_direct_regs{}; // what the site's delivery left (XBOX360_FAULT_VERIFY=12)
static std::atomic<u64> fault_regs_differ{};
static std::atomic<u64> fault_checks{}, fault_none{}, fault_dar{};

u64 engine::step(core &c, run_state &rs) {
    if (profile) c.profile_pc = static_cast<u32>(c.regs.pc);
    const bool checking = fault_check.armed && fault_check.pc == c.regs.pc;
    fault_check.armed = false;
    const u64 n = c.run(1);
    rs.budget -= static_cast<i64>(n);
    tls.hot.interpreted += n;
    if (checking) {
        const u64 k = fault_checks.fetch_add(1, std::memory_order_relaxed);
        const bool storage = (c.regs.pc & 0xffff) == 0x300 || (c.regs.pc & 0xffff) == 0x380;
        const bool taken = storage && c.regs.srr0 == fault_check.pc;
        if (!taken) {
            const u64 m = fault_none.fetch_add(1, std::memory_order_relaxed);
            if (m < 40 || (m & (m - 1)) == 0)
                std::fprintf(stderr, "[fault-verify] %llu: native %s of %08llx at %llx (word %08x): the interpreter took no storage "
                                     "interrupt (pc now %llx, msr %llx, %llu of %llu checked)\n",
                             static_cast<unsigned long long>(m + 1), fault_check.write ? "write" : "read",
                             static_cast<unsigned long long>(fault_check.ea), static_cast<unsigned long long>(fault_check.pc), fault_check.word,
                             static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.msr),
                             static_cast<unsigned long long>(m + 1), static_cast<unsigned long long>(k + 1));
        } else if (fault_check.delivered) {
            // Field by field against the site's delivery.
            const regs_t &d = fault_direct_regs, &r = c.regs;
            char what[512]{};
            size_t at = 0;
            const auto note = [&](const char *name, u64 a, u64 b) {
                if (a != b && at < sizeof what - 64) at += std::snprintf(what + at, sizeof what - at, " %s %llx/%llx", name, static_cast<unsigned long long>(a), static_cast<unsigned long long>(b));
            };
            note("pc", d.pc, r.pc), note("msr", d.msr, r.msr), note("srr0", d.srr0, r.srr0), note("srr1", d.srr1, r.srr1);
            note("dar", d.dar, r.dar), note("dsisr", d.dsisr, r.dsisr), note("lr", d.lr, r.lr), note("ctr", d.ctr, r.ctr);
            note("xer", d.xer, r.xer), note("cr", d.cr_value(), r.cr_value()), note("fpscr", d.fpscr, r.fpscr), note("vscr", d.vscr, r.vscr);
            note("reserved", d.reserved, r.reserved), note("reserve_ea", d.reserve_ea, r.reserve_ea);
            for (unsigned g = 0; g < 32; ++g) {
                char n[8]; std::snprintf(n, sizeof n, "r%u", g); note(n, d.gpr[g], r.gpr[g]);
                std::snprintf(n, sizeof n, "f%u", g); note(n, d.fpr[g], r.fpr[g]);
            }
            for (unsigned v = 0; v < 128; ++v)
                if (std::memcmp(&d.vr[v], &r.vr[v], sizeof d.vr[v])) { char n[8]; std::snprintf(n, sizeof n, "v%u", v); note(n, 1, 0); }
            if (at) {
                const u64 m = fault_regs_differ.fetch_add(1, std::memory_order_relaxed);
                if (m < 60 || (m & (m - 1)) == 0)
                    std::fprintf(stderr, "[fault-verify] %llu: native %s of %08llx at %llx (word %08x): site/interpreter differ:%s\n",
                                 static_cast<unsigned long long>(m + 1), fault_check.write ? "write" : "read",
                                 static_cast<unsigned long long>(fault_check.ea), static_cast<unsigned long long>(fault_check.pc), fault_check.word, what);
            }
        } else if ((c.regs.dar & 0xffffffffull) != fault_check.ea) {
            const u64 m = fault_dar.fetch_add(1, std::memory_order_relaxed);
            if (m < 40 || (m & (m - 1)) == 0)
                std::fprintf(stderr, "[fault-verify] %llu: native %s of %08llx at %llx (word %08x): the interpreter's DAR %llx (DSISR %llx)\n",
                             static_cast<unsigned long long>(m + 1), fault_check.write ? "write" : "read",
                             static_cast<unsigned long long>(fault_check.ea), static_cast<unsigned long long>(fault_check.pc), fault_check.word,
                             static_cast<unsigned long long>(c.regs.dar), static_cast<unsigned long long>(c.regs.dsisr));
        }
    }
    return n;
}

// Each host thread's run state, page-aligned, with the JIT's four guard pages after it
// (X360_PPC_JIT_DESIGN.md section 3): native code's one guard store is `str xzr, [x22, #4096 * k]`.
thread_local bool guards_attached{};

// FP's fast path not allowed for this core: MSR[FP] clear, or FPSCR[NI], a mode native FP code does
// not follow. FPSCR[RN] it follows: a chain entered with it other than nearest runs the host's FPCR
// in that mode (engine::enter; XBOX360_JIT_RN_OFF=1: such a chain's FP blocks leave, as before).
// VMX's: MSR[VEC] clear, or VSCR[NJ] clear (below).
bool rn_off() {
    static const bool off = test_env("XBOX360_JIT_RN_OFF") != nullptr;
    return off;
}
bool fp_off(const core &c) { return !(c.regs.msr & MSR_FP) || (c.regs.fpscr & (rn_off() ? 7 : 4)); }

// The host's counter (AArch64; elsewhere no JIT runs) and its frequency.
inline u64 host_ticks() {
#if defined(__aarch64__)
    u64 v;
    asm volatile("mrs %0, cntvct_el0" : "=r"(v));
    return v;
#elif defined(__x86_64__)
    return __builtin_ia32_rdtsc();
#else
    return 0;
#endif
}
inline u64 host_tick_hz() {
#if defined(__aarch64__)
    u64 v;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
#else
    return 1;
#endif
}

// The host's FP control (AArch64's FPCR, x86-64's MXCSR), read and written.
inline u64 host_fpcr() {
#if defined(__aarch64__)
    u64 v;
    asm volatile("mrs %0, fpcr" : "=r"(v));
    return v;
#elif defined(__x86_64__)
    u32 v;
    asm volatile("stmxcsr %0" : "=m"(v));
    return v;
#else
    return 0;
#endif
}
inline void set_host_fpcr(u64 v) {
#if defined(__aarch64__)
    asm volatile("msr fpcr, %0" ::"r"(v));
#elif defined(__x86_64__)
    const u32 w = static_cast<u32>(v);
    asm volatile("ldmxcsr %0" ::"m"(w));
#else
    (void)v;
#endif
}
// FPSCR[RN] (nearest, zero, +inf, -inf) as FPCR.RMode (bits 22-23: RN, RP, RM, RZ).
constexpr u64 RMODE_OF_RN[4] = {0, 3, 1, 2};
// The host's FP control with FPSCR[RN]'s rounding: FPCR.RMode, or MXCSR.RC (bits 13-14: nearest,
// down, up, toward zero).
inline u64 with_guest_rounding(u64 control, u32 rn) {
#if defined(__x86_64__)
    static constexpr u64 RC_OF_RN[4] = {0, 3, 2, 1};
    return (control & ~(3ull << 13)) | RC_OF_RN[rn] << 13;
#else
    return (control & ~(3ull << 22)) | RMODE_OF_RN[rn] << 22;
#endif
}
// VSCR[NJ] clear: native vector floating point always flushes denormals, as non-Java mode does.
bool vec_off(const core &c) { return !(c.regs.msr & MSR_VEC) || !(c.regs.vscr & (1u << 16)); }

// Each context's slots armed for good (bit g: slot Gg): 0 (home) none; 1, FP off: G1 and G3; 2, VEC
// off: G2 and G3; 3, both: G1, G2, G3; 4, the exit context, all four. Free running, a kick that
// finds the vCPU in native code switches x22 to the exit context (a copy of the chain's run state):
// its next guard store, whatever the block's class, leaves for the loop, and no page is edited.
constexpr unsigned EXIT_CONTEXT = 4;
static_assert(offsetof(run_state, entry_sp) == jit::RS_ENTRY_SP && offsetof(run_state, entry_lr) == jit::RS_ENTRY_LR,
              "the entry stub's words");
// jit::entry_stub: the handler's arguments, then the handler (x24).
typedef void (*entry_fn)(PPC_CI_ORDER(cpu_at cpu, const cell *c, run_state *rs, u8 *ap), handler h) PPC_CI_CC;
constexpr u8 ARMED[5] = {0, 0b1010, 0b1100, 0b1110, 0b1111};
thread_local run_state *contexts[5]{};
// AArch64: a unit's guard inside a block fired with that unit off (on_guard, which restored the registers there): 1 FP, 2 VMX;
// the run loop takes it (its guard case).
thread_local u8 t_unit_fired{};
// The modes of each guest thread this host thread runs, by PIR (jit::mode_entry).
struct mode_table { jit::mode_entry entry[8][32]; };
thread_local std::unique_ptr<mode_table> t_modes;

// A store to an armed guard page of one of the thread's contexts: a block's entry guard (nothing of
// it run) or, free running, a back edge's (8 bytes into the page: the loop at its start). A slot
// armed for good: a guard exit (FP's or VMX's fast path not allowed); one a kick armed: an event.
// The run state leaves at a `ret` (x30 is still the loop's), the exact layout's budget from x15.
// Native code's pinned registers in a fault context's GPRs (ppc_mir.cpp's pins): AArch64 x20 the CPU,
// x22 the run state, x15 the budget; x86-64 r12, r14 and rbx (encoding order, MIR's hard registers).
#if defined(__x86_64__)
constexpr unsigned HOST_CPU_REG = 13, HOST_RS_REG = 14, HOST_BUDGET_REG = 3;
constexpr u64 HOST_CPU_PAST = CPU_BIAS;
#else
constexpr unsigned HOST_CPU_REG = 20, HOST_RS_REG = 22, HOST_BUDGET_REG = 15;
constexpr u64 HOST_CPU_PAST = 0;
#endif

bool on_guard(void *, u64 address, host_memory::host_fault_context &context) {
    auto *rs = reinterpret_cast<run_state *>(context.gpr[HOST_RS_REG]);
    const u64 base = reinterpret_cast<u64>(rs);
    // Asked to leave by its core's word (jit::word_kicks): the slot's second run.
    const bool asked = jit::word_kicks && address - (base + jit::LEAVE_SHIFT) < 5 * 4096;
    const u64 at = asked ? address - jit::LEAVE_SHIFT : address;
    if (at < base + 4096 || at >= base + 5 * 4096) return false;
    const unsigned g = static_cast<unsigned>((at - base) / 4096 - 1);
    unsigned k = 0;
    while (k < EXIT_CONTEXT && contexts[k] != rs) ++k;
    rs->exit = !asked && k < EXIT_CONTEXT && (ARMED[k] >> g & 1) ? exit_kind::guard : exit_kind::event;
    const engine_thread_state &t = engine::thread_state();
#if defined(__aarch64__)
    // A unit's guard before its first instruction in the block (UNIT_GUARD, MOVE_GUARD): the registers restored at that
    // instruction and the budget given back for the rest (engine::unit_guard), then out to the run loop, which raises the
    // unit's unavailable interrupt there (or, a kick's, takes the kick there). VMX's loads, stores and moves go on where
    // MSR[VEC] is set (VSCR[NJ] armed the page): the store passed over.
    if (const u64 off = address & 4095; (off == jit::UNIT_GUARD || off == jit::MOVE_GUARD) && t.self) {
        const core &cpu = *reinterpret_cast<const core *>(context.gpr[HOST_CPU_REG] - HOST_CPU_PAST);
        if (rs->exit == exit_kind::guard && off == jit::MOVE_GUARD && (cpu.regs.msr & MSR_VEC)) {
            rs->exit = exit_kind::none;
            context.pc += 4;
            return true;
        }
        if (!t.free) rs->budget = static_cast<i64>(context.gpr[HOST_BUDGET_REG]);
        t.self->unit_guard(context.gpr.data(), context.simd_low.data(), context.pc);
        // Where chains go on in place: the unit's unavailable interrupt by the CI's handler on the chain's own stack
        // (h_unit_off, as x86-64's: sp and x30 the chain's, as the unwind stub puts them back), which goes on at the
        // interrupt's vector. With the unit on (FPSCR[NI], VSCR[NJ]) or the budget spent it leaves, and the loop's guard
        // case runs the instruction.
        if (rs->exit == exit_kind::guard && engine::in_place()) {
            rs->exit = exit_kind::none;
            context.sp = rs->entry_sp, context.gpr[30] = rs->entry_lr;
            context.pc = g == jit::G_FP ? reinterpret_cast<u64>(&h_unit_off<MSR_FP, VEC_FP_UNAVAILABLE>)
                                        : reinterpret_cast<u64>(&h_unit_off<MSR_VEC, VEC_VMX_UNAVAILABLE>);
            return true;
        }
        if (rs->exit == exit_kind::guard) t_unit_fired = g == jit::G_FP ? 1 : 2;
        context.pc = reinterpret_cast<u64>(jit::unwind_stub());
        return true;
    }
#endif
    if (!t.free) rs->budget = static_cast<i64>(context.gpr[HOST_BUDGET_REG]);
#if defined(__x86_64__)
    // A block's entry: the PC its address, from the header before its code, where a link that wrote none came in (the x86-64
    // tier's dispatch). A keyed block's has its low word already, and its key stays.
    if (!(address & 4095)) {
        const u64 code = context.pc - jit::mir_prologue_guard_offset(t.free);
        const u64 ea = *reinterpret_cast<const u64 *>(code - jit::BEFORE_CODE);
        u64 &pc = reinterpret_cast<core *>(context.gpr[HOST_CPU_REG] - HOST_CPU_PAST)->regs.pc;
        if (static_cast<u32>(pc) != static_cast<u32>(ea)) pc = ea;
    }
    // On in place by a handler of the CI's, on the chain's own stack: a MIR block has a frame of its own under it here, which its
    // way out would have dropped. (Left, to 2026-12-22: C ran on it, off its alignment, and a function that saves an XMM register
    // faulted: Red Dead Redemption's boot, once.)
    const auto go_in_chain = [&](auto handler) {
        rs->exit = exit_kind::none;
        context.gpr[host_memory::rsp] = rs->entry_sp, context.gpr[host_memory::rbp] = rs->entry_lr;
        context.pc = reinterpret_cast<u64>(handler);
    };
    if (rs->exit == exit_kind::guard && (address & 4095) == jit::MOVE_GUARD &&
        (reinterpret_cast<const core *>(context.gpr[HOST_CPU_REG] - HOST_CPU_PAST)->regs.msr & MSR_VEC)) {
        rs->exit = exit_kind::none;
        context.pc += jit::UNIT_GUARD_BYTES;
        return true;
    }
    if (rs->exit == exit_kind::guard && ((address & 4095) == jit::UNIT_GUARD || (address & 4095) == jit::MOVE_GUARD) && t.self) {
        t.self->unit_guard(context.gpr.data(), reinterpret_cast<const u64 *>(context.fxsave.data() + 160), context.pc);
        go_in_chain(g == jit::G_FP ? &h_unit_off<MSR_FP, VEC_FP_UNAVAILABLE> : &h_unit_off<MSR_VEC, VEC_VMX_UNAVAILABLE>);
        return true;
    }
    // An entry's guard with FP or VEC off: on in place, by the CI's cells (the chain's stack as at every block's entry).
    if (rs->exit == exit_kind::guard && t.free && (address & 4095) != 8 && engine::in_place()) {
        go_in_chain(&h_guarded);
        return true;
    }
#endif
    // Free running, a direct block's entry guard (the count's reset, movz x15, #0, just before it:
    // x15 is 0 or a link's live count) adds x15 to the count; a MIR block's leaves it alone (its
    // x15 is not a count). A back edge's (offset 8) does in back_edge_event.
    else if (jit::cycle_tally && (address & 4095) != 8 && *reinterpret_cast<const u32 *>(context.pc - 4) == 0xD280000Fu)
        rs->count += static_cast<i64>(context.gpr[HOST_BUDGET_REG]);
#if defined(__aarch64__)
    else if ((address & 4095) == 8 && t.self) t.self->back_edge_event(context.gpr.data(), context.simd_low.data(), context.pc);
#else
    // x86-64: the XMM registers as FXSAVE keeps them (from byte 160).
    else if ((address & 4095) == 8 && t.self)
        t.self->back_edge_event(context.gpr.data(), reinterpret_cast<const u64 *>(context.fxsave.data() + 160), context.pc);
#endif
#if defined(__x86_64__)
    if (asked && rs->exit == exit_kind::event && t.free && engine::in_place()) {
        go_in_chain(&h_asked);
        return true;
    }
#endif
    context.pc = reinterpret_cast<u64>(jit::unwind_stub());
    return true;
}

run_state *new_context();
void new_contexts() {
    // (word_kicks: the five in one block, their guard slots' second run after them, as large.)
    constexpr size_t bytes = 5 * 4096;
    u8 *all = nullptr;
    if (jit::word_kicks) {
        all = static_cast<u8 *>(::operator new(10 * bytes, std::align_val_t{4096}));
        std::memset(all, 0, 10 * bytes);
    }
    for (unsigned k = 0; k <= EXIT_CONTEXT; ++k) contexts[k] = all ? new (all + k * bytes) run_state{} : new_context(), contexts[k]->thread = &engine::thread_state();
}
static_assert(jit::LEAVE_SHIFT == 5 * 5 * 4096);

run_state *new_context() {
#if defined(_WIN32)
    // Windows' C runtime has no aligned_alloc, and its _aligned_malloc takes the process heap, which WHP's VM does not
    // map: aligned new, which the WHP runtime gives from its arena.
    void *page = ::operator new(5 * 4096, std::align_val_t{4096});
#else
    void *page = std::aligned_alloc(4096, 5 * 4096);
#endif
    std::memset(page, 0, 5 * 4096);
    return new (page) run_state{};
}

// Each host thread's run-state contexts, page-aligned, each with its four guard slots after it
// (X360_PPC_JIT_DESIGN.md section 3): native code's one guard store is `str xzr, [x22, #4096 * k]`.
// The slots ARMED marks (eleven) are guard pages of the thread's vCPU, write-protected once and
// never again: a chain is entered with x22 the context the core's state wants, so protection never
// changes as the threads a host thread runs change (the reference mode runs all six on one).
// The guard pages are attached to the VM of the engine they were attached for (guards_for, its
// serial): a thread's first run of another engine (a new machine, a new VM) attaches them again.
thread_local u64 guards_for{};
run_state &context_run_state(u64 serial) {
    if (!contexts[0]) new_contexts();
    if (guards_for != serial) {
        guards_for = serial;
        guards_attached = false;
        if (g_jit_guards.attach && g_jit_guards.protect) {
            void *pages[24];
            unsigned count = 0;
            for (unsigned k = 1; k < (jit::word_kicks ? EXIT_CONTEXT : EXIT_CONTEXT + 1); ++k)
                for (unsigned g = 0; g < 4; ++g)
                    if (ARMED[k] >> g & 1) pages[count++] = reinterpret_cast<u8 *>(contexts[k]) + 4096 * (1 + g);
            // word_kicks: the second run's, sixteen (no exit context, and none armed later).
            if (jit::word_kicks)
                for (unsigned k = 0; k < EXIT_CONTEXT; ++k)
                    for (unsigned g = 0; g < 4; ++g) pages[count++] = reinterpret_cast<u8 *>(contexts[k]) + jit::LEAVE_SHIFT + 4096 * (1 + g);
            const unsigned armed_count = count;
            // Every other slot after them (nine): writable until a kick arms its context's (free
            // running: time to exit, where the vCPU stopped outside native code).
            for (unsigned k = 0; k < EXIT_CONTEXT && !jit::word_kicks; ++k)
                for (unsigned g = 0; g < 4; ++g)
                    if (!(ARMED[k] >> g & 1)) pages[count++] = reinterpret_cast<u8 *>(contexts[k]) + 4096 * (1 + g);
            guards_attached = g_jit_guards.attach(pages, count, &on_guard, nullptr);
            for (unsigned i = 0; guards_attached && i < armed_count; ++i) guards_attached = g_jit_guards.protect(i);
            if (guards_attached) g_jit_guards.event_first = armed_count, g_jit_guards.event_count = count - armed_count;
            if (!guards_attached) std::fprintf(stderr, "[ppc-jit] this thread's guard pages could not be set\n");
        }
    }
    return *contexts[0];
}

// A chain entered from the loop, with x22 the context the core's state wants: the FP-off one where
// FP's fast path is not allowed, the home one otherwise. Whatever the chain changed in the run
// state comes back to the home one.
void engine::enter(core &c, run_state &home, handler h, const cell *cells) {
    run_state *er = &home;
    const unsigned k = guards_attached ? (fp_off(c) ? 1u : 0u) | (vec_off(c) ? 2u : 0u) : 0u;
    if (k) {
        er = contexts[k];
        er->budget = home.budget, er->aperture = home.aperture, er->window = home.window, er->ram = home.ram;
        er->m = home.m, er->exit = exit_kind::none, er->at = nullptr;
        // Data keys folded as the loop found them. Left behind (to 2026-12-12), the hypervisor, which
        // runs with FP and VEC off and so always here, never folded a keyed data address: every one
        // took the slow path, its page-zeroing loop's dcbzl (0x3D0) among them, ~170,000 a second in
        // Mirror's Edge, where the game maps and unmaps its pages that often. PCs not: folding them
        // in these chains hung the boot at POST 69 (or 61), 2026-12-11.
        er->fold = home.fold;
        er->fold_pc = home.fold_pc && m.keys_settled && m.keys_settled(m.opaque);
        ++tls.hot.fp_off_entries;
        ++tls.hot.context_entries[k];
    }
    tls.active = tls.last = er;
    tls.jump = &er->jump;
    tls.running = &c;
    if (!t_modes) t_modes = std::make_unique<mode_table>();
    c.modes = t_modes->entry[c.regs.pir & 7];
    // FPSCR[RN] other than nearest: the chain runs the host in that mode (native FP follows it;
    // VMX's arithmetic and the devices' code set nearest around themselves).
    const u32 rn = jit && !rn_off() ? c.regs.fpscr & 3 : 0;
    tls.rounding = rn;
    // (The x86-64 tier's VMX runs in an MXCSR of its own, which a fault or a loop's guard leaves from: put back here.)
    const bool keeps = rn || (jit && jit::x64_tier());
    const u64 fpcr = host_fpcr();
    if (rn) set_host_fpcr(with_guest_rounding(fpcr, rn)), ++tls.hot.rn_entries;
    tls.fpcr = rn ? with_guest_rounding(fpcr, rn) : fpcr;
    tls.in_chain = true;
    // A kick between the loop's look at the flag and here: it found no chain (nothing armed), so the
    // chain is not entered (free running's native code would not see it).
    std::atomic_signal_fence(std::memory_order_seq_cst);
    set_window_base(er->window);
    if (!tls.kicked) {
        if (!PPC_CI_SETJMP(er->jump)) {
#if defined(__aarch64__) || defined(__x86_64__)
            // Through the entry stub where there is one: sp and x30 (x86-64: rsp, rbp) kept for a guard's resumption.
            static const entry_fn through = reinterpret_cast<entry_fn>(jit::entry_stub());
            if (through) through(PPC_CI_ORDER(&c, cells, er, er->aperture), h);
            else
#endif
                h(PPC_CI_ORDER(&c, cells, er, er->aperture));
        }
    }
    std::atomic_signal_fence(std::memory_order_seq_cst);
    tls.in_chain = false;
    // (A chain that changed FPSCR[RN] on its way changed the host's with it: the mode stub, go_on.)
    if (keeps || tls.rounding) set_host_fpcr(fpcr);
    // The run states it was in besides the one it ended in (go_on): what native code counted there.
    const u32 thread_index = static_cast<u32>(c.regs.pir) & 7;
    const auto counted = [&](run_state *r) {
        tls.hot.native_run += r->native, r->native = 0;
        for (u32 k = 0; k < 4; ++k) tls.hot.native_calls[k] += r->calls[k], tls.hot.calls_by_thread[thread_index][k] += r->calls[k], r->calls[k] = 0;
        if (r->count) {
            const u64 ran = static_cast<u64>(-r->count);
            r->count = 0, c.cycles += ran;
            if (jit::block_count) c.native_count += ran;
        }
    };
    if (tls.last != er) {
        for (unsigned i = 0; i < EXIT_CONTEXT; ++i)
            if (contexts[i] && contexts[i] != tls.last) counted(contexts[i]);
        er = tls.last;
    }
    tls.hot.native_run += er->native;
    er->native = 0;
    for (u32 k = 0; k < 4; ++k)
        tls.hot.native_calls[k] += er->calls[k], tls.hot.calls_by_thread[thread_index][k] += er->calls[k], er->calls[k] = 0;
    // The chain was moved to the exit context (a kick, called_out): how it ended, and what native code counted there. (A block that got
    // hot as it left says so there: unseen, it stayed in the CI for another 65536 entries.)
    if (tls.exited) {
        tls.exited = false;
        er->exit = contexts[EXIT_CONTEXT]->exit;
        tls.hot.native_run += contexts[EXIT_CONTEXT]->native;
        contexts[EXIT_CONTEXT]->native = 0;
        for (u32 k = 0; k < 4; ++k)
            tls.hot.native_calls[k] += contexts[EXIT_CONTEXT]->calls[k], tls.hot.calls_by_thread[thread_index][k] += contexts[EXIT_CONTEXT]->calls[k],
                contexts[EXIT_CONTEXT]->calls[k] = 0;
    }
    // Free running's count (native code's instructions, devices' accesses), wherever native code
    // added it (the chain's context, the exit context after a kick): into the thread's tally.
    for (run_state *r : {er, contexts[EXIT_CONTEXT]})
        if (r && r->count) {
            const u64 ran = static_cast<u64>(-r->count);
            r->count = 0, c.cycles += ran;
            if (jit::block_count) c.native_count += ran;
        }
    if (er != &home) home.budget = er->budget, home.exit = er->exit, home.at = er->at, home.left_op = er->left_op, er->left_op = 0;
    // The mode it ended in (go_on), for what the loop still does with this chain's end (run_ci_once).
    home.aperture = er->aperture, home.window = er->window, home.fold = er->fold;
    home.fold_pc = er->fold && (~c.regs.msr & (MSR_IR | MSR_DR));
    tls.active = &home;
}

// This thread's counts of what happens thousands of times a second, into the engine's.
void engine::merge_hot() {
    hot_counters &h = tls.hot;
    const std::lock_guard held(lock);
    static_assert(sizeof(hot_counters) % sizeof(u64) == 0);
    u64 *const from = reinterpret_cast<u64 *>(&h), *const to = reinterpret_cast<u64 *>(static_cast<hot_counters *>(&stats));
    for (size_t i = 0; i < sizeof(hot_counters) / sizeof(u64); ++i) to[i] += from[i], from[i] = 0;
}

bool engine::keyed_native(u64 ea) {
    static const char *const v = test_env("XBOX360_JIT_KEYED");
#if defined(__aarch64__)
    // AArch64: the direct tier's (ppc_jit.cpp), where chains go on in place (its mode changes are a64_mode_stub's).
    static const bool on = in_place() && !(v && !std::strcmp(v, "0"));
#else
    static const bool on = jit::x64_tier() && in_place() && jit::mir_tier_mode() == 2 && !(v && !std::strcmp(v, "0"));
#endif
    static const std::pair<u64, u64> range = [] {
        char *end = nullptr;
        const u64 lo = v ? std::strtoull(v, &end, 16) : 0;
        return v && *end == '-' ? std::pair<u64, u64>{lo, std::strtoull(end + 1, nullptr, 16)} : std::pair<u64, u64>{0, ~0ull};
    }();
    return on && (ea & 0xffffffffull) >= range.first && (ea & 0xffffffffull) < range.second;
}

bool engine::in_place() {
    // On everywhere (XBOX360_GO_ON=0: chains leave for the run loop). On macOS it was off from 2026-12-23 to 12-25: with it
    // Skyrim stood still at its first load in about four runs of five, and about one in eight without. The cause was not
    // this but the three cores' 100 us slice, at which the game's threads miss their rendezvous now and then either way
    // (2 of 25 runs with chains leaving); with the slice at 25 us (xbox360.cpp) it has stood still in none of 18 runs and
    // of three 29-disc sweeps with this on. The owner's yes, 2026-12-25, both together.
    static const bool on = !(test_env("XBOX360_GO_ON") && test_env("XBOX360_GO_ON")[0] == '0');
    return on;
}

// The word at `pc`, read through a data translation (which raises nothing) from RAM as it is; 0 where there is none.
u32 engine::census_word(core &c, u64 pc) const {
    u32 physical = 0;
    const u8 *ram = m.ram ? m.ram(m.opaque) : nullptr;
    return ram && m.data_page && m.data_page(m.opaque, c, pc, false, physical) ? load_be32(ram + physical) : 0;
}

void engine::step_in_place(core &c, run_state *rs) {
    engine *const e = tls.self;
    if (e->profile) c.profile_pc = static_cast<u32>(c.regs.pc);
    if (e->exit_census) [[unlikely]] note_exit(c.regs.pc, e->census_word(c, c.regs.pc));
    const u64 n = c.run(1);
    // The interpreter's FP leaves the host rounding to nearest (ppc_fpu.cpp in_mode): a chain in another FPSCR[RN] (enter set the
    // host in it) has its own put back, or native code after this in the chain rounded to nearest.
    if (tls.rounding) chain_fpcr_back();
    rs->budget -= static_cast<i64>(n);
    tls.hot.interpreted += n;
    tls.hot.chain_instructions -= n; // (the budget's part of the chain's count is the interpreter's)
    c.cycles -= n;                    // (which counted them itself)
}

void engine::note_guarded() { ++tls.hot.went_on[static_cast<u8>(exit_kind::guard)]; }
void engine::note_unit_trap() { ++tls.hot.unit_traps; }

bool engine::fill_in_place(core &c, run_state *rs) {
    engine_thread_state &t = tls;
    engine *const e = t.self;
    // XBOX360_FILL_IN_PLACE=0 (a test switch): an empty slot's block not built from inside the chain; the chain leaves for the
    // run loop, the rest of going on in place kept.
    static const bool refused = test_env("XBOX360_FILL_IN_PLACE") && test_env("XBOX360_FILL_IN_PLACE")[0] == '0';
    if (refused) return false;
    if (!e || c.stopped || c.suspended || t.kicked || (jit::word_kicks && jit::leave_waits(c)) || e->rebuild_page != ~0u || rs->budget <= 0) return false;
    const u64 at = c.regs.pc;
    u32 physical{};
    if (!e->m.code_page(e->m.opaque, c, at, physical)) {
        ++tls.hot.misses_stepped;
        step_in_place(c, rs);
        return true;
    }
    const bool sf = c.mode64();
    const u64 store_key = (static_cast<u64>(static_cast<u32>(at)) << 32) | physical | (sf ? 1ull << 31 : 0);
    const std::lock_guard held(e->lock);
    block *b;
    if (auto found = e->blocks.find(store_key); found != e->blocks.end()) b = found->second.get(), ++e->stats.misses_found;
    else b = e->build_best(c, at, physical, sf), ++e->stats.misses_built;
    return b && e->m.publish(e->m.opaque, static_cast<u32>(at), physical, e->best_p(b));
}

engine::onward engine::go_on(core &c, run_state *rs, exit_kind was) {
    engine *const e = tls.self;
    if (!e || !e->exit_census) [[likely]] return go_on_now(c, rs, was);
    e->note_place(was, c.regs.pc, c.regs.pc, true);
    const u64 from = host_ticks();
    const onward on = go_on_now(c, rs, was);
    tls.hot.go_on_ticks += host_ticks() - from;
    return on;
}

void engine::note_mode(core &c, bool fold, bool fold_pc) {
    const engine_thread_state &t = tls;
    if (!jit_layout.modes || !m.mode_facts || !guards_attached || !t_modes || !(m.keys_settled && m.keys_settled(m.opaque))) return;
    jit::mode_entry &e = t_modes->entry[c.regs.pir & 7][t.key & 31];
    if (e.key == t.key && e.moved == *static_cast<const u64 *>(jit_layout.contexts_moved) && e.fold == fold && e.window == t.window) [[likely]] return;
    e = {};
    if (!m.mode_facts(m.opaque, t.key, e)) return void(e = {});
    e.key = t.key, e.stale_at = &specs_stale, e.aperture = t.aperture, e.window = t.window, e.thread = &tls;
    for (unsigned k = 0; k < 4; ++k) e.states[k] = contexts[k];
    e.fold = fold, e.fold_pc = fold_pc, e.fold_here = fold_pc && !(c.regs.msr & MSR_IR);
}

// The notes of calls stand for a place in an aperture: good while no context has changed its key (host_mmu's step).
static void notes_with_contexts(core &c, const void *step) {
    if (!step) return;
    if (const u64 moved = __atomic_load_n(static_cast<const u64 *>(step), __ATOMIC_ACQUIRE); c.notes_moved != moved) c.forget_notes(), c.notes_moved = moved;
}

engine::onward engine::go_on_now(core &c, run_state *rs, exit_kind was) {
    engine_thread_state &t = tls;
    engine *const e = t.self;
    if (!e || !in_place() || c.stopped || c.suspended || rs->budget <= 0 || t.kicked || t.exited || (jit::word_kicks && jit::leave_waits(c)) ||
        t.epoch != e->epoch.load(std::memory_order_acquire) || e->specs_stale.load(std::memory_order_acquire) || e->rebuild_page != ~0u ||
        e->any_done.load(std::memory_order_acquire))
        return {};
    if (c.ee_check) {
        // The fixed clock's loop asks with the cycles counted; free running, asked here where one may be pending.
        if (!e->free_running) return {};
        c.ee_check = false;
        if (std::atomic_ref<u8>(c.irq_hint).load(std::memory_order_acquire) && c.mem.external_check) c.mem.external_check(c.mem.ctx, c);
        if (c.stopped) return {};
    }
    const u64 pc = c.regs.pc;
    if (pc & 3) return {};
    if (e->jit && !rn_off() && (c.regs.fpscr & 3) != t.rounding) {
        // FPSCR[RN] changed (mtfsf and its kin): the host's FPCR in the new mode here, as enter would set it for the next chain
        // (Call of Duty 2 changes it ~22,500 times a second, each one the chain's end before).
        t.rounding = c.regs.fpscr & 3;
        t.fpcr = with_guest_rounding(t.fpcr, t.rounding);
        set_host_fpcr(t.fpcr);
        ++tls.hot.rn_entries;
    }
    if (const u64 key = e->m.key(e->m.opaque, c); key != t.key) {
        t.aperture = e->m.select(e->m.opaque, key);
        t.key = key;
        ++tls.hot.contexts;
        ++tls.hot.switches_by_thread[c.regs.pir & 7];
    }
    notes_with_contexts(c, e->jit_layout.contexts_moved);
    t.window = t.aperture && e->m.window ? e->m.window(e->m.opaque) : nullptr;
    if (!t.window) {
        t.key = ~0ull; // the loop selects anew
        return {};
    }
    const bool fold = e->m.fold_keys && e->m.fold_keys(e->m.opaque, c), fold_pc = fold && (~c.regs.msr & (MSR_IR | MSR_DR));
    if ((pc >> 32) && (!fold_pc || (c.regs.msr & MSR_IR) || (pc & ~(KEY_BITS | 0x7fffffffull)))) return {};
    const unsigned k = guards_attached ? (fp_off(c) ? 1u : 0u) | (vec_off(c) ? 2u : 0u) : 0u;
    run_state *const to = contexts[k];
    if (to != rs) {
        to->budget = rs->budget, to->ram = rs->ram, to->m = rs->m;
        to->entry_sp = rs->entry_sp, to->entry_lr = rs->entry_lr;
        to->exit = exit_kind::none, to->left_op = 0;
        t.active = t.last = to;
        if (k) ++tls.hot.fp_off_entries;
        ++tls.hot.context_entries[k];
    }
    // A kick while this ran (in C, so not native code's) armed the pages of the run state active then, rs's; native code in
    // `to` stores to its own and would not see it, the thread then running on to its next timer or kick (an interrupt taken in
    // place changes the units' state, so the run state, at nearly every one). Looked at again now that a kick arms `to`'s, as
    // enter looks again once its chain is the one a kick finds.
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (t.kicked) return {};
    e->note_mode(c, fold, fold_pc);
    to->at = nullptr;
    to->aperture = t.aperture, to->window = t.window;
    set_window_base(to->window);
    to->fold = fold, to->fold_pc = fold_pc && (!k || (e->m.keys_settled && e->m.keys_settled(e->m.opaque)));
    if (e->profile) c.profile_pc = static_cast<u32>(pc);
    void *const *const p = *reinterpret_cast<void *const *const *>(t.aperture + (static_cast<u64>(static_cast<u32>(pc)) << 1));
    t.entered_code = p[-1], t.entered_pc = pc;
    ++tls.hot.went_on[static_cast<u8>(was) & 15];
    return {to, t.aperture, p};
}

// A compile's result attached to its block (under the lock).
void engine::note_compiled(block *b, std::unique_ptr<jit::native_block> nb, u32 ended_at) {
    if (ended_at) {
        const op_entry *e = decode(ended_at);
        std::string key = e ? e->name : "(unknown)";
        // An SPR's move: which SPR (its number), to see which to make native next.
        if (key == "mfspr" || key == "mtspr") key += ":" + std::to_string(((ended_at >> 16) & 31) | (((ended_at >> 11) & 31) << 5));
        ++stats.native_ends[key];
    }
    if (nb) {
        nb->end_op = ended_at;
        jit::set_cells(*nb, b->cells.get());
        by_code[reinterpret_cast<uintptr_t>(nb->code)] = nb.get();
        ++stats.native_blocks;
        stats.native_instructions_compiled += nb->n;
        if (b->native && b->native->first) {
            for (const auto &[from, offset] : b->linked) jit::link(*from, offset, *nb);
            b->linked = {};
            jit::lead_on(*b->native, *nb, true); // (the hot exit puts the trace into the aperture)
            b->led = std::move(b->native);
        }
        else if (b->native) natives_gone.fetch_add(1, std::memory_order_acq_rel), forget_returns();
        b->native = std::move(nb);
        link_native(b);
    } else ++stats.native_refused;
}

void engine::link_fill(cell *link, void *const *p) {
    engine *const e = tls.self;
    if (!e || static_cast<const void *>(p) == static_cast<const void *>(miss_record.p)) return; // a miss: linked later
    const std::lock_guard held(e->lock);
    if (__atomic_load_n(&link->p.raw, __ATOMIC_ACQUIRE) != 0) return;
    const auto found = e->by_cells.find(reinterpret_cast<uintptr_t>(p[-2]));
    if (found == e->by_cells.end()) return;
    // The block this leaves dropped meanwhile (its page written while a thread ran it): not linked. Its cells go once the thread
    // is out, and a link kept in the other block's list would be written there when that gets its native code (link_native):
    // memory freed, and by then perhaps another's.
    auto from = e->by_cells.upper_bound(reinterpret_cast<uintptr_t>(link));
    if (from == e->by_cells.begin()) return;
    const block *const source = std::prev(from)->second;
    if (link < source->cells.get() || link >= source->cells.get() + source->cell_count) return;
    block *const t = found->second;
    // (Of one page, so that they go together: not where the page's address shows another now.)
    if (source->physical >> 12 != t->physical >> 12) return;
    t->links_in.push_back(link);
    __atomic_store_n(&link->p.raw, reinterpret_cast<u64>(t->native ? t->native->P() : t->P()), __ATOMIC_RELEASE);
    ++e->ci_links;
}

// The chain's run state copied to the exit context, for its native code to go on in: every guard there leaves for the loop. What was
// counted so far stays the first one's (enter adds up both).
static run_state *to_exit_context(engine_thread_state &t) {
    run_state *const exit_context = contexts[EXIT_CONTEXT];
    std::memcpy(static_cast<void *>(exit_context), t.active, sizeof(run_state));
    exit_context->count = 0, exit_context->native = 0;
    for (auto &calls : exit_context->calls) calls = 0;
    t.exited = true;
    return exit_context;
}

u64 engine::kick_budget(u64 live, bool native, u64 x22) {
    engine_thread_state &t = tls;
    t.kicked = true;
    if (t.self) ++t.self->stats.kicks_called;
    if (!t.active || !t.in_chain) return 0;
    run_state *const exit_context = contexts[EXIT_CONTEXT];
    // Already on its way out through the exit context: nothing more.
    if (t.free && native && x22 == reinterpret_cast<u64>(exit_context)) return 0;
    // The budget live where the vCPU stopped: native code's x15 (the exact layout's), or the run
    // state's (the CI's cells charge it in either).
    i64 left = native && !t.free ? static_cast<i64>(live) : t.active->budget;
    if (left > t.active->budget + (i64{1} << 32)) left = t.active->budget; // not a budget: the run state's
    if (left > 0) t.forfeit += left;
    t.active->budget = 0;
    if (!t.free) return 0;
    if (jit::word_kicks) return jit::ask_leave(*t.running), 0;
    // Free running: native code charges nothing. Stopped in native code with x22 the chain's
    // context: x22 to the exit context (the run state copied there), so its next guard store (a
    // block's entry or a back edge) leaves for the loop. Anywhere else in the chain (a cell, a
    // helper native code called, whose x22 may be its own): the chain's context's pages armed.
    if (native && x22 == reinterpret_cast<u64>(t.active) && guards_attached) {
        ++t.self->stats.exit_context_kicks;
        return reinterpret_cast<u64>(to_exit_context(t)) | 1;
    }
    t.armed = true;
    return reinterpret_cast<u64>(t.active);
}

void engine::leave_soon() {
    engine_thread_state &t = tls;
    t.kicked = true;
    ++stats.leave_soon_called;
    if (!t.active || !t.in_chain) return;
    if (t.active->budget > 0) t.forfeit += t.active->budget;
    t.active->budget = 0;
    if (t.free && jit::word_kicks) return jit::ask_leave(*t.running);
    if (!t.free || !g_jit_guards.protect) return;
    if (t.handing) return void(t.asked = true);
    for (unsigned i = 0; i < g_jit_guards.event_count; ++i) g_jit_guards.protect(g_jit_guards.event_first + i);
    t.armed = true;
}

// Around a call from native code that takes the run state to go on in from its result (the direct tier's). leave_soon was asked for
// in there a million times in three minutes of Red Dead's town, each by five guard pages protected and freed again, in the page tables
// with their TLB invalidations: 0.05 of a host core. Now the thread is given the exit context instead. XBOX360_JIT_LEAVE_PAGES=1 (a
// test's): by the pages, as before.
static void call_out() {
    static const bool pages = test_env("XBOX360_JIT_LEAVE_PAGES") != nullptr;
    engine_thread_state &t = engine::thread_state();
    t.handing = !pages && t.free && t.in_chain, t.asked = false;
}
static u64 called_out(void *state, bool done) {
    engine_thread_state &t = engine::thread_state();
    t.handing = false;
    if (!done) return 0; // (native code leaves for the loop by itself)
    if (!std::exchange(t.asked, false) || state == contexts[EXIT_CONTEXT]) return 1;
    if (state == t.active && guards_attached) {
        ++t.self->stats.handed_exits;
        return reinterpret_cast<u64>(to_exit_context(t));
    }
    t.self->leave_soon(); // (another state than the chain's: by the pages)
    return 1;
}

// The pages a kick armed (free running) writable again, the chain out.
void disarm() {
    engine_thread_state &t = engine::thread_state();
    if (!t.armed || !g_jit_guards.unprotect) return;
    t.armed = false;
    for (unsigned i = 0; i < g_jit_guards.event_count; ++i) g_jit_guards.unprotect(g_jit_guards.event_first + i);
}

void engine::describe(u64 pc) {
    engine_thread_state &t = tls;
    std::fprintf(stderr, "[stall]   thread state: in chain %d, kicked %d, armed %d, free %d, active %p\n", t.in_chain, t.kicked, t.armed,
                 t.free, static_cast<void *>(t.active));
    engine *const e = t.self;
    if (!e) return;
    const std::lock_guard held(e->lock);
    if (auto found = e->by_code.upper_bound(static_cast<uintptr_t>(pc)); found != e->by_code.begin()) {
        const jit::native_block *nb = std::prev(found)->second;
        if (pc >= reinterpret_cast<uintptr_t>(nb->code) && pc < reinterpret_cast<uintptr_t>(nb->code) + nb->code_bytes)
            std::fprintf(stderr, "[stall]   native block %#llx (%u instructions, %zu segments), +%llu of %u bytes, page G%u, free layout %d\n",
                         static_cast<unsigned long long>(nb->ea), nb->n, nb->segments.size(),
                         static_cast<unsigned long long>(pc - reinterpret_cast<uintptr_t>(nb->code)), nb->code_bytes, nb->page, nb->free_layout);
    }
}

// A device cell just demoted (under the lock, c's registers as before the access): its site kept
// where the machine keeps that register in host memory, in either mode (a cell the boot's fixed clock
// demoted is specialized once free running); specs are made from it only free running (build_trace:
// the fixed clock's device accesses stay the machine's, exact).
void engine::note_io_spec(core &c, u32 at_physical, u32 op, bool sf) {
    if (!m.native_io) return;
    jit::access_desc k;
    if (!jit::describe_access(op, k)) return;
    const u32 ra = (op >> 16) & 31, rb = (op >> 11) & 31;
    const u64 base = ra == 0 && !k.update ? 0 : c.regs.gpr[ra];
    const u64 d = k.indexed ? c.regs.gpr[rb] : static_cast<u64>(static_cast<i64>(static_cast<i16>(k.ds ? (op & 0xfffc) : (op & 0xffff))));
    const u64 ea = sf ? base + d : zext32(base + d);
    jit::io_spec s;
    if (!m.native_io(m.opaque, c, ea, k.size, k.store, s)) return; // not a register it keeps
    io_sites[at_physical] = {ea, k.size, k.store};
    // Every page of the run, for io_specs_stale (a thread's registers at the controller share one).
    for (u32 r = 0; r < s.count; ++r) {
        const u64 at = (s.ea + u64{r} * s.ea_stride) & ~0xfffull;
        const u32 n = spec_ea_count.load(std::memory_order_relaxed);
        bool known = false;
        for (u32 i = 0; i < n && i < spec_eas.size(); ++i) known |= spec_eas[i].load(std::memory_order_relaxed) == at;
        if (known) continue;
        if (n < spec_eas.size()) spec_eas[n].store(at, std::memory_order_relaxed);
        spec_ea_count.store(n + 1, std::memory_order_release);
    }
}

// A translation changed: every specialized cell forgotten, and the blocks built from its page (under
// the lock, at the loop's top).
void engine::forget_io_specs() {
    const u64 before = stats.invalidated_blocks;
    std::unordered_set<u32> pages;
    pages.swap(spec_pages);
    for (u32 page : pages) invalidate_page(page, gone::SPECS);
    ++stats.io_specs_forgotten;
    stats.io_specs_blocks += stats.invalidated_blocks - before;
}

// The FPRs and VRs a native site held dirty in NEON registers, written from the fault context's
// SIMD registers (its 32 low halves, then its 32 high halves: host_memory::aarch64_fault_context)
// into the register file, as the JIT's str d / str q would have: native code stores none of them
// before an access (the owner, 2026-12-08: no stores before accesses; the fault handler restores).
static void restore_vectors(core &c, const jit::site &at, const u64 *simd, const u64 *gprs) {
    // Those in the native frame (spilled there).
    for (const jit::site::slot &slot : at.vslots) {
        const u8 *from = reinterpret_cast<const u8 *>(gprs[slot.base]) + slot.disp;
        if (slot.key >= 128) std::memcpy(&c.regs.fpr[slot.key - 128], from, 8);
        else std::memcpy(&c.regs.vr[slot.key], from, 16);
    }
    if (!at.vcount) return;
    if (!simd) {
        std::fprintf(stderr, "[ppc-jit] a native fault with %u vector registers dirty and no SIMD state saved\n", at.vcount);
        std::abort();
    }
    // AArch64: the low halves (v0-v31), then the high ones; x86-64: FXSAVE's XMM area, each register's two halves
    // together.
#if defined(__x86_64__)
    const auto low = [&](u32 h) { return &simd[2 * h]; };
    const auto high = [&](u32 h) { return &simd[2 * h + 1]; };
#else
    const auto low = [&](u32 h) { return &simd[h]; };
    const auto high = [&](u32 h) { return &simd[32 + h]; };
#endif
    for (u32 i = 0; i < at.vcount; ++i) {
        const u32 k = at.vkey[i], h = at.vhost[i];
        if (k >= 128) std::memcpy(&c.regs.fpr[k - 128], low(h), 8);
        else {
            u8 *const v = reinterpret_cast<u8 *>(&c.regs.vr[k]);
            std::memcpy(v, low(h), 8);
            std::memcpy(v + 8, high(h), 8);
        }
    }
}

// A native site's dirty guest state into the register file, from the fault context (its GPRs, the
// site's constants and compares, its SIMD registers): GPRs, LR, CTR, all of XER, then XER[CA], then
// the CR fields (their SO is XER's there), then the FPRs and VRs (jit::site's keys).
void restore_site(core &c, const jit::site &at, const u64 *gprs, const u64 *simd) {
    using S = jit::site;
    for (u32 r = 0; r < 32; ++r)
        if (at.dirty >> r & 1) c.regs.gpr[r] = jit::site_value(at, r, gprs);
    if (at.dirty >> S::KEY_LR & 1) c.regs.lr = jit::site_value(at, S::KEY_LR, gprs);
    if (at.dirty >> S::KEY_CTR & 1) c.regs.ctr = jit::site_value(at, S::KEY_CTR, gprs);
    if (at.dirty >> S::KEY_XER & 1) c.regs.xer = static_cast<u32>(jit::site_value(at, S::KEY_XER, gprs));
    if (at.dirty >> S::KEY_CA & 1)
        c.regs.xer = (c.regs.xer & ~(1u << 29)) | static_cast<u32>(jit::site_value(at, S::KEY_CA, gprs) & 1) << 29;
    for (u32 f = 0; f < 8; ++f)
        if (at.dirty >> (S::KEY_CR + f) & 1) c.regs.crf[f] = jit::site_cr(at, f, gprs, c.regs.xer);
    // The lazy fcmps (their operands as they are, before restore_vectors writes the register file).
    for (const S::fp_compare &f : at.fp_compares) {
        const auto value = [&](u8 place, u8 base, i32 disp) {
            double v;
            std::memcpy(&v, place == S::HOME ? reinterpret_cast<const u8 *>(gprs[base]) + disp : reinterpret_cast<const u8 *>(&simd[2 * place]), 8);
            return v;
        };
        const double a = value(f.a, f.base_a, f.disp_a), b = value(f.b, f.base_b, f.disp_b);
        const u8 bits = a < b ? 8 : a > b ? 4 : a == b ? 2 : 1;
        if (f.field < 8) c.regs.crf[f.field] = bits;
        else c.regs.fpscr = (c.regs.fpscr & ~0xf000u) | static_cast<u32>(bits) << 12;
    }
    restore_vectors(c, at, simd, gprs);
}

// The native code of a block gone that holds `pc`.
static jit::native_block *holding(const block &b, u64 pc) {
    for (jit::native_block *const n : {b.native.get(), b.led.get()})
        if (n && pc >= reinterpret_cast<uintptr_t>(n->code) && pc < reinterpret_cast<uintptr_t>(n->code) + n->code_bytes) return n;
    return nullptr;
}

void engine::back_edge_event(const u64 *gprs, const u64 *simd, u64 pc) {
    const std::lock_guard held(lock);
    jit::native_block *nb = nullptr;
    if (auto found = by_code.upper_bound(static_cast<uintptr_t>(pc)); found != by_code.begin()) {
        jit::native_block *candidate = std::prev(found)->second;
        if (pc >= reinterpret_cast<uintptr_t>(candidate->code) && pc < reinterpret_cast<uintptr_t>(candidate->code) + candidate->code_bytes)
            nb = candidate;
    }
    for (size_t g = graveyard.size(); !nb && g-- > 0;) nb = holding(*graveyard[g], pc);
    const jit::site *at = nb ? jit::site_at(*nb, pc) : nullptr;
    if (!at) {
        std::fprintf(stderr, "[ppc-jit] a back edge's guard at %#llx has no site\n", static_cast<unsigned long long>(pc));
        std::abort();
    }
    core &c = *reinterpret_cast<core *>(gprs[HOST_CPU_REG] - HOST_CPU_PAST);
    restore_site(c, *at, gprs, simd);
    // The loop's count so far (a direct block's; the round it leaves at was not yet counted).
    if (jit::cycle_tally && !nb->mir) reinterpret_cast<run_state *>(gprs[HOST_RS_REG])->count += static_cast<i64>(gprs[HOST_BUDGET_REG]);
    c.regs.pc = (nb->keyed ? key_of(&c) : 0) | (nb->region ? nb->segments[at->segment].ea : nb->ea);
    ++stats.back_edge_events;
}

void engine::unit_guard(const u64 *gprs, const u64 *simd, u64 pc) {
    // Each thread's last guards by their pc, looked up without the engine's lock (a guest thread's first FP or VMX instruction
    // after each switch: some thousand a second on each thread, at a few hundred places). A block's code goes only with its
    // native_block, and natives_gone moves before any does; this thread is in the block it asks for, which cannot go meanwhile.
    struct known {
        u64 pc{}, gone{};
        const engine *of{};
        jit::native_block *nb{};
        const jit::site *at{};
    };
    static thread_local std::array<known, 256> guards{};
    const u64 gone = natives_gone.load(std::memory_order_acquire);
    known &k = guards[(pc ^ pc >> 9) & (guards.size() - 1)];
    jit::native_block *nb = nullptr;
    const jit::site *at = nullptr;
    if (k.pc == pc && k.gone == gone && k.of == this) nb = k.nb, at = k.at;
    else {
        const std::lock_guard held(lock);
        const auto holds = [&](const jit::native_block *b) {
            return b && pc >= reinterpret_cast<uintptr_t>(b->code) && pc < reinterpret_cast<uintptr_t>(b->code) + b->code_bytes;
        };
        if (auto found = by_code.upper_bound(static_cast<uintptr_t>(pc)); found != by_code.begin() && holds(std::prev(found)->second))
            nb = std::prev(found)->second;
        for (size_t g = graveyard.size(); !nb && g-- > 0;)
            nb = holding(*graveyard[g], pc);
        at = nb ? jit::site_at(*nb, pc) : nullptr;
        k = {pc, gone, this, nb, at};
    }
    if (!at) {
        std::fprintf(stderr, "[ppc-jit] a unit's guard at %#llx has no site\n", static_cast<unsigned long long>(pc));
        std::abort();
    }
    core &c = *reinterpret_cast<core *>(gprs[HOST_CPU_REG] - HOST_CPU_PAST);
    auto *const rs = reinterpret_cast<run_state *>(gprs[HOST_RS_REG]);
    restore_site(c, *at, gprs, simd);
    const jit::native_block::segment sg =
        at->segment < nb->segments.size() ? nb->segments[at->segment] : jit::native_block::segment{nb->ea, nb->physical, nb->n};
    c.regs.pc = nb->sf ? (nb->keyed ? key_of(&c) : 0) | (sg.ea + 4ull * at->instruction) : zext32(sg.ea + 4ull * at->instruction);
    if (!nb->free_layout) rs->budget += static_cast<i64>(sg.n - at->instruction); // (on_guard stored the register's)
    else if (nb->mir ? jit::block_count : jit::cycle_tally) rs->count += static_cast<i64>(sg.n - at->instruction);
}

void engine::chain_fpcr_back() { set_host_fpcr(tls.fpcr); }

// A page about to have code built from it.
void engine::note_built(u32 page) {
    if (!m.code_page_first) return;
    std::atomic<u64> &w = built_pages[page >> 6];
    const u64 bit = 1ull << (page & 63);
    if (!(w.load(std::memory_order_relaxed) & bit) && !(w.fetch_or(bit, std::memory_order_acq_rel) & bit)) m.code_page_first(m.opaque, page);
    std::atomic_thread_fence(std::memory_order_seq_cst); // (holds_code)
}

static bool code_check() {
    static const bool on = test_env("XBOX360_JIT_CODE_CHECK") && test_env("XBOX360_JIT_CODE_CHECK")[0] == '1';
    return on;
}

// Whether hot code is compiled by regions: where the x86-64 tier runs (XBOX360_JIT_REGIONS=0: by traces alone).
static bool regions_on() {
    static const bool on = !(test_env("XBOX360_JIT_REGIONS") && test_env("XBOX360_JIT_REGIONS")[0] == '0') && jit::x64_tier();
    return on;
}

// A block native from its first run (first_runs), without cells. Null where build() has to: keyed code, one the machine charges
// for, an instruction the emitter has no form for at its start, the fixed clock.
block *engine::build_native(core &c, u64 ea, u32 physical, bool sf) {
    if (!jit || jit_sync || verify || !traces || !free_layouts() || jit::cycle_tally || (sf && !(c.regs.msr & MSR_IR) && m.fold_keys) || charged(ea)) return nullptr;
    const u8 *ram = m.ram(m.opaque);
    if (!ram) return nullptr;
    const compile_timer timed{compile_ns};
    const compile_timer first_run_timed{build_ns};
    note_built(physical >> 12);
    first_trace.segments.resize(1);
    jit::trace_segment &g = first_trace.segments[0];
    g.ea = ea, g.physical = physical;
    g.words.clear(), g.io.clear();
    // Up to a branch, the page's end or 64 instructions.
    for (u32 at = physical; g.words.size() < 64;) {
        const u32 op = load_be32(ram + at), primary = op >> 26, xo = (op >> 1) & 0x3ff;
        g.words.push_back(op);
        g.io.push_back(io_page(at) && io_instructions.contains(at) && io_capable(op));
        if (regions_on() && primary == 18 && (op & 3) == 1) called.insert(static_cast<u32>(ea + 4 * (g.words.size() - 1)) + static_cast<u32>(static_cast<i32>((op & 0x03fffffc) << 6) >> 6));
        if (primary == 18 || primary == 16 || primary == 17 || (primary == 19 && (xo == 16 || xo == 528)) || !((at += 4) & 0xfff)) break;
    }
    auto b = std::make_unique<block>();
    b->runs = first_runs;
    first_trace.first = &b->runs, first_trace.first_exit = static_cast<u8>(exit_kind::hot);
    u32 ended_at = 0;
    auto nb = jit::compile_trace_x64(jit_layout, first_trace, sf, &ended_at, true);
    if (!nb) return nullptr;
    b->ea = ea, b->physical = physical, b->n = nb->n, b->sf = sf;
    b->serial = next_serial++;
    ++stats.blocks_built, ++stats.first_built;
    block *const raw = b.get();
    by_page[physical >> 12].push_back(raw);
    blocks[(static_cast<u64>(static_cast<u32>(ea)) << 32) | physical | (sf ? 1ull << 31 : 0)] = std::move(b);
    if (code_check())
        for (u32 i = 0; i < raw->n; ++i) raw->made_of.push_back({physical + 4 * i, g.words[i]});
    note_compiled(raw, std::move(nb), ended_at);
    return raw;
}

void engine::link_native(block *b) {
    // The CI's links to it: on to its native code.
    for (cell *l : b->links_in) __atomic_store_n(&l->p.raw, reinterpret_cast<u64>(b->native->P()), __ATOMIC_RELEASE);
    jit::native_block &nb = *b->native;
    const auto key_of = [](u64 ea, u32 physical, bool sf) {
        return (static_cast<u64>(static_cast<u32>(ea)) << 32) | physical | (sf ? 1ull << 31 : 0);
    };
    for (const auto &l : nb.links) {
        const u64 key = key_of(l.ea, l.physical, b->sf);
        if (l.physical >> 12 != nb.physical >> 12) {
            far_exits[l.physical >> 12][key].push_back({&nb, l.offset});
            if (auto f = blocks.find(key); f != blocks.end() && f->second->native) far_links_made += jit::link(nb, l.offset, *f->second->native);
            continue;
        }
        if (auto f = blocks.find(key); f != blocks.end() && f->second->native) {
            links_made += jit::link(nb, l.offset, *f->second->native);
            if (f->second->native->first) f->second->linked.emplace_back(&nb, l.offset);
        } else {
            pending_links[l.physical >> 12][key].emplace_back(&nb, l.offset);
        }
    }
    if (auto page = pending_links.find(b->physical >> 12); page != pending_links.end()) {
        if (auto p = page->second.find(key_of(b->ea, b->physical, b->sf)); p != page->second.end()) {
            for (const auto &[from, offset] : p->second) links_made += jit::link(*from, offset, nb);
            if (nb.first) b->linked.insert(b->linked.end(), p->second.begin(), p->second.end());
            page->second.erase(p);
        }
    }
    if (auto page = far_exits.find(b->physical >> 12); page != far_exits.end())
        if (auto p = page->second.find(key_of(b->ea, b->physical, b->sf)); p != page->second.end())
            for (const far_exit &e : p->second) far_links_made += jit::link(*e.from, e.offset, nb);
}

// A block going: its exits into other pages with it (a thread may still be in it: they lead to the dispatch).
void engine::drop_far_exits(jit::native_block &nb) {
    for (const auto &l : nb.links) {
        if (l.physical >> 12 == nb.physical >> 12) continue;
        jit::unlink(nb, l.offset);
        const auto page = far_exits.find(l.physical >> 12);
        if (page == far_exits.end()) continue;
        const auto target = page->second.find((static_cast<u64>(static_cast<u32>(l.ea)) << 32) | l.physical | (nb.sf ? 1ull << 31 : 0));
        if (target == page->second.end()) continue;
        std::erase_if(target->second, [&](const far_exit &e) { return e.from == &nb && e.offset == l.offset; });
        if (target->second.empty()) page->second.erase(target);
        if (page->second.empty()) far_exits.erase(page);
    }
}

// A block that got hot inside a run the loop does not look at (the CI's run after a guard, a block run once
// unpublished): its entry count passed HOT there and would never equal it again, so the block would never be
// compiled (CoD2's audio loop, 2026-12-21: 79,000 entries in the CI). Its next entry, in the loop, leaves hot again.
void engine::rearm_hot(core &c) {
    u32 physical{};
    if (!m.code_page(m.opaque, c, c.regs.pc, physical)) return;
    const u64 key = (static_cast<u64>(static_cast<u32>(c.regs.pc)) << 32) | physical | (c.mode64() ? 1ull << 31 : 0);
    const std::lock_guard held(lock);
    if (auto found = blocks.find(key); found != blocks.end() && !found->second->native_tried && found->second->cells) {
        found->second->cells[0].p.entry.unused = HOT - 1;
        ++stats.hot_rearmed;
    }
}

void engine::run_ci_once(core &c, run_state &rs, block *b) {
    rs.exit = exit_kind::none;
    const i64 b0 = rs.budget;
    enter(c, rs, b->rec.entry, b->rec.cells);
    const u64 r = static_cast<u64>(b0 - rs.budget);
    c.cycles += r;
    tls.hot.chain_instructions += r;
    if (rs.exit == exit_kind::budget) {
        ++tls.hot.budget_exits;
        finish_slice(c, rs);
    } else if ((rs.exit == exit_kind::interp || rs.exit == exit_kind::pc64) && rs.budget > 0) {
        step(c, rs);
    } else if (rs.exit == exit_kind::hot) {
        rearm_hot(c);
    }
}

void *engine::best_p(block *b) {
    if (jit && jit_sync && !jit_sync_hot && !b->native_tried && !charged(b->ea)) {
        b->native_tried = true;
        u32 ended_at = 0;
        const compile_timer timed{compile_ns};
        if (b->keyed) {
            jit::trace t;
            t.keyed = true;
            t.segments.push_back({b->ea, b->physical, b->jit_words, b->jit_io});
            note_compiled(b, jit::compile_trace(jit_layout, t, b->sf, &ended_at, free_layouts()), ended_at);
        } else
            note_compiled(b, jit::compile(jit_layout, b->jit_words, b->jit_io, b->ea, b->physical, b->sf, &ended_at, free_layouts()), ended_at);
    }
    return b->native ? b->native->P() : b->P();
}

// A hot block's compile queued: its inputs copied, so the job shares no lifetime with the block.
std::vector<u64> engine::static_exits(const jit::trace &t, bool sf) {
    const auto wrap = [&](u64 v) { return sf ? v : (v & 0xffffffffull); };
    std::vector<u64> exits;
    for (size_t s = 0; s < t.segments.size(); ++s) {
        const jit::trace_segment &ts = t.segments[s];
        if (ts.words.empty()) continue;
        const u32 word = ts.words.back();
        const u64 cia = wrap(ts.ea + 4ull * (ts.words.size() - 1));
        const u64 follow = s + 1 < t.segments.size() ? t.segments[s + 1].ea : ~0ull;
        const u32 primary = word >> 26;
        const bool aa = word & 2;
        if (primary == 18) {
            const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((word & 0x03fffffc) << 6) >> 6));
            exits.push_back(wrap(aa ? li : cia + li));
        } else if (primary == 16 && !(word & 1)) {
            const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(word & 0xfffc)));
            exits.push_back(wrap(aa ? bd : cia + bd));
            exits.push_back(wrap(cia + 4));
        } else if (primary == 19 && !(word & 1) && (((word >> 1) & 0x3ff) == 16 || ((word >> 1) & 0x3ff) == 528) &&
                   (((word >> 21) & 31) & 0x14) != 0x14) {
            // A conditional bclr or bcctr (beqlr): its fall-through.
            exits.push_back(wrap(cia + 4));
        }
        std::erase(exits, follow);
    }
    std::erase(exits, t.segments.front().ea);
    std::sort(exits.begin(), exits.end());
    exits.erase(std::unique(exits.begin(), exits.end()), exits.end());
    return exits;
}

// A hot block's trace: from its start, the branches followed as X360_PPC_JIT_DESIGN.md
// ("Traces") gives: b to its target; bl to its target, its return address pushed; an
// unconditional blr to the address last pushed; a conditional branch forward on its fall-through
// (predicted not taken); a branch back to the start closes a loop. Anything else ends the trace
// with the branch compiled as a block's. A page's end without a branch goes on to the next page.
// Device instructions end it before them. At most 24 segments and 384 instructions.
// It also ends, by a link, where a trace starts already: followed through those, each instruction of Far Cry 3's first minutes
// stood in 4.0 traces, now in 1.8 (82 MB of code, 35 now, and a quarter less time to make it), and a host is short of code in its
// caches before it is short of jumps (a Zen 2 core there: 45 misses of the second-level cache for code in 1000 instructions;
// the jumps between blocks rose by half). XBOX360_JIT_THROUGH=1 (a test switch): through them, as before.
jit::trace engine::build_trace(core &c, const block &b) {
    jit::trace t;
    const u8 *ram = m.ram(m.opaque);
    if (!ram) return t;
    t.keyed = b.keyed;
    const u64 start = b.ea;
    const auto wrap = [&](u64 v) { return b.sf ? v : (v & 0xffffffffull); };
    std::vector<u64> returns;
    // Whether the trace holds the instruction at `at` already (its segments are runs of them).
    const auto seen = [&](u64 at) {
        return std::ranges::any_of(t.segments, [&](const jit::trace_segment &g) { return at - g.ea < 4 * g.words.size() && !((at - g.ea) & 3); });
    };
    // How hot the block at an address is: -1 no code there, 0 no block, else its entries (a block
    // with native code, or queued for it, the hottest).
    const auto heat = [&](u64 addr) -> int {
        u32 at_physical{};
        if (!m.code_page(m.opaque, c, addr, at_physical)) return -1;
        const u64 key = (static_cast<u64>(static_cast<u32>(addr)) << 32) | at_physical | (b.sf ? 1ull << 31 : 0);
        const auto it = blocks.find(key);
        if (it == blocks.end()) return 0;
        const block &x = *it->second;
        if (x.native && x.native->first) return x.wanted ? first_runs + 2 : std::clamp(first_runs - x.runs, 0, first_runs) + 1;
        if (first_runs && x.native) return first_runs + 2;
        return x.native || x.native_tried ? static_cast<int>(HOT) + 2 : static_cast<int>(x.cells[0].p.entry.unused) + 1;
    };
    // Whether a trace starts at an address already, and the code there is more than a few instructions up to a branch taken
    // always: that much is sooner run here than jumped to.
    static const bool through = test_env("XBOX360_JIT_THROUGH") != nullptr;
    // So is a small function where its return is one the trace expects (`comes_back`): out and back are two jumps, the second by a
    // register. XBOX360_JIT_SMALL=n (a test switch): how small, in instructions.
    static const u32 small = test_env("XBOX360_JIT_SMALL") ? static_cast<u32>(std::strtoul(test_env("XBOX360_JIT_SMALL"), nullptr, 0)) : 16;
    const auto starts_one = [&](u64 addr, bool comes_back = false) {
        constexpr u32 FEW = 8;
        u32 at{};
        if (through || !m.code_page(m.opaque, c, addr, at)) return false;
        const auto it = blocks.find((static_cast<u64>(static_cast<u32>(addr)) << 32) | at | (b.sf ? 1ull << 31 : 0));
        if (it == blocks.end() || !it->second->native || it->second->native->first) return false;
        if (const jit::native_block &there = *it->second->native; comes_back && there.n <= small && !there.segments.empty()) {
            const auto &last = there.segments.back();
            if (last.n && load_be32(ram + last.physical + 4 * (last.n - 1)) == 0x4e800020u) return false; // (blr)
        }
        for (const u32 page = at >> 12, end = at + 4 * FEW; at < end && at >> 12 == page; at += 4) {
            const u32 word = load_be32(ram + at), primary = word >> 26, xo = (word >> 1) & 0x3ff;
            if (primary == 18 || (primary == 19 && (xo == 16 || xo == 528) && ((word >> 21) & 0x14) == 0x14)) return false;
            if (primary == 16 || primary == 17 || primary == 19) break;
        }
        return true;
    };
    u64 ea = start;
    u32 total = 0;
    while (t.segments.size() < 24 && total < 384) {
        u32 physical{};
        if (!m.code_page(m.opaque, c, ea, physical)) break;
        note_built(physical >> 12); // a branch may lead to a page no block was built from
        note_traced(physical >> 12); // before its words are read (holds_code)
        jit::trace_segment seg{ea, physical, {}, {}};
        seg.words.reserve(16), seg.io.reserve(64);
        u64 cia = ea;
        u32 at = physical;
        bool more = false;
        u64 next_ea = 0;
        for (;;) {
            if (total >= 384 || (cia != start && seen(cia)) || (cia == start && total)) break;
            if (cia != start && charged(cia)) break; // the CI's: the trace ends before it
            const u32 word = (u32(ram[at]) << 24) | (u32(ram[at + 1]) << 16) | (u32(ram[at + 2]) << 8) | ram[at + 3];
            const bool io = io_page(at) && io_instructions.count(at) != 0 && io_capable(word);
            seg.words.push_back(word);
            seg.io.push_back(io);
            if (io && m.native_io && free_layouts())
                if (const auto site = io_sites.find(at); site != io_sites.end()) {
                    jit::io_spec s;
                    if (m.native_io(m.opaque, c, site->second.ea, site->second.size, site->second.store, s)) {
                        seg.specs.resize(seg.io.size());
                        seg.specs.back() = s;
                        spec_pages.insert(at >> 12);
                        ++stats.io_specs_made;
                    }
                }
            ++total;
            if (io) break;
            const u32 primary = word >> 26;
            const bool lk = word & 1, aa = word & 2;
            if (primary == 18) { // b, bl
                const u64 li = static_cast<u64>(static_cast<i64>(static_cast<i32>((word & 0x03fffffc) << 6) >> 6));
                const u64 target = wrap(aa ? li : cia + li);
                if (b.keyed && aa) break; // (its target has no key: another chain's)
                if (target == start) {
                    t.loops = !lk;
                    break;
                }
                if (starts_one(target, lk || !returns.empty())) break;
                if (lk && !b.keyed) returns.push_back(wrap(cia + 4)); // (a keyed return's address has the key: not followed)
                next_ea = target;
                more = true;
                break;
            }
            if (primary == 16) { // bc
                const u64 bd = static_cast<u64>(static_cast<i64>(static_cast<i16>(word & 0xfffc)));
                const u64 target = wrap(aa ? bd : cia + bd);
                if (lk || (b.keyed && aa)) break;
                if (target == start) {
                    t.loops = true;
                    break;
                }
                // The side execution has taken: the successor with a block, or the hotter one;
                // where neither shows, forward on the fall-through (not taken).
                const int taken = heat(target), fall = heat(wrap(cia + 4));
                if (taken > fall) next_ea = target, more = true;
                else if (fall > taken || target > cia) next_ea = wrap(cia + 4), more = true;
                if (more && starts_one(next_ea, !returns.empty())) more = false;
                break;
            }
            if (primary == 19) {
                const u32 xo = (word >> 1) & 0x3ff, bo = (word >> 21) & 31;
                if (xo == 16) { // bclr
                    if ((bo & 0x14) == 0x14 && !lk && !returns.empty()) {
                        next_ea = returns.back();
                        returns.pop_back();
                        // A return to the start (a call's return, back round a loop) closes it.
                        if (next_ea == start) t.loops = true;
                        else if (jit::x64_tier() && starts_one(next_ea)) t.return_to = next_ea;
                        else more = true;
                    }
                    break;
                }
                if (xo == 528) break; // bcctr
            }
            if (word >> 26 == HOST_CALL >> 26) break; // hostcall: on where the machine's call sets the pc
            cia = wrap(cia + 4);
            at += 4;
            if (!(at & 0xfff)) {
                // The page's end: on into the next.
                next_ea = cia;
                more = !starts_one(cia);
                break;
            }
        }
        if (seg.words.empty()) break;
        t.segments.push_back(std::move(seg));
        if (!more || t.loops) break;
        ea = next_ea;
    }
    // Side tails (jit::side_tail): each static exit's target not followed, where the code there is
    // a few integer instructions ending in an unconditional b, bclr or bcctr, all in the first
    // segment's page (whose code goes with the block), none the CI's or a device access.
    // XBOX360_JIT_NO_TAILS=1: none, as before 2026-12-12. (The x86-64 tier makes no use of them.)
    static const bool no_tails = jit::x64_tier() || test_env("XBOX360_JIT_NO_TAILS") != nullptr;
    if (!no_tails && !t.segments.empty()) {
        const jit::trace_segment &first = t.segments.front();
        const std::vector<u64> exits = static_exits(t, b.sf);
        for (const u64 target : exits) {
            if ((target >> 12) != (first.ea >> 12)) continue;
            u32 physical{};
            if (!m.code_page(m.opaque, c, target, physical) || (physical >> 12) != (first.physical >> 12)) continue;
            jit::side_tail tail{target, physical, {}};
            bool ended = false;
            for (u32 i = 0; i < jit::SIDE_TAIL_MAX && !ended; ++i) {
                const u64 at_ea = wrap(target + 4ull * i);
                const u32 at = physical + 4 * i;
                if ((at_ea >> 12) != (target >> 12) || charged(at_ea) || (io_page(at) && io_instructions.count(at))) break;
                const u32 word = (u32(ram[at]) << 24) | (u32(ram[at + 1]) << 16) | (u32(ram[at + 2]) << 8) | ram[at + 3];
                const u32 primary = word >> 26, xo = (word >> 1) & 0x3ff, bo = (word >> 21) & 31;
                const bool always = (bo & 0x14) == 0x14, lk = word & 1;
                if ((primary == 18 && !lk) || (primary == 19 && (xo == 16 || xo == 528) && always && !lk)) {
                    tail.words.push_back(word);
                    ended = true;
                } else if (jit::side_tail_body(word)) {
                    tail.words.push_back(word);
                } else {
                    break;
                }
            }
            if (ended) t.tails.push_back(std::move(tail));
        }
        stats.side_tails += t.tails.size();
    }
    return t;
}

// XBOX360_JIT_REGIONS=1[,instructions,blocks,after_calls,callee_instructions]: the limits of the regions made.
static const jit::region::limits &region_limits() {
    static const jit::region::limits most = [] {
        jit::region::limits l;
        u32 after_calls = 1;
        l.callee_instructions = 24;
        if (const char *v = test_env("XBOX360_JIT_REGIONS")) std::sscanf(v, "%*u,%u,%u,%u,%u", &l.instructions, &l.blocks, &after_calls, &l.callee_instructions);
        l.after_calls = after_calls;
        return l;
    }();
    return most;
}

u64 engine::function_start(core &c, u64 ea) {
    const u8 *const ram = m.ram(m.opaque);
    u64 page = ~0ull;
    u32 physical = 0;
    const auto word = [&](u64 at, u32 &op) {
        if (at >> 12 != page) {
            page = at >> 12;
            if (!m.code_page(m.opaque, c, at & ~0xfffull, physical)) return page = ~0ull, false;
        }
        op = load_be32(ram + (physical | static_cast<u32>(at & 0xfff)));
        return true;
    };
    constexpr u32 FAR = 1024, MFLR_R12 = 0x7d8802a6u; // (as functions that call begin; between two there may be a word of zeros)
    u32 op = 0;
    for (u64 at = ea, end = ea - 4ull * FAR; at > end && at > 4; at -= 4) {
        if (called.contains(static_cast<u32>(at)) || (word(at, op) && op == MFLR_R12)) return at;
        if (!word(at - 4, op) || !op) return at;
    }
    return ea;
}

jit::region::found engine::look_region(core &c, const block &b, u64 enter) {
    const u8 *ram = m.ram(m.opaque);
    if (!ram || b.keyed || b.sf) return {};
    const auto block_at = [&](u64 ea, u32 physical) -> const block * {
        const auto it = blocks.find((static_cast<u64>(static_cast<u32>(ea)) << 32) | physical);
        return it == blocks.end() ? nullptr : it->second.get();
    };
    u64 page = ~0ull;
    u32 page_physical = 0;
    bool page_there = false;
    const auto translate = [&](u64 ea, u32 &physical) {
        if (ea >> 12 != page) {
            page = ea >> 12, page_there = m.code_page(m.opaque, c, ea & ~0xfffull, page_physical);
            if (page_there) note_built(page_physical >> 12), note_traced(page_physical >> 12); // before its words are read
        }
        physical = page_physical | static_cast<u32>(ea & 0xfff);
        return page_there;
    };
    // (A device's access, and what is the CI's, end it.)
    const auto read = [&](u64 ea, u32 &op, u32 &physical) {
        if (ea >> 32 || (ea != b.ea && charged(ea)) || !translate(ea, physical)) return false;
        op = load_be32(ram + physical);
        return !(io_page(physical) && io_instructions.contains(physical) && io_capable(op));
    };
    const auto ran = [&](u64 ea) -> u64 {
        u32 physical{};
        if (ea >> 32 || !translate(ea, physical)) return 0;
        const block *const x = block_at(ea, physical);
        if (!x) return 0;
        if (!free_layouts()) return x->native || x->native_tried ? static_cast<u64>(HOT) + 2 : x->cells ? static_cast<u64>(x->cells[0].p.entry.unused) + 1 : 0;
        if (!x->native) return 0;
        return x->native->first && !x->wanted ? static_cast<u64>(std::max(first_runs - x->runs, 0)) + 1 : static_cast<u64>(first_runs) + 1;
    };
    jit::region::found f = jit::region::look(b.ea, region_limits(), read, [&](u64 ea) { return called.contains(static_cast<u32>(ea)); }, ran);
    // Where it has a loop, or ways that meet; one way through is a trace's, which follows calls too.
    if (!f.joined) return {};
    if (enter != ~0ull) {
        const auto at = std::ranges::find(f.places, enter, &jit::region::code::place::ea);
        if (at == f.places.end()) return {};
        at->entry = true;
    }
    return f;
}

jit::trace engine::make_region(const jit::region::found &f, const jit::trace &t, u32 *left_out) {
    const jit::region::unit u = jit::region::build(f, region_limits());
    if (left_out) *left_out = u.left_out;
    bool loop = false, meets = false;
    std::vector<u8> ways(u.blocks.size());
    for (const auto &x : u.blocks) {
        loop |= x.head;
        for (const i32 to : {x.next, x.taken})
            if (to >= 0) meets |= ++ways[static_cast<size_t>(to)] > 1;
    }
    if (u.blocks.size() < 2 || (!loop && !meets) || (t.loops && !loop)) return {};
    // XBOX360_JIT_REGIONS_AT=from,to (hex; a test switch): those that start there alone, each told.
    static const std::pair<u64, u64> only = [] {
        const char *v = test_env("XBOX360_JIT_REGIONS_AT");
        char *end = nullptr;
        const u64 from = v ? std::strtoull(v, &end, 16) : 0;
        return std::pair<u64, u64>{from, end && *end == ',' ? std::strtoull(end + 1, nullptr, 16) : ~0ull};
    }();
    if (f.start < only.first || f.start >= only.second) return {};
    if (only.second != ~0ull) std::fprintf(stderr, "[ppc-jit] region %08llx: %zu blocks, %u instructions\n", static_cast<unsigned long long>(f.start), u.blocks.size(), u.instructions);
    jit::trace r = jit::region::as_trace(u);
    for (auto &seg : r.segments) seg.io.assign(seg.words.size(), false);
    // XBOX360_JIT_REGIONS_KEEP=file (a test): each region as the compiler gets it, for ppc-xenia-tests --regions-from.
    static std::FILE *const keep = test_env("XBOX360_JIT_REGIONS_KEEP") ? std::fopen(test_env("XBOX360_JIT_REGIONS_KEEP"), "wb") : nullptr;
    if (keep) {
        static std::mutex one;
        const std::lock_guard held(one);
        const auto put = [&](const auto &v) { std::fwrite(&v, sizeof v, 1, keep); };
        put(static_cast<u32>(r.segments.size()));
        for (size_t i = 0; i < r.segments.size(); ++i) {
            const auto &g = r.segments[i];
            const auto &x = r.flow[i];
            put(g.ea), put(g.physical), put(static_cast<u32>(g.words.size()));
            std::fwrite(g.words.data(), 4, g.words.size(), keep);
            put(x.taken), put(x.next), put(static_cast<u32>(x.depth | x.head << 8 | x.entry << 16)), put(x.live);
        }
        std::fflush(keep);
    }
    return r;
}

void engine::check_code() {
    const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now - code_checked_at < 1000 || !m.ram) return;
    const std::lock_guard held(lock);
    code_checked_at = now, ++code_looks;
    const u8 *ram = m.ram(m.opaque);
    for (auto &[key, b] : blocks) {
        if (!b->native) continue;
        code_words += b->made_of.size();
        bool planned = false;
        for (const auto &[at, word] : b->made_of) {
            const u32 holds = u32{ram[at]} << 24 | u32{ram[at + 1]} << 16 | u32{ram[at + 2]} << 8 | ram[at + 3];
            if (holds == word) continue;
            // A word of the trace as planned, past the instruction the compile ended before: none of its code is of it.
            if (std::ranges::none_of(b->native->segments, [&](const auto &g) { return at - g.physical < 4 * g.n; })) {
                planned = true;
                continue;
            }
            if (b->differed + 1 == code_looks && ++code_old <= 60)
                std::fprintf(stderr, "[ppc-ci] OLD CODE: the native block at %016llx (physical %08x) (%s, %zu segments) was made of %08x at %08x, where RAM holds %08x for two looks now\n",
                             static_cast<unsigned long long>(b->ea), b->physical, b->native->first ? "its first code" : "a trace", b->native->segments.size(), word, at, holds);
            b->differed = code_looks;
            planned = false;
            break;
        }
        code_planned += planned;
    }
}

void engine::enqueue(core &c, block *b, u64 store_key, jit::region::found around, bool region, u64 enter) {
    note_traced(b->physical >> 12);
    const u64 asked = jobs_told() ? steady_ns() : 0;
    compile_job job{b->serial, store_key, b->ea, b->physical, b->sf, free_layouts(), b->jit_words, b->jit_io};
    if (traces) {
        const u64 looked = steady_ns();
        job.t = build_trace(c, *b);
        const u64 traced = steady_ns();
        stats.trace_look_ns += traced - looked;
        job.traced = !job.t.segments.empty();
        if (regions_on() && region && job.traced) {
            if (!around.runs.empty())
                for (const auto &place : around.places)
                    if (place.entry && place.ea != around.start && place.ea == enter) job.enter = enter;
            job.region = around.runs.empty() ? look_region(c, *b) : std::move(around);
            if (job.t.loops && !job.region.back) job.region = {};
            const u64 took = steady_ns() - traced;
            ++stats.region_looks, stats.region_look_ns += took, stats.region_look_most = std::max(stats.region_look_most, took);
        }
    }
    if (b->keyed && !job.traced) { // (only a trace says it is keyed)
        job.t.keyed = job.traced = true;
        job.t.segments.push_back({b->ea, b->physical, b->jit_words, b->jit_io});
    }
    if (traces) {
        const auto reads = [&](u32 page) {
            if (page != (b->physical >> 12) && std::ranges::find(job.pages, page, &std::pair<u32, u64>::first) == job.pages.end()) job.pages.push_back({page, page_generation[page]});
        };
        for (const auto &seg : job.t.segments) reads(seg.physical >> 12);
        // (Each run of a region's code, its callees' too, with the words it is one of.)
        const auto runs_of = [&](auto &&with) {
            for (const auto &run : job.region.runs) with(run, job.region.words);
            for (const auto &callee : job.region.callees)
                for (const auto &run : callee.runs) with(run, callee.words);
        };
        runs_of([&](const auto &run, const auto &) { reads(run.physical >> 12); });
        job.t.mappings_followed = job.traced && m.follows_mappings && m.follows_mappings(m.opaque, c, b->sf);
        // The pages it runs on into and those it leaves to by a constant address: the first as copied, the second to link to.
        std::vector<std::pair<u64, u32>> leads;
        if (job.t.mappings_followed) {
            std::vector<u64> exits = static_exits(job.t, b->sf);
            if (const auto &last = job.t.segments.back(); !job.t.loops) exits.push_back(zext32(last.ea + 4 * last.words.size())); // (ended by its length)
            if (job.t.return_to != ~0ull) exits.push_back(job.t.return_to);
            for (const u64 ea : exits)
                if (u32 physical{}; ea >> 12 != b->ea >> 12 && m.code_page(m.opaque, c, ea, physical)) job.t.far_exits.push_back({ea, physical});
            // (A region's: where each run of its code goes on, and its branch goes.)
            runs_of([&](const auto &run, const auto &words) {
                const u64 last = run.ea + 4ull * (run.count - 1);
                const auto end = jit::region::detail::ends(words[run.first + run.count - 1], last);
                for (const u64 ea : {last + 4, end.taken})
                    if (u32 physical{}; !(ea >> 32) && ea >> 12 != b->ea >> 12 && m.code_page(m.opaque, c, ea, physical)) job.region_exits.push_back({ea, physical});
            });
            for (const auto &seg : job.t.segments) leads.push_back({seg.ea, seg.physical});
            runs_of([&](const auto &run, const auto &) { leads.push_back({run.ea, run.physical}); });
            leads.insert(leads.end(), job.region_exits.begin(), job.region_exits.end());
            leads.insert(leads.end(), job.t.far_exits.begin(), job.t.far_exits.end());
        }
        // (Its own page's mapping is that it was entered by; not where a region may have a way in on another page: any place there, as
        // region::build makes one behind a call whose callee it has no room for.)
        bool elsewhere = false;
        for (const auto &place : job.region.places) elsewhere |= place.ea >> 12 != b->ea >> 12;
        if (job.t.mappings_followed)
            for (const auto &[ea, physical] : leads) {
                const u32 page = static_cast<u32>(ea) >> 12, holds = (physical >> 12) + 1;
                if (page == static_cast<u32>(b->ea) >> 12 && !elsewhere) continue;
                // (Built from another page there before: no change told of it. Those go now.)
                if (const u32 was = mapping_of(page); was && was != holds) ++stats.mappings_missed, mapping_gone(page, 1);
                run_into_count += !run_into[page].exchange(holds, std::memory_order_seq_cst);
                if (std::find(job.mappings.begin(), job.mappings.end(), std::pair{page, holds}) == job.mappings.end()) job.mappings.push_back({page, holds});
            }
        // Read again now that a change is told of: one since the trace was built is seen here (the machine writes the TLB, then
        // reads mapping_of, with a full barrier between).
        std::atomic_thread_fence(std::memory_order_seq_cst);
        for (const auto &[ea, physical] : leads) {
            if (!job.t.mappings_followed) break;
            u32 now{};
            job.t.mappings_followed = m.code_page(m.opaque, c, ea, now) && now == physical;
        }
        if (!job.t.mappings_followed) job.mappings.clear(), job.t.far_exits.clear(), job.region_exits.clear();
    }
    {
        // Its instructions covered while it waits (the engine's lock is held: the hot exit's).
        std::vector<u32> &mine = pending_cover_of[store_key];
        const auto cover = [&](u32 physical, size_t count) {
            for (size_t i = 0; i < count; ++i)
                if (pending_cover.try_emplace(physical + 4 * static_cast<u32>(i), store_key).second) mine.push_back(physical + 4 * static_cast<u32>(i));
        };
        if (job.traced)
            for (const auto &seg : job.t.segments) cover(seg.physical, seg.words.size());
        else cover(b->physical, b->jit_words.size());
        // (A region's: where its blocks begin.)
        for (size_t r = 0, k = 0; k < job.region.places.size() && r < job.region.runs.size();) {
            const auto &run = job.region.runs[r];
            const u64 ea = job.region.places[k].ea;
            if (ea >= run.ea + 4ull * run.count) ++r;
            else if (++k; ea >= run.ea) cover(run.physical + static_cast<u32>(ea - run.ea), 1);
        }
    }
    if (code_check()) {
        const auto of = [&](u32 physical, const std::vector<u32> &words) {
            for (size_t i = 0; i < words.size(); ++i) job.made_of.push_back({physical + 4 * static_cast<u32>(i), words[i]});
        };
        if (job.traced)
            for (const auto &seg : job.t.segments) of(seg.physical, seg.words);
        else of(b->physical, b->jit_words);
        for (const auto &tail : job.t.tails) of(tail.physical, tail.words);
    }
    {
        const std::lock_guard held(jobs_lock);
        if (asked) {
            job.row = static_cast<u32>(job_rows.size()), job_row_of[store_key] = job.row;
            job_row row{b->ea, asked, steady_ns() - asked};
            for (const auto &seg : job.t.segments) row.instructions += static_cast<u32>(seg.words.size());
            row.before = static_cast<u32>(jobs.size());
            job_rows.push_back(row);
        }
        jobs.push_back(std::move(job));
    }
    const u64 now_queued = queued.fetch_add(1, std::memory_order_release) + 1;
    stats.most_queued = std::max(stats.most_queued, now_queued);
    ++stats.native_queued;
}

bool engine::work_one() {
    compile_job job;
    {
        const std::lock_guard held(jobs_lock);
        if (jobs.empty()) return false;
        // Newest first: what got hot last is what runs now (a boot's thousands of jobs, mostly code that has run its
        // course, ahead of it cost seconds); XBOX360_JIT_FIFO=1: oldest first, as before.
        static const bool fifo = test_env("XBOX360_JIT_FIFO") != nullptr;
        if (fifo) {
            job = std::move(jobs.front());
            jobs.erase(jobs.begin());
        } else {
            job = std::move(jobs.back());
            jobs.pop_back();
        }
    }
    queued.fetch_sub(1, std::memory_order_acq_rel);
    const u64 begun = job.row != ~0u ? steady_ns() : 0;
    u32 ended_at = 0;
    std::unique_ptr<jit::native_block> nb;
    u32 region_blocks = 0, region_instructions = 0, left_out = 0;
    {
        const compile_timer timed{compile_ns};
        // XBOX360_JIT_SLOW_MS=n (a test switch): each compile that took that long, told.
        static const char *slow_env = test_env("XBOX360_JIT_SLOW_MS");
        const auto slow_from = slow_env ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (!job.region.runs.empty())
            if (jit::trace r = make_region(job.region, job.t, &left_out); !r.segments.empty()) {
                if (left_out) regions_cut.fetch_add(1, std::memory_order_relaxed), regions_left_out.fetch_add(left_out, std::memory_order_relaxed);
                if (job.enter != ~0ull && std::ranges::none_of(r.segments, [&](const auto &g) { return g.ea == job.enter; })) regions_past.fetch_add(1, std::memory_order_relaxed);
                r.mappings_followed = job.t.mappings_followed, r.far_exits = std::move(job.region_exits);
                nb = jit::compile_trace_x64(jit_layout, r, job.sf, &ended_at, job.free_layout);
                if (nb) {
                    region_blocks = static_cast<u32>(r.segments.size());
                    for (const auto &seg : r.segments) region_instructions += static_cast<u32>(seg.words.size());
                    if (code_check()) {
                        job.made_of.clear();
                        for (const auto &seg : r.segments)
                            for (size_t i = 0; i < seg.words.size(); ++i) job.made_of.push_back({seg.physical + 4 * static_cast<u32>(i), seg.words[i]});
                    }
                } else regions_refused.fetch_add(1, std::memory_order_relaxed);
            }
        if (!nb)
            nb = job.traced ? jit::compile_trace(jit_layout, job.t, job.sf, &ended_at, job.free_layout)
                            : jit::compile(jit_layout, job.words, job.io, job.ea, job.physical, job.sf, &ended_at, job.free_layout);
        if (slow_env) {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - slow_from).count();
            size_t words = job.words.size();
            for (const auto &seg : job.t.segments) words += seg.words.size();
            if (ms >= std::atof(slow_env))
                std::fprintf(stderr, "[ci-job] slow: %08llx (%s, %zu segments, %zu words in): %.1f ms, %s, %u instructions\n",
                             static_cast<unsigned long long>(job.ea), job.traced ? "a trace" : "a block", job.t.segments.size(), words, ms,
                             nb ? "native code" : "nothing", nb ? nb->n : 0u);
        }
        if (job_watched(job.ea)) {
            std::fprintf(stderr, "[ci-job] %08llx compiled (%s, %zu segments): %s, %u instructions, ends before %08x\n",
                         static_cast<unsigned long long>(job.ea), job.traced ? "a trace" : "the block's words", job.t.segments.size(),
                         nb ? "native code" : "nothing", nb ? nb->n : 0u, ended_at);
        }
    }
    {
        const std::lock_guard held(jobs_lock);
        done.push_back({job.serial, job.store_key, std::move(nb), ended_at, std::move(job.pages), std::move(job.mappings), std::move(job.made_of), job.row, region_blocks, region_instructions});
        if (begun) job_rows[job.row].begun = begun, job_rows[job.row].made = steady_ns();
    }
    any_done.store(true, std::memory_order_release);
    return true;
}

// The finished compiles attached to their blocks, where these are still the ones compiled. The
// entry counts are set just below HOT: each context's next CI entry of the block leaves the chain
// once more, and that thread (in that context) publishes the native code.
void engine::adopt() {
    std::vector<compile_done> ready;
    {
        const std::lock_guard held(jobs_lock);
        ready.swap(done);
        any_done.store(false, std::memory_order_relaxed);
    }
    const std::lock_guard held(lock);
    for (compile_done &d : ready) {
        if (auto covered = pending_cover_of.find(d.store_key); covered != pending_cover_of.end()) {
            for (const u32 at : covered->second)
                if (auto it = pending_cover.find(at); it != pending_cover.end() && it->second == d.store_key) pending_cover.erase(it);
            pending_cover_of.erase(covered);
        }
        auto found = blocks.find(d.store_key);
        bool pages_changed = false;
        for (const auto &[page, generation] : d.pages) pages_changed |= page_generation[page] != generation;
        for (const auto &[page, holds] : d.mappings) pages_changed |= mapping_of(page) != holds;
        // Built for the other layout (free running started or stopped since it was queued): dropped.
        const bool other_layout = d.nb && d.nb->free_layout != free_layouts();
        if (found == blocks.end() || found->second->serial != d.serial || (found->second->native && !found->second->native->first) || pages_changed || other_layout) {
            if (job_watched(d.store_key >> 32))
                std::fprintf(stderr, "[ci-job] %08llx dropped: block %s, serial %s, native already %d, pages changed %d, other layout %d\n",
                             static_cast<unsigned long long>(d.store_key >> 32), found == blocks.end() ? "gone" : "there",
                             found != blocks.end() && found->second->serial != d.serial ? "rebuilt" : "same",
                             found != blocks.end() && found->second->native != nullptr, pages_changed, other_layout);
            ++stats.native_stale;
            continue;
        }
        if (job_watched(d.store_key >> 32))
            std::fprintf(stderr, "[ci-job] %08llx adopted: %s\n", static_cast<unsigned long long>(d.store_key >> 32), d.nb ? "native code attached" : "nothing to attach");
        block *b = found->second.get();
        // A trace through other pages: dropped with its block when one of them changes.
        if (d.nb)
            for (const auto &[page, generation] : d.pages) trace_cover[page].insert(d.store_key);
        if (d.nb)
            for (const auto &[page, holds] : d.mappings)
                if (page != static_cast<u32>(b->ea) >> 12) runs_into[page].insert(d.store_key);
        const bool made = d.nb != nullptr;
        if (d.region_blocks) {
            ++stats.regions, stats.region_blocks += d.region_blocks, stats.region_instructions += d.region_instructions;
            // Its blocks' own first code counts from anew: what comes there now comes from outside of it.
            for (const auto &g : d.nb->segments) {
                if (g.n) region_places[g.physical] = d.store_key;
                if (const auto at = blocks.find((static_cast<u64>(static_cast<u32>(g.ea)) << 32) | g.physical); at != blocks.end() && at->second->native && at->second->native->first && !at->second->wanted)
                    at->second->runs = first_runs;
            }
        }
        auto ways_in = made ? std::move(d.nb->ways_in) : std::vector<std::unique_ptr<jit::native_block>>{};
        note_compiled(b, std::move(d.nb), d.ended_at);
        // Where a region's calls return: its way in there the block's code, in place of the first compile's. It goes with the
        // region, so with each of its pages.
        for (auto &way : ways_in) {
            const u64 key = (static_cast<u64>(static_cast<u32>(way->ea)) << 32) | way->physical;
            const auto at = blocks.find(key);
            if (at == blocks.end() || (at->second->native && !at->second->native->first)) continue;
            block *const x = at->second.get();
            trace_cover[b->physical >> 12].insert(key);
            for (const auto &[page, generation] : d.pages) trace_cover[page].insert(key);
            for (const auto &[page, holds] : d.mappings) runs_into[page].insert(key);
            x->native_tried = x->wanted = true, x->runs = std::numeric_limits<i32>::max();
            jit::set_cells(*way, x->cells.get());
            if (x->native) {
                for (const auto &[from, offset] : x->linked) jit::link(*from, offset, *way);
                x->linked = {};
                jit::lead_on(*x->native, *way, true);
                x->led = std::move(x->native);
            }
            x->native = std::move(way);
            link_native(x);
            if (x->cells) x->cells[0].p.entry.unused = HOT - 1; // (its next entry by the CI's cells publishes it)
            b->native->ways_at.push_back(key);
            ++stats.region_ways_in;
        }
        if (made) b->made_of = std::move(d.made_of), b->differed = 0; // (refused: its first code stays, of the words it was made of)
        if (d.row != ~0u && made) {
            const std::lock_guard rows(jobs_lock);
            job_rows[d.row].attached = steady_ns(), job_rows[d.row].entries = b->cells ? b->cells[0].p.entry.unused - HOT : 0;
        }
        if (b->native && b->cells) b->cells[0].p.entry.unused = HOT - 1;
    }
}

void engine::write_jobs() {
    const std::lock_guard rows(jobs_lock);
    if (FILE *f = std::fopen(test_env("XBOX360_JIT_JOBS"), "w")) {
        for (const job_row &j : job_rows)
            std::fprintf(f, "%llx %llu %llu %llu %llu %llu %llu %u %u %u\n", static_cast<unsigned long long>(j.ea), static_cast<unsigned long long>(j.asked), static_cast<unsigned long long>(j.read),
                         static_cast<unsigned long long>(j.begun), static_cast<unsigned long long>(j.made), static_cast<unsigned long long>(j.attached), static_cast<unsigned long long>(j.published),
                         j.instructions, j.entries, j.before);
        std::fclose(f);
        std::fprintf(stderr, "[ppc ci] %zu traces' ways told\n", job_rows.size());
    }
}

// The JIT's layout from a real core and run state, as engine::run takes it (and a test harness):
// every field's offset, the exits, the helpers; ready where each field is within its access's
// reach and the host gave a code pool (else it says why).
jit::layout make_layout(core &c, run_state &rs, bool guards, bool census, bool profile) {
    const auto at = [&](const void *field) {
        return static_cast<u32>(reinterpret_cast<const u8 *>(field) - reinterpret_cast<const u8 *>(&c));
    };
    const auto rs_at = [&](const void *field) {
        return static_cast<u32>(reinterpret_cast<const u8 *>(field) - reinterpret_cast<const u8 *>(&rs));
    };
    jit::layout L{};
    L.gpr = at(&c.regs.gpr[0]), L.pc = at(&c.regs.pc), L.lr = at(&c.regs.lr), L.ctr = at(&c.regs.ctr), L.msr = at(&c.regs.msr);
    L.crf = at(&c.regs.crf[0]), L.xer = at(&c.regs.xer), L.shared = at(&c.shared);
    L.tb = static_cast<u32>(reinterpret_cast<const u8 *>(&c.shared->tb) - reinterpret_cast<const u8 *>(c.shared));
    L.tb_seen = at(&c.tb_seen);
    L.fpr = at(&c.regs.fpr[0]), L.fpscr = at(&c.regs.fpscr), L.vr = at(&c.regs.vr[0]);
    L.vscr = at(&c.regs.vscr);
    if (L.vscr % 4 || L.vscr >= 16384) L.vscr = 0;
    L.reserve_ea = at(&c.regs.reserve_ea), L.reserve_value = at(&c.regs.reserve_value), L.reserved = at(&c.regs.reserved);
    L.dsisr = at(&c.regs.dsisr), L.dar = at(&c.regs.dar), L.dec = at(&c.regs.dec), L.srr0 = at(&c.regs.srr0);
    L.srr1 = at(&c.regs.srr1), L.sprg = at(&c.regs.sprg[0]), L.pvr = at(&c.pvr), L.hsprg = at(&c.regs.hsprg[0]);
    L.hsrr0 = at(&c.regs.hsrr0), L.hsrr1 = at(&c.regs.hsrr1);
    L.hrmor_staged = static_cast<u32>(reinterpret_cast<const u8 *>(&c.shared->hrmor_staged) - reinterpret_cast<const u8 *>(c.shared));
    if (L.shared % 8) L.hrmor_staged = ~0u;
    L.tlb_access = at(&c.regs.tlb_access[0]);
    if (L.tlb_access % 8) L.tlb_access = 0;
    if (!(L.shared % 8)) {
        const auto sh_at = [&](const void *field) {
            return static_cast<u32>(reinterpret_cast<const u8 *>(field) - reinterpret_cast<const u8 *>(c.shared));
        };
        L.sh_hid = sh_at(&c.shared->hid[0]), L.sh_lpcr = sh_at(&c.shared->lpcr), L.sh_lpidr = sh_at(&c.shared->lpidr);
        L.sh_tscr = sh_at(&c.shared->tscr), L.sh_ttr = sh_at(&c.shared->ttr);
    }
    // Only fields the scaled forms reach (a word or doubleword below 16 KB, a byte below 4 KB).
    for (u32 *f : {&L.reserve_ea, &L.reserve_value, &L.dsisr, &L.dar, &L.srr0, &L.srr1, &L.sprg, &L.hsprg, &L.hsrr0, &L.hsrr1})
        if (*f % 8 || *f >= 16384) *f = 0;
    for (u32 *f : {&L.dec, &L.pvr})
        if (*f % 4 || *f >= 16384) *f = 0;
    if (L.reserved >= 4096 || !L.reserve_ea || !L.reserve_value) L.reserve_ea = L.reserve_value = L.reserved = 0;
    L.guards = guards && L.fpr + 256 < 32768 && L.fpscr < 16384 && L.vr + 128 * 16 < 65536;
    L.rs_budget = rs_at(&rs.budget), L.rs_aperture = rs_at(&rs.aperture), L.rs_window = rs_at(&rs.window);
    L.rs_exit = rs_at(&rs.exit), L.rs_fold = rs_at(&rs.fold), L.rs_fold_pc = rs_at(&rs.fold_pc);
    L.rs_spill = rs_at(&rs.spill[0]);
    L.rs_thread = rs_at(&rs.thread);
    L.rs_native = rs_at(&rs.native);
    L.rs_calls = rs_at(&rs.calls[0]);
    L.rs_count = rs_at(&rs.count);
    if (const char *dc = test_env("XBOX360_DEVICE_CYCLES")) device_cycles = static_cast<u32>(std::strtoul(dc, nullptr, 10));
    device_cycles = std::min<u32>(device_cycles, 4095);
    L.device_cycles = device_cycles;
    L.census = census && L.rs_native % 8 == 0 && L.rs_native < 32768 && jit::executions_offset() % 8 == 0 &&
               jit::executions_offset() < 32768 && L.rs_calls % 8 == 0 && L.rs_calls + 32 < 32768 &&
               jit::rounds_offset() % 8 == 0 && jit::rounds_offset() < 32768;
    L.profile_pc = at(&c.profile_pc);
    L.irq_hint = at(&c.irq_hint);
    // XBOX360_JIT_EE_EXIT=1: native mtmsrd leaves at every EE set, as before the hint.
    if (L.irq_hint >= 4096 || test_env("XBOX360_JIT_EE_EXIT")) L.irq_hint = 0;
    // XBOX360_NO_SPIN_YIELD=1: native code never leaves at the spin hint.
    L.spin_yield = at(&c.spin_yield);
    if (L.spin_yield >= 4096 || test_env("XBOX360_NO_SPIN_YIELD")) L.spin_yield = 0;
    // Noted only for the machine's real-time report (XBOX360_RT_STATS): without it the hints compile to nothing.
    L.smt_priority = test_env("XBOX360_RT_STATS") ? at(&c.smt_priority) : 0;
    if (L.smt_priority >= 4096) L.smt_priority = 0;
    L.leave = at(&c.leave_ask);
    // XBOX360_RETURN_NOTES=1: a return jumps to the code its call noted; =2: checked against the aperture too. Otherwise by the
    // aperture: the notes' code, ~50 bytes a call, cost a host of 4 MB L3 3% more cycles a picture in Tomb Raider than they saved.
    if (const char *notes = test_env("XBOX360_RETURN_NOTES"); notes && notes[0] != '0' && jit::x64_tier() && jit::by_table_stub())
        L.notes = at(&c.notes[0]), L.note_at = at(&c.note_at);
    L.profile = profile && L.profile_pc % 4 == 0 && L.profile_pc < 16384;
    if (profile && !L.profile) std::fprintf(stderr, "[ppc-jit] XBOX360_GUEST_PROFILE: core::profile_pc out of reach (%u)\n", L.profile_pc);
    L.exit_budget = static_cast<u8>(exit_kind::budget), L.exit_pc64 = static_cast<u8>(exit_kind::pc64);
    if (engine::in_place()) L.go_pc64 = engine::go_pc64_p(), L.go_ee = engine::go_ee_p();
    // Mode changes in native code. XBOX360_JIT_MODES=0 (a test switch): the cached interpreter's, through C. Not where each is
    // to be seen (the hypervisor call trace, the TLB's census).
    L.interrupts_taken = at(&c.interrupts_taken);
    L.sh_lpcr_now = static_cast<u32>(reinterpret_cast<const u8 *>(&c.shared->lpcr) - reinterpret_cast<const u8 *>(c.shared));
    L.rs_ram = rs_at(&rs.ram), L.rs_m = rs_at(&rs.m), L.rs_at = rs_at(&rs.at), L.rs_left_op = rs_at(&rs.left_op);
    L.th_key = offsetof(engine_thread_state, key), L.th_aperture = offsetof(engine_thread_state, aperture);
    L.th_window = offsetof(engine_thread_state, window), L.th_active = offsetof(engine_thread_state, active);
    L.th_last = offsetof(engine_thread_state, last), L.th_native_modes = offsetof(engine_thread_state, hot) + offsetof(hot_counters, native_modes);
    L.th_kicked = offsetof(engine_thread_state, kicked);
    L.fp_off_bits = rn_off() ? 7 : 4;
#if defined(__aarch64__) || defined(__x86_64__)
    if (!rn_off()) L.th_rounding = offsetof(engine_thread_state, rounding), L.th_fpcr = offsetof(engine_thread_state, fpcr);
#endif
    L.irq_pending = at(&c.irq_pending), L.irq_priority = at(&c.irq_priority), L.irq_counts = at(&c.irq_counts), L.dec_pending = at(&c.dec_pending);
    L.contexts_moved = &host_mmu::contexts_moved_step(), L.context_clock = &host_mmu::context_use_clock();
    L.go_mode = engine::go_mode_p();
    static_assert(sizeof(bool) == 1 && offsetof(run_state, fold_pc) == offsetof(run_state, fold) + 1 && offsetof(jit::mode_entry, fold_pc) == offsetof(jit::mode_entry, fold) + 1);
    if (engine::in_place() && L.guards && !L.census && L.srr0 && L.srr1 && L.hsrr0 && L.hsrr1 && L.vscr && L.hrmor_staged != ~0u && !c.hv_trace &&
        !tlb_census_on.load(std::memory_order_relaxed) && !test_env("XBOX360_EXC_LOG") &&
        !(test_env("XBOX360_JIT_MODES") && test_env("XBOX360_JIT_MODES")[0] == '0'))
        L.modes = at(&c.modes);
    L.exit_ee = static_cast<u8>(exit_kind::ee), L.exit_interp = static_cast<u8>(exit_kind::interp);
    L.exit_event = static_cast<u8>(exit_kind::yield);
    L.exit_mode = static_cast<u8>(exit_kind::mode);
    L.io_access = reinterpret_cast<void *>(&jit_io_access);
    L.io_access_on = reinterpret_cast<void *>(&jit_io_access_on);
    L.read_tb = reinterpret_cast<void *>(&jit_read_tb);
    // Every field within the unsigned-offset reach of its access, and the code pool there.
    const bool reach = L.gpr + 256 < 32768 && L.pc < 32768 && L.lr < 32768 && L.ctr < 32768 && L.crf + 8 < 4096 &&
                       L.xer < 16384 && L.rs_window < 32768 && L.rs_exit < 4096;
    L.ready = reach && jit::code_pool_ready() && jit::ret_stub() && jit::entry_stub() && jit::unwind_stub();
    if (!L.ready)
        std::fprintf(stderr, "[ppc-jit] off: %s (gpr %u pc %u lr %u ctr %u crf %u xer %u; rs window %u exit %u)\n",
                     reach ? "no code pool from the host" : "a field out of reach", L.gpr, L.pc, L.lr, L.ctr, L.crf,
                     L.xer, L.rs_window, L.rs_exit);
    return L;
}

u64 engine::run(core &c, u64 budget) {
    // This thread's state for another engine (the last machine's) dropped: started from scratch.
    if (tls.for_engine != engine_serial) {
        tls = engine_thread_state{};
        tls.for_engine = engine_serial;
    }
    run_state &rs = context_run_state(engine_serial);
    rs = run_state{};
    rs.thread = &tls;
    rs.budget = static_cast<i64>(budget);
    if (auto &mine = noting[c.regs.pir & 7]; mine.load(std::memory_order_relaxed) != &c) mine.store(&c, std::memory_order_release);
    if (++tls.hot.unmerged >= 64) merge_hot();
    tls.left_at = 0; // (between runs is the machine's: turns, sleeps)
    ++tls.hot.runs;
    tls.hot.run_budget += budget;
    // A kick that came since the last run looked (between chunks: the thread's turn, a sleep) is
    // kept: this run ends at once, and the turn looks again. Cleared here, a timer's or an
    // interrupt's kick landing after the turn's look was lost, and free running's native code,
    // which charges nothing, then ran on with nothing armed.
    tls.forfeit = 0;
    tls.free = jit && free_layouts();
    disarm();
    // The cached interpreter's kicks too (no JIT: x86-64 hosts, XBOX360_NO_JIT): its cells charge the run state's budget,
    // which a kick takes, so the chain leaves at its next block. Without it a kick armed event pages it has none of, and
    // a running thread saw its interrupt only when its chain ended by itself.
    if (!g_jit_guards.kick_budget && (!jit || !test_env("XBOX360_JIT_KICK_PAGES"))) g_jit_guards.kick_budget = &engine::kick_budget;
    g_jit_guards.describe = &engine::describe;
    if (jit && !jit_layout.ready) {
        jit_layout = make_layout(c, rs, guards_attached, census, profile);
        jit_layout.spin_pause = std::min<u32>(spin_pause, 64);
        if (!jit_layout.ready) jit = false;
    }
    while (rs.budget > 0 && !c.stopped && !c.suspended) {
        // Free running, EE set by a chain's interpreter cell (rfid, mtmsr): the machine asked now,
        // as the interpreter asks after the instruction, not at the next chunk (whose end only a
        // timer or a kick makes now that native code charges nothing).
        if (free_running && c.ee_check) [[unlikely]] {
            c.ee_check = false;
            if (c.mem.external_check) c.mem.external_check(c.mem.ctx, c);
            if (c.stopped) break;
        }
        if (!shared) {
            natives_gone.fetch_add(1, std::memory_order_acq_rel);
            if (!graveyard.empty()) forget_returns();
            graveyard.clear();
        }
        if (any_done.load(std::memory_order_acquire)) adopt();
        if (code_check()) [[unlikely]] check_code();
        if (specs_stale.load(std::memory_order_acquire)) [[unlikely]] {
            const std::lock_guard held(lock);
            if (specs_stale.exchange(false, std::memory_order_acq_rel) && !spec_pages.empty()) forget_io_specs();
        }
        if (rebuild_page != ~0u) {
            const std::lock_guard held(lock);
            if (rebuild_page != ~0u) {
                invalidate_page(rebuild_page, gone::REBUILD);
                rebuild_page = ~0u;
                ++stats.io_rebuilds;
            }
        }
        const u64 pc = c.regs.pc;
        const u64 key = m.key(m.opaque, c);
        engine_thread_state &mine = tls;
        mine.self = this;
        if (mine.epoch != epoch.load(std::memory_order_acquire)) {
            mine.epoch = epoch.load(std::memory_order_acquire);
            mine.key = ~0ull;
        }
        if (key != mine.key) {
            mine.aperture = m.select(m.opaque, key);
            mine.window = mine.aperture && m.window ? m.window(m.opaque) : nullptr;
            if (!mine.window) mine.aperture = nullptr;
            mine.key = key;
            ++tls.hot.contexts;
            ++tls.hot.switches_by_thread[c.regs.pir & 7];
        }
        notes_with_contexts(c, jit_layout.contexts_moved);
        // The window as the layer has it now: it can move between its views after the selection.
        if (mine.aperture && m.window) mine.window = m.window(m.opaque);
        u8 *const aperture = mine.window ? mine.aperture : nullptr, *const window = mine.window;
        // A PC above 4 GB: a key folded (its low word dispatched, the PC kept), else the interpreter's.
        // Asked only in real mode, where it matters (machine::fold_keys).
        // Data: the gate at every entry, whatever the mode now, as a chain entered in translated
        // mode reaches real mode inside it (the kernel's call into the hypervisor, a TLB miss's
        // interrupt) and folds() checks real mode at each access; asked only in real mode (to
        // 2026-12-12), the hypervisor's keyed data so reached never folded (Mirror's Edge's page
        // zeroing, 0x3D0). PCs: only where the chain is entered in real mode, as before.
        rs.fold = m.fold_keys && m.fold_keys(m.opaque, c);
        rs.fold_pc = rs.fold && (~c.regs.msr & (MSR_IR | MSR_DR));
        const bool folded = (pc >> 32) && folds(pc, c.regs.msr, MSR_IR, &rs);
        if (!aperture || ((pc >> 32) && !folded) || (pc & 3)) {
            if (!step(c, rs)) break;
            continue;
        }
        tls.hot.folded_entries += folded;
        rs.aperture = aperture;
        rs.window = window;
        rs.ram = m.ram(m.opaque);
        rs.m = &m;
        rs.exit = exit_kind::none;
        rs.left_op = 0;
        mine.active = &rs;
        // A kick while the loop was outside a chain: the run ends here.
        if (jit::word_kicks && jit::leave_asked(c)) mine.kicked = true;
        if (mine.kicked && !mine.forfeit) {
            mine.kicked = false;
            disarm();
            ++tls.hot.event_exits;
            break;
        }
        // Rule 4's test (XBOX360_JIT_UNMAP_EVERY=n): every nth chain the windows' mappings dropped,
        // so native accesses fault everywhere (with XBOX360_JIT_FAULT_SLOW_EVERY, some take the
        // slow path).
        static const u64 unmap_every = test_env("XBOX360_JIT_UNMAP_EVERY") ? std::strtoull(test_env("XBOX360_JIT_UNMAP_EVERY"), nullptr, 10) : 0;
        static u64 chain_count = 0;
        if (unmap_every && ++chain_count % unmap_every == 0) {
            PPC::host_mmu::invalidate_all();
            mine.key = ~0ull;
            continue;
        }
        void *const *p = *reinterpret_cast<void *const *const *>(aperture + (static_cast<u64>(static_cast<u32>(pc)) << 1));
        const i64 before = rs.budget;
        if (profile) c.profile_pc = static_cast<u32>(pc);
        // A window fault the CI cannot finish there comes back here, rs set for an exit.
        mine.entered_code = p[-1];
        mine.entered_pc = pc;
        if (exit_census && mine.left_at) tls.hot.between_ticks += host_ticks() - mine.left_at;
        enter(c, rs, reinterpret_cast<handler>(p[-1]), reinterpret_cast<const cell *>(p[-2]));
        if (exit_census) mine.left_at = host_ticks();
        ++tls.hot.chains_ended[static_cast<u8>(rs.exit) & 15];
        if (exit_census) {
            if (rs.exit == exit_kind::mode || rs.exit == exit_kind::ee) note_mode_exit(rs.left_op);
            // Where the others happened, by kind: the PC each left at.
            note_place(rs.exit, c.regs.pc, pc);
        }
        if (jit::word_kicks && jit::leave_asked(c)) mine.kicked = true;
        if (mine.kicked) {
            // A kick took the budget: what it took back, and out (the chain left at its next charge,
            // or at whatever exit it was making, which the next run takes up from the pc).
            rs.budget += mine.forfeit;
            mine.forfeit = 0;
            mine.kicked = false;
            if (mine.armed) {
                const u64 out = host_ticks();
                disarm();
                ++tls.hot.armed_kicks;
                tls.hot.disarm_ticks += host_ticks() - out;
            }
            const u64 ran = static_cast<u64>(before - rs.budget);
            c.cycles += ran;
            tls.hot.chain_instructions += ran;
            ++tls.hot.event_exits;
            // The chain was leaving hot when the kick came: taken up again (the next run enters the block past HOT).
            if (rs.exit == exit_kind::hot) rearm_hot(c);
            break;
        }
        const u64 ran = static_cast<u64>(before - rs.budget);
        c.cycles += ran;
        tls.hot.chain_instructions += ran;
        if (tell_chains) std::fprintf(stderr, "[ci chain] t%u: ran %llu, exit %u at %llx lr %llx, %lld left, %llu interrupts\n", static_cast<unsigned>(c.regs.pir), static_cast<unsigned long long>(ran), static_cast<unsigned>(rs.exit),
                                      static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.lr), static_cast<long long>(rs.budget), static_cast<unsigned long long>(c.interrupts_taken));
        switch (rs.exit) {
            case exit_kind::miss: {
                ++tls.hot.misses;
                // A chain that spent the slice to exactly 0 and then dispatched to a miss: the slice
                // ends here, as the interpreter's does (no instruction past it: a page that does not
                // translate would have its fetch's ISI taken a slice early). The next slice misses
                // again and builds.
                if (rs.budget <= 0) break;
                const u64 at = c.regs.pc;
                u32 physical{};
                const bool sf = c.mode64();
                if (!m.code_page(m.opaque, c, at, physical)) {
                    ++tls.hot.misses_stepped;
                    if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                    break;
                }
                const u64 store_key = (static_cast<u64>(static_cast<u32>(at)) << 32) | physical | (sf ? 1ull << 31 : 0);
                block *b = nullptr;
                bool published = false;
                {
                    const std::lock_guard held(lock);
                    if (auto found = blocks.find(store_key); found != blocks.end()) b = found->second.get(), ++stats.misses_found;
                    else b = build_best(c, at, physical, sf), ++stats.misses_built;
                    published = b && m.publish(m.opaque, static_cast<u32>(at), physical, best_p(b));
                    if (!published) ++stats.misses_unpublished;
                }
                if (b && !published && !b->cells) {
                    // (Native from its first run: the CI's in its place, to be entered by hand.)
                    const std::lock_guard held(lock);
                    invalidate_page(physical >> 12, gone::REBUILD);
                    b = build(c, at, physical, sf);
                }
                if (!published) {
                    // Not publishable: run it once from here.
                    if (!b) {
                        if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                        break;
                    }
                    rs.exit = exit_kind::none;
                    const i64 b0 = rs.budget;
                    enter(c, rs, b->rec.entry, b->rec.cells);
                    const u64 r = static_cast<u64>(b0 - rs.budget);
                    c.cycles += r;
                    tls.hot.chain_instructions += r;
                    if (rs.exit == exit_kind::budget) {
                        ++tls.hot.budget_exits;
                        finish_slice(c, rs);
                    } else if ((rs.exit == exit_kind::interp || rs.exit == exit_kind::pc64) && rs.budget > 0) {
                        if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                    } else if (rs.exit == exit_kind::hot) {
                        rearm_hot(c);
                    }
                }
                break;
            }
            case exit_kind::budget: {
                ++tls.hot.budget_exits;
                finish_slice(c, rs);
                break;
            }
            // The instruction the chain stopped at runs in the interpreter, if the slice has room
            // (else the next slice starts with it).
            case exit_kind::interp:
                ++tls.hot.interp_exits;
                ++tls.hot.exits_by_thread[c.regs.pir & 7];
                if (exit_census) note_exit(c.regs.pc, census_word(c, c.regs.pc));
                if (ci_watched(c.regs.pc)) {
                    // Watched: the block at the exit, and what the aperture holds for it now.
                    u32 physical{};
                    const bool page = m.code_page(m.opaque, c, c.regs.pc, physical);
                    const u64 key = (static_cast<u64>(static_cast<u32>(c.regs.pc)) << 32) | physical | (c.mode64() ? 1ull << 31 : 0);
                    const std::lock_guard held(lock);
                    const auto found = page ? blocks.find(key) : blocks.end();
                    block *b = found != blocks.end() ? found->second.get() : nullptr;
                    void *const *slot = rs.aperture ? *reinterpret_cast<void *const *const *>(rs.aperture + (static_cast<u64>(static_cast<u32>(c.regs.pc)) << 1)) : nullptr;
                    {
                        const auto nf = by_code.find(reinterpret_cast<uintptr_t>(mine.entered_code));
                        std::fprintf(stderr, "[ci-watch]   the chain was entered at %08llx: %s", static_cast<unsigned long long>(mine.entered_pc),
                                     nf != by_code.end() ? "native code" : "the CI's cells");
                        if (nf != by_code.end()) std::fprintf(stderr, " (%u instructions, %zu segments, %zu sites)", nf->second->n, nf->second->segments.size(), nf->second->sites.size());
                        std::fprintf(stderr, "\n");
                    }
                    std::fprintf(stderr, "[ci-watch] interp exit %08llx: msr %llx fpscr %x; block %s, native %d, tried %d, count %u; aperture %s\n",
                                 static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(c.regs.msr), c.regs.fpscr,
                                 b ? "built" : "none", b && b->native, b && b->native_tried, b && b->cells ? b->cells[0].p.entry.unused : 0u,
                                 !b ? "-" : b->native && slot == b->native->P() ? "native" : slot == b->P() ? "the CI's" : "other");
                    // The blocks that end at it (their cells, then an interpreter cell here).
                    if (page) {
                        if (auto bp = by_page.find(physical >> 12); bp != by_page.end())
                            for (block *x : bp->second)
                                if (x != b && x->physical + 4 * x->n == physical) {
                                    void *const *xs = rs.aperture ? *reinterpret_cast<void *const *const *>(rs.aperture + (static_cast<u64>(static_cast<u32>(x->ea)) << 1)) : nullptr;
                                    const auto cov = pending_cover.find(x->physical);
                                    std::fprintf(stderr, "[ci-watch]   ending here: block %08llx (%u instructions), native %d, tried %d, count %u, covered %s; aperture %s\n",
                                                 static_cast<unsigned long long>(x->ea), x->n, x->native != nullptr, x->native_tried, x->cells ? x->cells[0].p.entry.unused : 0u,
                                                 cov != pending_cover.end() ? "yes" : "no",
                                                 x->native && xs == x->native->P() ? "native" : xs == x->P() ? "the CI's" : "other");
                                }
                    }
                    // The instruction before's block too (a loop's head just before a watched exit).
                    const u64 prev = c.regs.pc - 4;
                    u32 pphys{};
                    if (m.code_page(m.opaque, c, prev, pphys)) {
                        const u64 pkey = (static_cast<u64>(static_cast<u32>(prev)) << 32) | pphys | (c.mode64() ? 1ull << 31 : 0);
                        const auto pf = blocks.find(pkey);
                        block *pb = pf != blocks.end() ? pf->second.get() : nullptr;
                        void *const *pslot = rs.aperture ? *reinterpret_cast<void *const *const *>(rs.aperture + (static_cast<u64>(static_cast<u32>(prev)) << 1)) : nullptr;
                        std::fprintf(stderr, "[ci-watch]   before it %08llx: block %s, native %d, tried %d, count %u, native ends after %u of %u; aperture %s\n",
                                     static_cast<unsigned long long>(prev), pb ? "built" : "none", pb && pb->native, pb && pb->native_tried,
                                     pb && pb->cells ? pb->cells[0].p.entry.unused : 0u, pb && pb->native ? pb->native->n : 0u, pb ? static_cast<u32>(pb->jit_words.size()) : 0u,
                                     !pb ? "-" : pb->native && pslot == pb->native->P() ? "native" : pslot == pb->P() ? "the CI's" : "other");
                    }
                }
                if (rs.budget > 0 && !step(c, rs)) return budget - static_cast<u64>(rs.budget);
                break;
            case exit_kind::pc64:
                ++tls.hot.pc64_exits;
                if (rs.budget > 0 && !step(c, rs)) return budget - static_cast<u64>(rs.budget);
                break;
            case exit_kind::hot: {
                // A block's entries reached HOT: queue it, or publish its native code here.
                const u64 at = c.regs.pc;
                u32 physical{};
                if (!m.code_page(m.opaque, c, at, physical)) {
                    if (ci_watched(at)) std::fprintf(stderr, "[ci-watch] hot %08llx: no code page\n", static_cast<unsigned long long>(at));
                    break;
                }
                const bool sf = c.mode64();
                const u64 store_key = (static_cast<u64>(static_cast<u32>(at)) << 32) | physical | (sf ? 1ull << 31 : 0);
                bool queued_here = false;
                {
                    const std::lock_guard held(lock);
                    auto found = blocks.find(store_key);
                    if (found == blocks.end()) {
                        if (ci_watched(at))
                            std::fprintf(stderr, "[ci-watch] hot %08llx: no block under key %016llx (physical %08x, sf %d)\n",
                                         static_cast<unsigned long long>(at), static_cast<unsigned long long>(store_key), physical, sf);
                        break;
                    }
                    block *b = found->second.get();
                    if (ci_watched(at))
                        std::fprintf(stderr, "[ci-watch] hot %08llx: native %d, tried %d, charged %d, %zu JIT words\n",
                                     static_cast<unsigned long long>(at), b->native != nullptr, b->native_tried, charged(b->ea), b->jit_words.size());
                    if (b->native && !b->native->first) {
                        m.publish(m.opaque, static_cast<u32>(at), physical, b->native->P());
                        ++stats.native_published;
                        if (jobs_told()) {
                            const std::lock_guard rows(jobs_lock);
                            if (auto j = job_row_of.find(store_key); j != job_row_of.end() && !job_rows[j->second].published) job_rows[j->second].published = steady_ns();
                        }
                        if (b->led) jit::lead_on(*b->led, *b->native, false);
                        // Another context may still hold the CI's P: its next entry leaves once too.
                        if (b->cells) b->cells[0].p.entry.unused = HOT - 1;
                    } else if (b->native ? !b->wanted : !b->native_tried) {
                        static const bool fragments = test_env("XBOX360_JIT_FRAGMENTS") != nullptr;
                        if (auto covered = pending_cover.find(physical); !fragments && covered != pending_cover.end() && covered->second != store_key) {
                            // Inside a queued trace: hot again later, once that is in (it will not be entered then, mostly).
                            if (b->cells) b->cells[0].p.entry.unused = 0;
                            b->runs = first_runs;
                            ++stats.covered_waits;
                            static std::atomic<int> told{0};
                            if (test_env("XBOX360_CI_WATCH") && (at & 0xffffffffull) == (std::strtoull(test_env("XBOX360_CI_WATCH"), nullptr, 16) & 0xffffffffull) &&
                                told.fetch_add(1) < 400) {
                                size_t position = ~size_t{0}, length = 0;
                                {
                                    const std::lock_guard q(jobs_lock);
                                    length = jobs.size();
                                    for (size_t i = 0; i < jobs.size(); ++i)
                                        if (jobs[i].store_key == covered->second) { position = i; break; }
                                }
                                std::fprintf(stderr, "[ci-watch] %08llx waits for the trace from %08llx: %s (queue %zu long)\n",
                                             static_cast<unsigned long long>(at), static_cast<unsigned long long>(covered->second >> 32),
                                             position == ~size_t{0} ? "being compiled or done, not adopted" : ("queued at " + std::to_string(position)).c_str(), length);
                            }
                        } else {
                            // Past its function's start: the region is made from there, once, with a way in here. Where a
                            // region has the place already, its trace leads into that. (One too far on in a long function for the
                            // region from its start gets hot once more, and one of its own.)
                            block *whole = nullptr;
                            u64 whole_key = 0;
                            jit::region::found around;
                            const bool region = !regions_on() || !in_region(physical);
                            if (!region) ++stats.region_had;
                            else if (regions_on() && (!b->native || b->native->first) && !b->keyed && !sf && !charged(b->ea))
                                if (const u64 start = function_start(c, b->ea); start != b->ea) {
                                    if (u32 there{}; m.code_page(m.opaque, c, start, there)) {
                                        whole_key = (static_cast<u64>(static_cast<u32>(start)) << 32) | there;
                                        if (const auto f = blocks.find(whole_key); f != blocks.end()) {
                                            block *const x = f->second.get();
                                            if ((x->native ? x->native->first : !x->native_tried) && !x->wanted && !charged(x->ea))
                                                if (around = look_region(c, *x, b->ea); !around.runs.empty()) whole = x;
                                        }
                                    }
                                }
                            if (whole) {
                                whole->native_tried = whole->wanted = true, whole->runs = std::numeric_limits<i32>::max();
                                b->runs = first_runs;
                                if (b->cells) b->cells[0].p.entry.unused = 0;
                                ++stats.region_from_start;
                                enqueue(c, whole, whole_key, std::move(around), true, b->ea), queued_here = true;
                            } else {
                                b->native_tried = b->wanted = true, b->runs = std::numeric_limits<i32>::max();
                                if (!charged(b->ea)) enqueue(c, b, store_key, {}, region), queued_here = true;
                            }
                        }
                    } else b->runs = std::numeric_limits<i32>::max(); // (its trace refused, or not made yet: on as it is)
                }
                // (With the engine's lock let go: a wake takes the host some 13 us, and the other threads wait for the lock.)
                if (queued_here && wake_worker) wake_worker(wake_opaque);
                // XBOX360_JIT_SYNC=hot: compiled here and now, then adopted as a worker's would be (its
                // entry count just below HOT): the block's next entry publishes it.
                if (queued_here && jit_sync_hot) {
                    while (work_one()) {
                    }
                    adopt();
                }
                break;
            }
            case exit_kind::mode:
                // Native mtfsf changed FPSCR[RN] or [NI]: the next chain is entered in the context
                // the new modes want (engine::enter); nothing else to do.
                break;
            case exit_kind::ee:
                // Native mtmsrd set EE: the machine asked for a pending interrupt, as core::run asks.
                if (c.mem.external_check) c.mem.external_check(c.mem.ctx, c);
                break;
            case exit_kind::yield:
                // Native code at a spin hint, its sibling on this host thread waiting (core::spin_yield): the chunk
                // ends after it, for the sibling's turn.
                ++tls.hot.yield_exits;
                return budget - static_cast<u64>(rs.budget > 0 ? rs.budget : 0);
            case exit_kind::event:
                // A kick armed this thread's event pages (free running: an interrupt for it): the
                // chunk ends at this block's entry, nothing of it run, for the thread to take it.
                ++tls.hot.event_exits;
                if (mine.armed) disarm();
                else if (g_jit_guards.unprotect) // the host's own arming (no kick_budget)
                    for (unsigned i = 0; i < g_jit_guards.event_count; ++i) g_jit_guards.unprotect(g_jit_guards.event_first + i);
                return budget - static_cast<u64>(rs.budget > 0 ? rs.budget : 0);
            case exit_kind::guard: {
                // A guard stopped a native block at its entry: it runs once as the CI's, whose
                // interpreter cells raise what the guard stood for (FP unavailable) or follow the
                // FPSCR's modes.
                ++tls.hot.guard_exits;
                // A unit's guard inside a block (on_guard restored the registers at the instruction that needs the unit): its
                // unavailable interrupt there, as h_unit_off raises it; where the unit is on but not in the fast path's mode
                // (FPSCR[NI] or [RN], VSCR[NJ]), that instruction the interpreter's.
                if (const u8 u = std::exchange(t_unit_fired, u8{0})) {
                    const bool fp = u == 1;
                    if (!(c.regs.msr & (fp ? MSR_FP : MSR_VEC))) {
                        ++tls.hot.unit_traps;
                        const u64 here = c.regs.pc;
                        c.cia = here;
                        c.regs.pc = c.next_address(here + 4);
                        c.interrupt(fp ? VEC_FP_UNAVAILABLE : VEC_VMX_UNAVAILABLE, here, 0);
                        --rs.budget;
                    } else if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                    break;
                }
                if (!(c.regs.msr & MSR_FP)) ++tls.hot.guard_why[0];
                if (c.regs.fpscr & 3) ++tls.hot.guard_why[1];
                if (c.regs.fpscr & 4) ++tls.hot.guard_why[2];
                if (!(c.regs.msr & MSR_VEC)) ++tls.hot.guard_why[3];
                if (!(c.regs.vscr & (1u << 16))) ++tls.hot.guard_why[4];
                const u64 at = c.regs.pc;
                u32 physical{};
                if (!m.code_page(m.opaque, c, at, physical)) {
                    if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                    break;
                }
                const u64 store_key = (static_cast<u64>(static_cast<u32>(at)) << 32) | physical | (c.mode64() ? 1ull << 31 : 0);
                block *b = nullptr;
                {
                    const std::lock_guard held(lock);
                    if (auto found = blocks.find(store_key); found != blocks.end()) b = found->second.get();
                }
                if (b && b->cells) run_ci_once(c, rs, b);
                else if (!step(c, rs)) return budget - static_cast<u64>(rs.budget);
                break;
            }
            case exit_kind::stale:
                c.stop("cached interpreter: a block's code at %016llx changed without icbi",
                       static_cast<unsigned long long>(c.regs.pc));
                break;
            case exit_kind::none:
                break;
        }
    }
    if (rs.budget > 0) ++tls.hot.runs_with_budget_left;
    return budget - static_cast<u64>(rs.budget > 0 ? rs.budget : 0);
}

void engine::note_gone(u32 physical_page, size_t dropped, gone why) {
    static constexpr const char *names[] = {"icbi", "RAM written", "traces through a dropped page", "device cells forgotten", "a block rebuilt for a device", "a mapping gone"};
    const auto w = static_cast<size_t>(why);
    ++stats.gone_pages[w], stats.gone_blocks[w] += dropped;
    const u64 now = static_cast<u64>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    if (now - bulk.from > 1000) {
        if (bulk.pages >= 256 && bulk.told <= 40) {
            std::fprintf(stderr, "[ppc-ci] within a second %u pages' code was dropped:", bulk.pages);
            for (size_t i = 0; i < bulk.by.size(); ++i)
                if (bulk.by[i]) std::fprintf(stderr, " %s %u;", names[i], bulk.by[i]);
            std::fprintf(stderr, "\n");
        }
        bulk.from = now, bulk.pages = 0, bulk.first = physical_page, bulk.by = {};
    }
    ++bulk.by[w];
    if (++bulk.pages == 256 && ++bulk.told <= 40)
        std::fprintf(stderr, "[ppc-ci] 256 pages' code dropped in %llu ms, from physical page %05x to %05x, the last by %s; this thread's last icbi at %08llx, called from %08llx\n",
                     static_cast<unsigned long long>(now - bulk.from), bulk.first, physical_page, names[w], static_cast<unsigned long long>(PPC::last_icbi_pc),
                     static_cast<unsigned long long>(PPC::last_icbi_lr));
}

void engine::invalidate_page(u32 physical_page, gone why, u32 word) {
    const std::lock_guard held(lock);
    // A page that goes only for its own blocks' traces (they run through one that changed, or into one no longer mapped) holds the
    // instructions it held: the traces through it from others are right as they are, and what is being compiled of it too. Dropping
    // those as well went on from page to page, through nearly all of a program at once where its traces are many (XBOX360_COVER_CHAIN=1:
    // so, a test's).
    static const bool chain = test_env("XBOX360_COVER_CHAIN") && test_env("XBOX360_COVER_CHAIN")[0] == '1';
    const bool changed = chain || (why != gone::COVER && why != gone::MAPPING);
    if (chain) word = ~0u;
    built_pages[(physical_page >> 6) & ((1u << 14) - 1)].fetch_and(~(1ull << (physical_page & 63)), std::memory_order_acq_rel);
    if (changed) ++page_generation[physical_page];
    // The page's mark for traces goes down only where none through it stays, and never for a moment else: holds_code asks without the
    // lock, and an icbi on another thread that found it down would leave what stays with the words it was for.
    const auto none_through = [&] { traced_pages[(physical_page >> 6) & ((1u << 14) - 1)].fetch_and(~(1ull << (physical_page & 63)), std::memory_order_acq_rel); };
    // Traces through this page from blocks on others: those blocks' pages go too (their aperture
    // slots with them), so that no native code runs this page's old instructions.
    if (auto cover = trace_cover.find(physical_page); changed && cover != trace_cover.end()) {
        std::vector<u32> pages;
        std::unordered_set<u64> stay;
        for (const u64 key : cover->second)
            if (auto it = blocks.find(key); it != blocks.end() && it->second->native && (it->second->physical >> 12) != physical_page) {
                const auto &segments = it->second->native->segments;
                if (word != ~0u && !segments.empty() && std::none_of(segments.begin(), segments.end(), [&](const auto &s) { return word - s.physical <= 4 * s.n; })) { // (and the one after its last)
                    stay.insert(key);
                    continue;
                }
                pages.push_back(it->second->physical >> 12);
            }
        // (Those that stay are found by the page's next change as ever, by their list and the page's mark.)
        if (stay.empty()) none_through(), trace_cover.erase(cover);
        else cover->second = std::move(stay);
        std::sort(pages.begin(), pages.end());
        pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
        stats.cover_pages += pages.size();
        for (const u32 page : pages) invalidate_page(page, gone::COVER);
    }
    else if (changed) none_through();
    // Links waiting for a block in this page: their sources are in it too (links stay in a page).
    pending_links.erase(physical_page);
    // Those from other pages: back to the dispatch, until there is native code here again.
    if (auto page = far_exits.find(physical_page); page != far_exits.end())
        for (const auto &[key, exits] : page->second)
            for (const far_exit &e : exits) jit::unlink(*e.from, e.offset), ++far_links_cut;
    // The page's aperture slots, here under the lock and not by the caller after it: who counts the dropped blocks to free them
    // (dropped, under the lock too) and notes which threads are inside then must find no way left into them. A thread that came
    // in by a slot not cleared yet, after that count, was not waited for: its block was freed while it ran there, and its next
    // guard was in no block's code (Far Cry 3's boot, 1 start in 100; with 2 ms between the two, the first).
    if (m.invalidate_code) m.invalidate_code(m.opaque, physical_page);
    auto found = by_page.find(physical_page);
    if (found == by_page.end()) return;
    note_gone(physical_page, found->second.size(), why);
    bool native_went = false;
    std::vector<u32> with; // the pages of the ways into regions that go here
    u32 marks = ~0u;
    for (block *b : found->second) {
        if (const u32 page = static_cast<u32>(b->ea) >> 12; changed && word == ~0u && page != marks) called.pages.erase(marks = page);
        if (b->native)
            for (const u64 key : b->native->ways_at)
                if (static_cast<u32>(key) >> 12 != physical_page) with.push_back(static_cast<u32>(key) >> 12);
        const u64 store_key =
            (static_cast<u64>(static_cast<u32>(b->ea)) << 32) | b->physical | (b->sf ? 1ull << 31 : 0);
        if (auto it = blocks.find(store_key); it != blocks.end()) {
            if (b->cells) by_cells.erase(reinterpret_cast<uintptr_t>(b->cells.get()));
            for (jit::native_block *const n : {b->native.get(), b->led.get()})
                if (n) by_code.erase(reinterpret_cast<uintptr_t>(n->code)), drop_far_exits(*n), native_went = true;
            graveyard.push_back(std::move(it->second));
            blocks.erase(it);
            ++stats.invalidated_blocks;
        }
    }
    by_page.erase(found);
    if (native_went) forget_returns();
    std::sort(with.begin(), with.end());
    with.erase(std::unique(with.begin(), with.end()), with.end());
    for (const u32 page : with) invalidate_page(page, gone::COVER);
}

void engine::forget_returns() {
    for (const auto &c : noting)
        if (core *const at = c.load(std::memory_order_acquire)) at->forget_notes();
}

// The MMU took away what `count` linear pages from `first` showed, or shows another page there: the traces that run on into
// them go, with their blocks' pages, as where the code there is written.
void engine::mapping_gone(u32 first, u32 count) {
    const std::lock_guard held(lock);
    std::vector<u32> pages;
    for (u32 page = first; page < first + count && page < LINEAR_CODE_PAGES; ++page) {
        if (!run_into[page].exchange(0, std::memory_order_acq_rel)) continue;
        --run_into_count;
        ++stats.mappings_gone;
        const auto traces_there = runs_into.find(page);
        if (traces_there == runs_into.end()) continue;
        for (const u64 key : traces_there->second)
            if (auto it = blocks.find(key); it != blocks.end() && it->second->native) pages.push_back(it->second->physical >> 12);
        runs_into.erase(traces_there);
    }
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    stats.mapping_pages += pages.size();
    for (const u32 page : pages) invalidate_page(page, gone::MAPPING);
}
void engine::mappings_gone() {
    if (!run_into_count.load(std::memory_order_acquire)) return; // (a whole TLB is cleared by 256 of these and more)
    const std::lock_guard held(lock);
    std::vector<u32> linear;
    for (u32 page = 0; page < LINEAR_CODE_PAGES; ++page)
        if (mapping_of(page)) linear.push_back(page);
    for (const u32 page : linear) mapping_gone(page, 1);
}

void engine::invalidate_all() {
    const std::lock_guard held(lock);
    for (u32 i = 0; i < (1u << 20) / 64; ++i) built_pages[i].store(0, std::memory_order_relaxed), traced_pages[i].store(0, std::memory_order_relaxed);
    pending_links.clear();
    for (const auto &[page, targets] : far_exits)
        for (const auto &[key, exits] : targets)
            for (const far_exit &e : exits) jit::unlink(*e.from, e.offset);
    far_exits.clear();
    for (auto &[key, b] : blocks) graveyard.push_back(std::move(b));
    blocks.clear();
    by_cells.clear();
    by_code.clear();
    by_page.clear();
    trace_cover.clear();
    runs_into.clear();
    region_places.clear();
    for (u32 page = 0; page < LINEAR_CODE_PAGES; ++page) run_into[page].store(0, std::memory_order_relaxed);
    run_into_count = 0;
    forget_returns();
    // Every thread selects its context again before it next runs.
    epoch.fetch_add(1, std::memory_order_acq_rel);
    tls.key = ~0ull;
    tls.aperture = nullptr;
}

void engine::collect() {
    const std::lock_guard held(lock);
    natives_gone.fetch_add(1, std::memory_order_acq_rel);
    forget_returns();
    graveyard.clear();
    collect_asked.store(0, std::memory_order_release); // (all of them gone: none left for the compile thread)
}

size_t engine::dropped() {
    const std::lock_guard held(lock);
    return graveyard.size();
}

void engine::collect_first(size_t n) {
    const std::lock_guard held(lock);
    natives_gone.fetch_add(1, std::memory_order_acq_rel);
    forget_returns();
    graveyard.erase(graveyard.begin(), graveyard.begin() + static_cast<std::ptrdiff_t>(std::min(n, graveyard.size())));
}

size_t engine::dropped_soon() {
    const std::unique_lock held(lock, std::try_to_lock);
    return held.owns_lock() ? graveyard.size() : 0;
}

void engine::collect_asked_now() {
    const std::lock_guard held(lock);
    if (const size_t n = collect_asked.load(std::memory_order_acquire)) {
        natives_gone.fetch_add(1, std::memory_order_acq_rel);
        forget_returns();
        graveyard.erase(graveyard.begin(), graveyard.begin() + static_cast<std::ptrdiff_t>(std::min(n, graveyard.size())));
    }
    collect_asked.store(0, std::memory_order_release);
}

// XBOX360_SLOW_DEMOTE=1: a device's access demoted after four slow accesses, as before rule 3.
static bool slow_demote() {
    static const bool on = test_env("XBOX360_SLOW_DEMOTE") != nullptr;
    return on;
}
// XBOX360_DEMOTE_TRACE=1: each instruction demoted to an I/O cell printed (where, what, the address).
static void demote_trace(const char *by, u32 at_physical, u32 word, u64 pc, u32 linear, bool write) {
    static const bool on = test_env("XBOX360_DEMOTE_TRACE") != nullptr;
    if (!on) return;
    const op_entry *e = decode(word);
    std::fprintf(stderr, "[demote] %s: pc %08llx (physical %08x) %08x %s, %s %08x\n", by, static_cast<unsigned long long>(pc), at_physical,
                 word, e ? e->name : "?", write ? "write" : "read", linear);
}

// Whether a slow access's instruction becomes an I/O cell: only an instruction that can be one
// (io_capable; anything else is the interpreter's at each slow access); a device's at once (rule 3);
// an address the window cannot hold after four. A guest page fault is neither.
bool engine::demote(core &c, u32 at_physical, u32 word, u32 linear, bool write, bool outside) {
    if (!io_capable(word)) return false;
    if (outside || slow_demote()) return ++slow_counts[at_physical] == 4;
    return m.device && m.device(m.opaque, c, linear, write);
}

bool engine::window_fault(u32 linear, bool write, bool outside, const u64 *gprs, const u64 *simd, u64 pc) {
    fault_map::identity who;
    run_state *const active = tls.active;
    if (!active) return false;
    if (!fault_map::lookup(static_cast<uintptr_t>(pc), gprs, who)) return native_fault(linear, write, outside, gprs, simd, pc);
    core &c = *reinterpret_cast<core *>(who.cpu);
    // RAM the guest may touch here: map the page, and the access retries.
    if (u32 physical{}; !outside && m.data_page(m.opaque, c, linear, write, physical) &&
                        m.map(m.opaque, linear & ~0xfffu, physical & ~0xfffu, write)) {
        ++stats.window_maps;
        return true;
    }
    if (outside) ++stats.slow_outside;
    else ++stats.slow_refused;
    // Anything else: leave the chain at this instruction, which the interpreter then runs. The
    // instructions from it on were counted at the block's entry and did not run.
    // The lookup and the slow counts are shared: under the lock, which is let go before leaving by
    // the longjmp (no destructor runs there). The block may be one another thread dropped while this
    // one ran it: it waits in the graveyard until the barrier, and is looked for there too.
    const auto *at = reinterpret_cast<const cell *>(who.cell);
    lock.lock();
    const auto holds = [&](const block *candidate) {
        return candidate && at >= candidate->cells.get() && at < candidate->cells.get() + candidate->cell_count;
    };
    const block *b = nullptr;
    if (auto found = by_cells.upper_bound(reinterpret_cast<uintptr_t>(at)); found != by_cells.begin() && holds(std::prev(found)->second))
        b = std::prev(found)->second;
    for (size_t g = graveyard.size(); !b && g-- > 0;)
        if (holds(graveyard[g].get())) b = graveyard[g].get();
    if (!b) {
        lock.unlock();
        return false;
    }
    const size_t index = static_cast<size_t>(at - b->cells.get());
    const u32 instruction = b->cell_instruction[index];
    {
        // The diagnostic page: the instruction's effective address, from its registers (not yet
        // changed: a faulting access changes none).
        const u32 op = b->words[instruction];
        const u32 ra = (op >> 16) & 31, rb = (op >> 11) & 31;
        const u64 base = ra ? c.regs.gpr[ra] : 0;
        const u64 ea = (op >> 26) == 31 ? base + c.regs.gpr[rb] : base + static_cast<u64>(static_cast<i64>(static_cast<i16>(op & 0xffff)));
        const u64 key = (static_cast<u64>(write) << 63) | ((ea & ~0xfffull) & ~(1ull << 63)) | ((ea >> 63) << 62);
        if (stats.slow_pages.size() < 512 || stats.slow_pages.count(key)) ++stats.slow_pages[key];
        // XBOX360_FOLD_TRACE=n: the first n slow accesses above 4 GB, with the run state's fold flags.
        static const long fold_trace = test_env("XBOX360_FOLD_TRACE") ? std::atol(test_env("XBOX360_FOLD_TRACE")) : 0;
        static long fold_traced = 0;
        // XBOX360_FOLD_TRACE_PC=pc: only that instruction's.
        static const u64 fold_trace_pc = test_env("XBOX360_FOLD_TRACE_PC") ? std::strtoull(test_env("XBOX360_FOLD_TRACE_PC"), nullptr, 0) : ~0ull;
        // XBOX360_FOLD_TRACE_EVERY=n: every nth of them instead of the first (n traced at most still).
        static const u64 fold_every = test_env("XBOX360_FOLD_TRACE_EVERY") ? std::strtoull(test_env("XBOX360_FOLD_TRACE_EVERY"), nullptr, 0) : 0;
        static u64 fold_seen = 0;
        if (outside && fold_traced < fold_trace && (fold_trace_pc == ~0ull || fold_trace_pc == static_cast<u32>(b->ea + 4ull * instruction)) &&
            (!fold_every || ++fold_seen % fold_every == 0)) {
            ++fold_traced;
            std::fprintf(stderr, "[ci fold] pc %08llx op %08x ea %016llx msr %016llx fold %d fold_pc %d write %d\n",
                         static_cast<unsigned long long>(b->ea + 4ull * instruction), op, static_cast<unsigned long long>(ea),
                         static_cast<unsigned long long>(c.regs.msr), active->fold, active->fold_pc, write ? 1 : 0);
        }
    }
    c.regs.pc = b->sf ? (b->keyed ? key_of(&c) : 0) | (b->ea + 4ull * instruction) : zext32(b->ea + 4ull * instruction);
    // A device's access (rule 3): its block is rebuilt, at the loop, with an I/O cell there, at
    // once; an address the window cannot hold, after a few. A guest page fault is neither.
    if (const u32 at_physical = b->physical + 4 * instruction; demote(c, at_physical, b->words[instruction], linear, write, outside)) {
        note_io_instruction(at_physical);
        demote_trace("CI", at_physical, b->words[instruction], c.regs.pc, linear, write);
        if (!outside) note_io_spec(c, at_physical, b->words[instruction], b->sf);
        rebuild_page = at_physical >> 12;
    }
    active->budget += static_cast<i64>(b->n - instruction);
    active->at = at;
    active->exit = exit_kind::interp;
    ++stats.slow_accesses;
    lock.unlock();
    PPC_CI_LONGJMP(*static_cast<decltype(active->jump) *>(tls.jump));
}

// A fault at a native access site: as the CI's (a RAM page mapped and the access retried, else the
// instruction left for the interpreter), the guest registers native code held dirty there first
// written back from the faulting context's registers.
bool engine::guest_pc_at(u64 native_pc, u64 &guest_pc) {
    if (!lock.try_lock()) return false;
    jit::native_block *nb = nullptr;
    if (auto found = by_code.upper_bound(static_cast<uintptr_t>(native_pc)); found != by_code.begin()) {
        jit::native_block *candidate = std::prev(found)->second;
        if (native_pc >= reinterpret_cast<uintptr_t>(candidate->code) &&
            native_pc < reinterpret_cast<uintptr_t>(candidate->code) + candidate->code_bytes)
            nb = candidate;
    }
    for (size_t g = graveyard.size(); !nb && g-- > 0;) nb = holding(*graveyard[g], native_pc);
    const jit::site *at = nb ? jit::site_at(*nb, native_pc) : nullptr;
    if (at) {
        const jit::native_block::segment sg =
            at->segment < nb->segments.size() ? nb->segments[at->segment] : jit::native_block::segment{nb->ea, nb->physical, nb->n};
        guest_pc = nb->sf ? sg.ea + 4ull * at->instruction : zext32(sg.ea + 4ull * at->instruction);
    }
    lock.unlock();
    return at != nullptr;
}

// Whether an instruction touches memory at every address: lvrx and stvrx at a quadword's start move no byte and cannot fault, where
// native code may read the quadword all the same (its fault is then none of the guest's: Tomb Raider's lvrx at 8012cf58, its
// address on a page boundary, stood the game still once that was raised as a storage interrupt).
static bool always_accesses(u32 word) {
    const op_entry *const e = decode(word);
    const op_id id = e ? vmx_base(e->id) : op_id::none;
    return id != op_id::lvrx && id != op_id::lvrxl && id != op_id::stvrx && id != op_id::stvrxl;
}

bool engine::native_fault(u32 linear, bool write, bool outside, const u64 *gprs, const u64 *simd, u64 pc) {
    run_state *const active = tls.active;
    lock.lock();
    jit::native_block *nb = nullptr;
    if (auto found = by_code.upper_bound(static_cast<uintptr_t>(pc)); found != by_code.begin()) {
        jit::native_block *candidate = std::prev(found)->second;
        if (pc >= reinterpret_cast<uintptr_t>(candidate->code) && pc < reinterpret_cast<uintptr_t>(candidate->code) + candidate->code_bytes)
            nb = candidate;
    }
    for (size_t g = graveyard.size(); !nb && g-- > 0;) nb = holding(*graveyard[g], pc);
    const jit::site *at = nb ? jit::site_at(*nb, pc) : nullptr;
    if (!at) {
        lock.unlock();
        return false;
    }
    core &c = *reinterpret_cast<core *>(gprs[HOST_CPU_REG] - HOST_CPU_PAST);
    // Rule 4's test (XBOX360_JIT_FAULT_SLOW_EVERY=n): every nth native fault takes the slow path
    // (the interpreter runs the instruction from its start), as a device's would: where an emitter
    // changed guest state before its access, the run leaves the CI's.
    static const u64 slow_every = test_env("XBOX360_JIT_FAULT_SLOW_EVERY") ? std::strtoull(test_env("XBOX360_JIT_FAULT_SLOW_EVERY"), nullptr, 10) : 0;
    static u64 fault_count = 0;
    const bool forced_slow = slow_every && ++fault_count % slow_every == 0;
    if (forced_slow) ++stats.forced_slow;
    if (u32 physical{}; !forced_slow && !outside && m.data_page(m.opaque, c, linear, write, physical) &&
                        m.map(m.opaque, linear & ~0xfffu, physical & ~0xfffu, write)) {
        ++stats.native_window_maps;
        lock.unlock();
        return true;
    }
    if (outside) ++stats.slow_outside;
    else ++stats.slow_refused;
    // XBOX360_JIT_REFUSED_LOG=n (a debugging aid): the first n native accesses that left for the interpreter, then one in 16384.
    {
        static const u64 log_n = test_env("XBOX360_JIT_REFUSED_LOG") ? std::strtoull(test_env("XBOX360_JIT_REFUSED_LOG"), nullptr, 10) : 0;
        static std::atomic<u64> logged{0};
        if (const u64 at_count = log_n ? logged.fetch_add(1, std::memory_order_relaxed) : 1; log_n && (at_count < log_n || at_count % 16384 == 0)) {
            const jit::native_block::segment sg0 =
                at->segment < nb->segments.size() ? nb->segments[at->segment] : jit::native_block::segment{nb->ea, nb->physical, nb->n};
            const bool device = m.device && m.device(m.opaque, c, linear, write);
            std::fprintf(stderr, "[ppc-jit] native access left: %s %08x at pc %08llx (block %08llx, instruction %u)%s%s\n", write ? "write" : "read",
                         linear, static_cast<unsigned long long>(sg0.ea + 4ull * at->instruction), static_cast<unsigned long long>(nb->ea),
                         at->instruction, outside ? " outside" : "", device ? " device" : "");
        }
    }
    // The exact layout's budget (x15) back to the run state, then the refund below.
    if (!nb->free_layout) active->budget = static_cast<i64>(gprs[HOST_BUDGET_REG]);
    else if (jit::cycle_tally && !nb->mir) active->count += static_cast<i64>(gprs[HOST_BUDGET_REG]); // free running's count
    restore_site(c, *at, gprs, simd);
    const u32 instruction = at->instruction;
    // Its segment (a trace's: where it starts, its page, what it charged).
    const jit::native_block::segment sg =
        at->segment < nb->segments.size() ? nb->segments[at->segment] : jit::native_block::segment{nb->ea, nb->physical, nb->n};
    c.regs.pc = nb->sf ? (nb->keyed ? key_of(&c) : 0) | (sg.ea + 4ull * instruction) : zext32(sg.ea + 4ull * instruction);
    // The guest's own translation refuses it (a page the kernel has not mapped yet, or a store to one read-only): the
    // storage interrupt taken here and the chain goes on at the handler, as after the interpreter's run of the
    // instruction (which raises it by a throw: ~12 exits from the VM to the host each, for libunwind's lookups).
    if (fault_verify()) {
        if (!forced_slow && !outside && m.data_would_fault && m.data_would_fault(m.opaque, c, linear, write)) {
            const u8 *ram = m.ram(m.opaque);
            const u32 at_physical = sg.physical + 4 * instruction;
            fault_check = {c.regs.pc, linear, ram ? load_be32(ram + at_physical) : 0, write, true, false};
            // =12: the site's delivery made on the registers, kept, and undone for the interpreter's run.
            static const bool full = test_env("XBOX360_FAULT_VERIFY")[0] == '1' && test_env("XBOX360_FAULT_VERIFY")[1] == '2';
            if (full && m.data_fault) {
                const regs_t before = c.regs;
                if (m.data_fault(m.opaque, c, linear, write)) fault_direct_regs = c.regs, fault_check.delivered = true;
                c.regs = before;
            }
        }
    } else if (!forced_slow && !outside && m.data_fault && m.ram(m.opaque) &&
               always_accesses(load_be32(m.ram(m.opaque) + sg.physical + 4 * instruction)) && m.data_fault(m.opaque, c, linear, write)) {
        // (Not one that may touch nothing: the interpreter's run knows.)
        if (!nb->free_layout) active->budget += static_cast<i64>(sg.n - instruction);
        else if (nb->mir ? jit::block_count : jit::cycle_tally) active->count += static_cast<i64>(sg.n - instruction);
        active->budget -= 1; // the instruction, as the interpreter's step would charge it
        active->at = nullptr;
        active->exit = exit_kind::mode; // the interrupt changed the MSR: the next chain's context from it
        ++stats.native_faults_taken;
        lock.unlock();
        // XBOX360_FAULT_DIRECT_SPIN_US=n (a test switch): the site's delivery held n us, as long as the interpreter's run with its
        // throw took (a timing race told from a semantic one).
        static const u64 spin_us = test_env("XBOX360_FAULT_DIRECT_SPIN_US") ? std::strtoull(test_env("XBOX360_FAULT_DIRECT_SPIN_US"), nullptr, 10) : 0;
        // XBOX360_FAULT_DIRECT_SPIN_WHERE=title or kernel: held only for faults at the title's code (0x82000000-0x8fffffff) or the rest.
        static const int spin_where = [] {
            const char *w = test_env("XBOX360_FAULT_DIRECT_SPIN_WHERE");
            return !w ? 0 : w[0] == 't' ? 1 : w[0] == 'k' ? 2 : 0;
        }();
        const bool title_pc = static_cast<u32>(c.regs.srr0) >= 0x82000000u && static_cast<u32>(c.regs.srr0) < 0x90000000u;
        // XBOX360_FAULT_DIRECT_FENCE=1 (a test switch): a full barrier where the site takes the interrupt, in place of a hold
        // (a store of this thread's, or one it saw, made visible to every core before its handler runs: a memory-order race told
        // from a timing one).
        static const bool fence = test_env("XBOX360_FAULT_DIRECT_FENCE") != nullptr;
        if (fence) {
            std::atomic_thread_fence(std::memory_order_seq_cst);
#if defined(__aarch64__)
            asm volatile("dsb ish" ::: "memory");
#endif
        }
        // XBOX360_FAULT_DIRECT_SPIN_EA=lo-hi (hex): held only for faults whose address is in [lo, hi).
        static const std::pair<u32, u32> spin_ea = [] {
            const char *v = test_env("XBOX360_FAULT_DIRECT_SPIN_EA");
            char *end{};
            const u32 lo = v ? static_cast<u32>(std::strtoull(v, &end, 16)) : 0;
            return v && *end == '-' ? std::pair<u32, u32>{lo, static_cast<u32>(std::strtoull(end + 1, nullptr, 16))} : std::pair<u32, u32>{0, ~0u};
        }();
        const bool in_ea = linear >= spin_ea.first && linear < spin_ea.second;
        if (spin_us && in_ea && (!spin_where || (spin_where == 1) == title_pc)) {
            const u64 until = host_ticks() + spin_us * host_tick_hz() / 1'000'000; // (no hold where the rate is unknown: x86-64)
            while (host_ticks() < until) std::atomic_signal_fence(std::memory_order_seq_cst);
        }
        PPC_CI_LONGJMP(*static_cast<decltype(active->jump) *>(tls.jump));
    }
    // A device's access: its block is rebuilt with it as an I/O cell at once (as the CI's above).
    if (const u32 at_physical = sg.physical + 4 * instruction;
        demote(c, at_physical, m.ram(m.opaque) ? load_be32(m.ram(m.opaque) + at_physical) : 0, linear, write, outside)) {
        note_io_instruction(at_physical);
        if (const u8 *ram = m.ram(m.opaque); ram && !outside) {
            const u8 *w = ram + at_physical;
            demote_trace("JIT", at_physical, (u32(w[0]) << 24) | (u32(w[1]) << 16) | (u32(w[2]) << 8) | w[3], c.regs.pc, linear, write);
            note_io_spec(c, at_physical, (u32(w[0]) << 24) | (u32(w[1]) << 16) | (u32(w[2]) << 8) | w[3], nb->sf);
        }
        rebuild_page = at_physical >> 12;
    }
    // What the segment did not run, back (free running: to its count).
    if (!nb->free_layout) active->budget += static_cast<i64>(sg.n - instruction);
    else if (nb->mir ? jit::block_count : jit::cycle_tally) active->count += static_cast<i64>(sg.n - instruction);
    active->at = nullptr;
    active->exit = exit_kind::interp;
    ++stats.native_slow;
    lock.unlock();
    PPC_CI_LONGJMP(*static_cast<decltype(active->jump) *>(tls.jump));
}

// XBOX360_EXIT_CENSUS=1: every 16th exit to the interpreter's address, in a ring of the last 64K
// (any thread's; a lost race costs a sample).
namespace {
constexpr size_t EXIT_RING = 1u << 16;
std::array<std::atomic<u64>, EXIT_RING> exit_ring{};
std::atomic<u64> exit_count{};
} // namespace

// The instruction word at each address sampled (the census's), last seen; 0 where it did not translate as RAM.
std::array<std::atomic<u64>, EXIT_RING> exit_words{};
// The whole run's exits by instruction (one in 16, as the ring), the census's other table.
static std::atomic<u64> g_exits_by_op[1024];
static std::atomic<const char *> g_exit_op_names[1024];
void engine::note_exit(u64 pc, u32 word) {
    const u64 n = exit_count.fetch_add(1, std::memory_order_relaxed);
    if (n & 15) return;
    if (const op_entry *e = word ? decode(word) : nullptr) {
        const unsigned id = static_cast<unsigned>(e->id) & 1023;
        g_exits_by_op[id].fetch_add(1, std::memory_order_relaxed);
        g_exit_op_names[id].store(e->name, std::memory_order_relaxed);
    } else g_exits_by_op[1023].fetch_add(1, std::memory_order_relaxed);
    exit_ring[(n >> 4) & (EXIT_RING - 1)].store(pc | 1, std::memory_order_relaxed);
    exit_words[(n >> 4) & (EXIT_RING - 1)].store(u64{word} | u64{static_cast<u32>(pc)} << 32, std::memory_order_relaxed);
}

// The CI's mode and ee exits by instruction (their words: rfid, sc, mtmsr...; 0: native code's own), all of them.
static std::atomic<u64> g_mode_exits[64];
static std::atomic<u32> g_mode_exit_words[64];
void engine::note_mode_exit(u32 word) {
    const u32 op = word & 0xfc0007ff; // the primary and extended opcodes
    for (u32 i = 0; i < 64; ++i) {
        u32 have = g_mode_exit_words[i].load(std::memory_order_relaxed);
        if (!have && !g_mode_exits[i].load(std::memory_order_relaxed) && g_mode_exit_words[i].compare_exchange_strong(have, op)) have = op;
        if (have != op) continue;
        g_mode_exits[i].fetch_add(1, std::memory_order_relaxed);
        return;
    }
}

void engine::dump_native_map(const char *path) {
    if (jobs_told()) write_jobs();
    FILE *f = std::fopen(path, "w");
    if (!f) {
        std::fprintf(stderr, "[ppc ci] could not write the native map %s\n", path);
        return;
    }
    // XBOX360_JIT_MAP_CODE=ea[,ea...]: those blocks' code too, as path.EA.bin; =all: every block's, one after another in
    // the map's order, as path.code.bin.
    const char *code_of = test_env("XBOX360_JIT_MAP_CODE");
    const std::lock_guard held(lock);
    FILE *all = nullptr;
    if (code_of && !std::strcmp(code_of, "all")) all = std::fopen((std::string(path) + ".code.bin").c_str(), "wb");
    // XBOX360_JIT_MAP_SEGMENTS=1: every block's segments (address, place in RAM, instructions) as path.segments, to count copies.
    FILE *segments = test_env("XBOX360_JIT_MAP_SEGMENTS") ? std::fopen((std::string(path) + ".segments").c_str(), "w") : nullptr;
    for (const auto &[code, nb] : by_code) {
        if (all) std::fwrite(nb->code, 1, nb->code_bytes, all);
        if (segments)
            for (const auto &g : nb->segments) std::fprintf(segments, "%llx %llx %x %u\n", static_cast<unsigned long long>(code), static_cast<unsigned long long>(g.ea), g.physical, g.n);
        std::fprintf(f, "%llx %x %llx %x %u\n", static_cast<unsigned long long>(code), nb->code_bytes,
                     static_cast<unsigned long long>(nb->ea), nb->physical, nb->n);
        char ea[24];
        std::snprintf(ea, sizeof ea, "%llx", static_cast<unsigned long long>(nb->ea));
        if (code_of && std::strstr(code_of, ea)) {
            char name[600];
            std::snprintf(name, sizeof name, "%s.%s.bin", path, ea);
            if (FILE *b = std::fopen(name, "wb")) {
                std::fwrite(nb->code, 1, nb->code_bytes, b);
                std::fclose(b);
            }
        }
    }
    std::fclose(f);
    if (all) std::fclose(all);
    if (segments) std::fclose(segments);
    std::fprintf(stderr, "[ppc ci] %zu native blocks mapped to %s\n", by_code.size(), path);
}

// The PCs chains ended at, a kind at a time: one in 8, up to 64K places a kind.
static std::mutex g_places_lock;
static std::unordered_map<u64, u64> g_places[32]; // (16 on: those that went on in place)
void engine::note_place(exit_kind kind, u64 pc, u64 from, bool in_place) {
    static std::atomic<u32> n{0};
    if (n.fetch_add(1, std::memory_order_relaxed) & 7) return;
    const std::lock_guard held(g_places_lock);
    auto &m = g_places[(static_cast<u8>(kind) & 15) + (in_place ? 16 : 0)];
    if (m.size() < 65536) ++m[kind == exit_kind::mode || kind == exit_kind::ee ? from : pc];
}
static void print_places() {
    static const char *const names[16] = {"none", "miss", "budget", "interp", "pc64", "stale", "hot", "guard", "ee", "event", "mode", "yield"};
    const std::lock_guard held(g_places_lock);
    for (u32 way = 0; way < 24; ++way) {
        const u32 k = way % 12;
        u64 all = 0;
        std::vector<std::pair<u64, u64>> top;
        for (const auto &[pc, count] : g_places[k + (way < 12 ? 0 : 16)]) top.emplace_back(count, pc), all += count;
        if (!all) continue;
        std::sort(top.rbegin(), top.rend());
        std::fprintf(stderr, "[ppc ci] %s, %s (%zu places):", names[k], way >= 12 ? "in place, on at" : k == 8 || k == 10 ? "chains entered at" : "at", top.size());
        for (size_t i = 0; i < top.size() && i < 14; ++i)
            std::fprintf(stderr, " %llx %.1f%%", static_cast<unsigned long long>(top[i].second), 100.0 * static_cast<double>(top[i].first) / static_cast<double>(all));
        std::fprintf(stderr, "\n");
    }
}

void engine::print_exit_census() const {
    print_places();
    std::fprintf(stderr, "[ppc ci] mode and ee exits, by instruction:");
    for (u32 i = 0; i < 64; ++i)
        if (const u64 n = g_mode_exits[i].load(std::memory_order_relaxed)) {
            const u32 word = g_mode_exit_words[i].load(std::memory_order_relaxed);
            const op_entry *e = word ? decode(word) : nullptr;
            std::fprintf(stderr, " %s %llu", !word ? "native" : e ? e->name : "?", static_cast<unsigned long long>(n));
        }
    std::fprintf(stderr, "\n");
    {
        std::vector<std::pair<u64, unsigned>> ops;
        u64 all = 0;
        for (unsigned i = 0; i < 1024; ++i)
            if (const u64 v = g_exits_by_op[i].load(std::memory_order_relaxed)) ops.emplace_back(v, i), all += v;
        std::sort(ops.begin(), ops.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        std::fprintf(stderr, "[ppc ci] exits to the interpreter over the run, by instruction (one in 16 sampled, %llu):", static_cast<unsigned long long>(all));
        for (size_t i = 0; i < ops.size() && i < 24; ++i) {
            const char *name = ops[i].second == 1023 ? "(word unread)" : g_exit_op_names[ops[i].second].load();
            std::fprintf(stderr, "%s %s %.1f%%", i % 8 ? "" : "\n  ", name ? name : "?", 100.0 * static_cast<double>(ops[i].first) / static_cast<double>(std::max<u64>(all, 1)));
        }
        std::fprintf(stderr, "\n");
    }
    std::unordered_map<u64, u64> by_pc;
    u64 total = 0;
    for (const auto &e : exit_ring)
        if (const u64 v = e.load(std::memory_order_relaxed)) ++by_pc[v & ~1ull], ++total;
    std::vector<std::pair<u64, u64>> top(by_pc.begin(), by_pc.end());
    std::sort(top.begin(), top.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    std::fprintf(stderr, "[ppc ci] exits to the interpreter by address (XBOX360_EXIT_CENSUS, %llu samples of the last):",
                 static_cast<unsigned long long>(total));
    for (size_t i = 0; i < top.size() && i < 40; ++i)
        std::fprintf(stderr, "%s %08llx %.1f%%", i % 8 ? "" : "\n  ", static_cast<unsigned long long>(top[i].first), 100.0 * top[i].second / std::max<u64>(1, total));
    std::fprintf(stderr, "\n");
    // The top ones' instructions (their words, and the decoder's names).
    std::fprintf(stderr, "[ppc ci]   their instructions:");
    for (size_t i = 0; i < top.size() && i < 16; ++i)
        for (const auto &w : exit_words)
            if (const u64 v = w.load(std::memory_order_relaxed); (v >> 32) == static_cast<u32>(top[i].first)) {
                const u32 word = static_cast<u32>(v);
                const op_entry *e = word ? decode(word) : nullptr;
                std::fprintf(stderr, "%s %08llx %08x %s", i % 4 ? ";" : "\n  ", static_cast<unsigned long long>(top[i].first), word, e ? e->name : "?");
                break;
            }
    std::fprintf(stderr, "\n");
}

void engine::print_stats() const {
    const counters &s = stats;
    if (const u64 charged = device_charges.load(std::memory_order_relaxed))
        std::fprintf(stderr, "[ppc-ci] free running: %llu device accesses through the machine charged %u cycles each (inline ones too, uncounted here)\n",
                     static_cast<unsigned long long>(charged), device_cycles);
    {
        static const char *const names[16] = {"none", "miss", "budget", "interp", "pc64", "stale", "hot", "guard", "ee", "event", "mode", "yield"};
        u64 all = 0;
        for (const u64 n : s.chains_ended) all += n;
        std::fprintf(stderr, "[ppc-ci] chains ended, every way into C: %llu:", static_cast<unsigned long long>(all));
        for (u32 i = 0; i < 12; ++i)
            if (s.chains_ended[i]) std::fprintf(stderr, " %s %llu", names[i], static_cast<unsigned long long>(s.chains_ended[i]));
        std::fprintf(stderr, "; went on in place:");
        for (u32 i = 0; i < 12; ++i)
            if (s.went_on[i]) std::fprintf(stderr, " %s %llu", names[i], static_cast<unsigned long long>(s.went_on[i]));
        std::fprintf(stderr, "\n");
    }
    std::fprintf(stderr,
                 "[ppc-ci] blocks %llu (cells %llu, interpreter cells %llu), chain instructions %llu, interpreted %llu; "
                 "exits: miss %llu budget %llu interp %llu pc64 %llu; invalidated %llu; context switches %llu; "
                 "window maps %llu, slow accesses %llu, rebuilt for devices %llu\n",
                 static_cast<unsigned long long>(s.blocks_built), static_cast<unsigned long long>(s.cells_built),
                 static_cast<unsigned long long>(s.interp_cells), static_cast<unsigned long long>(s.chain_instructions),
                 static_cast<unsigned long long>(s.interpreted), static_cast<unsigned long long>(s.misses),
                 static_cast<unsigned long long>(s.budget_exits), static_cast<unsigned long long>(s.interp_exits),
                 static_cast<unsigned long long>(s.pc64_exits), static_cast<unsigned long long>(s.invalidated_blocks),
                 static_cast<unsigned long long>(s.contexts), static_cast<unsigned long long>(s.window_maps),
                 static_cast<unsigned long long>(s.slow_accesses), static_cast<unsigned long long>(s.io_rebuilds));
    if (code_looks)
        std::fprintf(stderr, "[ppc-ci] native code against RAM: %llu looks, %llu words, %llu blocks found old at two looks running; %llu times one whose trace was planned over a word that differs now, its code ending before it\n", static_cast<unsigned long long>(code_looks),
                     static_cast<unsigned long long>(code_words), static_cast<unsigned long long>(code_old), static_cast<unsigned long long>(code_planned));
    std::fprintf(stderr, "[ppc-ci] pages' code dropped (their blocks), by why: icbi %llu (%llu), RAM written %llu (%llu), traces through a dropped page %llu (%llu), "
                         "device cells forgotten %llu (%llu), a block rebuilt for a device %llu (%llu), a mapping gone %llu (%llu)\n",
                 static_cast<unsigned long long>(s.gone_pages[0]), static_cast<unsigned long long>(s.gone_blocks[0]), static_cast<unsigned long long>(s.gone_pages[1]),
                 static_cast<unsigned long long>(s.gone_blocks[1]), static_cast<unsigned long long>(s.gone_pages[2]), static_cast<unsigned long long>(s.gone_blocks[2]),
                 static_cast<unsigned long long>(s.gone_pages[3]), static_cast<unsigned long long>(s.gone_blocks[3]), static_cast<unsigned long long>(s.gone_pages[4]),
                 static_cast<unsigned long long>(s.gone_blocks[4]), static_cast<unsigned long long>(s.gone_pages[5]), static_cast<unsigned long long>(s.gone_blocks[5]));
    std::fprintf(stderr, "[ppc-ci] compiles: %llu queued, %llu hot blocks waited for a queued trace, at most %llu queued at once; "
                         "%llu hot exits taken up again (made outside the loop)\n",
                 static_cast<unsigned long long>(s.native_queued), static_cast<unsigned long long>(s.covered_waits),
                 static_cast<unsigned long long>(s.most_queued), static_cast<unsigned long long>(s.hot_rearmed));
    std::fprintf(stderr, "[ppc-ci] pages traces run on into: %llu lost or changed their mapping (blocks of %llu pages dropped for it), %llu found changed at a compile\n",
                 static_cast<unsigned long long>(s.mappings_gone), static_cast<unsigned long long>(s.mapping_pages), static_cast<unsigned long long>(s.mappings_missed));
    std::fprintf(stderr, "[ppc-ci] chain ends: %llu kicks, %llu leave_soon, %llu yield exits, %llu event exits; %llu runs (%.0f instructions "
                         "given each), %llu returned with budget left\n",
                 static_cast<unsigned long long>(s.kicks_called), static_cast<unsigned long long>(s.leave_soon_called),
                 static_cast<unsigned long long>(s.yield_exits), static_cast<unsigned long long>(s.event_exits),
                 static_cast<unsigned long long>(s.runs), s.runs ? static_cast<double>(s.run_budget) / static_cast<double>(s.runs) : 0.0,
                 static_cast<unsigned long long>(s.runs_with_budget_left));
    std::vector<std::pair<u64, u64>> pages(s.slow_pages.begin(), s.slow_pages.end());
    std::sort(pages.begin(), pages.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    std::fprintf(stderr, "[ppc-ci] key folding: %llu keyed blocks built, %llu chains entered at a folded PC", static_cast<unsigned long long>(s.keyed_blocks),
                 static_cast<unsigned long long>(s.folded_entries));
    if (key_stats)
        std::fprintf(stderr, "; %llu entries under another key than a block's first, in %llu blocks (XBOX360_KEY_STATS)",
                     static_cast<unsigned long long>(g_key_entries.load()), static_cast<unsigned long long>(g_key_blocks.load()));
    std::fprintf(stderr, "\n");
    std::fprintf(stderr, "[ppc-ci] empty aperture slots: %llu whose block was there already, %llu built, %llu of these not published; %llu outside RAM, "
                         "stepped\n",
                 static_cast<unsigned long long>(s.misses_found), static_cast<unsigned long long>(s.misses_built),
                 static_cast<unsigned long long>(s.misses_unpublished), static_cast<unsigned long long>(s.misses_stepped));
    std::fprintf(stderr, "[ppc-ci] slow accesses: above 4 GB %llu, refused %llu; by page:\n",
                 static_cast<unsigned long long>(s.slow_outside), static_cast<unsigned long long>(s.slow_refused));
    for (size_t i = 0; i < pages.size() && i < 12; ++i)
        std::fprintf(stderr, "[ppc-ci]   %s %016llx %llu\n", (pages[i].first >> 63) ? "write" : "read ",
                     static_cast<unsigned long long>((pages[i].first & ~(3ull << 62)) | (((pages[i].first >> 62) & 1) << 63)),
                     static_cast<unsigned long long>(pages[i].second));
    if (!jit) return;
    std::fprintf(stderr, "[ppc-jit] blocks built at their first run on the thread that runs them: %llu in %.1f ms (%.1f us each); every compile %.1f ms\n",
                 static_cast<unsigned long long>(stats.blocks_built), static_cast<double>(build_ns.load()) / 1e6,
                 stats.blocks_built ? static_cast<double>(build_ns.load()) / 1e3 / static_cast<double>(stats.blocks_built) : 0.0, static_cast<double>(compile_ns.load()) / 1e6);
    std::fprintf(stderr, "[ppc-jit] native blocks %llu (instructions %llu), refused %llu; queued %llu, stale %llu, "
                         "published at hot exits %llu; faults: maps %llu, left %llu, taken at the site %llu; side tails found %llu, compiled %llu\n",
                 static_cast<unsigned long long>(s.native_blocks), static_cast<unsigned long long>(s.native_instructions_compiled),
                 static_cast<unsigned long long>(s.native_refused), static_cast<unsigned long long>(s.native_queued),
                 static_cast<unsigned long long>(s.native_stale), static_cast<unsigned long long>(s.native_published),
                 static_cast<unsigned long long>(s.native_window_maps), static_cast<unsigned long long>(s.native_slow),
                 static_cast<unsigned long long>(s.native_faults_taken),
                 static_cast<unsigned long long>(s.side_tails), static_cast<unsigned long long>(jit::side_tails_compiled.load()));
    std::vector<std::pair<std::string, u64>> ends(s.native_ends.begin(), s.native_ends.end());
    std::sort(ends.begin(), ends.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    std::fprintf(stderr, "[ppc-jit] spin hints that handed the core to its other thread %llu\n", static_cast<unsigned long long>(s.yield_exits));
    std::fprintf(stderr, "[ppc-jit] guard exits %llu, event exits %llu (at back edges %llu); chains entered in the FP-off context %llu, VEC-off %llu, both %llu; with FPSCR[RN] not nearest %llu\n",
                 static_cast<unsigned long long>(s.guard_exits), static_cast<unsigned long long>(s.event_exits),
                 static_cast<unsigned long long>(s.back_edge_events),
                 static_cast<unsigned long long>(s.context_entries[1]),
                 static_cast<unsigned long long>(s.context_entries[2]), static_cast<unsigned long long>(s.context_entries[3]),
                 static_cast<unsigned long long>(s.rn_entries));
    if (s.forced_slow) std::fprintf(stderr, "[ppc-jit] rule 4's test: %llu native faults sent the slow way\n", static_cast<unsigned long long>(s.forced_slow));
    if (s.armed_kicks || s.exit_context_kicks || s.handed_exits) {
        const double us = s.armed_kicks ? 1e6 / static_cast<double>(host_tick_hz()) / static_cast<double>(s.armed_kicks) : 0;
        std::fprintf(stderr, "[ppc-jit] kicks in a chain: %llu to the exit context, %llu arming pages (%.2f us disarming on average); the exit context given by a call: %llu\n",
                     static_cast<unsigned long long>(s.exit_context_kicks), static_cast<unsigned long long>(s.armed_kicks),
                     static_cast<double>(s.disarm_ticks) * us, static_cast<unsigned long long>(s.handed_exits));
    }
    if (s.unit_traps) std::fprintf(stderr, "[ppc-jit] units' guards inside blocks, their interrupts raised there: %llu\n", static_cast<unsigned long long>(s.unit_traps));
    std::fprintf(stderr, "[ppc-jit] guard exits where: MSR[FP] clear %llu, FPSCR[RN] not nearest %llu, FPSCR[NI] %llu, MSR[VEC] clear %llu, VSCR[NJ] clear %llu\n",
                 static_cast<unsigned long long>(s.guard_why[0]), static_cast<unsigned long long>(s.guard_why[1]),
                 static_cast<unsigned long long>(s.guard_why[2]), static_cast<unsigned long long>(s.guard_why[3]),
                 static_cast<unsigned long long>(s.guard_why[4]));
    u64 reused = 0, freed = 0;
    jit::pool_counts(reused, freed);
    size_t waiting = 0;
    for (const auto &[page, keys] : pending_links) waiting += keys.size();
    std::fprintf(stderr, "[ppc-jit] hard links made %llu, waiting %zu; into other pages made %llu, cut %llu; the CI's links %llu\n",
                 static_cast<unsigned long long>(links_made), waiting, static_cast<unsigned long long>(far_links_made),
                 static_cast<unsigned long long>(far_links_cut), static_cast<unsigned long long>(ci_links));
    {
        std::unordered_set<u32> different;
        u64 traces = 0, instructions = 0, bytes = 0;
        for (const auto &[code, nb] : by_code) {
            if (nb->first) continue;
            ++traces, instructions += nb->n, bytes += nb->code_bytes;
            for (const auto &sg : nb->segments)
                for (u32 i = 0; i < sg.n; ++i) different.insert(sg.physical + 4 * i);
        }
        if (s.regions) {
            std::fprintf(stderr, "[ppc-jit] looking for regions, on the guest's threads under the engine's lock: %llu times, %.1f us each, the longest %.0f us; for traces %.1f us; "
                                 "made from a function's start for a place past it: %llu; places in a region already: %llu; regions without the place they were made for: %llu; cut by the limits %llu, %llu blocks left out\n",
                         static_cast<unsigned long long>(s.region_looks), static_cast<double>(s.region_look_ns) / 1e3 / static_cast<double>(std::max<u64>(s.region_looks, 1)),
                         static_cast<double>(s.region_look_most) / 1e3, static_cast<double>(s.trace_look_ns) / 1e3 / static_cast<double>(std::max<u64>(s.region_looks, 1)),
                         static_cast<unsigned long long>(s.region_from_start), static_cast<unsigned long long>(s.region_had), static_cast<unsigned long long>(regions_past.load()),
                         static_cast<unsigned long long>(regions_cut.load()), static_cast<unsigned long long>(regions_left_out.load()));
            std::fprintf(stderr, "[ppc-jit] regions made %llu, %.1f blocks and %.0f instructions each, %llu ways in where calls return; %llu refused, their traces instead\n", static_cast<unsigned long long>(s.regions),
                         static_cast<double>(s.region_blocks) / static_cast<double>(s.regions), static_cast<double>(s.region_instructions) / static_cast<double>(s.regions), static_cast<unsigned long long>(s.region_ways_in),
                         static_cast<unsigned long long>(regions_refused.load(std::memory_order_relaxed)));
        }
        std::fprintf(stderr, "[ppc-jit] traces there now: %llu of %llu instructions, %zu different ones, %llu bytes of code\n",
                     static_cast<unsigned long long>(traces), static_cast<unsigned long long>(instructions), different.size(), static_cast<unsigned long long>(bytes));
    }
    std::fprintf(stderr, "[ppc-jit] code memory: blocks freed %llu, allocations reused %llu\n",
                 static_cast<unsigned long long>(freed), static_cast<unsigned long long>(reused));
        if (jit::note_checks[0] | jit::note_checks[1] | jit::note_checks[2])
            std::fprintf(stderr, "[ppc-jit] returns by notes checked: %llu to the aperture's code, %llu not linked, %llu to other native code (the last at %08llx: %llx, the aperture's %llx), %llu where the aperture has none now\n",
                         static_cast<unsigned long long>(jit::note_checks[0]), static_cast<unsigned long long>(jit::note_checks[1]), static_cast<unsigned long long>(jit::note_checks[2]),
                         static_cast<unsigned long long>(jit::note_checks[3]), static_cast<unsigned long long>(jit::note_checks[4]), static_cast<unsigned long long>(jit::note_checks[5]),
                         static_cast<unsigned long long>(jit::note_checks[6]));
    std::fprintf(stderr, "[ppc-jit] native code stopped before:");
    for (size_t i = 0; i < ends.size() && i < 24; ++i)
        std::fprintf(stderr, " %s %llu", ends[i].first.c_str(), static_cast<unsigned long long>(ends[i].second));
    std::fprintf(stderr, "\n");    if (!census) return;
    // The census: what ran natively, and where native code that ran ended, by its executions (the
    // blocks alive now: those invalidated took their counts with them).
    std::unordered_map<std::string, u64> weighted;
    u64 entries = 0, branch_ends = 0;
    for (const auto &[code, nb] : by_code) {
        entries += nb->executions;
        if (!nb->end_op) {
            branch_ends += nb->executions;
            continue;
        }
        const op_entry *e = decode(nb->end_op);
        weighted[e ? e->name : "(unknown)"] += nb->executions;
    }
    std::vector<std::pair<std::string, u64>> hot(weighted.begin(), weighted.end());
    std::sort(hot.begin(), hot.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    std::fprintf(stderr, "[ppc-jit census] native %llu of %llu chain instructions (%.1f%%); native entries %llu, %llu ending at their branch\n",
                 static_cast<unsigned long long>(s.native_run), static_cast<unsigned long long>(s.chain_instructions),
                 s.chain_instructions ? 100.0 * static_cast<double>(s.native_run) / static_cast<double>(s.chain_instructions) : 0.0,
                 static_cast<unsigned long long>(entries), static_cast<unsigned long long>(branch_ends));
    // How much of it runs in 64-bit mode (MSR[SF]), where each access folds an address above 4 GB
    // into the window's unmapped half: by entries times instructions.
    u64 weight_all = 0, weight_sf = 0;
    for (const auto &[code, nb] : by_code) {
        weight_all += nb->executions * nb->n;
        if (nb->sf) weight_sf += nb->executions * nb->n;
    }
    std::fprintf(stderr, "[ppc-jit census] 64-bit mode: %.1f%% of native entries by their instructions\n",
                 weight_all ? 100.0 * static_cast<double>(weight_sf) / static_cast<double>(weight_all) : 0.0);
    std::vector<const jit::native_block *> top;
    for (const auto &[code, nb] : by_code) top.push_back(nb);
    std::sort(top.begin(), top.end(), [](const auto *a, const auto *b) { return a->executions > b->executions; });
    std::fprintf(stderr, "[ppc-jit census] hottest native blocks (address, physical, instructions, entries):");
    for (size_t i = 0; i < top.size() && i < 16; ++i)
        std::fprintf(stderr, " %08llx/%08x/%u/%llu", static_cast<unsigned long long>(top[i]->ea), top[i]->physical, top[i]->n,
                     static_cast<unsigned long long>(top[i]->executions));
    std::fprintf(stderr, "\n");
    // What native code calls C for, by its blocks' entries (a loop's rounds not counted).
    std::map<std::string, u64> called;
    for (const auto &[code, nb] : by_code)
        for (u32 op : nb->calls) {
            const op_entry *e = decode(op);
            called[e ? e->name : "(unknown)"] += nb->executions;
        }
    // The same as they ran (loop rounds included), each call's own count.
    std::map<std::string, u64> ran;
    for (const auto &[code, nb] : by_code)
        for (size_t i = 0; i < nb->calls.size() && i < nb->call_slots.size(); ++i)
            if (nb->call_slots[i] != ~0u) {
                const op_entry *e = decode(nb->calls[i]);
                ran[e ? e->name : "(unknown)"] += jit::call_site_counts[nb->call_slots[i]];
            }
    {
        std::vector<std::pair<std::string, u64>> r(ran.begin(), ran.end());
        std::sort(r.begin(), r.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        std::fprintf(stderr, "[ppc-jit census] native code's calls to C as they ran:");
        for (size_t i = 0; i < r.size() && i < 24 && r[i].second; ++i)
            std::fprintf(stderr, " %s %llu", r[i].first.c_str(), static_cast<unsigned long long>(r[i].second));
        std::fprintf(stderr, "\n");
    }
    std::vector<std::pair<std::string, u64>> calls(called.begin(), called.end());
    std::sort(calls.begin(), calls.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    // The device accesses native code does itself (io_spec), by its blocks' entries.
    {
        u64 spec_entries = 0, blocks_with = 0;
        for (const auto &[code, nb] : by_code)
            if (nb->specialized) spec_entries += nb->executions * nb->specialized, ++blocks_with;
        std::fprintf(stderr, "[ppc-jit census] specialized device cells: %llu resolved in traces, their pages dropped at %llu translation changes; in %llu blocks, %llu by entries\n",
                     static_cast<unsigned long long>(s.io_specs_made), static_cast<unsigned long long>(s.io_specs_forgotten),
                     static_cast<unsigned long long>(blocks_with), static_cast<unsigned long long>(spec_entries));
    }
    // How native code's conditional branches decide, by its blocks' entries.
    u64 on_flags = 0, on_bit = 0, on_reg = 0;
    for (const auto &[code, nb] : by_code) {
        on_flags += nb->executions * nb->flag_branches;
        on_bit += nb->executions * nb->bit_branches;
        on_reg += nb->executions * nb->reg_branches;
    }
    if (const u64 all = on_flags + on_bit + on_reg)
        std::fprintf(stderr, "[ppc-jit census] conditional branches by entries: on NZCV %.1f%%, on a CR bit (tbz/tbnz) %.1f%%, on a register %.1f%%\n",
                     100.0 * static_cast<double>(on_flags) / static_cast<double>(all), 100.0 * static_cast<double>(on_bit) / static_cast<double>(all),
                     100.0 * static_cast<double>(on_reg) / static_cast<double>(all));
    std::fprintf(stderr, "[ppc-jit census] native code's calls to C, by its blocks' entries:");
    for (size_t i = 0; i < calls.size() && i < 24; ++i)
        std::fprintf(stderr, " %s %llu", calls[i].first.c_str(), static_cast<unsigned long long>(calls[i].second));
    std::fprintf(stderr, "\n");
    std::fprintf(stderr, "[ppc-jit census] native code ended before, by executions:");
    for (size_t i = 0; i < hot.size() && i < 24; ++i)
        std::fprintf(stderr, " %s %llu", hot[i].first.c_str(), static_cast<unsigned long long>(hot[i].second));
    std::fprintf(stderr, "\n");
    // Native code's calls into C as they ran (loop rounds included): divide by the run's guest
    // seconds and frames for the rate (the owner's bound: a few thousand a second).
    std::fprintf(stderr, "[ppc-jit census] native calls into C: device %llu, time base %llu, interpreter %llu, host call %llu\n",
                 static_cast<unsigned long long>(s.native_calls[0]), static_cast<unsigned long long>(s.native_calls[1]),
                 static_cast<unsigned long long>(s.native_calls[2]), static_cast<unsigned long long>(s.native_calls[3]));
    // Each piece of guest state's reads and writes in native code, by each block's entries plus its
    // loop's rounds (each round runs the whole trace again), the hottest first: what pinning it in
    // a host register would save (and how much of all native traffic it is).
    {
        using namespace jit::use_key;
        std::vector<u64> rd(COUNT), wr(COUNT);
        u64 rounds = 0;
        for (const auto &[code, nb] : by_code) {
            rounds += nb->rounds;
            const u64 weight = nb->executions + nb->rounds;
            for (u32 k = 0; k < COUNT && k < nb->use_r.size(); ++k) rd[k] += weight * nb->use_r[k], wr[k] += weight * nb->use_w[k];
        }
        u64 all = 0;
        std::vector<u32> keys(COUNT);
        for (u32 k = 0; k < COUNT; ++k) keys[k] = k, all += rd[k] + wr[k];
        std::sort(keys.begin(), keys.end(), [&](u32 x, u32 y) { return rd[x] + wr[x] > rd[y] + wr[y]; });
        const auto name = [](u32 k) {
            char b[8];
            if (k < VR) std::snprintf(b, sizeof b, "r%u", k);
            else if (k < FPR) std::snprintf(b, sizeof b, "v%u", k - VR);
            else if (k < CR) std::snprintf(b, sizeof b, "f%u", k - FPR);
            else if (k < LR) std::snprintf(b, sizeof b, "cr%u", k - CR);
            else std::snprintf(b, sizeof b, "%s", k == LR ? "lr" : k == CTR ? "ctr" : "xer");
            return std::string(b);
        };
        std::fprintf(stderr, "[ppc-jit census] loop rounds %llu; guest state uses by entries and rounds (reads/writes, share of all):",
                     static_cast<unsigned long long>(rounds));
        for (u32 i = 0; i < 24 && i < COUNT && rd[keys[i]] + wr[keys[i]]; ++i)
            std::fprintf(stderr, " %s %llu/%llu %.1f%%", name(keys[i]).c_str(), static_cast<unsigned long long>(rd[keys[i]]),
                         static_cast<unsigned long long>(wr[keys[i]]),
                         all ? 100.0 * static_cast<double>(rd[keys[i]] + wr[keys[i]]) / static_cast<double>(all) : 0.0);
        std::fprintf(stderr, "\n");
    }
}

} // namespace PPC::ci

void PPC::jit::call_out() { PPC::ci::call_out(); }
u64 PPC::jit::called_out(void *state, bool done) { return PPC::ci::called_out(state, done); }
