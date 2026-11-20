# Xbox device organization

The board follows the existing Emusyne separation between bus routing and device
register behavior. Dreamcast's `dc_mem.cpp` maps regions and I/O pages to device
handlers; DS's `nds_bus.cpp` routes ranges to its PPU, geometry engine and APU,
with register-specific handling inside the devices and named register constants
in `nds_regs.h`. Xbox uses the same separation while retaining PCI BAR relocation.

| File | Responsibility |
| --- | --- |
| `xbox.cpp` | Board construction/reset, CPU/aperture setup, execution scheduling, firmware loading and system interfaces. |
| `xbox_timing.cpp` | Device scheduling: the devices' earliest event and the catch-up through their events in time order. Dynamic timing: the CPU's slices between device events, parked wait loops, events served in place, host work and GPU fence charges, the TSC, pause and resume, and its census. |
| `xbox_titles.h` / `xbox_titles.cpp` | Disc titles: default.xbe's certificate, the per-title table (widescreen, x87 precision, drive timing, fixes), and the board's title tracking: the title's identity, its start, and its fixes written as it starts. |
| `xbox_frame_stats.cpp` | Frame statistics: per-frame records of board time, CPU cycles and host work, the CSV, and the worst frames at exit. |
| `xbox_diagnostics.cpp` | Guest diagnostics: the exceptions the guest took, kernel restarts and image launches, and the stuck-guest report. |
| `xbox_auto_scale.h` | The front end's Auto render scale for the host renderer, from the machine's and the renderer's running counts. |
| `xbox_bus.cpp` | Physical memory/I/O routing, BAR/window decode, UART/Super I/O glue and precise unsupported-access stops. |
| `xbox_pci.cpp` | PCI function selection, identities, BARs, command registers and configuration lanes. |
| `xbox_nv2a.cpp` | Board GPU adapter: shared PCI/AGP configuration access from PCI and PBUS MMIO, including mapping invalidation. |
| `xbox_ht.h` | Limited HyperTransport endpoint control/configuration and W1C error semantics. |
| `xbox_lpc.cpp` | LPC range routing, TCO/resume/GPIO registers, legacy NMI controls and dual PIC wiring/ELCR. |
| `xbox_acpi.cpp` | Fixed/GP event latches, enables, SCI selection and the 32-bit 3.375 MHz PM timer. |
| `xbox_rtc.cpp` | RTC oscillator/calendar scheduling, legacy CMOS ports and IRQ8 delivery. |
| `xbox_ide.h` | IDE PCI configuration and bus-master error status. |
| `xbox_ata.h` / `xbox_ata.cpp` | Disk/DVD task files, resident media, PIO, PRDs, DMA coherence and completion IRQs. |
| `xbox_new_machine.h/.cpp` | A new machine (.xmachine) for a frontend without one: the retail disk's FATX partitions formatted, the stand-in dashboard (`dashboard/`, built with nxdk) on C:. |
| `xbox_usb.h` | The two OHCI PCI configuration functions and their BAR/control state. |
| `xbox_usb.cpp` | Both OHCI functions' millisecond frames, coherent bus-master RAM access, and the default controller in front port 1. |
| `usb/xid.h/.cpp` | The gamepad's XID function: descriptors, capabilities and the 20-byte input and 6-byte rumble reports. |
| `usb/controller.h/.cpp` | The controller device: its hub with the gamepad on port 1, its buttons and axes, and the front ports' wiring to ports 3, 4, 1 and 2 of the internal hub on USB0's first root port. |
| `component/usb/ohci.h/.cpp` | The shared OHCI host controller: registers, root hub, ED/TD list execution and the done queue. |
| `component/usb/device.h/.cpp`, `hub.h/.cpp` | Shared USB device control pipes and a full-speed hub. |
| `xbox_eeprom.h` | Console EEPROM image and SMBus byte/word transactions. |
| `xbox_smbus.cpp` | SMBus host registers, latched timed transactions and endpoint dispatch. |
| `xbox_smc.cpp` | Retail P01 version, RAM report, challenge/watchdog, AV sense, interrupt reason and scratch state. |
| `apu/apu.h/.cpp` | APU register dispatch, interrupt state and device composition; delegates DSP SRAM access to the DSP component. |
| `apu/voice_context.h/.cpp` | Ordered voice selection/locks, pause and masked VPV RAM field writes. |
| `apu/voice_list.cpp` | Voice activation, antecedent insertion and initial context state. |
| `apu/voice_pcm.h/.cpp` | Fixed-rate PCM decoding, loop advancement and bin mixing, independent of Xbox RAM and the CPU. |
| `xbox_apu_voice.cpp` | Voice-list traversal, sample SGE translation and coherent guest-context publication. |
| `xbox_apu_front_end.cpp` | Front-end RAM callbacks and drain service, with CPU coherence. |
| `apu/front_end.h/.cpp` | PIO command queue, control/notification state, headroom settings and input-SGE update commands. |
| `apu/dsp.h/.cpp` | Separate GP/EP state, processor reset/bootstrap, host setup and FIFO/context controls. |
| `apu/dsp_dma.cpp` | DSP DMA controls, descriptors, sample formats and EOL. |
| `xbox_apu_dma.cpp` | Scratch/FIFO RAM translation and coherent DMA writes. |
| `apu/dsp_memory.cpp` | Host SRAM windows, program revisions and DSP X/Y/MIXBUF/peripheral address access; one backing for host, DSP and DMA aliases. |
| `apu/dsp_execute.cpp` | DSP instruction decoding and execution, register operations and control flow. |
| `xbox_apu.cpp` | Board scratch translation, elapsed DSP time and sample-frame scheduling. |
| `xbox_apu_thread.cpp` | The APU's own thread under dynamic timing: its start and stop, the horizon it runs to, its locks, and the register accesses and stores it serves for the CPU's thread. |
| `xbox_aci.h/.cpp` | Xbox AC-link mapping/IRQ wrapper around shared `component/audio/ac97` controls and WM9709 codec. |
| `xbox_aci_dma.cpp` | Xbox RAM translation, playback timing and delivery to the host audio ring. |
| `component/audio/ac97/ich.cpp` | Reusable stream register/control and interrupt semantics. |
| `component/audio/ac97/ich_dma.cpp` | Reusable playback descriptor fetch/prefetch, sample transfer and buffer completion. |
| `component/gpu/nvxx/nvxx.h` | Kelvin-family GPU state, device interface and board port, shared with the desktop GeForce 3 work. |
| `component/gpu/nvxx/nvxx.cpp` | Range dispatch and local PBUS/PSTRAPS handlers. |
| `component/gpu/nvxx/chip.h` | Per-chip identity (PMC ID, PLL reference crystal, retained registers, calibration inputs) for the NV2A and the GeForce 3's NV20. |
| `xbox_nv2a.cpp` | Board GPU adapter: PCI/AGP configuration, vblank scheduling and the GPU board port (RAM, coherence). |
| `xbox_nv2a_pci.h` | Board-owned NV2A PCI configuration function. |
| `component/gpu/nvxx/pramdac.cpp` | Core, memory and video PLL register lanes and programmed core/memory frequency calculation. |
| `component/gpu/nvxx/prmcio.h/.cpp` | Indexed CRTC selector, extension lock and FIFO/TV-latency controls. |
| `component/gpu/nvxx/pfb.cpp` | Framebuffer configuration, installed memory and instance-memory write-protection control. |
| `xbox_nv2a_memory.cpp` | PRAMIN reversal into shared RAM, coherent device writes and protected framebuffer-window accesses. |
| `component/gpu/nvxx/pfifo.h/.cpp` | FIFO hash/context/runout configuration and local interrupt latches. |
| `component/gpu/nvxx/pmc.cpp` | GPU identity, engine enable/reset dispatch, hardware interrupt aggregation and software interrupt controls. |
| `component/gpu/nvxx/pcrtc.cpp` | Display interrupt latch/mask and scanout state; the board schedules vblank. |
| `component/gpu/nvxx/ptimer.h/.cpp` | GPU clock ratio, counter, alarm comparison and computed deadline. |
| `component/gpu/nvxx/regs.h` | Named GPU block offsets, known registers and bit masks. |

Current additional boundaries (2026-09-22):

| File | Responsibility |
| --- | --- |
| `xbox_media.cpp` | Catalogue DVD insertion/ejection and resident optical media ownership. |
| `component/gpu/nvxx/pusher.cpp` | DMA pusher and instance/RAMHT lookup through the board port. |
| `component/gpu/nvxx/pgraph_methods.cpp` | Method dispatch and draw assembly through the board port. |
| `component/gpu/nvxx/pfifo_cache.*` | FIFO cache state. |
| `component/gpu/nvxx/pgraph*` | Graphics state, methods, instance context/memory and draw snapshots. |
| `component/gpu/nvxx/vsh.*` | Guest vertex-program execution (the CPU reference for the Vulkan vertex stage). |
| `component/gpu/nvxx/swizzle.h`, `texture_format.*` | Swizzled addressing and Kelvin texture layouts and formats. |
| `emusyne-vulkan/src/render/nvxx_renderer_vk.cpp` | Vulkan rendering for both boards, outside guest EL1 execution. |

All drawing is the Vulkan renderer's; the software renderer that carried
bring-up is gone. The device register files should stay independent of the
renderer. The organization and switch audit
on `notes_recipes`, at `design-docs/core-audit-20260922/CORE_ORGANIZATION_SWITCHES.md`,
records remaining cleanup candidates and architecture-specific defaults.

The bus resolves physical addresses using current PCI command enables, BARs and
AGP windows before calling the GPU with a BAR-relative offset. NV2A dispatches by
register block; an exact register and supported width are checked inside that
block. Sparse PBUS/PFB boot controls use exact switch lookups, not a scan through
unrelated device registers. Holes and unsupported accesses still return failure
to the board. Read-only, write-one-to-clear and side-effecting registers retain
their individual semantics; there is no generic writable array for the whole BAR.

Keep new device behavior with its owner. Split substantial future FIFO, graphics,
display, USB, IDE or audio implementation into device files as it is implemented.
The current small LPC/SMBus blocks remain board methods, like several DS bus
subsystems; larger NV2A state already has a separate device object. Avoid empty
device frameworks and do not add virtual dispatch or allocation to RAM accesses.

The provisional PBUS/PFB and chipset configuration words remain explicitly
provisional. Organizing them does not establish missing electrical effects or
reset values. Their source/validation records are in the Xbox documents under
`docs/`. Other emulators remain documentation only; this layout is based on our
own Dreamcast/DS organization and is implemented in Emusyne code.

## Historical checkpoints (not current implementation status)

### Refactor validation, 2026-09-15

All 13 focused Xbox diagnostic CTests pass. There are 173 PCI/GPU assertions in
diagnostic and production builds, including range holes, adjacent block offsets,
partial accesses, read-only behavior, relocation and reset. Four native ARM64
EL1 firmware runs (diagnostic/production, CI/JIT-enabled) retain exactly the
pre-refactor guest state and diagnostic event sequence: tick 198560777, final
CS:EIP 0008:FFFFFE3A, unsupported upper-RAM store 04555548. This is a behavior
preservation check; loader/kernel/homebrew boot and native CPL0 admission remain
unproven.


## Audio follow-up, 2026-09-16

Shared AC’97 controls and separate APU controls are implemented; actual sample
DMA and voice/DSP execution remain pending. See
[the audio control handoff](../../../../docs/XBOX_AUDIO_CONTROL_20260916.md)
for sources, provisional fields, Xbox-only validation and the current BIOS stop.

The front-end command and coherent SGE-write follow-up is documented in
[the front-end handoff](../../../../docs/XBOX_APU_FRONT_END_20260916.md). DSP
execution belongs in the DSP component; command decoding does not belong there.

The latest real BIOS checkpoint is GP DSP bootstrap/release, recorded in
[the bootstrap handoff](../../../../docs/XBOX_DSP_BOOTSTRAP_20260916.md).

GP bootstrap and initial instructions now execute; the next BIOS stop is
AC’97 stream DMA start. See [the execution handoff](../../../../docs/XBOX_DSP_EXECUTION_20260916.md).

Keep DSP instruction execution independent of APU register dispatch and board
scheduling. DSP memory/peripheral behavior belongs beside the DSP engine, while
voice processing belongs in its own APU source when implemented. AC’97 descriptor
processing remains reusable; Xbox address translation and audio delivery stay in
the board adapter. These boundaries require no new virtual interfaces or events.

Playback descriptor DMA and DSP relative calls are recorded in
[the AC’97 DMA handoff](../../../../docs/XBOX_AC97_DMA_20260916.md).
The next real firmware stop is the DSP DMA-control peripheral.

DSP DMA and chronological GP/EP scheduling are described in
[the DMA handoff](../../../../docs/XBOX_DSP_DMA_20260916.md). The current
BIOS proceeds past GP initialization to front-end voice selection.

RAM-backed voice configuration is documented in
[the voice context handoff](../../../../docs/XBOX_VOICE_CONTEXT_20260916.md).
The next BIOS operation is antecedent/list selection for voice activation.

The voice activation and PCM follow-up is recorded in
[the voice processing handoff](../../../../docs/XBOX_VOICE_PCM_20260916.md).
Keep sample decoding and mixing out of both the DSP instruction engine and the
main APU register dispatcher. Board adapters own guest RAM translation and CPU
coherence; device components own their registers, state and algorithms. Tests
follow these same boundaries in separate DSP, DMA, voice-context, list and PCM
files. This separation adds no allocation, virtual interface or scheduler event.

The GPU PCI MMIO alias and current display-interrupt checkpoint are documented
in [the PBUS PCI handoff](../../../../docs/XBOX_PBUS_PCI_ALIAS_20260916.md).

GPU interrupt routing and the emulated-time counter/alarm are covered in
[the GPU timer handoff](../../../../docs/XBOX_GPU_INTERRUPTS_TIMER_20260916.md).

PMC engine reset/gating and the next memory-PLL checkpoint are documented in
[the engine enable handoff](../../../../docs/XBOX_GPU_ENGINE_ENABLE_20260916.md).
