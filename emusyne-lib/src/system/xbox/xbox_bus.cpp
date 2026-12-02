#include "xbox_bus.h"
#include "component/cpu/x86/host_mmu/ram_watch.h"
#include "helpers/stall_watch.h"
#include <cstring>
#include <algorithm>

namespace XBOX {
void core::fail(access_kind kind, u32 address, u32 value, u8 width) {
    if (stopped.valid) return;
    stopped = {.valid = true, .kind = kind, .address = address, .value = value,
        .eip = cpu.regs.EIP, .cr0 = cpu.regs.CR0, .cr3 = cpu.regs.CR3, .cr4 = cpu.regs.CR4,
        .cs = cpu.regs.CS, .width = width};
    cpu_slice.stop(cpu_clock, cpu.cpu_clock());
    next_deadline = 0;
    cpu.refresh_scheduler_deadline();
    dynamic_stop_now();
    cpu.virtual_end() = true;
#if XBOX_BOOT_DIAG
    if (kind == access_kind::device_transfer || kind == access_kind::smc_boot || kind == access_kind::dsp_execution) {
        diagnostics.capture.append({.cycle = master_cycles, .eip = cpu.regs.EIP, .address = address,
            .value = value, .cs = cpu.regs.CS, .width = width, .kind = event_kind::unsupported});
    } else {
        stopped.eip = cpu.diagnostic_instruction_eip();
        diagnostics.record(event_kind::unsupported, address, value, width);
    }
#endif
}

// BAR1 aliases RAM.
u32 core::ram_backing_address(u32 address) const {
    if (address < ram_size) return address;
    u32 offset;
    const u32 page = address & 0xfffff000u;
    if (aci_memory_offset(page, 4096, offset) || apu_memory_offset(page, 4096, offset) ||
        gpu_memory_offset(page, 4096, false, offset)) return address;
    if (gpu_memory_offset(page, 4096, true, offset)) {
        if (!gpu.framebuffer_write_allowed(offset)) return address;
        return offset | (address & 4095);
    }
    return address;
}

bool core::apu_memory_offset(u32 address, u32 width, u32 &offset) const {
    const u32 base = apu_pci.memory_bar;
    if (!(apu_pci.command & 2) || !base || !width || address < base) return false;
    offset = address - base;
    return offset < 0x80000 && width <= 0x80000 - offset;
}

bool core::net_memory_offset(u32 address, u32 width, u32 &offset) const {
    const u32 base = net_pci.memory_bar;
    if (!(net_pci.command & 2) || !base || !width || address < base) return false;
    offset = address - base;
    return offset < NVNET::mac::size && width <= NVNET::mac::size - offset;
}

bool core::usb_memory_offset(u32 address, u32 width, u8 &unit, u32 &offset) const {
    if (!width) return false;
    const u64 end = static_cast<u64>(address) + width;
    for (u8 n = 0; n < usb.size(); ++n) {
        const u32 base = usb_pci[n].memory_bar;
        if ((usb_pci[n].command & 2) && base && address >= base && end <= static_cast<u64>(base) + 0x1000) {
            unit = n;
            offset = address - base;
            return true;
        }
    }
    return false;
}

void core::update_usb_irq(u8 unit) {
    lpc.set_device_irq(unit ? irq_source::usb1 : irq_source::usb0, usb[unit].irq());
}

// The bus time of a CPU access to a device: hardware's CPU waits out each read's round trip, so a
// loop polling a register runs at the bus's rate, not the host's. The legacy PIT, port 61h and RTC
// take eight ISA clocks (960 ns) a byte, read or written; an IDE taskfile or status read one
// programmed register cycle plus PCI overhead (250 ns), a data read 150 ns; any other device read
// one PCI read, 300 ns. Other writes post.
static u32 io_access_ns(u16 port, u8 width, bool write) {
    const u32 end = u32{port} + width;
    const auto overlap = [&](u32 first, u32 last) {
        const u32 from = std::max<u32>(port, first), to = std::min(end, last);
        return to > from ? to - from : 0u;
    };
    const u32 legacy = overlap(0x40, 0x44) + overlap(0x61, 0x62) + overlap(0x70, 0x72);
    if (legacy) return 960 * legacy;
    if (write) return 0;
    if (port == 0x1f0) return 150;
    if ((port > 0x1f0 && port <= 0x1f7) || port == 0x3f6) return 250;
    return 300;
}

static constexpr u32 register_read_ns = 300;
u32 core::read_memory(u32 address, u8 width) {
    const jsm::stall::scope timed("memory read (device)", address);
    cpu.clear_wait_mark();
    u32 value = 0;
    if (address >= ram_size) diagnostics.access_trace(address, 0, width, false, cpu.regs.EIP);
    if (address >= ram_size) {
        u32 offset;
        u8 usb_unit;
        if (usb_memory_offset(address, width, usb_unit, offset)) {
            access_wait(register_read_ns);
            if (!usb[usb_unit].read(offset, width, value, now())) fail(access_kind::memory_read, address, 0, width);
            return value;
        }
        if (aci_memory_offset(address, width, offset)) {
            access_wait(register_read_ns);
            if (!stopped.valid) {
                advance_for_audio_access(now());
                if (stopped.valid) return 0xffffffff;
            }
            if (apu_async()) {
                if (!aci.read(offset, width, value)) {
                    fail(access_kind::memory_read, address, 0, width);
                    return 0xffffffff;
                }
                return value;
            }
            apu_poll_sync();
            apu_state_lock held(*this);
            if (!aci.read(offset, width, value)) {
                fail(access_kind::memory_read, address, 0, width);
                return 0xffffffff;
            }
            apu_poll_note(0x80000000u | offset, value);
            return value;
        }
        if (apu_memory_offset(address, width, offset)) {
            access_wait(register_read_ns);
            if (!stopped.valid) {
                advance_for_audio_access(now());
                if (stopped.valid) return 0xffffffff;
            }
            if (use_symphony_apu) {
                const bool front_end = offset >= 0x20000 && offset < 0x22000;
                if (!front_end) apu_poll_sync();
                if (!symphony_apu.read_fast(offset, width, value)) {
                    apu_lock held(*this);
                    if (!symphony_apu.read(offset, width, value)) {
                        fail(access_kind::memory_read, address, 0, width);
                        return 0xffffffff;
                    }
                }
                if (!front_end) apu_poll_note(offset, value);
                return value;
            }
            if (apu_offset_of_dsps(offset)) dsp_join();
            if (apu_async()) {
                if (offset == 0x20010 && width == 4 && apu_host.thread.native_getter)
                    cpu.native_device_getter(address, &apu.front_end.count, APU::FE::core::capacity * 4, (APU::FE::core::capacity - 1) * 4);
                if (apu_read_queued(offset, width, value)) return value;
                if (!apu_read_needs_no_sync(offset) && apu_stores_with_effects_pending()) apu_sync_stores();
                if (!apu.read(offset, width, value)) {
                    fail(access_kind::memory_read, address, 0, width);
                    return 0xffffffff;
                }
                return value;
            }
            const bool front_end = offset >= 0x20000 && offset < 0x22000;
            if (!front_end) apu_poll_sync();
            bool known;
            if (apu_access_free(offset, false)) known = apu.read(offset, width, value);
            else if (apu_host.thread.lock_mode >= 3 && offset >= 0x30000) { // TEMP XBOX_APU_LOCK=3-5
                apu_lock held(*this);
                known = apu.read(offset, width, value);
            } else {
                apu_state_lock held(*this);
                known = apu.read(offset, width, value);
            }
            if (!known) {
                fail(access_kind::memory_read, address, 0, width);
                return 0xffffffff;
            }
            if (!front_end) apu_poll_note(offset, value);
            return value;
        }
        if (gpu_memory_offset(address, width, false, offset)) {
            access_wait(register_read_ns);
            if (!gpu_mmio_read(offset, width, value)) {
                fail(access_kind::memory_read, address, 0, width);
                return 0xffffffff;
            }
            return value;
        }
        if (gpu_memory_offset(address, width, true, offset)) {
            settle_pending_ram(offset, width, false);
            return gpu_framebuffer_read(offset, width);
        }
        if (net_memory_offset(address, width, offset)) {
            access_wait(register_read_ns);
            if (!net.read(offset, width, value)) fail(access_kind::memory_read, address, 0, width);
            return value;
        }
    }
    {
        const u32 backing = ram_backing_address(address);
        if (backing < ram_size) settle_pending_ram(backing, width, false);
    }
    for (u32 i = 0; i < width; ++i) {
        const u32 backing = ram_backing_address(address + i);
        u8 byte;
        if (backing < ram_size) byte = ram_data()[backing];
        else if (backing < dram_window_size) byte = absent_ram_byte;
        else if (firmware_ready && mcpx_visible && backing >= 0xfffffe00) byte = mcpx[backing - 0xfffffe00];
        else if (firmware_ready && backing >= 0xff000000) byte = flash[backing & (flash.size() - 1)];
        else {
            fail(access_kind::memory_read, address, 0, width);
            byte = 0xff;
        }
        value |= static_cast<u32>(byte) << (i * 8);
    }
    return value;
}

void core::write_memory(u32 address, u32 value, u8 width) {
    const jsm::stall::scope timed("memory write (device)", address);
    diagnostics.access_trace(address, value, width, true, cpu.regs.EIP);
    if (address >= ram_size) {
        u32 offset;
        u8 usb_unit;
        if (usb_memory_offset(address, width, usb_unit, offset)) {
            const bool was_operational = usb[usb_unit].operational();
            if (!usb[usb_unit].write(offset, width, value)) fail(access_kind::memory_write, address, value, width);
            else {
                // HcCommandStatus: a doorbell for the control or bulk list, which the controller
                // takes up within the frame; without bus mastering it cannot reach its lists.
                if (offset == 8 && (usb_pci[usb_unit].command & 4)) usb[usb_unit].service_lists(usb_memory());
                usb_state_changed(usb_unit, was_operational);
                update_usb_irq(usb_unit);
            }
            return;
        }
        if (aci_memory_offset(address, width, offset)) {
            advance_for_audio_access(now());
            if (stopped.valid) return;
            if (apu_async()) {
                aci_store_async(offset, width, value);
                return;
            }
            apu_state_lock held(*this);
            if (!aci.write(offset, width, value) || !service_aci()) fail(access_kind::memory_write, address, value, width);
            else update_aci_irq();
            return;
        }
        if (apu_memory_offset(address, width, offset)) {
            advance_for_audio_access(now());
            if (stopped.valid) return;
            if (use_symphony_apu) {
                if (symphony_apu.write_fast(offset, width, value)) {
                    return;
                }
                apu_lock held(*this);
                if (!symphony_apu.write(offset, width, value)) {
                    fail(access_kind::memory_write, address, value, width);
                } else {
                    lpc.set_device_irq(irq_source::apu, symphony_apu.irq());
                }
                return;
            }
            if (apu_offset_of_dsps(offset)) {
                dsp_join();
                if (offset < 0x3000) apu_host.dsps.stale = true;
            }
            if (apu_async()) {
                if (!apu_store_async(offset, width, value)) fail(access_kind::memory_write, address, value, width);
                return;
            }
            const auto store = [&] {
                if (!apu.write(offset, width, value) || !service_apu()) fail(access_kind::memory_write, address, value, width);
                else lpc.set_device_irq(irq_source::apu, apu.irq());
            };
            if (apu_access_free(offset, true)) {
                if (!apu.write(offset, width, value) || !service_apu()) fail(access_kind::memory_write, address, value, width);
            } else if (apu_write_stops_dsps(offset)) {
                apu_lock held(*this);
                store();
            } else {
                apu_state_lock held(*this);
                store();
            }
            return;
        }
        if (gpu_memory_offset(address, width, false, offset)) {
            if (!gpu_mmio_write(offset, width, value)) fail(access_kind::memory_write, address, value, width);
            return;
        }
        if (gpu_memory_offset(address, width, true, offset)) {
            settle_pending_ram(offset, width, true);
            gpu_framebuffer_write(offset, width, value);
            return;
        }
        if (net_memory_offset(address, width, offset)) {
            if (!net.write(offset, width, value)) fail(access_kind::memory_write, address, value, width);
            else {
                if (net.kick) nic_transmit();
                lpc.set_device_irq(irq_source::nic, net.irq());
            }
            return;
        }
    }
    {
        const u32 backing = ram_backing_address(address);
        if (backing < ram_size) settle_pending_ram(backing, width, true);
    }
    for (u32 i = 0; i < width; ++i) {
        const u32 backing = ram_backing_address(address + i);
        if (backing < ram_size) {
            const u8 byte = static_cast<u8>(value >> (i * 8));
            if (backing != address + i) device_write(backing, &byte, 1);
            else ram_data()[backing] = byte;
        }
        else if (backing < dram_window_size) continue; // no chip owns this bank
        else {
            fail(access_kind::memory_write, address, value, width);
            return;
        }
    }
}

u8 core::ram_watchers(u32 physical, u32 bytes) const {
    namespace fm = X86::host_mmu;
    u8 watchers = cpu.pending_ram(physical, bytes) ? fm::watch_gpu : 0;
    for (u32 page = physical >> 12; page <= (physical + bytes - 1) >> 12; ++page) {
        if (fm::table_watched(page)) watchers |= fm::watch_table;
        if (cpu.physical_page_sourced(page << 12)) watchers |= fm::watch_code;
    }
    return watchers;
}

void core::device_write(u32 physical, const void *data, u32 bytes) {
    X86::host_mmu::device_write(*this, physical, data, bytes);
}

void core::device_read(u32 physical, void *data, u32 bytes) {
    auto *out = static_cast<u8 *>(data);
    while (bytes) {
        const u32 run = std::min(bytes, 4096 - (physical & 4095));
        settle_pending_ram(physical, run, false);
        std::memcpy(out, ram_data() + physical, run);
        physical += run;
        out += run;
        bytes -= run;
    }
}

bool core::pm_decodes(u16 port, u8 width) const {
    const u32 base = lpc_bar & 0xffffff00;
    return (lpc_command & 1) && width && port >= base && static_cast<u32>(port) + width <= base + 256ull;
}

bool core::uart_decodes(u16 port) const {
    const auto &r = sio_regs[4];
    const u16 base = static_cast<u16>(r[0x60]) << 8 | r[0x61];
    return serial_enabled && (r[0x30] & 1) && base && port >= base && static_cast<u32>(port) < static_cast<u32>(base) + 8;
}

bool core::gpu_memory_offset(u32 address, u32 width, bool framebuffer, u32 &offset) const {
    if (!(agp.command & gpu_port.pci.command & 2) || !width) return false;
    const u64 end = static_cast<u64>(address) + width - 1;
    if (end > 0xffffffff) return false;
    const auto contains = [&](u32 window) {
        return address >= ((window & 0xfff0) << 16) && end <= ((window & 0xfff00000) | 0xfffff);
    };
    // A prefetchable BAR may also be placed in the ordinary memory window.
    if (!contains(agp.memory) && !(framebuffer && contains(agp.prefetch))) return false;
    const u32 base = framebuffer ? gpu_port.pci.ram_bar & ~(ram_size - 1) : gpu_port.pci.mmio_bar;
    const u32 size = framebuffer ? ram_size : 0x1000000;
    if (address < base || end >= static_cast<u64>(base) + size) return false;
    offset = address - base;
    return true;
}

bool core::ide_decodes(u16 port) const {
    return (ide_pci.command & 1) && (ide_pci.channels & 2) && ((port >= 0x1f0 && port <= 0x1f7) || port == 0x3f6);
}

u32 core::read_io(u16 port, u8 width) {
    const jsm::stall::scope timed("io read", port);
    access_wait(io_access_ns(port, width, false));
    u32 value = 0xffffffff, aci_offset;
    diagnostics.access_trace(0x20000000 | port, 0, width, false, cpu.regs.EIP);
    if (port == 0x20 || port == 0x21 || port == 0xa0 || port == 0xa1 || port == 0x4d0 || port == 0x4d1) {
        if (!lpc.pic_read(port, width, value)) fail(access_kind::io_read, port, 0, width);
    }
    else if (aci_io_offset(port, width, aci_offset)) {
        if (!stopped.valid) {
            advance_for_audio_access(now());
            if (stopped.valid) return 0xffffffff;
        }
        if (apu_async()) {
            if (!aci.read(aci_offset, width, value)) fail(access_kind::io_read, port, 0, width);
            return value;
        }
        apu_poll_sync();
        apu_state_lock held(*this);
        if (!aci.read(aci_offset, width, value)) fail(access_kind::io_read, port, 0, width);
        else apu_poll_note(0x40000000u | aci_offset, value);
    }
    else if (ide_dma_decodes(port, width)) {
        if (!ide_dma_read(port, width, value)) fail(access_kind::io_read, port, 0, width);
    }
    else if (ide_decodes(port)) {
        if (!ata.read(port, width, value)) fail(access_kind::io_read, port, 0, width);
        update_ide_irq();
    }
    else if (width == 4 && port == 0xcf8) value = pci_address;
    else if (width == 1 && port == 0xcf9) value = reset_control;
    else if (port >= 0xcfc && static_cast<u32>(port) + width <= 0xd00 &&
             (width == 1 || width == 2 || width == 4) && !(port & (width - 1))) {
        const u32 mask = width == 4 ? 0xffffffffu : ((1u << (width * 8)) - 1) << ((port & 3) * 8);
        if ((pci_address & 0x80000000) && !pci_read(pci_address & 0xfc, value, mask))
            fail(access_kind::io_read, port, 0, width);
        value >>= (port & 3) * 8;
        if (width < 4) value &= (1u << (width * 8)) - 1;
    }
    else if (port >= 0x40 && port <= 0x43) {
        if (!pit.read(port, width, value)) fail(access_kind::io_read, port, 0, width);
    }
    else if (port == 0x70 || port == 0x71 || port == 0x72 || port == 0x73) {
        if (!rtc.read(port, width, value)) fail(access_kind::io_read, port, 0, width);
    }
    else if (pm_decodes(port, width)) {
        if (!acpi.read(port & 0xff, width, value)) fail(access_kind::io_read, port, 0, width);
    }
    else if (smbus.decoded_bar(port, width) >= 0) {
        if (!smbus.read(port, width, value)) fail(access_kind::io_read, port, 0, width);
    }
    else if (width == 1 && uart_decodes(port)) value = uart.read(port & 7);
    // 80C0: the kernel samples bit5 during display init; its default bus read is FF.
    else if (width == 1 && port == 0x80c0) value = 0xff;
    // The development Super I/O board is physically optional. Its absent
    // configuration ports do not acquire register state.
    else if (width == 1 && !serial_enabled && (port == 0x2e || port == 0x2f)) value = 0xff;
    else if (width == 1 && serial_enabled && sio_config && port == 0x2f) {
        value = sio_index == 7 ? sio_ldn : sio_ldn < sio_regs.size() ? sio_regs[sio_ldn][sio_index] : 0xff;
    } else fail(access_kind::io_read, port, 0, width);
#if XBOX_BOOT_DIAG
    diagnostics.record(event_kind::io_read, port, value, width);
#endif
    return value;
}

void core::write_io(u16 port, u32 value, u8 width) {
    const jsm::stall::scope timed("io write (port, value)", static_cast<u64>(port) << 32 | value);
    access_wait(io_access_ns(port, width, true));
    diagnostics.access_trace(0x20000000 | port, value, width, true, cpu.regs.EIP);
#if XBOX_BOOT_DIAG
    diagnostics.record(event_kind::io_write, port, value, width);
#endif
    if (port == 0x20 || port == 0x21 || port == 0xa0 || port == 0xa1 || port == 0x4d0 || port == 0x4d1) {
        if (!lpc.pic_write(port, width, value)) fail(access_kind::io_write, port, value, width);
        return;
    }
    u32 aci_offset;
    if (aci_io_offset(port, width, aci_offset)) {
        advance_for_audio_access(now());
        if (stopped.valid) return;
        if (apu_async()) {
            aci_store_async(aci_offset, width, value);
            return;
        }
        apu_state_lock held(*this);
        if (!aci.write(aci_offset, width, value) || !service_aci()) fail(access_kind::io_write, port, value, width);
        else update_aci_irq();
        return;
    }
    if (ide_dma_decodes(port, width)) {
        if (!ide_dma_write(port, width, value)) fail(access_kind::io_write, port, value, width);
        update_ide_irq();
        return;
    }
    if (ide_decodes(port)) {
        ata.optical.becoming_ready = drive_timing_mode == drive_timing::realistic && now() < optical_ready_at;
        if (!ata.write(port, width, value)) fail(access_kind::io_write, port, value, width);
        ide_transfer();
        update_ide_irq();
        return;
    }
    if (port == 0xcf8 && width == 4) {
        pci_address = value & 0x80fffffc;
        return;
    }
    if (port == 0xcf9 && width == 1) {
        reset_control = value & 0x0a;
        reset_control_request |= (value & 4) != 0;
        return;
    }
    if (port >= 0xcfc && static_cast<u32>(port) + width <= 0xd00 &&
        (width == 1 || width == 2 || width == 4) && !(port & (width - 1))) {
        const u32 shift = (port & 3) * 8;
        const u32 mask = width == 4 ? 0xffffffff : ((1u << (width * 8)) - 1) << shift;
        if ((pci_address & 0x80000000) && !pci_write(pci_address & 0xfc, value << shift, mask))
            fail(access_kind::io_write, port, value, width);
        return;
    }
    if (port >= 0x40 && port <= 0x43) {
        if (!pit.write(port, width, value)) fail(access_kind::io_write, port, value, width);
        return;
    }
    if (port == 0x70 || port == 0x71 || port == 0x72 || port == 0x73) {
        if (!rtc.write(port, width, value)) fail(access_kind::io_write, port, value, width);
        return;
    }
    if (port == 0x61) {
        if (!lpc.legacy_control_write(port, width, value)) fail(access_kind::io_write, port, value, width);
        return;
    }
    if (pm_decodes(port, width)) {
        if (!acpi.write(port & 0xff, width, value)) fail(access_kind::io_write, port, value, width);
        return;
    }
    if (port == 0x80 && width == 1) {
#if XBOX_BOOT_DIAG
        diagnostics.record(event_kind::post, port, value, width);
#endif
        return;
    }
    if (smbus.decoded_bar(port, width) >= 0) {
        if (!smbus.write(port, width, value)) fail(access_kind::io_write, port, value, width);
        return;
    }
    if (width == 1 && uart_decodes(port)) {
        uart.write(port & 7, value);
        return;
    }
    if (width == 1 && !serial_enabled && (port == 0x2e || port == 0x2f)) return;
    if (width == 1 && serial_enabled && port == 0x2e) {
        if (value == 0x55) sio_config = true;
        else if (value == 0xaa) sio_config = false;
        else if (sio_config) sio_index = value;
        return;
    }
    if (width == 1 && serial_enabled && sio_config && port == 0x2f) {
        if (sio_index == 7) sio_ldn = value;
        else if (sio_ldn < sio_regs.size()) sio_regs[sio_ldn][sio_index] = value;
        return;
    }
    fail(access_kind::io_write, port, value, width);
}

}
