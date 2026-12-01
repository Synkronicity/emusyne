#pragma once
#include <cstddef>

#include "helpers/int.h"

// A 64-bit PowerPC core: Book I's user instruction set and the parts of Book III the Xbox 360's
// Xenon boot chain uses. Named for the architecture, not the chip, so a 32-bit Gekko/Espresso core
// can share its decoder and integer semantics later.
//
// One opcode table (ppc_ops.cpp) drives decode, execution and disassembly. Each instruction is a
// static function over (core&, op): a cached tier can keep decoded cells per address and call the
// same functions.
namespace PPC {

struct core;
using exec_fn = void (*)(core &cpu, u32 op);

// The operand forms the disassembler prints.
enum class form : u8 {
    none,           // sync, isync, rfid
    d_arith,        // rD, rA, SIMM
    d_logical,      // rA, rS, UIMM
    d_load,         // rD, d(rA)
    d_store,        // rS, d(rA)
    ds_load,        // rD, ds(rA)
    ds_store,       // rS, ds(rA)
    d_cmp,          // crfD, L, rA, SIMM / UIMM
    x_cmp,          // crfD, L, rA, rB
    xo_arith,       // rD, rA, rB
    xo_arith1,      // rD, rA
    x_logical,      // rA, rS, rB
    x_logical1,     // rA, rS
    x_load,         // rD, rA, rB
    x_store,        // rS, rA, rB
    x_cache,        // rA, rB
    x_shift_imm,    // rA, rS, SH
    rlw_imm,        // rA, rS, SH, MB, ME
    rlw_reg,        // rA, rS, rB, MB, ME
    rld_mb,         // rA, rS, SH, MB
    rld_me,         // rA, rS, SH, ME
    rld_reg_mb,     // rA, rS, rB, MB
    rld_reg_me,     // rA, rS, rB, ME
    branch,         // LI
    branch_cond,    // BO, BI, BD
    branch_reg,     // BO, BI
    cr_logical,     // crbD, crbA, crbB
    cr_field,       // crfD, crfS
    mfcr,           // rD
    mtcrf,          // FXM, rS
    spr_read,       // rD, SPR
    spr_write,      // SPR, rS
    msr_read,       // rD
    msr_write,      // rS, L
    trap_reg,       // TO, rA, rB
    trap_imm,       // TO, rA, SIMM
    multiple_load,  // rD, d(rA)
    multiple_store, // rS, d(rA)
    tlb_inval,      // rB, L
    slb_write,      // rS, rB
    slb_read,       // rD, rB
    slb_inval,      // rB
};

struct op_entry {
    u32 mask{}, match{};
    const char *name{};
    form fmt{};
    exec_fn exec{};
};

// The opcode's entry, or nullptr where the table has none.
const op_entry *decode(u32 op);
// One instruction as text: its mnemonic and operands, or ".long 0x..." for an unknown word.
void disassemble(u32 op, u64 pc, char *out, size_t out_size);

// What made translations stop holding, for whoever caches them (the shared host memory layer, in
// time): a TLB entry replaced or invalidated (its VSID and its range of segment offsets), a
// segment dropped, every segment dropped, or HRMOR changed (every real-mode translation).
struct mapping_change {
    enum kind_t : u8 { tlb_entry, segment, all_segments, real_mode_offset } kind{};
    u64 vsid{}, begin{}, end{}; // tlb_entry: VSID and [begin, end) within its segment; segment: ESID in begin
};

// Big-endian accesses through the machine. The CPU hands over effective addresses; the machine
// translates (real mode so far). size is 1, 2, 4 or 8; values
// are the bytes read as one big-endian number.
struct bus {
    void *ctx{};
    u64 (*read)(void *ctx, u64 ea, u32 size){};
    void (*write)(void *ctx, u64 ea, u32 size, u64 value){};
    u32 (*fetch)(void *ctx, u64 ea){};
    // A translation the machine may have cached stopped holding (see mapping_change).
    void (*mapping_changed)(void *ctx, const mapping_change &change){};
};

// The Cell-family PPE's TLB, which the Xenon shares: 256 congruence classes of 4 ways, loaded by
// software through SPRs 947 (index), 949 (RPN) and 948 (VPN, whose write commits the entry). Each
// entry is tagged with the LPID it was written under. CBE Registers v1.5 12.1.10-12.1.12; CBE
// Programming Handbook v1.1 4.2.7.
static constexpr u32 TLB_CLASSES = 256, TLB_WAYS = 4;
struct tlb_entry {
    u64 vpn{}, rpn{};  // the TLB_VPN and TLB_RPN words as committed; V is vpn's low bit
    u64 vsid{};        // VA[15:51]
    u32 offset_page{}; // the page's number within its 256 MB segment
    u8 shift{};        // log2 of the page size
    u8 lpid{};
    bool valid() const { return vpn & 1; }
};

// MSR bits (Book III, 64-bit numbering from the most significant end).
static constexpr u64 MSR_SF = 1ull << 63; // 64-bit mode
static constexpr u64 MSR_HV = 1ull << 60; // hypervisor state
static constexpr u64 MSR_EE = 1ull << 15;
static constexpr u64 MSR_PR = 1ull << 14;
static constexpr u64 MSR_IR = 1ull << 5;
static constexpr u64 MSR_DR = 1ull << 4;
static constexpr u64 MSR_RI = 1ull << 1;

// XER bits as a 32-bit register.
static constexpr u32 XER_SO = 0x80000000u;
static constexpr u32 XER_OV = 0x40000000u;
static constexpr u32 XER_CA = 0x20000000u;

// The processor version register's value, which the machine sets for its CPU. libxenon tells the
// boards apart by it: up to 0x710300 ("DD3 or older") is a Xenon or Zephyr, up to 0x710500 (Loki) a
// Falcon or Jasper, up to 0x710800 (Vejle) a Trinity or Corona. 0x710700 is Xenia's default, a
// slim's CPU.
static constexpr u32 XENON_DD3_PVR = 0x00710300u;

struct regs_t {
    u64 gpr[32]{};
    u64 pc{}, lr{}, ctr{}, msr{};
    u32 cr{}, xer{};
    u64 srr0{}, srr1{}, hsrr0{}, hsrr1{};
    u64 sprg[4]{}, hsprg[2]{};
    u64 dar{}, dsisr{}, hrmor{}, lpcr{}, lpidr{};
    // An HRMOR write waits for the next context-synchronizing instruction: Book III asks software to
    // follow one with such an instruction, and CB 8192 sets it right before an rfid, which is
    // fetched from where the code was.
    u64 hrmor_next{};
    bool hrmor_staged{};
    u64 hid[7]{};
    u64 ctrl{};
    // Thread switch control (921, a 32-bit register: bits 0:19 kept) and timeout (922, TTIM in
    // 44:63). Both are shared by the core's two threads (CBE Registers 12.1.8, 12.1.9).
    u64 tscr{}, ttr{};
    u64 tb{};
    u32 dec{}, hdec{};
    u32 pir{};
    // lwarx/ldarx: the reserved address, while a reservation is held.
    u64 reserve_ea{};
    bool reserved{};
    // The segment lookaside buffer as slbmte writes it: ESID word (with V) and VSID word (with Ks,
    // Kp, N, L and the PPE's LP). core::segment_lookup reads it.
    struct slb_entry { u64 esid{}, vsid{}; };
    slb_entry slb[64]{};
    // SPRs 946-951, the Cell-family core's software TLB access: index hint, index, VPN, RPN, none
    // (950 names no PPE register) and the replacement management table.
    u64 tlb_access[6]{};
};

struct core {
    regs_t regs{};
    bus mem{};
    // What mfspr of the PVR reads: the machine's CPU revision.
    u32 pvr{XENON_DD3_PVR};

    // Instructions run since reset: one cycle each until there is a timing model.
    u64 cycles{};
    // Instructions to print as they run (a count), for following a boot.
    u64 trace{};

    // Set when the CPU meets something it does not model: no instruction runs until reset.
    bool stopped{};
    char stop_reason[256]{};

    void reset();
    // Runs until `budget` instructions have retired or the CPU stops. Returns the number retired.
    u64 run(u64 budget);
    void stop(const char *fmt, ...) __attribute__((format(printf, 2, 3)));

    // Book III special-purpose registers. Unknown numbers stop the CPU.
    bool read_spr(u32 spr, u64 &value);
    bool write_spr(u32 spr, u64 value);
    // isync, rfid and hrfid: staged register changes take effect.
    // After any write of the MSR: says which of its bits have effects this core does not model.
    void msr_written();
    void context_synchronize() {
        if (regs.hrmor_staged) {
            const bool changed = regs.hrmor != regs.hrmor_next;
            regs.hrmor = regs.hrmor_next;
            regs.hrmor_staged = false;
            if (changed) mapping_changed({mapping_change::real_mode_offset});
        }
    }

    bool mode64() const { return (regs.msr & MSR_SF) != 0; }
    // The next instruction address in this mode: 32-bit mode keeps only the low word.
    u64 next_address(u64 ea) const { return mode64() ? ea : (ea & 0xffffffffull); }

    u64 read(u64 ea, u32 size) { return mem.read(mem.ctx, ea, size); }
    void write(u64 ea, u32 size, u64 value) { mem.write(mem.ctx, ea, size, value); }

    // The address of the instruction running; pc already points past it while it runs.
    u64 cia{};

    // ppc_tlb.cpp. Slots are class * TLB_WAYS + way.
    tlb_entry tlb[TLB_CLASSES * TLB_WAYS]{};
    struct tlb_hit { u64 physical{}, page_bytes{}, rpn{}; };
    // The entry that maps (vsid, ea's offset in its segment) under the current LPID, with pages of
    // 1 << shift bytes (0: any size). `fetch` keeps instruction and data lookups' last hits apart.
    bool tlb_translate(u64 vsid, u64 ea, u32 shift, bool fetch, tlb_hit &hit);
    // The SLB entry for ea's segment: its VSID, page size and keys.
    struct segment { u64 vsid{}; u32 shift{}; bool ks{}, kp{}, no_execute{}; };
    bool segment_lookup(u64 ea, bool fetch, segment &out);
    void tlb_commit();      // a TLB_VPN write
    void tlb_select();      // a TLB_Index write: TLB_VPN and TLB_RPN read the entry it names
    void tlb_invalidate(u64 rb, bool large, bool local);
    void mapping_changed(const mapping_change &change) {
        if (mem.mapping_changed) mem.mapping_changed(mem.ctx, change);
    }

private:
    // Slots holding valid entries, and the last one that hit.
    u16 tlb_valid[TLB_CLASSES * TLB_WAYS]{};
    u32 tlb_valid_count{};
    u32 tlb_last[2]{~0u, ~0u};
    u32 slb_last[2]{};
    u32 large_page_shift(bool lp);
    void tlb_drop(u32 slot);
};

} // namespace PPC
