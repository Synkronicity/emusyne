#include <cstdlib>
#include <cstdio>
#include <cassert>

#include "mac_regs.h"
#include "mac_bus.h"
#include "mac_input_devices.h"
#include "mac_display.h"

namespace mac {
static constexpr u16 ulmask[4] = {
        0, // UDS = 0 LDS = 0
        0xFF, // UDS = 0 LDS = 1
        0xFF00, // UDS = 1 LDS = 0
        0xFFFF // UDS = 1 LDS = 1
};

u32 read_trace_m68k(void *ptr, u32 addr, u32 UDS, u32 LDS);

namespace
{
bool attach_keyboard(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    auto *operations = static_cast<const mac_device::m0110_keyboard_operations *>(endpoint.operations);
    if (!machine || !endpoint.object || !operations || machine->attached_keyboard) return false;
    machine->attached_keyboard = {
        .device = endpoint.object,
        .operations = operations,
    };
    operations->attach(endpoint.object);
    return true;
}

void detach_keyboard(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    if (!machine || machine->attached_keyboard.device != endpoint.object) return;
    machine->attached_keyboard.operations->detach(endpoint.object);
    machine->attached_keyboard = {};
}

bool attach_mouse(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    auto *operations = static_cast<const mac_device::classic_mouse_operations *>(endpoint.operations);
    if (!machine || !endpoint.object || !operations || machine->attached_mouse) return false;
    machine->attached_mouse = {
        .device = endpoint.object,
        .operations = operations,
    };
    operations->attach(endpoint.object);
    return true;
}

void detach_mouse(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    if (!machine || machine->attached_mouse.device != endpoint.object) return;
    machine->attached_mouse.operations->detach(endpoint.object);
    machine->attached_mouse = {};
    machine->mouse_io = {};
}
}

attachment_port_binding bind_input_port(void *device, catalog_id port_id) {
    static constexpr attachment_port_operations keyboard_operations{
        .attach = attach_keyboard,
        .detach = detach_keyboard,
    };
    static constexpr attachment_port_operations mouse_operations{
        .attach = attach_mouse,
        .detach = detach_mouse,
    };
    const attachment_port_operations *operations = nullptr;
    if (port_id == catalog_id{"keyboard"}) operations = &keyboard_operations;
    if (port_id == catalog_id{"mouse"}) operations = &mouse_operations;
    return {
        .object = operations ? device : nullptr,
        .operations = operations,
    };
}

core::core(variants variant) : iwm{this, variant} {
    has.load_BIOS = true;
    has.max_loaded_files = 1;
    has.max_loaded_folders = 1;
    has.save_state = false;
    kind = variant;
    switch (variant) {
        case mac128k:
            RAM_size = 128 * 1024;
            ROM_size = 64 * 1024;
            snprintf(label, sizeof(label), "Mac Classic 128K");
            break;
        case mac512k:
            RAM_size = 512 * 1024;
            ROM_size = 64 * 1024;
            snprintf(label, sizeof(label), "Mac Classic 512K");
            break;
        case macplus_1mb:
            RAM_size = 1 * 1024 * 1024;
            ROM_size = 128 * 1024;
            snprintf(label, sizeof(label), "Mac Plus 1MB");
            break;
        case powerbook100:
            // 4MB fills the 0-0x3FFFFF RAM window exactly, so the ROM's sizing pass sees no
            // mirroring; the Plus's 1MB does mirror.
            RAM_size = 4 * 1024 * 1024;
            ROM_size = 256 * 1024;
            snprintf(label, sizeof(label), "PowerBook 100");
            break;
        default:
            assert(1 == 2);
    }
    // The ADB transceiver is clocked from the e-clock (783360 Hz), and an ADB byte is eight
    // bit-times, ~800us; the driver's timeouts assume it.
    adb.via = &via;
    adb.cycles_per_byte = (783360 * 800) / 1000000;
    RAM = static_cast<u16 *>(calloc(1, RAM_size));
    RAM_mask = (RAM_size >> 1) - 1; // in words
    ROM = static_cast<u16 *>(calloc(1, ROM_size));
    ROM_mask = (ROM_size >> 1) - 1;
    kind = variant;

    jsm_debug_read_trace dt;
    dt.read_trace_m68k = &read_trace_m68k;
    dt.ptr = this;
    cpu.setup_tracing(&dt, &clock.cpu_cycles);

    jsm.described_inputs = false;
    jsm.cycles_left = 0;
}

    core::~core() {
    if (RAM) free(RAM);
    if (ROM) free(ROM);
    RAM = nullptr;
    ROM = nullptr;
}

void core::set_sound_output(u32 set_to)
{
    sound.io.on = set_to;
}

void core::step_CPU()
{
    //if (io.m68k.stuck) dbg_printf("\nSTUCK cyc %lld", *cpu.trace.cycles);
    cpu.cycle<true>();
    if (cpu.pins.FC == 7) {
        // Auto-vector interrupts!
        cpu.pins.VPA = 1;
        return;
    }
    if (cpu.pins.AS && (!cpu.pins.DTACK)) {
        if (!cpu.pins.RW) { // read
            io.cpu.last_read_data = cpu.pins.D = mainbus_read(cpu.pins.Addr, cpu.pins.UDS, cpu.pins.LDS, io.cpu.last_read_data, true);
            cpu.pins.DTACK = 1;
            if (::dbg.do_debug && ::dbg.traces.m68000.mem && ((cpu.pins.FC & 1) || ::dbg.traces.m68000.ifetch)) {
                dbg_printf(DBGC_READ "\nr.M68k(%lld)   %06x  v:%04x" DBGC_RST, clock.master_cycles, cpu.pins.Addr, cpu.pins.D);
            }
        }
        else { // write
            mainbus_write(cpu.pins.Addr, cpu.pins.UDS, cpu.pins.LDS, cpu.pins.D);
            cpu.pins.DTACK = 1;
            if (::dbg.do_debug && ::dbg.traces.m68000.mem && (cpu.pins.FC & 1)) {
                dbg_printf(DBGC_WRITE "\nw.M68k(%lld)   %06x  v:%04x" DBGC_RST, clock.master_cycles, cpu.pins.Addr, cpu.pins.D);
            }
        }
    }
}

void core::set_cpu_irq()
{
    // TODO: ???
    u32 level = io.irq.via | (io.irq.scc << 1) | (io.irq.iswitch << 2);
    cpu.set_interrupt_level(level);
    //cpu.set_interrupt_level(0);
}

// The Mac's VBL "Mouse" task compares RawMouse to MTemp and redraws the cursor if they differ.
// Button state goes through the VIA pin, port B bit 3.
void core::apply_mouse()
{
    const mac_device::mouse_sample sample = sample_mouse();
    if (!sample.valid) return;

    static constexpr u32 ADDR_MTEMP_Y = 0x0828;
    static constexpr u32 ADDR_MTEMP_X = 0x082A;
    static constexpr u32 ADDR_RAWMOUSE_Y = 0x082C;
    static constexpr u32 ADDR_RAWMOUSE_X = 0x082E;
    static constexpr u32 ADDR_CRSRNEW = 0x08CE;

    if (!mouse_io.ready) {
        // Boot's RAM test pattern leaves RawMouse at (15,15).
        u16 rx = read_RAM(ADDR_RAWMOUSE_X, 0xFFFF, 0);
        u16 ry = read_RAM(ADDR_RAWMOUSE_Y, 0xFFFF, 0);
        if (rx != 15 || ry != 15) return;
        mouse_io.ready = true;
    }

    i32 x = sample.x;
    i32 y = sample.y;
    if (x < 0) x = 0; else if (x >= 512) x = 511;
    if (y < 0) y = 0; else if (y >= 342) y = 341;

    if (mouse_io.applied && x == mouse_io.last_x && y == mouse_io.last_y) return;
    mouse_io.applied = true;
    mouse_io.last_x = x; mouse_io.last_y = y;

    write_RAM(ADDR_MTEMP_X, 0xFFFF, static_cast<u16>(x));
    write_RAM(ADDR_MTEMP_Y, 0xFFFF, static_cast<u16>(y));
    write_RAM(ADDR_RAWMOUSE_X, 0xFFFF, static_cast<u16>(x));
    write_RAM(ADDR_RAWMOUSE_Y, 0xFFFF, static_cast<u16>(y));
    // CrsrNew is a single BOOLEAN byte at an even address: the word's UPPER byte (UDS), not the
    // lower one.
    write_RAM(ADDR_CRSRNEW, 0xFF00, 1 << 8);
}

mac_device::mouse_sample core::sample_mouse() const
{
    if (kind != powerbook100)
        return attached_mouse ? attached_mouse.sample() : mac_device::mouse_sample{};
    const JSM_MOUSE &state = pios.trackball.mouse;
    return {
        .x = state.abs.x,
        .y = state.abs.y,
        .valid = state.abs.valid,
        .button_down = state.abs.down != 0,
    };
}

u8 core::keyboard_cmd(u8 cmd)
{
    if (attached_keyboard) return attached_keyboard.command(cmd);
    switch (cmd) {
        case 0x10: case 0x14: { // Inquiry / Instant
            if (kbd_io.count == 0) return 0x7B; // Null
            u8 v = kbd_io.queue[kbd_io.head];
            kbd_io.head = (kbd_io.head + 1) % 32;
            kbd_io.count--;
            return v;
        }
        case 0x16: return 0x03; // Model number (US layout)
        case 0x36: return 0x7D; // Test
        // This Mac 512K ROM also periodically, ~every 2.4s, writes 0x00 immediately before a
        // Model query, in the same ACR shift-out mode as a real command; its expected response
        // is unconfirmed.
        default: return 0x7B;
    }
}

void core::apply_keyboard()
{
    if (kind != powerbook100) return;
    JSM_KEYBOARD &kb = pios.keyboard.keyboard;
    for (u32 i = 0; i < kb.num_keys && i < 100; i++) {
        u32 now = kb.key_states[i];
        u32 before = kbd_io.prev_state[i];
        if (now == before) continue;
        kbd_io.prev_state[i] = now;
        i32 sc = mac_device::m0110_scancode(kb.key_defs[i]);
        if (sc < 0) continue;
        if (kbd_io.count >= 32) continue;
        u8 byte = static_cast<u8>(now ? sc : (0x80 | sc));
        kbd_io.queue[kbd_io.tail] = byte;
        kbd_io.tail = (kbd_io.tail + 1) % 32;
        kbd_io.count++;
    }
}

// The compact Mac's sound circuit is a single 8-bit PWM/RC-filtered DAC. The Sound Manager
// writes an 8-bit unsigned waveform into the sound buffer in RAM; the byte-fetch-per-scanline for
// disk-motor-speed calibration IS the real sound sample: real hardware shares one circuit for
// both purposes. 370 scanlines/frame; the documented compact-Mac sample rate is ~22.25kHz.
bool core::initialize_audio(physical_io_device &pio)
{
    pio.init(HID_AUDIO_CHANNEL, true, true, false, true);
    JSM_AUDIO_CHANNEL &chan = pio.audio_channel;
    chan.sample_rate = 22200;
    chan.left = chan.right = 1;
    chan.num = 2;
    chan.low_pass_filter = 8000; // real hardware's RC filter rolls off well below the sample rate
    chan.mix_volume = 1.0f;
    audio_device = &pio;
    return true;
}

void core::audio_rings_ready()
{
    sound.ring = audio_device ? audio_device->audio_channel.ring : nullptr;
}

void core::step_eclock()
{
    io.eclock = (io.eclock + 1) % 10;
    if (io.eclock == 0) { // my RTC works off the e clock for some reason
        via.step();
        if (kind == powerbook100) adb.tick(1);
        rtc.cycle_counter++;
        if (rtc.cycle_counter >= 783360) {
            rtc.cycle_counter = 0;
            rtc.seconds++;
            via.regs.IFR |= 1;
        }
    }

    iwm.clock();
}

void core::step_bus()
{
    // Step everything in the mac by 2
    step_CPU();
    display.step2();
    step_eclock(); // e-clock devices like VIA, 1 clocks, but only fires once every 10
    clock.master_cycles += 2;
}

template<bool do_debug>
static u16 mac_speed_read16(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u32 *out_wait)
{
    auto *c = static_cast<core *>(ptr);
    *out_wait = 0;
    c->io.cpu.last_read_data = c->mainbus_read(addr, uds, lds, c->io.cpu.last_read_data, true);
    if constexpr (do_debug) {
        if (::dbg.do_debug && ::dbg.traces.m68000.mem && ((fc & 1) || ::dbg.traces.m68000.ifetch))
            dbg_printf(DBGC_READ "\nr.M68k(%llu)   %06x  v:%04x" DBGC_RST,
                       static_cast<unsigned long long>(c->clock.cpu_cycles), addr, c->io.cpu.last_read_data);
    }
    return c->io.cpu.last_read_data;
}

template<bool do_debug>
static void mac_speed_write16(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u16 data, u32 *out_wait)
{
    auto *c = static_cast<core *>(ptr);
    *out_wait = 0;
    c->mainbus_write(addr, uds, lds, data);
    if constexpr (do_debug) {
        if (::dbg.do_debug && ::dbg.traces.m68000.mem && (fc & 1))
            dbg_printf(DBGC_WRITE "\nw.M68k(%llu)   %06x  v:%04x" DBGC_RST,
                       static_cast<unsigned long long>(c->clock.cpu_cycles), addr, data);
    }
}

void core::set_m68k_speed_mode(bool on)
{
    if (on)
        cpu.set_speed_mode(this, &mac_speed_read16<false>, &mac_speed_read16<true>,
                                 &mac_speed_write16<false>, &mac_speed_write16<true>);
    else
        cpu.mode = M68x::exec_mode::cycle_stepped;
}

template<bool do_debug>
void core::run_speed_block(i64 cpu_budget)
{
    if (cpu_budget < 1) return;
    i64 ran = cpu.run_speed<do_debug>(cpu_budget);
    for (i64 i = 0; i < ran; i++) {
        display.step2();
        step_eclock();
    }
    clock.master_cycles += ran * 2;
}
template void core::run_speed_block<false>(i64);
template void core::run_speed_block<true>(i64);

u16 core::mainbus_read_iwm(u32 addr, u16 mask, u16 old, bool has_effect)
{
    uint16_t result = iwm.do_read(addr, mask, old, has_effect);
    return ((result << 8) | result) & mask;
}

void core::mainbus_write_iwm(u32 addr, u16 mask, u16 val)
{
        iwm.do_write(addr, mask, val);
}

u16 core::mainbus_read_scc(u32 addr, u16 mask, u16 old, bool has_effect)
{
    /*if ((addr >= scc_w_base) && (addr < (scc_w_base + 10))) {
        printf("\nRead to SCC write addr:%06x cyc:%lld", addr, clock.master_cycles);
        return old;
    }*/
    u32 oaddr = addr;
    if (addr >= scc_w_base) addr -= scc_w_base;
    else if (addr >= scc_r_base) addr -= scc_r_base;

    switch (addr) {
        case scc_aData:
            printf("\nSCC aData read, unsupported, cyc:%lld", clock.master_cycles);
            return scc.regs.aData << 8;
        case scc_aCtl:
            printf("\nSCC aCtl read, unsupported, cyc:%lld", clock.master_cycles);
            return scc.regs.a_ctl << 8;
        case scc_bData:
            printf("\nSCC bData read, unsupported, cyc:%lld", clock.master_cycles);
            return scc.regs.bData << 8;
        case scc_bCtl:
            printf("\nSCC bCtl read, unsupported, cyc:%lld", clock.master_cycles);
            return scc.regs.b_ctl << 8;
        default: break;
    }

    printf("\nUnhandled SCC read addr:%06x cyc:%lld", oaddr, clock.master_cycles);
    return 0xFFFF;
}

void core::mainbus_write_scc(u32 addr, u16 mask, u16 val)
{
    val >>= 8;
    /*if ((addr >= scc_r_base) && (addr < (scc_r_base + 10))) {
        printf("\nWrite to SCC read addr:%06x val:%02x cyc:%lld", addr, val, clock.master_cycles);
       return;
    }*/
    u32 oaddr = addr;
    if (addr >= scc_w_base) addr -= scc_w_base;
    else if (addr >= scc_r_base) addr -= scc_r_base;

    switch (addr) {
        case scc_aData:
            printf("\nSCC aData write, unsupported, val:%02x cyc:%lld", val, clock.master_cycles);
            scc.regs.aData = val;
            return;
        case scc_aCtl:
            printf("\nSCC aCtl write, unsupported, val:%02x cyc:%lld", val, clock.master_cycles);
            scc.regs.a_ctl = val;
            return;
        case scc_bData:
            printf("\nSCC bData write, unsupported, val:%02x cyc:%lld", val, clock.master_cycles);
            scc.regs.bData = val;
            return;
        case scc_bCtl:
            printf("\nSCC bCtl write, unsupported, val:%02x cyc:%lld", val, clock.master_cycles);
            scc.regs.b_ctl = val;
            return;
        default: break;
    }

    printf("\nUnhandled SCC write addr:%06x val:%04x cyc:%lld", oaddr, val & mask, clock.master_cycles);
}

void core::write_RAM(u32 addr, u16 mask, u16 val)
{
    RAM[(addr >> 1) & RAM_mask] = (RAM[(addr >> 1) & RAM_mask] & ~mask) | (val & mask);
}

u16 core::read_ROM(u32 addr, u16 mask, u16 old)
{
    return ROM[(addr >> 1) & ROM_mask] & mask;
}

u16 core::read_RAM(u32 addr, u16 mask, u16 old) const {
    return RAM[(addr >> 1) & RAM_mask];
}

void core::mainbus_write(u32 addr, u32 UDS, u32 LDS, u16 val)
{
    u16 mask = ulmask[(UDS << 1) | LDS];
    if (io.ROM_overlay) {
        if (addr < 0x100000) { // ROM
            return;
        }
        if ((addr >= 0x200000) && (addr < 0x300000)) { // ROM
            return;

        }
        if ((addr >= 0x400000) && (addr < 0x500000)) { // ROM
            return;
        }

        if ((addr >= 0x600000) && (addr < 0x800000)) {
            return write_RAM(addr - 0x600000, mask, val);
        }
    }
    else {
        if (addr < 0x400000) {
            return write_RAM(addr, mask, val);
        }
        if (addr < 0x500000) { // ROM
            return;
        }
        if ((addr >= 0x600000) && (addr < 0x800000)) {
            return write_RAM(addr - 0x600000, mask, val);
        }
    }

    if ((addr >= 0x900000) && (addr <= 0x9FFFFF)) {
        return mainbus_write_scc(addr, mask, val);
    }

    if ((addr >= 0xB00000) && (addr <= 0xBFFFFF)) {
        return mainbus_write_scc(addr, mask, val);
    }

    if ((addr >= 0xC00000) && (addr < 0xE00000)) {
        return mainbus_write_iwm(addr, mask, val);
    }

    if ((addr >= 0xE80000) && (addr < 0xF00000)) {
        return via.write(addr, mask, val);
    }

    if ((addr >= 0xF80000) && (addr < 0xF8FFFF))
        return;

    if ((addr >= 0x580000) && (addr < 0x600000)) return; // Plus SCSI
    printf("\nUnhandled mainbus write addr:%06x val:%04x sz:%d cyc:%lld", addr, val, UDS && LDS ? 2 : 1, clock.master_cycles);
}

u16 core::mainbus_read(u32 addr, u32 UDS, u32 LDS, u16 old, bool has_effect)
{
    u16 mask = ulmask[(UDS << 1) | LDS];

    // 0-10k, 20-30k = ROM
    // 40-50k = ROM
    if (io.ROM_overlay) {
        if (addr < 0x100000)
            return read_ROM(addr, mask, old);
        if ((addr >= 0x200000) && (addr < 0x300000))
            return read_ROM(addr - 0x200000, mask, old);
        if ((addr >= 0x400000) && (addr < 0x500000))
            return read_ROM(addr, mask, old);
        if ((addr >= 0x600000) && (addr < 0x800000))
            return read_RAM(addr - 0x600000, mask, old);
    }
    else {
        if (addr < 0x400000)
            return read_RAM(addr, mask, old);

        if (addr < 0x500000)
            return read_ROM(addr - 0x400000, mask, old);
        if ((addr >= 0x600000) && (addr < 0x800000))
            return read_RAM(addr - 0x600000, mask, old);
    }

    // Mac Plus SCSI, NCR 5380, at 0x580000. All-ones asserts every bus-status signal at once,
    // BSY/SEL/REQ ..., so the ROM's boot-time SCSI scan sees a permanently busy bus with a device
    // always responding and never finishes its probe. Zeroes = bus free, nothing attached, so the
    // scan times out per-ID and falls through to the floppy.
    if ((addr >= 0x580000) && (addr < 0x600000))
        return 0;

    if ((addr >= 0x900000) && (addr <= 0x9FFFFF)) {
        //if (mask == 0xFFFF) return 0xFFFF;
        return mainbus_read_scc(addr, mask, old, has_effect);
    }

    if ((addr >= 0xBF0000) && (addr <= 0xBFFFFF)) {
        return mainbus_read_scc(addr, mask, old, has_effect);
    }

    if ((addr >= 0xC00000) && (addr < 0xE00000))
        return mainbus_read_iwm(addr, mask, old, has_effect);

    if ((addr >= 0xE80000) && (addr < 0xF00000))
        return via.read(addr, mask, old, has_effect);

    if ((addr >= 0xF80000) && (addr < 0xF8FFFF)) // phase read
        return 0xFFFF;

    printf("\nUnhandled mainbus read addr:%06x cyc:%lld", addr, clock.master_cycles);
    return 0xFFFF;
}
}
