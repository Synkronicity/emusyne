#include <cstdlib>

#include "ps1_bus.h"
#include "ps1_dma.h"
#include "ps1_debugger.h"

namespace PS1 {

static constexpr u32 DMA_LL_HEADER_TICKS = 8;
static constexpr u32 DMA_LL_BLOCK_SETUP_TICKS = 5;
static u32 dma_ram_ticks(u32 words) { return words + (words + 15) / 16; }

void DMA_channel::do_linked_list()
{
    //printf("\nDo linked list CH%d", num);
    u32 addr = base_addr & 0xFFFFFC;
    dbgloglog_bus(PS1D_DMA_CH0+num, DBGLS_INFO, "CH:%d LINKED LIST  DEST:%08x  IE:%d", num, addr, (bus->dma.irq.IE >> num) & 1);
    if (direction == D_to_ram) {
        printf("\nInvalid DMA direction for linked list mode: to RAM");
        return;
    }

    if (num != DP_GPU) {
        printf("\nInvalid DMA dest for linked list mode %d", num);
        return;
    }
    i32 lnum = 65536;
    u64 ll_ticks = 0;
    while(lnum-- > 0) {
        u32 header = bus->mainbus_read(addr, 4);
        u32 copies = (header >> 24) & 0xFF;
        ll_ticks += DMA_LL_HEADER_TICKS + DMA_LL_BLOCK_SETUP_TICKS + dma_ram_ticks(copies);

        while (copies > 0) {
            addr = (addr + 4) & 0x1FFFFC;
            u32 cmd = bus->mainbus_read(addr, 4);
            bus->gpu.write_gp0(cmd);

            copies--;
        }

        // Following Mednafen on this?
        if ((header & 0x800000) != 0)
            break;

        addr = header & 0xFFFFFC;
        if (lnum == 1) printf("\n(DMA) warning: infinite linked list terminating");
    }
    //if (num == 3) printf("\nDMA Finish transfer of %d", 65536 - lnum);
    schedule_done(ll_ticks);
}

u32 DMA_channel::transfer_size() const
{
    u32 bs = block_size;
    u32 bc = block_count;
    switch(sync) {
        case D_manual:
            return bs;
        case D_request:
            return bc * bs;
        case D_linked_list:
            return -1;
        default: NOGOHERE;
    }
}

template<bool do_debug>
void DMA_channel::do_single_block_request()
{
    //if (num==0) printf("\nMDEC IN BLOCK REQ!");
    u32 mstep = (step == D_increment) ? 4 : -4;
    u32 copies = block_size;
    if (block_count == 0) {
        enable = 0;
        return;
    }
    /*if (num < 2) {
        printf("\n\nDMA%d start. block_count:%d. trigger:%d FIFO count:%d", num, block_count, trigger, bus->cdrom.io.buffered_data.len);
    }*/
    dbgloglog_bus(PS1D_DMA_CH0+num, DBGLS_INFO, "CH:%d SINGLE BLOCKDRQ  DIR:%d DEST:%08x  LEN:%d bytes BLOCK_COUNT:%d IE:%d", num, direction, base_addr, copies*4, block_count, (bus->dma.irq.IE >> num) & 1);
    //printf("\nDMA ch:%d direction:%d copies:%d base_addr:%05x", num, direction, copies, base_addr);

    while (copies > 0) {
        u32 cur_addr = base_addr & 0x1FFFFFFC;
        u32 src_word = 0;
        switch(direction) {
            case D_from_ram:
                src_word = bus->mainbus_read(cur_addr, 4);
                switch(num) {
                    case DP_GPU:
                        bus->gpu.write_gp0(src_word);
                        break;
                    case DP_MDEC_in: {
                        bus->mdec.write_data(src_word);
                        break; }
                    case DP_SPU: {// Ignore SPU transfer for now
                        bus->spu.DMA_write(src_word);
                        break; }
                    default:
                        printf("\nUNHANDLED DMA PORT! %d", num);
                        return;
                }
                break;
            case D_to_ram:
                switch(num) {
                    case DP_OTC:
                        src_word = (copies == 1) ? 0xFFFFFF : ((base_addr - 4) & 0x1FFFFF);
                        break;
                    case DP_GPU:
                        src_word = bus->gpu.get_gpuread();
                        break;
                    case DP_cdrom: {
                        src_word = bus->cdrom.mainbus_read<do_debug>(0x1F801802, 4);
                        break; }
                    case DP_MDEC_out:
                        src_word = bus->mdec.read_data();
                        break;
                    case DP_SPU:
                        src_word = bus->spu.DMA_read();
                        break;
                    default:
                        printf("\nUNKNOWN DMA PORT %d", num);
                        src_word = 0;
                        break;
                }
                //printf("\nDMA WRITE %08x: %08x", cur_addr, src_word);
                bus->mainbus_write(cur_addr, 4, src_word);
                break;
            default:
                printf("\nUnsupported direction %d", direction);
                break;
        }
        base_addr = (base_addr + mstep) & 0xFFFFFF;
        copies--;
    }
    block_count--;
    if (block_count == 0) {
        bus->dma.complete_transfer(num);
        enable = 0;
    }
}

bool DMA_channel::can_dreq() {
    bool e = enable && sync == D_request && block_count > 0;
    //if (num == 0 && bus->mdec.can_dreq_in() && sync == D_request && block_count > 0 && bus->cdrom.io.HSTS.DRQSTS) return true;
    if (e) {
        switch (num) {
            case 0:
                return bus->mdec.can_dreq_in();
                break;
            case 1:
                return bus->mdec.can_dreq_out();
                break;
            case 3:
                return bus->cdrom.io.HCHPCTL.BFRD && bus->cdrom.io.buffered_data.len > 0;
                break;
            default:
                printf("\nWARN DREQ FOR CH %d???", num);;
                break;
        }
    }
    return false;
}

static void dma_dreq_service(void *ptr, u64, u64, u32) {
    static_cast<DMA_channel *>(ptr)->service_dreq_block();
}

void DMA_channel::service_dreq_block() {
    if (!enable || sync != D_request || block_count < 1) return;
    if (!can_dreq()) return;
    if (::dbg.do_debug) do_single_block_request<true>();
    else do_single_block_request<false>();
    if (enable && sync == D_request && block_count > 0 && can_dreq()) {
        dreq_sched_id = bus->scheduler.only_add_abs(bus->scheduler.current_time() + dma_ram_ticks(block_size), num,
            this, &dma_dreq_service, &dreq_sched, scheduler_identity(*bus, PSCB_dma_dreq_0 + num));
    }
}

void DMA_channel::try_dreq() {
    if (!enable || sync != D_request || block_count < 1) return;
    if (dreq_sched) return;
    if (!can_dreq()) return;
    service_dreq_block();
}


template<bool do_debug>
void DMA_channel::transfer_block_word(u32 addr, bool last)
{
    u32 cur_addr = addr & 0xFFFFFC;
    u32 src_word = 0;
    switch (direction) {
        case D_from_ram:
            src_word = bus->mainbus_read(cur_addr, 4);
            switch (num) {
                case DP_GPU:
                    bus->gpu.write_gp0(src_word);
                    break;
                case DP_MDEC_in: {
                    bus->mdec.write_data(src_word);
                    break; }
                case DP_SPU: {
                    bus->spu.DMA_write(src_word);
                    break; }
                default:
                    printf("\nUNHANDLED DMA PORT! %d", num);
                    return;
            }
            break;
        case D_to_ram:
            switch (num) {
                case DP_OTC:
                    src_word = last ? 0xFFFFFF : ((addr - 4) & 0x1FFFFF);
                    break;
                case DP_GPU:
                    src_word = bus->gpu.get_gpuread();
                    break;
                case DP_cdrom: {
                    src_word = bus->cdrom.mainbus_read<do_debug>(0x1F801802, 4);
                    break; }
                case DP_MDEC_out:
                    src_word = bus->mdec.read_data();
                    break;
                case DP_SPU:
                    src_word = bus->spu.DMA_read();
                    break;
                default:
                    printf("\nUNKNOWN DMA PORT %d", num);
                    src_word = 0;
                    break;
            }
            bus->mainbus_write(cur_addr, 4, src_word);
            break;
        default:
            printf("\nUnsupported direction %d", direction);
            break;
    }
}

void DMA_channel::do_block()
{
    if (::dbg.do_debug) run_block<true>();
    else run_block<false>();
}

template<bool do_debug>
void DMA_channel::run_block()
{
    if (num==0) printf("\nMDEC IN BLOCK!");
    u32 mstep = (step == D_increment) ? 4 : -4;
    u32 addr = base_addr;
    i32 copies = static_cast<i32>(transfer_size());
    dbgloglog_bus(PS1D_DMA_CH0+num, DBGLS_INFO, "CH:%d BLOCK  DEST:%08x  LEN:%d bytes  IE:%d", num, addr, copies*4, (bus->dma.irq.IE >> num) & 1);
    //printf("\nDo block ch%d base_addr:%08x copies:%d", num, base_addr, copies);
    if (copies == -1) {
        printf("\nCouldn't decide DMA transfer size");
        return;
    }
    const u32 words = static_cast<u32>(copies);
    //printf("\nDMA ch:%d direction:%d copies:%d base_addr:%05x", num, direction, copies, base_addr);

    while (copies > 0) {
        transfer_block_word<do_debug>(addr, copies == 1);
        addr = (addr + mstep) & 0xFFFFFF;
        copies--;
    }
    schedule_done(dma_ram_ticks(words));
}

static void dma_chop_service(void *ptr, u64 key, u64 clock, u32 jitter) {
    static_cast<DMA_channel *>(ptr)->service_chop();
}

void DMA_channel::service_chop()
{
    if (::dbg.do_debug) run_chop<true>();
    else run_chop<false>();
}

template<bool do_debug>
void DMA_channel::run_chop()
{
    if (!enable || !master_enable) { chop_sched = false; return; }
    const u32 mstep = (step == D_increment) ? 4 : -4;
    const u32 window = 1u << chop_dma_size;
    u32 n = 0;
    while (manual_remaining > 0 && n < window) {
        transfer_block_word<do_debug>(base_addr, manual_remaining == 1);
        base_addr = (base_addr + mstep) & 0xFFFFFF;
        manual_remaining--;
        n++;
    }
    bus->clock.waitstates += dma_ram_ticks(n);
    if (manual_remaining > 0) {
        const u64 cpu_window = 1u << chop_cpu_size;
        chop_sched_id = bus->scheduler.only_add_abs(bus->scheduler.current_time() + cpu_window, num, this,
            &dma_chop_service, &chop_sched, scheduler_identity(*bus, PSCB_dma_chop_0 + num));
    } else {
        bus->dma.complete_transfer(num);
        enable = 0;
    }
}

void DMA::complete_transfer(u32 num) {
    u32 bit = 1 << num;
    if ((irq.IE & bit) && !(irq.IF & bit)) {
        irq.IF |= bit;
        dbgloglog_bus(PS1D_DMA_CH3, DBGLS_TRACE, "IF set for %d: %02x", num, irq.IF);
        update_IRQs();
    }
}

static void dma_done_service(void *ptr, u64, u64, u32) {
    static_cast<DMA_channel *>(ptr)->do_done();
}

void DMA_channel::schedule_done(u32 ticks) {
    if (ticks < 1) ticks = 1;
    done_sched_id = bus->scheduler.only_add_abs(bus->scheduler.current_time() + ticks, num, this, &dma_done_service,
        &done_sched, scheduler_identity(*bus, PSCB_dma_done_0 + num));
}

void DMA_channel::do_done() {
    done_sched = false;
    trigger = 0;
    enable = 0;
    bus->dma.complete_transfer(num);
}

void DMA_channel::do_dma()
{
    // Executes DMA for a channel
    if (done_sched) return;
    if (sync == D_linked_list) {
        do_linked_list();
    }
    else if (sync == D_manual && chop) {
        trigger = 0;
        if (chop_sched) return;
        manual_remaining = transfer_size();
        service_chop();
        return;
    }
    else {
        do_block();
    }
}

bool DMA_channel::should_trigger()
{
    u32 menable = (sync == D_manual) ? ((num == DP_OTC) ? trigger : 1) : 1;
    if (!trigger && num <= 1 && sync == D_request) menable = 0;
    return master_enable && enable && menable;
}

u32 DMA_channel::get_control() {

    u32 v = direction |
           (step << 1) |
           (chop << 8) |
           (sync << 9) |
           (chop_dma_size << 16) |
           (chop_cpu_size << 20) |
           (enable << 24) |
           (trigger << 28) |
           (unknown << 29);
    //if (num < 2) printf("\nRETURN CTRL%d: %08x", num, v);
    //if ((num == 1) && ::dbg.do_debug) dbg_break("THE PLACE", bus->clock.master_cycle_count);
    return v;
}

void DMA_channel::set_control(u32 val)
{
    //if (num == 1) printf("\nDMA CHCR %08x PC:%08x", val, bus->cpu.regs.PC);
    if (num == 6) {
        step = D_decrement;
        enable = (val >> 24) & 1;
        direction = D_to_ram;
        chop = 0;
        sync = D_manual;
        chop_dma_size = 0;
        chop_cpu_size = 0;
        trigger = (val >> 28) & 1;
        unknown = (val >> 29) & 2;
        return;
    }


    direction = (val & 1) ? D_from_ram : D_to_ram;
    step = ((val >> 1) & 1) ? D_decrement : D_increment;
    chop = (val >> 8) & 1;
    switch ((val >> 9) & 3) {
        case 0:
            sync = D_manual;
            break;
        case 1:
            sync = D_request;
            break;
        case 2:
            sync = D_linked_list;
            break;
        default:
            printf("\nUnknown DMA mode 3");
            break;
    }
    chop_dma_size = (val >> 16) & 7;
    chop_cpu_size = (val >> 20) & 7;
    enable = (val >> 24) & 1;
    trigger = (val >> 28) & 1;
    unknown = (val >> 29) & 3;
}

u32 DMA::read(u32 addr, u32 sz)
{
    // 1f8010F0
    u32 l3 = addr & 3;
    if (sz < 4) {
        if ((addr >= 0x1F8010F0)) {
            return read(addr & 0xFFFFFFFC, 4) >> (8 * l3);
        }
        printf("\nWARN DMA SZ/UNALIGN READ! %08x(%d)", addr, sz);
        return 0;
    }
    u32 raddr = addr;
    addr &= 0x1FFFFFFC;
    u32 rsz = sz;
    if ((sz != 4) || (l3)) {
        printf("\nWARN READ DMA SZ:%d ADDR:%08x", sz, addr);
    }
    if (sz < 4) sz = 4;
    addr &= 0xFFFFFC;
    u32 ch_num = ((addr - 0x80) & 0x70) >> 4;
    u32 reg = (addr & 0x0F);
    i64 v = -1;
    //printf("\nDMA READ CH_NUM:%d REG:%d", ch_num, reg);
    switch(ch_num) {
        case 0:
        case 1:
        case 2:
        case 3:
        case 4:
        case 5:
        case 6: {
            auto *ch = &channels[ch_num];
            switch(reg) {
                case 0:
                    v = ch->base_addr;
                    break;
                case 4:
                    v = (ch->block_count << 16) | ch->block_size;
                    break;
                case 8:
                    v = ch->get_control();
                    break;
                default:
                    printf("\nUnimplemented per-channel DMA register: %d %d %08x", ch_num, reg, addr);
                    return 0xFFFFFFFF;
            }
            break; }
        case 7:
            switch(reg) {
                case 0: // DPCR - DMA control 0x1F8010F0:
                    v = control;
                    break;
                case 4: // DICR - DMA interrupt control 0x1F8010F4:
                    v = get_DICR();
                    break;
                default:
                    printf("\nUnimplemented per-channel DMA register read2 %d %d %08x", ch_num, reg, addr);
                    return 0xFFFFFFFF;
            }

        default: break;
    }
    if (v == -1) {
        printf("\nUnhandled DMA read %08x", addr);
    }
    return v;
}

void DMA::reset() {
    for (auto &c : channels) {
        c.dreq_sched = false; c.dreq_sched_id = 0;
        c.chop_sched = false; c.chop_sched_id = 0; c.manual_remaining = 0;
    }
    write(0x1F8010F0, 2, 0x07654321);
}

u32 DMA::get_DICR() {
    u32 v = irq.IC;
    v |= irq.lowother << 7;
    v |= irq.IF << 24;
    v |= irq.IE << 16;
    v |= irq.master_enable << 23;
    v |= (irq.master_enable && (irq.IF & irq.IE)) << 31;
    //printf("\nREAD DICR. %08llx", v);
    return v;
}

void DMA::write(u32 addr, u32 sz, u32 val)
{
    //printf("\nWR DMA addr:%04x sz:%d val:%08x PC:%08x", addr, sz, val, bus->cpu.regs.PC);
    const u32 l3 = addr & 3;
    if (sz < 4) {
        if ((addr >= 0x1F8010F0)) {
            write(addr, 4, val << (8 * l3));
            return;
        }
        printf("\nWARN DMA UNALIGN WRITE! %08x(%d):%08x", addr, sz, val);
        return;
    }
    addr &= 0x1FFFFFFC; // 32-bit read/writes only, force-align (and shift after)
    u32 ch_num = ((addr - 0x80) & 0x70) >> 4;
    u32 reg = (addr & 0x0F);
    //printf("\nDMA CH%d REG%d VAL%08x", ch_num, reg, val);
    u32 ch_activated = 0;
    if (sz < 4) sz = 4;
    switch(ch_num) {
        case 0:
        case 1:
        case 2:
        case 3:
        case 4:
        case 5:
        case 6: {
            auto *ch = &channels[ch_num];
            switch(reg) {
                case 0:
                    //if (ch_num == 0) printf("\nBASE ADDRESS WRITE CH:%d VAL:%08x", ch_num, val);
                    //fflush(stdout);
                    ch->base_addr = val & 0xFFFFFF;
                    //if (ch->base_addr == 0x58124) dbg_break("BAD DMA BASE ADDR", 0);
                    break;
                case 4:
                    ch->block_size = val & 0xFFFF;
                    if (ch->block_size == 0) ch->block_size = 0x10000;
                    ch->block_count = (val >> 16) & 0xFFFF;
                    //if (ch->block_count == 0) ch->block_count = 0x10000;
                    break;
                case 8:
                    ch->set_control(val);
                    break;
                default:
                    printf("\nUnimplemented per-channel DMA register write: %d %d %08x: %08x", ch_num, reg, addr, val);
                    return;
            }
            if (ch->should_trigger()) ch->do_dma();
            else ch->try_dreq();
            break; }
        case 7: // common registers
            switch(reg) {
                case 0: {// DPCR - DMA Control register 0x1F8010F0:
                    control = val;
                    i32 bit = 3;
                    for (u32 ch = 0; ch < 7; ch++) {
                        channels[ch].master_enable = (val >> bit) & 1;
                        bit += 4;
                    }
                    return; }
            case 4: {// DICR - DMA Interrupt register case 0x1F8010F4:
                    irq.master_enable = (val >> 23) & 1;
                    irq.IC = val & 0x7F;
                    irq.lowother = (val >> 7) & 0x7F;
                    u32 to_ack = (val >> 24) & 0b1111111;
                    to_ack ^= 0b1111111; // Invert bits

                    irq.IF &= to_ack;
                    irq.IE = (val >> 16) & 0b1111111;
                    irq.mode = val & 0b1111111;
                    //printf("\nWRITE DICR VAL %08x", val);
                    update_IRQs();
                    //if (get_DICR() == 0) printf("\nNOBBO! PC:%08x", bus->cpu.regs.PC);
                    return; }
                default:
                    printf("\nUnhandled DMA write: %d %d %08x", ch_num, reg, addr);
                    return;
            }
    }
}

void DMA::update_IRQs() {
    u32 old = irq.level;
    irq.level = irq.master_enable && irq.IF;
    if (old != irq.level) {
        bus->set_irq(IRQ_DMA, irq.level);
    }
}

}

void ps1_reg_dma(PS1::core *bus, scheduler_t &s) {
    for (auto &ch : bus->dma.channels) {
        s.register_callback(scheduler_identity(*bus, PS1::PSCB_dma_dreq_0 + ch.num), &ch, &PS1::dma_dreq_service,
            &PS1::dma_dreq_service, &ch.dreq_sched);
        s.register_callback(scheduler_identity(*bus, PS1::PSCB_dma_chop_0 + ch.num), &ch, &PS1::dma_chop_service,
            &PS1::dma_chop_service, &ch.chop_sched);
        s.register_callback(scheduler_identity(*bus, PS1::PSCB_dma_done_0 + ch.num), &ch, &PS1::dma_done_service,
            &PS1::dma_done_service, &ch.done_sched);
        s.register_cancellation_pointer(&ch.dreq_sched_id, &bus->scheduler_device_id, PS1::PSCP_dma_dreq_0 + ch.num);
        s.register_cancellation_pointer(&ch.chop_sched_id, &bus->scheduler_device_id, PS1::PSCP_dma_chop_0 + ch.num);
        s.register_cancellation_pointer(&ch.done_sched_id, &bus->scheduler_device_id, PS1::PSCP_dma_done_0 + ch.num);
    }
}
