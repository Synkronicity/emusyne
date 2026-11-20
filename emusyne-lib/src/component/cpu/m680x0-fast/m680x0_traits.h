#pragma once

#include "m680x0_defs.h"
#include "m680x0_cycles.inc"

namespace M68x {

// Compile-time CPU-family "what does this generation do" contract. Replaces scattered
// `if constexpr (cpukind >= M68K_M68020) ... else ...` checks at individual uop call sites with
// a single, named, inheritance-chained policy per generation -- each level only overrides what's
// actually DIFFERENT from its parent (M68020 inherits M68010's MOVEC register set unchanged,
// format2 framing is new at M68020, etc). Deliberately NOT virtual/runtime dispatch -- every
// method here is `static` and templated on the caller's own core type, resolved entirely at
// compile time, so `core<cpukind>` still compiles down to the same flat, branch-free-per-
// instantiation code it always has; this only names and centralizes WHICH branch a given
// generation takes, instead of every call site re-deriving the same family rule inline.

template<M68x_kinds cpu_kind>
struct cpu_traits;

template<M68x_kinds cpu_kind>
struct prefetch_policy;

template<>
struct prefetch_policy<M68K_M68000> {
    // Current executable model: visible 68000-style two-word instruction stream (IR/IRC).
    // Later 010/020/040 work should override behavior here instead of open-coding more
    // cpukind checks at individual uops.
    static constexpr u32 visible_queue_words = 2;

    template<class core_t>
    static void stage_program_fetch(core_t &cpu) {
        cpu.pins.FC = (cpu.regs.SR.S ? 4 : 0) | 2;
        cpu.pins.LDS = cpu.pins.UDS = 1;
        cpu.pins.RW = 0;
        cpu.pins.Addr = cpu.regs.PC & cpu_traits<core_t::cpu_type>::address_mask;
        cpu.state.bus_cycle.addr = cpu.regs.PC & cpu_traits<core_t::cpu_type>::address_mask;
    }

    template<class core_t>
    static void deassert_program_fetch(core_t &cpu) {
        cpu.pins.DTACK = cpu.pins.VPA = cpu.pins.VMA = 0;
        cpu.pins.AS = 0;
        cpu.pins.LDS = cpu.pins.UDS = 0;
    }

    template<class core_t>
    static void commit_fetched_word(core_t &cpu, u32 word) {
        cpu.regs.PC += 2;
        cpu.regs.IR = cpu.regs.IRC;
        cpu.regs.IRC = word & 0xFFFF;
    }

    template<class core_t>
    static void advance_consumed_word(core_t &cpu) {
        cpu.regs.PC += 2;
    }
};

template<>
struct prefetch_policy<M68K_M68010> : prefetch_policy<M68K_M68000> {};
template<>
struct prefetch_policy<M68K_M68020> : prefetch_policy<M68K_M68010> {};
template<>
struct prefetch_policy<M68K_M68040> : prefetch_policy<M68K_M68020> {};

template<>
struct cpu_traits<M68K_M68000> {
    // Physical address-pin width: 68000/68010 drive 24 lines (A0 is UDS/LDS, so the mask
    // also clears bit 0); 68020+ drive all 32. Every bus-address staging site masks with
    // this, so a 68000 instance stays byte-identical to the pre-32-bit code.
    static constexpr u32 address_mask = 0xFFFFFEu;
    // Guest-cycle model: the 68000 charges 1 cycle per uop (its chains ARE the hardware-
    // validated cycle model). 68010+ instead charge the corpus oracle's per-opcode table
    // at instruction end (see m680x0_cycles.inc + core::pending_cycle_charge) -- a real
    // 68040 retires most instructions in 1-3 cycles, nothing like its uop count.
    static constexpr bool table_timing = false;
    static constexpr const u8 *cycle_table = nullptr;
    static constexpr const u8 *exc_cycle_table = nullptr;
    // Dynamic-cost constants from the oracle's per-generation configuration (only read
    // under table_timing): rotate/shift per-bit shift amount, MOVEM per-register shift
    // amounts, Bcc.B not-taken adjustment (negative!), DBcc counter-expired extra.
    static constexpr i32 cyc_shift = 0;
    static constexpr i32 cyc_movem_w = 0;
    static constexpr i32 cyc_movem_l = 0;
    static constexpr i32 cyc_bcc_notake_b = 0;
    static constexpr i32 cyc_dbcc_f_exp = 0;
    static constexpr bool has_vbr = false;
    static constexpr bool has_format2_frames = false;
    // 68000/68010 fault on ANY odd-address word/long DATA access; 68020+ relaxed this to only
    // fault on odd instruction-stream fetches (real 68k architectural fact, not a jocasta
    // quirk) -- this single flag replaces the ~19 identical `cpukind <= M68K_M68010` checks
    // scattered across m680x0_exec.h's own address-error gates.
    static constexpr bool strict_data_alignment = true;
    static constexpr M68x_kinds kind = M68K_M68000;

    // MOVEC control-register set (68000 never decodes MOVEC at all -- these are only ever
    // called on 68010+, kept here purely so the inheritance chain has a base to extend).
    template<class core_t>
    static bool read_movec_reg(core_t &, u32, u32 &) { return false; }
    template<class core_t>
    static bool write_movec_reg(core_t &, u32, u32) { return false; }
};

template<>
struct cpu_traits<M68K_M68010> : cpu_traits<M68K_M68000> {
    static constexpr bool has_vbr = true;
    static constexpr M68x_kinds kind = M68K_M68010;
    static constexpr bool table_timing = true;
    static constexpr const u8 *cycle_table = CYCLE_TABLE_68010;
    static constexpr const u8 *exc_cycle_table = EXC_CYCLE_TABLE_68010;
    static constexpr i32 cyc_shift = 1;
    static constexpr i32 cyc_movem_w = 2;
    static constexpr i32 cyc_movem_l = 3;
    static constexpr i32 cyc_bcc_notake_b = -4;
    static constexpr i32 cyc_dbcc_f_exp = 6;

    template<class core_t>
    static bool read_movec_reg(core_t &cpu, u32 sel, u32 &out_val) {
        switch (sel) {
            case 0x000: out_val = cpu.regs.SFC; return true;
            case 0x001: out_val = cpu.regs.DFC; return true;
            case 0x800: out_val = cpu.regs.ASP; return true;
            case 0x801: out_val = cpu.regs.VBR; return true;
            default: return false;
        }
    }
    template<class core_t>
    static bool write_movec_reg(core_t &cpu, u32 sel, u32 val) {
        switch (sel) {
            case 0x000: cpu.regs.SFC = val & 7; return true;
            case 0x001: cpu.regs.DFC = val & 7; return true;
            case 0x800: cpu.regs.ASP = val; return true;
            case 0x801: cpu.regs.VBR = val; return true;
            default: return false;
        }
    }
};

template<>
struct cpu_traits<M68K_M68020> : cpu_traits<M68K_M68010> {
    // Full 32-bit address bus, bit0 INCLUDED: 020+ allow misaligned data accesses, and the
    // 16-bit speed callout needs the true low bit so systems can apply logical byte-merge
    // semantics for odd word cycles (the Quadra ROM's write-strobe POST verifies exactly
    // this; the SST harness matches addresses LSB-masked and its byte apply is addr|1, so
    // corpus behavior is unchanged -- misaligned word/long EAs never appear in the corpus).
    static constexpr u32 address_mask = 0xFFFFFFFFu;
    static constexpr const u8 *cycle_table = CYCLE_TABLE_68020;
    static constexpr const u8 *exc_cycle_table = EXC_CYCLE_TABLE_68020;
    static constexpr i32 cyc_shift = 0;
    static constexpr i32 cyc_movem_l = 2;
    static constexpr i32 cyc_bcc_notake_b = -2;
    static constexpr i32 cyc_dbcc_f_exp = 4;
    static constexpr bool has_format2_frames = true;
    static constexpr bool strict_data_alignment = false;
    static constexpr M68x_kinds kind = M68K_M68020;

    // CACR/CAAR/MSP/ISP (68020+) are NOT added to read_movec_reg/write_movec_reg here -- there is no
    // backing REGS storage for them yet (see quadra_605-lc475/task tracking), and accepting the
    // selector as "valid" without anywhere to actually read/write it would silently misbehave.
    // Extend read_movec_reg/write_movec_reg here (and add the register storage) when that's picked up.
};

template<>
struct cpu_traits<M68K_M68040> : cpu_traits<M68K_M68020> {
    static constexpr M68x_kinds kind = M68K_M68040;
    static constexpr const u8 *cycle_table = CYCLE_TABLE_68040;
    static constexpr const u8 *exc_cycle_table = EXC_CYCLE_TABLE_68040;

    // 68040 MMU register file + CACR (storage in core<>, see the MMU block in m680x0.h).
    // NOTE: Musashi (the SST oracle) accepts these selectors but implements them as no-ops
    // ("TODO" stubs) -- the corpus never draws them, so implementing them for REAL here is
    // corpus-safe and matches actual silicon. Any MMU-register write drops the whole
    // soft-TLB (coarser than strictly required; correct and cheap at OS frequency).
    template<class core_t>
    static bool read_movec_reg(core_t &cpu, u32 sel, u32 &out_val) {
        switch (sel) {
            case 0x002: out_val = cpu.cacr; return true;
            case 0x003: out_val = cpu.mmu_tc; return true;
            case 0x004: out_val = cpu.mmu_itt[0]; return true;
            case 0x005: out_val = cpu.mmu_itt[1]; return true;
            case 0x006: out_val = cpu.mmu_dtt[0]; return true;
            case 0x007: out_val = cpu.mmu_dtt[1]; return true;
            case 0x805: out_val = cpu.mmu_sr; return true;
            case 0x806: out_val = cpu.mmu_urp; return true;
            case 0x807: out_val = cpu.mmu_srp; return true;
            default: return cpu_traits<M68K_M68010>::read_movec_reg(cpu, sel, out_val);
        }
    }
    template<class core_t>
    static bool write_movec_reg(core_t &cpu, u32 sel, u32 val) {
        switch (sel) {
            case 0x002: cpu.cacr = val; return true;
            case 0x003: cpu.mmu_tc = val; cpu.mmu_tlb_flush_all(false); return true;
            case 0x004: cpu.mmu_itt[0] = val; cpu.mmu_tlb_flush_all(false); return true;
            case 0x005: cpu.mmu_itt[1] = val; cpu.mmu_tlb_flush_all(false); return true;
            case 0x006: cpu.mmu_dtt[0] = val; cpu.mmu_tlb_flush_all(false); return true;
            case 0x007: cpu.mmu_dtt[1] = val; cpu.mmu_tlb_flush_all(false); return true;
            case 0x805: cpu.mmu_sr = val; return true;
            case 0x806: cpu.mmu_urp = val; cpu.mmu_tlb_flush_all(false); return true;
            case 0x807: cpu.mmu_srp = val; cpu.mmu_tlb_flush_all(false); return true;
            default: return cpu_traits<M68K_M68010>::write_movec_reg(cpu, sel, val);
        }
    }
};

// Sibling policy to cpu_traits: "which frame/PC-adjustment does raising exception X actually
// use on this generation," pulled out of individual uop bodies into one named contract per
// exception family. Same non-virtual, compile-time-only inheritance chain and same caveat as
// cpu_traits above. The named convenience entries below redispatch through core_t::cpu_type before
// calling overridable lower-level hooks such as enter_trap(), so inherited methods still pick up
// the 020+/040 family frame behavior without a runtime vtable.
template<M68x_kinds cpu_kind>
struct exception_policy;

template<>
struct exception_policy<M68K_M68000> {
    // Group-2 SIMPLE traps: illegal instruction, A-line (line 1010), F-line (line 1111),
    // privilege violation, TRAP #n. Same plain 4-word frame on every real 68k generation --
    // unlike CHK/TRAPV/TRAPcc/zero-divide (Musashi's OWN "format-2-on-020+" bucket, see
    // enter_trap below), this bucket never gained a format2 variant at 68020+, so there is
    // (currently) nothing for a generation to override here -- the override point exists so a
    // real per-generation difference in this bucket (if one is ever found) has one place to go,
    // instead of a callers having to fan a new `if constexpr` out across every one of these
    // call sites again.
    template<class core_t>
    static void enter_simple_trap(core_t &cpu, u32 vector, i32 wait_cycles, u32 pc) {
        cpu.enter_group12(vector, wait_cycles, pc);
    }

    template<class core_t>
    static void enter_privilege_violation(core_t &cpu) {
        exception_policy<core_t::cpu_type>::enter_simple_trap(cpu, M68x::IV_privilege_violation, 4, cpu.regs.PC - 2);
    }

    template<class core_t>
    static void enter_trap_instruction(core_t &cpu) {
        // TRAP #n is an explicit software trap (base + exc cost), NOT a fault -- so it goes
        // straight to enter_group12 with net_flat=false rather than through enter_simple_trap
        // (which is the flat-netting FAULT path). Frame is the same plain 4-word format-0 frame.
        cpu.enter_group12(cpu.ins->ea[0].reg + 32, 3, cpu.regs.PC, false);
    }

    template<class core_t>
    static void enter_line1010(core_t &cpu) {
        exception_policy<core_t::cpu_type>::enter_simple_trap(cpu, M68x::IV_line1010, 3, cpu.regs.PC - 2);
    }

    template<class core_t>
    static void enter_line1111(core_t &cpu) {
        exception_policy<core_t::cpu_type>::enter_simple_trap(cpu, M68x::IV_line1111, 3, cpu.regs.PC - 2);
    }

    template<class core_t>
    static void enter_illegal_instruction(core_t &cpu) {
        exception_policy<core_t::cpu_type>::enter_simple_trap(cpu, M68x::IV_illegal_instruction, 3, cpu.regs.PC - 2);
    }

    template<class core_t>
    static void enter_illegal_extension_word(core_t &cpu) {
        exception_policy<core_t::cpu_type>::enter_simple_trap(cpu, M68x::IV_illegal_instruction, 3, cpu.regs.PC - 4);
    }

    // Group-2 trap exceptions (CHK-out-of-range/TRAPV/TRAPcc/zero-divide) share Musashi's own
    // m68ki_exception_trap plumbing. `true_pc` is the GENUINE, generation-independent fault PC
    // (what should end up in the pushed frame) -- callers compute it once, the same way on every
    // generation; only the MECHANISM of getting it there differs. enter_group12 subtracts 2
    // internally (see its own doc), so this level re-adds that 2 to cancel it back out; 68020+
    // overrides this to call enter_group12_format2 instead, which takes the true PC directly
    // with no internal adjustment.
    template<class core_t>
    static void enter_trap(core_t &cpu, u32 vector, i32 wait_cycles, u32 true_pc, u32 /*last_decode_pc*/) {
        cpu.enter_group12(vector, wait_cycles, true_pc + 2, /*net_flat=*/false);
    }

    template<class core_t>
    static void enter_zero_divide(core_t &cpu) {
        exception_policy<core_t::cpu_type>::enter_trap(cpu, M68x::IV_zero_divide, 4, cpu.regs.PC - 6, cpu.last_decode_pc);
    }

    template<class core_t>
    static void enter_divl_zero_divide(core_t &cpu) {
        exception_policy<core_t::cpu_type>::enter_trap(cpu, M68x::IV_zero_divide, 4, cpu.regs.PC - 4, cpu.last_decode_pc);
    }

    template<class core_t>
    static void enter_trapv(core_t &cpu) {
        exception_policy<core_t::cpu_type>::enter_trap(cpu, M68x::IV_trapv_instruction, 0, cpu.regs.PC - 4, cpu.last_decode_pc);
    }

    template<class core_t>
    static void enter_trapcc(core_t &cpu) {
        exception_policy<core_t::cpu_type>::enter_trapv(cpu);
    }

    template<class core_t>
    static void enter_chk2_cmp2_trap(core_t &cpu) {
        exception_policy<core_t::cpu_type>::enter_trap(cpu, M68x::IV_chk_instruction, 0, cpu.regs.PC, cpu.last_decode_pc);
    }

    // CHK specifically needs its own trap-pc formula (not just format2-or-not) because of the
    // ext1-family EA decoupling fix -- see UOP_CHK's own doc in m680x0_exec.h for the full
    // corpus-verified rationale (regs.PC can't be trusted directly once a memory-indirect EA's
    // silent-consume timing changed). 68000 never actually reaches CHK's trapping path through
    // this exact call (68000's own CHK uses the plain, pre-ext1-family code entirely), but this
    // keeps the inheritance chain uniform.
    template<class core_t>
    static void enter_chk_trap(core_t &cpu, i32 wait_cycles, bool /*ext1_family*/, u32 /*last_decode_pc*/) {
        cpu.enter_group12(M68x::IV_chk_instruction, wait_cycles, cpu.regs.PC, /*net_flat=*/false);
    }

    // Group-0 (address/bus error): identical 7-word frame on every generation -- there is no
    // format2 variant for group0 at all (only the group-12 trap bucket above gained one at
    // 68020+). trigger_address_error is already core<>'s own single, canonical entry point
    // (including the double-bus-fault re-entrancy halt, see its own doc) -- this wrapper exists
    // so callers can reach it via the same named-policy surface as every other exception kind,
    // not because there's currently any per-generation branching to centralize here.
    template<class core_t>
    static void enter_address_error(core_t &cpu, u32 addr, u32 rw, bool program, u32 pre_idles = 0, u32 pc_adj = 0,
                                    i32 redirect = -1) {
        cpu.trigger_address_error(addr, rw, program, pre_idles, pc_adj, redirect);
    }

    template<class core_t>
    static void enter_group0_frame(core_t &cpu) {
        cpu.enter_group0(M68x::IV_address_error, 7, cpu.exc.addr);
    }

    template<class core_t>
    static void enter_interrupt(core_t &cpu) {
        cpu.enter_irq();
    }
};

template<>
struct exception_policy<M68K_M68010> : exception_policy<M68K_M68000> {
    // Musashi (the 010+ oracle) stacks its live REG_PC -- the NEXT instruction -- in the
    // zero-divide frame; the 68000 base's regs.PC - 6 is the hardware-68000 convention.
    // Observed on 68010 DIVU.w Dn-form zero-divides (frame PC short by 4). Inherited by
    // 020/040 (routed through their own format-2 enter_trap).
    template<class core_t>
    static void enter_zero_divide(core_t &cpu) {
        exception_policy<core_t::cpu_type>::enter_trap(cpu, M68x::IV_zero_divide, 4, cpu.regs.PC - 2, cpu.last_decode_pc);
    }

    // See UOP_CHK's own doc: for the ext1-family EA kinds, the trap PC must come from the fixed,
    // decode-time last_decode_pc instead of live regs.PC (which is also being used for the
    // deferred look-ahead-refill's own start position at this same point) -- matches exactly
    // what regs.PC would have equaled under the old, always-advance silent_consume behavior.
    template<class core_t>
    static void enter_chk_trap(core_t &cpu, i32 wait_cycles, bool ext1_family, u32 last_decode_pc) {
        const u32 trap_pc = ext1_family ? (last_decode_pc + 6) : cpu.regs.PC;
        cpu.enter_group12(M68x::IV_chk_instruction, wait_cycles, trap_pc, /*net_flat=*/false);
    }
};

template<>
struct exception_policy<M68K_M68020> : exception_policy<M68K_M68010> {
    template<class core_t>
    static void enter_trap(core_t &cpu, u32 vector, i32 wait_cycles, u32 true_pc, u32 last_decode_pc) {
        cpu.enter_group12_format2(vector, wait_cycles, true_pc, last_decode_pc, /*net_flat=*/false);
    }

    // See UOP_CHK's own doc: for the ext1-family EA kinds, `regs.PC - 2` was only ever correct
    // because silent_consume always advanced regs.PC by exactly 2 regardless of brief-vs-full-
    // format EA -- the full-format/memory-indirect fix needs a fixed, decode-time-derived value
    // instead of trusting live regs.PC for that sub-case specifically. A FULL-format EA also
    // consumes its base-displacement and (memory-indirect) outer-displacement words from the
    // stream, so the frame's next-instruction PC moves past them too -- the ea_ext1_* members
    // still hold this instruction's decode at trap time.
    template<class core_t>
    static void enter_chk_trap(core_t &cpu, i32 wait_cycles, bool ext1_family, u32 last_decode_pc) {
        u32 trap_pc;
        if (ext1_family) {
            u32 extra = 0;
            if (cpu.ea_ext1_did_full_format) {
                if (cpu.ea_ext1_bdsize == 2) extra += 2;
                else if (cpu.ea_ext1_bdsize == 3) extra += 4;
                const u32 od = cpu.ea_ext1_iis & 3;
                if (cpu.ea_ext1_iis != 0) extra += (od == 2) ? 2u : (od == 3) ? 4u : 0u;
            }
            trap_pc = last_decode_pc + 4 + extra;
        } else {
            trap_pc = cpu.regs.PC - 2;
        }
        cpu.enter_group12_format2(M68x::IV_chk_instruction, wait_cycles, trap_pc, last_decode_pc, /*net_flat=*/false);
    }
};

template<>
struct exception_policy<M68K_M68040> : exception_policy<M68K_M68020> {};

// Sibling policy: 68020+ full-format effective-address extension-word decode. Bundles the RAW
// bit-decode arithmetic (brief-vs-full extension format, BS/IS suppress, BDSIZE field, IIS
// memory-indirect selector, scaled index term, base+index intermediate address) that
// UOP_EA_EXT1 needs to derive from the extension word BEFORE anything acts on it -- pulled out
// of that uop's inline body into one named, PURE (no core-state mutation, no uop_pc redirect)
// decode step, matching the same non-virtual/compile-time pattern as cpu_traits/exception_policy
// above (every method static, templated on the caller's own core_t, resolved at compile time).
//
// Deliberately stops at the decoded fields. The uop-SEQUENCED redirect logic that consumes them
// (the SEQ_EA_EXT1_IND[][] table walk for memory-indirect, the BD-fetch mini-sequence, the
// one-shot prefetch-suppress flags, the "early redirect ONLY when bd_i==0/outer_i==0" special
// case, the OM_ea_ea deferred-shift preface) stays exactly where it lives today in UOP_EA_EXT1/
// UOP_RD_AT/UOP_WR_MOVE_AT in m680x0_exec.h -- that sequencing encodes genuine per-bus-
// transaction 68020 hardware timing, corpus-verified through several separate regression-hunt
// rounds (see UOP_EA_EXT1's own inline history: "MUST stay scoped to bd_i==0/outer_i==0
// specifically... a first attempt tried [it] more broadly and broke the general full-format
// case badly"). Collapsing that into a single eager "run_plan" call would be a real behavior
// change, not a refactor, so it is intentionally left untouched and out of scope here.
template<M68x_kinds cpu_kind>
struct ea_policy;

template<>
struct ea_policy<M68K_M68000> {
    struct decoded_ext1 {
        bool did_full_format{false};
        u32 bdsize{0};
        u32 iis{0};
        u32 index_val{0};
        u32 addr{0};
        bool need_bd_fetch{false};
        bool need_indirect{false};
        bool indirect_is_program{false};
    };

    // 68000/68010: extension-word bit 8 (the 68020+ "full format" flag) isn't part of the ISA --
    // every EA here is brief-format (8-bit displacement + unscaled index), matching the
    // `!did_full_format` branch of the original inline code exactly.
    template<class core_t, class ea_t>
    static decoded_ext1 decode_extension_word(core_t &cpu, u32 ext, const ea_t &ea) {
        decoded_ext1 r{};
        r.bdsize = (ext >> 4) & 3;
        r.iis = ext & 7;
        const u32 disp16 = static_cast<u32>(static_cast<i32>(static_cast<i16>(ext)));
        const u32 disp8 = static_cast<u32>(static_cast<i32>(static_cast<i8>(ext & 0xFF)));
        u32 idx = (ext & 0x8000) ? cpu.regs.A[(ext >> 12) & 7] : cpu.regs.D[(ext >> 12) & 7];
        if (!(ext & 0x800)) idx = static_cast<u32>(static_cast<i32>(static_cast<i16>(idx & 0xFFFF)));
        switch (ea.kind) {
            case M68x::AM_absolute_short_data: r.addr = disp16; break;
            case M68x::AM_address_register_indirect_with_index: r.addr = cpu.regs.A[ea.reg] + disp8 + idx; break;
            case M68x::AM_program_counter_with_displacement: r.addr = (cpu.regs.PC - 2) + disp16; break;
            case M68x::AM_program_counter_with_index: r.addr = (cpu.regs.PC - 2) + disp8 + idx; break;
            default: r.addr = cpu.regs.A[ea.reg] + disp16; break;
        }
        return r;
    }
};

template<>
struct ea_policy<M68K_M68010> : ea_policy<M68K_M68000> {};

template<>
struct ea_policy<M68K_M68020> : ea_policy<M68K_M68010> {
    using decoded_ext1 = ea_policy<M68K_M68000>::decoded_ext1;

    // 68020+: full reimplementation (not composed from the base -- see the static-polymorphism
    // caveat on cpu_traits above), since brief-vs-full is now a genuine runtime branch on the
    // extension word's own bit 8, not a compile-time-excluded one.
    template<class core_t, class ea_t>
    static decoded_ext1 decode_extension_word(core_t &cpu, u32 ext, const ea_t &ea) {
        decoded_ext1 r{};
        r.bdsize = (ext >> 4) & 3;
        r.iis = ext & 7;
        const bool is_indexed_kind = (ea.kind == M68x::AM_address_register_indirect_with_index)
                                   || (ea.kind == M68x::AM_program_counter_with_index);
        r.need_bd_fetch = is_indexed_kind && (ext & 0x100) && (r.bdsize >= 2) && (r.iis == 0);
        r.need_indirect = is_indexed_kind && (ext & 0x100) && (r.iis != 0);
        // The memory-indirect DEREFERENCE (the pointer fetched from An+bd[+Xn]) is a DATA-space read
        // even for pc-relative EAs: MAME's m68ki_get_ea_ix uses m68ki_read_32 (data FC) at lines
        // 908/911, and get_ea_pcix just passes m_pc as the base -- it never switches to program
        // space for the dereference. The pc-relative program-space rule applies only to the FINAL
        // operand read (a separate program_read flag), not this intermediate pointer fetch. (Leaving
        // indirect_is_program false here fixes JSR/JMP (bd,PC,Xn) memory-indirect FC: was 6/program,
        // MAME is 5/data.)

        if (is_indexed_kind && (ext & 0x100)) {
            r.did_full_format = true;
            const bool bs = (ext & 0x80) != 0;
            const bool is_supp = (ext & 0x40) != 0;
            u32 idxf = (ext & 0x8000) ? cpu.regs.A[(ext >> 12) & 7] : cpu.regs.D[(ext >> 12) & 7];
            if (!(ext & 0x800)) idxf = static_cast<u32>(static_cast<i32>(static_cast<i16>(idxf & 0xFFFF)));
            idxf <<= ((ext >> 9) & 3);
            r.index_val = is_supp ? 0 : idxf;
            const u32 base = bs ? 0 : (ea.kind == M68x::AM_program_counter_with_index ? (cpu.regs.PC - 2) : cpu.regs.A[ea.reg]);
            // Memory-indirect + postindexed (IIS 100-111 with bit2 set) or IS-suppressed (any
            // IIS!=0): index is added AFTER the indirect read, not here -- see UOP_EA_EXT1_IND_
            // APPLY in m680x0_exec.h.
            const bool defer_index = (r.iis != 0) && (is_supp || (r.iis & 4));
            r.addr = base + (defer_index ? 0 : r.index_val);
        } else {
            const u32 disp16 = static_cast<u32>(static_cast<i32>(static_cast<i16>(ext)));
            const u32 disp8 = static_cast<u32>(static_cast<i32>(static_cast<i8>(ext & 0xFF)));
            u32 idx = (ext & 0x8000) ? cpu.regs.A[(ext >> 12) & 7] : cpu.regs.D[(ext >> 12) & 7];
            if (!(ext & 0x800)) idx = static_cast<u32>(static_cast<i32>(static_cast<i16>(idx & 0xFFFF)));
            idx <<= ((ext >> 9) & 3);
            switch (ea.kind) {
                case M68x::AM_absolute_short_data: r.addr = disp16; break;
                case M68x::AM_address_register_indirect_with_index: r.addr = cpu.regs.A[ea.reg] + disp8 + idx; break;
                case M68x::AM_program_counter_with_displacement: r.addr = (cpu.regs.PC - 2) + disp16; break;
                case M68x::AM_program_counter_with_index: r.addr = (cpu.regs.PC - 2) + disp8 + idx; break;
                default: r.addr = cpu.regs.A[ea.reg] + disp16; break;
            }
        }
        return r;
    }
};

template<>
struct ea_policy<M68K_M68040> : ea_policy<M68K_M68020> {};

// Sibling policy: speed-mode bus-callout servicing (see m680x0_exec_speed.h's own design doc).
// Extracted from step_one_uop_speed()'s inline "AS && !DTACK -> service the bus" block, behavior-
// preserving -- NOT a second bus-state-machine. cycle_stepped's pin/DTACK model is untouched and
// stays the only place `pins.*` timing is truly modeled; speed mode still just detects the single
// AS-without-DTACK boundary in the driver loop and hands off to this policy to make the actual
// callback call. Deliberately does NOT model AS/DTACK/RW as policy-level state, and does NOT
// eagerly collapse multi-uop memory sequences -- those stay exactly where they are today.
//
// memory_callout_plan is the callback INVOCATION SHAPE only (what to call and with which
// arguments) -- no pin names, no cycle-level bus state -- so a future caller (e.g. a debugger/
// tracer wanting to log the pending access before it fires) can inspect it without reaching into
// `pins` directly.
enum class memory_callout_kind : u8 {
    read16,
    write16,
    iack,
};

struct memory_callout_plan {
    memory_callout_kind kind{memory_callout_kind::read16};
    u32 addr{0};
    u32 fc{0};
    u16 uds{0};
    u16 lds{0};
    u16 write_data{0};
};

template<M68x_kinds cpu_kind>
struct memory_policy;

template<>
struct memory_policy<M68K_M68000> {
    // 68000/68010 have a strictly 16-bit data bus -- every access (byte/word/long) is one or two
    // 16-bit fast callouts, matching cycle_stepped's own UDS/LDS-per-transaction model exactly.
    static constexpr bool has_32_bit_data_bus = false;
    static constexpr bool uses_16_bit_fast_callouts = true;
    // 020+ have read32/write32 hooks declared on core<> already (see m680x0.h), but nothing in
    // the speed path calls them yet -- this stays false for every generation until that's done as
    // its own dedicated, separately-verified pass (see this policy's own header doc).
    static constexpr bool can_use_32_bit_fast_callouts = false;

    template<class core_t>
    static memory_callout_plan build_callout_plan(core_t &cpu) {
        memory_callout_plan p{};
        p.addr = cpu.pins.Addr;
        p.fc = cpu.pins.FC;
        p.uds = cpu.pins.UDS;
        p.lds = cpu.pins.LDS;
        if (cpu.pins.FC == 7) p.kind = memory_callout_kind::iack;
        else if (cpu.pins.RW) { p.kind = memory_callout_kind::write16; p.write_data = cpu.pins.D; }
        else p.kind = memory_callout_kind::read16;
        return p;
    }

    // Services a pending (AS && !DTACK) speed-mode access exactly as step_one_uop_speed used to
    // do inline. IACK/CPU-space (FC==7) only sets VPA -- no in-tree consumer needs real vectored-
    // IRQ support in speed mode (see the design doc's own "No iack callback" note), so this never
    // sets DTACK for that case either, matching the original code precisely. Every other access
    // calls read16/write16 (or the _debug variant), sets DTACK, and returns the callback's own
    // out_wait for the CALLER to decide whether to fold into the cycle count (FAULT_AS probes
    // never wait in cycle_stepped -- that decision stays in step_one_uop_speed, tied to the
    // currently-executing uop, not to this policy).
    template<class core_t, bool do_debug>
    static u32 service_pending_access(core_t &cpu) {
        const memory_callout_plan plan = build_callout_plan(cpu);
        switch (plan.kind) {
            case memory_callout_kind::iack:
                cpu.pins.VPA = 1;
                return 0;
            case memory_callout_kind::read16: {
                u32 out_wait = 0;
                cpu.pins.D = do_debug ? cpu.read16_debug(cpu.bus_ptr, plan.addr, plan.fc, plan.uds, plan.lds, &out_wait)
                                      : cpu.read16(cpu.bus_ptr, plan.addr, plan.fc, plan.uds, plan.lds, &out_wait);
                cpu.pins.DTACK = 1;
                return out_wait;
            }
            case memory_callout_kind::write16: {
                u32 out_wait = 0;
                if constexpr (do_debug) cpu.write16_debug(cpu.bus_ptr, plan.addr, plan.fc, plan.uds, plan.lds, plan.write_data, &out_wait);
                else cpu.write16(cpu.bus_ptr, plan.addr, plan.fc, plan.uds, plan.lds, plan.write_data, &out_wait);
                cpu.pins.DTACK = 1;
                return out_wait;
            }
        }
        return 0;
    }
};

template<>
struct memory_policy<M68K_M68010> : memory_policy<M68K_M68000> {};

template<>
struct memory_policy<M68K_M68020> : memory_policy<M68K_M68010> {
    // 68020+ are architecturally 32-bit-data-bus CPUs, and core<> already has read32/write32
    // hooks (see m680x0.h) -- but the speed path doesn't route through them yet.
    // uses_16_bit_fast_callouts stays true (inherited): today's speed executor still only ever
    // issues 16-bit callouts for every generation, including 020/040. Flipping this to false /
    // routing eligible aligned longword accesses through read32/write32 is its own dedicated,
    // separately-regression-tested follow-up (see can_use_32_bit_fast_callouts above).
    static constexpr bool has_32_bit_data_bus = true;
};

template<>
struct memory_policy<M68K_M68040> : memory_policy<M68K_M68020> {
    // 68040: logical->physical translation sits between the pin image and the bus callout.
    // Real silicon puts the PHYSICAL address on the bus, so rewriting pins.Addr in place is
    // faithful, and every access -- operand, prefetch, exception frame push, vector fetch --
    // funnels through this one point. Table walks bypass it (they call the callbacks
    // directly from mmu_table_walk). CPU-space (FC=7, IACK) is never translated.
    template<class core_t, bool do_debug>
    static u32 service_pending_access(core_t &cpu) {
        if (cpu.mmu_enabled() && cpu.pins.FC != 7) {
            u32 pa = 0;
            if (!cpu.mmu_translate(cpu.pins.Addr, cpu.pins.FC, cpu.pins.RW != 0, do_debug, pa)) {
                if constexpr (do_debug) {
                    // Debug accesses never fault (and never update U/M bits either -- see
                    // mmu_translate): fake an instant completion reading zero, so the
                    // debugger's chain proceeds and its RD3 deasserts normally.
                    cpu.pins.D = 0;
                    cpu.pins.DTACK = 1;
                } else {
                    // Access fault: abandon this bus cycle entirely (deassert, no DTACK --
                    // the redirected uop stream never runs the spin uop that would wait on
                    // it) and enter the format-$7 frame sequence.
                    const u32 size = (cpu.pins.UDS && cpu.pins.LDS) ? 2u : 1u;
                    cpu.pins.D = 0;
                    cpu.pins.DTACK = 0;
                    cpu.pins.AS = 0;
                    cpu.pins.LDS = cpu.pins.UDS = 0;
                    cpu.enter_access_fault(cpu.pins.Addr, cpu.pins.FC, cpu.pins.RW != 0, size, true);
                }
                return 0;
            }
            cpu.pins.Addr = pa;
        }
        const u32 logical = cpu.pins.Addr;
        const bool was_write = cpu.pins.RW != 0;
        const u32 out_wait = memory_policy<M68K_M68020>::template service_pending_access<core_t, do_debug>(cpu);
        // System-initiated bus error (see core::bus_fault_pending): the callout hit
        // nothing. Same format-$7 fault as an MMU miss, SSW.ATC clear. Debug accesses
        // swallow it (side-effect-free).
        if (cpu.bus_fault_pending && cpu.pins.FC != 7) {
            cpu.bus_fault_pending = false;
            if constexpr (!do_debug) {
                const u32 size = (cpu.pins.UDS && cpu.pins.LDS) ? 2u : 1u;
                cpu.pins.D = 0;
                cpu.pins.DTACK = 0;
                cpu.pins.AS = 0;
                cpu.pins.LDS = cpu.pins.UDS = 0;
                cpu.enter_access_fault(logical, cpu.pins.FC, was_write, size, false);
                return 0;
            }
        }
        return out_wait;
    }
};

}
