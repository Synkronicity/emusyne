#pragma once
#include <atomic>
#include <array>

#include "helpers/emu_rdtsc.h"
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
    u64 task_priority{}; // +0x08: native code reads and writes it too (jit::io_spec), so atomically
    u64 spurious{};      // +0x70: the vector an acknowledge with nothing pending returns
    // A bit per vector (vector >> 2); with `fresh` after it, one doubleword (io_spec's check). Native
    // code clears its own thread's bits without the controller's lock (an acknowledge), so every
    // change to it is atomic (set_pending, clear_pending).
    u32 pending{};
    // Vectors another thread's IPI made pending in the round now running: not deliverable until the
    // next round (new_round). A real IPI takes time to reach its target while its sender runs on;
    // here threads take turns, and without this a target later in the same round could take the
    // IPI and run a whole turn before its sender ran another instruction. The 1888 kernel depends
    // on that latency: it creates a thread (0x80050EC0) and only then stores the image handle the
    // thread's first instructions read (0x800F4144, by 0x80050EDC); the thread run first read 0
    // and the kernel bugchecked 0x1E at 0x80062F18.
    u32 fresh{};
    // How many acknowledged and not yet ended (only counted: nothing asks which). The thread's own:
    // its native acknowledges and ends of interrupt keep it without the lock.
    u32 in_service_count{};
    // Which of the registers have been written since power-on.
    bool id_written{}, priority_written{}, spurious_written{};
};

// The task priority as native code may have left it (load-acquire, store-release: io_spec's).
inline u64 priority(const thread_block &b) {
    return std::atomic_ref<u64>(const_cast<u64 &>(b.task_priority)).load(std::memory_order_acquire);
}
inline void set_priority(thread_block &b, u64 v) { std::atomic_ref<u64>(b.task_priority).store(v, std::memory_order_release); }
inline u32 pending(const thread_block &b) { return std::atomic_ref<u32>(const_cast<u32 &>(b.pending)).load(std::memory_order_acquire); }
inline void set_pending(thread_block &b, u32 bits) { std::atomic_ref<u32>(b.pending).fetch_or(bits, std::memory_order_acq_rel); }
inline void clear_pending(thread_block &b, u32 bits) { std::atomic_ref<u32>(b.pending).fetch_and(~bits, std::memory_order_acq_rel); }

static_assert(offsetof(thread_block, fresh) == offsetof(thread_block, pending) + 4 && offsetof(thread_block, pending) % 8 == 0,
              "pending and fresh: one aligned doubleword (native code reads them so)");

struct core {
    std::array<thread_block, THREADS> blocks{};
    // Each thread's block's version: bumped (under the machine's lock) at every change that can
    // move what deliverable(t) says, so a thread that found nothing deliverable at a version knows
    // without the lock that nothing changed (rule 5: a thread's own interrupts its own).
    std::array<std::atomic<u32>, THREADS> version{};
    void touched(u32 t) {
        version[t].fetch_add(1, std::memory_order_release);
        if (hints[t]) std::atomic_ref<u8>(*hints[t]).store(1, std::memory_order_release);
    }
    // An access to a thread's own registers (the lock held), done: its version one up, and its hint set only where a vector is
    // pending (one that comes later sets it). A hint at every access sent each thread out of native code to look for an
    // interrupt it had just acknowledged, thousands of times a second.
    void accessed(u32 t) {
        version[t].fetch_add(1, std::memory_order_release);
        if (hints[t] && pending(blocks[t])) std::atomic_ref<u8>(*hints[t]).store(1, std::memory_order_release);
    }
    // Each thread's PPC::core::irq_hint (the machine sets them): set at every touch.
    std::array<u8 *, THREADS> hints{};
    // The controller's own lock (rule 5: a thread's accesses to its own registers need not take the
    // machine's): every entry below takes it. A spin: what it guards is a few loads and stores. Taken
    // inside the machine's lock where a caller holds that, never the other way round.
    mutable std::atomic<bool> busy{};
    struct held {
        const core &c;
        explicit held(const core &k) : c(k) {
            while (c.busy.exchange(true, std::memory_order_acquire))
                while (c.busy.load(std::memory_order_relaxed)) emu_cpu_relax();
        }
        ~held() { c.busy.store(false, std::memory_order_release); }
    };
    // Whether an IPI is held to the next round (thread_block::fresh): with the threads taking turns.
    // Free running (the threads on host threads of their own) an IPI's latency is real: none held.
    bool hold_ipis{true};
    // +0x6000, +0x6010, +0x6020, +0x6030, +0x6040: routing of the chip's own interrupt sources, as
    // the PCI bridge's slots route its devices. The kernel's connect routine (0x80065A28) writes
    // the vector in the low byte, flags in the next (4, and 1 by its mode argument) and the target
    // threads' mask from bit 16; its table (0x800407FC) sends the FSB's vector 0x6C to number 3.
    // The Xenon emulator names them MiscellaneousInterruptGeneration0-4. Kept and reported: none
    // of these sources is modelled, so none fires.
    static constexpr u32 MISC_ROUTES = 5;
    std::array<u64, MISC_ROUTES> misc{};
    std::array<bool, MISC_ROUTES> misc_written{};
    // A chip source's event has happened: bit 0x2000 of its register reads set until the register
    // is written (libxenon's xenon_set_speed and the 4532 hypervisor's HV+0x6090 write source 2,
    // wait for the bit clear, start a change and wait for it set; inferred from that use).
    static constexpr u64 MISC_DONE = 0x2000;
    std::array<bool, MISC_ROUTES> misc_done{};

    void reset() {
        const held lock(*this);
        blocks = {};
        for (u32 t = 0; t < THREADS; ++t) touched(t);
        misc = {};
        misc_written = {};
        misc_done = {};
    }
    // Chip source i's event: its done bit set, and where `raise_vector`, the vector routed there
    // (low byte) raised at the threads its mask (bits 16-23) names. Returns those, a bit each.
    u32 chip_event(u32 i, bool raise_vector);
    // An access at `offset` from BASE. False with `why` set where the register is not modelled.
    // An IPI sets `ipi_targets` (a bit per thread it reached).
    bool read(u32 offset, u32 size, u64 &value, const char *&why);
    bool write(u32 offset, u32 size, u64 value, u32 &ipi_targets, const char *&why);
    // Makes `vector` pending at the threads whose LogicalIdentification meets `mask`; returns them,
    // a bit per thread.
    u32 raise(u8 vector, u32 mask);
    u32 raise_held(u8 vector, u32 mask); // with the controller's lock held
    // A line still high: `vector` raised as by raise, unless it is still pending at one of those
    // threads or one of them has an interrupt in service (the line asks again after the end of its
    // interrupt, not while it is being taken). Returns the threads raised at, a bit each.
    u32 reassert(u8 vector, u32 mask);
    // The highest vector pending for thread t above its task priority (an IPI from this round's
    // other threads not yet), or VECTOR_NONE.
    u8 deliverable(u32 t) const;
    u8 deliverable_held(u32 t) const; // with the controller's lock held
    // A round of the threads' turns begins: IPIs sent in the last one become deliverable.
    void new_round() {
        const held lock(*this);
        for (u32 t = 0; t < THREADS; ++t)
            if (blocks[t].fresh) blocks[t].fresh = 0, touched(t);
    }
};

} // namespace XBOX360::IIC
