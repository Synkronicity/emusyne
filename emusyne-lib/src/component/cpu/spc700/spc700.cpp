#include "spc700.h"
#include "spc700_boot_rom.h"
#include "spc700_disassembler.h"
#include "helpers/serialize/serialize.h"

namespace SPC700 {

void core::reset()
{
    io.ROM_readable = 1;
    for (auto & timer : timers) {
        timer.out = 0xF;
    }

    for (unsigned char & i : RAM) {
        i = 0;
    }

    regs.PC = SPC700_boot_rom[62] + (SPC700_boot_rom[63] << 8);

    regs.SP = 0xEF;
    regs.P.v = 2;
    regs.TCU = 0;
    STP = WAI = 0;

    for (auto &v : io.CPUI) v = 0;
    for (auto &v : io.CPUO) v = 0;
    int_clock = 0;
}


void core::serialize(serialized_state &state)
{
#define S(x) Sadd(state, &(x), sizeof(x))
    S(regs); S(int_clock); S(cycles); S(WAI); S(STP);
    S(dsp_regs); S(io); S(timers); S(RAM);
#undef S
}

void core::deserialize(serialized_state &state)
{
#define L(x) Sload(state, &(x), sizeof(x))
    L(regs); L(int_clock); L(cycles); L(WAI); L(STP);
    L(dsp_regs); L(io); L(timers); L(RAM);
#undef L
}

void core::advance_timers(i32 num_cycles)
{
    timers[0].divider += num_cycles;
    timers[1].divider += num_cycles;
    timers[2].divider += num_cycles;

    if (!io.T0_enable)
        timers[0].divider &= 127;
    else {
        while(timers[0].divider >= 128) {
            timers[0].counter = (timers[0].counter + 1) & 255;
            if (timers[0].counter == timers[0].target) {
                timers[0].counter = 0;
                timers[0].out = (timers[0].out + 1) & 15;
            }
            timers[0].divider -= 128;
        }
    }

    if (!io.T1_enable)
        timers[1].divider &= 127;
    else {
        while(timers[1].divider >= 128) {
            timers[1].counter = (timers[1].counter + 1) & 255;
            if (timers[1].counter == timers[1].target) {
                timers[1].counter = 0;
                timers[1].out = (timers[1].out + 1) & 15;
            }
            timers[1].divider -= 128;
        }
    }

    if (!io.T2_enable)
        timers[2].divider &= 15;
    else {
        while(timers[2].divider >= 16) {
            timers[2].counter = (timers[2].counter + 1) & 255;
            if (timers[2].counter == timers[2].target) {
                timers[2].counter = 0;
                timers[2].out = (timers[2].out + 1) & 15;
            }
            timers[2].divider -= 16;
        }
    }
}

void core::trace_format()
{
    //dbg.traces.add(TRACERS.SPC, this.clock.apu_has, this.trace_format(.disassemble(), (.regs.PC - 1) & 0xFFFF));
    u32 do_dbglog = 0;
    if (trace.dbglog.view && trace.dbglog.view->ids_enabled[trace.dbglog.id]) {
        trace.str.quickempty();
        trace.str2.quickempty();
        // PC, read, out, p_p
        disassemble(regs.PC, trace.strct, trace.str, regs.P.P);
        trace.str2.sprintf("A:%02x  X:%02x  Y:%02x  SP:%04x  P:%c%c%c%c%c%c%c%c",
                           regs.A,
                           regs.X, regs.Y,
                           regs.PC,
                           regs.P.C ? 'C' : 'c',
                           regs.P.Z ? 'Z' : 'z',
                           regs.P.I ? 'I' : 'i',
                           regs.P.H ? 'H' : 'h',
                           regs.P.B ? 'B' : 'b',
                           regs.P.P ? 'P' : 'p',
                           regs.P.V ? 'V' : 'v',
                           regs.P.N ? 'N' : 'n'
                           );

        u64 tc;
        if (!clock) tc = 0;
        else tc = *clock;

        dbglog_view *dv = trace.dbglog.view;
        dv->add_printf(trace.dbglog.id, tc, DBGLS_TRACE, "%04x    %s", trace.ins_PC, trace.str.ptr);
        dv->extra_printf("%s", trace.str2.ptr);
    }
}

template<mode M>
void core::cycle(i64 how_many) {
    cycles += how_many;
    while(cycles > 0) {
        cycles--;

        if (regs.TCU == 0 && (STP || WAI)) {
            (*clock)++; int_clock++; advance_timers(1);
            continue;
        }

        regs.TCU++;
        if constexpr (M == mode::test) test_bus_accessed = 0;
        if (regs.TCU == 1) {
            if constexpr (M == mode::debug) {
                trace.ins_PC = regs.PC;
                trace_format();
            }
            regs.IR = read8<M>(regs.PC);
            regs.PC = (regs.PC + 1) & 0xFFFF;
        }
        else {
            decoded_opcodes[static_cast<u32>(M)][regs.IR](*this);
        }

        (*clock)++;
        int_clock++;
        advance_timers(1);
    }
}

template void core::cycle<mode::plain>(i64 how_many);
template void core::cycle<mode::debug>(i64 how_many);
template void core::cycle<mode::test>(i64 how_many);

u8 core::readIO(u32 addr)
{
    u32 val;
    switch(addr) {
        case 0xF0: // TEST register we do not emulate
            return 0x0A;
        case 0xF1: // CONTROL - I/O and timer control
            val = io.ROM_readable << 7;
            val += 0x30;
            val += io.T2_enable << 2;
            val += io.T1_enable << 1;
            val += io.T0_enable;
            return val;
        case 0xF2:
            return io.DSPADDR;
        case 0xF3:
            return read_dsp(read_ptr, io.DSPADDR & 0x7F);
        case 0xF4:
                        return io.CPUI[0];
        case 0xF5:
            return io.CPUI[1];
        case 0xF6:
            return io.CPUI[2];
        case 0xF7:
            return io.CPUI[3];
        case 0xF8:
        case 0xF9:
            return RAM[addr];
        case 0xFA: // Read-only
        case 0xFB:
        case 0xFC:
            return 0;
        case 0xFD:
            val = timers[0].out;
            timers[0].out = 0;
            return val;
        case 0xFE:
            val = timers[1].out;
            timers[1].out = 0;
            return val;
        case 0xFF:
            val = timers[2].out;
            timers[2].out = 0;
            return val;
        default:
            printf("\nUNEMULATED SPC REG %04x", addr);
            return 0;
    }
}

void core::writeIO(u32 addr, u32 val)
{
    switch(addr) {
        case 0xF0: // TEST register, should not be written
            if (val != 0x0A) {
                printf("\nWARN SPC700 WRITE REG 0xF0 %02x", val);
            }
            return;
        case 0xF1: // CONTROL reg
            io.ROM_readable = (val >> 7) & 1;
            if (val & 0x20) io.CPUI[2] = io.CPUI[3] = 0;
            if (val & 0x10) io.CPUI[0] = io.CPUI[1] = 0;
            io.T2_enable = (val >> 2) & 1;
            io.T1_enable = (val >> 1) & 1;
            io.T0_enable = val & 1;
            return;
        case 0xF2:
            io.DSPADDR = val;
            return;
        case 0xF3:
            if (io.DSPADDR & 0x80) return;
            write_dsp(write_ptr, io.DSPADDR, val);
            return;
        case 0xF4:
        case 0xF5:
        case 0xF6:
        case 0xF7: io.CPUO[addr - 0xF4] = val;
            return;
        case 0xF8:
        case 0xF9:
            RAM[addr] = val;
            return;
        case 0xFA:
            timers[0].target = val;
            return;
        case 0xFB:
            timers[1].target = val;
            return;
        case 0xFC:
            timers[2].target = val;
            return;
        case 0xFD:
        case 0xFE:
        case 0xFF:
            // Read-only
            return;
        default: break;
    }
}

void core::log_write(u32 addr, u32 val)
{
    if (trace.dbglog.view && trace.dbglog.view->ids_enabled[trace.dbglog.id_write]) {
        u64 tc;
        if (!clock) tc = 0;
        else tc = *clock;

        dbglog_view *dv = trace.dbglog.view;
        /*if (addr == 1) {
            dbglog_view_add_printf(dv, trace.dbglog.id_write, tc, DBGLS_TRACE, "%04x     (write WriteAdr) %02x", addr, val);
            //printf("\nNEW WriteAdr: %04x  cyc:%lld", RAM[0] | (RAM[1] << 8), *clock);
        }
        else if ((addr >= 0xF4) && (addr <= 0xF7)) {
            // addr - 0xF4
            dbglog_view_add_printf(dv, trace.dbglog.id_write, tc, DBGLS_TRACE, "%04x     (write MAIL%d) %02x", addr, addr - 0xF4, val);
        }
        else if (addr == 0xF1) {
            dbglog_view_add_printf(dv, trace.dbglog.id_write, tc, DBGLS_TRACE, "%04x     (write CTRL REG) %02x", addr, val);
            //printf("\nWRITE CTRL REG %02x", val);

        }
        else {*/
            dv->add_printf(trace.dbglog.id_write, tc, DBGLS_TRACE, "%04x     (write) %02x", addr, val);
        //}
    }
}


void core::log_read(u32 addr, u32 val)
{
    if (trace.dbglog.view && trace.dbglog.view->ids_enabled[trace.dbglog.id_read]) {
        u64 tc;
        if (!clock) tc = 0;
        else tc = *clock;

        dbglog_view *dv = trace.dbglog.view;

        /*if (addr == 0) {
            dbglog_view_add_printf(dv, trace.dbglog.id_read, tc, DBGLS_TRACE, "%04x     (READ WriteAdr) %02x", addr, val);
        }
        else if ((addr >= 0xF4) && (addr <= 0xF7)) {
            // addr - 0xF4
            dv->add_printf(trace.dbglog.id_read, tc, DBGLS_TRACE, "%04x     (read MAIL%d) %02x", addr, addr - 0xF4, val);
        }
        else {*/
            dv->add_printf(trace.dbglog.id_read, tc, DBGLS_TRACE, "%04x     (read) %02x", addr, val);
        //}
    }
}

template<mode M>
u8 core::read8(u32 addr)
{
    u8 r;
    if constexpr (M == mode::test) {
        r = RAM[addr & 0xFFFF];
        test_addr = addr & 0xFFFF; test_data = r; test_rw = 0; test_bus_accessed = 1;
    }
    else {
        if ((addr >= 0x00F1) && (addr <= 0x00FF)) r = readIO(addr);
        else if ((addr >= 0xFFC0) && io.ROM_readable) r = SPC700_boot_rom[addr - 0xFFC0];
        else r = RAM[addr & 0xFFFF];

        if constexpr (M == mode::debug) log_read(addr, r);
    }
    return r;
}

template<mode M>
u8 core::read8D(u32 addr)
{
    return read8<M>((addr & 0xFF) + regs.P.DO);
}

template<mode M>
void core::write8(u32 addr, u32 val)
{
    if constexpr (M == mode::test) {
        RAM[addr & 0xFFFF] = val;
        test_addr = addr & 0xFFFF; test_data = val & 0xFF; test_rw = 1; test_bus_accessed = 1;
    }
    else {
        if ((addr >= 0x00F1) && (addr <= 0x00FF))
            writeIO(addr, val);
        RAM[addr & 0xFFFF] = val;
        if constexpr (M == mode::debug) log_write(addr, val);
    }
}

template<mode M>
void core::write8D(u32 addr, u32 val)
{
    write8<M>((addr & 0xFF) + regs.P.DO, val);
}

template u8 core::read8<mode::plain>(u32 addr);
template u8 core::read8<mode::debug>(u32 addr);
template u8 core::read8<mode::test>(u32 addr);
template u8 core::read8D<mode::plain>(u32 addr);
template u8 core::read8D<mode::debug>(u32 addr);
template u8 core::read8D<mode::test>(u32 addr);
template void core::write8<mode::plain>(u32 addr, u32 val);
template void core::write8<mode::debug>(u32 addr, u32 val);
template void core::write8<mode::test>(u32 addr, u32 val);
template void core::write8D<mode::plain>(u32 addr, u32 val);
template void core::write8D<mode::debug>(u32 addr, u32 val);
template void core::write8D<mode::test>(u32 addr, u32 val);

static u32 read_trace(void *ptr, u32 addr)
{
    auto *th = static_cast<core *>(ptr);
    u8 r;
    if ((addr >= 0x00F1) && (addr <= 0x00FF)) r = th->readIO(addr);
    else if ((addr >= 0xFFC0) && th->io.ROM_readable) r = SPC700_boot_rom[addr - 0xFFC0];
    else r = th->RAM[addr & 0xFFFF];

    return r;
}

void core::setup_tracing(jsm_debug_read_trace *strct)
{
    trace.strct.ptr = this;
    trace.strct.read_trace = &read_trace;
    trace.ok = 1;
}

}
