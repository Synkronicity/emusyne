#include <algorithm>
#include <array>
#include <cstdio>
#include <string>
#include <vector>

#include "system/commodore64/c64_bus.h"
#include "helpers/machine_instance.h"

#define CHECK(expr) do { if (!(expr)) { std::fprintf(stderr, "line %d: %s\n", __LINE__, #expr); return false; } } while (0)

namespace {
u8 read_ram(void *ptr, u16 addr) {
    return (*static_cast<std::array<u8, 16384> *>(ptr))[addr & 0x3fff];
}

bool fetch_schedule(jsm::regions region, const std::string &expected) {
    C64::core machine(region);
    machine.describe_io();
    auto &vic = machine.vic2;
    vic.reset();
    std::array<u8, 16384> ram;
    ram.fill(0x55);
    ram[0x3fff] = 0xff;
    ram[0x39ff] = 0xaa;
    for (u8 i = 0; i < 8; ++i) ram[0x7f8 + i] = i;
    vic.read_mem = read_ram;
    vic.read_mem_ptr = &ram;
    vic.io.ptr.VM = 0x400;
    vic.io.CR1.ECM = 1;
    vic.refresh_counter = 200;
    CHECK(expected.size() == vic.timing.line.cycles_per);
    std::string actual;
    for (u32 cycle = 0; cycle < vic.timing.line.cycles_per; ++cycle) {
        vic.cycle();
        const u8 value = machine.read_io1(0xad, 0, false);
        CHECK(value == machine.read_io2(0xad, 0, false));
        actual += value < 8 ? '0' + value : value == 0xff ? 'i' : value == 0xaa ? 'g' : value == 0x55 ? 'r' : '?';
    }
    if (actual != expected) {
        std::fprintf(stderr, "fetch schedule:\n%s\n%s (expected)\n", actual.c_str(), expected.c_str());
        return false;
    }
    CHECK(vic.refresh_counter == 195);
    return true;
}

bool sprite_pixels_and_priority() {
    C64::core machine(jsm::regions::EUROPE);
    machine.describe_io();
    auto &vic = machine.vic2;
    vic.reset();
    auto &sprite = vic.sprites[0];
    sprite.displaying = true;
    sprite.multicolor = true;
    sprite.x_expand = true;
    sprite.shifter.data = 0xc0000000;
    sprite.shifter.bits_left = 2;
    vic.sprites_shifting = 1;
    for (int pixel = 0; pixel < 4; ++pixel) {
        vic.shift_sprites();
        CHECK(sprite.shifter.color_latch == 3);
    }
    vic.shift_sprites();
    CHECK(sprite.shifter.color_latch == 0);
    CHECK(vic.sprites_shifting == 0);

    // The border masks video, not collision detection.
    vic.hpos = 200;
    vic.hborder_on = true;
    vic.io.EC = 2;
    vic.mtx = 5 << 8;
    vic.px_shifter = 1;
    vic.sprites[0].shifter.color_latch = 1;
    vic.sprites[1].shifter.color_latch = 1;
    vic.output_px();
    CHECK(vic.io.SSx == 3 && vic.io.SDx == 3);
    CHECK(vic.line_output[200] == 2);
    CHECK(vic.read_IO(0x1e, 0, false) == 3);
    CHECK(vic.read_IO(0x1e, 0, true) == 3);
    CHECK(vic.io.SSx == 0);

    // Sprite 0 behind foreground still hides sprite 1 in front of it.
    vic.hborder_on = vic.vborder_on = false;
    vic.io.MDP = 1;
    vic.io.MC[1] = 9;
    vic.px_shifter = 1;
    vic.output_px();
    CHECK(vic.line_output[201] == 5);
    return true;
}

bool raster_edges() {
    C64::core machine(jsm::regions::EUROPE);
    machine.describe_io();
    auto &vic = machine.vic2;
    vic.reset();
    vic.io.IE.RST = 1;
    vic.update_vpos(20);
    vic.update_raster_compare(20);
    CHECK(vic.io.IF.RST && machine.cpu.pins.IRQ);
    vic.write_IO(0x19, 1);
    vic.do_raster_compare();
    CHECK(!vic.io.IF.RST); // Acknowledging a match does not create a new edge.
    vic.update_raster_compare(21);
    vic.update_raster_compare(20);
    CHECK(vic.io.IF.RST);
    vic.io.IF.u = 0;
    vic.io.raster_compare = 0;
    vic.io.raster_compare_protect = false;
    vic.vpos = vic.timing.frame.lines_per - 1;
    vic.hpos = vic.timing.line.pixels_per;
    vic.cycle();
    CHECK(vic.read_IO(0x12, 0, false) == ((vic.timing.frame.lines_per - 1) & 0xff));
    CHECK(!vic.io.IF.RST);
    vic.cycle();
    CHECK(vic.read_IO(0x12, 0, false) == 0 && vic.io.IF.RST);
    return true;
}

bool graphics_pipeline() {
    C64::core machine(jsm::regions::EUROPE);
    machine.describe_io();
    auto &vic = machine.vic2;
    vic.reset();
    std::array<u8, 16384> ram{};
    for (int i = 0; i < 40; ++i) {
        ram[0x400 + i] = i;
        ram[0x1000 + i * 8] = 0x80;
        vic.COLOR[i] = i & 15;
    }
    vic.read_mem = read_ram;
    vic.read_mem_ptr = &ram;
    vic.io.ptr.VM = 0x400;
    vic.io.ptr.CB = 0x1000;
    vic.io.BC[0] = 7;
    vic.io.EC = 3;
    vic.write_IO(0x16, 8);
    vic.hborder_on = true;
    vic.vborder_on = false;
    vic.state = VIC2::core::displaying;
    vic.vpos = 0x30;
    vic.io.latch.DEN = 1;
    vic.bad_line = true;
    for (int cycle = 0; cycle <= 57; ++cycle) {
        vic.cycle();
        if (cycle >= 15 && cycle <= 54) CHECK(vic.open_bus == 0x80);
        vic.cycle_end();
    }
    CHECK(vic.vc == 40 && vic.vmli == 40);
    CHECK(vic.line_output[135] == 3);
    CHECK(vic.line_output[455] == 7 && vic.line_output[456] == 3);
    for (int i = 0; i < 40; ++i) {
        CHECK(vic.SCREEN_MTX[i] == (i | ((i & 15) << 8)));
        CHECK(vic.line_output[(17 + i) * 8] == (i & 15));
        CHECK(vic.line_output[(17 + i) * 8 + 1] == 7);
    }
    return true;
}

bool cpu_pin_handoff() {
    // Test the mid-cycle API contract, without assigning a VIC phase to it.
    M6502::core cpu(M6502::decoded_opcodes);
    cpu.power_on();
    cpu.force_jump(0x800);
    const u8 old_a = cpu.regs.A;
    cpu.pins.D = 0xad; // LDA $d000
    cpu.cycle<false>();
    CHECK(cpu.pins.Addr == 0x801 && !cpu.pins.RW);
    cpu.pins.D = 0;
    cpu.cycle<false>();
    CHECK(cpu.pins.Addr == 0x802);
    cpu.pins.D = 0xd0;
    cpu.cycle<false>();
    CHECK(cpu.pins.Addr == 0xd000 && !cpu.pins.RW);
    CHECK(cpu.regs.A == old_a); // Address launched; read not latched yet.
    cpu.pins.D = 0x42;
    cpu.cycle<false>();
    CHECK(cpu.regs.A == 0x42 && cpu.pins.Addr == 0x803);
    cpu.pins.D = 0x8d; // STA $d001
    cpu.cycle<false>();
    cpu.pins.D = 1;
    cpu.cycle<false>();
    cpu.pins.D = 0xd0;
    cpu.cycle<false>();
    CHECK(cpu.pins.RW && cpu.pins.Addr == 0xd001 && cpu.pins.D == 0x42);
    cpu.cycle<false>(); // The caller has already dispatched the write.
    CHECK(!cpu.pins.RW && cpu.pins.Addr == 0x806);
    return true;
}

struct bus_capture {
    C64::core *machine;
    struct access { u64 clock; bool write; u8 data; };
    std::vector<access> accesses;
};
u8 capture_read(void *ptr, u16, u8, bool effects) {
    auto &capture = *static_cast<bus_capture *>(ptr);
    if (effects) capture.accesses.push_back({capture.machine->master_clock, false, 0x7f});
    return 0x7f;
}
void capture_write(void *ptr, u16, u8 data) {
    auto &capture = *static_cast<bus_capture *>(ptr);
    capture.accesses.push_back({capture.machine->master_clock, true, data});
}

bool c64_bus_handoff_and_irq() {
    C64::core machine(jsm::regions::EUROPE);
    machine.describe_io();
    machine.vic2.reset();
    machine.mem.reset();
    machine.cpu.power_on();
    bus_capture capture{&machine, {}};
    machine.mem.map[0x20] = {false, &capture, &capture, capture_read, capture_write};
    const std::array<u8, 7> program{0xee, 0x00, 0x20, 0xea, 0xea, 0xea, 0xea}; // INC $2000
    std::copy(program.begin(), program.end(), machine.mem.RAM + 0x800);
    machine.cpu.force_jump(0x800);
    for (int i = 0; i < 6; ++i) machine.run_block();
    CHECK(capture.accesses.size() == 3);
    CHECK(!capture.accesses[0].write && capture.accesses[0].data == 0x7f);
    CHECK(capture.accesses[1].write && capture.accesses[1].data == 0x7f);
    CHECK(capture.accesses[2].write && capture.accesses[2].data == 0x80);
    CHECK(capture.accesses[1].clock == capture.accesses[0].clock + 1);
    CHECK(capture.accesses[2].clock == capture.accesses[0].clock + 2);

    // A write launched before BA can finish during the warning period.
    // AEC blocks even writes; BA alone freezes only a pending read.
    machine.mem.RAM[0x800] = 0x8d; // STA $2000
    machine.cpu.force_jump(0x800);
    for (int i = 0; i < 3; ++i) machine.run_block();
    CHECK(machine.cpu.pins.RW);
    capture.accesses.clear();
    machine.vic2.signals = {1, 1};
    machine.run_cpu<false>(0);
    CHECK(capture.accesses.empty());
    machine.vic2.signals.AEC = 0;
    machine.run_cpu<false>(0);
    CHECK(capture.accesses.size() == 1 && capture.accesses[0].write);
    const auto tcu = machine.cpu.regs.TCU;
    machine.run_cpu<false>(0);
    CHECK(capture.accesses.size() == 1 && machine.cpu.regs.TCU == tcu);

    machine.vic2.signals = {};
    machine.vic2.vpos = 19;
    machine.vic2.frame_start_pending = false;
    machine.vic2.hpos = machine.vic2.timing.line.pixels_per - 8;
    machine.vic2.io.IF.u = 0;
    machine.vic2.io.IE.RST = 1;
    machine.vic2.io.raster_compare = 20;
    machine.vic2.io.raster_compare_protect = false;
    machine.vic2.update_IRQs();
    machine.cpu.regs.P.I = 0;
    machine.cpu.regs.do_IRQ = false;
    machine.cpu.force_jump(0x803); // two-cycle NOPs across the raster edge
    machine.run_block();
    machine.run_block();
    CHECK(machine.vic2.vpos == 20 && machine.cpu.pins.IRQ);
    CHECK(!machine.cpu.regs.do_IRQ); // Edge was too late for this NOP's poll.
    machine.run_block();
    CHECK(machine.cpu.regs.IR == 0xea);
    machine.run_block();
    CHECK(machine.cpu.regs.do_IRQ);
    machine.run_block();
    CHECK(machine.cpu.regs.IR == 0x102);
    return true;
}

bool sprite_dma(jsm::regions region) {
    C64::core machine(region);
    machine.describe_io();
    auto &vic = machine.vic2;
    vic.reset();
    const bool pal = region == jsm::regions::EUROPE;
    const std::array<u32, 8> pointers = pal ? std::array<u32, 8>{57, 59, 61, 0, 2, 4, 6, 8}
        : std::array<u32, 8>{58, 60, 62, 64, 1, 3, 5, 7};
    const auto clocks = vic.timing.line.cycles_per;
    for (unsigned mask = 0; mask < 256; ++mask) {
        vic.ba_low_cycles = 0;
        for (auto &sp : vic.sprites) sp.dma = mask & sp.bit;
        unsigned warning = 0;
        for (u32 offset = 0; offset < clocks; ++offset) {
            const u32 cycle = (10 + offset) % clocks; // free bus before the windows
            bool expected = false;
            for (u32 s = 0; s < 8; ++s) {
                for (int phase = -3; phase <= 1; ++phase) {
                    const u32 slot = (pointers[s] + clocks + phase) % clocks;
                    expected |= (mask & (1u << s)) && cycle == slot;
                }
            }
            warning = expected ? warning + 1 : 0;
            vic.update_bus_arbitration(cycle);
            CHECK(vic.signals.BA == expected);
            CHECK(vic.signals.AEC == (warning > 3));
        }
    }
    for (auto &sp : vic.sprites) sp.dma = false;
    std::array<u8, 16384> ram{};
    ram[0x7f8] = 2;
    ram[0x80] = 0x81;
    vic.read_mem = read_ram;
    vic.read_mem_ptr = &ram;
    vic.io.ptr.VM = 0x400;
    vic.vpos = 20;
    auto &sp = vic.sprites[0];
    sp.enabled = true;
    sp.y = 20;
    sp.x = sp.x_latched = 200;
    vic.ba_low_cycles = 0;
    vic.hpos = (pointers[0] - 3) * 8;
    for (int i = 0; i < 3; ++i) { vic.cycle(); vic.cycle_end(); }
    vic.cycle(); // pointer Phi1; first data byte has not been read
    CHECK(vic.open_bus == 2 && sp.mc == 0);
    vic.cycle_end();
    CHECK(sp.mc == 1 && sp.fetched_data == 0x81000000);
    ram[0x81] = 0x42;
    vic.cycle(); // middle data byte is a Phi1 access
    CHECK(vic.open_bus == 0x42 && sp.mc == 2);
    ram[0x82] = 0x24;
    vic.cycle_end(); // last data byte is a later Phi2 access
    CHECK(sp.mc == 3 && sp.fetched_data == 0x81422400);
    CHECK(vic.open_bus == 0x42);
    vic.cycle();
    CHECK(sp.shifter.data == 0x81422400);

    // The fetch halt is released at X=367 on PAL, X=375 on NTSC.
    const u16 first_x = pal ? 367 : 375;
    for (u16 x = first_x - 2; x <= first_x; ++x) {
        sp.x_latched = x;
        sp.displaying = true;
        sp.fetch_halt = true;
        vic.sprites_shifting = 0;
        for (int px = 0; px < 8; ++px) {
            vic.hpos = (pointers[0] + 2) * 8 + px;
            vic.check_sprite_shifts();
        }
        CHECK((vic.sprites_shifting & 1) == (x == first_x));
    }
    return true;
}

bool cia_serial_and_tod() {
    M6526::chip cia;
    cia.pins.CNT = cia.pins.FLAG = 1;
    cia.reset();
    // Input samples SP, MSB first, on rising CNT; SDR retains the completed byte.
    for (u8 byte : {0xa5, 0x3c}) {
        for (int bit = 7; bit >= 0; --bit) {
            cia.pins.CNT = 0; cia.cycle();
            cia.pins.SP = (byte >> bit) & 1;
            cia.pins.CNT = 1; cia.cycle();
        }
        CHECK(cia.read(12, 0, false) == byte);
        CHECK(cia.read(13, 0, true) & 8);
    }
    cia.reset();
    cia.write(4, 3); cia.write(5, 0);
    cia.write(14, 0x41);
    cia.write(12, 0xa5);
    u16 bits = 0;
    int falling = 0, rising = 0, completions = 0;
    int last_byte_edge = -1;
    bool old_cnt = cia.pins.CNT;
    for (int i = 0; i < 160; ++i) {
        cia.cycle();
        if (old_cnt && !cia.pins.CNT) {
            bits = (bits << 1) | cia.pins.SP;
            if (++falling == 1) cia.write(12, 0x3c); // queue a second byte
            if (falling == 8 || falling == 16) last_byte_edge = i;
        }
        if (!old_cnt && cia.pins.CNT) ++rising;
        old_cnt = cia.pins.CNT;
        if (cia.read(13, 0, true) & 8) {
            CHECK(i - last_byte_edge == 3);
            ++completions;
        }
    }
    CHECK(falling == 16 && rising == 16 && bits == 0xa53c && completions == 2);
    CHECK(cia.pins.CNT); // output idles high after the final rising edge
    cia.reset();
    for (int i = 0; i < 60; ++i) cia.tod_pulse();
    CHECK(cia.read(8, 0, false) == 0); // reset stops TOD
    cia.write(11, 0x11); cia.write(10, 0x59); cia.write(9, 0x59); cia.write(8, 9);
    CHECK(cia.read(11, 0, true) == 0x11); // latch the entire time
    for (int i = 0; i < 6; ++i) cia.tod_pulse();
    CHECK(cia.regs.TODHR == 0x92 && cia.regs.TODSEC == 0);
    CHECK(cia.read(9, 0, false) == 0x59);
    CHECK(cia.read(8, 0, false) == 9); // debugger read does not unlatch
    CHECK(cia.read(8, 0, true) == 9);
    CHECK(cia.read(8, 0, true) == 0 && cia.read(11, 0, false) == 0x92);
    cia.write(11, 0x12); // writing 12 flips AM/PM and stops the divider
    CHECK(cia.regs.TODHR == 0x92);
    for (int i = 0; i < 6; ++i) cia.tod_pulse();
    CHECK(cia.regs.TOD10 == 0);
    cia.write(14, 0x80); // five power pulses per tenth
    cia.write(8, 0);
    for (int i = 0; i < 4; ++i) cia.tod_pulse();
    CHECK(cia.regs.TOD10 == 0);
    cia.tod_pulse();
    CHECK(cia.regs.TOD10 == 1);
    cia.write(15, 0x80);
    cia.write(11, 0x92); cia.write(10, 0); cia.write(9, 0); cia.write(8, 1);
    CHECK(cia.read(13, 0, true) & 4); // programming a matching alarm asserts IFR
    cia.cycle(); cia.cycle(); // acknowledge takes two clocks to clear the flag
    cia.write(8, 1);
    CHECK(!(cia.read(13, 0, true) & 4)); // unchanged write is not a new match
    cia.write(8, 2);
    cia.write(13, 0x84);
    for (int i = 0; i < 5; ++i) cia.tod_pulse();
    for (int i = 0; i < 2 && !cia.pins.IRQ; ++i) cia.cycle(); // qualifies on a later clock
    CHECK(cia.pins.IRQ && (cia.read(13, 0, true) & 0x84) == 0x84);
    cia.cycle();
    CHECK(!cia.pins.IRQ);
    return true;
}

bool scheduled_tod(jsm::regions region) {
    C64::core machine(region);
    machine.describe_io(); machine.reset();
    machine.cpu.regs.HLT = 1;
    for (auto *cia : {&machine.cia1, &machine.cia2}) {
        cia->write(14, region == jsm::regions::EUROPE ? 0x80 : 0);
        cia->write(8, 0);
    }
    machine.step_master(machine.vic2.timing.second.cycles_per);
    CHECK(machine.cia1.regs.TODSEC == 1 && machine.cia1.regs.TOD10 == 0);
    CHECK(machine.cia2.regs.TODSEC == 1 && machine.cia2.regs.TOD10 == 0);
    machine.reset();
    machine.cpu.regs.HLT = 1;
    machine.step_master(machine.vic2.timing.second.cycles_per);
    CHECK(machine.cia1.regs.TODSEC == 0); // reset stopped both clocks
    return true;
}

bool testbench_entry() {
    C64::core machine(jsm::regions::USA);
    machine.sideload_data.addr = 0x800;
    machine.sideload_data.buf.allocate(2);
    auto *program = static_cast<u8 *>(machine.sideload_data.buf.ptr);
    program[0] = 0xea; program[1] = 0xea;
    machine.mem.RAM[0x800] = 0;
    machine.mem.RAM[0xcc] = 0; // BASIC input cursor is blinking
    machine.cpu.regs.S = 0xf3;
    machine.cpu.regs.A = 0x42;
    machine.testbench.result_written = true;
    CHECK(machine.prepare_testbench());
    CHECK(machine.mem.RAM[0x800] == 0xea && machine.mem.RAM[0xcc] == 1);
    CHECK(machine.cpu.pins.Addr == 0x800 && machine.cpu.regs.TCU == 0);
    CHECK(machine.cpu.regs.S == 0xf3 && machine.cpu.regs.A == 0x42);
    CHECK(!machine.testbench.result_written);
    return true;
}

bool testbench_basic_entry() {
    C64::core machine(jsm::regions::USA);
    machine.sideload_data.addr = 0x0801;
    const u8 basic[] = {0x0b, 0x08, 10, 0, 0x8f, ' ', 'T', 'E', 'S', 0, 0, 0};
    machine.sideload_data.buf.allocate(sizeof(basic));
    auto *program = static_cast<u8 *>(machine.sideload_data.buf.ptr);
    std::copy(std::begin(basic), std::end(basic), program);
    CHECK(!machine.prepare_testbench());
    machine.mem.RAM[0x2b] = 1;
    machine.mem.RAM[0x2c] = 8;
    machine.mem.RAM[0x37] = 0;
    machine.mem.RAM[0x38] = 0xa0;
    machine.cpu.force_jump(0xe5cd);
    machine.cpu.regs.S = 0xf0;
    machine.testbench.result_written = true;
    CHECK(machine.prepare_testbench());
    CHECK(!machine.testbench.result_written);
    CHECK(machine.cpu.pins.Addr == 0xe5cd && machine.cpu.regs.S == 0xf0);
    CHECK(machine.mem.RAM[0x801] == basic[0] && machine.mem.RAM[0x80c] == 0);
    for (const u16 address : {0x2d, 0x2f, 0x31}) {
        CHECK(machine.mem.RAM[address] == 0x0d && machine.mem.RAM[address + 1] == 8);
    }
    CHECK(machine.mem.RAM[0xc6] == 4);
    CHECK(machine.mem.RAM[0x277] == 'R' && machine.mem.RAM[0x278] == 'U');
    CHECK(machine.mem.RAM[0x279] == 'N' && machine.mem.RAM[0x27a] == 13);
    for (const u8 next : {0x01, 0x05, 0x0c, 0xff}) {
        program[0] = next;
        CHECK(!machine.prepare_testbench());
    }
    program[0] = basic[0];
    program[9] = 'X';
    CHECK(!machine.prepare_testbench());
    program[9] = 0;
    program[6] = 0;
    CHECK(!machine.prepare_testbench());
    program[6] = basic[6];
    program[10] = 1;
    CHECK(!machine.prepare_testbench());
    return true;
}

bool testbench_sys_entry() {
    C64::core machine(jsm::regions::USA);
    machine.sideload_data.addr = 0x0801;
    const u8 basic[] = {0x0c, 0x08, 10, 0, 0x9e, ' ', '2', '0', '6', '2', 0, 0, 0, 0xea};
    machine.sideload_data.buf.allocate(sizeof(basic));
    std::copy(std::begin(basic), std::end(basic), static_cast<u8 *>(machine.sideload_data.buf.ptr));
    CHECK(machine.prepare_testbench());
    CHECK(machine.cpu.pins.Addr == 2062 && machine.mem.RAM[2062] == 0xea);
    CHECK(machine.mem.RAM[0xcc] == 1);
    return true;
}

bool cia_interrupt_pipeline() {
    for (u8 timer = 0; timer < 2; ++timer) {
        const u8 source = 1 << timer;
        const auto start_timer = [&](M6526::chip &cia) {
            cia.write(4 + timer * 2, 3);
            cia.write(5 + timer * 2, 0);
            cia.write(14 + timer, 0x19);
            for (int cycle = 0; cycle < 12 && !(cia.regs.ICR_DATA.u & source); ++cycle)
                cia.cycle();
        };
        // A masked underflow sets the flag, ICR bit 7 and the pin in the same
        // clock; it does not wait for the next CPU read.
        {
            M6526::chip cia;
            cia.reset();
            cia.write(13, 0x80 | source);
            start_timer(cia);
            CHECK((cia.regs.ICR_DATA.u & source) && cia.regs.ICR_DATA.IR && cia.pins.IRQ);
            // Acknowledge: the read returns the pending bits and holds the pin
            // through this clock; it releases on the next cycle, while the
            // source/IR bits stay readable until the second clock after the
            // read (VICE's ACK0 delay stage).
            CHECK(cia.read(13, 0, true) == (0x80 | source));
            cia.cycle();
            CHECK(!cia.pins.IRQ && cia.read(13, 0, false) == (0x80 | source));
            cia.cycle();
            CHECK(!cia.pins.IRQ && !cia.read(13, 0, false));
        }
        // Unacknowledged: the pin stays asserted until an ICR read clears it.
        {
            M6526::chip cia;
            cia.reset();
            cia.write(13, 0x80 | source);
            start_timer(cia);
            cia.cycle();
            CHECK(cia.pins.IRQ);
            CHECK(cia.read(13, 0, true) == (0x80 | source));
            cia.cycle();
            cia.cycle();
            CHECK(!cia.pins.IRQ && !cia.read(13, 0, false));
        }
        // Enabling a mask while the matching flag is already pending asserts on
        // the following clock, not in the write's own clock.
        {
            M6526::chip cia;
            cia.reset();
            start_timer(cia);
            CHECK((cia.regs.ICR_DATA.u & source) && !cia.pins.IRQ && !cia.regs.ICR_DATA.IR);
            cia.write(13, 0x80 | source);
            CHECK(!cia.pins.IRQ);
            cia.cycle();
            CHECK(cia.pins.IRQ && cia.regs.ICR_DATA.IR);
        }
    }
    return true;
}

bool cia_nmi_acknowledgement() {
    C64::core machine(jsm::regions::EUROPE);
    machine.describe_io();
    machine.vic2.reset();
    machine.mem.reset();
    machine.cpu.power_on();
    machine.cia2.pins.FLAG = 1;
    machine.cia2.reset();
    machine.cia2.write(13, 0x90);
    machine.mem.map[0x20] = {false, &machine.cia2, nullptr,
        [](void *ptr, u16, u8 old, bool effects) -> u8 {
            return static_cast<M6526::chip *>(ptr)->read(13, old, effects);
        }, nullptr};
    const std::array<u8, 5> program{0xad, 0x00, 0x20, 0xea, 0xea};
    std::copy(program.begin(), program.end(), machine.mem.RAM + 0x800);
    machine.cpu.force_jump(0x800);
    for (int cycle = 0; cycle < 3; ++cycle) machine.run_cpu<false>(0);
    CHECK(machine.cpu.pins.Addr == 0x2000);
    machine.cia2.pins.FLAG = 0;
    for (int cycle = 0; cycle < 4 && !machine.cpu.pins.NMI; ++cycle)
        machine.cia2.cycle();
    CHECK(machine.cpu.pins.NMI && !machine.cpu.regs.NMI_old);
    machine.run_cpu<false>(0);
    machine.cia2.cycle(); // the acknowledge releases NMI on the next clock
    CHECK(machine.cpu.regs.A == 0x90 && !machine.cpu.pins.NMI);
    CHECK(machine.cpu.regs.do_NMI);
    machine.run_cpu<false>(0);
    CHECK(machine.cpu.regs.IR == 0x101);
    return true;
}

bool cia_force_load() {
    M6526::chip cia;
    cia.write(4, 0x55);
    cia.write(5, 3);
    cia.write(6, 0x55);
    cia.write(7, 3);
    CHECK(cia.timerA.count == 0x355 && cia.timerB.count == 0x355);
    cia.timerA.count = cia.timerB.count = 0x1234;
    cia.write(14, 0x11);
    cia.write(15, 0x11);
    CHECK(cia.timerA.count == 0x1234 && cia.timerB.count == 0x1234);
    CHECK(cia.read(14, 0, false) == 1 && cia.read(15, 0, false) == 1);
    cia.cycle();
    cia.cycle();
    CHECK(cia.timerA.count == 0x355 && cia.timerB.count == 0x355);
    cia.cycle(); // count-enable recovery clock
    CHECK(cia.timerA.count == 0x355 && cia.timerB.count == 0x355);
    for (int i = 3; i < 89; ++i) cia.cycle();
    CHECK(cia.timerA.count == 0x2ff && cia.timerB.count == 0x2ff);
    return true;
}

bool cia_count_enable() {
    M6526::chip cia;
    cia.timerA.count = cia.timerB.count = 100;
    cia.write(14, 1);
    cia.write(15, 1);
    cia.cycle();
    cia.cycle();
    CHECK(cia.timerA.count == 100 && cia.timerB.count == 100);
    cia.cycle();
    CHECK(cia.timerA.count == 99 && cia.timerB.count == 99);
    cia.write(14, 0);
    cia.write(15, 0);
    cia.cycle();
    cia.cycle();
    CHECK(cia.timerA.count == 97 && cia.timerB.count == 97);
    cia.cycle();
    CHECK(cia.timerA.count == 97 && cia.timerB.count == 97);
    return true;
}

bool cia_reload_outputs_and_reset() {
    M6526::chip cia;
    cia.pins.PRA_in = cia.pins.PRB_in = 0xff;
    cia.pins.FLAG = cia.pins.CNT = 1;
    cia.reset();
    CHECK(cia.timerA.count == 0xffff && cia.timerB.latch == 0xffff);
    CHECK(cia.read(0, 0, true) == 0xff && cia.read(1, 0, true) == 0xff);

    // Both timers reload from a stopped high-byte write; a low-byte write
    // changes only the latch unless it coincides with a reload window.
    cia.write(4, 0); cia.write(5, 0);
    cia.write(6, 0); cia.write(7, 1);
    cia.write(4, 1);
    CHECK(cia.timerA.count == 0 && cia.timerA.latch == 1);
    cia.write(15, 0x51); // B counts A underflows
    cia.cycle(); cia.cycle();
    cia.write(14, 0x17); // A force-load/start, PB6 toggle
    CHECK(cia.read(1, 0, false) == 0xff); // start sets toggle high
    cia.cycle();
    CHECK(cia.timerA.count == 0 && cia.timerB.count == 0x100);
    cia.cycle(); // force load AND zero underflow: pulse must not be lost
    CHECK(cia.timerA.count == 1 && cia.regs.ICR_DATA.TA);
    CHECK(cia.read(1, 0, false) == 0xbf);
    cia.cycle();
    CHECK(cia.timerA.count == 1 && cia.timerB.count == 0x100);
    cia.cycle();
    CHECK(cia.read(1, 0, false) == 0xff);
    CHECK(cia.timerB.count == 0xff);
    cia.cycle();
    cia.cycle();
    CHECK(cia.timerB.count == 0xfe);

    for (u8 timer = 0; timer < 2; ++timer) {
        cia.reset();
        auto &counter = timer ? cia.timerB : cia.timerA;
        const u8 lo = 4 + timer * 2, ctrl = 14 + timer;
        cia.write(lo, 3); cia.write(lo + 1, 0);
        cia.write(ctrl, 1);
        bool saw_reload = false;
        for (int i = 0; i < 20; ++i) {
            const u16 old = counter.count;
            cia.cycle();
            CHECK(counter.count <= 3);
            saw_reload |= counter.count > old;
        }
        CHECK(saw_reload);
        cia.write(ctrl, 0x19); // one-shot force load, then stop internally
        for (int i = 0; i < 20; ++i) cia.cycle();
        CHECK(!(cia.read(ctrl, 0, false) & 1) && counter.count == 3);
        CHECK(counter.count_pipe == 0);
        cia.write(lo, 5);
        CHECK(counter.count == 3); // stopped, outside a reload window
        cia.write(lo + 1, 1);
        CHECK(counter.count == 0x105);
    }

    cia.reset();
    cia.write(13, 0x90); // FLAG IRQ mask
    cia.cycle(); cia.cycle();
    CHECK(!cia.pins.IRQ); // high->high isn't an edge
    cia.pins.FLAG = 0;
    cia.cycle();
    CHECK(cia.pins.IRQ && cia.read(13, 0, false) == 0x90);
    CHECK(cia.read(13, 0, true) == 0x90); // the pin is held through this clock
    cia.cycle();
    CHECK(!cia.pins.IRQ); // released once the CPU clock completes
    cia.cycle();
    CHECK(!cia.pins.IRQ); // held low doesn't retrigger
    cia.pins.FLAG = 1; cia.cycle();
    cia.pins.FLAG = 0; cia.cycle();
    CHECK(cia.pins.IRQ);
    cia.reset();
    CHECK(!cia.pins.IRQ && !cia.regs.ICR_DATA.u && !cia.regs.ICR_MASK.u);
    CHECK(!cia.regs.CRA.u && !cia.regs.CRB.u && !cia.regs.DDRA && !cia.regs.DDRB);
    CHECK(cia.timerA.count == 0xffff && cia.timerB.count == 0xffff);
    CHECK(!cia.timerA.count_pipe && !cia.timerB.step_pending);

    C64::core machine(jsm::regions::EUROPE);
    machine.describe_io();
    machine.reset();
    machine.cia1.regs.ICR_DATA.TA = 1;
    machine.cia1.write(13, 0x81);
    machine.cia2.regs.ICR_DATA.TB = 1;
    machine.cia2.write(13, 0x82);
    machine.vic2.io.IF.RST = machine.vic2.io.IE.RST = 1;
    machine.vic2.update_IRQs();
    CHECK(machine.cpu.pins.IRQ); // VIC asserts IRQ in the write's own clock
    machine.cia1.cycle();
    machine.cia2.cycle();
    CHECK(machine.cpu.pins.IRQ && machine.cpu.pins.NMI); // CIAs one clock later
    machine.cia1.read(13, 0, true);
    CHECK(machine.cpu.pins.IRQ); // VIC still owns IRQ
    machine.cpu.regs.do_IRQ = machine.cpu.regs.do_NMI = machine.cpu.regs.NMI_level_detected = 1;
    machine.reset();
    CHECK(!machine.IRQ_F && !machine.NMI_F && !machine.cpu.pins.IRQ && !machine.cpu.pins.NMI);
    CHECK(!machine.vic2.io.IF.u && !machine.vic2.io.IE.u);
    CHECK(!machine.cpu.regs.do_IRQ && !machine.cpu.regs.do_NMI && !machine.cpu.regs.NMI_level_detected);
    return true;
}

void setup_scheduled_machine(C64::core &machine) {
    debugger_widgets_add_button(machine.opts, "Load selected file", 1, 0);
    machine.describe_io();
    machine.reset();
    machine.cpu.power_on();
    const std::array<u8, 7> program{0xee, 0x00, 0x20, 0x4c, 0x00, 0x08, 0xea};
    std::copy(program.begin(), program.end(), machine.mem.RAM + 0x800);
    machine.cpu.force_jump(0x800);
    machine.cia1.timerA.count = 0xffff;
    machine.cia1.write(14, 1);
    machine.vic2.write_IO(0x11, 0x1b);
}

struct phase_event {
    C64::core *machine;
    u64 fired_at{};
    u32 jitter{};
    u32 calls{};
};

void phase_change(void *ptr, u64, u64 clock, u32 jitter) {
    auto &event = *static_cast<phase_event *>(ptr);
    event.fired_at = clock;
    event.jitter = jitter;
    event.calls++;
    event.machine->mem.RAM[0x800] = 0xa9; // change the pending opcode fetch
}

void schedule_from_write(void *ptr, u16, u8) {
    auto &event = *static_cast<phase_event *>(ptr);
    auto &machine = *event.machine;
    machine.scheduler.only_add_abs(machine.scheduler_clock + 1, 0, &event,
                                  phase_change, nullptr);
}

bool scheduler_phases(jsm::regions region) {
    C64::core legacy(region), batched(region), split(region);
    setup_scheduled_machine(legacy);
    setup_scheduled_machine(batched);
    setup_scheduled_machine(split);
    // Compare with the unscheduled device order across a full frame, including
    // bad lines, rather than comparing two uses of the callback.
    const u32 clocks = legacy.vic2.timing.frame.cycles_per + 20;
    for (u32 i = 0; i < clocks; ++i) {
        const u8 irq = legacy.IRQ_F != 0;
        legacy.vic2.cycle();
        legacy.run_cpu<false>(irq);
        legacy.vic2.cycle_end();
        legacy.cia1.cycle();
        legacy.cia2.cycle();
        legacy.sid.cycle();
        legacy.master_clock++;
        split.scheduler.run_for_cycles(1);
        split.scheduler.run_for_cycles(1);
    }
    batched.step_master(clocks);
    for (auto *candidate : {&batched, &split}) {
        CHECK(candidate->master_clock == legacy.master_clock);
        CHECK(candidate->scheduler_clock == clocks * 2);
        CHECK(candidate->cpu.regs.PC == legacy.cpu.regs.PC);
        CHECK(candidate->cpu.regs.TCU == legacy.cpu.regs.TCU);
        CHECK(candidate->cpu.pins.Addr == legacy.cpu.pins.Addr);
        CHECK(candidate->cpu.pins.RW == legacy.cpu.pins.RW);
        CHECK(candidate->cpu.pins.D == legacy.cpu.pins.D);
        CHECK(candidate->mem.RAM[0x2000] == legacy.mem.RAM[0x2000]);
        CHECK(candidate->cia1.timerA.count == legacy.cia1.timerA.count);
        CHECK(candidate->vic2.vpos == legacy.vic2.vpos);
        CHECK(candidate->vic2.hpos == legacy.vic2.hpos);
        CHECK(candidate->vic2.master_frame == legacy.vic2.master_frame);
        CHECK(std::equal(candidate->vic2.cur_output,
                         candidate->vic2.cur_output + candidate->vic2.timing.frame.num_pixels,
                         legacy.vic2.cur_output));
    }

    split.reset();
    split.cpu.force_jump(0x800);
    phase_event event{&split};
    const auto start = split.scheduler_clock;
    split.scheduler.only_add_abs(start + 1, 0, &event, phase_change, nullptr);
    split.scheduler.run_for_cycles(1);
    CHECK(event.calls == 1 && event.fired_at == start + 1 && event.jitter == 0);
    CHECK(split.cpu.regs.TCU == 0); // Phi1/event did not consume the pending read.
    split.scheduler.run_for_cycles(1);
    CHECK(split.cpu.regs.IR == 0xa9 && split.cpu.regs.TCU == 1);
    CHECK(event.calls == 1);

    split.mem.map[0x20] = {false, &event, &event, nullptr, schedule_from_write};
    split.cpu.pins.RW = 1;
    split.cpu.pins.Addr = 0x2000;
    split.cpu.pins.D = 0x55;
    split.step_master(4);
    CHECK(event.calls == 2 && event.fired_at == start + 4 && event.jitter == 0);

    // Reset discards both future events and a suspended Phi2; no old bus write
    // or scheduler budget may leak into the restarted machine.
    split.scheduler.only_add_abs(split.scheduler_clock + 10, 0, &event, phase_change, nullptr);
    split.scheduler.run_for_cycles(1);
    CHECK(split.scheduler_clock & 1);
    split.reset();
    CHECK(split.scheduler_clock == split.master_clock * 2);
    const auto reset_clock = split.master_clock;
    const auto reset_line = split.vic2.vpos;
    split.finish_scanline();
    CHECK(split.master_clock == reset_clock + split.vic2.timing.line.cycles_per + 1);
    CHECK(split.vic2.vpos == reset_line + 1 && split.vic2.hpos == 8);
    CHECK(event.calls == 2);
    const auto line_clock = split.master_clock;
    split.finish_scanline();
    CHECK(split.master_clock == line_clock + split.vic2.timing.line.cycles_per);
    const auto frame = split.vic2.master_frame;
    split.finish_frame();
    CHECK(split.vic2.master_frame == frame + 1 && split.vic2.hpos == 8);
    return true;
}

bool dynamic_bad_lines(jsm::regions region) {
    C64::core machine(region);
    setup_scheduled_machine(machine);
    auto &vic = machine.vic2;
    // Scan enable/disable across the entire BA/matrix window, including late
    // starts. Each write occurs at the scheduler stop after the VIC sample.
    for (u32 start = 10; start <= 54; ++start) {
        machine.reset();
        vic.vpos = 0x33;
        vic.hpos = start * 8;
        vic.vmli = vic.vc = 0; // skip directly past the normal cycle-14 reset
        vic.io.latch.DEN = 1;
        vic.io.CR1.u = 0x12; // YSCROLL mismatch
        vic.bad_line = false;
        vic.state = VIC2::core::idle;
        machine.scheduler.clear();
        machine.schedule_first();
        machine.scheduler.run_for_cycles(1);
        CHECK(!vic.bad_line && !vic.signals.BA);
        vic.write_IO(0x11, 0x13);
        CHECK(!vic.bad_line && vic.state == VIC2::core::idle);
        machine.scheduler.run_for_cycles(2);
        CHECK(vic.bad_line && vic.state == VIC2::core::displaying);
        CHECK(vic.signals.BA == (start + 1 <= 53));
        CHECK(!vic.signals.AEC); // a late bad line still needs BA warning
        for (u32 elapsed = 1; elapsed <= 3; ++elapsed) {
            machine.scheduler.run_for_cycles(2);
            if (vic.signals.AEC != (elapsed == 3 && start + 1 + elapsed <= 53))
                std::fprintf(stderr, "dynamic BA start=%u elapsed=%u hpos=%u BA=%u AEC=%u warning=%u\n",
                             start, elapsed, vic.hpos, vic.signals.BA, vic.signals.AEC, vic.ba_low_cycles);
            CHECK(vic.signals.AEC == (elapsed == 3 && start + 1 + elapsed <= 53));
        }
        vic.write_IO(0x11, 0x12);
        CHECK(vic.bad_line);
        machine.scheduler.run_for_cycles(2);
        CHECK(!vic.bad_line && !vic.signals.BA && !vic.signals.AEC);
    }

    machine.reset();
    vic.vpos = 0x30;
    vic.hpos = 8 * 8;
    vic.io.CR1.u = 0;
    machine.scheduler.run_for_cycles(1);
    vic.write_IO(0x11, 0x10);
    vic.write_IO(0x11, 0x00);
    machine.scheduler.run_for_cycles(2);
    CHECK(!vic.io.latch.DEN && !vic.bad_line);
    vic.write_IO(0x11, 0x10);
    CHECK(!vic.io.latch.DEN);
    machine.scheduler.run_for_cycles(2);
    CHECK(vic.io.latch.DEN && vic.bad_line);
    vic.write_IO(0x11, 0);
    machine.scheduler.run_for_cycles(2);
    CHECK(vic.io.latch.DEN && vic.bad_line); // DEN stays latched for the frame
    return true;
}

bool light_pen_configuration(const char *mode) {
    auto &catalog = get_hardware_catalog();
    configuration_error error;
    machine_construction_request request;
    CHECK(make_machine_construction_request(catalog, {"c64"}, {mode}, {}, request, error));
    auto machine = construct_machine(request, error);
    CHECK(machine != nullptr);
    auto *core = dynamic_cast<C64::core *>(machine->system.get());
    CHECK(core && !core->light_pen_enabled);
    for (auto *pio : machine->devices->physical_io_devices()) CHECK(pio->kind != HID_TOUCHSCREEN);
    const auto default_hash = request.hash;

    const configuration_assignment enabled[]{{"light_pen", make_choice_value("enabled")}};
    CHECK(make_machine_construction_request(catalog, {"c64"}, {mode}, enabled, request, error));
    CHECK(request.hash != default_hash);
    machine = construct_machine(request, error);
    CHECK(machine != nullptr);
    core = dynamic_cast<C64::core *>(machine->system.get());
    CHECK(core && core->light_pen_enabled);
    auto &pen = core->pios.light_pen;
    CHECK(pen.kind == HID_TOUCHSCREEN && pen.enabled && pen.connected);
    CHECK(pen.touchscreen.params.width == core->vic2.timing.line.pixels_per);
    CHECK(pen.touchscreen.params.height == core->vic2.timing.frame.lines_per);
    const auto *interface = machine->devices->find_interface(HID_TOUCHSCREEN, &pen);
    CHECK(interface && interface->description && interface->id == "touchscreen");
    CHECK(machine->devices->find_device(interface->owner_id)->type->id == catalog_id{"c64.light_pen"});
    session_error session_error;
    CHECK(machine->devices->validate(session_error));
    auto assignments = configuration_assignments_from_resolved(request.configuration);
    machine_construction_request restored;
    CHECK(make_machine_construction_request(catalog, {"c64"}, {mode}, assignments, restored, error));
    CHECK(restored.hash == request.hash);
    const configuration_assignment invalid[]{{"light_pen", make_choice_value("bogus")}};
    CHECK(!make_machine_construction_request(catalog, {"c64"}, {mode}, invalid, restored, error));

    core->reset();
    auto &vic = core->vic2;
    vic.vpos = 100;
    vic.frame_start_pending = false;
    vic.hpos = 200;
    vic.io.IE.LP = 1;
    pen.touchscreen.touch = {201, 100, 1};
    vic.output_px();
    CHECK(!vic.io.IF.LP);
    vic.output_px();
    CHECK(vic.io.IF.LP && core->light_pen.triggered && core->cpu.pins.IRQ);
    CHECK(vic.io.LPX == 44 && vic.io.LPY == 100); // displayed X=201 -> VIC X=89
    vic.write_IO(0x19, 8);
    pen.touchscreen.touch.x = 202;
    vic.output_px();
    CHECK(!vic.io.IF.LP && vic.io.LPX == 44); // only one capture per frame
    core->light_pen_new_frame();
    pen.touchscreen.touch = {-1, 100, 1};
    core->sample_light_pen_pixel();
    CHECK(!core->light_pen.triggered);
    pen.touchscreen.touch = {203, 100, 0};
    core->sample_light_pen_pixel();
    CHECK(!core->light_pen.triggered);
    pen.touchscreen.touch.down = 1;
    core->sample_light_pen_pixel();
    CHECK(core->light_pen.triggered && vic.io.LPX == 45);
    core->reset();
    CHECK(!pen.touchscreen.touch.down && !core->light_pen.pending && !core->light_pen.triggered);
    core->cpu.power_on();
    core->mem.RAM[0x800] = 0x4c;
    core->mem.RAM[0x801] = 0;
    core->mem.RAM[0x802] = 8;
    core->cpu.force_jump(0x800);
    pen.touchscreen.touch = {201, 100, 1};
    core->step_master(vic.timing.line.cycles_per * 101);
    CHECK(vic.io.IF.LP && vic.io.LPX == 44 && vic.io.LPY == 100);
    vic.write_IO(0x19, 8);
    core->step_master(vic.timing.frame.cycles_per);
    CHECK(vic.io.IF.LP && vic.io.LPX == 44 && vic.io.LPY == 100);
    pen.touchscreen.touch.down = 0;
    vic.write_IO(0x19, 8);
    core->step_master(vic.timing.frame.cycles_per);
    CHECK(!vic.io.IF.LP);
    return true;
}

bool light_pen_cia(jsm::regions region) {
    C64::core machine(region);
    setup_scheduled_machine(machine);
    auto &vic = machine.vic2;
    machine.mem.write_IO(0xdc01, 0xff);
    machine.mem.write_IO(0xdc03, 0x10);
    vic.vpos = 100;
    vic.frame_start_pending = false;
    vic.hpos = 160;
    vic.io.IE.LP = 1;
    machine.scheduler.run_for_cycles(1);
    machine.mem.write_IO(0xdc01, 0xef);
    CHECK(machine.light_pen.pending && !vic.io.IF.LP && !machine.light_pen_enabled);
    machine.scheduler.run_for_cycles(1);
    CHECK(!vic.io.IF.LP);
    machine.scheduler.run_for_cycles(1);
    CHECK(vic.io.IF.LP && machine.cpu.pins.IRQ && !machine.light_pen.pending);
    CHECK(vic.io.LPX == (region == jsm::regions::EUROPE ? 33 : 34) && vic.io.LPY == 100);
    vic.write_IO(0x19, 8);
    machine.mem.write_IO(0xdc01, 0xff);
    machine.mem.write_IO(0xdc01, 0xef);
    machine.scheduler.run_for_cycles(2);
    CHECK(!vic.io.IF.LP); // acknowledge doesn't rearm the latch
    machine.light_pen_new_frame();
    CHECK(vic.io.IF.LP && vic.io.LPY == 0);
    CHECK(vic.io.LPX == (region == jsm::regions::EUROPE ? 0xd1 : 0xd5));
    machine.mem.write_IO(0xdc01, 0xff);
    machine.light_pen_new_frame();
    vic.write_IO(0x19, 8);
    CHECK(!vic.io.IF.LP);
    // Driving a zero with DDR=input must not pull the light-pen pin low.
    machine.mem.write_IO(0xdc03, 0);
    machine.mem.write_IO(0xdc01, 0xef);
    CHECK(!machine.light_pen.low && !machine.light_pen.pending);
    machine.mem.write_IO(0xdc03, 0x10);
    CHECK(machine.light_pen.pending);
    machine.reset();
    CHECK(!machine.light_pen.pending && !machine.light_pen.triggered && !vic.io.IF.LP);
    return true;
}
}

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    // Cycle indices describe the VIC fetch phase, not CPU read-latch time.
    if (!fetch_schedule(jsm::regions::EUROPE, "3i4i5i6i7irrrrr" + std::string(40, 'g') + "ii0i1i2i")) return 1;
    if (!fetch_schedule(jsm::regions::USA, "i4i5i6i7iirrrrr" + std::string(40, 'g') + "iii0i1i2i3")) return 1;
    if (!sprite_pixels_and_priority() || !raster_edges() || !cpu_pin_handoff() || !graphics_pipeline()) return 1;
    if (!c64_bus_handoff_and_irq() || !cia_force_load() || !cia_count_enable()) return 1;
    if (!cia_reload_outputs_and_reset() || !testbench_entry()) return 1;
    if (!testbench_basic_entry() || !testbench_sys_entry() || !cia_interrupt_pipeline()) return 1;
    if (!cia_nmi_acknowledgement()) return 1;
    if (!cia_serial_and_tod() || !scheduled_tod(jsm::regions::EUROPE) || !scheduled_tod(jsm::regions::USA)) return 1;
    if (!scheduler_phases(jsm::regions::EUROPE) || !scheduler_phases(jsm::regions::USA)) return 1;
    if (!dynamic_bad_lines(jsm::regions::EUROPE) || !dynamic_bad_lines(jsm::regions::USA)) return 1;
    if (!light_pen_configuration("c64.pal") || !light_pen_configuration("c64.ntsc")) return 1;
    if (!light_pen_cia(jsm::regions::EUROPE) || !light_pen_cia(jsm::regions::USA)) return 1;
    if (!sprite_dma(jsm::regions::EUROPE) || !sprite_dma(jsm::regions::USA)) return 1;
    std::puts("C64 VIC-II smoke: fetch/pixel pipelines, collision priority, raster IRQ sampling, RMW bus phases, sprite DMA arbitration/reuse, CIA control pipelines, half-cycle scheduler, optional light-pen catalog/input/latency passed");
    return 0;
}
