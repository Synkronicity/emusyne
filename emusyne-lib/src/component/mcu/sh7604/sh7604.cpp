#include "sh7604.h"
#include "helpers/serialize/serialize.h"

namespace SH7604 {

static u64 cache_bus_read(void *p, u32 a, u8 sz, bool *ok) { return static_cast<core *>(p)->phys_read(a, sz, ok); }
static void cache_bus_write(void *p, u32 a, u8 sz, u64 v, bool *ok) { static_cast<core *>(p)->phys_write(a, sz, v, ok); }
static u64 dmac_bus_read(void *p, u32 a, u8 sz, bool *ok) { return static_cast<core *>(p)->dma_read(a, sz, ok); }
static void dmac_bus_write(void *p, u32 a, u8 sz, u64 v, bool *ok) { static_cast<core *>(p)->dma_write(a, sz, v, ok); }

core::core()
{
    trace.my_cycles = 0;
    trace.ok = false;
    trace.cycles = &trace.my_cycles;
    pp_last_m = pp_last_n = -1;
    do_sh2_decode();
    init_interrupt_struct(interrupt_sources, interrupt_map);
    interrupt_highest_priority = 0;

    divu.cpu = this;

    frt.cpu = this;
    frt.scheduler = &scheduler;

    wdt.cpu = this;
    wdt.scheduler = &scheduler;

    bsc.cpu = this;
    bsc.scheduler = &scheduler;

    sci.cpu = this;

    dmac.cpu = this;

    cache.cpu = this;
    cache.bus_ptr = this;
    cache.bus_read = &cache_bus_read;
    cache.bus_write = &cache_bus_write;

    dmac.bus_ptr = this;
    dmac.bus_read = &dmac_bus_read;
    dmac.bus_write = &dmac_bus_write;

    reset();
}

void core::reset()
{
    regs.VBR = 0;
    regs.PC = 0xA0000000;
    regs.GBR = 0;
    regs.SR_set(regs.SR_get() | (0xFu << 4));
    update_irq_line();

    cache.reset();
    divu.reset();
    frt.reset();
    dmac.reset();
    sci.reset();
    wdt.reset();
    bsc.reset();
    master_cycles = 0;
    sh2_clk = 0;
    ma_until = 0;
    wb_until = 0;
    mm_until = 0;
    mm_res_until = 0;
    st_until = 0;
    wb_reg = -1;
    ma_this = false;
    resume_blk = nullptr;
    for (auto &b : ubc) b = 0;

    if (ext_bus.read32) {
        bool ok = true;
        regs.PC = static_cast<u32>(phys_read(0x00000000, 4, &ok));
        regs.R[15] = static_cast<u32>(phys_read(0x00000004, 4, &ok));
    }
}

void core::serialize(serialized_state &state)
{
#define S(x) Sadd(state, &(x), sizeof(x))
    S(master_cycles);
    S(regs);
    S(cycles);
    S(waitstates);
    S(sh2_clk);
    S(ma_until);
    S(wb_until);
    S(mm_until);
    S(mm_res_until);
    S(st_until);
    S(wb_reg);
    S(pp_last_m);
    S(pp_last_n);
    S(interrupt_sources);
    S(in_delay_slot);
    S(delay_pc);
    S(interrupt_highest_priority);
    S(irq_pending);
    S(ubc);
    for (u32 i = 0; i < SH2I_NUM; i++) {
        u8 idx = static_cast<u8>(interrupt_map[i] - &interrupt_sources[0]);
        Sadd(state, &idx, sizeof(idx));
    }
    S(cache);
    S(divu);
    S(frt);
    S(dmac);
    S(sci);
    S(wdt);
    S(bsc);
#undef S
}

void core::deserialize(serialized_state &state)
{
#define L(x) Sload(state, &(x), sizeof(x))
    L(master_cycles);
    L(regs);
    L(cycles);
    L(waitstates);
    L(sh2_clk);
    L(ma_until);
    L(wb_until);
    L(mm_until);
    L(mm_res_until);
    L(st_until);
    L(wb_reg);
    L(pp_last_m);
    L(pp_last_n);
    L(interrupt_sources);
    L(in_delay_slot);
    L(delay_pc);
    L(interrupt_highest_priority);
    L(irq_pending);
    L(ubc);
    for (u32 i = 0; i < SH2I_NUM; i++) {
        u8 idx = 0; Sload(state, &idx, sizeof(idx));
        interrupt_map[i] = &interrupt_sources[idx];
    }
#undef L
    auto cache_cpu = cache.cpu; auto cache_bp = cache.bus_ptr; auto cache_br = cache.bus_read; auto cache_bw = cache.bus_write;
    Sload(state, &cache, sizeof(cache)); cache.cpu = cache_cpu; cache.bus_ptr = cache_bp; cache.bus_read = cache_br; cache.bus_write = cache_bw;
    cache.drop_blocks();
    resume_blk = nullptr;
    auto divu_cpu = divu.cpu; Sload(state, &divu, sizeof(divu)); divu.cpu = divu_cpu;
    auto frt_cpu = frt.cpu; auto frt_sch = frt.scheduler; Sload(state, &frt, sizeof(frt)); frt.cpu = frt_cpu; frt.scheduler = frt_sch;
    auto dmac_cpu = dmac.cpu; auto dmac_bp = dmac.bus_ptr; auto dmac_br = dmac.bus_read; auto dmac_bw = dmac.bus_write;
    Sload(state, &dmac, sizeof(dmac)); dmac.cpu = dmac_cpu; dmac.bus_ptr = dmac_bp; dmac.bus_read = dmac_br; dmac.bus_write = dmac_bw;
    dmac.channels[0].dmac = &dmac; dmac.channels[1].dmac = &dmac;
    auto sci_cpu = sci.cpu; auto sci_peer = sci.peer; Sload(state, &sci, sizeof(sci)); sci.cpu = sci_cpu; sci.peer = sci_peer;
    auto wdt_cpu = wdt.cpu; auto wdt_sch = wdt.scheduler; Sload(state, &wdt, sizeof(wdt)); wdt.cpu = wdt_cpu; wdt.scheduler = wdt_sch;
    auto bsc_cpu = bsc.cpu; auto bsc_sch = bsc.scheduler; auto bsc_master = bsc.is_master; Sload(state, &bsc, sizeof(bsc)); bsc.cpu = bsc_cpu; bsc.scheduler = bsc_sch; bsc.is_master = bsc_master;
}

void core::wire_peripheral_clocks(scheduler_t *sched, u32 mul, u32 div)
{
    frt.scheduler = sched; frt.mclk_mul = mul; frt.mclk_div = div;
    wdt.scheduler = sched; wdt.mclk_mul = mul; wdt.mclk_div = div;
    bsc.scheduler = sched; bsc.mclk_mul = mul; bsc.mclk_div = div;
}

void core::reschedule_from_state()
{
    frt.reschedule();
    wdt.reschedule();
    bsc.reschedule();
}

u64 core::phys_read(u32 phys, u8 sz, bool *success)
{
    switch (sz) {
        case 1: return phys_read<1, false>(phys, success);
        case 2: return phys_read<2, false>(phys, success);
        default: return phys_read<4, false>(phys, success);
    }
}

void core::phys_write(u32 phys, u8 sz, u64 val, bool *success)
{
    switch (sz) {
        case 1: phys_write<1, false>(phys, val, success); return;
        case 2: phys_write<2, false>(phys, val, success); return;
        default: phys_write<4, false>(phys, val, success); return;
    }
}

u64 core::dma_read(u32 addr, u8 sz, bool *success)
{
    switch (addr >> 29) {
        case 0: case 1: case 5: return phys_read(addr, sz, success);
        case 7: return io_read(addr, sz, success);
        default: return bus_read(addr, sz, success, false);
    }
}

void core::dma_write(u32 addr, u8 sz, u64 val, bool *success)
{
    switch (addr >> 29) {
        case 0: case 1: case 5: phys_write(addr, sz, val, success); return;
        case 7: io_write(addr, sz, val, success); return;
        default: bus_write(addr, sz, val, success); return;
    }
}

u64 core::io_read(u32 addr, u8 sz, bool *success)
{
    if (addr == 0xFFFFFE92 || addr == 0xFFFFFE93) return cache.read_ccr();
    else if (addr >= 0xFFFFFE00 && addr <= 0xFFFFFE05) return sci.read(addr, sz, success);
    else if (addr >= 0xFFFFFE10 && addr <= 0xFFFFFE1F) return frt.read(addr, sz, success);
    else if (addr >= 0xFFFFFE80 && addr <= 0xFFFFFE83) return wdt.read(addr, sz, success);
    else if (addr >= 0xFFFFFF00 && addr <= 0xFFFFFF1F && addr != 0xFFFFFF0C) return divu.read(addr, sz, success);
    else if ((addr >= 0xFFFFFF40 && addr <= 0xFFFFFF49) || (addr >= 0xFFFFFF60 && addr <= 0xFFFFFF79)) return ubc_read(addr, sz);
    else if ((addr >= 0xFFFFFF80 && addr <= 0xFFFFFF9F) || addr == 0xFFFFFFB0) return dmac.read(addr, sz, success);
    else if (addr >= 0xFFFFFFE0) return bsc.read(addr, sz, success);
    return ma_read(addr, sz, success);
}

void core::io_write(u32 addr, u8 sz, u64 val, bool *success)
{
    bool ok = true;

    if (addr == 0xFFFFFE92 || addr == 0xFFFFFE93) return cache.write_ccr(static_cast<u8>(val));
    else if (addr >= 0xFFFFFE00 && addr <= 0xFFFFFE05) return sci.write(addr, sz, val, success);
    else if (addr >= 0xFFFFFE10 && addr <= 0xFFFFFE1F) return frt.write(addr, sz, val, success);
    else if (addr >= 0xFFFFFE80 && addr <= 0xFFFFFE83) return wdt.write(addr, sz, val, success);
    else if (addr >= 0xFFFFFF00 && addr <= 0xFFFFFF1F && addr != 0xFFFFFF0C) return divu.write(addr, sz, val, success);
    else if ((addr >= 0xFFFFFF40 && addr <= 0xFFFFFF49) || (addr >= 0xFFFFFF60 && addr <= 0xFFFFFF79)) return ubc_write(addr, sz, val);
    else if ((addr >= 0xFFFFFF80 && addr <= 0xFFFFFF9F) || addr == 0xFFFFFFB0) return dmac.write(addr, sz, val, success);
    else if (addr >= 0xFFFFFFE0) return bsc.write(addr, sz, val, success);
    ma_write(addr, sz, val, success);
}

u64 core::bus_read(u32 addr, u8 sz, bool *success, bool is_fetch)
{
    switch (sz) {
        case 1: return bus_read<1, false>(addr, success, is_fetch);
        case 2: return bus_read<2, false>(addr, success, is_fetch);
        default: return bus_read<4, false>(addr, success, is_fetch);
    }
}

void core::bus_write(u32 addr, u8 sz, u64 val, bool *success)
{
    switch (sz) {
        case 1: bus_write<1, false>(addr, val, success); return;
        case 2: bus_write<2, false>(addr, val, success); return;
        default: bus_write<4, false>(addr, val, success); return;
    }
}

}
