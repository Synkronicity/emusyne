// The hard drive's and the disc drive's transfers, answered when a drive would have them, and the interrupts they raise.
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <vector>

#include "helpers/emu_rdtsc.h"
#include "helpers/ram_write_log.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "helpers/wall_stamp.h"
#include "xbox360_bus.h"
#include "xbox360_internal.h"

namespace XBOX360 {

namespace {
// XBOX360_DISK_CENSUS=1: each place (direction, first sector, sectors) the hard disk was asked for, and how often.
struct disk_place {
    u64 times{}, first_frame{}, last_frame{};
};
std::mutex disk_places_lock;
std::map<std::array<u32, 3>, disk_place> disk_places;

void disk_census(u32 way, u32 lba, u32 count, u64 frame) {
    static const bool on = test_env("XBOX360_DISK_CENSUS") != nullptr;
    if (!on) return;
    const std::lock_guard held(disk_places_lock);
    disk_place &p = disk_places[{way, lba, count}];
    if (!p.times++) p.first_frame = frame;
    p.last_frame = frame;
}
} // namespace

void core::print_disk_census() const {
    const std::lock_guard held(disk_places_lock);
    if (disk_places.empty()) return;
    std::vector<std::pair<u64, std::array<u32, 3>>> most;
    std::map<u32, u64> sizes[2];
    for (const auto &[at, p] : disk_places) most.emplace_back(p.times, at), sizes[at[0]][at[2]] += p.times;
    std::sort(most.rbegin(), most.rend());
    std::fprintf(stderr, "[xbox360 disk] %zu places; reads by sectors:", disk_places.size());
    for (const auto &[n, times] : sizes[0]) std::fprintf(stderr, " %u x%llu", n, static_cast<unsigned long long>(times));
    std::fprintf(stderr, "; writes:");
    for (const auto &[n, times] : sizes[1]) std::fprintf(stderr, " %u x%llu", n, static_cast<unsigned long long>(times));
    std::fprintf(stderr, "\n");
    for (size_t i = 0; i < most.size() && i < 30; ++i) {
        const disk_place &p = disk_places[most[i].second];
        std::fprintf(stderr, "[xbox360 disk]   %s sector %08x, %u sectors: %llu times, frames %llu to %llu\n", most[i].second[0] ? "write" : "read",
                     most[i].second[1], most[i].second[2], static_cast<unsigned long long>(p.times), static_cast<unsigned long long>(p.first_frame),
                     static_cast<unsigned long long>(p.last_frame));
    }
}

// A SATA port's registers (xbox360_sata.h). Its registers are little-endian; after each access the
// port moves any DMA it is ready for, through RAM, and its interrupt is noted.
bool core::sata_access(SATA::port &port, u32 bar, u32 offset, u32 io, u32 size, bool writing, u64 &value) {
    const char *why = "";
    const bool in_cdb = port.drive.cdb_phase; // before the write that may end it
    struct access_time {
        disk_use *u;
        u64 from;
        ~access_time() {
            if (!u) return;
            u->accesses.fetch_add(1, std::memory_order_relaxed);
            u->ticks.fetch_add(emu_rdtsc() - from, std::memory_order_relaxed);
        }
    } timed{&port == &sata_hdd ? &disk_used : nullptr, emu_rdtsc()};
    if (&port == &sata_hdd && writing && bar == 0 && offset == 7)
        if (const u32 command = static_cast<u32>(swap_lanes(value, size)) & 0xff; command == 0xc8 || command == 0xca) {
            const u32 way = command == 0xca, count = port.drive.sec_count ? port.drive.sec_count : 256;
            disk_used.commands[way].fetch_add(1, std::memory_order_relaxed);
            disk_used.sectors[way].fetch_add(count, std::memory_order_relaxed);
            disk_census(way, (u32{port.drive.drvhead} & 0xf) << 24 | u32{port.drive.lba2} << 16 | u32{port.drive.lba1} << 8 | port.drive.lba0, count,
                        xenos_gpu.cp.frame.load(std::memory_order_relaxed));
        }
    const u64 sent_at = in_cdb && &port == &sata_dvd ? emu_rdtsc() : 0;
    const bool ok = writing ? port.write(bar, offset, size, swap_lanes(value, size), why) : port.read(bar, offset, size, value, why);
    if (sent_at && !port.drive.cdb_phase && port.drive.cdb[0] == 0x28) {
        disc_used.commands[0].fetch_add(1, std::memory_order_relaxed);
        disc_used.sectors[0].fetch_add(4 * (u64{port.drive.cdb[7]} << 8 | port.drive.cdb[8]), std::memory_order_relaxed);
        disc_used.ticks.fetch_add(emu_rdtsc() - sent_at, std::memory_order_relaxed);
    }
    if (!ok) {
        cpu().stop("%s of %u bytes at I/O %08x: SATA %s BAR%u +0x%x: %s", writing ? "write" : "read", size, io, port.name,
                   bar, offset, why);
        return false;
    }
    if (!writing) value = swap_lanes(value, size);
    // XBOX360_DVD_TRACE: who sent each packet command (the drive prints the command itself).
    if (in_cdb && !port.drive.cdb_phase && port.drive.trace_packets) {
        std::fprintf(stderr, "[ATAPI] sent at machine cycle %llu by a thread at pc %08llx lr %08llx\n",
                     static_cast<unsigned long long>(machine_cycles), static_cast<unsigned long long>(cpu().regs.pc),
                     static_cast<unsigned long long>(cpu().regs.lr));
        print_back_chain(cpu().regs.gpr[1]);
    }
    if (sata_trace && writing && bar == 0) {
        const ATA::core &d = port.drive;
        if (offset == 7)
            std::printf("[sata] %s command %02x: features %02x count %02x lba %02x %02x %02x device %02x\n", port.name,
                        static_cast<unsigned>(value & 0xff), d.features, d.sec_count, d.lba0, d.lba1, d.lba2, d.drvhead);
        else if (offset == 0xa)
            std::printf("[sata] %s device control %02x\n", port.name, static_cast<unsigned>(value & 0xff));
        else if (offset == 0 && in_cdb)
            std::printf("[sata] %s packet data %0*llx\n", port.name, static_cast<int>(2 * size),
                        static_cast<unsigned long long>(swap_lanes(value, size)));
    }
    sata_lines[&port == &sata_dvd ? 0 : 1].driver = static_cast<u32>(&cpu() - threads.data());
    if (!sata_paced(port)) sata_move(port, true);
    return true;
}

// The disc read that waited for the host is over (disc_reads): the drive has its data, and it moves if the driver has
// started its transfer already. A drive timed by its bytes counts from now, with those to count.
void core::disc_data_came() {
    if (!sata_dvd.drive.take_late()) return;
    if (drive_timing_mode == 2) sata_delays[0] = {};
    if (!sata_paced(sata_dvd)) sata_move(sata_dvd);
}

// Whether a port's transfer is held for its time (sata_delays), counted from the driver's start of it.
bool core::sata_paced(SATA::port &port) {
    // XBOX360_SATA_DELAY_US=n (a test of timing; none by default): a transfer the driver starts moves,
    // and its interrupt comes, n microseconds of machine time later (advance_machine), not at once.
    static const u64 delay = test_env("XBOX360_SATA_DELAY_US") ? std::strtoull(test_env("XBOX360_SATA_DELAY_US"), nullptr, 0) * 3200 : 0;
    // The DVD's timing (drive_timing_mode: the option's or the title's). Realistic: a transfer held for
    // its staged bytes at the drive's ~12 MB a second of machine time, as a drive reads (Deus Ex streams
    // its files through a 1 MB buffer its game thread drains each frame; with every read at once the
    // buffer filled to its last byte between two drains, and a file starting there got a first chunk
    // of one byte, which its loader reads four bytes of: "Wrong DRM version data 81316b"). Fast: held
    // to just after the request (the next pass of the machine's loop). Instant: moved inside it.
    // XBOX360_DVD_MBPS=n: realistic at n MB a second (0 instant), whatever the option says.
    static const char *const forced_mbps = test_env("XBOX360_DVD_MBPS");
    const u64 dvd_mbps = forced_mbps ? std::strtoull(forced_mbps, nullptr, 0) : drive_timing_mode == 2 ? 12 : 0;
    const bool dvd_fast = !forced_mbps && drive_timing_mode == 1 && &port == &sata_dvd;
    const bool dvd_paced = (dvd_mbps && &port == &sata_dvd) || dvd_fast;
    // The drive's shortest turn: no disc read ends sooner than this after the driver starts its transfer, whatever the
    // mode (machine time, counted from now and not from the timeline's last step, which is up to a millisecond old).
    // A real drive takes a few hundred microseconds over its fastest command; one that answers in none reaches
    // orderings no console has. BioShock 2, at its sign-in: the main thread (priority 13, processor 0) raises a loader
    // thread's priority to 14, sets its processor to 1 (KeSetAffinityThread, 17559: 0x80070378) and lowers it again,
    // while the loader waits for a disc read on processor 0. Where that read ended in between, the loader stood as
    // processor 0's next thread, about to take it from the main thread; the kernel's move of such a thread (0x8007792C)
    // looks for another ready thread to stand in, finds none and names the idle thread; the main thread, lowering its
    // level, gives way to it and goes to processor 0's ready queue, which the idle loop (0x8007588C) reads only when
    // told to. Every processor idle and no picture, in 5 of 24 runs with reads ending at once and 0 of 17 with this
    // hold; it costs the load nothing (10,900 reads in its heaviest 5 s against 10,500; 7,700 at 500 us). The kernel's
    // own flaw, there on a console too, where the read cannot end inside those few microseconds.
    // XBOX360_DVD_MIN_US=n (a test switch; 0: none).
    static const u64 dvd_floor = (test_env("XBOX360_DVD_MIN_US") ? std::strtoull(test_env("XBOX360_DVD_MIN_US"), nullptr, 0) : 250) * 3200;
    // The hard disk's, where the game's row in titles[] has one; the others' commands take none.
    // XBOX360_HDD_MIN_US=n (a test switch): for any game. DVD timing "Instant" has none either.
    static const char *const forced_disk = test_env("XBOX360_HDD_MIN_US");
    const u64 disk_floor = (forced_disk ? std::strtoull(forced_disk, nullptr, 0) : title_disk_us) * 3200;
    const bool disk_paced = &port == &sata_hdd && drive_timing_mode && disk_floor;
    if (delay || dvd_paced || disk_paced) {
        sata_delay &d = sata_delays[&port == &sata_dvd ? 0 : 1];
        if (!(port.dma.command & 1)) {
            d.due = 0;
            d.released = false;
        } else {
            if (!d.due) {
                u64 hold = delay;
                if (dvd_paced && dvd_mbps) {
                    const ATA::core &drive = port.drive;
                    const u64 staged = drive.dma_data.size() > drive.dma_position ? drive.dma_data.size() - drive.dma_position : 0;
                    hold += staged * 3200 / dvd_mbps;
                }
                const bool free = device_thread && free_running.load(std::memory_order_acquire);
                u64 from = machine_cycles;
                if (const u64 floor = dvd_paced ? dvd_floor : disk_paced ? disk_floor : 0) {
                    hold = std::max(hold, floor);
                    if (free) from = std::max(from, rt_machine_at(host_clock.counter()));
                }
                d.due = from + std::max<u64>(hold, 1);
                d.released = false;
                // Free running, the machine's thread sleeps to the next event it knew of, up to a millisecond away (the
                // clock's tick), and this hold ended only there: a transfer the driver started after its data was ready
                // waited that long whatever its hold, and small reads came at ~500 a second (BioShock 2's menu load: 2,500
                // reads of 6 KB in 5 s, two thirds of it idle, no picture for 6.5 s). Rung, it steps the timeline now and
                // sleeps to this hold's end. XBOX360_SATA_WAKE=0 (a test switch): as before.
                static const bool wakes = !(test_env("XBOX360_SATA_WAKE") && test_env("XBOX360_SATA_WAKE")[0] == '0');
                if (wakes && free) free_wake(DEVICE);
            }
            if (!d.released) return true;
        }
    }
    return false;
}

// A SATA port's bus master moves what it is ready to, and its interrupt goes to the PCI line. Called at every access to the
// port's registers, ~16 a command, most with nothing to move; timed by the counter (the host's steady clock takes ~0.6 us
// in the VM: Red Dead Redemption copies its disc to the hard disk by ~3,500 commands a second as it plays, and its busiest
// thread spent 6% of its time asking the time here).
void core::sata_move(SATA::port &port, bool driver) {
    const u64 t0 = blank_trail_now.on ? host_clock.counter() : 0;
    const bool moves = (port.dma.status & 1) && (port.dma.command & 1) && port.drive.dma_pending;
    if (moves) sata_transfer(port);
    if (t0) {
        // (XBOX360_VBLANK_LOG=2: a move of over a millisecond, for the timeline's long steps.)
        const u64 t1 = host_clock.counter();
        if (t1 - t0 > host_clock.counter_hz / 1000)
            std::fprintf(stderr, "[long move] %s: %.2f ms in the transfer (moves %d, %u bytes staged, at %u)\n", port.name,
                         static_cast<double>(t1 - t0) * 1e3 / static_cast<double>(host_clock.counter_hz), moves ? 1 : 0,
                         static_cast<unsigned>(port.drive.dma_data.size()), static_cast<unsigned>(port.drive.dma_position));
    }
    if (port.irq_rose()) {
        if (sata_trace) std::printf("[sata] %s interrupt (status %02x)\n", port.name, port.drive.status);
        const u32 n = &port == &sata_dvd ? 0 : 1;
        sata_line &l = sata_lines[n];
        // 5 us: sata_answer's look at the driver decides, not the time, and at 30 the device thread woken here slept once
        // more until it was over (Red Dead Redemption's installing, commands a second: 4,300-4,400 with the line rising
        // in the access, 3,600-3,800 at 5 us, 2,700 at 30). XBOX360_SATA_ANSWER_US=n (a test switch; 0: in the access).
        static const u64 answer = (test_env("XBOX360_SATA_ANSWER_US") ? std::strtoull(test_env("XBOX360_SATA_ANSWER_US"), nullptr, 0) : 5) * 3200;
        if (!answer) {
            pci_interrupt(n + 1);
            return;
        }
        const bool free = device_thread && free_running.load(std::memory_order_acquire);
        const u64 now = free ? std::max(machine_cycles, rt_machine_at(host_clock.counter())) : machine_cycles;
        // (One still waiting keeps its time: sata_answer's limit counts from the first.)
        if (!l.due) l.rose = now;
        l.due = std::max<u64>(now + (driver ? answer : 0), 1);
        if (driver && free) free_wake(DEVICE);
    }
}

// A port's interrupt reaches its line (advance_machine, when it is due). A drive answers a command some time after the store
// that gives it; one that answers inside the store reaches orderings no console has. The kernel's drivers give their
// commands with the interrupt object's lock held, at the interrupt's own level, and the interrupt goes to another
// thread. Far Cry 3, starting: thread 2 calls every other thread (KeFlush*: an IPI of priority 0x78, sent at a low level)
// and waits for all of them to come; thread 4 gives the DVD drive a packet command; the drive's interrupt lands on
// thread 2, whose dispatcher (0x80076268) spins on the lock thread 4 holds; and thread 4 takes the call (0x80078694)
// before it lets go of the lock. Every thread waits for another for good.
// The time alone leaves that open to a host that stops the driver's thread for longer, so an interrupt that is due waits on
// while that thread's task priority still masks it, as it does from the lock's taking to its release: a console's driver is
// long out of there. Not for ever: 100 ms, reported.
void core::sata_answer(u32 n) {
    static constexpr u64 AGAIN = 30 * 3200, LIMIT = 100'000 * 3200;
    sata_line &l = sata_lines[n];
    // The driver read the drive's status before the line rose: INTRQ has fallen again, no interrupt. (A command that ends
    // while the one before still waits here renews its time: one line, high for both.)
    if (const ATA::core &d = (n ? sata_hdd : sata_dvd).drive; !d.irq || (d.devctl & 0x02)) {
        l.due = 0;
        ++l.taken_back;
        return;
    }
    u32 route{};
    if (pci_bridge.peek(0x10 + (n + 1) * 4, route) && IIC::priority(iic.blocks[l.driver]) >= ((route & 0x3f) << 2)) {
        if (machine_cycles - l.rose < LIMIT) {
            l.due = machine_cycles + AGAIN;
            ++l.put_off;
            return;
        }
        report_unmodelled("xbox360 SATA", "a drive's interrupt waited 100 ms for its driver's thread to lower its priority: raised (by port)", n);
    }
    l.due = 0;
    const bool free = device_thread && free_running.load(std::memory_order_acquire);
    const u64 now = free ? std::max(machine_cycles, rt_machine_at(host_clock.counter())) : machine_cycles, took = now - std::min(now, l.rose);
    ++l.raised;
    l.cycles += took;
    l.worst = std::max(l.worst, took);
    pci_interrupt(n + 1);
}

void core::sata_transfer(SATA::port &port) {
    const ATA::bus_master::memory mem{this,
        [](void *ctx, u64 address, u8 *out, u32 bytes) {
            auto *m = static_cast<core *>(ctx);
            if (!m->ram || address + bytes > RAM_SIZE) return false;
            m->settle_kept(static_cast<u32>(address), bytes);
            std::memcpy(out, m->ram + address, bytes);
            return true;
        },
        [](void *ctx, u64 address, const u8 *in, u32 bytes) {
            auto *m = static_cast<core *>(ctx);
            if (!m->ram || address + bytes > RAM_SIZE) return false;
            m->settle_kept(static_cast<u32>(address), bytes);
            std::memcpy(m->ram + address, in, bytes);
            // A store from the emulator's own code, which the RAM write log's protection does not
            // see: noted (a texture streamed from disc is read by the GPU after it).
            jsm::g_ram_write_log.note(m->ram + address, bytes);
            XENOS::note_device_write(static_cast<u32>(address), static_cast<u32>(address + bytes));
            m->xenos_gpu.cp.drives_read.fetch_add(bytes, std::memory_order_relaxed);
            return true;
        }};
    const u64 started = emu_rdtsc();
    port.run_dma(mem);
    if (blank_trail_now.on && (emu_rdtsc() - started) * 1000 / emu_rdtsc_hz() >= 1)
        std::fprintf(stderr, "[long move] %s: run_dma itself %.2f ms\n", port.name, static_cast<double>(emu_rdtsc() - started) * 1e3 / static_cast<double>(emu_rdtsc_hz()));
    {
        const u64 ns = (emu_rdtsc() - started) * 1'000'000'000 / emu_rdtsc_hz();
        sata_hold &h = sata_holds[&port == &sata_dvd ? 0 : 1];
        h.moves.fetch_add(1, std::memory_order_relaxed);
        h.ns.fetch_add(ns, std::memory_order_relaxed);
        for (u64 worst = h.worst_ns.load(std::memory_order_relaxed); ns > worst && !h.worst_ns.compare_exchange_weak(worst, ns);) {}
        if (ns > 1'000'000) h.over_1ms.fetch_add(1, std::memory_order_relaxed);
        if (ns > 5'000'000) {
            // Each long one (the first 500), to set beside a stutter in a recording: its port, how long,
            // the guest thread it held, and the wall clock's time.
            if (h.over_5ms.fetch_add(1, std::memory_order_relaxed) < 500) {
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[xbox360] %s SATA %s transfer held guest thread %u for %.1f ms\n", stamp, port.name,
                             static_cast<unsigned>(&cpu() - threads.data()), ns / 1e6);
            }
        }
    }
}

// A device's interrupt line rising, through the PCI bridge's routing slot (xbox360_bar_registers.cpp,
// pci_bridge): if the slot is enabled, its vector becomes pending at its target threads. The bridge's
// +0xC mask is not modelled: reported. Lines that stay high go through pci_line.
void core::pci_interrupt(u32 slot) {
    u32 route{};
    if (!pci_bridge.peek(0x10 + slot * 4, route) || !(route & 0x800000u)) {
        report_unmodelled("xbox360 PCI bridge", "an interrupt through a routing slot not enabled: dropped (by slot)", slot);
        return;
    }
    report_unmodelled("xbox360 PCI bridge", "the +0xC mask is not applied to interrupts");
    interrupt_wakes(iic.raise(static_cast<u8>((route & 0x3f) << 2), (route >> 8) & 0x3f));
}

// Level sensitivity. Taken edge by edge, a line one status bit kept high while another set lost that
// one for good: BioShock Infinite's launch hung so in most runs, the kernel's audio interrupt clearing
// one engine's status while the other's stayed set, the first engine finishing a descriptor before
// the second was cleared, and the line never falling again (the driver then waited on the engine
// for ever). A line still high asks again once its vector is neither pending nor in service at its
// threads, as a level-sensitive line does after the end of its interrupt; how the bridge does it (a
// message again at the end of interrupt, or a resample) has no source: reported.
bool core::pci_line(u32 slot, bool level, bool &was) {
    const bool rising = level && !was;
    was = level;
    if (rising) {
        pci_interrupt(slot);
        return true;
    }
    if (!level) return false;
    u32 route{};
    if (!pci_bridge.peek(0x10 + slot * 4, route) || !(route & 0x800000u)) return false;
    const u32 targets = iic.reassert(static_cast<u8>((route & 0x3f) << 2), (route >> 8) & 0x3f);
    if (!targets) return false;
    report_unmodelled("xbox360 PCI bridge",
                      "a line still high is raised again once its vector is neither pending nor in service at its threads (level "
                      "sensitivity; the bridge's own mechanism has no source)");
    ++pci_reasserted[slot];
    interrupt_wakes(targets);
    return true;
}
} // namespace XBOX360
