#include "xbox_bus.h"

namespace XBOX {
LPC::LPC(core *parent) : bus(parent) {
    const char *irq_names[]{"GPU", "USB0", "USB1", "NIC", "APU", "ACI", "IDE", "SCI", "SMBus"};
    for (auto &pin : irq_pins) pin.mux.setup_irq(0, "direct", IRQMBK_flipflop);
    for (u8 n = 0; n < static_cast<u8>(irq_source::count); ++n) {
        device_irqs.setup_irq(n, irq_names[n], IRQMBK_flipflop);
        for (auto &pin : irq_pins) pin.mux.setup_irq(n + 1, irq_names[n], IRQMBK_flipflop);
    }
}

void LPC::update_intr() {
    pic[0].raise(2, pic[1].pending() != 0);
    const bool intr_was_high = bus->cpu.pin_INTR;
    bus->cpu.pin_INTR = pic[0].pending() != 0;
    if (!intr_was_high && bus->cpu.pin_INTR) bus->cpu.request_pending_interrupt_boundary();
}

void LPC::set_irq(u8 irq, bool asserted) {
    if (irq >= 16 || irq == 2) return;
    auto &mux = irq_pins[irq].mux;
    const u64 before = mux.IF;
    const bool rising = asserted && !(mux.IF & 1);
    mux.set_level(0, asserted);
    if (mux.IF == before && static_cast<bool>(pic[irq >> 3].level >> (irq & 7) & 1) == (before != 0)) return;
    if (irq == 8 && rising) bus->acpi.latch_fixed_event(0x0400);
    pic[irq >> 3].raise(irq & 7, mux.IF != 0);
    update_intr();
}

u8 LPC::device_irq_line(irq_source source) const {
    u8 line;
    switch (source) {
        case irq_source::gpu: line = irq_routes.external >> 16; break; // PIRQC
        case irq_source::sci: line = irq_routes.system; break;
        case irq_source::smbus: line = irq_routes.system >> 8; break;
        default: {
            // On-chip selectors in USB0, USB1, NIC, APU, ACI, unused, IDE order.
            const u8 n = static_cast<u8>(source) - static_cast<u8>(irq_source::usb0);
            if (n > 5) return 0xff;
            line = (irq_routes.internal >> (4 * (n == 5 ? 6 : n))) & 15;
            break;
        }
    }
    return line && line < 16 && line != 2 ? line : 0xff;
}

void LPC::set_device_irq(irq_source source, bool asserted) {
    const u8 index = static_cast<u8>(source);
    if (index >= static_cast<u8>(irq_source::count)) return;
    const u64 before = device_irqs.IF;
    device_irqs.set_level(index, asserted);
    if (before == device_irqs.IF) return;
    if (asserted) ++irq_source_asserts[index];
    const u8 line = device_irq_line(source);
    if (line == 0xff) return;
    auto &mux = irq_pins[line].mux;
    mux.set_level(index + 1, asserted);
    pic[line >> 3].raise(line & 7, mux.IF != 0);
    update_intr();
}

void LPC::route_device_irqs() {
    for (u8 line = 0; line < 16; ++line) {
        if (line == 2) continue;
        auto &mux = irq_pins[line].mux;
        for (u8 n = 0; n < static_cast<u8>(irq_source::count); ++n)
            mux.set_level(n + 1, device_irq_line(static_cast<irq_source>(n)) == line && static_cast<bool>(device_irqs.IF & (1u << n)));
        pic[line >> 3].raise(line & 7, mux.IF != 0);
    }
    update_intr();
}

bool LPC::irq_route_write(u8 offset, u32 value, u32 mask) {
    u32 &word = offset == 0x64 ? irq_routes.system : offset == 0x68 ? irq_routes.external : irq_routes.internal;
    const u32 next = (word & ~mask) | (value & mask);
    // 0 disables a source; external 10 also disables routing. IRQ2 is reserved for cascade.
    if (offset == 0x64 && (next & 0xffff0000)) return false;
    for (u8 shift = 0; shift < 32; shift += offset == 0x6c ? 4 : 8) {
        const u8 irq = (next >> shift) & (offset == 0x6c ? 15 : 255);
        if (irq == 2 || irq > (offset == 0x68 ? 16 : 15)) return false;
    }
    word = next;
    route_device_irqs();
    return true;
}

u8 LPC::acknowledge_irq() {
    const u8 line = pic[0].highest();
    bus->diagnostics.count_irq(line);
    if (line != 0xff) bus->dynamic.interrupt_taken(bus->dynamic.cpu_cycles, core::cpu_tick_hz);
    u8 vector = pic[0].ack();
    if (line == 0 && clock_edges_owed && !(pic[0].imr & 1)) {
        --clock_edges_owed;
        pic[0].irr |= 1;
    }
    if (line == 2) {
        vector = pic[1].ack();
        // Slave INT drops during acknowledge, then may reassert for a higher request or AEOI.
        pic[0].raise(2, false);
    }
    bus->diagnostics.access_trace(0x10000000 | static_cast<u32>(line), vector, 1, false, bus->cpu.regs.EIP);
    update_intr();
    return vector;
}

bool LPC::pic_read(u16 port, u8 width, u32 &value) {
    if (width != 1) return false;
    if (port == 0x4d0 || port == 0x4d1) value = pic[port & 1].level_mask;
    else {
        const u8 index = port >= 0xa0;
        const bool slave_poll = index && pic[index].poll;
        value = pic[index].read(port & 1);
        if (slave_poll && (value & 0x80)) pic[0].raise(2, false);
        update_intr();
    }
    return true;
}

bool LPC::pic_write(u16 port, u8 width, u8 value) {
    if (width != 1) return false;
    if (port == 0x4d0 || port == 0x4d1) {
        // MCPX exposes per-input trigger selection, including USB on IRQ1.
        pic[port & 1].set_level_mask(value);
    } else {
        const u8 index = port >= 0xa0;
        auto &controller = pic[index];
        if (!(port & 1) && (value & 0x10)) {
            // This board uses the cascaded 8086 interface.
            if (!(value & 1) || (value & 2)) return false;
        } else if (port & 1) {
            if (controller.icw_step == 2 && value != (index ? 2 : 4)) return false;
            if (controller.icw_step == 3 && (!(value & 1) || (value & 0xf8))) return false;
        }
        controller.write(port & 1, value);
    }
    update_intr();
    return true;
}

bool LPC::legacy_control_write(u16 port, u8 width, u32 value) {
    if (port != 0x61 || width != 1) return false;
    // Bits 2/3 disable and clear SERR/IOCHK respectively.
    // Upper bits are status, not writable storage.
    if (value & 3) return false;
    legacy_nmi.disable = value & 0x0c;
    if (value & 4) legacy_nmi.status &= ~0x80;
    if (value & 8) legacy_nmi.status &= ~0x40;
    return true;
}

void LPC::reset() {
    for (auto &controller : pic) controller.reset();
    irq_routes = {};
    device_irqs.reset();
    for (auto &pin : irq_pins) pin.mux.reset();
    control81 = {};
    legacy_nmi = {};
    clock_edges_owed = 0;
}
}
