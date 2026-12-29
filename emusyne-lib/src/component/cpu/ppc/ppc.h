#pragma once
#include <array>
#include <atomic>
#include <vector>
#include <unordered_set>
#include <unordered_map>
#include <cstddef>

#include "helpers/int.h"
#include "ppc_op_ids.h"

// A 64-bit PowerPC core: Book I's user instruction set and the parts of Book III the Xbox 360's
// Xenon boot chain uses. Named for the architecture, not the chip, so a 32-bit Gekko/Espresso core
// can share its decoder and integer semantics later.
//
// One opcode table (ppc_ops.cpp) drives decode, execution and disassembly. Each instruction is a
// static function over (core&, op): a cached tier can keep decoded cells per address and call the
// same functions.
namespace PPC {

// A wake on store-conditionals (the machine's poll park): where set (once, before any code is built),
// every successful store-conditional, the interpreter's and native code's, calls
// store_wake(store_wake_ctx, ea) while *store_wake_mask is not zero (threads parked until a store to a
// word they poll). ea: the reservation's address as reserve_ea holds it (the mode's width). Null:
// nothing built for it, nothing called.
inline std::atomic<u32> *store_wake_mask{};
inline void (*store_wake)(void *, u64 ea){};
inline void *store_wake_ctx{};

struct core;
using exec_fn = void (*)(core &cpu, u32 op);

// XBOX360_RESERVE_CHECK (a test of the reservation's value compare, ppc_ops.cpp reserve_load): 1 counts
// each store-conditional that succeeded although another thread's store-conditional to the same
// doubleword came between it and its load-and-reserve (an ABA the hardware would have failed), 2 fails
// those as the hardware does. Either sends lwarx and stwcx. to the interpreter (the JIT's tiers end
// before them). 0: off (the default).
int reserve_check();
// XBOX360_STRONG_ORDER=1 (a test switch): isync a full barrier and lwarx/ldarx followed by one, in the interpreter and native
// code (AArch64 keeps neither order by itself where PPC's isync and reservation give it; a memory-order race told apart).
bool strong_order();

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
    fp_arith,       // frD, frA, frB
    fp_mul,         // frD, frA, frC
    fp_madd,        // frD, frA, frC, frB
    fp_unary,       // frD, frB
    fp_cmp,         // crfD, frA, frB
    fp_load,        // frD, d(rA)
    fp_store,       // frS, d(rA)
    fp_load_x,      // frD, rA, rB
    fp_store_x,     // frS, rA, rB
    fp_mffs,        // frD
    fp_mtfsf,       // FLM, frB
    fp_mtfsfi,      // crfD, U
    fp_mtfsb,       // crbD
    // The vector unit (ppc_vmx.cpp). VX/VA/VC are Book I's 32-register forms; the 128 forms are the
    // Xenon's VMX128 encodings, whose register numbers are split across the word.
    v_3,            // vD, vA, vB (VX)
    v_2,            // vD, vB (VX)
    v_uimm,         // vD, vB, UIMM (VX: UIMM in the vA field)
    v_simm,         // vD, SIMM (VX)
    v_d,            // vD (mfvscr)
    v_b,            // vB (mtvscr)
    v_4,            // vD, vA, vB, vC (VA)
    v_sh,           // vD, vA, vB, SH (vsldoi)
    v_cmp,          // vD, vA, vB, Rc in bit 10 (VC)
    v_load,         // vD, rA, rB
    v_store,        // vS, rA, rB
    v128_3,         // vD, vA, vB (VX128)
    v128_2,         // vD, vB (VX128 with vA unused)
    v128_cmp,       // vD, vA, vB, Rc in bit 6 (VX128_R)
    v128_mem,       // vD, rA, rB (VX128_1)
    v128_uimm,      // vD, vB, UIMM (VX128_3)
    v128_simm,      // vD, SIMM (VX128_3)
    v128_perm,      // vD, vA, vB, vC (VX128_2: vC is v0-v7)
    v128_sh,        // vD, vA, vB, SH (VX128_5)
    v128_permwi,    // vD, vB, PERM (VX128_P)
    v128_imm_z,     // vD, vB, IMM, z (VX128_4)
    host_call,      // N (the emulator's own: HOST_CALL)
};

struct op_entry {
    u32 mask{}, match{};
    const char *name{};
    form fmt{};
    exec_fn exec{};
    // Its id (ppc_op_ids.h, generated from the tables by tools/ppc_op_ids.py): what the cached
    // interpreter and the JIT switch on; the name is for text.
    op_id id{};
};

// The opcode's entry, or nullptr where the table has none.
const op_entry *decode(u32 op);
// One instruction as text: its mnemonic and operands, or ".long 0x..." for an unknown word.
void disassemble(u32 op, u64 pc, char *out, size_t out_size);
// hostcall (HOST_CALL) at cia, as the cached interpreter and native code run it, from the block
// (the x86 tiers' 0F FF, h_hypercall): the machine's call (bus::host_call) with the PC past it.
// True where the machine ran it: the PC is where it goes on. False where the machine has no such
// call: the PC is cia again, for the interpreter, which stops there. `cycles`: the call's charge
// beyond its own instruction (bus::host_call), for the tier to take off its budget.
bool run_host_call(struct core &c, u32 op, u64 cia, u64 &cycles);
// Set while native code's host call runs (the JIT's and MIR's): a guest exception cannot be thrown through native code,
// so a host call that would raise one declines instead (returns false: native code leaves to the interpreter at the
// call, which runs it again, where the exception is taken).
inline thread_local bool native_host_call{};

// What made translations stop holding, for whoever caches them (the shared host memory layer, in
// time): a TLB entry replaced or invalidated (its VSID and its range of segment offsets), a
// segment dropped, every segment dropped, HRMOR changed (every real-mode translation), or something
// every translation depends on changed (LPIDR, LPCR, HID6's page sizes).
struct mapping_change {
    enum kind_t : u8 { tlb_entry, segment, all_segments, real_mode_offset, context, tlbie_address, tlbie_class } kind{};
    u64 vsid{}, begin{}, end{}; // tlb_entry: VSID and [begin, end) within its segment; segment: ESID in begin
    // context: the SPR in begin, the bits its write changed in end (0: the same value again).
    // tlb_entry: the change took the core's count of VSID-0 entries (core_shared::tlb_vsid0) to or from
    // zero (real mode below 256 MB starts or stops going through the TLB).
    bool vsid0_edge{};
    // tlb_entry, VSID 0: only real mode's view of the page goes (the entry moved into the victims,
    // which translated lookups still see and real mode's do not).
    bool real_mode_only{};
    // tlbie_address: a tlbie's own range, sent whether or not an entry held it (one long evicted leaves no other notice), with the
    // VSID bits RB has in vsid and which they are in vsid_bits. tlbie_class: a whole congruence class dropped.
    u64 vsid_bits{};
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
    // The time base as mftb reads it, where the machine keeps it live between its own ticks (its
    // threads on host threads of their own, timed by the host clock). Optional: else the shared TB.
    u64 (*time_base)(void *ctx, struct core &c){};
    // The thread's decrementer written (dec_live): the machine arms the thread's own timer for its
    // expiry. Optional.
    void (*dec_written)(void *ctx, struct core &c){};
    // icbi: the instruction cache block holding ea is invalidated (a cached interpreter's blocks
    // built from it are stale). Optional.
    void (*code_invalidated)(void *ctx, u64 ea){};
    // After an instruction that left MSR[EE] set (mtmsr, mtmsrd, rfid, hrfid), with the PC at the
    // next instruction: the machine takes a pending external interrupt now
    // (core::take_external_interrupt), as the hardware takes it there. Optional.
    void (*external_check)(void *ctx, core &who){};
    // Free running, a thread asked to leave its chain (jit::ask_leave), stopped at a block's entry: its own interrupts taken
    // where that is all there is to do, and true: the chain goes on at its pc. False: it leaves (another thread's turn, the
    // end of the slice or the frame), asked still. Optional.
    bool (*asked_in_place)(void *ctx, core &who){};
    // A CTRL write (SPR 152) by thread `who`: the machine suspends and resumes threads. Without one,
    // the write is kept and reported.
    void (*ctrl_written)(void *ctx, struct core &who, u32 value){};
    // stwcx./stdcx.: store `value` at ea if the word there still holds `expected`, as one atomic step
    // where other host threads run the machine's other threads. True when the machine handled it
    // (stored says whether the store happened); false sends it down the read, compare and write.
    // Optional.
    bool (*store_conditional)(void *ctx, core &who, u64 ea, u32 size, u64 expected, u64 value, bool &stored){};
    // hostcall N (HOST_CALL): the machine runs call N for thread `who`, whose PC is past the
    // instruction, and sets where it goes on; `cycles` what the guest's own code would have taken
    // beyond this one instruction (one cycle an instruction, as the core counts), which the tiers
    // charge as if run. False where the machine has no call N: the word is an unknown instruction.
    // Optional.
    bool (*host_call)(void *ctx, core &who, u32 n, u64 &cycles){};
};

// The Cell-family PPE's TLB, which the Xenon shares: 256 congruence classes of 4 ways, loaded by
// software through SPRs 947 (index), 949 (RPN) and 948 (VPN, whose write commits the entry). Each
// entry is tagged with the LPID it was written under. CBE Registers v1.5 12.1.10-12.1.12; CBE
// Programming Handbook v1.1 4.2.7.
static constexpr u32 TLB_CLASSES = 256, TLB_WAYS = 4;
// The TLB's events, all cores (a profiler's deltas, XBOX360_GUEST_PROFILE): commits (the hypervisor's
// reloads) by page size (4 KB, 64 KB, 1 MB, 16 MB) and those of a page its class's victims still held,
// invalidations (tlbie/tlbiel) and those of a whole class.
struct tlb_event_counts {
    std::atomic<u64> commits{}, commits_of_victims{}, invalidations{}, class_invalidations{};
    std::array<std::atomic<u64>, 4> commits_by_size{};
};
extern tlb_event_counts tlb_counts;
// XBOX360_TLB_CENSUS=from,to (frames; the Xbox 360 machine starts it and prints it, ppc_tlb.cpp): every
// commit and drop of a TLB entry in the window, by page, thread, address and code. A test switch.
extern std::atomic<bool> tlb_census_on;
void tlb_census_start();
void tlb_census_report();
// The machine's guest read for the census's stack walks: a 32-bit word at a guest address through
// the calling thread's translation, ok false where it does not map to RAM (no interrupt raised).
extern u32 (*tlb_census_peek)(u64 ea, bool &ok);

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
static constexpr u64 MSR_VEC = 1ull << 25; // the vector unit available (bit 38)
static constexpr u64 MSR_EE = 1ull << 15;
static constexpr u64 MSR_PR = 1ull << 14;
static constexpr u64 MSR_FP = 1ull << 13;
static constexpr u64 MSR_ME = 1ull << 12;
static constexpr u64 MSR_FE0 = 1ull << 11;
static constexpr u64 MSR_SE = 1ull << 10;
static constexpr u64 MSR_BE = 1ull << 9;
static constexpr u64 MSR_FE1 = 1ull << 8;
static constexpr u64 MSR_IR = 1ull << 5;
static constexpr u64 MSR_DR = 1ull << 4;
static constexpr u64 MSR_PMM = 1ull << 2;
static constexpr u64 MSR_RI = 1ull << 1;
static constexpr u64 MSR_LE = 1ull;

// LPCR bits (CBE Registers 12.1.4): TL, the TLB loaded by software; LPES1, whether interrupts leave
// MSR[HV] as it was (1) or set it (0).
static constexpr u64 LPCR_TL = 1ull << 10;
static constexpr u64 LPCR_LPES0 = 1ull << 3;
static constexpr u64 LPCR_LPES1 = 1ull << 2;

// Interrupt vectors (Book III Figure 36) and their cause bits: DSISR for a data storage interrupt
// (bit 1 translation not found, 4 protection, 6 a store), SRR1 for an instruction storage one (bit
// 33 not found, 35 no-execute or guarded, 36 protection).
static constexpr u32 VEC_PROGRAM = 0x700, VEC_FP_UNAVAILABLE = 0x800, VEC_VMX_UNAVAILABLE = 0xf20;
static constexpr u32 VEC_SYSTEM_RESET = 0x100, VEC_DSI = 0x300, VEC_DSEG = 0x380, VEC_ISI = 0x400, VEC_ISEG = 0x480;
static constexpr u32 DSISR_NOT_FOUND = 0x40000000u, DSISR_PROTECTION = 0x08000000u, DSISR_STORE = 0x02000000u;
static constexpr u64 SRR1_NOT_FOUND = 0x40000000ull, SRR1_NO_EXECUTE = 0x10000000ull, SRR1_PROTECTION = 0x08000000ull;

// Thrown from an access the machine turned into an interrupt: the instruction stops there, writes
// nothing back, and run() goes on at the vector the interrupt set.
struct interrupt_taken {};

// XER bits as a 32-bit register.
static constexpr u32 XER_SO = 0x80000000u;
static constexpr u32 XER_OV = 0x40000000u;
static constexpr u32 XER_CA = 0x20000000u;

// The processor version register's value, which the machine sets for its CPU. libxenon tells the
// boards apart by it: up to 0x710300 ("DD3 or older") is a Xenon or Zephyr, up to 0x710500 (Loki) a
// Falcon or Jasper, up to 0x710800 (Vejle) a Trinity or Corona. 0x710700 is Xenia's default, a
// slim's CPU.
static constexpr u32 XENON_DD3_PVR = 0x00710300u;
// The emulator's own instruction, hostcall N: primary opcode 1, which neither the architecture nor
// the Xenon defines, with N in the low 26 bits. A machine puts it in guest code to run something
// there natively (bus::host_call); no guest code has it.
static constexpr u32 HOST_CALL = 1u << 26;

// A vector register: four words, element 0 (the most significant, at the lowest address) first,
// each as its own value (ppc_vmx.cpp reads bytes and halfwords out of them).
struct vr128 {
    u32 w[4]{};
};

// A hardware thread's own registers. What the core's two threads share is in core_shared.
struct regs_t {
    // (In this order: what compiled code uses most within one byte's displacement of the pointer it has, ci::CPU_BIAS.)
    u64 gpr[32]{};
    u64 lr{};
    // CR as eight fields, a byte each (LT GT EQ SO in its low four bits), field 0 first: a compare
    // writes one byte. cr_value and set_cr_value are the 32-bit register mfcr and mtcrf see.
    std::array<u8, 8> crf{};
    u32 xer{};
    u64 pc{}, ctr{}, msr{};
    // The floating-point registers, as their 64-bit images, and the FPSCR (ppc_fpu.cpp).
    u64 fpr[32]{};
    u32 fpscr{};
    // The vector registers (the Xenon's VMX128 has 128; Book I's instructions reach v0-v31) and the
    // VSCR (NJ, bit 16 of the value; SAT, bit 0). No source gives the VSCR's power-on value; the
    // 4532 kernel loads its own (0x8006FC10) before running vector code. ppc_vmx.cpp.
    vr128 vr[128]{};
    u32 vscr{};
    u32 cr_value() const {
        u32 v = 0;
        for (u32 f = 0; f < 8; ++f) v |= static_cast<u32>(crf[f] & 0xf) << ((7 - f) * 4);
        return v;
    }
    void set_cr_value(u32 v) {
        for (u32 f = 0; f < 8; ++f) crf[f] = static_cast<u8>((v >> ((7 - f) * 4)) & 0xf);
    }
    u64 srr0{}, srr1{}, hsrr0{}, hsrr1{};
    u64 sprg[4]{}, hsprg[2]{};
    u64 dar{}, dsisr{};
    u32 dec{};
    u32 pir{};
    // lwarx/ldarx: the reserved address and the value read there, while a reservation is held.
    u64 reserve_ea{}, reserve_value{};
    bool reserved{};
    u32 reserve_gen{}; // XBOX360_RESERVE_CHECK: the doubleword's store-conditional count at the load
    // The segment lookaside buffer as slbmte writes it: ESID word (with V) and VSID word (with Ks,
    // Kp, N, L and the PPE's LP). core::segment_lookup reads it.
    struct slb_entry { u64 esid{}, vsid{}; };
    slb_entry slb[64]{};
    // SPRs 946-951, the Cell-family core's software TLB access: index hint, index, VPN, RPN, none
    // (950 names no PPE register) and the replacement management table.
    u64 tlb_access[6]{};
    // SPRs 952-957 and 976-981, the data and instruction address ranges that pick cache replacement
    // classes (DRSR, DRMR, DCIDR; IRSR, IRMR, ICIDR, ranges 0 and 1): kept, as no cache is modelled.
    u64 address_range[12]{};
    u32 range_written{};
};

// What a core's two threads share (CBE Registers 12.1, "Register Duplicated for Multithreading?
// No"): the TLB, the HIDs, LPCR (only some of its fields are shared there; all are here), LPIDR,
// HRMOR, the thread switch registers, the hypervisor decrementer, the time base and CTRL's
// thread-enable, history and run bits.
inline bool tell_interrupts{}; // (a debugging aid)
struct core_shared {
    u64 hid[7]{};
    u64 lpcr{}, lpidr{}, hrmor{};
    // An HRMOR write waits for the next context-synchronizing instruction: Book III asks software to
    // follow one with such an instruction, and CB 8192 sets it right before an rfid, which is
    // fetched from where the code was.
    u64 hrmor_next{};
    bool hrmor_staged{};
    // Thread switch control (921, a 32-bit register: bits 0:19 kept) and timeout (922, TTIM in
    // 44:63) (CBE Registers 12.1.8, 12.1.9).
    u64 tscr{}, ttr{};
    u64 tb{};
    u32 hdec{};
    // The TLB's writers (a commit, an invalidation) serialised, and its lookups retried around them,
    // for the machine's threads on host threads of their own: a sequence count (odd while written)
    // and a writers' lock. Copying the struct (reset) leaves both clear.
    struct tlb_sync_state {
        u32 sequence{}, lock{};
        tlb_sync_state() = default;
        tlb_sync_state(const tlb_sync_state &) {}
        tlb_sync_state &operator=(const tlb_sync_state &) {
            sequence = lock = 0;
            return *this;
        }
    } tlb_sync{};
    // CTRL's TE0 (bit 23 of the value), TE1 (22), TH (15, 14) and RUN (0); CT is per reader.
    u32 ctrl{};
    // The TLB (ppc_tlb.cpp). Slots are class * TLB_WAYS + way; tlb_valid lists the valid ones.
    tlb_entry tlb[TLB_CLASSES * TLB_WAYS]{};
    u16 tlb_valid[TLB_CLASSES * TLB_WAYS]{};
    u32 tlb_valid_count{};
    // The valid entries of VSID 0 (any LPID): real mode's below 256 MB (the 360's tlb_translate(0, ...)).
    u32 tlb_vsid0{};
    // Each class's 3-bit pseudo-LRU tree (CBE Handbook 4.2.7.3, Figure 4-7): bit 0 picks the pair
    // (0 ways A/B, 1 ways C/D), bit 1 within A/B, bit 2 within C/D.
    u8 tlb_lru[TLB_CLASSES]{};
    // Entries a commit pushes out of their class for another go on translating from here, for
    // translated lookups only (a segment's: VSID 0's too, the 17559 kernel's segment 0, Dishonored's
    // heap; real mode below 256 MB sees only the TLB's own VSID-0 entries, as the hardware's), until
    // an invalidation reaches them or more push them out: a victim buffer beside
    // the TLB, not the hardware's (a larger TLB, which Book III leaves to the implementation; the
    // hypervisor's reloads were mostly of entries the class had lost moments before: 91% at
    // Dishonored's boat, which ran four times faster with it). The TLB's own ways, LRU and reads are
    // as before. On by default; XBOX360_TLB_VICTIMS=0 turns it off. 64 a class (16,384 entries,
    // 1 GB of 64 KB pages: past the 360's RAM) where 8 had been: at Dishonored's boat, TLB entry
    // changes 41,000 a second to 27,600, the memory layer's faults 52,000 to 32,500, the main
    // thread's speed 9-13% of the Xenon's to 27-29% (2026-12-09, the game at its 30 a second).
    static constexpr u32 TLB_VICTIMS = 64;
    tlb_entry tlb_victim[TLB_CLASSES][TLB_VICTIMS]{};
    u8 tlb_victim_next[TLB_CLASSES]{};

    // From a blank one kept aside: `*this = {}` builds its temporary (the TLB, about 550 KB) on the stack.
    void reset() {
        static const core_shared blank{};
        *this = blank;
    }
    // One time base tick: the time base counts up and the hypervisor decrementer down.
    void tick();
    // n ticks at once, as n calls of tick().
    void tick(u64 n);
};

static constexpr u32 CTRL_TE0 = 1u << 23, CTRL_TE1 = 1u << 22, CTRL_RUN = 1u;

// The last icbi run on this host thread: from where (its own address, the link register), for the report of code dropped in bulk.
inline thread_local u64 last_icbi_pc{}, last_icbi_lr{};

struct core {
    core() = default;
    core(const core &) = delete;
    core &operator=(const core &) = delete;

    regs_t regs{};
    // XBOX360_GUEST_PROFILE: the guest address of the block this thread entered last (native code's
    // trace and segment entries, the CI's chain entries and the interpreter's steps store it), for a
    // sampler on another thread. Written only while the CI's `profile` is set.
    u32 profile_pc{};
    // Whether an interrupt may be pending for this thread: set by whatever can make one pending (the
    // decrementer here, the machine's interrupt controller there), cleared by the machine where it
    // looks and finds none (its external_check). Native mtmsrd that sets EE leaves for the loop to
    // take one only while this is set; 1 (look) until the machine has looked.
    u8 irq_hint{1};
    // A Xenon core's two threads on one host thread (the machine's three-core mode): 1 for a turn where this thread's
    // sibling had work at its last, and native code then leaves at a spin loop's very-low-priority hint (or
    // r31,r31,r31, the kernel's spin locks and rendezvous), its chunk ended so the sibling runs, as the core gives the
    // other thread the issue slots; native code sets 2 as it leaves so. 0: never.
    u8 spin_yield{};
    // The chip's thread priority by the last of its hints native code met: or 1,1,1 low, or 2,2,2 medium (as a thread
    // starts), or 3,3,3 high (6 medium low, 5 medium high, 7 very high: the register's number is kept). For the
    // machine's census of how long threads run at each (noted only with its real-time report on); nothing is
    // scheduled by it.
    u8 smt_priority{2};
    // How far past its run state native code's guard stores go (free running, jit::word_kicks): to the first of its guard's pages
    // (jit::GUARDS_AT), or by jit::LEAVE_SHIFT more, which any thread may set (jit::ask_leave) to have this one leave its chain at
    // its next block entry or back edge; the loop puts it back before it looks at what it was asked for.
    u64 leave_ask{4096};
    // Native code's calls out of a trace, the newest at note_at (a byte offset, round and round), for the returns: where the caller
    // goes on, as its place in the dispatch aperture then in effect (the address and the translation context in one), and the host
    // code there. A return that finds its own place in the newest note jumps to it, two waits for memory fewer than by the
    // aperture; any other goes by that and leaves the notes as they are. Forgotten whenever host code or what an address leads to
    // may have gone (forget_notes, by any thread).
    struct alignas(16) return_note { u64 place, host; };
    static constexpr u32 NOTES = 16;
    alignas(64) return_note notes[NOTES]{};
    u64 notes_moved{}; // host_mmu::contexts_moved_step as the notes were made
    u8 note_at{};
    void forget_notes() {
        for (return_note &n : notes) std::atomic_ref<u64>(n.place).store(0, std::memory_order_relaxed);
    }
    // Where native code finds what each of this thread's 32 modes needs to be entered (jit::mode_entry): the host thread's that
    // runs it, set as a chain is entered.
    void *modes{};
    // This thread's external interrupts as native code asks for them where MSR[EE] is set and irq_hint too, free running: the
    // vectors pending (bit v of the low word: v * 4; 31 none) less those of the high word, the priority (its low byte: only a
    // higher vector is delivered) and how many of each were taken. Null: C asks the machine (external_check).
    const u64 *irq_pending{}, *irq_priority{};
    u64 *irq_counts{};
    // While core::run executes one instruction: an access may abandon it (interrupt_taken thrown, as for a page fault) and
    // have it run again. Never in native code or a block's cells, nor in a host call's own accesses.
    bool abandonable{};
    void hint_interrupt() { std::atomic_ref<u8>(irq_hint).store(1, std::memory_order_release); }
    // This thread's core's shared state: its own, unless the machine pairs it with a sibling.
    core_shared own_shared{};
    core_shared *shared{&own_shared};
    // Whether this thread is the core's second (CTRL's thread 1).
    bool second_thread{};
    // Set while the thread is suspended (CTRL's TE bit for it clear): run() does nothing.
    bool suspended{};
    // Whether run() keeps time itself; the machine keeps it when threads take turns.
    bool own_time{true};
    bus mem{};
    // What mfspr of the PVR reads: the machine's CPU revision.
    u32 pvr{XENON_DD3_PVR};

    // Instructions run since reset: one cycle each until there is a timing model.
    u64 cycles{};
    // Of them, those native code counted (jit::block_count).
    u64 native_count{};
    // A host call's cycles beyond its own instruction (bus::host_call), which run() counts after it
    // as instructions retired.
    u64 charge{};
    // Instructions to print as they run (a count), for following a boot, from this thread's
    // trace_from'th instruction on.
    u64 trace{}, trace_from{};
    // Each sc, and each return from hypervisor state to another, printed (the machine's XBOX360_HV_TRACE).
    bool hv_trace{};
    // Addresses to report each time this thread reaches one (pc, lr, r3, r4), for following a boot:
    // hits_left caps the lines. Interpreter only.
    std::array<u64, 32> hit_pcs{};
    u32 hit_count{};
    u32 hits_left{};
    // Where set, a hit prints only the first time its (pc, lr, r3) is seen on this thread.
    bool hits_unique{};
    std::unordered_set<u64> hits_seen;
    // Instructions run, by table entry, where the machine asks for a census (nullptr: none).
    std::unordered_map<const op_entry *, u64> *census{};

    // Set when the CPU meets something it does not model: no instruction runs until reset.
    bool stopped{};
    char stop_reason[256]{};

    // Resets this thread, and its shared state if it is the core's own.
    void reset();
    // Enters the system reset interrupt (the vector 0x100, real mode, hypervisor state), as a
    // resumed thread does; reason goes in SRR1[42:44] (CBE Handbook Table 10-8).
    void system_reset(u32 reason);
    // One time base tick for this thread: its decrementer counts down.
    void tick();
    // n ticks at once, as n calls of tick(); true where DEC passed zero in them.
    bool tick(u64 n);
    // Takes an interrupt (Book III 5.4): SRR0 and SRR1 (cause bits in 33:36 and 42:47, the MSR's in
    // the rest), the MSR as Figure 35 sets it, and the vector. raise() also throws interrupt_taken,
    // for an interrupt in the middle of an instruction.
    void interrupt(u32 vector, u64 srr0, u64 cause);
    // XBOX360_TLB_CENSUS: a system call into the hypervisor (op_sc), by its site, LR, r0 and r3.
    void census_sc();
    void deliver(u32 vector, u64 srr0, u64 cause, bool to_hypervisor);
    [[noreturn]] void raise(u32 vector, u64 srr0, u64 cause);
    u64 interrupts_taken{};
    // Runs until `budget` instructions have retired or the CPU stops. Returns the number retired.
    u64 run(u64 budget);
    void stop(const char *fmt, ...) __attribute__((format(printf, 2, 3)));

    // Book III special-purpose registers. Unknown numbers stop the CPU.
    bool read_spr(u32 spr, u64 &value);
    bool write_spr(u32 spr, u64 value);
    // isync, rfid and hrfid: staged register changes take effect.
    // After any write of the MSR: says which of its bits have effects this core does not model.
    void msr_written();
    // The External interrupt (Book III 5.5.7): SRR0 the next instruction, vector 0x500, MSR[HV] set
    // when LPCR[LPES0] is 0 (Figure 28, "e"). The request stays until the interrupt controller's
    // acknowledge.
    void take_external_interrupt();
    // The Decrementer interrupt (Book III 5.5.11, PowerPC Operating Environment Architecture 2.02):
    // taken where MSR[EE] is 1, SRR0 the next instruction, SRR1 33:36 and 42:47 0, vector 0x900;
    // MSR[HV] by Figure 28's "m": set where LPCR[LPES1] is 0, else unchanged (not the External
    // interrupt's LPES0). The Xenon's hypervisor handles 0x900 with HSPRG0 and forwards it to the
    // kernel. The machine takes it where it takes external interrupts.
    void take_decrementer_interrupt();
    // DEC's bit 0 changed from 0 to 1 and the interrupt has not been taken.
    bool dec_pending{};
    // An MSR write left EE set: run() asks the machine about external interrupts after the instruction.
    bool ee_check{};
    void context_synchronize() {
        core_shared &s = *shared;
        if (s.hrmor_staged) {
            const bool changed = s.hrmor != s.hrmor_next;
            s.hrmor = s.hrmor_next;
            s.hrmor_staged = false;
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

    // ppc_tlb.cpp, over the core's shared TLB.
    struct tlb_hit { u64 physical{}, page_bytes{}, rpn{}; };
    // The entry that maps (vsid, ea's offset in its segment) under the current LPID, with pages of
    // 1 << shift bytes (0: any size). `fetch` keeps instruction and data lookups' last hits apart.
    bool tlb_translate(u64 vsid, u64 ea, u32 shift, bool fetch, tlb_hit &hit);
    // The lookup itself, between tlb_translate's checks of the TLB's sequence.
    bool tlb_lookup(u64 vsid, u64 ea, u32 shift, bool fetch, tlb_hit &hit);
    void tlb_victim_drop(u32 cls, u32 i);
    // The SLB entry for ea's segment: its VSID, page size and keys.
    struct segment { u64 vsid{}; u32 shift{}; bool ks{}, kp{}, no_execute{}; };
    bool segment_lookup(u64 ea, bool fetch, segment &out);
    // The ESIDs (EA >> 28) of this thread's valid SLB entries for `vsid`, up to `most`: where a TLB
    // entry of that VSID is reached from. Returns how many.
    u32 esids_for_vsid(u64 vsid, u64 *out, u32 most, u64 bits = ~0ull) const;
    void tlb_commit();      // a TLB_VPN write
    void tlb_select();      // a TLB_Index write: TLB_VPN and TLB_RPN read the entry it names
    void tlb_invalidate(u64 rb, bool large, bool local);
    // A TLB miss for (vsid, ea) in pages of 1 << shift bytes: the index hint (SPR 946) gets the class
    // and the way the replacement policy would choose (CBE Registers 12.1.10.1).
    void tlb_miss_hint(u64 vsid, u64 ea, u32 shift);
    // mftb's value: the shared time base, or the machine's live one (bus::time_base).
    u64 read_tb() { return mem.time_base ? mem.time_base(mem.ctx, *this) : shared->tb; }
    // The last live time base this thread read: it never reads one lower.
    u64 tb_seen{};
    // The decrementer kept by the live time base (a machine whose threads keep their own timers):
    // DEC = dec0 - (TB - dec_tb0), regs.dec unused; it passes zero at TB dec_deadline (~0: not
    // again until the next mtdec, the crossing already raised).
    bool dec_live{};
    u32 dec0{};
    u64 dec_tb0{}, dec_deadline{~0ull};
    u32 read_dec() { return dec_live ? dec0 - static_cast<u32>(read_tb() - dec_tb0) : regs.dec; }
    void start_live_dec() {
        dec0 = regs.dec;
        dec_tb0 = read_tb();
        dec_deadline = dec_tb0 + dec0 + 1;
        dec_live = true;
    }
    void stop_live_dec() {
        regs.dec = read_dec();
        dec_live = false;
    }
    // Where the live decrementer has passed zero since it was last set: its exception pending.
    bool check_live_dec() {
        if (!dec_live || dec_deadline == ~0ull || read_tb() < dec_deadline) return false;
        dec_deadline = ~0ull;
        std::atomic_ref<bool>(dec_pending).store(true, std::memory_order_release);
        hint_interrupt();
        return true;
    }
    void mapping_changed(const mapping_change &change) {
        if (mem.mapping_changed) mem.mapping_changed(mem.ctx, change);
    }

private:
    // The last TLB slots that hit, for fetches and data. Each is checked again before use, as the
    // other thread may have replaced the entry.
    u32 tlb_last[2]{~0u, ~0u};
    u32 slb_last[2]{};
    u32 large_page_shift(bool lp);
    void tlb_drop(u32 slot);
    // The TLB's writes (under the shared TLB's writer: a reader on the other host thread waits for
    // it) only note what they change; the notices go out once the write is over. Sent inside it,
    // they take the machine's lock while a reader holding that lock waits on the write.
    void tlb_commit_held();
    // XBOX360_TLB_CENSUS's records (ppc_tlb.cpp): a commit about to be made at class `ti`, a tlbie.
    void census_commit(const tlb_entry &e, u32 ti);
    void census_tlbie(bool whole_class);
    void tlb_invalidate_held(u64 rb, bool large);
    void tlb_changed(const mapping_change &change) { tlb_notices.push_back(change); }
    void send_tlb_notices();
    std::vector<mapping_change> tlb_notices;
};

namespace jit {
// Free running on x86-64 hosts, a thread is asked to leave its chain by a word of its core's (core::leave_ask), no
// interrupt sent: each guard store adds the word to its address, which then lies in a second run of the contexts' guard
// slots, every one armed for good. An interrupt between two of WHP's virtual processors costs its sender some 14 us, and
// the kernel's clock alone sends five a millisecond; the word costs native code a load at each guard. The contexts lie one
// after another (five pages each), their second run after them. AArch64 keeps its kicks (the exit context).
#if defined(__x86_64__)
inline constexpr bool word_kicks = true;
#else
inline constexpr bool word_kicks = false;
#endif
inline constexpr u64 LEAVE_SHIFT = 5 * 5 * 4096, GUARDS_AT = 4096;
inline void ask_leave(core &c) { std::atomic_ref<u64>(c.leave_ask).store(GUARDS_AT + LEAVE_SHIFT, std::memory_order_release); }
// Whether it is asked, left so.
inline bool leave_waits(core &c) { return std::atomic_ref<u64>(c.leave_ask).load(std::memory_order_acquire) != GUARDS_AT; }
// Whether it was asked, the word cleared: a full barrier where it was, so what the asker wrote before is seen after.
inline bool leave_asked(core &c) {
    std::atomic_ref<u64> word(c.leave_ask);
    return word.load(std::memory_order_relaxed) != GUARDS_AT && word.exchange(GUARDS_AT, std::memory_order_seq_cst) != GUARDS_AT;
}
} // namespace jit

} // namespace PPC
