#include "xbox_bus.h"

namespace XBOX {
namespace {
constexpr u32 host_bridge_function = 0x0000, dram_function = 0x0300, lpc_function = 0x0800, smbus_function = 0x0900;
constexpr u32 usb0_function = 0x1000, usb1_function = 0x1800, nic_function = 0x2000, apu_function = 0x2800;
constexpr u32 aci_function = 0x3000, ide_function = 0x4800, agp_function = 0xf000;
}

// Configuration mechanism #1.
bool core::pci_read(u8 offset, u32 &value, u32 mask) {
    const u32 function = pci_address & 0x00ffff00;
    if (function == ide_function) return ide_pci.read(offset, value);
    if (function == nic_function) return net_pci.read(offset, value);
    if (function == aci_function) return aci_pci.read(offset, value);
    if (function == apu_function) return apu_pci.read(offset, value);
    if (function == dram_function) {
        for (u32 n = 0; n < dram_boot_offsets.size(); ++n) if (offset == dram_boot_offsets[n]) {
            if (!(dram_pci.written & (1u << n))) return false;
            value = dram_pci.controls[n];
            return true;
        }
        switch (offset) {
            case 0x00: value = 0x02a610de; return true;
            case 0x08: value = 0x050000a1; return true;
            case 0x0c: value = 0x00800000; return true;
            default: return false;
        }
    }
    if (function == usb0_function || function == usb1_function) {
        const u8 unit = function == usb1_function;
        return usb_pci[unit].read(unit, offset, value);
    }
    if (function == smbus_function) {
        if (offset >= 0x10 && offset <= 0x18) {
            value = smbus.pci.bars[(offset - 0x10) / 4];
            return true;
        }
        switch (offset) {
            case 0x00: value = 0x01b410de; return true;
            case 0x04: value = smbus.pci.command; return true;
            case 0x08: value = 0x0c0500b1; return true;
            case 0x0c: value = 0x00800000; return true;
            case 0x1c: case 0x20: case 0x24: case 0x30: value = 0; return true;
            default: return false;
        }
    }
    if (function == host_bridge_function) {
        switch (offset) {
            case 0x40: value = 0x00206002; return true;
            case 0x44: value = AGP::port::status(false); return true;
            case 0x48: value = host_agp.command; return true;
            case 0x64: value = host_link.read(); return true;
            case 0x6c: value = host_boot.control_6c; return true;
            case 0x80:
                if (!(host_boot.written & 2)) return false;
                value = host_boot.aperture_control;
                return true;
            case 0x00: value = 0x02a510de; return true;
            case 0x08: value = 0x060000a1; return true;
            case 0x0c: value = 0x00800000; return true;
            case 0x84: value = host_dram_84; return true;
            default: return false;
        }
    }
    if (function == agp_function) return agp.read(offset, value);
    if (function >> 16) {
        const u32 bus = function >> 16, secondary = (agp.buses >> 8) & 255;
        if (!secondary || bus != secondary || bus > ((agp.buses >> 16) & 255) || (agp.buses & 255) ||
            (function & 0xffff)) {
            value = 0xffffffff;
            return true;
        }
        return gpu_port.config_read(offset, value);
    }
    if (function != lpc_function) return false;
    for (u32 n = 0; n < lpc_boot_offsets.size(); ++n) if (offset == lpc_boot_offsets[n]) {
        if (!(lpc_boot.written & (1u << n)) && offset != 0x60 && offset != 0xb4) return false;
        value = lpc_boot.controls[n];
        return true;
    }
    switch (offset) {
        case 0x64: value = lpc.irq_routes.system; return true;
        case 0x68: value = lpc.irq_routes.external; return true;
        case 0x6c: value = lpc.irq_routes.internal; return true;
        case 0x80:
            if (mask != 0xff00) return false;
            value = static_cast<u32>(lpc.control81.value) << 8;
            return true;
        case 0x54: value = lpc_link.read(); return true;
        case 0x00: value = 0x01b210de; return true;
        case 0x04: value = lpc_command; return true;
        case 0x08: value = 0x060100b2; return true;
        case 0x0c: value = 0x00800000; return true;
        // The power management block's base, 8000h: BAR0, a 256-byte I/O BAR here, as the 1.0 MCPX's BIOS sets it. A
        // later console (kernel 5838) reads the base at 84h and reads 10h as 0, so 84h shows it too.
        case 0x10: case 0x84: value = lpc_bar; return true;
        // No other BAR or expansion ROM on this function.
        case 0x14: case 0x18: case 0x1c: case 0x20: case 0x24:
        case 0x28: case 0x2c: case 0x30: case 0x38: case 0x3c:
            value = 0;
            return true;
        default: return false;
    }
}

bool core::pci_write(u8 offset, u32 value, u32 mask) {
    const u32 function = pci_address & 0x00ffff00;
    const auto merge = [&](u32 previous) { return (previous & ~mask) | (value & mask); };
    if (function == ide_function) {
        if (!ide_pci.write(offset, value, mask)) return false;
        ide_transfer();
        update_ide_irq();
        return true;
    }
    if (function == nic_function) return net_pci.write(offset, value, mask);
    if (function == aci_function) {
        advance_devices(now());
        if (stopped.valid) return false;
        const u32 old_command = aci_pci.command, old_bar = aci_pci.bars[2];
        if (!aci_pci.write(offset, value, mask)) return false;
        if (((old_command ^ aci_pci.command) & 2) || old_bar != aci_pci.bars[2]) cpu.physical_decode_changed();
        if (!service_aci()) return false;
        update_aci_irq();
        return true;
    }
    if (function == apu_function) {
        if (!use_symphony_apu) dsp_join();
        const u32 old_command = apu_pci.command, old_bar = apu_pci.memory_bar;
        if (!apu_pci.write(offset, value, mask)) return false;
        if (((old_command ^ apu_pci.command) & 2) || old_bar != apu_pci.memory_bar) cpu.physical_decode_changed();
        return use_symphony_apu || service_apu();
    }
    if (function == dram_function) {
        if (offset == 0x00 || offset == 0x08 || offset == 0x0c) return true;
        for (u32 n = 0; n < dram_boot_offsets.size(); ++n) if (offset == dram_boot_offsets[n]) {
            if (mask != 0xffffffff && !(dram_pci.written & (1u << n))) return false;
            dram_pci.controls[n] = merge(dram_pci.controls[n]);
            dram_pci.written |= 1u << n;
            return true;
        }
        return false;
    }
    if (function == usb0_function || function == usb1_function) {
        const u8 unit = function == usb1_function;
        const u32 old_command = usb_pci[unit].command, old_bar = usb_pci[unit].memory_bar;
        if (!usb_pci[unit].write(unit, offset, value, mask)) return false;
        if (((old_command ^ usb_pci[unit].command) & 2) || old_bar != usb_pci[unit].memory_bar)
            cpu.physical_decode_changed();
        return true;
    }
    if (function == smbus_function) {
        if (offset >= 0x10 && offset <= 0x18) {
            const u32 n = (offset - 0x10) / 4;
            smbus.pci.bars[n] = (merge(smbus.pci.bars[n]) & (n == 2 ? 0xffffffe0 : 0xfffffff0)) | 1;
            return true;
        }
        switch (offset) {
            case 0x04:
                if (value & mask & ~7u) return false;
                smbus.pci.command = merge(smbus.pci.command);
                return true;
            case 0x00: case 0x08: case 0x0c:
            case 0x1c: case 0x20: case 0x24: case 0x30: return true;
            default: return false;
        }
    }
    if (function == host_bridge_function) {
        if (offset == 0x40 || offset == 0x44) return true;
        if (offset == 0x48) return host_agp.write(false, value, mask);
        if (offset == 0x64) return host_link.write(value, mask);
        if (offset == 0x6c) {
            host_boot.control_6c = merge(host_boot.control_6c);
            host_boot.written |= 1;
            return true;
        }
        if (offset == 0x80) {
            if (mask != 0xffffffff && !(host_boot.written & 2)) return false;
            const u32 next = merge(host_boot.aperture_control);
            if (next != 0 && next != 0x100) return false;
            host_boot.aperture_control = next;
            host_boot.written |= 2;
            return true;
        }
        if (offset == 0x00 || offset == 0x08 || offset == 0x0c) return true;
        if (offset != 0x84) return false;
        const u32 next = merge(host_dram_84);
        // Observed firmware values.
        if (next != 0x07ffffff && next != 0x03ffffff) return false;
        host_dram_84 = next;
        provisional_pci |= 2;
        return true;
    }
    if (function == agp_function) {
        const u32 old_command = agp.command, old_memory = agp.memory, old_prefetch = agp.prefetch;
        if (!agp.write(offset, value, mask)) return false;
        if (((old_command ^ agp.command) & 2) || old_memory != agp.memory || old_prefetch != agp.prefetch)
            cpu.physical_decode_changed();
        if (offset == 0x4c && agp.boot_control_4c) provisional_pci |= 1;
        return true;
    }
    if (function >> 16) {
        const u32 bus = function >> 16, secondary = (agp.buses >> 8) & 255;
        if (!secondary || bus != secondary || bus > ((agp.buses >> 16) & 255) || (agp.buses & 255) ||
            (function & 0xffff)) return true;
        return gpu_port.config_write(offset, value, mask);
    }
    if (function != lpc_function) return false;
    for (u32 n = 0; n < lpc_boot_offsets.size(); ++n) if (offset == lpc_boot_offsets[n]) {
        if (mask != 0xffffffff && !(lpc_boot.written & (1u << n)) && offset != 0x60 && offset != 0xb4) return false;
        lpc_boot.controls[n] = merge(lpc_boot.controls[n]);
        lpc_boot.written |= 1u << n;
        return true;
    }
    switch (offset) {
        case 0x64: case 0x68: case 0x6c: return lpc.irq_route_write(offset, value, mask);
        case 0x54: return lpc_link.write(value, mask);
        case 0x80: {
            // MCPX 1.0 ROM hide
            if (value & mask & ~0x0802u) return false;
            const bool low = mask & 2;
            if (!low && mask != 0xff00) return false;
            if (low && !(value & 2) && !mcpx_visible) return false;
            if (mask & 0xff00) {
                lpc.control81.value = (value >> 8) & 8;
                lpc.control81.written = true;
            }
            if (low && (value & 2) && mcpx_visible) {
                mcpx_visible = false;
                cpu.code_was_written(0xfffffe00, 512);
                cpu.virtual_end() = true;
            }
            return true;
        }
        case 0x04:
            // I/O, memory, bus master and special-cycle enables.
            if (value & mask & 0xffff0000) return false;
            lpc_command = (lpc_command & ~mask) | (value & mask & 0x000f);
            return true;
        case 0x10: case 0x84:
            lpc_bar = (((lpc_bar & ~mask) | (value & mask)) & 0xffffff00) | 1;
            return true;
        case 0x00: case 0x08: // read-only identity/class
        case 0x14: case 0x18: case 0x1c: case 0x20: case 0x24:
        case 0x28: case 0x2c: case 0x30: case 0x38: case 0x3c:
            return true;
        default: return false;
    }
}
}
