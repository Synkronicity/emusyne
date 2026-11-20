//
// Created on 2/5/2024.
//

#pragma once

#include "component/cpu/m6502/m6502.h"
#include "helpers/int.h"
#include "helpers/irq_multiplexer.h"
#include "component/controller/nes/nes_joypad.h"

namespace NES {

struct core;

enum controller_devices {
    NES_NONE,
    NES_JOYPAD
};

struct controllerport {
    u32 index{};
    NES_joypad *device{};
    u32 data() const;
    void latch(u32 what) const;
};

attachment_port_binding bind_controller_port(void *device, catalog_id port_id);

struct r2A03 {
    explicit r2A03(core *nes);
    M6502::core cpu;
    core *nes;

    void reset();
    void notify_IRQ(u32 level, u32 from);
    void notify_NMI(u32 level);
    template<bool do_debug> void run_cycle();
    u32 read_reg(u32 addr, u32 val, u32 has_effect) const;
    void write_reg(u32 addr, u32 val);

    //struct NES_APU apu;

    u32 tracing{};
    u8 open_bus{};

    IRQ_multiplexer irq{};

    struct {
        struct {
            u32 addr{};
            u32 running{};
            u32 bytes_left{};
            u32 step{};
        } dma{};
    } io{};

    controllerport controller_port1{};
    controllerport controller_port2{};

    void serialize(serialized_state &state);
    void deserialize(serialized_state &state);
};

}
