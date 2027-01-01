// The command processor as the guest reaches it: registers by load and store, the ring's write pointer posted.
#include <cctype>
#include <cstdio>
#include <cstring>

#define XXH_INLINE_ALL
#include "xenos_texture.h"
#include "vendor/xxhash/xxhash.h"
#include "helpers/report_unmodelled.h"
#include "xenos_cp.h"
#include "xenos_dump.h"
#include "xenos_export.h"

namespace XBOX360::XENOS {
bool core::read_register(u32 index, u32 &value, char *why, size_t why_size) {
    if (index >= REG::REGISTER_COUNT) {
        std::snprintf(why, why_size, "Xenos CP: a packet reads register %04x, past the register file", index);
        return false;
    }
    if (port.board_register) {
        bool handled = false;
        if (!port.board_register(port.context, index, false, value, handled, why, why_size)) return false;
        if (handled) return true;
    }
    bool handled = false;
    if (!mmio(index, false, value, handled, why, why_size)) return false;
    if (!handled) value = file[index];
    return true;
}

void core::take_posted() {
    if (!posted.exchange(false, std::memory_order_acq_rel)) return;
    wptr = posted_wptr.load(std::memory_order_relaxed) % ring_dwords();
    // As a CP_RB_WPTR store below: nothing runs while the pointers are being reset.
    if (rb_cntl & REG::CNTL_RPTR_WR_ENA) return;
    waiting = false;
    run_owed = true;
}

bool core::lock_free(u32 index, bool writing, u32 &value) {
    if (writing) {
        if (index != REG::CP_CPU_INT_ACK) return false;
        cpu_int_status.fetch_and(~value, std::memory_order_acq_rel);
        note_int('A', value);
        return true;
    }
    if (index == REG::CP_CPU_INT_STATUS) {
        value = cpu_int_status.load(std::memory_order_acquire);
        note_int('S', value);
        return true;
    }
    // The graphics interrupt handler's first read, at every vertical blank (mmio has the rest on it). Under the GPU's lock
    // it waited, interrupts held off, for as long as the GPU's thread waited for the renderer: 25.6 s of Rise of the Tomb
    // Raider's first 190, up to 143 ms at a time, a third of the climb's vertical blanks late or seen as one with the next.
    if (index == REG::MASTER_INT_SIGNAL) {
        value = 0;
        report_unmodelled("xenos CP", "MASTER_INT_SIGNAL read: 0, no block's graphics interrupt modelled");
        return true;
    }
    if (index >= REG::SCRATCH_REG0 && index <= REG::SCRATCH_REG7) {
        value = std::atomic_ref<u32>(file[index]).load(std::memory_order_relaxed);
        return true;
    }
    return false;
}

bool core::run_posted(char *why, size_t why_size) {
    take_posted();
    if (!run_owed) return true;
    // The renderer far behind (BACKLOG_JOBS handed and not yet recorded: its queue near full): the
    // ring left for a later turn, as the chip's CP stalls behind a busy GPU while the rest goes on.
    // The device thread had waited at a hand-over instead, and its timeline with it: the machine's
    // clock, audio and interrupts stood still until the worker caught up (Dishonored's "Sim speed
    // 0%" stalls while walking, Tomb Raider's storm: 17 ms of machine time in 74 ms of wall).
    if (renderer.recorded && handed_job > BACKLOG_JOBS && !renderer.recorded(renderer.context, handed_job - BACKLOG_JOBS)) {
        backlog_holds.fetch_add(1, std::memory_order_relaxed);
        return true;
    }
    run_owed = false;
    return run(why, why_size);
}

bool core::mmio(u32 index, bool writing, u32 &value, bool &handled, char *why, size_t why_size) {
    handled = true;
    // A CP_RB_WPTR posted before this access is in first (post_wptr).
    if (posted.load(std::memory_order_acquire)) take_posted();
    if (index >= REG::SCRATCH_REG0 && index <= REG::SCRATCH_REG7) {
        if (writing) return write_register(index, value, why, why_size);
        value = file[index];
        return true;
    }
    u32 *reg = nullptr;
    switch (index) {
        case REG::MASTER_INT_SIGNAL:
            if (writing) {
                std::snprintf(why, why_size, "Xenos: MASTER_INT_SIGNAL written (%08x): it is read only", value);
                return false;
            }
            // The graphics interrupt's sources. The CP's interrupts to the CPUs go through the
            // XPS lines, not this one; no other block's (the display's, RBBM's) are modelled.
            value = 0;
            report_unmodelled("xenos CP", "MASTER_INT_SIGNAL read: 0, no block's graphics interrupt modelled");
            return true;
        case REG::CP_CPU_INT_STATUS:
            if (writing) {
                std::snprintf(why, why_size, "Xenos CP: CP_CPU_INT_STATUS written (%08x): it is read only", value);
                return false;
            }
            value = cpu_int_status;
            note_int('S', value);
            return true;
        case REG::CP_CPU_INT_ACK:
            // Bits written 1 clear those in CP_CPU_INT_STATUS: the CP's interrupt registers come in
            // the Adreno 2xx's (the Xenos's line) triple of control, status and acknowledge, and
            // Linux's msm a2xx_gpu.c acknowledges its CP_INT_STATUS by writing what it read to
            // CP_INT_ACK, RBBM_INT_ACK the same.
            // CB_B 1942 writes all ones and reads it back (its table at 0x6930), throwing the value
            // away: a read gives 0, reported, as nothing says what it gives.
            if (!writing) {
                report_unmodelled("xenos CP", "CP_CPU_INT_ACK read: 0 (what it reads has no source)");
                value = 0;
                return true;
            }
            cpu_int_status &= ~value;
            note_int('A', value);
            return true;
        case REG::CP_CPU_INT_CNTL: reg = &cpu_int_cntl; break;
        case REG::CP_RB_BASE:
            // A trace, not a report: each ring set up (the kernel's, then each Direct3D device's).
            if (writing) std::fprintf(stderr, "[xenos] CP_RB_BASE %08x\n", value);
            reg = &rb_base;
            break;
        case REG::CP_RB_RPTR_ADDR: reg = &rb_rptr_addr; break;
        case REG::CP_RB_WPTR_DELAY: reg = &rb_wptr_delay; break;
        case REG::SCRATCH_UMSK: reg = &scratch_umsk; break;
        case REG::SCRATCH_ADDR: reg = &scratch_addr; break;
        case REG::CP_RB_CNTL:
            if (!writing) {
                value = rb_cntl;
                return true;
            }
            rb_cntl = value;
            return true;
        case REG::CP_RB_RPTR:
            if (writing) {
                std::snprintf(why, why_size, "Xenos CP: CP_RB_RPTR written (%08x): it is read only (CP_RB_RPTR_WR sets it)", value);
                return false;
            }
            value = rptr;
            return true;
        case REG::CP_RB_RPTR_WR:
            // CB_B 1942 clears it with the write enable off and reads it back (its table at 0x6930):
            // kept and read back as written (inferred), the read pointer moved only when enabled.
            if (!writing) {
                report_unmodelled("xenos CP", "CP_RB_RPTR_WR read: what was last written (inferred; no source)");
                value = rb_rptr_wr;
                return true;
            }
            rb_rptr_wr = value;
            if (!(rb_cntl & REG::CNTL_RPTR_WR_ENA)) {
                report_unmodelled("xenos CP", "CP_RB_RPTR_WR written without CP_RB_CNTL's write enable (bit 31): kept, "
                                              "the read pointer left as it is", value);
                return true;
            }
            rptr = value % ring_dwords();
            waiting = false;
            return true;
        case REG::CP_RB_WPTR:
            if (!writing) {
                value = wptr;
                return true;
            }
            wptr = value % ring_dwords();
            // While CP_RB_CNTL's write enable is set the pointers are being reset (libxenon's
            // Xe_pSetupRingbuffer): nothing runs.
            if (rb_cntl & REG::CNTL_RPTR_WR_ENA) return true;
            waiting = false;
            return run(why, why_size);
        case REG::CP_ME_CNTL:
            if (!writing) {
                value = me_cntl;
                return true;
            }
            me_cntl = value;
            if (!halted() && rptr != wptr && !waiting) return run(why, why_size);
            return true;
        default:
            handled = false;
            return true;
    }
    if (writing) *reg = value;
    else value = *reg;
    return true;
}
} // namespace XBOX360::XENOS
