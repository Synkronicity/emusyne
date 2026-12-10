#include "nvxx.h"
#include "regs.h"

namespace NVxx {
void core::set_engines(u32 value) {
    const u32 next = value & regs::engine_mask, disabled = engines & ~next;
    enable_kept = value & (model.pmc_enable_kept ? model.pmc_enable_kept : regs::engine_mask);
    // Board RAM, PCI configuration, oscillator coefficients and unrelated engines survive a local engine reset.
    if (disabled & regs::engine_timer) {
        const u64 observed = ptimer.observed;
        ptimer = {};
        ptimer.observed = observed;
    }
    if (disabled & regs::engine_fifo) {
        pfifo = {};
        software_bound = 0;
        for (auto &context : channel_contexts) context.software_bound = 0;
    }
    if (disabled & regs::engine_video) pvideo = {};
    if (disabled & regs::engine_graph) {
        // Saved channel contexts and the objects' own state are instance memory and survive;
        // no channel is current after the reset. The NV20 RM toggles PGRAPH during a mode set
        // and then signals its own channel through objects bound, and notifiers set, before it.
        save_graphics_context();
        graphics_channel = context_channel = no_graphics_channel;
        // The transform constants (both RDI banks) and the vertex program memory survive the reset, a quick one or
        // 78.84 ms off (console, probes v32 and v36).
        auto constants = pgraph.transform_constants;
        auto program = pgraph.transform_program;
        auto kept = std::move(pgraph.cc_kept);
        pgraph = {};
        pgraph.transform_constants = constants;
        pgraph.transform_program = program;
        pgraph.cc_kept = std::move(kept);
        pgraph.constant_blocks.written = true;
        ++draw_state_serial;
    }
    if (disabled & regs::engine_crtc) {
        // Gating PCRTC delivery does not erase the programmed scanout base. The retail kernel
        // can program START before a later engine-enable transition.
        pcrtc.pending = 0;
        pcrtc.enable = 0;
        pcrtc.raster = 0;
        prmcio = {};
    }
    if (disabled & regs::engine_fb) pfb = {};
    engines = next;
}

bool core::engine_registers_enabled(u32 offset) const {
    if (offset >= regs::NV_USER && offset < regs::NV_USER + regs::user_window) return engine_enabled(regs::engine_fifo);
    if (offset >= regs::PGRAPH && offset < regs::PGRAPH + regs::pgraph_bytes) return engine_enabled(regs::engine_graph);
    switch (offset & regs::block_mask) {
        case regs::PFIFO: case regs::PFIFO + 0x1000: return engine_enabled(regs::engine_fifo);
        case regs::PVIDEO: return engine_enabled(regs::engine_video);
        case regs::PTIMER: return engine_enabled(regs::engine_timer);
        // CRTC programming remains visible while scanout/IRQ delivery is
        // gated.  The kernel writes START before enabling the engine.
        case regs::PRMCIO: case regs::PCRTC: return true;
        case regs::PFB: return engine_enabled(regs::engine_fb);
        default: return true;
    }
}

u32 core::interrupt_status() const {
    // Hardware summary inputs are levels from the individually masked engines.
    return pmc.software | (pgraph.irq() ? regs::pmc_pgraph : 0) | (pvideo.irq() ? regs::pmc_pvideo : 0) | (pfifo.irq() ? regs::pmc_pfifo : 0) | ((pcrtc.pending & pcrtc.enable) ? regs::pmc_pcrtc : 0) |
           ((ptimer.pending & ptimer.enable) ? regs::pmc_ptimer : 0);
}

bool core::irq() const {
    const u32 pending = interrupt_status();
    return ((pmc.enable & regs::pmc_enable_hardware) && (pending & ~regs::pmc_software)) ||
           ((pmc.enable & regs::pmc_enable_software) && (pending & regs::pmc_software));
}

bool core::pmc_read(u32 offset, u8 width, u32 &value) const {
    if (offset + width <= regs::PMC_BOOT_0 + 4) {
        // Chip identity, independent of the PCI revision byte.
        value = model.pmc_boot_0 >> (offset * 8);
        if (width < 4) value &= (1u << (width * 8)) - 1;
        return true;
    }
    if (width != 4) return false;
    switch (offset) {
        case regs::PMC_ENABLE: value = enable_kept; return true;
        case regs::PMC_INTR: value = interrupt_status(); return true;
        case regs::PMC_INTR_ENABLE: value = pmc.enable; return true;
        default: return false;
    }
}

bool core::pmc_write(u32 offset, u8 width, u32 value) {
    if (offset + width <= regs::PMC_BOOT_0 + 4) return true;
    if (width != 4) return false;
    switch (offset) {
        // Hardware sources are read-only here. Software status is ordinary R/W,
        // unlike each engine's W1C event latch.
        case regs::PMC_ENABLE: set_engines(value); return true;
        case regs::PMC_INTR: pmc.software = value & regs::pmc_software; return true;
        case regs::PMC_INTR_ENABLE: pmc.enable = value & 3; return true;
        default: return false;
    }
}
}
