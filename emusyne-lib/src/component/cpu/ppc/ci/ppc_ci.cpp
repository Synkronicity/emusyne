#include "helpers/emu_rdtsc.h"
#include "ppc_ci.h"
#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "ppc_ci_fault.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "helpers/window_segment.h"
#include "helpers/jit_guards.h"

#if defined(__APPLE__)
#define PPC_CI_SETJMP(buffer) _setjmp(buffer)
#define PPC_CI_LONGJMP(buffer) _longjmp(buffer, 1)
#elif defined(_WIN32)
// Windows keeps no signal mask: setjmp's jump is sigsetjmp(buffer, 0)'s.
#define PPC_CI_SETJMP(buffer) setjmp(buffer)
#define PPC_CI_LONGJMP(buffer) longjmp(buffer, 1)
#else
#define PPC_CI_SETJMP(buffer) sigsetjmp(buffer, 0)
#define PPC_CI_LONGJMP(buffer) siglongjmp(buffer, 1)
#endif

#include <algorithm>
#include <limits>
#include <atomic>
#include <chrono>
#include <array>
#include <unordered_map>
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string_view>

#if !PPC_CI_THREADED && !defined(EMUSYNE_ALLOW_SLOW_COMPILER)
#error "the PowerPC cached interpreter needs upstream Clang 21 or later (preserve_none, musttail), as the SH4's does"
#endif

namespace PPC::ci {
namespace {

#include "interp/dispatch.inc" // the handlers' arguments and tail calls; key folding; the dispatch through the aperture and a link cell

#include "interp/helpers.inc" // a GPR, extensions, a compare's bits, Rc=1's CR0, XER[CA], a word's rotate

#include "interp/entry_exits.inc" // a block's entry (its charge, the count to HOT, keys, the verify build) and the ways out of a chain

#include "interp/integer.inc" // integer arithmetic and logic, rotates, compares

#include "interp/memory.inc" // loads and stores through the data window: forms, the effective address, byte order; dcbz

#include "interp/devices.inc" // a device's access from a chain: the machine's path, the host at round to nearest, its cost in the tally

#include "engine/native_io.inc" // what native code calls for the live time base and for a device's access

#include "interp/system.inc" // SPRs, CR logic, the TLB's registers; MSR changes, FP and VMX by the interpreter's function; sync

#include "interp/branch.inc" // branches, a block's last instruction, through link cells; hostcall

#include "interp/records.inc" // what an empty slot holds (the miss record); where native code stopped at a guard goes; the go-on records

#include "interp/pick.inc" // instruction fields; a handler by form, size and mode (pick_*); the loads and stores as a table; io_capable

#include "interp/specialise.inc" // specialise: an instruction's cell, handler and operands; interp_cell: the interpreter's for the rest

#include "engine/compile_timer.inc" // a word of guest code; a compile's host time, by the processor's counter

} // namespace

#include "interp/build.inc" // the fixed records; a handler's lookup stub; watch switches; engine::build: a block's cells from guest code

#include "engine/step.inc" // a block that does not fit the slice; engine::step: instructions by the interpreter; XBOX360_FAULT_VERIFY

#include "engine/host.inc" // guards_attached; FP's and VMX's fast paths off; the host's counter; its FP control in FPSCR[RN]'s rounding

#include "engine/contexts.inc" // a host thread's run-state contexts and guard pages; on_guard: a store to an armed page

#include "engine/enter.inc" // engine::enter: a chain entered from the run loop, in the context the core's state wants

#include "engine/go_on.inc" // chains going on in place: an instruction stepped or a block built inside a chain, a mode's entry noted, go_on

#include "engine/links.inc" // a compile's result attached to its block and linked; a cached-interpreter link cell filled at first dispatch

#include "engine/kicks.inc" // a thread asked to leave: the exit context, kick_budget, leave_soon, calls from native code, disarm; describe

#include "engine/io_specs.inc" // device accesses specialized: a demoted cell's site kept; all forgotten when a translation changes

#include "engine/sites.inc" // a native site's dirty registers restored from a fault context; a back edge's guard event; a unit's guard

#include "engine/native_blocks.inc" // a block native from its first run; native links made and dropped; a hot block re-armed; best_p

#include "engine/traces.inc" // a trace's static exits; build_trace: a hot block's trace, its branches followed

#include "engine/regions.inc" // regions: their limits, a function's start, the region round a block, its trace

#include "engine/compile_queue.inc" // XBOX360_JIT_CODE_CHECK; a hot block's compile queued, made by a worker, adopted; the jobs' times

#include "engine/layout.inc" // make_layout: the JIT's layout from a real core and run state: offsets, exits, helpers

#include "engine/run.inc" // engine::run: the run loop: a block looked up, built or entered, each exit taken up

#include "engine/invalidate.inc" // code going: a written page's blocks, a mapping's, all; dropped blocks collected

#include "engine/faults.inc" // an instruction demoted to a device cell; a fault in the window from a cell and at a native site; guest_pc_at

#include "engine/exit_census.inc" // the exit census: exits by address and instruction, mode exits, chains' ends; the native map's dump

#include "engine/report.inc" // print_stats: the run's report

} // namespace PPC::ci

void PPC::jit::call_out() { PPC::ci::call_out(); }
u64 PPC::jit::called_out(void *state, bool done) { return PPC::ci::called_out(state, done); }
