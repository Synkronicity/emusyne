#pragma once
// The PowerPC JIT (X360_PPC_JIT_DESIGN.md): a CI block's instructions as AArch64 code, entered and
// left exactly as a CI block is. Its P record's [P-8] is the code itself, called as the CI calls
// a handler (clang's preserve_none: x20 the CPU, x21 the cell, x22 the run state), and every exit
// to another block is the CI's own dispatch through the aperture. Native code covers the block's
// instructions from its start to the first it has no emitter for, and leaves there.
#include <cstddef>
#include <memory>
#include <vector>

#include "helpers/int.h"

namespace PPC {
struct core;
}

namespace PPC::jit {

// Where things live, filled in once from a real core and the CI's run state.
struct layout {
    u32 gpr{}, pc{}, lr{}, ctr{}, msr{}, crf{}, xer{}, shared{}, tb{}, fpr{}, fpscr{}, vr{};
    // The reservation, and the SPRs without side effects (0: none).
    u32 reserve_ea{}, reserve_value{}, reserved{};
    u32 dsisr{}, dar{}, dec{}, srr0{}, srr1{}, sprg{}, pvr{}, hsprg{}, hsrr0{}, hsrr1{};
    // Guard pages the host can arm: FP and VMX are emitted only then (a block's guard is G_FP,
    // G_VEC or G_FP_VEC by what it uses).
    bool guards{};
    u32 rs_budget{}, rs_aperture{}, rs_window{}, rs_exit{};
    u8 exit_budget{}, exit_pc64{}, exit_ee{}, exit_interp{};
    bool ready{};
};

// A memory access's record: its host instruction (an offset into the block's code), its guest
// instruction, and the guest registers held dirty in host registers there.
struct site {
    u32 code_offset{};
    u16 instruction{};
    u32 dirty{};
    // Each guest GPR's host register there (0xff: not held); it changes along a block as
    // registers are evicted.
    u8 host[32]{};
};

// The guard page a block's entry stores to (X360_PPC_JIT_DESIGN.md section 3).
enum guard : u8 { G_EVENT = 0, G_FP = 1, G_VEC = 2, G_FP_VEC = 3 };

struct native_block {
    native_block() = default;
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
    guard page{};
    std::vector<site> sites;
    // The code: in the code pool, behind a 16-byte header (the guest address, this record).
    u8 *code{};
    u32 code_bytes{};
    u8 *allocation{};
    u32 allocation_bytes{};
    // The P record the aperture holds: [cells][entry][P], as the CI's.
    struct alignas(16) p_record {
        const void *cells{};
        void *entry{};
        u64 p[2]{};
    } rec;
    void *P() { return &rec.p[0]; }
};

// The block's words (its instructions in order), its address, mode and physical page offset;
// `io[i]` true where instruction i is a device's (native code stops before it). Returns null
// where not even the first instruction has an emitter.
std::unique_ptr<native_block> compile(const layout &L, const std::vector<u32> &words, const std::vector<bool> &io, u64 ea,
                                      u32 physical, bool sf, u32 *ends_at_op = nullptr);
// The code pool: false where none is available (the JIT then stays off).
bool code_pool_ready();
// Allocations of code memory reused, and native blocks freed.
void pool_counts(u64 &reused, u64 &freed);
// A `ret` in the code pool: where a guard fault resumes (x30 is still the run loop's).
void *ret_stub();
// The native block whose code holds host address pc, from a header search (the caller keeps the
// blocks; this only reads the header in front of a code start it knows).
inline native_block *owner_of_code(u8 *code) { return *reinterpret_cast<native_block **>(code - 8); }

// The site at a host pc in b, or null.
const site *site_at(const native_block &b, u64 pc);

} // namespace PPC::jit
