#include <cstring>
#include "snes_bus.h"
#include "r5a22.h"
#include "snes_debugger.h"
#include "helpers/serialize/serialize.h"
namespace SNES {
namespace R5A22{


bool DMA_CHANNEL::hdma_is_active() const
{
    return hdma_enable && !hdma_completed;
}

bool DMA_CHANNEL::hdma_is_finished() const
{
    DMA_CHANNEL *ch = next;
    while (ch != nullptr) {
        if (ch->hdma_is_active()) return false;
        ch = ch->next;
    }
    return true;

}

void DMA_CHANNEL::hdma_reset()
{
    hdma_completed = 0;
    hdma_do_transfer = 0;
}

u32 DMA_CHANNEL::hdma_reload()
{
    u32 cn = 8;
    u32 data = snes->mem.read_bus_A(source_bank << 16 | hdma_address, 0, 1);
    if ((line_counter & 0x7F) == 0) {
        line_counter = data;
        hdma_address++;

        hdma_completed = line_counter == 0;
        hdma_do_transfer = !hdma_completed;

        if (indirect) {
            cn += 8;
            data = snes->mem.read_bus_A((source_bank << 16) | hdma_address, 0, 1);
            hdma_address++;
            indirect_address = data << 8;
            if (hdma_completed && hdma_is_finished()) return cn;

            cn += 8;
            data = snes->mem.read_bus_A((source_bank << 16) | hdma_address, 0, 1);
            hdma_address++;

            indirect_address = (data << 8) | (indirect_address >> 8);
        }
    }
    return cn;
}

u32 core::hdma_is_enabled() const {
    for (const auto & ch : dma.channels) {
        if (ch.hdma_enable) return 1;
    }
    return 0;
}

u32 DMA_CHANNEL::hdma_setup()
{
    hdma_do_transfer = 1;
    if (!hdma_enable) return 0;

    dma_enable = 0; // Stomp on DMA if HDMA runs
    hdma_address = source_address;
    line_counter = 0;
    return hdma_reload();
}

template<bool do_debug>
u32 DMA_CHANNEL::dma_run()
{
    u32 nc = 0;
    if (index == 0) {
        nc += 8;
    }
    dma_transfer<do_debug>((source_bank << 16) | source_address, index, 0);
    index++;
    nc += 8;
    if (!fixed_transfer) {
        if (reverse_transfer)
            source_address--;
        else
            source_address++;
        source_address &= 0xFFFF;
    }
    transfer_size = (transfer_size - 1) & 0xFFFF;
    dma_enable = transfer_size != 0;
    if (!dma_enable) {
        dbgloglog(snes, SNES_CAT_DMA_WRITE, DBGLS_INFO, "DMA%d END!", num);
    }

    return nc;
}


core::core(SNES::core *parent, u64 *master_clock) : snes(parent), cpu(master_clock) {
    for (u32 i = 0; i < 8; i++) {
        dma.channels[i].num = i;
        dma.channels[i].snes = parent;
        if (i < 7) dma.channels[i].next = &dma.channels[i+1];
    }

}

void DMA_CHANNEL::clear_values() {
    u32 saved_num = num;
    SNES::core* saved_snes = snes;
    DMA_CHANNEL* saved_next = next;

    std::memset(this, 0, sizeof(*this));

    snes = saved_snes;
    next = saved_next;
    num = saved_num;
}


void core::dma_reset() {
    for (u32 i = 0; i < 8; i++) {
        dma.channels[i].clear_values();
        dma.channels[i].num = i;
        if (i < 7) dma.channels[i].next = &dma.channels[i+1];
    }
}

void core::reset()
{
    cpu.reset();
    cpu.regs.TCU = 0;
    cpu.pins.D = WDC65816::OP::RESET;
    dma_reset();
    ROMspeed = 8;
    status.auto_joypad.counter = 33;

    io.wrmpya = 0xFF; // $4202
    io.wrmpyb = 0xFF; // $4203
    io.wrdiva = 0xFFFF; // $4204-4205
    io.wrdivb = 0xFF; // $4026

    io.rddiv = 0; // $4214-4215
    io.rdmpy = 0; // $4216-4217
    io.htime = 0x1FF; // HIRQ time
    io.vtime = 0x1FF; // VIRQ time
}

u32 core::dma_reg_read(u32 addr, u32 old, bool has_effect)
{
    DMA_CHANNEL &ch = dma.channels[(addr >> 4) & 7];
    switch(addr & 0xFF8F) {
        case 0x4300: // DMAPx
            return (ch.transfer_mode) | (ch.fixed_transfer << 3) | (ch.reverse_transfer << 4) | (ch.unused << 5) | (ch.indirect << 6) | (ch.direction << 7);
        case 0x4301:
            return ch.target_address;
        case 0x4302:
            return ch.source_address & 0xFF;
        case 0x4303:
            return (ch.source_address >> 8) & 0xFF;
        case 0x4304:
            return ch.source_bank;
        case 0x4305:
            return ch.transfer_size & 0xFF;
        case 0x4306:
            return (ch.transfer_size >> 8) & 0xFF;
        case 0x4307:
            return ch.indirect_bank;
        case 0x4308:
            return ch.hdma_address & 0xFF;
        case 0x4309:
            return (ch.hdma_address >> 8) & 0xFF;
        case 0x430a:
            return ch.line_counter;
        case 0x430b:
        case 0x430f:
            return ch.unknown_byte;
        default:
            break;
    }
    return old;
}


void core::dma_reg_write(u32 addr, u32 val)
{
    u32 cnum = (addr >> 4) & 7;
    DMA_CHANNEL &ch = dma.channels[cnum];
    switch(addr & 0xFF8F) {
        case 0x4300: // DMAPx various controls
            ch.transfer_mode = val & 7;
            ch.fixed_transfer = (val >> 3) & 1;
            ch.reverse_transfer = (val >> 4) & 1;
            ch.unused = (val >> 5) & 1;
            ch.indirect = (val >> 6) & 1;
            ch.direction = (val >> 7) & 1;
            return;
        case 0x4301:
            ch.target_address = val;
            return;
        case 0x4302:
            ch.source_address = (ch.source_address & 0xFF00) | val;
            return;
        case 0x4303:
            ch.source_address = (val << 8) | (ch.source_address & 0xFF);
            return;
        case 0x4304:
            ch.source_bank = val;
            return;
        case 0x4305:
            ch.transfer_size = (ch.transfer_size & 0xFF00) | val;
            return;
        case 0x4306:
            ch.transfer_size = (val << 8) | (ch.transfer_size & 0xFF);
            return;
        case 0x4307:
            ch.indirect_bank = val;
            return;
        case 0x4308:
            ch.hdma_address = (ch.hdma_address & 0xFF00) | val;
            return;
        case 0x4309:
            ch.hdma_address = (val << 8) | (ch.hdma_address & 0xFF);
            return;
        case 0x430A:
            ch.line_counter = val;
            return;
        case 0x430B:
        case 0x430F:
            ch.unknown_byte = val;
            return;
        default: break;
    }
}

void core::update_irq() {
    if (!io.irq_enable) status.irq_flag = 0;
    // HIRQs are handled in a
    u32 old_irq_status;
    if (io.hirq_enable && io.virq_enable) old_irq_status = status.hirq_status && status.virq_status;
    else old_irq_status = status.hirq_status || status.virq_status;

    status.hirq_status = status.hirq_line && io.hirq_enable;
    status.virq_status = io.virq_enable && (snes->clock.ppu.y == io.vtime);

    if (io.hirq_enable && io.virq_enable) { // H & V
        status.irq_line = status.hirq_status && status.virq_status;
    } else { // H or V
        status.irq_line = status.hirq_status || status.virq_status;
    }
    if (!old_irq_status && status.irq_line) status.irq_flag = 1;

    status.irq_line &= status.irq_flag;

    cpu.set_IRQ_level(status.irq_line);
}

void core::update_nmi()
{
    cpu.set_NMI_level(io.nmi_enable && status.nmi_flag);
}

void core::dma_start()
{
    for (u32 n = 0; n < 8; n++) {
        DMA_CHANNEL *ch = &dma.channels[n];
        if (ch->dma_enable) {
            dbgloglog(snes, SNES_CAT_DMA_START, DBGLS_INFO, "DMA%d start. size:%d line:%d addrA:%06x addrB:%04x vram_addr:%04x", n, ch->transfer_size, snes->clock.ppu.y, (ch->source_bank << 16) | ch->source_address, 0x2100 | ch->target_address, snes->ppu.io.vram.addr);
        }
        ch->index = 0;
    }
}

static void dma_pending_setup(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *snes = static_cast<SNES::core *>(ptr);
    core *th = &snes->r5a22;

    if (!th->status.dma_running) {
        th->dma_start();
    }
    th->status.dma_pending = 0;
    th->status.dma_running = 1;
}

static void auto_joypad_edge(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *snes = static_cast<SNES::core *>(ptr);
    core *th = &snes->r5a22;

    if (!th->io.auto_joypad_poll) { return; }
    u64 cur = clock - jitter;
    th->status.auto_joypad.sch_id = snes->scheduler.only_add_abs(static_cast<i64>(cur + 128), 0, snes, &auto_joypad_edge, &th->status.auto_joypad.still_sched);

    u64 hcounter = (cur - snes->clock.ppu.scanline_start) >> 2;
    if ((th->status.auto_joypad.counter >= 33) && (snes->clock.ppu.y >= 223) && (snes->clock.ppu.y <= 225) && (hcounter >= 130)) {
        th->status.auto_joypad.counter = 0;
    }
    if (th->status.auto_joypad.counter >= 33) return;

    if (th->status.auto_joypad.counter == 0) {
        th->controller_port1.latch(1);
        th->controller_port2.latch(1);
    }

    if (th->status.auto_joypad.counter == 1) {
        th->controller_port1.latch(0);
        th->controller_port2.latch(0);

        th->io.joy1 = th->io.joy2 = th->io.joy3 = th->io.joy4 = 0;
    }

    if (th->status.auto_joypad.counter >= 2 && (!(th->status.auto_joypad.counter & 1))) {
        u32 p0 = th->controller_port1.data();
        u32 p1 = th->controller_port2.data();

        th->io.joy1 = ((th->io.joy1 << 1) | (p0 & 1)) & 0xFFFF;
        th->io.joy2 = ((th->io.joy2 << 1) | (p1 & 1)) & 0xFFFF;
        th->io.joy3 = ((th->io.joy3 << 1) | ((p0 >> 1) & 1)) & 0xFFFF;
        th->io.joy4 = ((th->io.joy4 << 1) | ((p1 >> 1) & 1)) & 0xFFFF;
    }
    th->status.auto_joypad.counter++;

}

void core::reg_write(u32 addr, u32 val, memmap_block *bl)
{
    addr &= 0xFFFF;
    if ((addr >= 0x4300) && (addr <= 0x43FF)) { return dma_reg_write(addr, val); }

    switch(addr) {
        case 0x4016:
            controller_port1.latch(val & 1);
            controller_port2.latch(val & 1);
            return;
        case 0x4200: {
            u32 old_joypad_poll = io.auto_joypad_poll;
            io.auto_joypad_poll = val & 1; if (old_joypad_poll && !io.auto_joypad_poll) {
                if (status.auto_joypad.still_sched)
                    snes->scheduler.delete_if_exist(status.auto_joypad.sch_id);
            }
            if (io.auto_joypad_poll) {
                if (!status.auto_joypad.still_sched) {
                    status.auto_joypad.sch_id = snes->scheduler.only_add_abs(static_cast<i64>(snes->clock.master_cycle_count & ~127) + 128, 0, snes, &auto_joypad_edge, &status.auto_joypad.still_sched);
                }
            }
            if (!io.auto_joypad_poll) status.auto_joypad.counter = 33;
            io.hirq_enable = (val >> 4) & 1;
            io.virq_enable = (val >> 5) & 1;
            io.irq_enable = io.hirq_enable || io.virq_enable;
            io.nmi_enable = (val >> 7) & 1;
            update_irq();
            update_nmi();
            cpu.regs.irq_lock = 1;
            return; }
        case 0x4201: // WRIO, a weird one
            if ((!(io.pio & 0x80)) && !(val & 0x80)) snes->ppu.latch_counters();
            io.pio = val;
            return;
        case 0x4202:
            io.wrmpya = val;
            return;
        case 0x4203:
            io.rdmpy = 0;
            if (alu.mpyctr || alu.divctr) return;
            io.wrmpyb = val;
            io.rddiv = (io.wrmpyb << 8) | io.wrmpya;
            alu.mpyctr = 8;
            alu.shift = static_cast<i32>(io.wrmpyb);
            return;
        case 0x4204: // Dividend lo
            io.wrdiva = (io.wrdiva & 0xFF00) + val;
            return;
        case 0x4205:
            io.wrdiva = (io.wrdiva & 0xFF) + (val << 8);
            return;
        case 0x4206:
            io.rdmpy = io.wrdiva;
            if (alu.mpyctr || alu.divctr) return;

            io.wrdivb = val;

            alu.divctr = 16;
            alu.shift = static_cast<i32>(io.wrdivb << 16);
            return;
        case 0x4207:
            io.htime = (io.htime >> 2) - 1;
            io.htime = (io.htime & 0x100) | val;
            io.htime = (io.htime + 1) << 2;
            return;
        case 0x4208: // HTIME hi
            io.htime = (io.htime >> 2) - 1;
            io.htime = (io.htime & 0xFF) | ((val & 1) << 8);
            io.htime = (io.htime + 1) << 2;
            return;
        case 0x4209: // VTIME lo
            io.vtime = (io.vtime & 0x100) | val;
            return;
        case 0x420A: // VTIME hi
            io.vtime = (io.vtime & 0xFF) | ((val & 1) << 8);
            return;
        case 0x420B:
            for (u32 n = 0; n < 8; n++) {
                DMA_CHANNEL *ch = &dma.channels[n];
                ch->dma_enable = (val >> n) & 1;
                //if (dma.channels[n].dma_enable)
            }
            if (val != 0) {
                if (dma.sched.still)
                    snes->scheduler.delete_if_exist(dma.sched.id);
                dma.sched.id = snes->scheduler.add_next(0, snes, &dma_pending_setup, &dma.sched.still);
            }
            return;
        case 0x420C:
            dma.hdma_enabled = val ? 1 : 0;
            for (u32 n = 0; n < 8; n++) {
                dma.channels[n].hdma_enable = (val >> n) & 1;
            }
            //if (val !== 0) console.log('HDMA CHANNEL WRITE', val, dma.channels[7]);
            return;
        case 0x420D:
            ROMspeed = (val & 1) ? 6 : 8;
            return;
        default: break;
    }

    printf("\nR5A22 MISS WRITE TO %04x %02x", addr, val);
}

void core::hblank(const u32 which)
{
    // evaluate hblank dma
    if (which) {

    }
}

u32 core::reg_read(u32 addr, u32 old, bool has_effect, memmap_block *bl)
{
    addr &= 0xFFFF;
    if ((addr >= 0x4300) && (addr <= 0x43FF)) return dma_reg_read(addr, old, has_effect );
    u32 val;

    switch(addr) {
        case 0x4000:
            return old;
        case 0x4016: // controller 1 data
            return controller_port1.data();
        case 0x4017: // controller 2 data
            return controller_port2.data();
        case 0x420C:
            return old;
        case 0x4210:
            val = (old & 0x70) | (status.nmi_flag << 7) | 0x02;
            if (has_effect) status.nmi_flag = 0;
            return val;
        case 0x4211:
            val = old & 0x7F;
            val |= status.irq_flag << 7;
            if (has_effect) {
                status.irq_flag = 0;
                update_irq();
            }
            return val;
        case 0x4212:
            val = old & 0x3E;
            val |= io.auto_joypad_poll && status.auto_joypad.counter < 33;
            val |= snes->clock.ppu.hblank_active << 6;
            val |= snes->clock.ppu.vblank_active << 7;
            return val;
        case 0x4213: // JOYSER1
            return io.pio;
        case 0x4214: // Hardware multiplier stuff
            return io.rddiv & 0xFF;
        case 0x4215:
            return (io.rddiv >> 8) & 0xFF;
        case 0x4216:
            return io.rdmpy & 0xFF;
        case 0x4217:
            return (io.rdmpy >> 8) & 0xFF;
        case 0x4218: return io.joy1 & 0xFF;
        case 0x4219:
            return ((io.joy1) >> 8) & 0xFF;
        case 0x421A:
            return io.joy2 & 0xFF;
        case 0x421B:
            return ((io.joy2) >> 8) & 0xFF;
        case 0x421C:
            return io.joy3 & 0xFF;
        case 0x421D:
            return ((io.joy3) >> 8) & 0xFF;
        case 0x421E:
            return io.joy4 & 0xFF;
        case 0x421F:
            return ((io.joy4) >> 8) & 0xFF;
        default: break;
    }
    return old;
}

void core::setup_tracing(jsm_debug_read_trace *strct)
{
    cpu.setup_tracing(strct);
}

static u32 mem_timing(u32 addr, u32 ROMspeed) {
    // Taken from a byuu post on a forum, thanks byuu!
    // Determine CPU cycle length in master clocks based on address currently in use (speed is 6 if no address being read/written)

    u32 rspeed = ROMspeed ? ROMspeed : 8;

    // 00-3f, 80-bf:8000-ffff; 40-7f, c0-ff:0000-ffff
    if (addr & 0x408000) return addr & 0x800000 ? rspeed : 8;
    // 00-3f,80-bf:0000-1fff, 6000-7fff
    if ((addr + 0x6000) & 0x4000) return 8;
    // 00-3f, 80-bf:2000-3fff, 4200-5fff
    if ((addr - 0x4000) & 0x7e00) return 6;

    //00-34,80-bf:4000-41ff
    return 12;
}

void core::cycle_alu()
{
    if (!alu.mpyctr && !alu.divctr) return;
    if (alu.mpyctr) {
        alu.mpyctr--;
        if (io.rddiv & 1) io.rdmpy += alu.shift;
        io.rddiv >>= 1;
        alu.shift <<= 1;
    }

    if (alu.divctr) {
        alu.divctr--;
        io.rddiv <<= 1;
        alu.shift >>= 1;
        if (io.rdmpy >= alu.shift) {
            io.rdmpy -= alu.shift;
            io.rddiv |= 1;
        }
    }
}

template<bool do_debug>
void core::cycle_cpu()
{
    cpu.cycle<do_debug>();
    u32 cpu_addr = (cpu.pins.BA << 16) | cpu.pins.Addr;
    snes->clock.cpu.divider = cpu.pins.PDV ? static_cast<i32>(mem_timing(cpu_addr, ROMspeed)) : 6;
    if (cpu.pins.PDV) { // Read/write. th ONLY WORKS FOR PDV MODE not expanded pins
        if (cpu.pins.RW) { // Write
            //if (((cpu_addr & 0xFFFF) >= 0x2140) && ((cpu_addr & 0xFFFF) < 0x2144)) {
             //   dbgloglog(snes, SNES_CAT_WDC_WRITE, DBGLS_INFO, "%06x   (write MAIL%d) %02x", cpu_addr, cpu_addr & 3, cpu.pins.D);
            //}
            //else {
                if constexpr (do_debug) dbgloglog(snes, SNES_CAT_WDC_WRITE, DBGLS_INFO, "%06x   (write) %02x", cpu_addr, cpu.pins.D);
            //}
            snes->mem.write_bus_A(cpu_addr, cpu.pins.D);
        }
        else { // Read
            cpu.pins.D = snes->mem.read_bus_A(cpu_addr, cpu.pins.D, 1);
                if constexpr (do_debug) dbgloglog(snes, SNES_CAT_WDC_READ, DBGLS_INFO, "%06x   (read) %02x", cpu_addr, cpu.pins.D);
            //}
        }
    }
}

static inline u32 validA(const u32 addr)
{
    if ((addr & 0x40FF00) == 0x2100) return 0;
    if ((addr & 0x40FE00) == 0x4000) return 0;
    if ((addr & 0x40FFE0) == 0x4200) return 0;
    return (addr & 0x40FF80) != 0x4300;
}

static inline u32 dma_readA(SNES::core *snes, u32 addr) {
    //snes->scheduler.from_event_adjust_master_clock(8);
    return validA(addr) ? snes->mem.read_bus_A(addr, 0, 1) : 0;
}

static inline u32 dma_readB(SNES::core *snes, u32 addr, u32 valid) {
    //snes->scheduler.from_event_adjust_master_clock(8);
    return valid ? snes->mem.read_bus_A(0x2100 | addr, 0, 1) : 0;
}

static inline void dma_writeA(SNES::core *snes, u32 addr, u32 val) {
    if (validA(addr)) {
        snes->mem.write_bus_A(addr, val);
    }
}

static inline void dma_writeB(SNES::core *snes, u32 addr, u32 val, u32 valid)
{
    if (valid) snes->mem.write_bus_A(0x2100 | addr, val);
}

template<bool do_debug>
void DMA_CHANNEL::dma_transfer(u32 addrA, u32 iindex, u32 hdma_mode)
{
    u32 addrB = target_address;
    switch(transfer_mode) {
        case 1:
        case 5:
            addrB += (iindex & 1);
            break;
        case 3:
        case 7:
            addrB += (iindex >> 1) & 1;
            break;
        case 4:
            addrB += iindex;
            break;
        default: break;
    }
    u32 valid = addrB != 0x80 || ((addrA & 0xFE0000) != 0x7E0000 && (addrA & 0x40E000) != 0x0000);
    u32 data;
    if (direction == 0) {
        data = dma_readA(snes, addrA);
        if constexpr (do_debug) {
            if (!hdma_mode) {
                dbgloglog(snes, SNES_CAT_DMA_WRITE, DBGLS_INFO,
                          "DMA%d A->B addrA:%06x addrB:%04x val:%02X valid:%d tsize:%d index:%d vram_addr:%04x", num,
                          addrA, 0x2100 | addrB, data, valid, transfer_size, iindex, snes->ppu.io.vram.addr);
            }
            else {
                dbgloglog(snes, SNES_CAT_HDMA_WRITE, DBGLS_INFO,
                          "HDMA%d A->B addrA:%06x  addrB:%04x  val:%02X  valid:%d  tsize:%d  index:%d  line_ctr:%02x  y:%d", num,
                          addrA, 0x2100 | addrB, data, valid, transfer_size, iindex, line_counter, snes->clock.ppu.y);
            }
        }
        dma_writeB(snes, addrB, data, valid);
        //printf("\nDMA%d from %04x to 21%02x len:%d", num, addrA, addrB, transfer_size);
    }
    else {
        data = dma_readB(snes, addrB, valid);
        if constexpr (do_debug) {
            if (!hdma_mode) {
                dbgloglog(snes, SNES_CAT_DMA_WRITE, DBGLS_INFO,
                          "DMA%d B->A addrA:%06x addrB:%04x val:%02X tsize:%d index:%d", num, addrA, 0x2100 | addrB,
                          data, transfer_size, iindex);
            }
            else {
                dbgloglog(snes, SNES_CAT_HDMA_WRITE, DBGLS_INFO,
                          "HDMA%d B->A addrA:%06x  addrB:%04x  val:%02X  tsize:%d  index:%d  line_ctr:%02x  y:%d", num, addrA, 0x2100 | addrB,
                          data, transfer_size, iindex, line_counter, snes->clock.ppu.y);

            }
        }
        dma_writeA(snes, addrA, data);
        //printf("\nDMA%d from 21%02x to %04x", num, addrB, addrA);
    }
}

template<bool do_debug>
u32 DMA_CHANNEL::hdma_transfer()
{
    constexpr int HDMA_LENGTHS[8] = {1, 2, 2, 4, 4, 4, 2, 4};
    dma_enable = 0;
    if (!hdma_do_transfer) return 0;
    u32 cost = 0;
    for (i32 idx = 0; idx < HDMA_LENGTHS[transfer_mode]; idx++) {
        if constexpr (do_debug) {
            if (dbg.do_break) return cost;
        }
        u32 addr;
        if (indirect) {
            addr = (indirect_bank << 16) | indirect_address;
            indirect_address = (indirect_address + 1) & 0xFFFF;
        }
        else {
            addr = (source_bank << 16) | hdma_address;
            hdma_address = (hdma_address + 1) & 0xFFFF;
        }
        dma_transfer<do_debug>(addr, idx, 1);
        cost += 8;
    }
    return cost;
}

u32 DMA_CHANNEL::hdma_advance()
{
    if (!(hdma_enable && !hdma_completed)) return 0;
    line_counter--;
    hdma_do_transfer = (line_counter & 0x80) >> 7;
    return hdma_reload();
}

template<bool do_debug>
u32 core::dma_run()
{
    u32 any_going = 0;
    if (status.hdma_pending) {
        status.hdma_pending = 0;
        u32 cost = 8;
        for (auto & ch : dma.channels) {
            if constexpr (do_debug) {
                if (dbg.do_break) return cost;
            }
            if (ch.hdma_enable && !ch.hdma_completed) cost += ch.hdma_transfer<do_debug>();
        }
        for (auto & ch : dma.channels) {
            if constexpr (do_debug) {
                if (dbg.do_break) return cost;
            }
            if (ch.hdma_enable && !ch.hdma_completed) cost += ch.hdma_advance();
        }

        for (auto & ch : dma.channels) {
            if (ch.dma_enable) {
                any_going = 1;
                break;
            }
        }
        status.dma_running = 0;
        if (any_going) status.dma_running = 1;
        return cost;
    }

    u32 cost = 0;
    for (auto & ch : dma.channels) {
        if constexpr (do_debug) {
            if (dbg.do_break) return cost;
        }
        if (ch.dma_enable) {
            cost = ch.dma_run<do_debug>();
            any_going++;
            break;
        }
    }
    if (!any_going) status.dma_running = 0;
    return cost;
}

template<bool do_debug>
static void do_run_dma(void *ptr, u64 key, u64 clock, u32 jitter);
template<bool do_debug>
static void do_run_cpu(void *ptr, u64 key, u64 clock, u32 jitter);

// DRAM refresh: the bus cycle in progress finishes, then the CPU or DMA waits 40 master clocks
// (five 8-clock steps; the multiply/divide unit keeps counting through them).
template<bool do_debug, bool dma>
static void dram_refresh_stall(SNES::core *snes, core *th, u64 clock)
{
    th->sch.dram_refresh_pending = 0;
    for (u32 i = 0; i < 5; i++) th->cycle_alu();
    th->sch.cpu_next_fire = clock + 40;
    th->sch.cpu_is_dma = dma;
    if constexpr (dma)
        snes->scheduler.only_add_abs(static_cast<i64>(clock) + 40, 0, snes, &do_run_dma<false>, &do_run_dma<true>, nullptr);
    else
        snes->scheduler.only_add_abs(static_cast<i64>(clock) + 40, 0, snes, &do_run_cpu<false>, &do_run_cpu<true>, nullptr);
}

template<bool do_debug>
static void do_run_cpu(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *snes = static_cast<SNES::core *>(ptr);
    core *th = &snes->r5a22;
    if (th->sch.dram_refresh_pending) {
        dram_refresh_stall<do_debug, false>(snes, th, clock);
        return;
    }
    if (th->status.dma_running) {
        do_run_dma<do_debug>(ptr, key, clock, jitter);
        return;
    }
    th->cycle_cpu<do_debug>();
    th->cycle_alu();
    th->sch.cpu_next_fire = static_cast<u64>(clock) + snes->clock.cpu.divider;
    th->sch.cpu_is_dma = 0;
    snes->scheduler.only_add_abs(static_cast<i64>(clock) + snes->clock.cpu.divider, 0, snes,
                                 &do_run_cpu<false>, &do_run_cpu<true>, nullptr);
}

template<bool do_debug>
static void do_run_dma(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *snes = static_cast<SNES::core *>(ptr);
    core *th = &snes->r5a22;
    if (th->sch.dram_refresh_pending) {
        dram_refresh_stall<do_debug, true>(snes, th, clock);
        return;
    }
    u32 cost = th->dma_run<do_debug>();
    th->cycle_alu();
    th->sch.cpu_next_fire = static_cast<u64>(clock) + cost;
    th->sch.cpu_is_dma = th->status.dma_running;
    if (th->status.dma_running)
        snes->scheduler.only_add_abs(static_cast<i64>(clock) + cost, 0, snes,
                                     &do_run_dma<false>, &do_run_dma<true>, nullptr);
    else
        snes->scheduler.only_add_abs(static_cast<i64>(clock) + cost, 0, snes,
                                     &do_run_cpu<false>, &do_run_cpu<true>, nullptr);
}

void core::schedule_first()
{
    snes->scheduler.only_add_abs(static_cast<i64>(snes->clock.master_cycle_count), 0, snes,
                                 &do_run_cpu<false>, &do_run_cpu<true>, nullptr);
}

void core::reschedule_from_state()
{
    const i64 when = static_cast<i64>(sch.cpu_next_fire);
    if (sch.cpu_is_dma)
        snes->scheduler.only_add_abs(when, 0, snes, &do_run_dma<false>, &do_run_dma<true>, nullptr);
    else
        snes->scheduler.only_add_abs(when, 0, snes, &do_run_cpu<false>, &do_run_cpu<true>, nullptr);
}

void core::register_scheduler_callbacks()
{
    snes->scheduler.register_callback(snes, &do_run_cpu<false>, &do_run_cpu<true>, nullptr);
    snes->scheduler.register_callback(snes, &do_run_dma<false>, &do_run_dma<true>, nullptr);
    snes->scheduler.register_callback(snes, &dma_pending_setup, &dma_pending_setup, &dma.sched.still);
    snes->scheduler.register_callback(snes, &auto_joypad_edge, &auto_joypad_edge, &status.auto_joypad.still_sched);
    snes->scheduler.register_cancellation_pointer(&dma.sched.id);
    snes->scheduler.register_cancellation_pointer(&status.auto_joypad.sch_id);
}

void core::serialize(serialized_state &state)
{
#define S(x) Sadd(state, &(x), sizeof(x))
    cpu.serialize(state);
    S(ROMspeed); S(sch); S(status); S(hdma); S(io); S(latch); S(alu);
    S(dma.hdma_enabled); S(dma.sched);
    for (auto &ch : dma.channels)
        Sadd(state, &ch.dma_enable, reinterpret_cast<char *>(&ch.next) - reinterpret_cast<char *>(&ch.dma_enable));
    S(controller_port1.kind); S(controller_port2.kind);
#undef S
}

void core::deserialize(serialized_state &state)
{
#define L(x) Sload(state, &(x), sizeof(x))
    cpu.deserialize(state);
    L(ROMspeed); L(sch); L(status); L(hdma); L(io); L(latch); L(alu);
    L(dma.hdma_enabled); L(dma.sched);
    for (auto &ch : dma.channels)
        Sload(state, &ch.dma_enable, reinterpret_cast<char *>(&ch.next) - reinterpret_cast<char *>(&ch.dma_enable));
    L(controller_port1.kind); L(controller_port2.kind);
#undef L
}
}}
