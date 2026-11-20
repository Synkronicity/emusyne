//
// Created by . on 8/30/24.
//

#include <cstdlib>
#include <cassert>

#include "apple2.h"
#include "apple2_bus.h"
#include "apple2_input_devices.h"
#include "iou.h"
#include "mmu.h"

namespace apple2 {

namespace
{

bool attach_joystick(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    auto *joystick = static_cast<joystick_device *>(endpoint.object);
    if (!machine || !joystick || (machine->iou.joystick && machine->iou.joystick != joystick)) return false;
    if (!pio_bind_buttons(joystick->pio.controller, joystick->buttons,
        {"up", "down", "left", "right", "fire1", "fire2"}))
        return false;

    machine->iou.joystick = joystick;
    joystick->pio.connected = true;
    joystick->pio.enabled = true;
    return true;
}

void detach_joystick(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    auto *joystick = static_cast<joystick_device *>(endpoint.object);
    if (!machine || machine->iou.joystick != joystick) return;

    machine->iou.joystick = nullptr;
    joystick->buttons.clear();
    joystick->pio.connected = false;
    joystick->pio.enabled = false;
}

bool attach_exact(void *port_object, const attachment_endpoint_binding &endpoint) {
    return port_object && port_object == endpoint.object;
}

void detach_exact(void *port_object, const attachment_endpoint_binding &endpoint) {
}

}

attachment_port_binding bind_game_io_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations operations{
        .attach = attach_joystick,
        .detach = detach_joystick,
    };
    if (port_id != catalog_id{"game_io"}) return {};
    return {
        .object = device,
        .operations = &operations,
    };
}

attachment_port_binding bind_slot_port(void *device, catalog_id port_id) {
    auto *machine = static_cast<core *>(device);
    const std::string_view value = port_id.value;
    if (!value.starts_with("slot.") || value.size() != 6 || value[5] < '1' || value[5] > '7') return {};
    const u32 slot = value[5] - '0';
    static constexpr attachment_port_operations operations{
        .attach = attach_exact,
        .detach = detach_exact,
    };
    return {
        .object = machine->slots[slot].get(),
        .operations = &operations,
    };
}

template<bool do_debug>
void core::CPU_cycle()
{
    cpu.cycle<do_debug>();
    if (!cpu.pins.RW) {
        cpu.pins.D = mmu.cpu_bus_read(cpu.pins.Addr, cpu.pins.D, 1);
    }
    else {
        mmu.cpu_bus_write(cpu.pins.Addr, cpu.pins.D);
    }
}

void core::reset()
{
    cpu.reset();
    iou.reset();
    mmu.reset();
    for (auto& s : slots) if (s) s->reset();
    clock.cpu_divisor = 14;
    clock.iou_divisor = 14;
    clock.long_cycle_counter = 0;
    clock.cpu_adder = clock.iou_adder = 0;
}

template<bool do_debug>
void core::cycle()
{
    clock.cpu_adder++;
    //clock.iou_adder++;
    if (clock.cpu_adder >= clock.cpu_divisor) {
        clock.cpu_adder = 0;
        clock.long_cycle_counter = (clock.long_cycle_counter + 1) % 65;
        if (clock.long_cycle_counter == 64)
            clock.cpu_divisor = 16;
        else
            clock.cpu_divisor = 14;


        CPU_cycle<do_debug>();
        iou.cycle();
        float s = iou.io.SPKR ? 1.0f : 0.0f;
        iou.audio_ring->push(s, s);
    }
    for (auto& s : slots) if (s) s->cycle();
    clock.master_cycles++;
}

template void core::cycle<false>();
template void core::cycle<true>();

static u32 CPU_read_trace(void *ptr, u32 addr)
{
    auto *th = static_cast<core *>(ptr);
    return th->mmu.cpu_bus_read(addr, 0, false);
}

void core::configure_slot(u32 slot_num, const char* card_name)
{
    if (slot_num >= NUM_SLOTS) return;
    switch (slot::str_to_type(card_name)) {
        case slot::DISK2:
            slots[slot_num] = std::make_unique<slot::disk2>(this, slot_num);
            break;
        case slot::MOCKINGBOARD_B:
            // Not yet implemented -- leave slot empty
            slots[slot_num] = nullptr;
            break;
        default:
            slots[slot_num] = nullptr;
            break;
    }
}

core::core(const system_config& cfg) {
    has.load_BIOS = true;
    has.set_audio_ring = true;
    has.max_loaded_files = 0;
    has.max_loaded_folders = 0;
    has.save_state = false;
    described_inputs = false;

    mmu.RAM.allocate(64 * 1024);
    mmu.AUX_RAM.allocate(64 * 1024);

    snprintf(label, sizeof(label), "Apple IIe");

    // setup tracing reads
    jsm_debug_read_trace a;
    a.ptr = this;
    a.read_trace = &CPU_read_trace;
    cpu.setup_tracing(&a, &clock.master_cycles);
    cpu.reset();

    // Install slot cards from config before describe_io() runs
    for (u32 i = 0; i < NUM_SLOTS; i++) {
        if (cfg.slots[i][0])
            configure_slot(i, cfg.slots[i]);
    }
}

}
