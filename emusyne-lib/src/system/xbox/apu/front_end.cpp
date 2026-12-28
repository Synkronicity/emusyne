#include "front_end.h"
#include "../xbox_bus.h"
#include <cstring>

namespace XBOX::APU::FE {
bool core::write_control(u32 value) {
    // Method-mode free/halted/trapped, the trap reason field, the low
    // enable/configuration bits and bit12 are the documented FECTL surface.
    if (value & ~(0x1fefu | control_ones)) return false;
    __atomic_store_n(&control, value | control_ones, __ATOMIC_RELEASE);
    return true;
}

bool core::notify(u32 handle, u32 notifier, u32 status, void *context, bool (*write_word)(void *, u64, u32)) {
    // The host block is only meaningful once the driver has published FENADDR.
    if (!notify_address || !write_word) return true;
    const u64 base = static_cast<u64>(notify_address) + 16 * (notifier_base + static_cast<u64>(handle) * notifier_count + notifier);
    if (base + 16 > 0x100000000ull) return false;
    // Final two bytes of the block: envelope-state placeholder and status.
    if (!write_word(context, base + 12, (1u << 16) | ((status & 0xffu) << 24))) return false;
    pending_events |= frame_end_interrupt | voice_end_interrupt;
    return true;
}

bool core::enqueue(u32 method, u32 parameter) {
    if (__atomic_load_n(&count, __ATOMIC_RELAXED) == (roomy ? ring : capacity) || (method & 3)) return false;
    bool supported = VOICE::core::accepts(method, parameter) || (method >= 0x200 && method < 0x280) || (method >= 0x1000 && method < 0x1020) ||
        (method >= 0x600 && method < 0x800) || // SSL segment offset/length pairs
        (method >= 0x400 && method < 0x440); // HRIR taps of the current HRTF entry
    switch (method) {
        case 0x280: case 0x2c0: case 0x804: case 0x808: supported = true; break;
        // SET_CURRENT_SSL names a page of the SSL table (NV1BA0 BASE_PAGE, bits 21:6).
        case 0x190: supported = !(parameter & ~0x3fffc0u); break;
        // SET_CURRENT_HRTF_ENTRY carries a 16-bit handle.
        case 0x160: supported = !(parameter & ~0xffffu); break;
        // Front-end control handshake methods observed in retail driver setup;
        // they gate the front-end and carry no per-voice state.
        case 0x104: case 0x10c: supported = true; break;
        case 0x1800: supported = setup_1148_written && parameter < output_pages.size(); break;
        case 0x1808: supported = setup_1148_written; break;
        // Five unidentified setup methods carry FFF in the supplied BIOS.
        case 0x2a0: case 0x2a4: case 0x2a8: case 0x2ac: case 0x2b0:
            supported = parameter == 0xfff;
            break;
    }
    if (!supported) return false;
    commands[tail] = {method, parameter};
    tail = (tail + 1) % ring;
    __atomic_add_fetch(&count, 1, __ATOMIC_RELEASE);
    return true;
}

bool core::drain(bool bus_master, u32 sge_table, void *context, bool (*write_word)(void *, u64, u32),
                 u32 voice_table, bool (*read_word)(void *, u64, u32 &), u32 ssl_table, u32 hrtf_table) {
    const u32 running = __atomic_load_n(&control, __ATOMIC_SEQ_CST);
    if ((running & 0xe0) || (running & 0x1007) != 0x1007) return true;
    for (u32 taken = 0; taken < drain_limit && __atomic_load_n(&count, __ATOMIC_ACQUIRE); ++taken) {
        const auto [method, parameter] = commands[head];
        const auto take = [&] {
            decoded_method = method;
            decoded_parameter = parameter;
            head = (head + 1) % ring;
            __atomic_sub_fetch(&count, 1, __ATOMIC_RELEASE);
        };
        const auto refuse = [&] { take(); return false; }; // it leaves the queue: the ones behind it still run
        if (VOICE::core::accepts(method, parameter)) {
            if (VOICE::core::needs_memory(method) && !bus_master) return true;
            // VOICE_OFF writes no notifier and raises no event: the voice's end reaches the driver
            // through the idle-voice walk, SE2FE_IDLE_VOICE. DirectSound stops a stream with VOICE_OFF
            // and, once that trap has taken the voice out of its list, completes the packets of its SSL
            // lists itself. Given an SSL-done notifier, its DPC would complete the list as played, refill
            // it and start the voice again, and that start waits in the DPC for the removal, which the
            // trap handler holds off while the DPC runs.
            if (!voices.command(method, parameter, voice_table, context, read_word, write_word)) return refuse();
        } else if (method == 0x808) {
            if (!bus_master) return true;
            // Eight-byte VPSGE entries; only the page-address DWORD is written.
            const u64 destination = static_cast<u64>(sge_table) + static_cast<u64>(input_sge) * 8;
            if (!write_word || !write_word(context, destination, parameter & 0xfffff000)) return refuse();
        } else if (method == 0x190) ssl_base = parameter;
        else if (method >= 0x600 && method < 0x800) {
            // A segment's sample offset or its length word (count, container size, samples per
            // block, stereo) goes into the SSL table for the stream voice that plays it.
            if (!bus_master) return true;
            const u64 destination = static_cast<u64>(ssl_table) + static_cast<u64>(ssl_base) * 8 + (method - 0x600);
            if (!ssl_table || !write_word || !write_word(context, destination, parameter)) return refuse();
        } else if (method == 0x160) hrtf_entry = parameter;
        else if (method >= 0x400 && method < 0x440) {
            if (!bus_master) return true;
            const u64 destination = static_cast<u64>(hrtf_table) + static_cast<u64>(hrtf_entry) * 64 + (method - 0x400);
            if (!hrtf_table || !write_word || !write_word(context, destination, parameter)) return refuse();
        } else if (method == 0x1800) output_sge = parameter;
        else if (method == 0x1808) {
            if (output_sge >= output_pages.size()) return refuse();
            output_pages[output_sge] = parameter & 0xfffff000;
            output_pages_written |= 1u << output_sge;
        } else if (method >= 0x1000 && method < 0x1020) {
            auto &buffer = output_buffers[(method - 0x1000) / 8];
            if (method & 4) buffer.length = parameter & 0x7fff00;
            else buffer.base = parameter & 0x7fff00;
        } else if (method == 0x804) input_sge = parameter;
        else if (method == 0x104 || method == 0x10c) front_end_control[method == 0x104 ? 0 : 1] = parameter;
        else if (method >= 0x200 && method < 0x280) headroom[(method - 0x200) / 4] = parameter & 7;
        else if (method == 0x280) hrtf_headroom = parameter & 7;
        else if (method == 0x2c0) for (u8 n = 0; n < 4; ++n) hrtf_submixes[n] = (parameter >> (n * 8)) & 31;
        else {
            const u8 n = (method - 0x2a0) / 4;
            boot_methods[n] = parameter;
            boot_methods_written |= 1u << n;
        }
        take();
    }
    return true;
}
}

namespace XBOX {
namespace {
constexpr u64 front_end_ticks = core::timing_hz / 1000000;
}

bool core::service_apu() {
    if (!bootstrap_apu()) return false;
    // FEMEMDATA commits its value to the guest physical address in FEMEMADDR.
    if (apu.femem_write_pending) {
        apu.femem_write_pending = false;
        const u32 address = apu.femem_address, value = apu.femem_data;
        if ((address & 3) || address > ram_size - 4) return false;
        const u32 physical = ram_backing_address(address);
        if (physical > ram_size - 4) return false;
        apu_store(physical, &value, 4);
    }
    if (on_apu_thread()) return true;
    // The driver's answer to an idle-voice trap: the front end set running.
    const bool walk_on = apu.front_end.idle_walk && !(apu.front_end.control & APU::reg::fe_method_mode);
    if (apu.front_end.count || walk_on) {
        const u64 now = this->now();
        const u64 due = now + front_end_ticks;
        if (!apu.fe_deadline || apu.fe_deadline > due) apu.fe_deadline = due;
        schedule_deadline(apu.fe_deadline);
        cpu.refresh_scheduler_deadline();
    }
    return true;
}

bool core::service_front_end(u64 now) {
    if (!apu.fe_deadline || now < apu.fe_deadline) return true;
    apu.fe_deadline = 0;
    return front_end_pass();
}

bool core::front_end_pass() {
    const bool ok = apu.front_end.drain(apu_pci.command & 4, apu.voice_tables[1], this,
        [](void *context, u64 address, u32 value) {
            auto &b=*static_cast<core *>(context);
            if (address>0xffffffffu || (address&3))return false;
            const u32 physical=b.ram_backing_address(static_cast<u32>(address));
            if (physical>ram_size-4)return false;
            b.apu_store(physical,&value,4);
            return true;
        }, apu.voice_tables[0], [](void *context, u64 address, u32 &value) {
            auto &b=*static_cast<core *>(context);
            if (address>0xffffffffu || (address&3))return false;
            const u32 physical=b.ram_backing_address(static_cast<u32>(address));
            if (physical>ram_size-4)return false;
            b.apu_settle(physical,4,false);
            std::memcpy(&value,b.ram_data()+physical,4);
            return true;
        }, apu.voice_tables[2], apu.voice_tables[3]);
    if (apu.front_end.idle_walk && !(apu.front_end.control & APU::reg::fe_method_mode)) {
        if (!(apu.trap_force1 & 0x8000u)) apu.front_end.idle_walk = false;
        else if (!walk_idle_voices(false)) return false;
    }
    // Front-end events latch into the APU interrupt status; clearing the status drops the line.
    __atomic_fetch_or(&apu.interrupt_status, apu.front_end.pending_events, __ATOMIC_ACQ_REL);
    apu.front_end.pending_events = 0;
    apu_irq_changed();
    if (!ok) {
        apu_fail(access_kind::memory_write, apu_pci.memory_bar + 0x20000 + apu.front_end.decoded_method,
                 apu.front_end.decoded_parameter, 4);
        return false;
    }
    return true;
}
}
