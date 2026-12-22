#include "helpers/report_unmodelled.h"
#include "xbox360_iic.h"

namespace XBOX360::IIC {

u8 core::deliverable(u32 t) const {
    const held lock(*this);
    return deliverable_held(t);
}

u8 core::deliverable_held(u32 t) const {
    const thread_block &b = blocks[t];
    const u32 ready = pending(b) & ~b.fresh;
    for (u32 v = 31; v > 0; --v)
        if ((ready >> v) & 1) return (v << 2) > (priority(b) & 0xff) ? static_cast<u8>(v << 2) : VECTOR_NONE;
    return VECTOR_NONE;
}

u32 core::chip_event(u32 i, bool raise_vector) {
    const held lock(*this);
    misc_done[i] = true;
    const u8 vector = misc[i] & 0x7c;
    const u32 mask = (misc[i] >> 16) & 0xff;
    return raise_vector && vector && mask ? raise_held(vector, mask) : 0;
}

u32 core::raise(u8 vector, u32 mask) {
    const held lock(*this);
    return raise_held(vector, mask);
}

u32 core::reassert(u8 vector, u32 mask) {
    const held lock(*this);
    const u32 bit = 1u << (vector >> 2);
    for (u32 t = 0; t < THREADS; ++t)
        if ((blocks[t].logical_id & mask) &&
            ((pending(blocks[t]) & bit) || std::atomic_ref<u32>(blocks[t].in_service_count).load(std::memory_order_acquire)))
            return 0;
    return raise_held(vector, mask);
}

u32 core::raise_held(u8 vector, u32 mask) {
    u32 targets = 0;
    for (u32 t = 0; t < THREADS; ++t)
        if (blocks[t].logical_id & mask) {
            set_pending(blocks[t], 1u << (vector >> 2));
            targets |= 1u << t;
            touched(t);
        }
    return targets;
}

bool core::read(u32 offset, u32 size, u64 &value, const char *&why) {
    const held lock(*this);
    if (size != 8) {
        why = "the interrupt controller takes doubleword accesses only here";
        return false;
    }
    if (offset >= THREADS * BLOCK) {
        if (const u32 i = (offset - THREADS * BLOCK) / 0x10; offset % 0x10 == 0 && i < MISC_ROUTES) {
            if (!misc_written[i])
                report_unmodelled("xbox360 interrupt controller", "a chip source's routing (+0x6000 + 0x10 n) read before written: reads 0", offset);
            value = misc[i] | (misc_done[i] ? MISC_DONE : 0);
            return true;
        }
        why = "an interrupt controller chip-wide register (+0x6000 on) not modelled";
        return false;
    }
    thread_block &b = blocks[offset / BLOCK];
    const struct done {
        core &c;
        u32 t;
        ~done() { c.accessed(t); }
    } at_end{*this, offset / BLOCK};
    switch (offset % BLOCK) {
        case 0x00:
            if (!b.id_written)
                report_unmodelled("xbox360 interrupt controller", "LogicalIdentification read before written: reads 0");
            value = b.logical_id;
            return true;
        case 0x08:
            if (!b.priority_written)
                report_unmodelled("xbox360 interrupt controller", "task priority read before written: reads 0");
            value = priority(b);
            return true;
        // Acknowledge: the highest deliverable vector moves from pending to in service; with none,
        // 0x7C (Linux's init reads this until it returns PRIO_NONE).
        case 0x50: {
            const u8 v = deliverable_held(offset / BLOCK);
            // 0x7C is also a vector a chip source can be routed to: the 4532 hypervisor wakes thread 0
            // with it after a clock change (HV+0x63BC routes source 2 to 0x7C with its priority at
            // 0x78) and acknowledges it here. Taken like any other where pending above the priority.
            if (v == VECTOR_NONE && ((pending(b) >> 31) & 1) && VECTOR_NONE > (priority(b) & 0xff)) {
                clear_pending(b, 1u << 31);
                ++b.in_service_count;
                value = VECTOR_NONE;
                return true;
            }
            if (v == VECTOR_NONE) {
                value = VECTOR_NONE;
                return true;
            }
            clear_pending(b, 1u << (v >> 2));
            ++b.in_service_count;
            value = v;
            return true;
        }
        case 0x70:
            value = b.spurious;
            return true;
        default: why = "an interrupt controller register not modelled"; return false;
    }
}

bool core::write(u32 offset, u32 size, u64 value, u32 &ipi_targets, const char *&why) {
    const held lock(*this);
    ipi_targets = 0;
    if (size != 8) {
        why = "the interrupt controller takes doubleword accesses only here";
        return false;
    }
    if (offset >= THREADS * BLOCK) {
        if (const u32 i = (offset - THREADS * BLOCK) / 0x10; offset % 0x10 == 0 && i < MISC_ROUTES) {
            static constexpr const char *reports[MISC_ROUTES] = {
                "a chip source routed (+0x6000, number 0): kept; the source is not modelled",
                "a chip source routed (+0x6010, number 1): kept; the source is not modelled",
                "a chip source routed (+0x6020, number 2): kept; the source is not modelled",
                "a chip source routed (+0x6030, number 3: the FSB, vector 0x6C, by the kernel's table): kept; the FSB's "
                "interrupts are not modelled",
                "a chip source routed (+0x6040, number 4): kept; the source is not modelled",
            };
            report_unmodelled("xbox360 interrupt controller", reports[i], value);
            misc[i] = value & ~MISC_DONE;
            misc_written[i] = true;
            misc_done[i] = false;
            return true;
        }
        why = "an interrupt controller chip-wide register (+0x6000 on) not modelled";
        return false;
    }
    thread_block &b = blocks[offset / BLOCK];
    const struct done {
        core &c;
        u32 t;
        ~done() { c.accessed(t); }
    } at_end{*this, offset / BLOCK};
    switch (offset % BLOCK) {
        case 0x00: b.logical_id = value; b.id_written = true; return true;
        case 0x08: set_priority(b, value); b.priority_written = true; return true;
        // IPI generation: bits 16-23 the target threads (by LogicalIdentification), the low byte the
        // vector (libxenon and the hypervisor write 0x140078: vector 0x78 to IDs 0x04 and 0x10).
        case 0x10: {
            const u32 mask = (value >> 16) & 0xff;
            const u8 v = value & 0x7c;
            if (v == VECTOR_NONE || v == 0) {
                why = "an IPI with no vector";
                return false;
            }
            ipi_targets = raise_held(v, mask);
            // At the other threads, deliverable from the next round (thread_block::fresh).
            for (u32 t = 0; t < THREADS; ++t)
                if (hold_ipis && ((ipi_targets >> t) & 1) && t != offset / BLOCK) blocks[t].fresh |= 1u << (v >> 2);
            return true;
        }
        // End of interrupt: the most recent vector in service leaves; +0x68 also sets the priority.
        case 0x60:
        case 0x68:
            if (b.in_service_count) --b.in_service_count;
            else report_unmodelled("xbox360 interrupt controller", "an end of interrupt with none in service");
            if (offset % BLOCK == 0x68) {
                set_priority(b, value);
                b.priority_written = true;
            }
            return true;
        // SpuriousVector: kept. Linux: "CPU dies when writing stuff that isn't 0x7C".
        case 0x70:
            if (value != VECTOR_NONE) {
                why = "SpuriousVector written with something other than 0x7C";
                return false;
            }
            b.spurious = value;
            b.spurious_written = true;
            return true;
        default: why = "an interrupt controller register not modelled"; return false;
    }
}

} // namespace XBOX360::IIC
