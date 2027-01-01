#pragma once
// The PowerPC cached interpreter.
//
// A block is a page-bounded run of pre-decoded 16-byte cells, each a specialised handler and its
// operands. Every decision the instruction's bits fix is made when the block is built; a handler is
// straight-line work, then a tail call to the next cell. Blocks are found through the host memory
// layer's dispatch aperture: the slot for an effective address holds P, with the first cell at
// [P-16] and the CI's entry at [P-8].
//
// This first version runs the reference mode: one host thread, exact slices, its runs identical to
// the interpreter's. An instruction it has no handler for ends its block, and the interpreter runs
// it (core::run(1)), so every instruction runs from the start.
#include <cstdlib>
#include <csetjmp>
#include <map>
#include "helpers/patient_lock.h"
#include "helpers/test_env.h"
#include <mutex>
#include <atomic>
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>
#include <algorithm>

#include "component/cpu/ppc/ppc.h"
#include "component/cpu/ppc/jit/ppc_jit.h"
#include "component/cpu/ppc/jit/ppc_region.h"

#if defined(__clang__) && !defined(__apple_build_version__) && __clang_major__ >= 21
#define PPC_CI_CC [[clang::preserve_none]]
#define PPC_CI_THREADED 1
#else
#define PPC_CI_CC
#define PPC_CI_THREADED 0
#endif

namespace PPC::ci {

struct cell;
struct run_state;
struct machine;
// A handler: preserve-none, so its arguments are x20 (the CPU), x21 (the cell), x22 (the run state)
// and x23 (the context's aperture, pinned for the chain: the dispatch needs no load of it).
// A chain's registers: preserve-none hands a handler's four arguments in x20-x23, on x86-64 in r12-r15. There the cell comes first:
// r12 is the window's base once native code runs ([r12 + index] is without a displacement, [r13 + index] cannot be), and the CPU's r13
// (r12 as a base takes one more byte in every instruction). And the pointer is CPU_BIAS past the core: the GPRs from r3 on, LR, CR
// and XER are within a byte's displacement of it, most of what compiled code reads and writes. (One x86-64 host's threads waited
// for code almost half their time in Far Cry 3; this is a seventh of the bytes they run through.)
#if defined(__x86_64__)
inline constexpr i32 CPU_BIAS = 0x98;
struct cpu_at {
    u8 *biased;
    cpu_at(core *c) : biased(reinterpret_cast<u8 *>(c) + CPU_BIAS) {}
    operator core *() const { return reinterpret_cast<core *>(biased - CPU_BIAS); }
    core *operator->() const { return *this; }
    core &operator*() const { return *static_cast<core *>(*this); }
};
#define PPC_CI_ORDER(cpu, c, rs, ap) c, cpu, rs, ap
#else
using cpu_at = core *;
#define PPC_CI_ORDER(cpu, c, rs, ap) cpu, c, rs, ap
#endif
typedef void (*handler)(PPC_CI_ORDER(cpu_at cpu, const cell *c, run_state *rs, u8 *ap)) PPC_CI_CC;

// 16 bytes: the handler and 8 bytes of operands, a layout per form. Four to a 64-byte line.
struct alignas(16) cell {
    handler fn{};
    union payload {
        u64 raw;
        struct { u8 rd, ra, rb, crf; i32 imm; } r;            // register and immediate forms
        struct { u8 rs, ra, sh, rb; u32 mask; } m;            // rotates: the low word of the mask
        struct { u32 n, unused; } entry;                      // a block's first cell: its length
        struct { u32 next, refund; } exit;                    // an exit: where, and the cells not run
        struct { u32 target, next; } jump;                    // a branch's extension cell
        struct { u8 field, bit_shift, absolute, unused; u32 unused2; } bc; // a branch's CR bit; AA (a target with no key)
    } p{};
};
static_assert(sizeof(cell) == 16, "a cell is 16 bytes");

enum class exit_kind : u8 { none, miss, budget, interp, pc64, stale, hot, guard, ee, event, mode, yield };

struct run_state {
    i64 budget{};
    u8 *aperture{};
    u8 *window{};
    const u8 *ram{};
    const machine *m{};
    exit_kind exit{};
    u32 left_op{}; // the instruction a mode or ee exit of the CI's left for (its word), for the count by instruction
    const cell *at{};
    // Instructions run natively (the JIT's census only).
    u64 native{};
    // Free running's count of cycles emulated that the budget does not hold: native code's
    // instructions (x15, added here at its ways out) and every device access's cost (the time base
    // keeps to the wall clock; this is the tally's). Negative; engine::enter adds it to core::cycles.
    i64 count{};
    // Native code's calls into C by kind (the JIT's census only): a device's access, the time base,
    // the interpreter's handler, a host call.
    u64 calls[4]{};
    // sp and x30 at the chain's entry (jit::entry_stub's), restored where a guard fault resumes
    // (jit::unwind_stub): native code with a frame leaves cleanly.
    u64 entry_sp{}, entry_lr{};
    // Key folding is exact in this chain (machine::fold_keys, asked at its entry in real mode): for
    // data addresses (fold), for PCs (fold_pc). The FP/VEC-off states take fold alone (engine::enter).
    bool fold{}, fold_pc{};
    // The host thread's engine_thread_state, whose own this is.
    void *thread{};
    // The x86-64 JIT tier's scratch words (a lazy compare's operands whose registers were written since, MXCSR).
    u64 spill[jit::RS_SPILLS]{};
    // Where a fault at a window access leaves the chain for (no signal mask is saved).
#if defined(__APPLE__) || defined(_WIN32)
    jmp_buf jump{};
#else
    sigjmp_buf jump{};
#endif
};

// What the CI asks of the machine.
struct machine {
    void *opaque{};
    // ea's code page in RAM: its RAM offset. False where it is not RAM or does not translate.
    bool (*code_page)(void *opaque, core &c, u64 ea, u32 &physical){};
    const u8 *(*ram)(void *opaque){};
    // The thread's translation regime, and making its context current (returns its aperture).
    u64 (*key)(void *opaque, const core &c){};
    u8 *(*select)(void *opaque, u64 key){};
    // Publishing a block's P for ea (whose page is physical's). False where the layer refuses.
    bool (*publish)(void *opaque, u32 ea, u32 physical, void *p){};
    // The current context's data window (window + EA is the guest's byte).
    u8 *(*window)(void *opaque){};
    // Whether the engine is told, from here on, of every change to what c's code addresses reach (engine::mapping_gone,
    // mappings_gone), for code of this width: a trace then checks nothing where it runs on into another page. Null: no.
    bool (*follows_mappings)(void *opaque, const core &c, bool sf){};
    // ea's data page in RAM, for a read or a write the guest may make there without anything else
    // happening (a report, a device): its RAM offset.
    bool (*data_page)(void *opaque, core &c, u64 ea, bool write, u32 &physical){};
    // Where ea's translation itself refuses the access (a storage or segment interrupt): that interrupt taken at the
    // instruction at c.regs.pc, as the interpreter's run of it would raise it but without unwinding (a throw inside the VM
    // costs ~12 exits to the host); true if it was. False for anything else (RAM, a device, a page the GPU keeps): the
    // interpreter runs the instruction. Null: never.
    bool (*data_fault)(void *opaque, core &c, u64 ea, bool write){};
    // Whether the guest's translation refuses the access (nothing raised): XBOX360_FAULT_VERIFY's test.
    bool (*data_would_fault)(void *opaque, core &c, u64 ea, bool write){};
    // Whether what fold_keys says holds from here on, whatever a chain runs (the kernel up: real mode's mapping is made): PCs
    // fold in chains with FP or VEC off too. During the boot they do not (it hung at POST 69).
    bool (*keys_settled)(void *opaque){};
    // What native code needs to enter the current context's mode by itself (jit::mode_entry's moved, changes, changes_at,
    // context, record, last_use and mirrors), for `key`, just selected. Null or false: C enters it.
    bool (*mode_facts)(void *opaque, u64 key, jit::mode_entry &entry){};
    // ea is a device's (it translates, to something other than RAM): its access is demoted to an I/O
    // cell at once. A guest page fault (no translation, or a protection refusal) is not.
    bool (*device)(void *opaque, core &c, u64 ea, bool write){};
    // Maps a window page: linear's page to physical's.
    bool (*map)(void *opaque, u32 linear, u32 physical, bool write){};
    // Every aperture slot of the blocks built from a physical page back to the miss record.
    void (*invalidate_code)(void *opaque, u32 physical_page){};
    // A device's access, as the interpreter makes it, from a chain: false (nothing done) where the
    // translation faults, whose interrupt the interpreter then raises. These never throw.
    bool (*io_read)(void *opaque, core &c, u64 ea, u32 size, u64 &value){};
    bool (*io_write)(void *opaque, core &c, u64 ea, u32 size, u64 value){};
    // Free running, a device access the machine keeps a register of in host memory (jit::io_spec):
    // at effective address `ea`, as thread c translates it now; false for any other.
    bool (*native_io)(void *opaque, core &c, u64 ea, u32 size, bool store, jit::io_spec &s){};
    // Free running, code the machine wants charged (its idle loop, where a turn parks the thread):
    // left to the CI's cells, which charge the budget, as free running's native code does not, so
    // a chunk spinning there ends and its turn parks it. Null: none.
    bool (*charged)(void *opaque, u64 ea){};
    // Real mode: whether an address's bits 32-39 (a key the memory controller takes) can be dropped,
    // the address its low word's memory as the thread translates now (ppc_ci.cpp folds). Asked at a
    // chain's entry; an mtspr or a TLB write ends a chain. Null: never.
    bool (*fold_keys)(void *opaque, const core &c){};
    // The first block or trace made from a physical page since its code last changed (engine::invalidate_page):
    // the machine may rewrite the page's code first (its patches found by pattern, a title's fixes), before
    // a word of it is read. On the thread that has just fetched from the page. Null: none.
    void (*code_page_first)(void *opaque, u32 physical_page){};
};

inline bool tell_chains{}; // (a debugging aid: each chain's way out told)
struct block {
    // The P record: [cells][entry][P]. The CI never jumps to P; a JIT's code would live there.
    struct alignas(16) p_record {
        const cell *cells{};
        handler entry{};
        u64 p[2]{};
    } rec;
    u64 ea{};
    u32 physical{};
    u32 n{};
    bool sf{};
    std::vector<u32> words;
    std::unique_ptr<cell[]> cells;
    size_t cell_count{};
    // Each cell's instruction: its index in the block.
    std::vector<u16> cell_instruction;
    // Instruction i is a device's (its cell an I/O one): native code stops before it.
    std::vector<bool> io;
    // The JIT's input: the words above, then those after an instruction left to the interpreter.
    std::vector<u32> jit_words;
    std::vector<bool> jit_io;
    // Its native code (the JIT, X360_PPC_JIT_DESIGN.md), once compiled; tried once.
    std::unique_ptr<jit::native_block> native;
    std::vector<std::pair<u32, u32>> made_of; // check_code's
    u64 differed{};                           // its look that last found one changed
    bool native_tried{};
    // Its first run's code once its trace is `native`: threads and links may enter it still (jit::lead_on).
    std::unique_ptr<jit::native_block> led;
    i32 runs{};    // of its first run's code, the entries left until its trace is wanted (jit::trace::first)
    bool wanted{}; // it was
    // The exits of its own page's native code linked to its first run's: on to its trace, once it has one.
    std::vector<std::pair<jit::native_block *, u32>> linked;
    // Built in real mode in 64-bit mode: its branches and exits carry the entry PC's key (key
    // folding, ppc_ci.cpp folds). Native code: the x86-64 tier's alone (jit::trace::keyed).
    bool keyed{};
    // Its identity for an async compile's adoption (a block built later at the same key differs).
    u64 serial{};
    // The CI's links to this block (rule 7): link cells in other blocks of its page holding its P,
    // repointed to its native P when it gets native code.
    std::vector<cell *> links_in;
    void *P() { return &rec.p[0]; }
};

// What happens thousands of times a second on every host thread, counted by each for itself (engine_thread_state::hot) and
// added to the engine's now and then (engine::merge_hot): six threads writing one engine's counters traded their cache lines
// at every mode switch. u64s alone.
struct hot_counters {
    // Every chain that ended, by why (exit_kind): all the ways out of native code and the CI into C.
    u64 chains_ended[16]{};
    // What would have ended one and did not, the chain going on in place (engine::go_on), by the exit it would have been.
    u64 went_on[16]{};
    // Modes changed by native code alone (jit::mode_entry).
    u64 native_modes{};
    // XBOX360_EXIT_CENSUS=1: the host counter's ticks spent going on in place, and in the run loop between two chains.
    u64 go_on_ticks{}, between_ticks{};
    u64 misses{}, misses_stepped{}, budget_exits{}, interp_exits{}, pc64_exits{}, guard_exits{}, event_exits{}, yield_exits{},
        chain_instructions{}, interpreted{}, contexts{}, fp_off_entries{}, native_run{};
    // Native code's calls into C by kind (census): device, time base, interpreter, host call.
    u64 native_calls[4]{};
    // The same by thread (PIR), with each thread's exits to the interpreter and context switches.
    u64 calls_by_thread[8][4]{}, exits_by_thread[8]{}, switches_by_thread[8]{};
    u64 context_entries[4]{};
    // Chains entered with FPSCR[RN] other than nearest (the host's FPCR set to it).
    u64 rn_entries{};
    // Guard exits by what made the context off: MSR[FP] clear, FPSCR[RN] not nearest, FPSCR[NI],
    // MSR[VEC] clear, VSCR[NJ] clear.
    u64 guard_why[5]{};
    // Units' guards inside blocks whose unavailable interrupt the loop raised (AArch64).
    u64 unit_traps{};
    // Chains entered at a folded PC (key folding).
    u64 folded_entries{};
    // Kicks that armed a chain's pages (the vCPU stopped outside native code), and the time disarming took after (the
    // counter's ticks).
    u64 armed_kicks{}, disarm_ticks{};
    u64 runs{}, run_budget{}, runs_with_budget_left{};
    u64 unmerged{}; // runs since the last merge
};
struct counters : hot_counters {
    u64 blocks_built{}, cells_built{}, interp_cells{}, misses_found{}, misses_built{}, misses_unpublished{}, invalidated_blocks{}, window_maps{},
        slow_accesses{}, slow_outside{}, slow_refused{}, io_rebuilds{}, io_cells{}, native_blocks{},
        native_instructions_compiled{}, native_refused{}, regions{}, region_blocks{}, region_instructions{}, region_ways_in{}, region_from_start{}, region_had{}, region_looks{}, region_look_ns{}, region_look_most{}, trace_look_ns{}, native_window_maps{}, native_slow{}, native_faults_taken{}, native_queued{},
        native_stale{}, native_published{}, first_built{};
    // Rule 4's test: native faults sent the slow way on purpose.
    u64 forced_slow{};
    // Free running's events taken at a loop's back edge (the rest at a block's entry).
    u64 back_edge_events{};
    // Device cells specialized (jit::io_spec), and the times a translation change forgot them all.
    u64 io_specs_made{}, io_specs_forgotten{};
    // Side tails found by the trace builder (jit::side_tail).
    u64 side_tails{};
    // The blocks those forgettings invalidated, and the pages invalidated because a trace ran
    // through a page that changed (invalidate_page's cover).
    u64 io_specs_blocks{}, cover_pages{};
    // The pages whose blocks were dropped and those blocks, by why (gone).
    std::array<u64, 6> gone_pages{}, gone_blocks{};
    // Pages traces run on into whose mapping went or changed (mapping_gone), the pages of blocks invalidated for it, and those
    // found changed at a compile, no change told of.
    u64 mappings_gone{}, mapping_traces{}, mapping_pages{}, mappings_missed{};
    // Free running's kicks that moved native code to the exit context.
    u64 exit_context_kicks{}, handed_exits{};
    // What ended chains (the budget exits' causes): kick_budget's and leave_soon's calls.
    u64 kicks_called{}, leave_soon_called{}; // (racy counts: a report)
    u64 covered_waits{}, most_queued{}, hot_rearmed{};
    // Where native code stopped short, by the instruction's mnemonic (what to emit next).
    std::unordered_map<std::string, u64> native_ends;
    // Keyed blocks built (key folding).
    u64 keyed_blocks{};
    // Slow accesses by guest page (the first few hundred pages seen), to find what they are.
    std::unordered_map<u64, u64> slow_pages;
};

// A cached interpreter engine's state on each host thread: the translation context it last selected
// (its aperture and window), valid while the engine's epoch holds (invalidate_all moves it), and its
// run in progress.
struct engine;
struct engine_thread_state {
    // The engine all of this is for (its serial). A host thread outlives its machine (the GUI's
    // emulation thread runs the next game's): another engine's state is dropped whole when this
    // thread first runs a new one, else the old machine's freed aperture was taken (an unowned
    // fault at the second game's first chain, 2026-12-10).
    u64 for_engine{};
    u64 key{~0ull}, epoch{};
    u8 *aperture{}, *window{};
    run_state *active{};
    // The engine running on this thread (a CI link's first fill reaches it here).
    engine *self{};
    // A kick (engine::kick_budget) took the chain's remaining budget: given back when the chain
    // returns, and the run ends there.
    i64 forfeit{};
    bool kicked{};
    // Inside a chain (engine::enter's call): only then does a kick take the budget; outside one
    // it only marks the run to end at its next turn.
    bool in_chain{};
    // Free running's layout (the engine's free_layouts() for this run): native code keeps no budget,
    // and a kick arms the chain's context's pages (time to exit); armed: such a kick came, its
    // pages to be made writable again once the chain is out.
    bool free{}, armed{};
    // A kick moved the chain's native code to the exit context.
    bool exited{};
    // Native code is out on a call that takes from it the run state to go on in (jit::called_out): leave_soon asks by that, not by
    // the pages; asked: it did.
    bool handing{}, asked{};
    // The guest thread of the chain under way.
    core *running{};
    hot_counters hot;
    // Where a fault leaves the chain for (the jump buffer of the run state it was entered with), and the run state it is in now:
    // a chain that goes on in another mode moves to that mode's (engine::go_on).
    void *jump{};
    run_state *last{};
    u64 left_at{}; // when its last chain ended (the census's)
    u64 fpcr{}; // the host's floating-point control as the chain was entered
    u32 rounding{}; // the FPSCR[RN] the chain was entered with (the host in that mode)
    // The code the run loop last entered, and its pc (XBOX360_CI_WATCH's report).
    const void *entered_code{};
    u64 entered_pc{};
};

// The JIT's layout from a real core and run state, as engine::run takes it: every field's offset,
// the exits and helpers; ready where each field is within reach and the host gave a code pool. A
// test harness takes the same (emusyne-tests' ppc-jit-diff).
jit::layout make_layout(core &c, run_state &rs, bool guards, bool census, bool profile);
// The guest state native code held in the host's registers at a fault site, into the core.
void restore_site(core &c, const jit::site &at, const u64 *gprs, const u64 *simd);
// Whether native FP code may run for this core (MSR[FP] set, FPSCR[NI] clear) and native VMX code
// (MSR[VEC] set, VSCR[NJ] set): engine::enter's choice of context, a test harness's too.
bool fp_off(const core &c);
bool vec_off(const core &c);

struct engine {
    machine m{};
    bool verify{};
    // XBOX360_KEY_STATS=1 (debug): keyed blocks count entries under another key than their first
    // (key_entries, in key_blocks blocks): one block serves every key now; many such entries would
    // say a block per key could be wanted (were the key baked into code).
    bool key_stats{};
    counters stats{};
    // Host nanoseconds spent compiling, on any thread: blocks built and native code made (the
    // direct tier and MIR). A JIT is judged by a span's time less its compiles (the bench lines
    // beside XBOX360_STATE_HASH's hashes).
    std::atomic<u64> compile_ns{0};
    std::atomic<u64> build_ns{0}; // of it: blocks built as they are first run, on the thread that runs them (build, build_native)
    // The physical pages a block or a trace has been made from since their last invalidation (a bit each, 4 GB
    // of physical addresses): machine::code_page_first is asked at a page's first (note_built).
    std::unique_ptr<std::atomic<u64>[]> built_pages{new std::atomic<u64>[(1u << 20) / 64]{}};
    // The pages compile jobs read words of (a trace's other pages have no block built on them), a bit each.
    std::unique_ptr<std::atomic<u64>[]> traced_pages{new std::atomic<u64>[(1u << 20) / 64]{}};
    std::unique_ptr<std::atomic<u32>[]> run_into{new std::atomic<u32>[1u << 20]{}}; // (mapping_of)
    std::atomic<u32> run_into_count{};
    void note_traced(u32 page) {
        traced_pages[(page >> 6) & ((1u << 14) - 1)].fetch_or(1ull << (page & 63), std::memory_order_acq_rel);
        std::atomic_thread_fence(std::memory_order_seq_cst);
    }
    // Whether anything was built from, or is being compiled from, a page of RAM since it was last invalidated: an icbi of one
    // with nothing has nothing to do (a loader's flush of a buffer, a line at a time). Asked without the engine's lock, so
    // whoever reads a page's words for code marks it first, a full barrier between, as there is here between the stores and the
    // look: either this sees the mark, and drops what was read, or the reader sees the stores. (Traces marked the pages they
    // follow into after reading them: a page written and flushed in between left native code of its old words.)
    [[nodiscard]] bool holds_code(u32 page) const {
        std::atomic_thread_fence(std::memory_order_seq_cst);
        const u32 w = (page >> 6) & ((1u << 14) - 1);
        return (built_pages[w].load(std::memory_order_acquire) | traced_pages[w].load(std::memory_order_acquire)) >> (page & 63) & 1;
    }

    // Runs c for up to budget instructions, as core::run(budget) would; returns those run.
    u64 run(core &c, u64 budget);
    // The calling thread's chain leaves soon, as a kick makes it (its budget taken; free running,
    // every event page of the thread armed, so its next block entry or back edge leaves): for the
    // thread's turn to look at its state. From a host call in that chain (the machine's park, whose
    // sleep may have taken a ring meant for an interrupt).
    void leave_soon();
    // The blocks built from a physical page are gone (icbi, or RAM rewritten).
    // Why: an icbi, RAM rewritten otherwise, a page its traces ran through dropped (cover), device cells forgotten, a block built again
    // for a device, a mapping gone. Counted, and a bulk of pages dropped within a second said as it happens (note_gone).
    enum class gone : u8 { ICBI, WRITTEN, COVER, SPECS, REBUILD, MAPPING };
    // `word`: the one instruction of the page that changed, where that is known (the machine's own patches): of the traces from other
    // pages only those that hold it go. (Not for an icbi: the page is asked of once for all the lines written.)
    void invalidate_page(u32 physical_page, gone why = gone::WRITTEN, u32 word = ~0u);
    void invalidate_word(u32 physical) { invalidate_page(physical >> 12, gone::WRITTEN, physical & ~3u); }
    void note_gone(u32 physical_page, size_t dropped, gone why);
    void invalidate_all();
    void print_stats() const;
    // XBOX360_EXIT_CENSUS: where native code and the CI's chains leave for the interpreter.
    bool exit_census{};
    // XBOX360_GO_ON=0 (a test switch): no chain goes on in place; every mode change and interpreted instruction ends it. Off by
    // default on macOS (XBOX360_GO_ON=1: on), till why Skyrim stands still with it is found (ppc_ci.cpp in_place).
    static bool in_place();
    // Whether a keyed block (the hypervisor's real mode) at ea gets native code. XBOX360_JIT_KEYED (a test switch) = 0: none, the
    // CI's alone; lo-hi (hex): those starting there.
    static bool keyed_native(u64 ea);
    static void note_guarded();
    // A unit's unavailable interrupt raised in place (h_unit_off).
    static void note_unit_trap();
    // The mode the thread is in now, entered by C, noted for native code to enter by itself (jit::mode_entry).
    void note_mode(core &c, bool fold, bool fold_pc);
    void merge_hot();
    // A trace's guard before its first instruction of a unit that is off (jit::UNIT_GUARD): its registers put back, the pc at
    // that instruction, what the trace charged for it and after given back.
    void unit_guard(const u64 *gprs, const u64 *simd, u64 pc);
    static void chain_fpcr_back();
    [[nodiscard]] u32 census_word(core &c, u64 pc) const;
    static void note_exit(u64 pc, u32 word);
    static void note_mode_exit(u32 word);
    static void note_place(exit_kind kind, u64 pc, u64 from, bool in_place = false);
    void print_exit_census() const;
    // Each native block's code, its bytes and guest address, a line each.
    void dump_native_map(const char *path);
    // What an empty aperture slot holds: the miss record's P.
    static void *miss_p();
    // A chain that changed its mode (or stopped at what the loop would have done for it) going on at regs.pc without leaving
    // for the run loop: what the loop looks at between chains looked at here, the context the mode wants made current, and the
    // run state and aperture to dispatch with. p null: it leaves after all.
    struct onward {
        run_state *rs{};
        u8 *ap{};
        void *const *p{};
    };
    static onward go_on(core &c, run_state *rs, exit_kind was);
    static onward go_on_now(core &c, run_state *rs, exit_kind was);
    // One instruction by the interpreter, in the chain (h_interp).
    static void step_in_place(core &c, run_state *rs);
    // What an empty aperture slot needs (h_miss): the block built and published, or, the pc not in RAM or not translated, its
    // instruction run by the interpreter (its interrupt taken). False: the loop's, nothing done.
    static bool fill_in_place(core &c, run_state *rs);
    // The records native code dispatches to where it would leave with pc64 or ee.
    static void *go_pc64_p();
    static void *go_ee_p();
    static void *go_mode_p();
    // A P's entry for handler fn (ppc_ci.cpp).
    void *entry_of(void *fn);
    // A fault in the data window, from the host memory layer: linear and the direction (outside:
    // an address above 4 GB). Maps a RAM page and returns true, so the access retries; leaves the
    // chain at the instruction (it then runs in the interpreter) where the access is anything else;
    // false where the host pc is not a CI access site.
    bool demote(core &c, u32 at_physical, u32 word, u32 linear, bool write, bool outside);
    // `simd`: the fault context's SIMD registers (32 low halves, then 32 high halves), or null.
    bool window_fault(u32 linear, bool write, bool outside, const u64 *gprs, const u64 *simd, u64 pc);

    // Threaded mode (the machine's threads on host threads of their own): building, publishing and
    // invalidating blocks, and the window-fault lookup, take `lock`; running published blocks does
    // not. Blocks dropped meanwhile are kept until collect(), which the machine calls where no thread
    // is inside a block (its quantum barrier).
    bool shared{};
    void collect();
    // Free running, with no barrier: the blocks dropped so far, and the first n of them freed once
    // every thread has left the blocks it was in when they were counted.
    size_t dropped();
    void collect_first(size_t n);
    // For a thread that must not wait (the machine's timeline): the dropped blocks' count where the lock is free at once
    // (else 0: asked again at its next step), and collect_first(n) left to the compile thread, collect_asked the count
    // until it is done. The compile thread's own loop takes it (collect_waiting, collect_asked_now), not work_one: an idle
    // core's turn at the compiles (three host cores) must not spend those milliseconds, its guest threads taking no
    // interrupt meanwhile, nor stay awake for it.
    size_t dropped_soon();
    std::atomic<size_t> collect_asked{};
    [[nodiscard]] bool collect_waiting() const { return collect_asked.load(std::memory_order_acquire) != 0; }
    void collect_asked_now();

    // The JIT (XBOX360_JIT=1 for now). Async (the default): a block's entries are counted, and at
    // HOT it is queued; whoever has nothing better to do compiles (work_one), and the CPU threads
    // adopt the results at their loops. jit_sync: compiled as each block is built. jit_sync_hot
    // (XBOX360_JIT_SYNC=hot): the default's tiering and traces, each compile done at once on the
    // thread that queued it and adopted there, no workers: the code the default runs, made at a fixed
    // point (speed benches take compile time out of the run).
    bool jit{}, jit_sync{}, jit_sync_hot{};
    // XBOX360_JIT_CENSUS: native code counts what it runs (jit::layout::census).
    bool census{};
    // XBOX360_GUEST_PROFILE: core::profile_pc kept as blocks are entered (jit::layout::profile).
    bool profile{};
    // Traces (jit::trace): a hot block compiled along the branches it follows; off with
    // XBOX360_JIT_NO_TRACES (to bisect).
    bool traces{true};
    // The host pauses native code makes at a spin hint, or r31,r31,r31 (jit::layout::spin_pause): the machine's to set,
    // from what one takes on this host. 0: none.
    u32 spin_pause{};
    static constexpr u32 HOT = 8;
    // x86-64, free running: a block native from its first run, compiled alone as it is built, and its trace compiled after this
    // many entries. XBOX360_JIT_FIRST=n; 0: the CI's cells until HOT, as before 2026-12-26.
    static inline const i32 first_runs = [] {
        const char *v = test_env("XBOX360_JIT_FIRST");
        return !jit::x64_tier() ? 0 : v && *v ? static_cast<i32>(std::strtol(v, nullptr, 0)) : 300;
    }();
    // One queued compile, on the calling thread: false where the queue is empty.
    bool work_one();
    bool work_waiting() const { return queued.load(std::memory_order_relaxed) != 0; }
    u32 queue_length() const { return queued.load(std::memory_order_relaxed); }
    // A CI link's first fill (a static branch's target in its own page): the target's P into the
    // link cell, the cell noted on the target block. From a cell, on the chain's thread.
    static void link_fill(cell *link, void *const *p);
    // jit_guards::kick_budget: on the kicked thread, its vCPU stopped. Returns the run state whose
    // guard pages the host arms (free running's layout), else 0.
    static u64 kick_budget(u64 live, bool native, u64 x22);
    // Whether a thread running native code is asked to leave by its word alone (jit::word_kicks), no kick sent.
    bool asks_by_word() const { return jit::word_kicks && jit && free_layouts(); }
    // Free running, code the machine wants left to the CI's charging cells (machine::charged).
    bool charged(u64 ea) const { return free_running && m.charged && m.charged(m.opaque, ea); }
    // A stall watch's question (jit_guards::describe): the native block at pc, the thread's state.
    static void describe(u64 pc);
    // A translation changed: where it can reach a specialized device cell's address (a TLB entry's
    // range within its segment covering one's offset, that one's segment, or a wider change), their
    // pages are dropped at the loop's next look. Called under the machine's lock: the addresses are
    // read from spec_eas, without the engine's.
    void io_specs_stale(const mapping_change &change) {
        const u32 n = spec_ea_count.load(std::memory_order_acquire);
        bool hit = n > spec_eas.size() || (change.kind != mapping_change::tlb_entry && change.kind != mapping_change::segment);
        for (u32 i = 0; !hit && i < n; ++i) {
            const u64 ea = spec_eas[i].load(std::memory_order_relaxed);
            if (change.kind == mapping_change::segment) hit = ((ea >> 28) & 0xfffffffffull) == change.begin;
            else hit = (ea & 0x0fffffffull) >= change.begin && (ea & 0x0fffffffull) < change.end;
        }
        if (hit) specs_stale.store(true, std::memory_order_release);
    }
    // Linear pages that traces run on into without a check (machine::follows_mappings): the physical page (and 1) they were read
    // from, 0 none. The machine tells of each such page whose mapping goes or changes; read without the engine's lock.
    static constexpr u32 LINEAR_CODE_PAGES = 1u << 20;
    u32 mapping_of(u32 page) const { return run_into[page].load(std::memory_order_acquire); }
    // Every thread's notes of calls forgotten: native code goes, or no longer stands for its address.
    void forget_returns();
    void mapping_gone(u32 first, u32 count);
    void mappings_gone();
    // The tables blocks are found by, at the size of a large game's from the start. One that grows is made again with every
    // entry of it put in anew, by the thread that builds the block over its limit and with the engine's lock held: 2.5 ms at
    // 100,000 blocks (Hydro Thunder's menu), in which that thread looks at no timer and no other one can build.
    void make_room() {
        blocks.reserve(1u << 20);
        by_page.reserve(1u << 15), page_generation.reserve(1u << 15), trace_cover.reserve(1u << 15), runs_into.reserve(1u << 15), far_exits.reserve(1u << 15);
    }
    struct {
        u64 from{};
        u32 pages{}, first{}, told{};
        std::array<u32, 6> by{};
    } bulk; // note_gone's second
    // A change the machine found reaches a specialized cell's page (its own, finer test).
    void io_specs_hit() { specs_stale.store(true, std::memory_order_release); }
    // The specialized cells' effective addresses' pages (up to 64; past that, every change counts).
    std::array<std::atomic<u64>, 64> spec_eas{};
    std::atomic<u32> spec_ea_count{};
    // The calling thread's state (the guard handler's and the kick's, outside the engine).
    static engine_thread_state &thread_state() { return tls; }
    // A back edge's guard (free running's layout) took an event: the registers its loop held back
    // to the core from the faulting context, the guest at the loop's start.
    void back_edge_event(const u64 *gprs, const u64 *simd, u64 pc);
    // Native code built now takes free running's entry layout (the engine shared between threads;
    // XBOX360_JIT_EXACT_LAYOUT=1: never).
    bool free_layouts() const {
        static const bool exact = test_env("XBOX360_JIT_EXACT_LAYOUT") != nullptr;
        return free_running && !exact;
    }
    // Set by the machine while its threads free run (real time: counts need not be exact); not by
    // the fixed clock's threaded mode, which shares the engine too.
    bool free_running{};
    u64 ci_links{};
    // Asked of the machine when a job is queued: wake a thread that could take it.
    void (*wake_worker)(void *opaque){};
    void *wake_opaque{};

  private:
    patient_lock<std::recursive_mutex> lock;
    static inline thread_local engine_thread_state tls{};
    std::atomic<u64> epoch{1};
    // This engine's number among every engine made (never 0): a host thread's state for another
    // engine (engine_thread_state::for_engine, the guard pages' VM) is dropped when it first runs this one.
    const u64 engine_serial{engine_made()};
    static u64 engine_made() {
        static std::atomic<u64> made{0};
        return made.fetch_add(1, std::memory_order_relaxed) + 1;
    }
    std::unordered_map<u64, std::unique_ptr<block>> blocks;
    std::unordered_map<u32, std::vector<block *>> by_page;
    std::vector<std::unique_ptr<block>> graveyard;
    std::map<uintptr_t, block *> by_cells;
    // Instructions (by physical address) whose window access keeps taking the slow path, a device
    // or an address the window cannot hold: built as interpreter exits, not faults. Their slow
    // accesses so far, and the page whose blocks are to be rebuilt.
    std::unordered_set<u32> io_instructions;
    // The pages that hold any (never fewer): nearly none do, and every instruction built or traced asks.
    std::array<u64, 2048> io_pages{};
    [[nodiscard]] bool io_page(u32 physical) const { return physical >= 1u << 29 || (io_pages[physical >> 18] >> (physical >> 12 & 63) & 1); }
    void note_io_instruction(u32 physical) {
        io_instructions.insert(physical);
        if (physical < 1u << 29) io_pages[physical >> 18] |= 1ull << (physical >> 12 & 63);
    }
    // build()'s lists: cells, instructions, each cell's instruction, where its I/O cells are, h_exec's cells and their
    // instructions' places, which instructions are a device's.
    struct {
        std::vector<cell> cells;
        std::vector<u32> words;
        std::vector<u16> cell_instruction;
        std::vector<size_t> io_extensions;
        std::vector<std::pair<size_t, u32>> charged_back;
        std::vector<bool> io_flags;
    } building;
    // Device cells to specialize (jit::io_spec, free running), by the instruction's physical address:
    // the effective address, size and direction it was demoted at (kept), the spec resolved each
    // time a trace is built, on the building thread (machine::native_io). The pages blocks with specs
    // were built from: invalidated at any translation change (io_specs_stale, from the machine), at
    // the loop's next look, so their rebuilds resolve them again.
    struct io_site {
        u64 ea;
        u32 size;
        bool store;
    };
    std::unordered_map<u32, io_site> io_sites;
    std::unordered_set<u32> spec_pages;
    std::atomic<bool> specs_stale{};
    void note_io_spec(core &c, u32 at_physical, u32 op, bool sf);
    void forget_io_specs();
    std::unordered_map<u32, u32> slow_counts;
    u32 rebuild_page{~0u};
    void note_built(u32 page);
    block *build(core &c, u64 ea, u32 physical, bool sf);
    block *build_native(core &c, u64 ea, u32 physical, bool sf);
    block *build_best(core &c, u64 ea, u32 physical, bool sf) {
        block *const b = first_runs ? build_native(c, ea, physical, sf) : nullptr;
        return b ? b : build(c, ea, physical, sf);
    }
    jit::trace first_trace; // build_native's, kept from one block to the next
    // The native code for b, compiled if not yet tried (under the lock); its P or b's.
    void *best_p(block *b);
    jit::layout jit_layout{};
    std::map<uintptr_t, jit::native_block *> by_code;
    std::atomic<u64> natives_gone{1}; // moved before any native code is freed (unit_guard's cache)
    std::array<std::atomic<core *>, 8> noting{}; // the threads whose notes of calls may name native code (core::notes)
    u64 next_serial{1};
    struct compile_job {
        u64 serial{}, store_key{}, ea{};
        u32 physical{};
        bool sf{};
        // Free running's entry layout (the engine shared when it was queued).
        bool free_layout{};
        std::vector<u32> words;
        std::vector<bool> io;
        // A trace instead, and the other pages it reads with their generations then.
        bool traced{};
        jit::trace t;
        jit::region::found region; // the function's code around it, where a region may come of it (sooner than the trace)
        std::vector<std::pair<u64, u32>> region_exits; // (its jit::trace::far_exits)
        u64 enter{~0ull}; // the place in it that got hot, where that is not its start
        std::vector<std::pair<u32, u64>> pages;
        // And the linear pages it runs on into, each with the physical page (and 1) it was read from (jit::trace::mappings_followed).
        std::vector<std::pair<u32, u32>> mappings;
        std::vector<std::pair<u32, u32>> made_of; // XBOX360_JIT_CODE_CHECK's: every word it reads, by its physical address
        u32 row{~0u};                             // (jobs_told's)
    };
    struct compile_done {
        u64 serial{}, store_key{};
        std::unique_ptr<jit::native_block> nb;
        u32 ended_at{};
        std::vector<std::pair<u32, u64>> pages;
        std::vector<std::pair<u32, u32>> mappings;
        std::vector<std::pair<u32, u32>> made_of;
        u32 row{~0u};
        u32 region_blocks{}, region_instructions{}; // (0: not one)
    };
    // XBOX360_JIT_JOBS=path (a test's): each trace's way from hot to native, in ns of the steady clock: asked for (and what of it the
    // guest's thread spent on reading it), begun, made, attached, published; the entries its block had in the CI meanwhile; the jobs
    // before it. Written where the native map is.
    struct job_row {
        u64 ea{}, asked{}, read{}, begun{}, made{}, attached{}, published{};
        u32 instructions{}, entries{}, before{};
    };
    static bool jobs_told() {
        static const bool on = test_env("XBOX360_JIT_JOBS") != nullptr;
        return on;
    }
    std::vector<job_row> job_rows; // (jobs_lock's)
    std::unordered_map<u64, u32> job_row_of;
    void write_jobs();
    // The path a hot block's trace takes (jit::trace), read from RAM through c's translation.
    jit::trace build_trace(core &c, const block &b);
    // The code a region may be made of, by the engine's blocks and the guest's translation; and the region of it, asking neither.
    jit::region::found look_region(core &c, const block &b, u64 enter = ~0ull);
    static jit::trace make_region(const jit::region::found &f, const jit::trace &t, u32 *left_out = nullptr);
    // Where a bl goes: functions' starts, a bit an instruction by its page. A page written over loses its marks: other code may be there.
    struct starts {
        std::unordered_map<u32, std::array<u64, 16>> pages;
        void insert(u32 ea) { pages[ea >> 12][ea >> 8 & 15] |= 1ull << (ea >> 2 & 63); }
        bool contains(u32 ea) const {
            const auto at = pages.find(ea >> 12);
            return at != pages.end() && at->second[ea >> 8 & 15] >> (ea >> 2 & 63) & 1;
        }
    } called;
    // Where the regions' blocks begin, in RAM, each with the region's own block (its key): asked whether a place is in one still.
    std::unordered_map<u32, u64> region_places;
    bool in_region(u32 physical) const {
        const auto at = region_places.find(physical);
        if (at == region_places.end()) return false;
        const auto b = blocks.find(at->second);
        return b != blocks.end() && b->second->native && b->second->native->region &&
               std::ranges::any_of(b->second->native->segments, [&](const auto &g) { return g.physical == physical && g.n; });
    }
    std::atomic<u64> regions_refused{};
    std::atomic<u64> regions_past{}, regions_cut{}, regions_left_out{}; // those without the place that got hot; those cut by their limits, the blocks left out
    // The constant addresses a trace leaves to: the sides of its branches it does not follow (sorted, each once).
    static std::vector<u64> static_exits(const jit::trace &t, bool sf);
    // Each page's invalidations so far (a trace compiled from a page since changed is dropped),
    // and the blocks whose traces run through a page other than their own (by store key).
    std::unordered_map<u32, u64> page_generation;
    // (Each once: a page whose own code never changes keeps its list while its blocks come and go.)
    std::unordered_map<u32, std::unordered_set<u64>> trace_cover;
    // XBOX360_JIT_CODE_CHECK=1 (a test's): once a second every native block's words against RAM. Those that differ at two looks
    // running are old code that nothing dropped (at one: a store whose icbi is still to come). Said, and counted for the end.
    void check_code();
    u64 code_checked_at{}, code_looks{}, code_words{}, code_old{}, code_planned{};
    // By linear page, those whose traces run on into it, for a change of the MMU's (mapping_gone).
    std::unordered_map<u32, std::unordered_set<u64>> runs_into;
    // The instructions a queued compile's trace holds (physical address -> its job's store key), until it is adopted: a
    // block there that gets hot (a fragment: the CI stopped at an instruction it has no cell for) waits for that trace
    // rather than queueing another of the same code (XBOX360_JIT_FRAGMENTS=1: queued as before).
    std::unordered_map<u32, u64> pending_cover;
    std::unordered_map<u64, std::vector<u32>> pending_cover_of;
    std::mutex jobs_lock;
    std::vector<compile_job> jobs;
    std::vector<compile_done> done;
    std::atomic<u32> queued{0};
    std::atomic<bool> any_done{false};
    // `around`: the region's code, already looked at (of a function got hot past its start); `region`: whether one may be made.
    void enqueue(core &c, block *b, u64 store_key, jit::region::found around = {}, bool region = true, u64 enter = ~0ull);
    // Where the function that holds `ea` starts, as far as that shows in the code before it; `ea` where it does not.
    u64 function_start(core &c, u64 ea);
    void rearm_hot(core &c);
    void adopt();
    void note_compiled(block *b, std::unique_ptr<jit::native_block> nb, u32 ended_at);
    // Hard links (rule 6): a native block's slots linked to their targets' native code where it
    // exists, else waiting for it (by the target's store key); and the slots waiting for b, linked.
    // By the target's page (a page's go with it at once), then its store key.
    std::unordered_map<u32, std::unordered_map<u64, std::vector<std::pair<jit::native_block *, u32>>>> pending_links;
    void link_native(block *b);
  public:
    u64 links_made{};
    // The exits into other pages (jit::trace::far_exits): by the target's page and block, linked while it has native code there and
    // back to the dispatch when that goes (invalidate_page); each until the block it leaves goes itself.
    struct far_exit {
        jit::native_block *from{};
        u32 offset{};
    };
    std::unordered_map<u32, std::unordered_map<u64, std::vector<far_exit>>> far_exits;
    u64 far_links_made{}, far_links_cut{};
    void drop_far_exits(jit::native_block &nb);
    // The guest instruction native code at `native_pc` runs (a site's: a memory access's), or false
    // where it is no native block's (the interpreter's own code, say) or the engine's lock is held
    // elsewhere (tried, not waited for: a hardware watchpoint's handler asks, wherever it stopped).
    bool guest_pc_at(u64 native_pc, u64 &guest_pc);
  private:
    bool native_fault(u32 linear, bool write, bool outside, const u64 *gprs, const u64 *simd, u64 pc);
    // A chain entered with x22 the run-state context the core's state wants (section 3).
    void enter(core &c, run_state &home, handler h, const cell *cells);
    // A block run once as the CI's (a guard stopped its native code).
    void run_ci_once(core &c, run_state &rs, block *b);
    u64 step(core &c, run_state &rs);
    void finish_slice(core &c, run_state &rs);
};

} // namespace PPC::ci
