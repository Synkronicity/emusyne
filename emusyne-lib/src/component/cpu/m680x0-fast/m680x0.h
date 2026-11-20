#pragma once

#include "helpers/int.h"
#include "helpers/debugger/debuggerdefs.h"
#include "helpers/debugger/debugger.h"
#include "helpers/cvec.h"
#include "m680x0_defs.h"
#include "m680x0_traits.h"
#include "m680x0_uop.h"

struct disassembly_entry;
struct serialized_state;

namespace M68x {

struct fx80 { u16 high{}; u64 low{}; };

enum class exec_mode { cycle_stepped, speed_68000 };

template<M68x_kinds cpukind>
struct core {
    static constexpr M68x_kinds cpu_type = cpukind;

    explicit core(bool megadrive_bug_in);
    void setup_tracing(const jsm_debug_read_trace *strct, u64 *trace_cycle_pointer);

    bool decode_ready{};
    u32 uop_pool_top{};

    REGS regs{};
    PINS pins{};
    std::vector<iack_handler> iack_handlers{};

    exec_mode mode{exec_mode::cycle_stepped};
    bool speed_break{};
    void *bus_ptr{};
    u16 (*read16)(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u32 *out_wait){};
    u16 (*read16_debug)(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u32 *out_wait){};
    void (*write16)(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u16 data, u32 *out_wait){};
    void (*write16_debug)(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u16 data, u32 *out_wait){};
    u32 (*read32)(void *ptr, u32 addr, u8 fc, u32 *out_wait){};
    u32 (*read32_debug)(void *ptr, u32 addr, u8 fc, u32 *out_wait){};
    void (*write32)(void *ptr, u32 addr, u8 fc, u32 data, u32 *out_wait){};
    void (*write32_debug)(void *ptr, u32 addr, u8 fc, u32 data, u32 *out_wait){};
    void set_speed_mode(void *ptr,
                         u16 (*r16)(void *, u32, u8, u8, u8, u32 *),
                         u16 (*r16_debug)(void *, u32, u8, u8, u8, u32 *),
                         void (*w16)(void *, u32, u8, u8, u8, u16, u32 *),
                         void (*w16_debug)(void *, u32, u8, u8, u8, u16, u32 *),
                         u32 (*r32)(void *, u32, u8, u32 *) = nullptr,
                         u32 (*r32_debug)(void *, u32, u8, u32 *) = nullptr,
                         void (*w32)(void *, u32, u8, u32, u32 *) = nullptr,
                         void (*w32_debug)(void *, u32, u8, u32, u32 *) = nullptr);
    template<bool do_debug> i64 run_speed(i64 cycle_budget);
    template<bool do_debug> i64 step_instruction_speed();
    template<bool do_debug> i64 step_one_uop_speed();

    u32 ins_decoded{};
    u32 testing{};
    u32 opc{};
    bool megadrive_bug{};
    const u16 *seq_table{};

    struct { u32 ins_PC{}; } debug{};

    struct {
        states current{};
        bool nmi{};
        u32 internal_interrupt_level{};

        struct { u32 addr{}; u32 data{}; } bus_cycle{};
        struct { u32 result{}; u32 temp{}; u32 temp2{}; u32 done{}; } instruction{};
        struct { u32 val{}; u32 addr{}; } op[2]{};

        struct {
            u32 group{};
            struct { u32 base_addr{}; } group0{};
            struct { u32 base_addr{}; } group12{};
            struct {
                bool on_next_instruction{};
                u32 new_I{};
                u32 base_addr{}; u32 SR{}; u32 PC{};
            } interrupt{};
        } exception{};

        struct {
            u32 ilevel{}; u32 autovectored{}; u32 vector_number{};
        } bus_cycle_iaq{};

        u32 e_clock_count{};
    } state{};

    struct {
        jsm_debug_read_trace strct{};
        jsm_string str{1000};
        jsm_string str2{200};
        bool ok{};
        u64 *cycles{};
        u64 my_cycles{};
    } trace{};

    u32 last_decode{};
    u32 last_decode_pc{};
    ins_t *ins{};

    u64 live_icount{};

    i64 pending_cycle_charge{0};
    i64 dyn_cycle_extra{0};

    u32 uop_pc{0};
    u32 waits{0};
    u32 pf_count{0};

    // 68010+ MOVES extension word: dr/register-number/A-D-select.
    u32 moves_ext{0};

    u32 ea_ext1_bdsize{0};
    bool ea_ext1_need_bd_fetch{false};
    u32 ea_ext1_bd_return_pc{0};

    bool ea_ext1_shift_pending{false};
    u32 ea_ext1_preshift_target{0};

    bool ea_ext1_pf_suppress{false};

    // 68010+ RTD: the displacement extension word is already sitting in IRC from ordinary
    // look-ahead prefetch; consuming it needs no NEW bus cycle.
    bool rtd_disp_pf_suppress{false};

    // MOVEM register-LOAD on 68010+, (An)/(An)+/-(An) EA, TO_REG direction only: the register
    // mask is already sitting in IRC from ordinary look-ahead prefetch; consuming it needs no NEW
    // bus cycle.
    bool movem_mask_pf_suppress{false};

    // Bcc/BRA/BSR byte-displacement, 68010+ ONLY: the branch-completion tail performs 2 real
    // prefetch cycles after landing, but when the SECOND word's address lands back on this
    // instruction's OWN opcode, displacement==-4, or its own IRC-resident word, displacement==-2,
    // that word's value is ALREADY known: no real bus cycle needed.
    bool branch_pf2_suppress{false};
    u16 branch_pf2_fake_value{0};

    bool bsr_selfloop_pending{false};

    // 68020+ full-format EA memory-indirect: IIS bits2-0 != 0. IIS bits2-0 selects null/word/long
    // outer disp AND pre-vs-post-indexed; the postindexed index term is applied AFTER the
    // indirect read.
    u32 ea_ext1_iis{0};
    bool ea_ext1_need_indirect{false};
    u32 ea_ext1_index_val{0};
    u32 ea_ext1_indirect_return_pc{0};
    u32 ea_ext1_indirect_scratch{0};
    bool rmw_skip_write{false};
    u32 ea_ext1_bd_scratch{0};
    u32 ea_ext1_indirect_ptr{0};
    bool ea_ext1_indirect_is_program{false};
    // A memory-indirect dereference resolved the EA: the FINAL operand read is then a DATA access
    // even for a pc-relative EA.
    bool ea_deref_was_indirect{false};

    bool ea_ext1_refill_rewind{false};
    bool ea_ext1_refill_rewind_arm{false};

    bool ea_ext1_indirect_pf_suppress{false};
    u16 ea_ext1_indirect_pf_fake_value{0};

    bool ea_ext1_indirect_early_redirect{false};

    // 68020+ Bcc.L/BRA.L/BSR.L: displacement byte == 0xFF, a 32-bit displacement follows instead
    // of the plain 8-bit byte in the opcode.
    bool branch_long_ready{false};
    u32 branch_long_disp{0};
    u32 branch_return_pc{0};

    struct {
        u32 vector; u32 pc; u32 sr; u32 base;
        u32 addr; u32 ir; u32 first_word;
        u32 format;
        // 68040 access-fault, format $7: special status word + fault address.
        u32 ssw; u32 fa;
    } exc{};
    // 68020/040 misaligned word/long operand accesses: real 020+ splits them at the bus into
    // byte + [word] + byte pieces, 16-bit-port model.
    u8 misalign_step{0};
    u32 misalign_ea{0};
    u32 misalign_acc{0};
    u8 misalign_prog{0};
    u8 misalign_is_long{0};
    u8 misalign_skip{0};
    // 020/040 Scc <mem> is WRITE-ONLY, no read; 68000/010 do the RMW dummy read.
    u8 scc_suppress_read{0};
    u8 chk_refill_ext1{0};
    // The Quadra ROM sizes RAM by probing and EXPECTING bus errors. A bus error raises the same
    // format-$7 access fault as an MMU miss, with SSW.ATC clear: physical fault. During a table
    // walk it instead makes the walk nonresident with MMUSR.B set.
    bool bus_fault_pending{};

    // Set by FRESTORE of a NULL frame, cleared by every F200-F2FF op; FSAVE writes a NULL frame
    // instead of the IDLE frame while set.
    bool fpu_just_reset{};

    void enter_access_fault(u32 fault_addr, u32 fc, bool write, u32 size, bool atc);
    u16 SEQ_EXC_AF{};
    u16 SEQ_RTE010{};
    u8 in_group0{};
    u8 in_group12{};
    u8 halted{};

    void reset();
    template<bool do_debug> void cycle();
    void set_SR(u32 val, u32 immediate_t);
    [[nodiscard]] u32 get_SR() const;
    void set_interrupt_level(u32 val);
    void register_iack_handler(void *ptr, iack_handler_f debug_off, iack_handler_f debug_on);
    void serialize(serialized_state &m_state);
    void deserialize(serialized_state &m_state);
    void disassemble_entry(disassembly_entry &entry);
    void pprint_ea(ins_t &ins, u32 opnum, jsm_string *outstr) const;

    UOP uop_pool[UOP_POOL_MAX]{};
    u16 opcode_seq[65536]{};
    // Megadrive TAS bug: TAS-to-memory suppresses the RMW write.
    u16 opcode_seq_bug[65536]{};
    u8 opcode_priv[65536]{};
    ins_t decoded[65536]{};
    u16 SEQ_EXC_G12{}, SEQ_EXC_G12F2{}, SEQ_EXC_G0{}, SEQ_IRQ{}, SEQ_RESET{},
                 SEQ_STOPPED{}, SEQ_PARKED{}, SEQ_FAULT{}, SEQ_FAULT_PRE{}, SEQ_DOUBLE_FAULT_HALT{};
    u16 SEQ_EA_EXT1_BD_WORD{}, SEQ_EA_EXT1_BD_LONG{};
    // 68020+ CHK taken-trap with a full-format EA that consumed extra stream words: real prefetch
    // hardware performs the pending queue-refill read BEFORE the trap sequence.
    u16 SEQ_CHK_TRAP_REFILL[2]{};
    u16 SEQ_CHK2CMP2_TRAP_REFILL{};
    u16 SEQ_DBCC_TAKEN{};
    u16 SEQ_REDIRECT_ODD_REFILL{};
    u32 redirect_refill_addr{};
    u16 SEQ_JSR_ODD_PUSH_FAULT{}; // JSR to odd target: push the return address (real-hw order), THEN
    i32 chk_trap_pending_waits{0};
    u16 SEQ_EA_EXT1_BD_WORD_DEFERRED{}, SEQ_EA_EXT1_BD_LONG_DEFERRED{};
    // IIS's low 2 bits (bits1-0) encode outer-disp size as 01=null,10=word,11=long for BOTH
    // preindexed, iis bits2-0 = 001/010/011, and postindexed, 101/110/111.
    u16 SEQ_EA_EXT1_IND[3][3]{};
    u16 SEQ_EA_EXT1_IND_DEFERRED[3][3]{};
    u16 SEQ_EA_EXT1_IND_MRD{};
    u16 SEQ_MOVEM_MRD_READ{};
    u16 movem_step_pc{};
    // MOVES uses SFC/DFC, alternate address space, not the data/program FC.
    u8 misalign_fc{0xFF};
    u16 SEQ_EA_EXT1_PRESHIFT{};
    u16 SEQ_REFILL_REWIND{};
    u16 SEQ_BRANCH_LONG{};
    u16 SEQ_BRANCH_SELFLOOP{};
    u16 SEQ_BRANCH_PF2_SUPPRESS{};
    // BFFFO memory variant: its result register is offset+bitscan using the ORIGINAL offset.
    u32 bf_ea{0};
    u32 bf_offset{0};
    u32 bf_width{0};
    i32 bf_orig_offset{0};
    u32 bf_raw_lo{0};
    u8 bf_raw_hi{0};
    bool bf_program_read{false};
    u32 bf_result_lo{0};
    u8 bf_result_hi{0};
    u16 SEQ_BITFIELD_READLONG{};
    u16 SEQ_BITFIELD_RL_COMPUTE{};
    u16 SEQ_BITFIELD_RD[5]{};
    u16 SEQ_BITFIELD_WR[5]{};
    u16 SEQ_BITFIELD_RW_COMPUTE{};

    u32 cas2_dest1{0};
    u16 SEQ_CAS2_WRITE[2]{};

    bool ea_ext1_did_full_format{false};

    fx80 FP[8]{};
    u32 FPCR{}, FPSR{}, FPIAR{};

    // 68040 MMU registers via MOVEC: TC 0x003, bit15 E / bit14 P=8K; ITT0/1 0x004/5; DTT0/1
    // 0x006/7; MMUSR 0x805; URP 0x806; SRP 0x807. CACR 0x002 is 020+; every 040 ROM writes it
    // early.
    u32 mmu_urp{}, mmu_srp{}, mmu_tc{};
    u32 mmu_itt[2]{}, mmu_dtt[2]{};
    u32 mmu_sr{};
    u32 cacr{};

    // MMUSR bit layout
    static constexpr u32 MMU_SR_B = 1u << 11;
    static constexpr u32 MMU_SR_G = 1u << 10;
    static constexpr u32 MMU_SR_UX = 3u << 8;
    static constexpr u32 MMU_SR_S = 1u << 7;
    static constexpr u32 MMU_SR_CM = 3u << 5;
    static constexpr u32 MMU_SR_M = 1u << 4;
    static constexpr u32 MMU_SR_W = 1u << 2;
    static constexpr u32 MMU_SR_T = 1u << 1;
    static constexpr u32 MMU_SR_R = 1u << 0;

    // A failed walk still fills the ATC with an R-clear entry, 68040 behavior.
    static constexpr u32 MMU_TLB_BITS = 10;
    static constexpr u32 MMU_TLB_INVALID = 0xFFFFFFFF;
    struct mmu_tlb_entry { u32 tag{MMU_TLB_INVALID}; u32 status{}; };
    mmu_tlb_entry mmu_tlb[1u << MMU_TLB_BITS]{};
    u32 mmu_tlb_index(u32 addr) const {
        const u32 page = addr >> ((mmu_tc & 0x4000) ? 13 : 12);
        return page & ((1u << MMU_TLB_BITS) - 1);
    }
    u32 mmu_tlb_tag(u32 addr, bool super) const {
        const u32 page = addr >> ((mmu_tc & 0x4000) ? 13 : 12);
        return (page << 1) | (super ? 1u : 0u);
    }
    bool mmu_enabled() const { return (mmu_tc & 0x8000) != 0; }

    u32 mmu_read_phys32(u32 addr, bool debug);
    void mmu_write_phys32(u32 addr, u32 val, bool debug);
    void mmu_tlb_flush_all(bool nonglobal_only);
    void mmu_tlb_flush_page(u32 addr, bool super, bool nonglobal_only);
    u32 mmu_ttr_match(u32 addr, bool super, bool data) const;
    u32 mmu_table_walk(u32 addr, bool super, bool write, bool debug);
    bool mmu_translate(u32 addr, u32 fc, bool write, bool debug, u32 &out_pa);
    void mmu_op_ptest(u32 areg_val, bool write_test);
    void mmu_op_pflush(u32 opcode, u32 areg_val);
    void fpgen_do_exec();
    void fpgen_control_read_done(u32 read_index);
    void fpgen_prepare_wide_write();

    u16 SEQ_FPGEN_RD[10][3]{};
    u16 SEQ_FPGEN_EXEC{};
    u16 SEQ_FPGEN_WR[7][3][3]{};
    u16 SEQ_FPGEN_CTRL_RD[10][3]{};
    u16 SEQ_FPGEN_WR_WIDE[7][3]{};
    u16 SEQ_FPGEN_FPE_LOOP[2][5]{};
    u16 SEQ_FPGEN_FPE_UNROLL[2][4][9]{};

    // 68040 FPU Extended/Packed/Double memory-source formats: 12/12/8 bytes, src field 2/3/5 in
    // the extension word.
    u16 SEQ_FPGEN_RD_WIDE[3][3]{};
    u16 SEQ_FPGEN_RD_WIDE_AT[6][3]{};
    u32 fp_mem_words[3]{};

    // 68040 MOVE16: 16-byte-aligned line addresses.
    u32 move16_src{}, move16_dst{};
    u16 move16_buf[8]{};

    bool fpgen_prepare_write(u32 write_index);
    void build_uop_table();
    void build_data_sequences();
    void build_bit_status_sequences();
    void build_extended_sequences();
    void build_register_sequences();
    void build_control_sequences();
    void build_coprocessor_sequences();
    void build_exception_sequences();
    void build_mmu_state_sequences();

    void enter_group12(u32 vector, i32 wait_cycles, u32 pc, bool net_flat = true);
    void enter_group12_format2(u32 vector, i32 wait_cycles, u32 pc, u32 instruction_pc, bool net_flat = true);
    void enter_group0(u32 vector, i32 wait_cycles, u32 fault_addr);
    void enter_irq();
    void trigger_address_error(u32 addr, u32 rw, bool program, u32 pre_idles = 0, u32 pc_adj = 0, i32 redirect = -1);
    u32 fault_imm_words() const;
    void prefetch_stage_program_fetch();
    void prefetch_deassert_fetch();
    void prefetch_latch_bus_word_from_pins();
    void prefetch_commit_latched_word();
    void prefetch_complete_shift_from_pins();
    void prefetch_reload_ir_latched_word();
    void prefetch_reload_irc_latched_word();
    void prefetch_advance_consumed_word();
    void pf0_pins();
    void bus_deassert();
    void movem_writeback_pf0();
    void movem_dummy_rd0();

    template<bool do_debug> void decode_uops();
    template<bool do_debug> void end_instruction();
    void begin_instruction();

    u32 get_dr(u32 num, u32 sz) const;
    u32 get_ar(u32 num, u32 sz) const;
    void set_dr(u32 num, u32 result, u32 sz);
    void set_ar(u32 num, u32 result, u32 sz);
    u32 get_r(const EA *ea, u32 sz) const;
    void set_r(const EA *ea, u32 val, u32 sz);
    u32 dec_SSP(u32 num);
    u32 inc_SSP(u32 num);
    u32 get_SSP() const;
    void set_SSP(u32 to);
    void swap_ASP();
    void sample_interrupts();
    bool am_in_group0_or_1() const;
    [[nodiscard]] u32 condition(u32 cc) const;

    // The FPU-conditional families test the FPSR instead of the CCR; FBcc's predicate rides the
    // opcode.
    [[nodiscard]] bool cc_condition(const M68x::ins_t *i) const {
        if (i->family >= M68x::FAM_FBCC)
            return fpcc_test(i->family == M68x::FAM_FBCC ? i->ea[0].reg : (moves_ext & 0x3F));
        return condition(i->ea[0].reg) != 0;
    }

    // FBcc/FScc/FDBcc/FTRAPcc predicate test from the FPSR condition codes: the 0x10-0x1F
    // predicates mirror 0x00-0x0F; they differ only in BSUN signalling.
    [[nodiscard]] bool fpcc_test(u32 cond) const {
        const bool n = (FPSR & 0x08000000) != 0, z = (FPSR & 0x04000000) != 0,
                   nan = (FPSR & 0x01000000) != 0; // FPCC_N / FPCC_Z / FPCC_NAN
        switch (cond & 0x0F) {
            case 0x0: return false; // F  / SF
            case 0x1: return z; // EQ / SEQ
            case 0x2: return !(nan || z || n); // OGT / GT
            case 0x3: return z || !(nan || n); // OGE / GE
            case 0x4: return n && !(nan || z); // OLT / LT
            case 0x5: return z || (n && !nan); // OLE / LE
            case 0x6: return !nan && !z; // OGL / GL
            case 0x7: return !nan; // OR  / GLE
            case 0x8: return nan; // UN  / NGLE
            case 0x9: return nan || z; // UEQ / NGL
            case 0xA: return nan || !(n || z); // UGT / NLE
            case 0xB: return nan || z || !n; // UGE / NLT
            case 0xC: return nan || (n && !z); // ULT / NGE
            case 0xD: return nan || z || n; // ULE / NGT
            case 0xE: return !z; // NE  / SNE
            default: return true; // T   / ST
        }
    }
    u32 ADD(u32 op1, u32 op2, u32 sz, u32 extend);
    u32 SUB(u32 op1, u32 op2, u32 sz, u32 extend, u32 change_x);
    u32 AND(u32 source, u32 target, u32 sz);
    u32 OR(u32 source, u32 target, u32 sz);
    u32 EOR(u32 source, u32 target, u32 sz);
    u32 CMP(u32 source, u32 target, u32 sz);
    u32 ASL(u32 r, u32 sh, u32 sz);
    u32 ASR(u32 r, u32 sh, u32 sz);
    u32 LSL(u32 r, u32 sh, u32 sz);
    u32 LSR(u32 r, u32 sh, u32 sz);
    u32 ROL(u32 r, u32 sh, u32 sz);
    u32 ROR(u32 r, u32 sh, u32 sz);
    u32 ROXL(u32 r, u32 sh, u32 sz);
    u32 ROXR(u32 r, u32 sh, u32 sz);
    void trace_format();

    DBG_START
        DBG_EVENT_VIEW_START
            IRQ
        DBG_EVENT_VIEW_END
        DBG_LOG_VIEW_SIMPLE u32 irq_id{};
    DBG_END
};

#include "m680x0_exec.h"
#include "m680x0_exec_speed.h"

}
