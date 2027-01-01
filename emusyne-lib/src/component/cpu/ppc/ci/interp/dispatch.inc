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
