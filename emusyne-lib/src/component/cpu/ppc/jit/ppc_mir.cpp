// The PowerPC JIT's MIR tier (X360_PPC_MIR_TIER.md, the notes): a trace through MIR, made into the
// same native_block the direct emitter makes (ppc_jit.cpp compile_pass), so the engine enters,
// leaves, faults and frees it the same way. Its first cut covers the integer instructions (ALU,
// compares, rotates and shifts, the CR's logic, LR/CTR/XER moves), loads and stores, and branches,
// as the direct tier does them; native code ends before anything else, as the direct tier's does
// where it has no emitter.
//
// The contracts it keeps (X360_PPC_JIT_DESIGN.md):
// - A preserve-none JRET function on the pinned registers, as MIR globals: x20 the CPU, x21 the
//   window (the CI's cell on entry), x22 the run state, x23 the aperture (kept for the CI's handlers),
//   and on the fixed clock x15 the budget. x30, the loop's return, is one MIR cannot tie: MIR keeps
//   it in its frame where the body calls, and every exit to the loop JRETs (MIR's epilogue first)
//   to the shared `ret` stub (ret_stub()).
// - Its one guard store at the entry, in a prologue before MIR's code (a fixed place), the guard
//   fault's handler resuming at the unwind stub as for the direct tier's code; free running, a
//   loop's back edge stores 8 bytes into the page (a MIR_FAULT_STORE), with its site.
// - A fault site per access: a MIR_USE code marker naming the guest registers dirty there, whose
//   final locations (host registers, or constants) the marker callback reports; the access carries
//   the marker too, for its host offset. MIR_USE_ASYNC_MEMORY before it keeps every store to the
//   machine's state done before the access (DSE and GVN stop there).
// - A stack frame is MIR's to make (spills, callee-saved registers): a guard fault resumes at the
//   unwind stub, which takes sp and x30 back to the chain's entry's (jit::entry_stub kept them in
//   the run state); a fault at an access leaves by longjmp. A site's register in a frame slot is
//   declined (its recipe reads host registers and constants only).
// - Guest GPRs are MIR variables: each offered from memory at the entry (MIR drops the loads it
//   does not need), written back at every exit where dirty. CR, XER, LR and CTR live in memory as
//   in the direct tier; a bc on a field the trace compared branches on the compare's own operands.
//
// The semantics are the interpreter's (ppc_ops.cpp), instruction for instruction, as the direct
// tier's are.
#include "ppc_jit.h"
#include "a64.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <bit>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <mutex>
#include <unordered_map>
#include <string>
#include <string_view>
#include <vector>

#include "component/cpu/ppc/ci/ppc_ci.h"
#include "component/cpu/ppc/ppc.h"
#include "helpers/jit_guards.h"
#include "helpers/report_unmodelled.h"
#include "helpers/mir_code_allocator.h"
#include "helpers/test_env.h"
#include "vendor/mir/mir.h"
#include "vendor/mir/mir-gen.h"

namespace PPC::jit {

#include "mir/host.inc" // by host: the pinned registers, prologue sizes, FMA and VMX lowering checks; mir_tier_mode

namespace {

#include "mir/context.inc" // MIR's errors, each compiling thread's MIR context, instruction fields, a fault site's markers

#include "mir/front.inc" // struct front, one compile: MIR building, guest state in MIR variables, exits, the CR, fault sites

#include "mir/memory.inc" // device accesses, the reservation, loads and stores

#include "mir/loops.inc" // a loop's back edge, spin hints, the hand-over to a sibling thread, waits_only

#include "mir/branch.inc" // branches

#include "mir/calls.inc" // what native code calls in C: hostcall, a VMX instruction's interpreter handler; refused_by_name

#include "mir/integer.inc" // front::emit: every instruction but FP's and VMX's

#include "mir/fp.inc" // scalar floating point

#include "mir/vmx.inc" // VMX and VMX128

#include "mir/tallies.inc" // what was made and declined, for the report; plain_body: code that can be copied into the pool

} // namespace

#include "mir/compile.inc" // compile_trace_mir: its test switches, the two passes, MIR's code made a native block

u64 native_run_host_call(core *c, u64 op, u64 cia, i64 *budget) { return host_call_from_mir(c, op, cia, budget); }
u64 native_run_handler(core *c, u64 op, u64 exec) { return interpret_from_mir(c, op, exec); }
bool trace_waits_only(const trace &t) { return waits_only(t); }

} // namespace PPC::jit
