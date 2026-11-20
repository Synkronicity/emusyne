# Pentium fault/recovery ROM

`pentium_faults.asm` is a standalone 64 KiB legacy BIOS for measuring exact architectural state
at an x86 fault boundary. It is intentionally independent of Jocasta internals: the same image can
run under another emulator or, with a suitable ROM carrier, a real Pentium.

The ROM enters flat 32-bit protected mode, installs paging and a page-fault handler, and executes
one deliberately faulting instruction per case across a present/not-present 4 KiB boundary. The
handler preserves all GPRs, records CR2, and skips the faulting instruction so the case can inspect
registers, flags, x87 state, and both sides of the operand. Results are written to COM1 and the
final status byte to POST port `0x190` (`ff` pass, `fe` fail).

Run it against Jocasta with:

```sh
tools/x86-fault-rom/run.sh [build-directory]
```

Version 2 currently has 28 gating cases plus 20 model-specific characterization probes. It covers indivisible straddling stores/RMWs (`MOV`, `XCHG`,
`CMPXCHG8B`, `MOVSD`), destination-before-port-read `INSB` ordering, REP per-iteration retirement,
two-access `POP m32`, `LEAVE`, and a TSS-backed
CPL3→CPL0 fault path for `PUSHAD`, partially written far `CALL`, and `ENTER`. `PUSHAD` and `ENTER`
are characterization probes because the 386-derived Jocasta behavior, Bochs Pentium model, and
QEMU Pentium model disagree. Jocasta keeps the faster QEMU results: PUSHAD faults during a
bottom-up frame write when the lowest-addressed slot is inaccessible, before reaching any higher
slot, while ENTER does not page-probe allocation-only local space.
Same-privilege interrupt, nested exception, `IRETD`, and `RETF` cases expose
partial frame writes/reads. The paging matrix checks successful read/write A/D effects and records
the disputed non-present/protection-fault A bits. Jocasta keeps Bochs' cheaper leave-clear result,
which avoids an implicit page-directory write on the fault path, while retaining the QEMU
disagreement as `OBS`. Descriptor cases cover successful Accessed-bit publication and a faulting
implicit locked Accessed write without selector/cache commit. Task-switch probes cover incoming and
outgoing fixed-TSS spans, Busy-descriptor write intent, and CALL backlink write intent. Jocasta
keeps QEMU's faster sequential fixed-image behavior: completed outgoing saves remain visible when
the first incoming state read faults, and an outgoing save stops at its first missing page. The old
register/TR/CR3 bank still handles both faults. Busy/backlink targets are retained under the old
CR3; their ordering remains recorded as `OBS`. The x87 matrix covers 32/64/80-bit float stores, 16/32/64-bit integer stores,
BCD, environment/save stores, float/integer/BCD loads (including a final-sign-byte fault), environment/restore loads, memory arithmetic,
and reserved memory/register encodings. It also gates the split-retiring `SGDT` boundary: Bochs
Pentium and 86Box agree that the limit word commits before the base-dword page fault. Zero-count
memory SHL/SHLD access intent remains `OBS`: Bochs/QEMU claim paging write intent, while Jocasta
keeps 86Box's faster read-only/no-page-access behavior pending further investigation. Besides destination bytes and TOP/status/CW, it compares
the register payload and FIP/FOP/FDP across every x87 fault. Restartable scalar loads and reserved
encodings remain gating. `FLDENV` and `FRSTOR` are also gating restartable loads: Intel's Pentium
split-operand exception is explicitly limited to operands being written. Split scalar stores and
environment/save stores remain `OBS` records because Bochs and QEMU disagree about the exact
split and pointer/state publication sequence.

The `INSB` gate queues the 8042 controller self-test response (`55h`), faults the destination page,
then verifies that the output-buffer-full bit and byte both remain. Jocasta, Bochs Pentium, and
QEMU Pentium agree, establishing that destination qualification precedes the irreversible port
read.

These remain seed cases rather than the completed Pentium audit. The next expansion should cover
interrupt/trap/call-gate frames at every remaining push seam, outer-level `IRET`/`RETF`, V86
frames, performance-guided resolution of the faulting A-bit and split-x87 probes, and
the successful outgoing-TSS/backlink/Busy write sequence.

For a new case:

1. Initialize both pages while present with `begin_case`.
2. Set `resume_eip`, call `guard`, and execute exactly one candidate instruction.
3. At the continuation call `unguard`, then inspect `fault_count`, `fault_cr2`, architectural
   registers/flags, and memory. Do not "improve" an expected result into instruction atomicity:
   encode the observed Pentium recovery point, including completed earlier micro-operations.
4. First run uncertain/model-specific cases in characterization form on independent emulators.
   If credible models disagree, benchmark the plausible Jocasta implementations, retain whichever
   is faster, and keep the disagreement recorded for later investigation. Emulator agreement is
   useful evidence, but it does not override that selection rule. Real-hardware evidence is
   welcome but optional.

The in-process C++ tests remain the fast development regression suite. This ROM is the portable,
guest-visible oracle for cases where comparing Jocasta's interpreter and JIT would only prove that
both tiers share the same semantic bug.
