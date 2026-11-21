#include <chrono>

#include "dc_bus.h"
#include "fastmem/dc_fastmem.h"
#include "dc_debugger.h"
#include "helpers/debugger/gdbstub.h"


namespace DREAMCAST {

[[maybe_unused]] static inline u64 dbg_now_ns() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()) .count());
}

// Per-block host-ns timing in run_block feeds only the cpu frame-timing breakdown. It reads the
// host clock TWICE per block, and the scheduler caps blocks at max_block_size=300 cycles -> ~22k clock
// reads/frame. ~3% on macOS but can ~2x the frame on Windows, where
// std::chrono::steady_clock -> QueryPerformanceCounter + a ticks->ns 64-bit divide is far costlier
// taxed the very benchmark it fed). OFF by default; flip to 1 only when you want the subsystem split.
#ifndef DC_SUBSYS_TIMING
#define DC_SUBSYS_TIMING 0
#endif

template<u8 sz, bool do_debug>
static u64 cpu_read(void *ptr, u32 addr) {
    auto *th = static_cast<core *>(ptr);
    return th->mainbus_read<sz, do_debug>(addr);
}

template<u8 sz, bool do_debug>
static void cpu_write(void *ptr, u32 addr, u64 val) {
    auto *th = static_cast<core *>(ptr);
    th->mainbus_write<sz, do_debug>(addr, val);
}

template<bool do_debug>
static u32 cpu_fetch_ins(void *ptr, u32 addr) {
    return cpu_read<2, do_debug>(ptr, addr);
}

static void dc_sq_flush_ram(void *ptr, u32 naddr, const u8 *sq) {
    auto *th = static_cast<core *>(ptr);
    SH4::sh4_ram_wr(th->RAM, naddr & 0xFF'FFFF, sq, 32);
    if (th->cpu.cached_mode) th->cpu.dma_wrote_code(naddr & 0xFF'FFFF, 32);
}

static void dc_sq_flush_pvr(void *ptr, u32 naddr, const u8 *sq) {
    auto *th = static_cast<core *>(ptr);
    if ((naddr & 0x01FF'FFE0) < 0x0080'0000) {
        th->holly.ta_fifo_burst32(sq);
        return;
    }
    for (u32 i = 0; i < 8; i++)
        th->mainbus_write<4, false>(naddr + (i << 2), *reinterpret_cast<const u32 *>(sq + (i << 2)));
}

static bool dc_sq_flush_phys(void *ptr, u32 naddr, const u8 *sq) {
    auto *th = static_cast<core *>(ptr);
    u32 addr = naddr & 0x1FFF'FFFF;
    if (static_cast<u32>(addr - 0x0C00'0000u) < 0x0400'0000u) {
        SH4::sh4_ram_wr(th->RAM, addr & 0xFF'FFFF, sq, 32); // 16MB main RAM, mirrored across 0x0C-0x0F
        if (th->cpu.cached_mode) th->cpu.dma_wrote_code(addr & 0xFF'FFFF, 32);
        return true;
    }
    if (static_cast<u32>(addr - 0x1000'0000u) < 0x0400'0000u) {
        dc_sq_flush_pvr(ptr, addr, sq);
        return true;
    }
    return false;
}

static void dc_sq_select(void *ptr, u8 sq, u32 qacr) {
    auto *th = static_cast<core *>(ptr);
    u32 area = qacr >> 2; // naddr[28:26]: 3 = RAM, 4 = PVR; else generic
    th->cpu.sq_flush[sq] = area == 3 ? &dc_sq_flush_ram
                         : area == 4                  ? &dc_sq_flush_pvr
                                     : nullptr;
}

void core::pause_cpu_for(u32 num) {
    cpu_pause_cycles += num;
}

template<bool do_debug>
static void sch_run_block(void *bound_ptr, u64 num, u64 current_clock, u32 jitter)
{
    auto *th = static_cast<core *>(bound_ptr);
    th->run_block<do_debug>(num);
}

template<bool do_debug>
void core::run_block(u64 num) {
    i32 n = static_cast<i32>(num);
    n -= cpu_pause_cycles;
    cpu_pause_cycles = 0;
    cpu.regs.FPSCR_update(0, 0); // re-assert the SH4 rounding mode each run slice: the host FPCR is a
    // (Over/underclock now scales the SH4 timing charge directly -- see core::clk_charge / sh4_clock_pct --
    //  which works in both directions; the old <1.0-only instruction-skip that assumed IPC=1.0 is gone.)
#if DC_SUBSYS_TIMING
    u64 _t0 = dbg_now_ns();
#endif
    if constexpr (!do_debug) {
        if (cpu.cached_mode) {
#if DC_SUBSYS_TIMING
            dbg_run_cached += static_cast<u64>(n);
#endif
            cpu.run_cycles_cached(n);
#if DC_SUBSYS_TIMING
            dbg_t_sh4 += dbg_now_ns() - _t0;
#endif
            return;
        }
    }
#if DC_SUBSYS_TIMING
    dbg_run_slow += static_cast<u64>(n);
#endif
    cpu.run_cycles<do_debug>(n);
#if DC_SUBSYS_TIMING
    dbg_t_sh4 += dbg_now_ns() - _t0;
#endif
}

template void core::run_block<false>(u64 num);
template void core::run_block<true>(u64 num);

static u32 read_trace_cpu(void *ptr, u32 addr, u8 sz)
{
    auto *th = static_cast<core *>(ptr);
    switch (sz) {
        case 1: return th->mainbus_read<1, false>(addr);
        case 2: return th->mainbus_read<2, false>(addr);
        case 4: return th->mainbus_read<4, false>(addr);
        case 8: return th->mainbus_read<8, false>(addr);
    }
    NOGOHERE;
}

u64 core::read_io_g2(u32 addr, u8 sz, bool *success) {
    return g2.read_io(addr, sz, success);
}

void core::write_io_g2(u32 addr, u8 sz, u64 val, bool *success) {
    g2.write_io(addr, sz, val, success); ;
}

static void aica_irq(void *ptr, bool is_true) {
    // Raise OR lower the Holly AICA->SH4 line, but only touch it when the current state disagrees with
    // the requested one -- matches Flycast UpdateSh4Ints. This
    // keeps the recalc cost to actual edges, while still lowering on MCIPD-clear so the
    // SCPU doorbell no longer storms the SH4. hirq_aica = holly_ext|1 -> SB_ISTEXT bit 1.
    auto *th = static_cast<core *>(ptr);
    bool cur = (th->sb.io.SB_ISTEXT.u >> 1) & 1;
    if (is_true) { if (!cur) th->sb.raise_interrupt(HOLLY::hirq_aica, -1); }
    else { if (cur) th->sb.lower_interrupt(HOLLY::hirq_aica); }
}
    
core::core() :
    scheduler(&master_cycles),
    cpu(&scheduler, &master_cycles),
    holly(this),
    maple(this),
    g2(this),
    gdrom(this),
    aica(&scheduler, &master_cycles)
{
    has.load_BIOS = true;
    has.max_loaded_files = 0;
    has.max_loaded_folders = 0;
    has.save_state = false;
    has.set_audio_ring = true;

    scheduler.max_block_size = 300;
    scheduler.run.func[0] = &sch_run_block<false>;
    scheduler.run.func[1] = &sch_run_block<true>;
    scheduler.run.ptr = this;

    cpu.mptr = this;
    cpu.read8 = &cpu_read<1, false>;
    cpu.read16 = &cpu_read<2, false>;
    cpu.read32 = &cpu_read<4, false>;
    cpu.read64 = &cpu_read<8, false>;
    cpu.write8 = &cpu_write<1, false>;
    cpu.write16 = &cpu_write<2, false>;
    cpu.write32 = &cpu_write<4, false>;
    cpu.write64 = &cpu_write<8, false>;
    cpu.fetch_ins = &cpu_fetch_ins<false>;

    cpu.read8_debug = &cpu_read<1, true>;
    cpu.read16_debug = &cpu_read<2, true>;
    cpu.read32_debug = &cpu_read<4, true>;
    cpu.read64_debug = &cpu_read<8, true>;
    cpu.write8_debug = &cpu_write<1, true>;
    cpu.write16_debug = &cpu_write<2, true>;
    cpu.write32_debug = &cpu_write<4, true>;
    cpu.write64_debug = &cpu_write<8, true>;
    cpu.fetch_ins_debug = &cpu_fetch_ins<true>;
    cpu.sq_select = &dc_sq_select;
    cpu.sq_flush_phys = &dc_sq_flush_phys;
    cpu.mmu_relayout = [](void *ctx) { static_cast<core *>(ctx)->host_memory.relayout_mmu(); };
    cpu.mmu_relayout_ctx = this;

    aica.ext_irq = &aica_irq;
    aica.ext_irq_ptr = this;

    snprintf(label, sizeof(label), "Dreamcast");
    jsm_debug_read_trace dt;
    dt.read_trace_arm = &read_trace_cpu;
    dt.ptr = this;
    cpu.setup_tracing(dt, &master_cycles);

    described_inputs = false;

    RAM = calloc(1, 0x1000000);
    cpu.ram_base = static_cast<u8 *>(RAM);
    setup_mmap();
}

core::~core() {
    // Stop the async compile workers BEFORE tearing down the fastmem/host-MMU RAM they read via ram_at:
    // the SH4 core (cpu) is a member, so ITS destructor (which stops async) runs AFTER this body -- too
    // late, teardown_mmu would already have unmapped the shared RAM backing out from under an in-flight worker.
    cpu.stop_async_jit();
    gdb_va_translate_release(&cpu);
    if (cpu.fastmem_base) dc_fastmem::teardown(cpu.fastmem_base);
    else if (cpu.mmu_win_base) dc_fastmem::teardown_mmu();
    else if (RAM) free(RAM);
    RAM = nullptr;
}
}
