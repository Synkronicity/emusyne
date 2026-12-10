# x86 source map

`x86_core.inc` holds the architectural/CI definitions; each supported CPU instantiates them in its
own TU (`x86_8086.cpp`, `x86_286.cpp`, `x86_386.cpp`, `x86_486.cpp`, `x86_p5.cpp`, `x86_p2.cpp`,
`x86_p3.cpp`), and `x86.cpp` keeps the single-definition pieces (build information, the CI fault
map). The native TUs own native
compilation and execution: `x86_native.cpp`, `x86_native_p5.cpp`,
`x86_native_p2.cpp`, `x86_native_p3.cpp` and `native/para/x86_para.cpp`. All of
them use the same `core<V>`, decoded owners, instruction semantics,
CFG/checkpoints and exact invalidation contracts.

Updated after merging `x86-ci-gains` (`c3c2820e`) into `pc-lle` at `c95b0bda`.
The complete organization and switch audit is on the `notes_recipes` branch at
`design-docs/core-audit-20260922/X86_ORGANIZATION_SWITCHES.md`, beside its reviewed
environment defaults and machine-readable source inventory. Regenerate the raw
CPU inventory with `python3 tools/audits/core_switch_inventory.py --scope x86`.

## Responsibility map

| Responsibility | Owner |
| --- | --- |
| Architectural registers, generation traits, host policy | `registers.h`, `x86_traits.h`, `x86_backend_policy.h`; live core state/API in `x86.h` |
| Host ABI and board callbacks | `x86_host_abi.h`: build identity, census and checkpoint constants, policy and profile snapshots, the 0F FF hypercall ABI, `X86_PRESERVE_NONE` and the fault-jump macros. `x86_bus.h`: the callbacks a board installs (memory and port I/O, interrupt acknowledge, host-MMU notifications, the host dispatch aperture and its validation records, FERR#). `x86.h` includes both ahead of `core<V>` |
| Decode and shared graph discovery | `decode/decoder.inc`, `x86_region.h`; immutable native snapshot contract in `x86_native_region.h` |
| Waits around a call, found when the CFG unit that closes the loop is built | `decode/wait_calls.inc`: every path around the loop is followed through its calls; the edge that closes it (`block_edge::wait_cost`, or a block's closing call, `basic_block::wait_cost`) knows the waiting lap by its cycles and passes over laps on a fixed clock, or parks under dynamic timing, in `native/mir/emit_boundary.inc`, the copied CFG controls and para's region edges |
| CI construction and publication | `ci/compiler.inc`; includes clock-derived CFG budget policy |
| CI execution and callable selection | `ci/execute.inc`: flat `resolve_cell_exec` owner chain, continuations, chain entry/terminal and generic fallback |
| Direct CI operations | `ci/direct_memory.inc`, `direct_control.inc`, `direct_system.inc`, `direct_segment.inc`, `direct_far.inc`, `direct_string.inc`, `direct_simd.inc`, `direct_x87.inc`, `direct_scalar.inc` |
| Architectural instruction bodies | `ci/opcodes.inc`, `opcodes_string.inc`, `opcodes_simd.inc`, `opcodes_x87.inc`; x87 values/precision/environment in `x87.h` |
| Decoded owner lifecycle and invalidation | `ci/owner_lifecycle.inc`, `x86_dispatch_sources.h`; owner state remains in `x86.h` |
| Guest memory, segmentation, permission and fault rules | `memory/access.inc`, `memory/mmu.inc`; host mapping implementation in `host_mmu/` |
| CI raw-fault metadata | `ci/fault_map.h`, `ci/fault_map.inc` |
| Native tier class and instantiation | `native/native_jit.h`: `x86_native_jit<V>`, which includes the fragments below inside its class body. `x86_native_p5.cpp`, `x86_native_p2.cpp` and `x86_native_p3.cpp` instantiate it for the Pentium, Pentium II and Pentium III; `x86_native.cpp` covers the variants before the Pentium, which have no native tier |
| Native tier layout | `native/common/` is the runtime every tier shares, `native/baseline/` the copy-and-patch (baseline) tier, `native/mir/` the MIR (optimizing) tier, `native/para/` the x86-64 para recompiler |
| Native ABI and allocation | `native/common/abi.h`, `native/common/code_allocator.h` |
| Native state, dispatch and code records | `native/common/state.inc`, `dispatch.inc`, `code_metadata.inc`, `layout.inc` |
| Dispatch driver, workers and tier upgrades | `native/common/driver.inc` (the resident driver every tier's artifacts enter and leave through), `driver_sharing.inc`, `workers.inc`, `tiering.inc`, `tiering.inl` |
| Opt-in persistent compilation snapshots | `native/common/catalog.inc`; typed `execution_config::catalog`, empty path by default |
| Native setup, adoption, publication, invalidation and teardown | `native/common/runtime.inl`, which includes the out-of-class `core<V>` members by responsibility: `runtime_config.inl` (configuration, bring-up, reset and teardown), `runtime_publish.inl` (region admission, attachment, dispatch publication, promotion and demotion, the copied tier's install), `runtime_exec.inl` (CI-to-native chaining and the driver's burst step), `runtime_cservices.inl` (the cold C services reached mid-owner: copied continuation, deferred fetch, single-cell execution) and `runtime_report.inl` (debug snapshots, reports and measurement sampling); the `native_test_*` procedures that only the native tests call in `test_hooks.inl`; the tier's configuration report in `report.h` |
| Native fault reconstruction | `native/common/recovery.inl`, `recovery_exception.h`, `recovery_unwind.h`; exact host-PC recipes retain artifact identity |
| Copy-and-patch tier | `native/baseline/stencil.h`, `baseline.inc` and `baseline_templates.inc`, the catalog's entry point: the C services the templates call, the template library's parameter ids and members, the shared emission pieces (owner prefix, cycle budget and suffixes, A64 encoders and the scalar flag builder, outlined arms and service calls, CS limit checks, operand addressing, the interrupt-shadow gates and synchronous suffixes), the CFG control fragments, the admission's shared setup and suffix, and the include list. Template families, inside the library's constructor in this order: `baseline_register_move_templates.inc`, `baseline_register_alu_templates.inc`, `baseline_control_templates.inc` (near JMP/Jcc/LOOP, LEA), `baseline_stack_templates.inc`, `baseline_shift_templates.inc`, `baseline_alu_templates.inc`, `baseline_memory_move_templates.inc`, `baseline_status_templates.inc` (flag and interrupt controls, CPUID, ASCII adjust, exception-only cells, HLT), `baseline_flags_image_templates.inc` (PUSHF/POPF, PUSHA/POPA), `baseline_bound_enter_templates.inc`, `baseline_x87_templates.inc` (x87 and MMX/SSE, after the generated `baseline_x87_fragments.inc`), `baseline_segment_templates.inc` (after the generated `baseline_segment_fragments.inc`), `baseline_string_templates.inc` (XLAT and the string instructions), `baseline_port_templates.inc` (IN/OUT, INS/OUTS) and `baseline_system_templates.inc`. After the library: `baseline_checked.inc`, `baseline_x87_simd_forms.inc` (x87 and MMX/SSE cell classification) and `baseline_hypercall_plan.inc` (0F FF argument copies). The arms of the per-cell admission chain, in chain order: `baseline_x87_simd_admission.inc`, `baseline_status_admission.inc`, `baseline_control_admission.inc`, `baseline_system_admission.inc`, `baseline_port_string_admission.inc`, `baseline_stack_admission.inc`, `baseline_register_move_admission.inc`, `baseline_alu_admission.inc`, `baseline_segment_admission.inc`, `baseline_alu_shift_admission.inc` and `baseline_memory_move_admission.inc`; each file's header lists its arms. `tools/a64_templates.py` assembles `x87.a64` and `segment_load.a64` into `baseline_x87_fragments.inc` and `baseline_segment_fragments.inc`; DIV/IDIV bodies in `divider_a64.inc`. Checked copy-and-patch templates use the JIT pinned-register ABI, P/P-8/P-16 ownership, the native allocator and exact-PC reconstruction directory. The current AArch64 catalog covers scalar MOV/XCHG/extension/conversion/selector/SETcc/CMOVcc forms; 8/16/32-bit ADD, OR, ADC, SBB, AND, SUB, XOR, CMP and TEST across register, immediate and memory forms (both ModR/M directions, both address widths, byte aliases and every base/index/scale shape); complete INC/DEC/NOT/NEG, group-2 rotate/shift, SHLD/SHRD, one/two/three-operand MUL/IMUL, 8/16/32-bit DIV/IDIV register and memory forms (P5/P6 modeled narrow-divider flags, native #DE detection), BSF/BSR, XADD, CMPXCHG/CMPXCHG8B, and BT/BTS/BTR/BTC register and memory forms; the existing single-vCPU LOCK-prefix behavior for writable scalar ALU, unary, XCHG, XADD, CMPXCHG and bit-modify memory forms; SAHF/LAHF, carry and direction controls, CPL0 CLI, CPUID (including Xbox/P6 APIC variants), CPL0 INVD/WBINVD; DAA/DAS/AAA/AAS (286+ contract), AAM/AAD/SALC/XLAT, AAM 0 with modeled flags and #DE; LEA; 16/32-bit PUSH/POP registers and immediates, PUSH segment selectors, PUSH/POP r/m, LEAVE, relative and indirect near CALL/JMP, and near RET; all Jcc conditions; JMP; and LOOP-family CFG predicates. Exception-only arms (#DE today) form their modeled flags natively, spill the pinned bank and enter one narrow non-returning delivery service; no instruction body runs in C. Owners are laid out straight-line: the prefix, consecutive cells, each CFG block's control fragment and the suffix run into one another with no exit word or NOP between them, and rare paths (exception arms, the shadow gates' IRQ exits, the segment-load slow path and set_seg service) sit in outlined sections placed after the whole owner. Read-only memory forms select EL1 direct reads where admitted; writes use the write aperture. RMW templates retain the loaded operands and prospective result only in scratch registers until the faultable store succeeds, then publish x6 NZCV and x12 PF/AF state. Differential tests compare CI and copied execution across the full scalar matrix and protected-page recovery, and reject fallback to MIR as coverage. |
| Native instruction eligibility | `native/common/admission.inc`: `classify`, which the catalog also calls, and `baseline_static_ud`, which the copied templates call |
| MIR context and emission context | `native/common/mir_context.inc` (`create_mir_context`, also used by driver sharing, the workers and the runtime); `native/mir/emitter.inc` and its `emitter_*` children |
| Native helper definitions | `native/common/helpers.inc`: the C helpers, including para's `h_para_*` helpers and the `h_hypercall` that para's device-call bridge also reaches, and the native pointer table (`NP_*`) that the copied templates, para and the driver also index; it includes the MIR-only `native/mir/helpers_x87.inc`. These are actual C seams, not proof of inline lowering |
| MIR memory and shared emission primitives | `native/mir/memory.inc`, `emit_stack.inc`, `emit_operands.inc`, `emit_shift.inc`, `emit_boundary.inc` |
| MIR opcode families | `native/mir/opcodes.inc`, `opcodes_string.inc`, `opcodes_x87.inc`, `opcodes_sse.inc` (with `opcodes_sse_fp.inc`, `opcodes_sse_v128.inc`, `opcodes_fxstate.inc`); x87 fast bridge in `emit_x87_fast.inc` |
| Artifact compilation and x87 width dataflow | `native/mir/compiler.inc`; shared cold CI-exit tails in `cold_exit_sharing.h` |
| x86-64 para recompiler | `native/para/x86_para.cpp` (its TU), `x64_integer_emitter.h`, `x64_integer_bridge.inc` with the `x64_*_bridge.inc` families, `x64_transition_emitters.inc`; host entry thunks `x64_entry.S`, `x64_integer_entry.S`, `x64_mir_bridge.S` over `x64_thunk_abi.h`; bank image `x64_state.h`; the boards' para policy in `para_execution.h` |
| Native code-map capture | `diagnostics/native_code_map.inc`; markers, snapshots and writer exist only with runtime profiling, separately from required fault metadata |
| Profiles and diagnostic formatting | `diagnostics/`; explicit state trace and boundary configuration under `PC_LOCKSTEP_DIAG`, with the native-vs-interpreter lockstep in `native_lockstep.inc` and the para check in `para_check.inc`; runtime profiles under `PC_CI_RUNTIME_PROFILES`; aperture timeline in `x86_aperture_profile.h`, MMU watch in `mmu_watch.h` |

The copied stack catalog currently requires an admitted flat, 32-bit SS address snapshot. Remaining stack/control shapes are `POP Sreg` (descriptor qualification and SS interrupt inhibit), `PUSHF/POPF` (materialized flags and privilege-filtered writes), `PUSHA/POPA` (multiple ordered accesses and partial retirement), and far CALL/JMP/RET/IRET. These need separate native contracts; none are counted as copied coverage here. The near-control catalog requires a 4 GiB CS limit snapshot, including 16-bit operand-size branches whose targets are masked to 16 bits.

## Execution and ownership contracts

- Preserve the unified aperture ABI: **P is the JIT entry, P-8 is the CI
  callable, and P-16 is the decoded owner**, with the 16-byte thunk prefix.
  CI and JIT share the owner and publication/invalidation lifetime.
- CI callable selection is one ordered owner chain. Do not add a second
  catch-all leaf-selection layer. Direct binders must preserve deferred-EIP
  metadata even when selecting a checked/generic body.
- A direct CI leaf performs its operation and tail-calls its successor.
  Fault recovery, REP iteration retirement and protected control transfers have
  additional requirements; moving source does not remove them.
- AArch64 raw CI stores rely on protected code pages and immutable fault-PC
  metadata, with no successful-store SMC bookkeeping. A code-write fault proves
  the complete operand writable before comparing or changing bytes. Inactive
  code pages are invalidated and released; active pages stay protected. A write
  to active source bytes commits the captured value and finishes only the current
  instruction or REP element before leaving the stale owner. Native writes to
  their executing source reconstruct state and hand off to CI before commitment;
  the fault map does not generate native SMC exits or instruction suffixes.
  Never replay an already committed write. The portable backend retains its
  separate policy.
- Configured P5/P6 cores use shared CFG discovery by default, bounded by target
  clock/2200 and 256 instructions per decoded owner. An explicit instruction
  ceiling may raise that limit to 4096 for research. A bare unconfigured core
  starts with a 64-instruction ceiling and no duration budget. Dynamic PC clocks configure
  capacity from the target/max rate while live deadline accounting follows the
  current rate. Explicit `execution_config::shared_cfg=false` retains the
  configured size/duration budgets.
- The AArch64 aperture and resident integer bank are source-derived ABI policy.
  Stale build-cache flags must not silently restore retired backend modes.
- On x86-64 hosts, Clang builds for Win64 (MinGW) and Linux define
  `EMUSYNE_X64_PARA` and build the para recompiler (`native/para/`). The Xbox
  board turns para on by default; the PC board leaves it opt-in. `PC_CI_PARA=0/1`
  overrides either (`native/para/para_execution.h`). The native compile path tries
  para first. With para on, a block para rejects stays on the CI, unless
  `PC_CI_PARA_MIR=1` sends it to MIR. The copy-and-patch tier publishes code only
  on AArch64.

## Inclusion and verification contracts

`.inc` files may be namespace-local or class-body fragments. Keep their documented
owner, access section, declaration order, implicit inline semantics and complete
preprocessor scopes. They are not independent translation units. Out-of-class
`.inl` definitions require complete core/native types. Ordinary private headers
own their namespaces and direct dependencies.

Keep both explicit-instantiation tails and generation conditions. CMake mirrors
the source-local definitions of `x86.cpp` to the per-CPU and native TUs. Preserve that mirroring,
calling-convention attributes, macro/pragma scopes and floating-point contraction rules. Do not introduce state
copies or runtime forwarding calls as part of a source move.

Diagnostics should be compiled out through real preprocessor boundaries. Several
older runtime-only diagnostics still need that cleanup; the audit lists them
rather than claiming that an unset environment variable removes their code.

Use focused CI/native and fault/CFG tests for changes, followed by production EL1
checks when dispatch, mapping or clock boundaries change. Explicit `--legacy`
fixtures test process-mode contracts and do not substitute for EL1 validation.
The plain single-step interpreter is useful for debugging; it is not an
independently established correctness oracle. Compare architectural expectations
and both execution paths when resolving discrepancies.

## Remaining organization work

The main remaining mixed owners are `x86.h` (state/API plus inline execution) and
`x86_core.inc` (lifecycle, protected control transfers and slice/fault settlement).
Separate diagnostic/configuration responsibilities first while keeping hot state
and lifetime contracts intact. Large coherent opcode families do not need
arbitrary size-based splitting. `native/native_jit.h` is now the small include owner; the
previous plan's emitter/driver/worker extractions have been completed. The persistent
compilation catalogue remains an opt-in experiment in `native/common/catalog.inc`. It saves
decoded snapshots and first-use order, regenerates code on background workers, and
adopts only after the normal live block identity matches. It does not serialize
native machine code. `execution_config::catalog` owns the path, record limit (65536)
and worker count (1); an empty path means no catalogue I/O on either host ISA.
Compile-ahead is implemented on ARM64. GUI research runs select
`--pc-jit-catalog PATH` with async JIT; optional `--pc-jit-catalog-limit N` and
`--pc-jit-catalog-workers N` bound the experiment. There are no environment controls.
CFG, cross-page blocks and exact-site checked policies stay on live compilation;
compiler schedule replay cannot be combined with catalogue workers.
