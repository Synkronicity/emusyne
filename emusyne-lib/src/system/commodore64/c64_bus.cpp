//
// Created by . on 11/25/25.
//

#include <cstdio>
#include <cstdlib>

#include "c64_bus.h"
#include "c64_debugger.h"

namespace C64 {

template<bool do_debug>
void core::run_cpu(u8 sampled_irq) {
    // AEC always stomps on CPU
    if (vic2.signals.AEC) return;

    // BA only stomps on CPU if it does a read
    cpu.pins.RDY = vic2.signals.BA;
    if (!cpu.pins.RW) { // Read cycle
        if (cpu.pins.RDY) return;
        cpu.pins.D = open_bus = mem.read_main_bus(cpu.pins.Addr, open_bus, true);
        if constexpr (do_debug) dbgloglog(this, C64_CAT_CPU_READ, DBGLS_INFO, "%04x   (read)  %02x", cpu.pins.Addr, cpu.pins.D);
    }
    else {
        mem.write_main_bus(cpu.pins.Addr, cpu.pins.D);
        if constexpr (do_debug) dbgloglog(this, C64_CAT_CPU_WRITE, DBGLS_INFO, "%04x   (write) %02x", cpu.pins.Addr, cpu.pins.D);
    }
    // IRQ level sampled one clock earlier, the penultimate cycle, not a raster IRQ just
    // asserted in this clock.
    cpu.pins.IRQ = sampled_irq;
    cpu.cycle<do_debug>();
    cpu.pins.IRQ = IRQ_F != 0;

}

template void core::run_cpu<false>(u8 sampled_irq);
template void core::run_cpu<true>(u8 sampled_irq);

void core::run_block() {
    scheduler.run_for_cycles(2);
}

template<bool do_debug>
void core::run_phase() {
    if (!(scheduler_clock & 1)) {
        phase_irq = IRQ_F != 0;
        vic2.cycle();
    } else {
        // A read of the ICR observes an underflow in its own cycle.
        cia1.cycle();
        cia2.cycle();
        run_cpu<do_debug>(phase_irq);
        vic2.cycle_end();
        update_light_pen_line();
        sid.cycle();
        master_clock++;
    }
    scheduler_clock++;
}

template<bool do_debug>
void core::scheduled_run(void *ptr, u64 ticks, u64 clock, u32 jitter) {
    auto &th = *static_cast<core *>(ptr);
    const u64 end = th.scheduler_clock + ticks;
    while (th.scheduler_clock < end) {
        if constexpr (do_debug) {
            if (::dbg.do_break) break;
        }
        if (th.scheduler.next_event_tc >= 0 &&
            th.scheduler_clock >= static_cast<u64>(th.scheduler.next_event_tc)) break;
        th.run_phase<do_debug>();
    }
}

void core::reset() {
    scheduler.clear();
    light_pen = {};
    keyboard.new_data = true;
    if (light_pen_enabled) pios.light_pen.touchscreen.touch = {};
    vic2.io.IF.LP = 0;
    vic2.io.LPX = vic2.io.LPY = 0;
    vic2.reset();
    vic2.update_IRQs();
    mem.reset();
    sid.reset();
    cpu.reset();
    cia1.pins.FLAG = cia2.pins.FLAG = 1;
    cia1.pins.CNT = cia2.pins.CNT = 1;
    cia1.reset();
    cia2.reset();
    cpu.regs.do_IRQ = cpu.regs.do_NMI = cpu.regs.NMI_level_detected = 0;
    cpu.regs.NMI_old = cpu.pins.NMI;
    cia1.pins.PRA_in = 0xFF;
    cia1.pins.PRB_in = 0xFF;
    cia2.pins.PRA_in = 0xFF;
    cia2.pins.PRB_in = 0xFF;
    if (reset_PC_to != -1) {
        cpu.force_jump(reset_PC_to);
        printf("\nIMPL RESET_PC_TO!");
    }

    scheduler.cycles_left_to_run = 0;
    scheduler_clock = master_clock * 2;
    phase_irq = 0;
    schedule_first();
}

static u8 read_vic2(void *ptr, u16 addr) {
    auto *core = static_cast<C64::core *>(ptr);
    addr |= ((core->cia2.read_PRA() & 3) ^ 3) << 14;
    // $1000-1FFF 0001  or $9000-9FFFF 1001
    const u32 upper = (addr >> 12) & 0b1111;
    if ((upper == 0b1001) || (upper == 0b0001)) {
        // Enable character ROM only!
        return core->mem.CHARGEN[addr & 0xFFF];
    }
    return core->mem.RAM[addr];
}

static void CIA_update_IRQ(void *ptr, u32 device_num, u8 level) {
    auto *core = static_cast<C64::core *>(ptr);
    core->update_IRQ(device_num, level);
}

static void CIA_update_NMI(void *ptr, u32 device_num, u8 level) {
    auto *core = static_cast<C64::core *>(ptr);
    core->update_NMI(device_num, level);
}

core::core(jsm::regions in_region) : mem(this), vic2(this), region(in_region) {
    has.load_BIOS = true;
    has.save_state = false;
    has.sideload = true;
    has.set_audio_ring = true;
    switch (region) {
        case jsm::regions::USA:
        case jsm::regions::JAPAN:
            display_standard = jsm::display_standards::NTSC;
            break;
        case jsm::regions::EUROPE:
            display_standard = jsm::display_standards::PAL;
            break;
        default:
            printf("\nREGION? %d", region);
    }
    vic2.setup_timing();
    scheduler.run.ptr = this;
    scheduler.run.func[0] = &core::scheduled_run<false>;
    scheduler.run.func[1] = &core::scheduled_run<true>;
    scheduler.max_block_size = vic2.timing.line.cycles_per * 2;
    schedule_first();
    vic2.read_mem_ptr = this;
    vic2.read_mem = &read_vic2;

    cia1.update_irq.ptr = this;
    cia2.update_irq.ptr = this;
    cia1.update_irq.device_num = 2;
    cia2.update_irq.device_num = 1;
    cia1.update_irq.func = &CIA_update_IRQ;
    cia2.update_irq.func = &CIA_update_NMI;
}

u8 core::read_io1(u8 addr, u8 old, bool has_effect) {
    return vic2.open_bus;
}

u8 core::read_io2(u8 addr, u8 old, bool has_effect)
{
    return vic2.open_bus;
}

void core::write_io1(u8 addr, u8 val) {
    //printf("\nWRITE IO1 %02x:%02x", addr, val);

}

void core::write_io2(u8 addr, u8 val) {
    //printf("\nWRITE IO2 %02x:%02x", addr, val);
}

void core::write_testbench(u8 val) {
    testbench.result = val;
    testbench.result_written = true;
    dbgloglog(this, C64_CAT_TESTBENCH, val == 0 ? DBGLS_INFO : DBGLS_ERROR,
              "$D7FF <- %02x (%s)", val, val == 0 ? "PASS" : "FAIL");
    if (std::getenv("EMU_SCREEN_TRACE")) {
        const u8 *screen = mem.RAM + 0x400;
        for (u32 row = 0; row < 23; ++row) {
            std::printf("\nSCREEN %04x:", 0x400 + row * 40);
            for (u32 col = 0; col < 40; ++col) std::printf(" %02x", screen[row * 40 + col]);
        }
        std::printf("\n");
    }
}

void core::update_light_pen_line() {
    // /LP shares CIA1 PB4, including DDR, keyboard and joystick pull-downs.
    cia1.pins.PRB_in = keyboard.read_cols(cia1.read_PRA() & joy2.pin_state());
    const u8 driven = cia1.pins.PRB_out | static_cast<u8>(~cia1.regs.DDRB);
    const bool low = !(driven & cia1.pins.PRB_in & joy1.pin_state() & 0x10);
    if (low && !light_pen.low && !light_pen.pending) {
        // One CPU clock from the Phi2 write to the next VIC sample.
        scheduler.only_add_abs(scheduler_clock + 2, 0, this, &core::light_pen_edge,
                               &light_pen.pending);
    }
    light_pen.low = low;
}

void core::latch_light_pen(u16 x, u16 y) {
    if (light_pen.triggered) return;
    light_pen.triggered = true;
    // The last raster line inhibits capture except in its first cycle.
    if (y == vic2.timing.frame.lines_per - 1 && vic2.hpos > 8) return;
    vic2.io.LPX = x;
    vic2.io.LPY = y;
    vic2.io.IF.LP = 1;
    vic2.update_IRQs();
}

void core::light_pen_edge(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto &th = *static_cast<core *>(ptr);
    // PAL 8565, NTSC 6567R8.
    const u16 offset = th.region == jsm::regions::EUROPE ? 1 : 2;
    th.latch_light_pen(th.vic2.sprite_raster_x() / 2 + offset, th.vic2.raster_counter());
}

void core::light_pen_new_frame() {
    light_pen.triggered = false;
    if (light_pen.low)
        latch_light_pen(vic2.timing.line.cycles_per == 63 ? 0xd1 : 0xd5, 0);
}

void core::sample_light_pen_pixel() {
    if (!light_pen_enabled || light_pen.triggered || !pios.light_pen.connected || !pios.light_pen.enabled) return;
    const auto &touch = pios.light_pen.touchscreen.touch;
    if (!touch.down || touch.x < 0 || touch.y < 0 ||
        touch.x >= static_cast<i32>(vic2.timing.line.pixels_per) ||
        touch.y >= static_cast<i32>(vic2.timing.frame.lines_per)) return;
    if (touch.x == vic2.hpos && touch.y == vic2.vpos)
        latch_light_pen(vic2.sprite_raster_x() / 2, vic2.raster_counter());
}


}
