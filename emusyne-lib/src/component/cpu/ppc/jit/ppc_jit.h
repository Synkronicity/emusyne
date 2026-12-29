#pragma once
// The PowerPC JIT (X360_PPC_JIT_DESIGN.md): a CI block's instructions as AArch64 code, entered and
// left exactly as a CI block is. Its P record's [P-8] is the code itself, called as the CI calls
// a handler (clang's preserve_none: x20 the CPU, x21 the cell, x22 the run state), and every exit
// to another block is the CI's own dispatch through the aperture. Native code covers the block's
// instructions from its start to the first it has no emitter for, and leaves there.
#include <array>
#include <atomic>
#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "helpers/int.h"

namespace PPC {
struct core;
}

namespace PPC::jit {

// The cycle tally: free running counts cycles emulated into core::cycles (native code's
// instructions in x15, each device access at its cost, time asleep at the wall clock's rate), for
// each thread's speed against the Xenon's (a frontend's on-screen CPU speed, the report's GHz).
// Process-wide and set once, before any code is compiled (the 360's construction:
// XBOX360_CYCLE_TALLY, on unless 0): every block's layout depends on it. Off, native code counts
// nothing and the C paths' checks of it are all that is left.
inline bool cycle_tally = true;
// XBOX360_BLOCK_COUNT=1: free running, MIR's and the x86-64 tier's code adds each guest block's instructions to its
// thread's count as it enters the block (one add to memory; what a way out partway leaves undone taken off again). For how much each thread
// gets through; apart from the tally above, which has sleep and device accesses in it. Off, nothing is emitted.
inline bool block_count = false;

// mftb ends native code (its CI cell reads the machine's live time base, bus::time_base): set
// once a machine keeps its time base live, before the blocks are built again.
inline bool live_time_base{};
// Free running's live time base computed by native mftb itself, with no call (point 22: it was ~197k
// C calls a second at the dashboard), where the machine's host clock is the VM's virtual counter
// (cntvct_el0): bus::live_time_base's sources, set by the machine as it starts free running.
// anchor: the real-time anchor, its host counter then its machine cycles (two adjacent u64s);
// timeline: the machine's cycles; mc_per_tick_q32: machine cycles a counter tick, 32.32 fixed point
// (bus::live_time_base uses the same rate). Null anchor: native mftb calls read_tb.
struct live_tb_source {
    const u64 *anchor{}, *timeline{};
    u64 mc_per_tick_q32{};
};
inline live_tb_source live_tb{};

// Where things live, filled in once from a real core and the CI's run state.
struct layout {
    u32 gpr{}, pc{}, lr{}, ctr{}, msr{}, crf{}, xer{}, shared{}, tb{}, fpr{}, fpscr{}, vr{}, vscr{};
    // core::tb_seen: the live time base this thread read last (never read below it).
    u32 tb_seen{};
    // The reservation, and the SPRs without side effects (0: none).
    u32 reserve_ea{}, reserve_value{}, reserved{};
    u32 dsisr{}, dar{}, dec{}, srr0{}, srr1{}, sprg{}, pvr{}, hsprg{}, hsrr0{}, hsrr1{};
    // core_shared's hrmor_staged, from the core's shared pointer (isync; ~0: none).
    u32 hrmor_staged{~0u};
    // The PPE's TLB access registers (SPR 946-951, regs.tlb_access), and core_shared's HIDs, LPCR,
    // LPIDR, TSCR and TTR (from the shared pointer) for their reads (0 / ~0: none).
    u32 tlb_access{}, sh_hid{~0u}, sh_lpcr{~0u}, sh_lpidr{~0u}, sh_tscr{~0u}, sh_ttr{~0u};
    // Guard pages the host can arm: FP and VMX are emitted only then (a block's guard is G_FP,
    // G_VEC or G_FP_VEC by what it uses).
    bool guards{};
    // XBOX360_JIT_CENSUS: each native block's entry adds its instruction count at rs_native and
    // counts its own executions (native_block::executions), to weigh where native code ends.
    bool census{};
    u32 rs_native{};
    // The census's count of native code's calls into C, by kind (run_state::calls).
    u32 rs_calls{};
    // XBOX360_GUEST_PROFILE: each trace's entry, segment entry and loop round stores its guest
    // address at core::profile_pc (offset profile_pc).
    bool profile{};
    u32 profile_pc{};
    // core::irq_hint: native mtmsrd that sets EE leaves only while it is set (0: always leaves).
    u32 irq_hint{};
    // core::spin_yield: native or r31,r31,r31 leaves while it is set (0: never).
    u32 spin_yield{};
    u32 smt_priority{}; // the core's smt_priority (0: not noted)
    // The host pauses a native or r31,r31,r31 makes before that (0: none; 64 at most): the machine's (ci::engine::spin_pause).
    u32 spin_pause{};
    // core::leave_ask (word_kicks): the guard stores' address's extra.
    u32 leave{};
    // core::notes and note_at, for the x86-64 tier's returns (0: every return by the aperture).
    u32 notes{}, note_at{};
    u32 rs_budget{}, rs_aperture{}, rs_window{}, rs_exit{};
    u32 rs_fold{}, rs_fold_pc{}; // whether data addresses and PCs with a key fold in this chain (a byte each)
    // run_state::spill: the x86-64 tier's scratch words (RS_SPILLS of them).
    u32 rs_spill{};
    // Free running's count of cycles emulated (run_state::count): x15 counts native code's
    // instructions down from 0 at each entry and is added there at every way out and before a
    // call. device_cycles: what one device access costs in it (XBOX360_DEVICE_CYCLES; at most 4095).
    u32 rs_count{}, device_cycles{};
    // The records (their P) dispatched to where a PC above 4 GB or an interrupt perhaps pending would leave: they go on in place
    // where they can (ci::engine::go_on). Null: native code leaves with exit_pc64 or exit_ee.
    void *go_pc64{}, *go_ee{};
    // Native mode changes (sc, rfid, hrfid, mtmsr, mtmsrd: ppc_x64.cpp's mode_stub): core::modes, the run state's and the host
    // thread's state's fields they set, the FPSCR bits that turn native FP off, and the record for what is left to C.
    // modes 0: none, those instructions are the cached interpreter's.
    u32 modes{}, interrupts_taken{}, sh_lpcr_now{};
    u32 rs_ram{}, rs_m{}, rs_at{}, rs_left_op{};
    u32 th_key{}, th_aperture{}, th_window{}, th_active{}, th_last{}, th_native_modes{};
    // engine_thread_state::kicked (a byte): the AArch64 tier's mode changes look at it once the run state is chosen, its kicks
    // moving x22 or arming the active state's pages (ci::engine::kick_budget) where x86-64's set a word of the core's.
    u32 th_kicked{};
    // engine_thread_state::rounding and fpcr: the AArch64 tier's mode changes set the host's FPCR in a changed FPSCR[RN] and
    // record both, as ci::engine::enter does at a chain's start (mtfsf goes on through them). 0: not followed (rn_off, or a
    // tier whose mode changes do not).
    u32 th_rounding{}, th_fpcr{};
    u32 rs_thread{}; // run_state::thread
    u32 fp_off_bits{};
    u32 irq_pending{}, irq_priority{}, irq_counts{}, dec_pending{}; // core's
    const void *contexts_moved{};
    const void *context_clock{};
    void *go_mode{};
    u8 exit_budget{}, exit_pc64{}, exit_ee{}, exit_interp{}, exit_mode{}, exit_event{};
    bool ready{};
    // A device's access from native code (rule 3: an I/O instruction stays in native code): the
    // CI's I/O cell's work, called as u32 io_access(core *, run_state *, u64 shape) with the guest
    // registers in memory and the access decoded at compile (io_shape); 1 where it completed (rD
    // and an update form's rA written in memory), 0 where the chain must leave at the instruction
    // for the interpreter.
    void *io_access{};
    // The direct tier's: u64 of the same arguments, 0 where not done, 1 done, else done and the run state to go on in.
    void *io_access_on{};
    // u64 read_tb(core *): the live time base (free running's mftb, a call that stays in native
    // code).
    void *read_tb{};
};

// One of a guest thread's modes (MSR[SF, HV, PR, IR, DR], bits 4 to 0 of its index) as native code enters it: its translation
// context, aperture, window and run states, the host thread's own (nothing here is another thread's). Good while no context was
// given another key (`moved`) and the machine's mappings are the same (`changes`); filled when C last entered the mode
// (ci::engine::note_mode). Zeroed: never good.
struct alignas(64) mode_entry {
    u64 moved{}, changes{}, key{};
    const u64 *changes_at{};
    const void *stale_at{}; // a byte: device cells' translations changed, for the run loop to see to first
    void *context{}, *record{};
    u64 *last_use{};
    u8 *aperture{}, *window{};
    void *thread{};     // ci::engine_thread_state
    void *states[4]{};  // the run states by what is off: bit 0 FP, bit 1 VMX
    u8 fold{}, fold_pc{}; // (run_state's)
    u8 fold_here{};     // a PC with a key may be entered
    alignas(16) u8 mirrors[96]{};
};
constexpr u32 MODE_ENTRY_SHIFT = 8;
static_assert(sizeof(mode_entry) == 1u << MODE_ENTRY_SHIFT);
// (a64_mode_stub's loads: scaled offsets, and pairs within ldp's reach.)
static_assert(offsetof(mode_entry, fold) % 2 == 0 && offsetof(mode_entry, mirrors) % 8 == 0 && offsetof(mode_entry, mirrors) + sizeof(mode_entry::mirrors) <= 512);

// An integer load or store's shape, by its mnemonic (the JIT's table): false for anything else.
struct access_desc {
    u32 size{};
    bool sign{}, rev{}, store{}, ds{}, indexed{}, update{};
};
bool describe_access(u32 op, access_desc &d);
// An access decoded for the helper, in one register: the displacement (bits 0-15, signed), rD
// (16-20), rA (21-25), rB (26-30), the size (31-34), sign, rev, store, indexed, update, rA's
// zero meaning 0 (35-40), and SF (41).
inline u64 io_shape(u32 op, const access_desc &k, bool sf) {
    const u32 rd = (op >> 21) & 31, ra = (op >> 16) & 31, rb = (op >> 11) & 31;
    const u16 d = static_cast<u16>(k.ds ? (op & 0xfffc) : (op & 0xffff));
    return u64{d} | u64{rd} << 16 | u64{ra} << 21 | u64{rb} << 26 | u64{k.size} << 31 | u64{k.sign} << 35 |
           u64{k.rev} << 36 | u64{k.store} << 37 | u64{k.indexed} << 38 | u64{k.update} << 39 |
           u64{ra == 0 && !k.update} << 40 | u64{sf} << 41;
}

// A memory access's record: its host instruction (an offset into the block's code), its guest
// instruction (by its segment and its index there), and the guest registers held dirty in host
// registers there.
struct site {
    // The guest state a site can hold outside the register file, by key (both tiers): GPRs 0-31,
    // CR fields 32-39 (each the CR byte's LT GT EQ SO), LR 40, CTR 41, XER 42 (all of it), and
    // XER[CA] alone 43 (0 or 1; the rest of XER from memory, or from key 42 where dirty).
    static constexpr u32 KEY_CR = 32, KEY_LR = 40, KEY_CTR = 41, KEY_XER = 42, KEY_CA = 43, KEYS = 44;
    // A key's place, past a host register's number: CONSTANT, the value the tier knew there (in
    // `constants`); COMPARE, a CR field as the compare that sets it (in `compares`).
    static constexpr u8 CONSTANT = 0xfe, COMPARE = 0xfc, NONE = 0xff;
    // STACK: in the native frame, at a host register (its stack or frame pointer) plus a displacement (in `slots`):
    // the MIR tier's spilled registers (x86-64's few).
    static constexpr u8 STACK = 0xfd;
    struct slot {
        u8 key{}, base{};
        i32 disp{};
    };
    u32 code_offset{};
    u16 instruction{};
    u16 segment{};
    // The keys dirty there (bit k): each written back from its place by the fault handler.
    u64 dirty{};
    // Each key's host register there (NONE: not held); it changes along a block as registers are
    // evicted.
    u8 host[KEYS]{};
    std::vector<std::pair<u8, u64>> constants;
    std::vector<slot> slots; // the keys at STACK
    // A CR field held as "a compared with b": each operand a host register or CONSTANT (then ka, kb),
    // already narrowed to the compare's width (so compared as 64-bit values), signed or not. LT GT EQ
    // from it; SO is XER's at the site. The MIR tier's fused bc keeps exactly these operands live.
    struct compare {
        u8 key{}, a{}, b{};
        bool is_signed{};
        u64 ka{}, kb{};
        // The direct tier's lazy CR: instead of a and b, host register a holds the compare's NZCV
        // (as mrs NZCV leaves it: N Z C V in bits 31-28), signed or not.
        bool nzcv{};
        // The x86-64 tier's: the operands as the registers hold them, the compare of their low words alone (`word`), and an
        // operand in memory (place HOME) at a host register plus a displacement.
        bool word{};
        u8 base_a{}, base_b{};
        i32 disp_a{}, disp_b{};
    };
    std::vector<compare> compares;
    // The x86-64 tier's lazy fcmp: CR field `field` (or FPSCR[FPCC], field 8) as two doubles compared, each in an XMM
    // register or at HOME.
    static constexpr u8 HOME = 0xfb;
    struct fp_compare {
        u8 field{}, a{}, b{}, base_a{}, base_b{};
        i32 disp_a{}, disp_b{};
    };
    std::vector<fp_compare> fp_compares;
    // The FPRs and VRs dirty in vector registers there (the direct tier's cache, v16-v27; the MIR tier's, any of x86-64's
    // 16 XMM registers): each one's key (0-127 a VR, 128-159 an FPR) and its host vector register. Native code stores
    // none of them before an access; the fault handler writes them from the fault context's SIMD registers. (12 entries
    // to 2026-12-21: an FP loop keeping more than 12 FPRs in XMM registers had every trace through it declined.)
    u8 vcount{};
    u8 vkey[16]{}, vhost[16]{};
    // FPRs and VRs dirty in the native frame (a VR's 16 bytes, an FPR's 8): vkey's numbering.
    std::vector<slot> vslots;
};
// A dirty key's value at a site (a GPR, LR, CTR, all of XER, or CA), from the fault context's GPRs
// (x0-x30) or the site's constant. A key with no place the tier reported, or a constant it did not
// list, stops with a message: a recipe that silently restored a wrong value would be worse.
u64 site_value(const site &s, u32 key, const u64 *gprs);
// A dirty CR field's byte (LT GT EQ SO) at a site, SO from `xer` (XER there, restored first).
u8 site_cr(const site &s, u32 field, const u64 *gprs, u32 xer);

// What a dispatch record's p[0] holds (a CI block's and a native block's alike; the miss record 0):
// the RAM offset of its first instruction, plus one, and the mode. A trace crossing into another
// page checks the slot there holds this for the code it was built from (X360_PPC_JIT_DESIGN.md,
// "Traces"): dispatch tables are per physical page, shared by every context mapping an address to
// it, so a trace's other pages may map elsewhere, or nowhere, where its first page is the same.
inline u64 code_tag(u32 physical, bool sf) { return (static_cast<u64>(physical) + 1) | (sf ? 1ull << 63 : 0); }

// The guard page a block's entry stores to (X360_PPC_JIT_DESIGN.md section 3).
enum guard : u8 { G_EVENT = 0, G_FP = 1, G_VEC = 2, G_FP_VEC = 3 };
// Where in a guard's page a store before a trace's first instruction of a unit goes (its entry's at 0, a back edge's at 8):
// the FPU's in G_FP's page, VMX's in G_VEC's, so a trace entered with a unit off runs up to the instruction that needs it.
constexpr u32 UNIT_GUARD = 16;
// VMX's loads, stores and moves need MSR[VEC] alone, not VSCR[NJ] as its arithmetic does (the kernel saves and restores the
// vector registers with NJ clear): a trace's first such has a guard of its own, which with VMX on is passed over where it faults.
constexpr u32 MOVE_GUARD = 24, UNIT_GUARD_BYTES = 11;

// A trace (X360_PPC_JIT_DESIGN.md, "Traces"): the path from a block's start through the branches
// it follows, as segments, each a run of instructions within one page ending at a branch it
// follows (b, bl, a conditional one either way, an unconditional blr whose return address is the
// one a bl in the trace pushed) or at its page's end. A segment is charged to the budget at its
// start, as a block is, so a slice ends where the CI's does. A conditional branch back to the
// trace's start (or a b there) is a native loop.
// A device access specialized (the owner, 2026-12-06: "things we know are going to be polled being
// native is good"): a register the machine keeps in a word of host memory, reached at the effective
// address `ea` when its cell was demoted to a device's. Native code compares the access's address
// with that one and, where they match, reads the word (load-acquire) or, for a task priority, writes
// it (store-release) itself; elsewhere it calls the machine as any device access. `word` holds the
// register as the bus gives it (as load_translated returns it). The interrupt controller's task
// priority: `check` the thread's pending and fresh vectors (one doubleword), so a write that would
// let a pending interrupt through takes the machine's path instead.
// A run of `count` such registers (each thread's task priority: one block a thread) lies at `ea` +
// i * `ea_stride`, their words at `word` + i * `word_stride` (`check` likewise): native code takes
// the one the address falls on exactly. A task priority's write that lets a pending interrupt
// through is still done natively: the thread's word at `signal` (+ i * 4: the controller's version,
// which tells the loop to look again) incremented, and native code leaves for the loop to take it.
struct io_spec {
    // READ: the word read. PRIORITY: an interrupt controller's task priority written (`check` its
    // pending vectors, a doubleword: pending, then those not yet deliverable; `signal` its version),
    // with `tally` an end of interrupt too (one fewer in service). ACK: an acknowledge read (the
    // highest pending vector above the priority leaves pending, one more in service). EOI: an end of
    // interrupt without a priority. `word` the task priority for all three; `check` and `tally` in
    // the same block.
    enum kind_t : u8 { NONE, READ, PRIORITY, ACK, EOI } kind{NONE};
    u64 ea{};
    const void *word{}, *check{}, *signal{}, *tally{};
    u32 count{1}, ea_stride{}, word_stride{};
};
struct trace_segment {
    u64 ea{};
    u32 physical{};
    std::vector<u32> words;
    std::vector<bool> io;
    std::vector<io_spec> specs; // beside io (empty: none)
};
// A short piece of code a static exit of the trace goes to (the side of a conditional branch it
// does not follow, a branch past its last segment): a few instructions ending in an unconditional
// b, bclr or bcctr, in the first segment's page. Copied onto that exit rather than left to a block
// of its own (2026-12-12, the owner: "append a blr to the end of a block that jumps to it"): no
// link, entry or guard on the way. Compiled after the trace, out of line.
struct side_tail {
    u64 ea{};
    u32 physical{};
    std::vector<u32> words;
};
// How one segment of a region goes on (trace::flow): a region is a function's hot blocks compiled as one piece, the branches
// between them jumps inside it, where a trace is one way through. Its segments are its blocks, in the order they are laid out:
// the start first, a loop's together, the likely side next. A block ends at each branch, where another branch comes in, and at
// a page's end.
struct block_flow {
    i32 taken{-1}, next{-1}; // the segments its branch goes to, and the one after it (-1: out of the region)
    u8 depth{};              // how many loops it lies in
    bool head{};             // a loop's first block
    bool entry{};            // a way in: the start, and where a call from the region returns
    // By site's keys (GPRs 0-31, LR 40, CTR 41, XER 42, CA 43): what is read from here on, in the region, before it is written, and
    // what the block writes. (Live said where it cannot be told: too much costs a load, too little is wrong.)
    u64 live{~0ull}, written{};
    u8 live_cr{0xff}, written_cr{};
    u32 live_fpr{~0u}, written_fpr{};
    std::array<u64, 2> live_vr{~0ull, ~0ull}, written_vr{};
};
struct trace {
    std::vector<trace_segment> segments;
    std::vector<block_flow> flow; // beside the segments (empty: a trace, one way through)
    // The last segment's branch back to the first: a loop.
    bool loops{};
    // The hypervisor's real mode, its addresses without the key the memory controller takes from their bits 32-39 (the
    // cached interpreter's keyed blocks): one trace serves every key, which stays in the PC's upper word.
    bool keyed{};
    // The engine hears of every change to where its segments' addresses lead, and drops it at one (ci::machine::follows_mappings):
    // no check where it goes on into another page.
    bool mappings_followed{};
    // With it, the constant addresses in other pages it leaves to, and where those are in RAM: linked straight to as those in its
    // own page are, the engine cutting the link when the code there goes.
    std::vector<std::pair<u64, u32>> far_exits;
    std::vector<side_tail> tails;
    // Where the unconditional blr it ends with most likely goes, back to a call the trace followed: a trace starts there (~0: not
    // known). The x86-64 tier links to it behind a compare.
    u64 return_to{~0ull};
    // A block compiled as it first runs, alone and in one pass (x86-64, free running): the entries it counts down, and how it
    // leaves for the loop once they are spent.
    i32 *first{};
    u8 first_exit{};
    std::vector<site> *sites_into{}; // (first_sites: its fault sites wanted, not its code)
    bool wakes{};                    // (and whether that code calls PPC::store_wake after its stores: the machine may have turned it on since)
};
// The longest side tail (instructions, its branch included).
constexpr u32 SIDE_TAIL_MAX = 8;
// Whether `op` may sit in a side tail before its last instruction (integer work: no branch, FP,
// VMX, system call or hostcall).
bool side_tail_body(u32 op);
// Side tails compiled onto exits (each block's distinct ones), for the report.
extern std::atomic<u64> side_tails_compiled;

struct native_block {
    native_block() = default;
    bool first{}; // (trace::first)
    u32 spent{};  // where a first compile's way out is once its entries are spent (an offset into its code)
    native_block(const native_block &) = delete;
    native_block &operator=(const native_block &) = delete;
    // Its code back to the pool: a native block is destroyed only where no thread can be in it
    // (the engine's graveyard, cleared at collect()).
    ~native_block();
    u64 ea{};
    u32 physical{};
    bool sf{};
    // Instructions run natively, from the block's start; the last may be its branch.
    u32 n{};
    // Its segments as compiled: where each starts and how many it charges (a block: one).
    struct segment {
        u64 ea{};
        u32 physical{};
        u32 n{};
    };
    std::vector<segment> segments;
    // The instruction native code stops before (0: it ends with its branch), and how many times it
    // was entered (counted only under the census).
    u32 end_op{};
    u64 executions{};
    // The census's: its loop's rounds (each runs the whole trace again), and how often its code reads
    // and writes each piece of guest state (compiler::use: GPRs, FPR/VR keys, CR fields, LR, CTR,
    // XER), to weigh by entries plus rounds when choosing what to pin.
    u64 rounds{};
    std::vector<u32> use_r, use_w;
    guard page{};
    // Its entry: whether it has a guard store (it may use FP or VMX: its context's check), and its
    // layout. The exact one (the fixed clock's, the CI's shape): the budget's load, the guard, the
    // charge. Free running's: the load, the charge, the guard; a forward link enters past the
    // charge (counts need not be exact there; every cycle of blocks has a backward link, which
    // charges, so a kick still stops any loop).
    bool guarded{};
    bool free_layout{};
    u8 guard_bytes{}; // (x86-64, free running: how long that store and its word's load are; a link past the guard enters after them)
    bool keyed{}; // (trace::keyed)
    // Free running: its entry has the guard store (4 bytes after the count's reset). A short block
    // of integer instructions that leaves through bclr or bcctr has none (its way out enters a block
    // with one; 2026-12-12): a link into it skips only the reset.
    bool entry_guard{true};
    // Made by the MIR tier (ppc_mir.cpp): the same entry layout (a prologue before its code), its
    // exits linked through link words rather than `b` slots.
    bool mir{};
    // Made by the x86-64 tier (ppc_x64.cpp): a MIR block's prologue, its exits linked in place, each `offset` the byte
    // offset of a jmp's 4-byte displacement (aligned, so written whole while other threads run it).
    bool x64{};
    bool region{}; // (of trace::flow: a back edge's site is the block it goes to)
    // A region's ways in where its calls return, each to be the native code of the block there: code of this block's, behind its
    // own header, that brings what the place it goes on at has in registers. They go when it does (engine::adopt).
    std::vector<std::unique_ptr<native_block>> ways_in;
    std::vector<u64> ways_at; // where those are now, as the engine keys its blocks: they run this one's code, and go with it
    std::vector<site> sites;
    // A first compile's in their place, a site being 224 bytes and few ever asked for: what it was made from, to make them again
    // (site_at). The instructions' count, they themselves, a bit for each that is a device's.
    std::unique_ptr<u32[]> source;
    // A trace's from the x86-64 tier, packed the same way until one is asked for (site_at): packed_sites.
    std::unique_ptr<u8[]> packed;
    u32 packed_bytes{};
    // The instructions it calls C for (a device's access, a VMX op without an inline form), for the
    // census: what keeps native code calling out.
    std::vector<u32> calls;
    // Each call's counter (the census): the times it ran, in call_site_counts (~0u: none left).
    std::vector<u32> call_slots;
    // Device accesses it does itself (io_spec), and how many.
    u16 specialized{};
    // Its conditional branches by how they decide (the census): on NZCV, on a CR bit, on a register.
    u16 flag_branches{}, bit_branches{}, reg_branches{};
    // Hard links (rule 6): each static exit to a block in its own page or in one the engine follows, a `b` slot (an
    // instruction index into the code) that branches to the dispatch (way_out) until linked to the target's
    // native entry; the target's address and RAM offset. A MIR block's: `offset` indexes its link
    // words, each 0 until linked, then the target's native entry its exit jumps to.
    struct link {
        // In `offset`: no exit but a call's note of where its caller goes on (core::notes; the x86-64 tier's), whose host address
        // is by_table_stub's until linked.
        static constexpr u32 NOTE = 1u << 31;
        u32 offset{};
        u64 ea{};
        u32 physical{};
    };
    std::vector<link> links;
    // The direct tier's: where in its code (an instruction) every link slot not linked goes.
    u32 way_out{};
    std::unique_ptr<u64[]> link_words;
    // The code: in the code pool, behind a 16-byte header (the guest address, this record).
    u8 *code{};
    u32 code_bytes{};
    u8 *allocation{};
    u32 allocation_bytes{};
    // The P record the aperture holds: [cells][entry][P], as the CI's; just before its code, in the same line of the cache.
    struct alignas(16) p_record {
        const void *cells{};
        void *entry{};
        u64 p[2]{};
    } *rec{};
    void *P() { return &rec->p[0]; }
};
// Before each block's code: its address and itself (a debugger's header, 16 bytes), then its record. The block itself is
// OWNER_BEFORE_CODE bytes before the code.
inline constexpr size_t BEFORE_CODE = 16 + sizeof(native_block::p_record), OWNER_BEFORE_CODE = BEFORE_CODE - 8;
// The cells its record names (the CI's block at its address): the record is in the code pool.
void set_cells(native_block &b, const void *cells);
// Before a call into C from native code that goes on in the run state called_out gives (1: its own), and after it (ppc_ci.cpp).
void call_out();
u64 called_out(void *state, bool done);

// The block's words (its instructions in order), its address, mode and physical page offset;
// `io[i]` true where instruction i is a device's (native code stops before it). Returns null
// where not even the first instruction has an emitter.
std::unique_ptr<native_block> compile(const layout &L, const std::vector<u32> &words, const std::vector<bool> &io, u64 ea,
                                      u32 physical, bool sf, u32 *ends_at_op = nullptr, bool free_layout = false);
// A trace's native code (its first segment's address and page the block's); null as above.
std::unique_ptr<native_block> compile_trace(const layout &L, const trace &t, bool sf, u32 *ends_at_op = nullptr,
                                            bool free_layout = false);
// The MIR tier (X360_PPC_MIR_TIER.md): the same native block from MIR, or null where it declines
// (the direct tier's is used). XBOX360_JIT_MIR: 0 off, and unset on AArch64 (mode 0; elsewhere unset is "only"); 1, kept where it covers as
// much as the direct tier (mode 1); "only", CI + MIR alone (mode 2). compile_trace chooses.
std::unique_ptr<native_block> compile_trace_mir(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout);
int mir_tier_mode();
// The x86-64 tier (ppc_x64.cpp): the same native block from an emitter of its own, or null where it declines (another
// host, no x86-64-v3, a trace it cannot start). XBOX360_JIT_X64=0: off.
std::unique_ptr<native_block> compile_trace_x64(const layout &L, const trace &t, bool sf, u32 *ends_at_op, bool free_layout);
bool x64_tier();
void exit_window(bool begins); // XBOX360_JIT_X64_EXITS's counts: from here, or told since then
// What native code calls in C (ppc_mir.cpp): hostcall, and a pure VMX instruction's interpreter handler, each with the host
// rounding to nearest around it. trace_waits_only: a loop that only waits for another thread's store.
u64 native_run_host_call(core *c, u64 op, u64 cia, i64 *budget);
u64 native_run_handler(core *c, u64 op, u64 exec);
bool trace_waits_only(const trace &t);
// The MIR tier's prologue before its code (the budget's load, the guard's store): their sizes on this host.
u32 mir_prologue_budget_bytes();
u32 mir_prologue_guard_bytes(bool free_layout);
// The guard's store itself, the prologue's last instruction: its bytes from the code's start (x86-64).
u32 mir_prologue_guard_offset(bool free_layout);
// A native block's code into the pool behind its 16-byte header, its P record filled (the MIR
// tier's copy of MIR's code).
bool place_code(native_block &b, const void *code, size_t bytes);
// That header, and the record, written before code that is there already.
void put_before_code(native_block &b, u8 *mem);
// The code pool: false where none is available (the JIT then stays off).
bool code_pool_ready();
// Allocations of code memory reused, and native blocks freed.
void pool_counts(u64 &reused, u64 &freed);
// A chain's way out to the loop (a dispatch's exit slot, the MIR tier's exits): the unwind stub,
// so x30 need not be the loop's there (the MIR fork's calls into C go through a seam thunk by blr,
// which MIR keeps no frame for).
void *ret_stub();
// The run state's words (ci::run_state's entry_sp, entry_lr) the entry stub keeps the chain's
// entry sp and x30 in.
constexpr u32 RS_ENTRY_SP = 104, RS_ENTRY_LR = 112;
constexpr u32 RS_SPILLS = 24;
// A chain's entry (preserve-none, x20-x23 the handler's arguments, x24 the handler): sp and x30
// into x22's run state, then on to the handler. Null where no pool.
void *entry_stub();
// A copy of position-independent code in the pool for the life of the process, one per content
// (the MIR tier's seam thunks: MIR's own go with its context, which is remade). Null where no pool.
void *pool_keep(const void *code, size_t bytes);
// Where a guard fault resumes: sp and x30 from x22's run state (as the entry stub left them), then
// `ret`, so code with a frame or a call in progress (the MIR tier's) leaves as cleanly as code
// with neither.
void *unwind_stub();
// Native code can be patched in place (the pool writable as it is executable: EL1's).
bool can_link();
// Free running with the cycle tally, native code's lookups (the aperture's P) enter the entry 4
// bytes in, the count live in x15 (a direct block: past its reset; 2026-12-12). Any other entry
// a P holds is this stub of it: at +0 (the CI's own dispatch, the run loop) straight on to it; at
// +4 x15 added to the run state's count (at rs_count) first. Made once a target, in the code pool.
void *lookup_stub(void *target, u32 rs_count);
// Whether native lookups enter 4 bytes in (free running's layout with the cycle tally).
bool lookups_past_reset();
// A link slot of b made a branch to the target's native code (false where out of a branch's reach).
bool link(native_block &b, u32 offset, const native_block &target);
// Whoever enters a first compile by a link goes on into `to`, its trace; from its start, as the aperture leads there, so too, or
// (`leave`) out for the loop, to have the trace put into the aperture.
bool lead_on(native_block &from, const native_block &to, bool leave);
// And back to the dispatch, as it was built.
void unlink(native_block &b, u32 offset);
// The x86-64 tier's: on by the aperture's record for the pc in rax (null where that tier is not).
const void *by_table_stub();
// The AArch64 tier's mode change without leaving native code (ppc_jit.cpp; what ppc_x64.cpp's mode_stub is to the x86-64
// tier): entered by a branch with the new MSR in x9 and the PC in x10, every guest register in memory and the budget or
// count back in the run state. Null where the pool gave no memory.
void *a64_mode_stub(const layout &L);
extern u64 note_checks[7]; // (XBOX360_RETURN_NOTES=2's counts)
// The native block whose code holds host address pc, from a header search (the caller keeps the
// blocks; this only reads the header in front of a code start it knows).
inline native_block *owner_of_code(u8 *code) { return *reinterpret_cast<native_block **>(code - OWNER_BEFORE_CODE); }

// native_block::executions' and rounds' offsets in the record.
u32 executions_offset();
u32 rounds_offset();

// The census's keys for guest state (native_block::use_r, use_w): GPRs 0-31, VRs 32-159 (the NEON
// cache's keys 0-127), FPRs 160-191 (its keys 128-159), CR fields 192-199, LR 200, CTR 201, XER 202.
// The census's count of each of native code's calls into C as it runs (loop rounds included), a
// slot a call site, handed out as blocks compile; past the last, calls go uncounted.
constexpr u32 CALL_SITES = 1u << 17;
extern u64 call_site_counts[CALL_SITES];
extern std::atomic<u32> call_site_next;

namespace use_key {
constexpr u32 VR = 32, FPR = 160, CR = 192, LR = 200, CTR = 201, XER = 202, COUNT = 203;
}

// The site at a host pc in b, or null.
const site *site_at(native_block &b, u64 pc); // (under the engine's lock)
void first_sites(native_block &b);
// The x86-64 tier's traces: b.packed made into b.sites.
void unpack_sites(native_block &b);

} // namespace PPC::jit
