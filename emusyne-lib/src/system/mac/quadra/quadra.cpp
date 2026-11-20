#include <algorithm>
#include <cstdio>
#include <cstring>

#include "helpers/audio_ring.h"
#include "helpers/hardware_session.h"
#include "quadra_bus.h"
#include "quadra_timing.h"

jsm_system *quadra700_new(const system_config &config) {
    return new macquadra::core(config);
}

namespace macquadra {
namespace
{
bool attach_keyboard(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    auto *operations = static_cast<const APPLE_ADB::device_operations *>(endpoint.operations);
    if (!machine || !endpoint.object || !operations || machine->adb.keyboard_device) return false;
    machine->adb.keyboard_device = {
        .device = endpoint.object,
        .operations = operations,
    };
    operations->attach(endpoint.object);
    return true;
}

void detach_keyboard(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    if (!machine || machine->adb.keyboard_device.device != endpoint.object) return;
    if (machine->adb.listen_device == &machine->adb.keyboard_device) machine->adb.listen_device = nullptr;
    machine->adb.keyboard_device.operations->detach(endpoint.object);
    machine->adb.keyboard_device = {};
}

bool attach_mouse(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    auto *operations = static_cast<const APPLE_ADB::device_operations *>(endpoint.operations);
    if (!machine || !endpoint.object || !operations || machine->adb.mouse_device) return false;
    machine->adb.mouse_device = {
        .device = endpoint.object,
        .operations = operations,
    };
    operations->attach(endpoint.object);
    return true;
}

void detach_mouse(void *port_object, const attachment_endpoint_binding &endpoint) {
    auto *machine = static_cast<core *>(port_object);
    if (!machine || machine->adb.mouse_device.device != endpoint.object) return;
    if (machine->adb.listen_device == &machine->adb.mouse_device) machine->adb.listen_device = nullptr;
    machine->adb.mouse_device.operations->detach(endpoint.object);
    machine->adb.mouse_device = {};
}
}

attachment_port_binding bind_adb_port(void *device, catalog_id port_id) {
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

// The I/O devices hang off the slow IOB, not the CPU bus: a SWIM register access costs far
// more than a RAM cycle. ~1us per access, the Mac's slow-I/O access time: 25 cycles at 25MHz.
// The .Sony MFM reader allows 31 poll iterations, moveq #$1e,d0, for the next byte, and a
// byte-time is 16us at 500kbit/s MFM.

static constexpr u32 SWIM_WAIT_CYCLES = 25;
static inline u32 io_wait_cycles(u32 addr)
{
    // 0x50F1E000 = SWIM
    if ((addr & 0xFFF00000u) == 0x50F00000u && (addr & 0x000FE000u) == 0x0001E000u)
        return SWIM_WAIT_CYCLES;
    return 0;
}

static u16 speed_read16(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u32 *out_wait)
{
    *out_wait = io_wait_cycles(addr);
    return static_cast<core *>(ptr)->bus_read16(addr, fc, true, uds, lds);
}

static u16 speed_read16_debug(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u32 *out_wait)
{
    *out_wait = 0;
    return static_cast<core *>(ptr)->bus_read16(addr, fc, true, uds, lds);
}

static void speed_write16(void *ptr, u32 addr, u8, u8 uds, u8 lds, u16 data, u32 *out_wait)
{
    *out_wait = io_wait_cycles(addr);
    static_cast<core *>(ptr)->bus_write16(addr, data, uds, lds);
}

static void speed_write16_debug(void *ptr, u32 addr, u8, u8 uds, u8 lds, u16 data, u32 *out_wait)
{
    *out_wait = 0;
    static_cast<core *>(ptr)->bus_write16(addr, data, uds, lds);
}

core::core(const system_config &config) {
    snprintf(label, sizeof(label), "Macintosh Quadra 700");
    has.load_BIOS = true;
    has.max_loaded_files = 1;
    has.max_loaded_folders = 1;
    has.save_state = false;

    // The ADB transceiver drives VIA1's shift register.
    adb.via = &via1;
    adb.cycles_per_byte = MASTER_PER_ADB_BYTE;
    adb.cycles_per_doorbell = MASTER_PER_ADB_DOORBELL;
    adb.cycles_per_autopoll = MASTER_PER_ADB_AUTOPOLL;

    ram_resize_mb(static_cast<u32>(config.quadra_ram_mb));
    VRAM.resize(2 * 1024 * 1024);
    cpu.set_speed_mode(this, &speed_read16, &speed_read16_debug, &speed_write16, &speed_write16_debug);

    block_cycles = core_option_default(jsm::systems::QUADRA700, "quadra_block", 128);
    scheduler.max_block_size = block_cycles * cpu_divider;
    scheduler.run.func[0] = &run_block<false>;
    scheduler.run.func[1] = &run_block<true>;
    scheduler.run.ptr = this;
}

void core::load_BIOS(multi_file_set &mfs)
{
    BUF *b = &mfs.files[0].buf;
    const u8 *p = static_cast<const u8 *>(b->ptr);
    ROM.assign(p, p + b->size); // Quadra ROM is a raw 1MB image
}

void core::power_on()
{
    reset();
}

void core::reset()
{
    overlay = true;
    clock.timing.cycles_per_second = static_cast<u64>(MASTER_HZ / cpu_divider);
    iwm.reset();
    via1.reset();
    via2.reset();
    scc.reset();
    mouse_io = {};
    // The ROM's capability gate 0x40846ce6 reads XPRAM 0xF8 and, when it equals 'SCBI', branches
    // into a DIAGNOSTIC/service path instead of normal boot. A real cold machine has unseeded
    // XPRAM there.
    // The battery-backed RTC keeps real wall-clock time: seconds since the Mac epoch, 1904-01-01.
    // The ROM reads the clock during early init and a zero/invalid time diverts the boot.
    {
        const u32 mac_secs = static_cast<u32>(static_cast<u64>(time(nullptr)) + 2082844800ull);
        rtc.seconds[0] = static_cast<u8>(mac_secs & 0xFF);
        rtc.seconds[1] = static_cast<u8>((mac_secs >> 8) & 0xFF);
        rtc.seconds[2] = static_cast<u8>((mac_secs >> 16) & 0xFF);
        rtc.seconds[3] = static_cast<u8>((mac_secs >> 24) & 0xFF);
    }
    scsi.irq_out.ptr = this;
    scsi.irq_out.func = &core::scsi_irq_cb;
    scsi.reset();
    cpu.reset();
    cpu.in_group0 = cpu.in_group12 = cpu.halted = 0;
    scheduler.clear();
    jsm2.via_accum = 0;
    jsm2.tick_pulse = 0;
    schedule_root_events();
    // 68040 reset: initial SSP from vector 0, PC from vector 4, fetched through the overlay,
    // so from ROM.
}

// The SCC's IRQ line feeds IPL4. The port map: +0/+2 ctrl B/A, +4/+6 data.
void core::scc_ctrl_write(u32 chan, u8 val) { const u8 p = scc.ptr; scc.ctrl_write(chan & 1, val); field_interrupts();  }
u8 core::scc_ctrl_read(u32 chan) { const u8 p = scc.ptr; const u8 v = scc.ctrl_read(chan & 1); field_interrupts();  return v; }
u8 core::scc_data_read(u32 chan) { const u8 v = scc.data_read(chan & 1); field_interrupts();  return v; }
void core::scc_data_write(u32 chan, u8 val) { scc.data_write(chan & 1, val); field_interrupts();  }

u32 core::finish_frame()
{
    scheduler.only_add_abs_w_tag(static_cast<i64>(jsm2.mclock) + MASTER_PER_FRAME, 0, this,
                                 &ev_frame, nullptr, 1);
    if (::dbg.do_debug) scheduler.run_til_tag<true>(1);
    else scheduler.run_til_tag<false>(1);
    jsm2.master_frame++;

    return 0;
}

u32 core::finish_scanline()
{
    return 0;
}

void core::nubus_slot_interrupt(u8 slot, bool asserted)
{
    const u8 mask = static_cast<u8>(1u << (slot - 9));
    if (asserted) nubus_irq_state &= static_cast<u8>(~mask);
    else nubus_irq_state |= mask;
    via2.pins.FLAG = (nubus_irq_state == 0xFF) ? 1 : 0;
}

// The SCSI chip's IRQ reaches the CPU through VIA2 CB2; the driver reads VIA2 to find out
// who interrupted.
void core::scsi_irq_cb(void *ptr, u8 level)
{
    auto *self = static_cast<core *>(ptr);
    self->via2.pins.CB2 = level ? 0 : 1; // active low
    self->field_interrupts();
}

void core::field_interrupts()
{
    const u32 ipl = scc.irq() ? 4u : via2.pins.IRQ ? 2u : (via1.pins.IRQ ? 1u : 0u);

    cpu.set_interrupt_level(ipl);
}

template<bool do_debug>
void core::run_block(void *ptr, u64 num_cycles, u64 clock_, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    const u64 div = static_cast<u64>(th->cpu_divider);
    const u64 end = th->jsm2.mclock + num_cycles;
    const i64 budget = static_cast<i64>(end / div) - static_cast<i64>(th->jsm2.cycles);
    i64 done = 0;
    if (budget > 0 && !th->cpu.halted) {
        done = th->cpu.run_speed<do_debug>(budget);
        th->jsm2.cycles += static_cast<u64>(done);
    }
    if (th->cpu.halted) th->jsm2.cycles = end / div;
    th->jsm2.mclock = end;
    th->devices_catchup(done, static_cast<i64>(num_cycles));
}

void core::devices_catchup(i64 done, i64 mdone)
{
    clock.master_cycles = jsm2.cycles;
    jsm2.via_accum += mdone;
    while (jsm2.via_accum >= MASTER_PER_VIA) {
        jsm2.via_accum -= MASTER_PER_VIA;
        if (jsm2.tick_pulse) { via1.pins.FLAG = 1; jsm2.tick_pulse--; }
        else via1.pins.FLAG = 0;
        via1.cycle();
        via2.cycle();
    }
    adb.tick(mdone);
    scsi.tick(done);
    field_interrupts();
}

void core::ev_sample(void *ptr, u64 key, u64 clock_, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    th->easc_drain_one();
    i64 next = th->evt.next_sample_tc + MASTER_PER_SAMPLE;
    th->evt.sample_frac += MASTER_HZ % EASC_SAMPLE_HZ;
    if (th->evt.sample_frac >= EASC_SAMPLE_HZ) { th->evt.sample_frac -= EASC_SAMPLE_HZ; next++; }
    th->evt.next_sample_tc = next;
    th->scheduler.only_add_abs(next, 0, th, &ev_sample, nullptr);
}

// 60.15Hz VIA1 CA1 heartbeat
void core::ev_tick(void *ptr, u64 key, u64 clock_, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    th->jsm2.tick_pulse = 2;
    i64 next = th->evt.next_tick_tc + MASTER_PER_TICK;
    th->evt.tick_frac += (MASTER_HZ * 1000) % TICK_MILLI_HZ;
    if (th->evt.tick_frac >= TICK_MILLI_HZ) { th->evt.tick_frac -= TICK_MILLI_HZ; next++; }
    th->evt.next_tick_tc = next;
    th->scheduler.only_add_abs(next, 0, th, &ev_tick, nullptr);
}

// DAFB Swatch scanline. HPIX is the line length in DOT clocks.
void core::ev_line(void *ptr, u64 key, u64 clock_, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    const i64 hpix = static_cast<i64>(th->dafb.hparams[9]);
    i64 per = hpix ? (hpix * MASTER_HZ) / DOT_HZ : 0;
    i64 next;
    if (per > 8) {
        th->dafb_line_tick();
        th->evt.line_frac += (hpix * MASTER_HZ) % DOT_HZ;
        if (th->evt.line_frac >= DOT_HZ) { th->evt.line_frac -= DOT_HZ; per++; }
        next = th->evt.next_line_tc + per;
    } else {
        next = th->evt.next_line_tc + MASTER_HZ / 10000;
    }
    th->evt.next_line_tc = next;
    th->scheduler.only_add_abs(next, 0, th, &ev_line, nullptr);
}

void core::ev_frame(void *ptr, u64 key, u64 clock_, u32 jitter)
{
}

void core::schedule_root_events()
{
    const i64 now = static_cast<i64>(jsm2.mclock);
    evt.next_sample_tc = now + MASTER_PER_SAMPLE;
    evt.next_tick_tc = now + MASTER_PER_TICK;
    evt.next_line_tc = now + MASTER_HZ / 10000;
    evt.sample_frac = evt.tick_frac = evt.line_frac = 0;
    scheduler.only_add_abs(evt.next_sample_tc, 0, this, &ev_sample, nullptr);
    scheduler.only_add_abs(evt.next_tick_tc, 0, this, &ev_tick, nullptr);
    scheduler.only_add_abs(evt.next_line_tc, 0, this, &ev_line, nullptr);
}

u32 core::step_master(u32 howmany)
{
    scheduler.run_for_cycles(static_cast<u64>(howmany) * static_cast<u64>(cpu_divider));
    return 0;
}

void core::describe_io()
{
    if (jsm2.described_inputs) return;
    jsm2.described_inputs = true;
    initialize_chassis(pios.chassis);
    initialize_hard_disk(pios.hard_disk);
    initialize_optical_drive(pios.optical_drive);
    initialize_floppy_drive(pios.floppy);
    initialize_display(pios.display);
    initialize_audio(pios.audio);
    initialize_pram(pios.pram);
}

bool core::initialize_pram(physical_io_device &pio)
{
    pio.init(HID_NVRAM, true, true, false, false);
    snprintf(pio.nvram.label, sizeof(pio.nvram.label), "pram");
    pio.nvram.store.requested_size = 0x100;
    pio.nvram.store.fill_value = 0;
    pio.nvram.store.persistent = true;
    pram_store = &pio.nvram.store;
    return true;
}

void core::persistent_stores_bound()
{
    if (pram_store && pram_store->ready_to_use && pram_store->actual_size >= sizeof(rtc.pram))
        memcpy(rtc.pram, pram_store->data, sizeof(rtc.pram));
}

void core::pram_write_through(u32 i, u8 v)
{
    if (pram_store && pram_store->ready_to_use && i < pram_store->actual_size) {
        static_cast<u8 *>(pram_store->data)[i] = v;
        pram_store->dirty = true;
    }
}

void core::get_framevars(framevars &out)
{
    out.master_frame = jsm2.master_frame;
    out.master_cycle = jsm2.cycles;
}

void core::option_changed(const char *key, i32 value)
{
    if (strcmp(key, "quadra_clock") == 0) {
        cpu_divider = value ? CPU_DIV_40MHZ : CPU_DIV_25MHZ;
        clock.timing.cycles_per_second = static_cast<u64>(MASTER_HZ / cpu_divider);
        scheduler.max_block_size = block_cycles * cpu_divider;
        jsm2.cycles = jsm2.mclock / static_cast<u64>(cpu_divider);
    }
    if (strcmp(key, "quadra_block") == 0 && value >= 1 && value <= 65536) {
        block_cycles = value;
        scheduler.max_block_size = block_cycles * cpu_divider;
    }
    // The ROM sizes RAM once at startup.
    if (strcmp(key, "quadra_ram") == 0 && value >= 1 && value <= 256)
        ram_resize_mb(static_cast<u32>(value));
}

// RAM sizes need not be powers of two: 20M = 4M soldered + 16M of SIMMs. Past the machine's
// actual RAM is open bus.
void core::ram_resize_mb(u32 mb)
{
    ram_limit = mb << 20;
    size_t alloc = 1;
    while (alloc < ram_limit) alloc <<= 1;
    RAM.assign(alloc, 0);
}
} // namespace macquadra
