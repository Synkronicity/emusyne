//
// Created on 2/5/2024.
//

#include "component/cpu/m6502/m6502.h"
#include "component/cpu/m6502/nesm6502_opcodes.h"
#include "mappers/mapper.h"
#include "nes_bus.h"
#include "nes_cpu.h"

namespace NES {

u32 controllerport::data() const {
    return device ? device->data() & 3 : 0;
}

void controllerport::latch(u32 what) const {
    if (!device) return;
    device->latch(what);
}

r2A03::r2A03(core* nes) : cpu(M6502::nesdecoded_opcodes), nes(nes)
{

    cpu.reset();

    io.dma.addr = io.dma.running = 0;
    io.dma.bytes_left = io.dma.step = 0;

    controller_port1.index = 0;
    controller_port2.index = 1;
}

namespace
{

bool attach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controllerport *>(port_object);
    auto *controller = static_cast<NES_joypad *>(endpoint.object);
    if (!port || !controller || (port->device && port->device != controller)) return false;
    if (!controller->attach()) return false;

    port->device = controller;
    controller->joynum = port->index;
    controller->pio.id = port->index;
    controller->pio.connected = true;
    controller->pio.enabled = true;
    return true;
}

void detach_controller(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *port = static_cast<controllerport *>(port_object);
    auto *controller = static_cast<NES_joypad *>(endpoint.object);
    if (!port || port->device != controller) return;

    port->device = nullptr;
    controller->detach();
    controller->pio.connected = false;
    controller->pio.enabled = false;
}

}

attachment_port_binding bind_controller_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_controller,
        .detach = detach_controller,
    };
    auto *console = static_cast<core *>(device);
    controllerport *port = nullptr;
    if (port_id == catalog_id{"controller.1"}) port = &console->cpu.controller_port1;
    if (port_id == catalog_id{"controller.2"}) port = &console->cpu.controller_port2;
    return {
        .object = port,
        .operations = port ? &operations : nullptr,
    };
}

u32 NES_CPU_read_trace(void *tr, u32 addr) {
    core* nes = static_cast<core *>(tr);
    return nes->CPU_read(addr, 0, 0);
}

void r2A03::notify_NMI(u32 level) {
    cpu.pins.NMI = level > 0 ? 1 : 0;
}

void r2A03::notify_IRQ(u32 level, u32 from) {
    cpu.pins.IRQ = irq.set_level(level, from);
}

void r2A03::reset() {
    cpu.reset();
    irq.clear();
    nes->clock.cpu_frame_cycle = 0;
    nes->clock.cpu_master_clock = 0;
    io.dma.running = 0;
}

template<bool do_debug>
void r2A03::run_cycle() {
    if (io.dma.running) {
        io.dma.step++;
        if (io.dma.step == 1) {
            return;
        }
        io.dma.step = 0;
        nes->ppu.write_regs<do_debug>(0x2004, nes->CPU_read(io.dma.addr, 0, 1));
        io.dma.bytes_left--;
        io.dma.addr = (io.dma.addr + 1) & 0xFFFF;
        if (io.dma.bytes_left == 0) {
            io.dma.running = 0;
        }
        return;
    }

    cpu.cycle<do_debug>();
    if (cpu.pins.RW) {
        nes->CPU_write<do_debug>(cpu.pins.Addr, cpu.pins.D);
    }
    else {
        cpu.pins.D = open_bus = nes->CPU_read(cpu.pins.Addr, open_bus, 1);
    }
}

template void r2A03::run_cycle<false>();
template void r2A03::run_cycle<true>();

u32 r2A03::read_reg(u32 addr, u32 val, u32 has_effect) const
{
    switch(addr) {
        case 0x4016: // JOYSER0
            return controller_port1.data();
        case 0x4017: // JOYSER1
            return controller_port2.data();
        default:
            return nes->apu.read_IO(addr, val, has_effect);
    }
}

void r2A03::write_reg(u32 addr, u32 val)
{
    switch(addr) {
        case 0x4014: //OAMDMA
            io.dma.addr = val << 8;
            io.dma.running = 1;
            io.dma.bytes_left = 256;
            io.dma.step = 0;
            return;
        case 0x4016: // JOYSER0
            controller_port1.latch(val&1);
            controller_port2.latch(val & 1);
            return;
        default:
            nes->apu.write_IO(addr, val);
    }

}

} // namespace NES
