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
#include "helpers/test_env.h"
#include "helpers/window_segment.h"

namespace PPC::ci {
struct run_state;
}

namespace PPC::jit {

#if defined(__x86_64__)
namespace {
using namespace x64;

#include "x64/support.inc" // calls into C, the pinned registers, keys and constants, where guest state lies (state), exit counts

#include "x64/mode_stub.inc" // an interrupt's MSR; a mode change (sc, rfid, mtmsr) without leaving native code

} // namespace
#include "x64/return_notes.inc" // the return-note test's counts, the stub that goes on by the aperture, the exit counts' window
namespace {

#include "x64/workspace.inc" // what a compile works in and the next reuses: cold code, joins, use lists; fault sites as packed bytes

struct tier {
#include "x64/fields.inc" // one compile's fields: the trace, what earlier passes found, where it is

#include "x64/registers.inc" // which guest register lives in which host register; the MXCSR mode; CR fields as pending compares

#include "x64/exits.inc" // fault sites, cold code, write-back, the ways out (dispatch, links, returns), mode changes, calls into C

#include "x64/memory.inc" // addresses in the window, loads and stores, device accesses, the reservation

#include "x64/integer.inc" // integer arithmetic, CR logic, special registers, branches; emit: every instruction but FP's and VMX's

#include "x64/fp.inc" // scalar floating point

#include "x64/vmx.inc" // VMX and VMX128

#include "x64/flow.inc" // the trace laid out: segments, unit guards, charges, a loop's repeating round, regions, the prologue, run
};
} // namespace

#include "x64/compile.inc" // x64_tier, the report's tallies, fault sites made when asked for, compile_trace_x64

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
