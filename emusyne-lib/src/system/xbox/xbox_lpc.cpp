#include "xbox_bus.h"

namespace XBOX {
void core::interrupt_boundary() {
    if (dynamic.enabled && dynamic.slice_active) {
        dynamic_stop_now();
        return;
    }
    cpu_slice.stop(cpu_clock, cpu.cpu_clock());
    next_deadline = static_cast<i64>(cpu_slice.active ? cpu_slice.board_end : master_cycles);
    cpu.refresh_scheduler_deadline();
    dynamic_stop_now();
}

void core::update_intr() {
    pic[0].raise(2, pic[1].pending() != 0);
    const bool was = cpu.pin_INTR;
    cpu.pin_INTR = pic[0].pending() != 0;
    if (!was && cpu.pin_INTR) cpu.request_pending_interrupt_boundary();
}

void core::set_irq(u8 irq, bool asserted) {
    if (irq >= 16 || irq == 2) return;
    auto &mux = irq_pins[irq].mux;
    const bool rising = asserted && !(mux.IF & 1);
    mux.set_level(0, asserted);
    if (irq == 8 && rising) latch_pm_fixed_event(0x0400);
    pic[irq >> 3].raise(irq & 7, mux.IF != 0);
    update_intr();
}

u8 core::device_irq_line(irq_source source) const {
    u8 line;
    switch (source) {
        case irq_source::gpu: line = irq_routes.external >> 16; break; // PIRQC
        case irq_source::sci: line = irq_routes.system; break;
        case irq_source::smbus: line = irq_routes.system >> 8; break;
        default: {
            // On-chip selectors in USB0, USB1, NIC, APU, ACI, unused, IDE order.
            const u8 n = static_cast<u8>(source) - static_cast<u8>(irq_source::usb0);
            if (n > 5) return 0xff;
            line = (irq_routes.internal >> (4 * (n == 5 ? 6 : n))) & 15; break;
        }
    }
    return line && line < 16 && line != 2 ? line : 0xff;
}

void core::set_device_irq(irq_source source, bool asserted) {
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

void core::route_device_irqs() {
    for (u8 line = 0; line < 16; ++line) {
        if (line == 2) continue;
        auto &mux = irq_pins[line].mux;
        for (u8 n = 0; n < static_cast<u8>(irq_source::count); ++n)
            mux.set_level(n + 1, device_irq_line(static_cast<irq_source>(n)) == line && static_cast<bool>(device_irqs.IF & (1u << n)));
        pic[line >> 3].raise(line & 7, mux.IF != 0);
    }
    update_intr();
}

bool core::irq_route_write(u8 offset, u32 value, u32 mask) {
    u32 &word = offset == 0x64 ? irq_routes.system : offset == 0x68 ? irq_routes.external : irq_routes.internal;
    const u32 next = (word & ~mask) | (value & mask);
    // 0 disables a source; external 10 also disables routing. IRQ2 is reserved for cascade.
    if (offset == 0x64 && (next & 0xffff0000)) return false;
    for (u8 shift = 0; shift < 32; shift += offset == 0x6c ? 4 : 8) {
        const u8 irq = (next >> shift) & (offset == 0x6c ? 15 : 255);
        if (irq == 2 || irq > (offset == 0x68 ? 16 : 15)) return false;
    }
    word = next; route_device_irqs(); return true;
}

u8 core::acknowledge_irq() {
    const u8 line = pic[0].highest();
    count_irq(line);
    if (line != 0xff) dynamic.interrupt_taken(dynamic.cpu_cycles, cpu_tick_hz);
    u8 vector = pic[0].ack();
    if (line == 2) {
        vector = pic[1].ack();
        // Slave INT drops during acknowledge, then may reassert for a higher request or AEOI.
        pic[0].raise(2, false);
    }
    access_trace(0x10000000 | static_cast<u32>(line), vector, 1, false);
    update_intr();
    return vector;
}

bool core::pic_read(u16 port, u8 width, u32 &value) {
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

bool core::pic_write(u16 port, u8 width, u8 value) {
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

bool core::legacy_control_write(u16 port, u8 width, u32 value) {
    if (port != 0x61 || width != 1) return false;
    // Bits 2/3 disable and clear SERR/IOCHK respectively.
    // Upper bits are status, not writable storage.
    if (value & 3) return false;
    legacy_nmi.disable = value & 0x0c;
    if (value & 4) legacy_nmi.status &= ~0x80;
    if (value & 8) legacy_nmi.status &= ~0x40;
    return true;
}

bool core::pm_decodes(u16 port, u8 width) const {
    const u32 base = lpc_bar & 0xffffff00;
    return (lpc_command & 1) && width && port >= base && static_cast<u32>(port) + width <= base + 256ull;
}

bool core::pm_read(u8 offset, u8 width, u32 &value) {
    if (offset < 0x24 || (offset >= 0x28 && offset < 0x2a)) return acpi_read(offset, width, value);
    if ((offset == 0x26 && (width == 1 || width == 2)) || (offset == 0x27 && width == 1)) {
        value = (resume_enable >> ((offset - 0x26) * 8)) & (width == 1 ? 0xff : 0xffff);
        return true;
    }
    if (offset >= 0xc0 && offset <= 0xd9 && width == 1) {
        const u8 pin = offset - 0xc0;
        if (pin == 0 && !gpio[0].input_known) {
            // TV-encoder field pin.
            gpio_field = !gpio_field;
            value = gpio[0].control | (gpio_field ? 0x20 : 0) | (gpio[0].latched ? 0x40 : 0);
            return true;
        }
        bool high;
        if (!gpio_level(pin, high)) return false;
        value = gpio[pin].control | (high ? 0x20 : 0) | (gpio[pin].latched ? 0x40 : 0);
        return true;
    }
    if ((offset == 0x48 && (width == 1 || width == 2)) || (offset == 0x49 && width == 1)) {
        value = (tco_control >> ((offset - 0x48) * 8)) & (width == 1 ? 0xff : 0xffff);
        return true;
    }
    return false;
}

bool core::pm_write(u8 offset, u8 width, u32 value) {
    if (offset < 0x24 || (offset >= 0x28 && offset < 0x2a)) return acpi_write(offset, width, value);
    if ((offset == 0x26 && (width == 1 || width == 2)) || (offset == 0x27 && width == 1)) {
        const u32 shift = (offset - 0x26) * 8;
        const u32 mask = (width == 1 ? 0xffu : 0xffffu) << shift;
        const u32 next = (resume_enable & ~mask) | ((value << shift) & mask);
        if (next & ~0x7f0fu) return false;
        // Wake configuration has no effect in S0.
        resume_enable = next;
        return true;
    }
    if (offset >= 0xc0 && offset <= 0xd9 && width == 1) {
        const u8 byte = value;
        const u8 control = byte & 0x1f;
        // Common AMD-family GPIO encoding inferred for MCPX.
        // An alternate mux releases the GPIO driver.
        if ((byte & 0x90) || control == 6 || control == 7) return false;
        const u8 pin = offset - 0xc0;
        gpio[pin].control = control;
        update_gpio(pin);
        if (byte & 0x40) gpio[pin].latched = false;
        return true;
    }
    if ((offset != 0x48 || (width != 1 && width != 2)) && (offset != 0x49 || width != 1)) return false;
    const u32 shift = (offset - 0x48) * 8;
    const u32 mask = (width == 1 ? 0xffu : 0xffffu) << shift;
    const u32 next = (tco_control & ~mask) | ((value << shift) & mask);
    // Inferred MCPX compatibility with AMD-766 PM48 TCOHALT (bit 11).
    if (next != 0x0800) return false;
    tco_control = next;
    return true;
}

i32 core::gpio_output(u8 pin) const {
    return pin < gpio.size() && (gpio[pin].control & 0x0c) == 4 ? gpio[pin].control & 1 : -1;
}

u8 core::gpio_control(u8 pin) const {
    return pin < gpio.size() ? gpio[pin].control : 0xff;
}

bool core::gpio_level(u8 pin, bool &high) const {
    if (pin >= gpio.size()) return false;
    // Alternate functions can drive the pad themselves.
    if (gpio[pin].control & 8) return false;
    const i32 drive = gpio_output(pin);
    if (drive >= 0) { high = drive; return true; }
    if (!gpio[pin].input_known) return false;
    high = gpio[pin].input;
    return true;
}

void core::update_gpio(u8 pin) {
    bool high;
    if (!gpio_level(pin, high)) return;
    auto &p = gpio[pin];
    const bool active = high == static_cast<bool>(p.control & 1);
    if (active && !p.active) p.latched = true;
    p.active = active;
}

void core::set_gpio_input(u8 pin, bool high) {
    if (pin >= gpio.size()) return;
    gpio[pin].input_known = true;
    gpio[pin].input = high;
    update_gpio(pin);
}

bool core::gpio_input_active(u8 pin, bool &active) const {
    bool high;
    if (!gpio_level(pin, high)) return false;
    active = (gpio[pin].control & 2) ? gpio[pin].latched : high == static_cast<bool>(gpio[pin].control & 1);
    return true;
}
}
