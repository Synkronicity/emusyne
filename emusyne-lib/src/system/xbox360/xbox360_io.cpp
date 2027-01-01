// The devices as the guest reaches them: I/O space, fuses, USB, Ethernet, the XMA decoder, the audio's frames, power.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <tuple>

#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "helpers/ram_write_log.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xbox360_bus.h"
#include "xbox360_internal.h"

namespace XBOX360 {
// An I/O-window access the flash window did not take: PCI configuration space, or a device behind a
// BAR. Anything not modelled stops the machine, naming the PCI function and BAR it falls in.
bool core::io_read(u32 io, u32 size, u64 &value) {
    char why[200];
    if (io >= PCI::CONFIG_BASE && io < PCI::CONFIG_END) {
        u32 le{};
        if (size > 4 || !pci.config_read(io - PCI::CONFIG_BASE, size, le, why, sizeof why)) {
            cpu().stop("%s", size > 4 ? "a configuration read wider than a dword" : why);
            return false;
        }
        value = swap_lanes(le, size);
        return true;
    }
    if (bar_access(io, size, false, value)) return true;
    if (cpu().stopped) return false;
    u32 bar{}, offset{};
    if (const PCI::function *f = pci.nearest_bar(io, bar, offset))
        cpu().stop("read of %u bytes at I/O %08x: PCI %s BAR%u +0x%x, not modelled", size, io, f->name, bar, offset);
    else
        cpu().stop("read of %u bytes at I/O %08x: no device there is modelled", size, io);
    return false;
}

bool core::io_write(u32 io, u32 size, u64 value_in) {
    u64 value = value_in;
    char why[200];
    if (io >= PCI::CONFIG_BASE && io < PCI::CONFIG_END) {
        audio_io.store(0, std::memory_order_release); // a BAR may move: found again by a locked access
        xma_io.store(0, std::memory_order_release);
        gpu_io.store(0, std::memory_order_release);
        if (size > 4 ||
            !pci.config_write(io - PCI::CONFIG_BASE, size, static_cast<u32>(swap_lanes(value, size)), why, sizeof why)) {
            cpu().stop("%s", size > 4 ? "a configuration write wider than a dword" : why);
            return false;
        }
        return true;
    }
    if (bar_access(io, size, true, value)) return true;
    if (cpu().stopped) return false;
    u32 bar{}, offset{};
    if (const PCI::function *f = pci.nearest_bar(io, bar, offset))
        cpu().stop("write of %u bytes (%llx) at I/O %08x: PCI %s BAR%u +0x%x, not modelled", size,
                 static_cast<unsigned long long>(value), io, f->name, bar, offset);
    else
        cpu().stop("write of %u bytes (%llx) at I/O %08x: no device there is modelled", size,
                 static_cast<unsigned long long>(value), io);
    return false;
}

// The fuse block's control doublewords (FUSE_BASE + 0x2000-0x2FFF): kept and read back, reported.
bool core::fuse_access(u64 physical, u32 size, bool writing, u64 &value) {
    if (physical < FUSE_BASE + 0x2000 || physical >= FUSE_BASE + 0x3000) return false;
    if (size != 8 || (physical & 7)) {
        cpu().stop("%s of %u bytes at the fuse block +0x%llx: not a whole doubleword", writing ? "write" : "read", size,
                   static_cast<unsigned long long>(physical - FUSE_BASE));
        return true;
    }
    if (writing) fuse_control[physical] = value;
    else value = fuse_control.contains(physical) ? fuse_control[physical] : 0;
    report_unmodelled("xbox360 fuses", "the fuse block's control doublewords (+0x2000-0x2FFF): kept and read back as written, "
                                       "no fuse burned (no source describes them)", physical - FUSE_BASE);
    static const bool trace = test_env("XBOX360_FUSE_TRACE") != nullptr;
    if (trace) {
        const PPC::core &c = cpu();
        std::fprintf(stderr, "[fuse] thread %u pc %08llx: %s +0x%04llx %s %016llx\n", static_cast<unsigned>(&c - threads.data()),
                     static_cast<unsigned long long>(c.cia), writing ? "write" : "read ", static_cast<unsigned long long>(physical - FUSE_BASE),
                     writing ? "<-" : "->", static_cast<unsigned long long>(value));
    }
    return true;
}

bool core::native_register(PPC::core &c, u64 ea, u32 size, bool store, PPC::jit::io_spec &s) {
    // XBOX360_NO_IO_SPECS=1: none; =iic or =audio: that one's not.
    static const char *off = test_env("XBOX360_NO_IO_SPECS");
    static const bool no_iic = off && (std::strcmp(off, "audio") != 0), no_audio = off && (std::strcmp(off, "iic") != 0);
    PPC::core *was = running;
    if (!tls_cpu) running = &c;
    const translation t = translate(ea, store ? access::write : access::read);
    if (t.what == translation::kind::fault || t.what == translation::kind::ram) {
        running = was;
        return false;
    }
    const u64 physical = t.physical;
    const u32 reg = static_cast<u32>((physical - IIC::BASE) % IIC::BLOCK);
    using spec = PPC::jit::io_spec;
    const spec::kind_t kind = physical < IIC::BASE || physical >= IIC::BASE + THREADS * IIC::BLOCK || size != 8 ? spec::NONE
                              : reg == 0x08                  ? (store ? spec::PRIORITY : spec::READ)
                              : reg == 0x50 && !store        ? spec::ACK
                              : reg == 0x60 && store         ? spec::EOI
                              : reg == 0x68 && store         ? spec::PRIORITY
                                                             : spec::NONE;
    if (!no_iic && kind != spec::NONE) {
        const u32 t0 = static_cast<u32>((physical - IIC::BASE) / IIC::BLOCK);
        auto &b = iic.blocks[t0];
        s.kind = kind;
        s.ea = ea;
        s.word = &b.task_priority;
        s.check = &b.pending; // pending, then fresh: one doubleword
        s.signal = &iic.version[t0];
        s.tally = reg >= 0x50 ? &b.in_service_count : nullptr;
        // The code is the threads' alike, each reaching its own block: where all six blocks lie at
        // addresses a block apart as they do in RAM (as the kernel maps them), the run of six.
        const u64 first = ea - u64{t0} * IIC::BLOCK;
        bool linear = ea >= u64{t0} * IIC::BLOCK;
        for (u32 i = 0; linear && i < THREADS; ++i) {
            const translation u = translate(first + u64{i} * IIC::BLOCK, store ? access::write : access::read);
            linear = u.what != translation::kind::fault && u.what != translation::kind::ram && u.physical == IIC::BASE + u64{i} * IIC::BLOCK + reg;
        }
        if (linear) {
            s.ea = first;
            s.word = &iic.blocks[0].task_priority;
            s.check = &iic.blocks[0].pending;
            s.signal = &iic.version[0];
            s.tally = reg >= 0x50 ? &iic.blocks[0].in_service_count : nullptr;
            s.count = THREADS;
            s.ea_stride = IIC::BLOCK;
            s.word_stride = sizeof(IIC::thread_block);
        }
        running = was;
        return true;
    }
    if (u32 io{}; !no_audio && !store && size == 4 && io_window(physical, 4, io))
        if (const u32 base = audio_io.load(std::memory_order_acquire); base && (io - base == 0x4 || io - base == 0x14)) {
            s.kind = PPC::jit::io_spec::READ;
            s.ea = ea;
            s.word = &audio_pub[(io - base) >> 4];
            running = was;
            return true;
        }
    running = was;
    return false;
}

// An OHCI controller's registers (component/usb/ohci.h), little-endian, 32-bit only.
bool core::ohci_access(u32 which, u32 offset, u32 io, u32 size, bool writing, u64 &value) {
    ::USB::OHCI::core &h = ohci[which];
    u32 v = writing ? static_cast<u32>(swap_lanes(value, size)) : 0;
    const bool ok = writing ? h.write(offset, static_cast<u8>(size), v) : h.read(offset, static_cast<u8>(size), v, machine_cycles);
    if (!ok) {
        cpu().stop("%s of %u bytes at I/O %08x: PCI USB OHCI %u BAR0 +0x%x: %s", writing ? "write" : "read", size, io, which,
                   offset, size != 4 ? "OHCI registers take 32-bit accesses" : "an OHCI register not modelled");
        return false;
    }
    if (!writing) value = swap_lanes(v, size);
    // A doorbell (HcCommandStatus CLF, BLF) is taken up at once, as hardware takes it within the frame.
    if (writing && offset == 0x08 && h.operational() && ohci_bus_master(which)) h.service_lists(ohci_memory());
    ohci_interrupt(which);
    return true;
}

// Whether an OHCI controller may reach memory: its PCI command register's bus master enable.
bool core::ohci_bus_master(u32 which) const {
    for (const auto &f : pci.functions)
        if (f.bus == 1 && f.device == (which ? 5 : 4) && f.fn == 0) return (f.command & 4) != 0;
    return false;
}

::USB::OHCI::memory core::ohci_memory() {
    return {this,
            [](void *ctx, u32 address, void *data, u32 size) {
                auto *m = static_cast<core *>(ctx);
                if (!m->ram || static_cast<u64>(address) + size > RAM_SIZE) return false;
                m->settle_kept(address, size);
                std::memcpy(data, m->ram + address, size);
                return true;
            },
            [](void *ctx, u32 address, const void *data, u32 size) {
                auto *m = static_cast<core *>(ctx);
                if (!m->ram || static_cast<u64>(address) + size > RAM_SIZE) return false;
                m->settle_kept(address, size);
                std::memcpy(m->ram + address, data, size);
                jsm::g_ram_write_log.note(m->ram + address, size);
                return true;
            }};
}

void core::ohci_frames() {
    for (u32 i = 0; i < ohci.size(); ++i) {
        ::USB::OHCI::core &h = ohci[i];
        if (h.operational() && ohci_bus_master(i)) h.run_frame(ohci_memory());
        h.next_frame = h.operational() ? (machine_cycles / CLOCK_PERIOD + 1) * CLOCK_PERIOD : 0;
        ohci_interrupt(i);
    }
}

void core::ohci_interrupt(u32 which) {
    pci_line(which ? 6 : 4, ohci[which].irq(), ohci_irq[which]);
}

// An EHCI controller's registers (component/usb/ehci.h), little-endian, against machine time.
bool core::ehci_access(u32 which, u32 offset, u32 io, u32 size, bool writing, u64 &value) {
    ::USB::EHCI::core &e = ehci[which];
    const char *why = "";
    u32 v = writing ? static_cast<u32>(swap_lanes(value, size)) : 0;
    const bool ok = writing ? e.write(offset, size, v, machine_cycles, why) : e.read(offset, size, v, machine_cycles, why);
    if (!ok) {
        cpu().stop("%s of %u bytes at I/O %08x: PCI USB EHCI %u BAR0 +0x%x: %s", writing ? "write" : "read", size, io, which,
                   offset, why);
        return false;
    }
    if (!writing) value = swap_lanes(v, size);
    ehci_interrupt(which);
    return true;
}

void core::ehci_interrupt(u32 which) {
    pci_line(which ? 7 : 5, ehci[which].irq(), ehci_irq[which]);
}

// The Fast Ethernet controller's registers (xbox360_ethernet.h), little-endian.
bool core::ethernet_access(u32 offset, u32 io, u32 size, bool writing, u64 &value) {
    char why[240];
    u32 v = writing ? static_cast<u32>(swap_lanes(value, size)) : 0;
    const bool ok = writing ? ethernet.write(offset, size, v, why, sizeof why) : ethernet.read(offset, size, v, why, sizeof why);
    if (!ok) {
        cpu().stop("%s of %u bytes at I/O %08x: %s", writing ? "write" : "read", size, io, why);
        return false;
    }
    if (!writing) value = swap_lanes(v, size);
    return true;
}

// The XMA decoder's registers (xma_guard held): the kicks, stops and running bits are the decoder's (xbox360_xma.h).
bool core::xma_access(u32 offset, bool writing, u64 &value, char *why, size_t why_size, bool *beside) {
    if (xmad.trace) {
        // XBOX360_XMA_TRACE: each place in the guest's code that reaches a decoder register (its
        // thread, pc and link register), the first time only.
        static std::set<std::tuple<u32, bool, u32, u32>> seen;
        const PPC::core &by = cpu();
        const u32 pc = static_cast<u32>(by.regs.pc), lr = static_cast<u32>(by.regs.lr);
        if (seen.size() < 4096 && seen.insert({offset, writing, pc, lr}).second)
            std::fprintf(stderr, "[xma] %s +0x%03x by thread %u pc %08x lr %08x (value %08x)\n", writing ? "write" : "read", offset,
                         static_cast<unsigned>(&by - threads.data()), pc, lr, writing ? static_cast<u32>(swap_lanes(value, 4)) : 0u);
    }
    u32 reg = static_cast<u32>(swap_lanes(value, 4));
    if (writing && offset >= 0x140 && offset <= 0x164 && !(offset & 3)) {
        // A kick: the contexts named run (xbox360_xma.h), served at once, then each millisecond. XBOX360_XMA_KICK=0: from
        // the next millisecond, as before 2026-12-16.
        static const bool at_once = !(test_env("XBOX360_XMA_KICK") && test_env("XBOX360_XMA_KICK")[0] == '0');
        const u32 word = (offset - 0x140) / 4, bits = static_cast<u32>(swap_lanes(value, 4));
        xmad.kick(word, bits);
        if (u32 contexts; at_once && ram && xma.peek(0x0, contexts)) {
            const u64 now = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
            if (beside) *beside = xmad.leave_kicked(word, bits, ram, RAM_SIZE, contexts, now);
            else xmad.serve_kicked(word, bits, ram, RAM_SIZE, contexts, now);
        }
        return true;
    }
    if (writing) {
        // A lock (+0x240-0x264) or clear (+0x280-0x2A4) stops the contexts it names.
        if (!(offset & 3) && ((offset >= 0x240 && offset <= 0x264) || (offset >= 0x280 && offset <= 0x2a4))) {
            u32 array = 0;
            if (!xma.peek(0x0, array)) array = 0;
            const u32 word = (offset - (offset >= 0x280 ? 0x280 : 0x240)) / 4;
            if (ram && array) xmad.serve_pending(word, reg, ram, RAM_SIZE, array, std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire));
            xmad.stop(word, reg, offset >= 0x280, ram, ram ? RAM_SIZE : 0, array);
        }
        return xma.write(offset, reg, why, why_size);
    }
    if (offset == 0x18) {
        // The context being decoded (Xenia's CurrentContextIndex, low 9 bits): the exports wait
        // while it is the one they release (1888: 0x800CA4B0). The contexts are served between
        // slices (xbox360_xma.h), so none is mid-decode when the CPU looks: 0x1FF, an index no
        // context has (320 of them; inferred).
        value = swap_lanes(0x1ff, 4);
        return true;
    }
    if (offset >= 0x40 && offset <= 0x64) {
        // The XMA decoder's running contexts, a bit each (+0x40, ten words: xbox360_bar_registers.cpp,
        // xma_registers): those kicked and not locked or cleared since (inferred: the exports read
        // it before locking one).
        value = swap_lanes(xmad.running[(offset - 0x40) / 4], 4);
        return true;
    }
    if (!xma.read(offset, reg, why, why_size)) return false;
    value = swap_lanes(reg, 4);
    return true;
}

// A frame an engine played. The first engine's (the analogue outputs) to the host: two 16-bit
// samples, little-endian, left in the low half (libxenon's sound.c writes "little-endian 16-bit
// stereo PCM" for it; the kernel's own format is taken to be the same: +0xC's fields have no
// source). The second (the digital output) is not heard: the 1888 dashboard sends IEC 61937
// bursts there (sync words F872 and 4E1F, data type 3, a pause: the Dolby Digital path idle).
// XBOX360_AUDIO_TRACE prints each second's peak of each engine and its first words.
void core::audio_frame(u32 engine, u32 value) {
    const i16 left = static_cast<i16>(value & 0xffff), right = static_cast<i16>(value >> 16);
    if (audio_trace) {
        auto &t = audio_stats[engine & 1];
        t.peak = std::max({t.peak, std::abs(static_cast<i32>(left)), std::abs(static_cast<i32>(right))});
        if (t.frames < 16 && t.shown < 4) std::fprintf(stderr, "[xbox360 audio] engine %u word %08x\n", engine, value);
        if (++t.frames == 48000) {
            ++t.shown;
            std::fprintf(stderr, "[xbox360 audio] engine %u: a second's peak %d (frame %llu)\n", engine, t.peak, static_cast<unsigned long long>(frames));
            const u32 shown = t.shown;
            t = {};
            t.shown = shown;
        }
    }
    if (engine || !audio_ring) return;
    report_unmodelled("xbox360 audio", "the first engine's frames to the host as 48 kHz 16-bit little-endian stereo (libxenon's format)");
    audio_ring->push(left / 32768.0f, right / 32768.0f);
}

bool core::audio_interrupt() { return pci_line(12, audio.irq(), audio_irq); }

// The CPU power register's changes (soc.h, CPU_POWER): a VID asked for is done at once; a clock
// ratio takes effect once every thread has stopped, then raises chip source 2's vector, which wakes
// the thread that asked. Called after each SoC write and each thread that stops itself.
void core::cpu_power_settle() {
    if (soc.cpu_vid_changed) {
        soc.cpu_vid_changed = false;
        iic.chip_event(2, false);
    }
    if (!soc.cpu_ratio_pending) return;
    for (const auto &c : threads)
        if (!c.suspended) return;
    soc.cpu_ratio = soc.cpu_ratio_pending;
    soc.cpu_ratio_pending = 0;
    const u32 targets = iic.chip_event(2, true);
    if (!targets)
        report_unmodelled("xbox360 SoC", "CPU power: a clock ratio changed with chip source 2 routed nowhere: no thread wakes");
    interrupt_wakes(targets);
}

void core::interrupt_wakes(u32 targets) {
    if (targets) park_event_sources[2].fetch_add(1, std::memory_order_relaxed), note_event();
    for (u32 t = 0; t < THREADS; ++t) {
        if (!((targets >> t) & 1)) continue;
        if (irq_latency) {
            u64 none = 0;
            irq_raised[t].compare_exchange_strong(none, host_clock.counter() << 1 | (free_bells[t].sleeping.load(std::memory_order_relaxed) ? 1 : 0),
                                                  std::memory_order_relaxed);
        }
        // Free running: a thread parked or between chunks takes it at once (its bell).
        if (free_running.load(std::memory_order_acquire)) free_wake(t);
        if (!threads[t].suspended) continue;
        // Without the machine's lock (the GPU's or the interrupt controller's own paths), a wake's
        // change to the thread waits for the timeline's next step.
        if (threaded && machine_mutex.owner.load(std::memory_order_relaxed) != machine_lock::me()) {
            deferred_wakes.fetch_or(1u << t, std::memory_order_acq_rel);
            if (device_timeline) free_wake(DEVICE);
            continue;
        }
        if (threads[t].shared->tscr & 0x100000u) {
            wake_thread(t, 0b100);
        } else if (!ever_ran[t]) {
            report_unmodelled("xbox360 threads",
                              "an external interrupt starts a thread that has never run (inferred from the hypervisor's IPI wake code)", t);
            wake_thread(t, 0b100);
        }
    }
}
} // namespace XBOX360
