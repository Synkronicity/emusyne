#include "system/tg16/tg16_bus.h"
#include "system/tg16/tg16_serialize.h"
#include "component/cpu/huc6280/huc6280_disassembler.h"
#include "helpers/serialize/serialize.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <vector>

namespace {
unsigned checks = 0;
#define CHECK(expr) do { ++checks; if (!(expr)) { \
    std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr); std::exit(1); } } while (0)

void scheduler_state_tests()
{
    // One registered callback, two independently cancellable invocations. The
    // destination lives at different host addresses and has different old IDs.
    struct owner {
        u64 clock{}, first{}, second{}, idle{};
        bool first_live{}, second_live{};
        scheduler_t scheduler{&clock};
        static void callback(void *, u64, u64, u32) {}
        owner() {
            scheduler.register_callback(this, &callback, &callback, &first_live);
            // The same callback can use more than one live flag.
            scheduler.register_callback(this, &callback, &callback, &second_live);
            scheduler.register_cancellation_pointer(&first);
            scheduler.register_cancellation_pointer(&second);
            scheduler.register_cancellation_pointer(&idle);
        }
        ~owner() { scheduler.clear(); }
        void queue() {
            first = scheduler.only_add_abs(100, 1, this, &callback, &first_live);
            second = scheduler.only_add_abs(200, 2, this, &callback, &second_live);
        }
    } from, to;
    from.queue();
    serialized_state state;
    state.new_section("scheduler", 0, 1);
    from.scheduler.serialize(state);
    to.scheduler.id_counter = 900;
    to.queue(); to.idle = 12345;
    state.iter.offset = 0;
    CHECK(to.scheduler.deserialize(state));
    CHECK(to.first == from.first && to.second == from.second && to.idle == 0);
    CHECK(to.first_live && to.second_live && to.scheduler.next_event_tc == 100);
    CHECK(to.scheduler.id_counter == from.scheduler.id_counter);
    to.scheduler.delete_if_exist(to.first);
    CHECK(!to.first_live && to.second_live && to.scheduler.first_event->key == 2);
    to.scheduler.delete_if_exist(to.second);
    CHECK(!to.second_live && !to.scheduler.first_event && to.scheduler.next_event_tc == -1);
    // Repeated registration is harmless; a missing declaration is rejected.
    to.scheduler.register_cancellation_pointer(&to.first);
    CHECK(to.scheduler.reg_cancellations.size() == 3);
    to.scheduler.reg_cancellations.pop_back();
    state.iter.offset = 0;
    CHECK(!to.scheduler.deserialize(state));
    CHECK(!to.scheduler.first_event);
    to.scheduler.register_cancellation_pointer(&to.idle);
    state.buf.pop_back();
    state.iter.offset = 0;
    CHECK(!to.scheduler.deserialize(state));
}

void psg_tests()
{
    HUC6280::PSG::core psg;
    psg.cycle(); // Disabled LFO must not evaluate a negative shift.
    for (u8 select : {6, 7}) {
        psg.write(0, select);
        for (u8 reg = 2; reg <= 7; ++reg) psg.write(reg, 0xFF);
        psg.write(1, 0xA7);
        psg.write(8, 0x52);
        psg.write(9, 0);
        CHECK(psg.LMAL == 10 && psg.RMAL == 7 && psg.LFO.FREQ == 0x52);
        psg.write(0, 0);
        CHECK(psg.channels[0].FREQ.u == 0 && psg.channels[5].ON == 0);
    }
    for (u32 channel : {4u, 5u}) {
        auto &ch = psg.channels[channel];
        psg.write(0, channel);
        psg.write(2, 0xFF); psg.write(3, 15);
        psg.write(4, 0x9F); psg.write(5, 0xFF); psg.write(7, 0x9F);
        ch.counter = 4095;
        ch.NOISE.state = 1; ch.NOISE.COUNTER = 0;
        const auto before = ch.NOISE.state;
        ch.tick();
        CHECK(ch.NOISE.state != before);
        CHECK(ch.output == 31); // Noise output must not wait for the waveform counter.
        for (u32 n = 0; n < 64; ++n) ch.tick();
        CHECK(ch.output == ch.NOISE.output);
    }
    for (u8 mode = 0; mode < 4; ++mode) {
        psg.write(9, mode);
        psg.channels[0].counter = 0;
        psg.channels[1].output = -1; // Even a negative modulation value is defined C++.
        psg.cycle();
    }
}

void cartridge_tests()
{
    TG16::CART cart;
    physical_io_device pio;
    pio.init(HID_CART_PORT, true, true, true, true);
    CHECK(cart.read(0xFFFFF, 0x5A) == 0x5A);
    for (u32 size : {1u, 0x10000u, 0x20000u, 0x30001u, 0x60000u, 0x80000u, 0xC0000u, 0x100000u}) {
        std::vector<u8> rom(size);
        for (u32 i = 0; i < size; ++i) rom[i] = (i >> 17) * 29 + i * 7 + (i >> 8);
        cart.load_ROM_from_RAM(rom.data(), rom.size(), pio);
        const std::array<u32, 8> map = size == 0x60000 ? std::array<u32, 8>{0,1,0,1,2,2,2,2} :
            size == 0x80000 ? std::array<u32, 8>{0,1,2,3,2,3,2,3} :
            size == 0xC0000 ? std::array<u32, 8>{0,1,2,3,4,5,4,5} : std::array<u32, 8>{0,1,2,3,4,5,6,7};
        for (u32 bank = 0; bank < 8; ++bank)
            for (u32 inner : {0u, 1u, 0xFFFFu, 0x10000u, 0x1FFFFu})
                CHECK(cart.read(bank * 0x20000 + inner, 0) == rom[(map[bank] * 0x20000 + inner) % size]);
    }
    cart.load_ROM_from_RAM(nullptr, 0, pio);
    CHECK(cart.read(0, 0xAD) == 0xAD);
    CHECK(cart.read_SRAM(0) == 0xFF);
    cart.write_SRAM(0, 0xAB); // Unallocated persistent media is safe.
}

void timer_tests()
{
    u64 clock = 100;
    scheduler_t scheduler(&clock);
    HUC6280::core cpu(&scheduler, 21477272);
    cpu.register_scheduler_callbacks();
    cpu.reset();
    CHECK(cpu.timer.sch_interval == 3072 && !scheduler.first_event);
    cpu.internal_write(0x1FEC00, 0);
    cpu.internal_write(0x1FEC01, 1);
    CHECK(scheduler.first_event->timecode == 3172);
    clock = 500;
    const auto id = cpu.timer.sch_id;
    cpu.internal_write(0x1FEC01, 1);
    CHECK(cpu.timer.sch_id == id); // Already running: no prescaler restart.
    cpu.internal_write(0x1FEC01, 0);
    CHECK(!cpu.timer.still_sch && !scheduler.first_event);
    clock = 1000;
    cpu.internal_write(0x1FEC01, 1);
    CHECK(scheduler.first_event->timecode == 4072);
    scheduler.run_for_cycles<false, scheduler_execution::event_only>(3072);
    CHECK(clock == 4072 && cpu.regs.IRQR.TIQ && cpu.timer.inreload);
    CHECK(cpu.timer.counter == 0xFF && scheduler.first_event->timecode == 4073);
    cpu.regs.IRQD.u = 7; cpu.regs.P.I = 0;
    cpu.poll_IRQs(); cpu.regs.TCU = 0; cpu.pins.D = 0xEA;
    cpu.cycle<false>();
    CHECK(cpu.regs.IR == 0x103 && cpu.regs.IRQR.TIQ); // Entry is not acknowledgement.
    scheduler.run_for_cycles<false, scheduler_execution::event_only>(1);
    CHECK(cpu.timer.counter == 0 && !cpu.timer.inreload);
    CHECK(scheduler.first_event->timecode == 7144);
    cpu.internal_write(0x1FEC01, 0);
    CHECK(cpu.regs.IRQR.TIQ && !scheduler.first_event);
    cpu.internal_write(0x1FF403, 0);
    CHECK(!cpu.regs.IRQR.TIQ);
}

struct machine {
    std::unique_ptr<debugger_interface> debugger = std::make_unique<debugger_interface>();
    std::unique_ptr<TG16::core> sys;
    explicit machine(jsm::systems kind = jsm::TURBOGRAFX16) : sys(std::make_unique<TG16::core>(kind))
    {
        sys->describe_io();
        sys->setup_debugger_interface(*debugger);
        sys->set_audio_ring(nullptr);
        sys->audio_rings_ready();
        std::array<u8, 8192> rom{};
        rom.fill(0xEA);
        rom[0] = 0xE8; // INX; JMP $E000
        rom[1] = 0x4C; rom[2] = 0; rom[3] = 0xE0;
        for (u32 vector = 0x1FF6; vector < rom.size(); vector += 2) {
            rom[vector] = 0; rom[vector + 1] = 0xE0;
        }
        if (sys->is_cd) {
            std::memcpy(sys->BIOS, rom.data(), rom.size());
            sys->bios_size = rom.size();
        } else sys->cart.load_ROM_from_RAM(rom.data(), rom.size(), sys->pios.cartridge);
        sys->reset();
    }
    ~machine() { sys->scheduler.clear(); }
};

void peek_and_trace_tests()
{
    machine m(jsm::TURBOGRAFX16_ARCADE_CD);
    auto &s = *m.sys;
    CHECK(s.cpu.trace.strct.ptr == &s);
    CHECK(s.cpu.internal_read(0x1FF000, false) == 0x3F);
    s.is_cd = false;
    CHECK(s.cpu.internal_read(0x1FF000, false) == 0xBF);
    s.is_cd = true;
    s.vdc0.regs.IE = 2; s.vdc0.io.STATUS.OR = 1; s.vdc0.update_irqs();
    CHECK(s.cpu.regs.IRQR.IRQ1);
    CHECK(s.bus_read(0x1FE000, 0, false) & 2);
    CHECK(s.vdc0.io.STATUS.OR && s.cpu.regs.IRQR.IRQ1);
    CHECK(s.bus_read(0x1FE000, 0, true) & 2);
    CHECK(!s.vdc0.io.STATUS.OR && !s.cpu.regs.IRQR.IRQ1);
    s.vdc0.io.ADDR = 2; s.vdc0.io.VRR.u = 0x1234;
    s.vdc0.io.MARR.u = 9; s.vdc0.regs.vram_inc = 1; s.vdc0.VRAM[9] = 0xABCD;
    CHECK(s.bus_read(0x1FE003, 0, false) == 0x12);
    CHECK(s.vdc0.io.MARR.u == 9 && s.vdc0.io.VRR.u == 0x1234);
    CHECK(s.bus_read(0x1FE003, 0, true) == 0x12);
    CHECK(s.vdc0.io.MARR.u == 10 && s.vdc0.io.VRR.u == 0xABCD);
    s.vce.io.CTA.u = 511; s.vce.CRAM[511] = 0x1AB;
    CHECK(s.bus_read(0x1FE405, 0, false) == 0xFF && s.vce.io.CTA.u == 511);
    CHECK(s.bus_read(0x1FE405, 0, true) == 0xFF && s.vce.io.CTA.u == 0);
    auto &cd = s.cdrom;
    cd.scsi.phase = TG16::CDROM::core::DATA_IN; cd.scsi.REQ = true;
    cd.scsi.buf[0] = 0xA5; cd.scsi.buf_len = 1;
    CHECK(s.cpu.internal_read(0x1FF808, false) == 0xA5);
    CHECK(cd.scsi.buf_pos == 0 && cd.scsi.REQ && !cd.exec_slot.active);
    CHECK(s.cpu.internal_read(0x1FF808, true) == 0xA5);
    CHECK(cd.scsi.buf_pos == 1 && !cd.scsi.REQ && cd.exec_slot.active);
    cd.scsi.phase = TG16::CDROM::core::STATUS; cd.scsi.REQ = true; cd.scsi.status_byte = 2;
    CHECK(s.bus_read(0x1FF801, 0, false) == 2 && cd.scsi.REQ);
    CHECK(s.bus_read(0x1FF801, 0, true) == 2 && !cd.scsi.REQ);
    cd.adpcm.read_buffer = 0x69;
    CHECK(s.bus_read(0x1FF80A, 0, false) == 0x69 && !cd.adpcm.read_pending);
    CHECK(s.bus_read(0x1FF80A, 0, true) == 0x69 && cd.adpcm.read_pending);
    const auto adpcm_id = cd.adpcm_read_slot.id;
    CHECK(s.bus_read(0x1FF80C, 0, false) & 0x80);
    CHECK(cd.adpcm_read_slot.id == adpcm_id);
    s.clock.master_cycles = cd.adpcm.read_done_clock;
    cd.adpcm.ram[cd.adpcm.read_addr] = 0x27;
    cd.adpcm.length = 0; cd.adpcm.playing = true; cd.adpcm.control = 0x40;
    CHECK(s.bus_read(0x1FF80A, 0, false) == 0x27);
    const u8 due_status = s.bus_read(0x1FF80C, 0, false);
    CHECK(due_status == 1 && cd.adpcm.read_pending && cd.adpcm.playing && !cd.adpcm.end_reached);
    CHECK(s.bus_read(0x1FF80C, 0, true) == due_status);
    CHECK(!cd.adpcm.read_pending && !cd.adpcm.playing && cd.adpcm.end_reached);
    s.is_sgx = true;
    s.vdc1.io.STATUS.OR = 1;
    CHECK(s.bus_read(0x1FE010, 0, false) & 2);
    CHECK(s.vdc1.io.STATUS.OR);
    s.is_sgx = false;

    // Each byte is translated separately, including instruction operands crossing MPRs and $FFFF.
    s.cpu.regs.MPR[0] = 0x1F0000; s.cpu.regs.MPR[1] = 0x1F2000;
    s.cpu.regs.MPR[7] = 0x1F0000;
    s.RAM[0x1FFF] = 0xA9; s.RAM[0] = 0x42;
    jsm_string text(100);
    u32 pc = 0x1FFF;
    HUC6280::disassemble(s.cpu, pc, s.cpu.trace.strct, text);
    CHECK(pc == 0x2001 && std::strstr(text.ptr, "#$42"));
    pc = 0xFFFF; text.quickempty();
    HUC6280::disassemble(s.cpu, pc, s.cpu.trace.strct, text);
    CHECK(pc == 1 && std::strstr(text.ptr, "#$42"));
    s.RAM[0] = 0x80; s.RAM[1] = 0xFE;
    pc = 0; text.quickempty();
    HUC6280::disassemble(s.cpu, pc, s.cpu.trace.strct, text);
    CHECK(pc == 2 && std::strstr(text.ptr, "$f8:0000"));
    for (u8 op : {0x01, 0x11, 0x12}) {
        s.RAM[0] = op; s.RAM[1] = 0xFF;
        pc = 0; text.quickempty();
        HUC6280::disassemble(s.cpu, pc, s.cpu.trace.strct, text);
        CHECK(pc == 2 && std::strstr(text.ptr, "$f9:ff"));
    }
}

void backup_ram_and_arcade_tests()
{
    machine m(jsm::TURBOGRAFX16_ARCADE_CD);
    auto &s = *m.sys;
    auto &store = *s.bram_store;
    store.data = std::malloc(TG16::BRAM_SIZE);
    std::memset(store.data, 0xAD, TG16::BRAM_SIZE);
    store.ready_to_use = true; store.dirty = false;
    CHECK(s.bus_read(TG16::BRAM_BASE, 0, false) == 0xFF);
    s.bus_write<false>(TG16::BRAM_BASE, 0x42);
    CHECK(static_cast<u8 *>(store.data)[0] == 0xAD && !store.dirty);
    s.bus_write<false>(0x1FF807, 0x80);
    CHECK(s.bus_read(0x1FF807, 0, false) == 0x80);
    CHECK(s.bus_read(TG16::BRAM_BASE, 0, true) == 0xAD && !store.dirty);
    CHECK(s.bus_read(TG16::BRAM_BASE + 0x800, 0, true) == 0xFF);
    s.bus_write<false>(0x1FF807, 0); // Writing zero does not close the latch.
    s.bus_write<false>(TG16::BRAM_BASE + 1, 0x42);
    CHECK(static_cast<u8 *>(store.data)[0] == 0xAD && static_cast<u8 *>(store.data)[1] == 0x42 && store.dirty);
    s.bus_read(0x1FF803, 0, false);
    CHECK(s.cdrom.bram_unlocked);
    s.bus_read(0x1FF803, 0, true);
    CHECK(!s.cdrom.bram_unlocked);

    CHECK(s.bus_read(0x1FFAFF, 0, false) == 0x51);
    CHECK(s.bus_read(0x1FFAFE, 0, false) == 0x10);
    CHECK(s.bus_read(0x1FF8C1, 0, false) == 0xAA); // CD ID not swallowed by Arcade Card.
    for (u32 p = 0; p < 4; ++p) {
        const u32 reg = 0x1FFA00 + p * 16;
        s.bus_write<false>(reg + 2, p * 4);
        s.bus_write<false>(reg + 7, 1); s.bus_write<false>(reg + 8, 1); // Full 16-bit increment.
        s.bus_write<false>(reg + 9, 0x11);
        s.bus_write<false>(reg, 0x80 + p);
        CHECK(s.arcade.ports[p].base == p * 4 + 0x101);
        s.bus_write<false>(reg + 9, 0);
        s.bus_write<false>(reg + 2, p * 4); s.bus_write<false>(reg + 3, 0);
        CHECK(s.bus_read(0x80000 + p * 0x2000 + 0x1FFF, 0, false) == 0x80 + p);
        CHECK(s.bus_read(reg + 1, 0, false) == 0x80 + p);
        CHECK(s.bus_read(reg + 0x40, 0, false) == 0x80 + p);
    }
    auto &ac = s.arcade;
    ac.reset();
    ac.write(2, 0xFE); ac.write(3, 0xFF); ac.write(4, 0xFF);
    ac.write(7, 3); ac.write(9, 0x11);
    ac.read(0, false); CHECK(ac.ports[0].base == 0xFFFFFE);
    ac.write(0, 0x37); CHECK(ac.ports[0].base == 1 && ac.ram[0x1FFFFE] == 0x37);
    ac.write(5, 0xFF); ac.write(6, 0xFF); ac.write(9, 1);
    ac.read(0); CHECK(ac.ports[0].offset == 2);
    ac.reset();
    ac.write(4, 1); ac.write(5, 0xFF); ac.write(6, 0xFF); ac.write(9, 0x0A);
    ac.write(0, 0x62); CHECK(ac.ram[0xFFFF] == 0x62);
    // Low/high/manual offset triggers, including explicit 64 KiB borrow.
    ac.write(9, 0x20); ac.write(5, 1); CHECK(ac.ports[0].base == 0x1FF01);
    ac.write(9, 0x40); ac.write(6, 0); CHECK(ac.ports[0].base == 0x1FF02);
    ac.write(9, 0x68); ac.write(10, 0); CHECK(ac.ports[0].base == 0xFF03);
    ac.write(0xE0, 1); ac.write(0xE3, 0x80);
    ac.write(0xE5, 1); CHECK(ac.shift_value == 3);
    ac.write(0xE5, 15); CHECK(ac.shift_value == 0x80000001);
    ac.write(0xE4, 8); CHECK(ac.shift_value == 0x00800000);
    ac.write(0xE4, 0); CHECK(ac.shift_value == 0x00800000);
    store.dirty = false; // Synthetic persistent media has no host writer.
    s.is_arcade_card = false;
    CHECK(s.bus_read(0x1FFAFF, 0xAC, false) == 0xAC);
}

void sprite_tests()
{
    u64 clock = 0;
    scheduler_t scheduler(&clock);
    for (auto [narrow, wide, overflow] : {std::array<int, 3>{16, 0, 0}, {17, 0, 1},
                                       {0, 8, 0}, {0, 9, 1}, {15, 1, 1}, {14, 1, 0}}) {
        HUC6270::chip vdc(&scheduler);
        vdc.irq.update_func = [](void *, bool) {};
        for (u32 n = 0; n < 64; ++n) vdc.SAT[n * 4] = 1023;
        for (int n = 0; n < narrow + wide; ++n) {
            vdc.SAT[n * 4] = 64;
            vdc.SAT[n * 4 + 1] = 32;
            vdc.SAT[n * 4 + 3] = n >= narrow ? 0x100 : 0;
        }
        vdc.timing.v.state = HUC6270::S_display;
        vdc.timing.v.counter = 100;
        vdc.sprites.y_compare = 63;
        vdc.hsync(true);
        CHECK(vdc.sprites.num_tiles_on_line == 16);
        CHECK(vdc.io.STATUS.OR == overflow);
    }
}

void state_tests(jsm::systems kind)
{
    machine m(kind);
    auto &s = *m.sys;
    s.scheduler.run_for_cycles<false, scheduler_execution::event_only>(700);
    s.cpu.internal_write(0x1FEC00, 0);
    s.cpu.internal_write(0x1FEC01, 1);
    s.scheduler.run_for_cycles<false, scheduler_execution::event_only>(3072);
    CHECK(s.cpu.timer.inreload && s.cpu.regs.IRQR.TIQ);
    s.vce.write<false>(0, 1); // Pixel divisor change pending until next scanline.
    s.cpu.psg.write(0, 0); s.cpu.psg.write(4, 0xDF); s.cpu.psg.write(6, 20);
    CHECK(s.cpu.psg.updates);
    for (auto *vdc : {&s.vdc0, &s.vdc1}) {
        vdc->regs.line_setup_done = 1;
        if (vdc == &s.vdc0 || s.is_sgx) {
            vdc->write<false>(0, 0x0F); vdc->write<false>(2, 3); // DMA completion IRQs.
        }
        vdc->regs.vram_satb_pending = 1;
        s.scheduler.only_add_abs(s.clock.master_cycles + 20, 0, vdc, &HUC6270::chip::vram_vram_end, nullptr);
        s.scheduler.only_add_abs(s.clock.master_cycles + 30, 0, vdc, &HUC6270::chip::vram_satb_end, nullptr);
    }
    if (s.is_cd) {
        s.cdrom.scsi.phase = TG16::CDROM::core::COMMAND;
        s.cdrom.schedule_ack(50);
        s.cdrom.adpcm.ram[0] = 0x93;
        s.bus_read(0x1FF80A, 0, true);
    }
    if (s.is_arcade_card) {
        s.arcade.write(2, 4); s.arcade.write(0, 0x71); s.arcade.write(0xE0, 9);
    }
    serialized_state saved, expected, actual;
    s.save_state(saved);
    const auto draw_buffer = s.vce.display->active_draw_buffer;
    const auto saved_line = s.vce.regs.y;
    s.scheduler.run_for_cycles<false, scheduler_execution::event_only>(4000);
    s.save_state(expected);
    // Move every pointer/event handle to another timeline, then restore into it.
    s.scheduler.run_for_cycles<false, scheduler_execution::event_only>(HUC6260::CYCLE_PER_LINE * 263);
    deserialize_ret ret;
    s.load_state(saved, ret);
    if (!ret.success) std::fprintf(stderr, "load: %s\n", ret.reason);
    CHECK(ret.success);
    CHECK(s.cpu.timer.inreload && s.cpu.timer.still_sch);
    CHECK(s.cpu.psg.updates && s.vdc0.regs.line_setup_done);
    CHECK(s.vce.regs.next_clock_div == 3);
    CHECK(s.vce.display->active_draw_buffer == draw_buffer);
    CHECK(s.vce.cur_line == static_cast<u16 *>(s.vce.display->output[draw_buffer]) + saved_line * HUC6260::CYCLE_PER_LINE);
    s.scheduler.run_for_cycles<false, scheduler_execution::event_only>(4000);
    s.save_state(actual);
    CHECK(actual.buf == expected.buf);
    CHECK(s.vdc0.io.STATUS.DS && s.vdc0.io.STATUS.DV && s.cpu.regs.IRQR.IRQ1);
    {
        machine other(kind);
        other.sys->load_state(saved, ret); CHECK(ret.success);
        other.sys->scheduler.run_for_cycles<false, scheduler_execution::event_only>(4000);
        other.sys->save_state(actual);
        CHECK(actual.buf == expected.buf);
    }
    s.load_state(saved, ret); CHECK(ret.success);
    const auto timer_id = s.cpu.timer.sch_id;
    s.cpu.internal_write(0x1FEC01, 0);
    for (auto *e = s.scheduler.first_event; e; e = e->next) CHECK(e->id != timer_id);
    if (s.is_cd) {
        const auto ack_id = s.cdrom.ack_slot.id;
        s.cdrom.schedule_ack(100);
        for (auto *e = s.scheduler.first_event; e; e = e->next) CHECK(e->id != ack_id);
    }
    serialized_state zero_frame;
    std::memset(s.vce.display->output[0], 0, s.vce.display->output_size[0]);
    std::memset(s.vce.display->output[1], 0, s.vce.display->output_size[1]);
    s.save_state(zero_frame);
    const auto &vce_section = *std::find_if(zero_frame.sections.begin(), zero_frame.sections.end(),
        [](const auto &section) { return section.kind == TG16SS_vce; });
    const auto rle_bytes = [](size_t bytes) { return 4 + ((bytes / 2 + 65534) / 65535) * 4; };
    const size_t first_rle = vce_section.offset + vce_section.sz -
        rle_bytes(s.vce.display->output_size[0]) - rle_bytes(s.vce.display->output_size[1]);
    u16 zero_run = 0;
    std::memcpy(zero_frame.buf.data() + first_rle + sizeof(u32), &zero_run, sizeof(zero_run));
    s.load_state(zero_frame, ret); CHECK(!ret.success);
    s.load_state(saved, ret); CHECK(ret.success);
    saved.version = 999;
    s.load_state(saved, ret); CHECK(!ret.success);
    saved.version = s.save_state_version();
    auto &sec = saved.sections.back();
    u32 bad_index = 0xFFFFFFFF;
    std::memcpy(saved.buf.data() + sec.offset + sizeof(u32), &bad_index, sizeof(bad_index));
    s.load_state(saved, ret); CHECK(!ret.success);
}
}

int main()
{
    dbg.do_break = false;
    scheduler_state_tests(); psg_tests(); cartridge_tests(); timer_tests(); peek_and_trace_tests();
    backup_ram_and_arcade_tests(); sprite_tests();
    for (auto kind : {jsm::TURBOGRAFX16, jsm::SUPERGRAFX, jsm::TURBOGRAFX16_CD, jsm::TURBOGRAFX16_ARCADE_CD})
        state_tests(kind);
    std::printf("TG16 device regressions: %u checks passed\n", checks);
}
