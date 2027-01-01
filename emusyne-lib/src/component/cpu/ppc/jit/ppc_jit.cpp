#include <cstdio>
#include <atomic>
#include "ppc_jit.h"

#include <algorithm>
#include <bit>
#include <cstdlib>
#include <array>
#include <cstring>
#include <string>
#include <mutex>
#include <unordered_map>
#include <string_view>

#include "a64.h"
#include "helpers/jit_guards.h"
#include "helpers/report_unmodelled.h"
#include "component/cpu/ppc/ppc.h"
#include "helpers/mir_code_allocator.h"
#include "helpers/test_env.h"
#include "vendor/mir/mir-code-alloc.h"

// The PowerPC JIT's compiler: X360_PPC_JIT_DESIGN.md. The semantics are the cached interpreter's
// handlers' (ci/ppc_ci.cpp), instruction for instruction: the same names chosen the same way, the
// same results in the same order, so a run with native blocks is the CI's run exactly.
namespace PPC::jit {

#include "a64/diagnostics.inc" // the census's count for each call site; XBOX360_JIT_FCMP_CHECK: a native fcmpu against memory
namespace {
using namespace a64;

#include "a64/support.inc" // pinned registers and scratch, what lazy CR stays pending over, test switches, the GPR pool, instruction fields

#include "common/access_table.inc" // the integer loads and stores as a table: size, sign, byte order, form (access_of)

} // namespace

#include "a64/host_call.inc" // hostcall from native code: the machine's call, its cycles off the budget

#include "common/describe_access.inc" // describe_access: that table's row for an instruction, as every back end asks for it

#include "a64/mode_stub.inc" // far loads and stores; an interrupt's MSR; a mode change (sc, rfid, mtmsr) without leaving native code

namespace {
#include "a64/pure_vmx.inc" // the VMX instructions the interpreter's handler may run from native code
struct compiler {
#include "a64/fields.inc" // one compile's fields, what its passes found, a unit's guard, the census, a call into C

#include "a64/registers.inc" // guest GPRs in host registers: held, read, written, evicted, written back; a far load; constants

#include "a64/cr.inc" // a CR field from the host's flags; XER[CA] in C; lazy CR: a compare's NZCV kept until its byte is read; Rc=1
#include "a64/exits.inc" // the PC an exit leaves, mode changes, the budget out and in, the dispatch, link slots, exits put aside

#include "a64/memory.inc" // an access's effective address and window offset; its fault site
#include "a64/back_edge.inc" // a mid-block exit's refund; emit's results; a loop's back edge: registers, guard, the first segment's charge
#include "a64/devices.inc" // emit_io: a device's access, inline where its cell is specialized, else the machine's path by a call
#include "a64/vector_registers.inc" // the unit emitters declared; FPRs and VRs in v16-v27, flat VRs, VMX's round to nearest, CR1
};

#include "a64/integer.inc" // emit's test switches (NO_FLAGS, SKIP); compiler::emit: every instruction but FP's and VMX's

#include "a64/fp.inc" // compiler::emit_fp: scalar floating point

#include "a64/vmx.inc" // compiler::emit_vmx: VMX and VMX128

#include "a64/interpreter_call.inc" // a D3D pack or unpack, and a VMX instruction with no inline form, by the interpreter's own handler

#include "common/code_pool.inc" // the code pool: chunks from the host's code allocator, freed blocks' memory reused by size class
} // namespace

#include "common/stubs.inc" // code_pool_ready; AArch64's lookup stubs; fixed code in the pool; each host's return, entry and unwind stubs

#include "common/links.inc" // a block's record and code into the pool; a first block led on to its trace; links made and cut, by tier

#include "common/sites.inc" // a fault site read: a key's value and a CR field from the fault context's registers; the site at a host PC

#include "common/tiers.inc" // compile: one block as a trace; a loop's plan; a side tail's body; compile_trace: the choice between the tiers

#include "a64/compile.inc" // compile_trace_direct: a loop's dry pass, then the real one; compile_pass: the trace laid out and into the pool

#include "common/native_block.inc" // a native block's count offsets (the census); its memory back to the pool; the pool's counts

} // namespace PPC::jit
