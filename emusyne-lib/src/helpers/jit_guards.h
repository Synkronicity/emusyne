#pragma once
// A host thread's JIT guard pages (X360_PPC_JIT_DESIGN.md section 3), from the host that can
// write-protect them: at EL1, el1_host.h's four guard pages per vCPU, which only that vCPU arms.
// Where the host gives none, `attach` stays null and generated code needs no guard: the JIT then
// emits nothing that a guard would have to stop (no FP or VMX).
#include "helpers/host_memory/fault_contexts.h"
#include "helpers/int.h"

struct jit_guards {
    // A store to an armed page: the handler gets the fault address and the context, whose pc it
    // may move; true where it handled the fault.
    using handler = bool (*)(void *opaque, u64 address, host_memory::host_fault_context &context);
    // On the calling host thread (its own vCPU): its pages (up to twelve), each page-aligned, as
    // indices 0 to count - 1.
    bool (*attach)(void *const *pages, unsigned count, handler on_fault, void *opaque){};
    // The calling thread's own page `index`, write-protected or writable again.
    bool (*protect)(unsigned index){};
    void (*unprotect)(unsigned index){};
    // The event pages (G0 of each context): indices event_first .. event_first + event_count - 1 on
    // every thread that attached its pages. A host's kick handler arms them (free running: an
    // interrupt for a thread in native code), so its next block entry leaves for the loop.
    unsigned event_first{}, event_count{};
    // A machine's threads keep their own timers (each vCPU's virtual timer, for its decrementer):
    // the host's timer handler arms the event pages too, so a thread in native code takes it.
    bool timer_events{};
    // The host's code pool stays writable while executable (EL1's ordinary RW pool): native code
    // may be patched in place (hard links).
    bool code_writable{};
    // A kick without a guard page (the PowerPC JIT, 2026-12-05): the machine's handler, on the
    // kicked vCPU's own thread with it stopped, takes the chain's remaining budget (`live`: native
    // code's x15 where the vCPU stopped in native code, else the run state's), so the chain leaves
    // at its next charge; the host then sets x15 to 0 itself where `native`. Null: the kick arms
    // the event pages as before.
    void (*kick_budget)(u64 live, bool native){};
};
inline jit_guards g_jit_guards{};
