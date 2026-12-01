#pragma once
#include <array>

#include "helpers/int.h"

// The Xenon's interrupt controller, at physical 0x200_0005_0000: one 0x1000-byte block per hardware
// thread, then registers for the whole chip from +0x6000. Sources (documentation only): Linux's
// Xbox 360 port (arch/powerpc/platforms/xenon/interrupt.c), libxenon (xenon_soc/xenon_power.c), and
// the Xenon emulator's names for the registers (Core/XCPU/Context/XenonIIC). The 4532 hypervisor's
// own use (HV+0x1DC4, HV+0x1EC4) is what is modelled; any other register stops the machine.
//
// Each interrupt is a vector, a multiple of 4 from 0x08 to 0x78; 0x7C means none. A thread takes
// only vectors above its task priority, the highest first (Linux: "only receive interrupts higher
// than this"; PRIO_NONE is 0x7C).
namespace XBOX360::IIC {

static constexpr u64 BASE = 0x20000050000ull;
static constexpr u32 THREADS = 6;
static constexpr u32 BLOCK = 0x1000;
static constexpr u32 END = 0x8000;
static constexpr u8 VECTOR_NONE = 0x7c;

struct thread_block {
    u64 logical_id{};    // +0x00: this thread's bit in IPI masks
    u64 task_priority{}; // +0x08
    u64 spurious{};      // +0x70: the vector an acknowledge with nothing pending returns
    u32 pending{};       // a bit per vector (vector >> 2)
    // Vectors acknowledged and not yet ended, most recent last.
    std::array<u8, 32> in_service{};
    u32 in_service_count{};
    // Which of the registers have been written since power-on.
    bool id_written{}, priority_written{}, spurious_written{};
};

struct core {
    std::array<thread_block, THREADS> blocks{};

    void reset() { blocks = {}; }
    // An access at `offset` from BASE. False with `why` set where the register is not modelled.
    // An IPI sets `ipi_targets` (a bit per thread it reached).
    bool read(u32 offset, u32 size, u64 &value, const char *&why);
    bool write(u32 offset, u32 size, u64 value, u32 &ipi_targets, const char *&why);
    // Makes `vector` pending at the threads whose LogicalIdentification meets `mask`; returns them,
    // a bit per thread.
    u32 raise(u8 vector, u32 mask);
    // The highest vector pending for thread t above its task priority, or VECTOR_NONE.
    u8 deliverable(u32 t) const;
};

} // namespace XBOX360::IIC
