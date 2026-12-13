#pragma once
#include <array>
#include "helpers/better_irq_multiplexer.h"
#include "helpers/int.h"
#include "component/misc/pic8259/pic8259.h"

namespace XBOX {
struct core;

enum class irq_source : u8 { gpu, usb0, usb1, nic, apu, aci, ide, sci, smbus, count };

struct LPC {
    explicit LPC(core *parent);
    void set_irq(u8 irq, bool asserted); // IRQ2 is internal cascade
    u8 acknowledge_irq();
    void set_device_irq(irq_source source, bool asserted);
    u8 device_irq_line(irq_source source) const;
    void route_device_irqs();
    bool irq_route_write(u8 offset, u32 value, u32 mask);
    void update_intr();
    bool pic_read(u16 port, u8 width, u32 &value);
    bool pic_write(u16 port, u8 width, u8 value);
    bool legacy_control_write(u16 port, u8 width, u32 value);
    void reset();

    core *bus;
    std::array<PIC8259::core, 2> pic;
    struct { u32 external{}, internal{}, system{}; } irq_routes;
    IRQ_multiplexer_b device_irqs{static_cast<u8>(irq_source::count)};
    u64 irq_source_asserts[static_cast<u8>(irq_source::count)]{};
    struct irq_pin { IRQ_multiplexer_b mux{1 + static_cast<u8>(irq_source::count)}; };
    std::array<irq_pin, 16> irq_pins;
    struct { u8 value{}; bool written{}; } control81;
    // AT-compatible NMI source controls.
    struct { u8 disable{}, status{}; } legacy_nmi;
    // Timer edges owed to the CPU (title_quirks::clock_edges_owed): each taken after the previous one's EOI.
    u32 clock_edges_owed{};
};
}
