#include <ctime>
#include <cmath>
#include <algorithm>
#include <chrono>

#include "helpers/multisize_memaccess.h"
#include "helpers/setbits.h"

#include "dc_aica.h"
#include "../dc_bus.h"
#include "system/dreamcast/dc_diag.h"
#include "../dc_debugger.h"

#include <cstdlib>
#include <cstring>
#include <deque>

#if DC_EVCOUNT
extern u64 g_ev_total, g_sh4_segments;
#endif
#if DC_ARM_INS
namespace DREAMCAST { extern u64 g_aica_dma_runs; }
#endif

namespace AICA {
#if DC_LOCKSTEP_DIAG
std::deque<u32> g_rtc_fifo;
i32 g_rtc_replay = 0;
u32 rtc_fifo(u32 live) {
    if (g_rtc_replay == 1) { g_rtc_fifo.push_back(live); return live; }
    if (g_rtc_replay == 2 && !g_rtc_fifo.empty()) { u32 v = g_rtc_fifo.front(); g_rtc_fifo.pop_front(); return v; }
    return live;
}

void rtc_fifo_record() { g_rtc_replay = 1; g_rtc_fifo.clear(); }
void rtc_fifo_replay() { g_rtc_replay = 2; }
#endif
void timer::tick() {
    // AICA timer: an 8-bit count; the interrupt fires when the count overflows 0xFF->0x00.
    if (--c_step == 0) {
        c_step = m_step;
        regs.TIM++;
        if (regs.TIM == 0)
            bus->raise_interrupt(6 + num);
    }
}

void timer::write(u16 val, u8 bnum) {
    if (!bnum) {
        regs.TIM = val & 0xFF;
    }
    else {
        regs.CTL = val & 7;
        u32 n_step = 1u << regs.CTL;
        if (n_step != m_step) { m_step = n_step; c_step = static_cast<s32>(m_step); }
    }
}

u16 timer::read(u8 bnum) {
    if (!bnum) return regs.TIM;
    return regs.CTL;
}

void core::schedule_first() {



    timing.next_audio_cycle = timing.next_rtc_cycle = 0;
    timing.next_block_cycle = 0;
    if (!arm_fold && !regs.ARMRST) schedule_next_cpu_tick();
    schedule_next_rtc_tick();
    schedule_next_audio_tick();
}

void core::recalc_interrupts_sh4() {
    u32 interrupt_out = (regs.MC_IE & regs.MC_IF) != 0;
    ext_irq(ext_irq_ptr, interrupt_out != 0);
    old_interrupt_out = interrupt_out;
}

void core::recalc_interrupts_arm() {
    if (irq.IE & irq.IF) {
        for (u32 i = 0; i < 11; i++) {
            u32 bit = 1 << i;
            if (irq.IE & irq.IF & bit) {
                u32 sci_idx = i < 7 ? i : 7;
                u32 b0 = (regs.SCILV0 >> sci_idx) & 1;
                u32 b1 = (regs.SCILV1 >> sci_idx) & 1;
                u32 b2 = (regs.SCILV2 >> sci_idx) & 1;
                regs.INTREQ &= ~7;
                regs.INTREQ |= b0 | (b1 << 1) | (b2 << 2);
                break;
            }
        }
        cpu.regs.FIQ_line = true;
    }
    else {
        regs.INTREQ &= ~7;
        cpu.regs.FIQ_line = false;
    }
}

void core::raise_interrupt(int num) {
    u32 bit = 1 << num;
    irq.IF |= bit;
    regs.MC_IF |= bit;

    recalc_interrupts_arm();
    recalc_interrupts_sh4();
}

#ifndef DC_SUBSYS_TIMING
#define DC_SUBSYS_TIMING 0
#endif
#if DC_SUBSYS_TIMING
static inline u64 dbg_now_ns() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch()) .count());
}
#endif

#if DC_EVCOUNT
u64 g_ev_audio = 0, g_ev_cpu = 0, g_ev_rtc = 0;
#endif
template<bool do_debug>
static void sch_cpu_tick(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
#if DC_EVCOUNT
    g_ev_cpu++;
#endif
#if DC_SUBSYS_TIMING
    u64 t0 = dbg_now_ns(); th->cpu_tick<do_debug>(); th->dbg_t_arm += dbg_now_ns() - t0;
#else
    th->cpu_tick<do_debug>();
#endif
}

static void sch_rtc_tick(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
#if DC_EVCOUNT
    g_ev_rtc++;
#endif
    th->rtc_tick();
}

template<bool do_debug>
static void sch_audio_tick(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto *th = static_cast<core *>(ptr);
#if DC_EVCOUNT
    g_ev_audio++;
#endif
#if DC_SUBSYS_TIMING
    u64 t0 = dbg_now_ns(); th->audio_tick<do_debug>(); th->dbg_t_snd += dbg_now_ns() - t0;
#else
    th->audio_tick<do_debug>();
#endif
}

void core::pause_cpu() {
    cpu_paused = true;
    if (!timing.cpu_still_sched) return;
    deschedule_cpu();
    cpu_paused = true;
    timing.cpu_surplus = static_cast<i64>(timing.next_block_cycle) - static_cast<i64>(*master_clock * ARM_TSCALE);
    if (timing.cpu_surplus < 0) timing.cpu_surplus = 0;
}

void core::unpause_cpu() {
    cpu_paused = false;
    if (timing.cpu_still_sched || regs.ARMRST) return;

    timing.next_block_cycle = *master_clock * ARM_TSCALE + static_cast<u64>(timing.cpu_surplus);
    schedule_next_cpu_tick();
}

void core::schedule_next_cpu_tick() {
    timing.cpu_sched_id = scheduler->only_add_abs(timing.next_block_cycle / ARM_TSCALE, 0, this, &sch_cpu_tick<false>, &sch_cpu_tick<true>,
                                                &timing.cpu_still_sched);
}

void core::schedule_next_rtc_tick() {
    scheduler->only_add_abs(timing.next_rtc_cycle, 0, this, &sch_rtc_tick, nullptr);
    timing.next_rtc_cycle += timing.rtc_divisor;
}

void core::schedule_next_audio_tick() {
    scheduler->only_add_abs(timing.next_audio_cycle, 0, this, &sch_audio_tick<false>, &sch_audio_tick<true>, nullptr);
    timing.next_audio_cycle += timing.audio_divisor * (audio_batch ? audio_batch : 1);
}

void core::try_dma() {
    // TODO: this
    // just DMA reg->RAM or vice versa,
    // and set the correct IF bit
}

static constexpr u32 mszmask[9] = { 0, 0xF'FFFF, 0xF'FFFE, 0, 0xF'FFFC, 0, 0, 0, 0xF'FFF8 };

u64 core::read_reg8(u32 addr, bool *success) {
    if ((addr & 3) > 1) return 0;
    if (addr < 0x80'2000) {
        return channels[getbits<7, 12>(addr)].read_reg8(addr & 0x7F, success);
    }
    if (addr < 0x80'2048) { // DSP-out mixer block: EFREG0-15 + EXTS0/1, TWO bytes each -- 0x2044's
        return addr & 1 ? regs.DSP_OUT_1[(addr >> 2) & 0x1F].EFSDL :  regs.DSP_OUT_1[(addr >> 2) & 0x1F].EFPAN;
    }
    u32 v = 0;
    switch (addr) {
        case 0x0080'2800:
            setbits<0, 3>(v, regs.MVOL);
            setbits<4, 7>(v, regs.VER);
            return v;
        case 0x0080'2801:
            setbit<0>(v, regs.DAC18B);
            setbit<1>(v, regs.MEM8MB);
            setbit<7>(v, regs.MONO);
            return v;
        case 0x0080'2804: return getbits<11, 18>(regs.RBP);
        case 0x0080'2805:
            setbits<0, 3>(v, getbits<19, 22>(regs.RBP));
            setbits<5, 6>(v, regs.RBL);
            setbit<7>(v, regs.TSTB0);
            return v;
        case 0x0080'2808: return 0;
        case 0x0080'2809: return 0;
        case 0x0080'280C: return 0;
        case 0x0080'280D:
            setbits<0, 5>(v, regs.MSLC);
            setbit<6>(v, regs.AFSET);
            return v;
        case 0x0080'2810: return getbyte<0>(channels[regs.MSLC].regs.EGC);
        case 0x0080'2811: {
            auto &c = channels[regs.MSLC];
            setbits<0, 4>(v, getbits<8, 12>(c.regs.EGC));
            setbits<5, 6>(v, c.regs.SGC);
            setbit<7>(v, c.regs.LP);
            c.regs.LP = 0; // LP (loop-end) status is READ-TO-CLEAR (Flycast sgc_if.cpp: looped=0 after read at
            return v;
        }
        case 0x0080'2814: return getbyte<0>(channels[regs.MSLC].adpcm.sample_num);
        case 0x0080'2815: return getbyte<1>(channels[regs.MSLC].adpcm.sample_num);

        case 0x0080'2880:
            setbits<0, 3>(v, regs.MRWINH);
            setbit<4>(v, regs.TSTB0);
            setbits<5, 7>(v, regs.TSCD);
            return v;
        case 0x0080'2881:
            setbits<1, 7>(v, getbits<16, 22>(regs.DMEA));
            return v;
        case 0x0080'2884: return getbyte<0>(regs.DMEA);
        case 0x0080'2885: return getbyte<1>(regs.DMEA);
        case 0x0080'2888: return regs.DRGA << 1;
        case 0x0080'2889:
            setbits<0, 6>(v, getbits<8, 14>(regs.DRGA));
            setbit<7>(v, regs.DGATE);
            return v;
        case 0x0080'288C:
            setbits<1, 7>(v, getbits<1, 7>(regs.DLG));
            setbit<0>(v, regs.DEXE);
            return v;
        case 0x0080'288D:
            setbits<0, 6>(v, getbits<8, 14>(regs.DLG));
            setbit<7>(v, regs.DDIR);
            return v;
        case 0x0080'2890: return timers[0].read(0);
        case 0x0080'2891: return timers[0].read(1);
        case 0x0080'2894: return timers[1].read(0);
        case 0x0080'2895: return timers[1].read(1);
        case 0x0080'2898: return timers[2].read(0);
        case 0x0080'2899: return timers[2].read(1);
        case 0x0080'289C: return getbyte<0>(irq.IE);
        case 0x0080'289D: return getbyte<1>(irq.IE);
        case 0x0080'28A0: return getbyte<0>(irq.IF);
        case 0x0080'28A1: return getbyte<1>(irq.IF);
        case 0x0080'28A4: return getbyte<0>(irq.IF);
        case 0x0080'28A5: return getbyte<1>(irq.IF);
        case 0x0080'28A8: return getbyte<0>(regs.SCILV0);
        case 0x0080'28A9: return getbyte<1>(regs.SCILV0);
        case 0x0080'28AC: return getbyte<0>(regs.SCILV1);
        case 0x0080'28AD: return getbyte<1>(regs.SCILV1);
        case 0x0080'28B0: return getbyte<0>(regs.SCILV2);
        case 0x0080'28B1: return getbyte<1>(regs.SCILV2);
        case 0x0080'28B4: return getbyte<0>(regs.MC_IE);
        case 0x0080'28B5: return getbyte<1>(regs.MC_IE);
        case 0x0080'28B8: return getbyte<0>(regs.MC_IF);
        case 0x0080'28B9: return getbyte<1>(regs.MC_IF);
        case 0x0080'28BC: return getbyte<0>(regs.MC_IF);
        case 0x0080'28BD: return getbyte<1>(regs.MC_IF);

        case 0x0080'2C00: return regs.ARMRST;
        case 0x0080'2C01: return regs.VREG;
        case 0x0080'2D00: return regs.INTREQ;
        case 0x0080'2D01: return 0;
        case 0x0080'2D04: return regs.INTREQ;
        case 0x0080'2D05: return regs.INTREQ;
        case 0x0081'0000: {
            u32 value = rtc.counter;
#if DC_LOCKSTEP_DIAG
            value = rtc_fifo(value);
#endif
            return getbyte<2>(value);
        }
        case 0x0081'0001: {
            u32 value = rtc.counter;
#if DC_LOCKSTEP_DIAG
            value = rtc_fifo(value);
#endif
            return getbyte<3>(value);
        }
        case 0x0081'0004: {
            u32 value = rtc.counter;
#if DC_LOCKSTEP_DIAG
            value = rtc_fifo(value);
#endif
            return getbyte<0>(value);
        }
        case 0x0081'0005: {
            u32 value = rtc.counter;
#if DC_LOCKSTEP_DIAG
            value = rtc_fifo(value);
#endif
            return getbyte<1>(value);
        }
        case 0x0081'0008: return rtc.enable_write;
        case 0x0081'0009: return 0;
    }
#define DSPA(a,b) if ((addr >= (a)) && (addr <= (b))) { u32 n = (addr - (a)) >> 2;
    DSPA(0x0080'3000, 0x0080'31FF)
        return getbyte(dsp.COEF[n], addr & 1); // DSP uses COEF>>3
    }
    DSPA(0x0080'3200, 0x0080'32FF)
        return getbyte(dsp.MADRS[n], addr & 1);
    }
    DSPA(0x0080'3400, 0x0080'3BFF)
    // n = addr >> 2
    // n & 3 is MPRO portion
    // n >> 2 is MPRO num
        u64 ve = dsp.MPRO[n >> 2];
        switch (n & 3) {
            case 0: return getbyte(ve >> 48, addr & 1);
            case 1: return getbyte((ve >> 32) & 0xFFFF, addr & 1);
            case 2: return getbyte((ve >> 16) & 0xFFFF, addr & 1);
            case 3: return getbyte(ve & 0xFFFF, addr & 1);
        }
    }

    DSPA(0x0080'4000, 0x0080'43FF)
        v = dsp.TEMP[n >> 1];
        switch (n & 1) {
            case 0: return getbyte(v & 0xFF, addr & 1);
            case 1: return getbyte(v >> 8, addr & 1);
        }
    }

    DSPA(0x0080'4400, 0x0080'44FF)
        v = dsp.MEMS[n >> 1];
        switch (n & 1) {
            case 0: return getbyte(v & 0xFF, addr & 1);
            case 1: return getbyte(v >> 8, addr & 1);
        }
    }

    DSPA(0x0080'4500, 0x0080'457F)
        v = dsp.MIXS[n >> 1];
        switch (n & 1) {
            case 0: return getbyte(v & 0xF, addr & 1);
            case 1: return getbyte(v >> 4, addr & 1);
        }
    }

    DSPA(0x0080'4580, 0x0080'45BF)
        return getbyte(dsp.EFREG[n], addr & 1);
    }

    DSPA(0x0080'45C0, 0x0080'45C7)
        return getbyte(dsp.EXTS[n], addr & 1);
    }
#undef DSPA
    *success = false;
    return 0;
}

void core::deschedule_cpu() {
    if (timing.cpu_still_sched) {
        scheduler->delete_if_exist(timing.cpu_sched_id);
    }
}

void core::write_reg8(u32 addr, u16 val, bool *success) {
    // Eachc hannel is 0x80 long
    // so bits 00..7F are the reg # so bits 0-6
    //
    if ((addr & 3) > 1) return;
    if (addr < 0x80'2000) {
        channels[getbits<7, 12>(addr)].write_reg8(addr & 0x7F, val, success);
        return;
    }
    if (addr < 0x80'2048) { // the block's last byte is EXTS1's EFSDL at 0x2045
        if (addr & 1) regs.DSP_OUT_1[(addr >> 2) & 0x1F].EFSDL = val & 0x1F;
        else regs.DSP_OUT_1[(addr >> 2) & 0x1F].EFPAN = val & 0x1F;;
        return;
    }
    switch (addr) {
        case 0x0080'2800:
            regs.MVOL = getbits<0, 3>(val);
            regs.VER = getbits<4, 7>(val);
            return;
        case 0x0080'2801:
            regs.DAC18B = getbit<0>(val);
            regs.MEM8MB = getbit<1>(val);
            regs.MEM8MB = 0;
            regs.MONO = getbit<7>(val);
            return;
        case 0x0080'2804:
            setbits<11, 18>(regs.RBP, val);
            return;
        case 0x0080'2805:
            setbits<19, 22>(regs.RBP, getbits<0, 3>(val));
            regs.RBL = getbits<5, 6>(val);
            regs.TSTB0 = getbit<7>(val);
            return;
        case 0x0080'2808: return; //regs.MIBUF = val & 0xFF; return;
        case 0x0080'2809:
            return;
        case 0x0080'280C:
            return;
        case 0x0080'280D:
            regs.MSLC = getbits<0, 5>(val);
            regs.AFSET = getbit<6>(val);
            return;
        case 0x0080'2810: setbyte<0>(channels[regs.MSLC].regs.EGC, val); return;
        case 0x0080'2811: {
            auto &c = channels[regs.MSLC];
            setbits<8, 12>(c.regs.EGC, getbits<0,4>(val));
            c.regs.SGC = getbits<5, 6>(val);
            c.regs.LP = getbit<7>(val);
            return;
        }

        case 0x0080'2814:
        case 0x0080'2815: {
            auto &c = channels[regs.MSLC];
            printf("\nWARN TRY TO WRITE SAMPLE POS??");
            return;
        }

        case 0x0080'2880:
            regs.MRWINH = getbits<0, 3>(val);
            regs.TSTB0 = getbit<4>(val);
            regs.TSCD = getbits<5, 7>(val);
            return;
        case 0x0080'2881: setbits<16, 22>(regs.DMEA, getbits<1, 7>(val)); return;
        case 0x0080'2884: setbyte<0>(regs.DMEA, val); return;
        case 0x0080'2885: setbyte<1>(regs.DMEA, val); return;
        case 0x0080'2888: setbits<1, 7>(regs.DRGA, getbits<1, 7>(val));
        case 0x0080'2889:
            setbits<8, 14>(regs.DRGA, getbits<0, 6>(val));
            regs.DGATE = getbit<7>(val);
            return;
        case 0x0080'288C:
            setbits<1, 7>(regs.DLG, getbits<1, 7>(val));
            regs.DEXE = getbit<0>(val);
            try_dma();
            return;
        case 0x0080'288D:
            setbits<8, 14>(regs.DLG, getbits<0, 6>(val));
            regs.DDIR = getbit<7>(val);
            return;
        case 0x0080'2890: timers[0].write(val, 0); return;
        case 0x0080'2891: timers[0].write(val, 1); return;
        case 0x0080'2894: timers[1].write(val, 0); return;
        case 0x0080'2895: timers[1].write(val, 1); return;
        case 0x0080'2898: timers[2].write(val, 0); return;
        case 0x0080'2899: timers[2].write(val, 1); return;
        case 0x0080'289C: setbits<0, 7>(irq.IE, val); recalc_interrupts_arm(); DC_DIAGF("\nLOW for IRQ IE: %02x", val); return;
        case 0x0080'289D: setbits<8, 10>(irq.IE, getbits<0, 2>(val)); recalc_interrupts_arm(); DC_DIAGF("\nHI for IRQ IE: %02x", val); return;
        case 0x0080'28A0: irq.IF |= val & 0b100000; recalc_interrupts_arm(); return;
        case 0x0080'28A1: return;
        case 0x0080'28A4: irq.IF &= (val & 0xFF) ^ 0x7FF; recalc_interrupts_arm(); return;
        case 0x0080'28A5: irq.IF &= ((val << 8) & 0x700) ^ 0x7FF; recalc_interrupts_arm(); return;
        case 0x0080'28A8: setbyte<0>(regs.SCILV0, val); recalc_interrupts_arm(); return;
        case 0x0080'28A9: setbits<8, 10>(regs.SCILV0, getbits<0, 2>(val)); recalc_interrupts_arm(); return;
        case 0x0080'28AC: setbyte<0>(regs.SCILV1, val); recalc_interrupts_arm(); return;
        case 0x0080'28AD: setbits<8, 10>(regs.SCILV1, getbits<0, 2>(val)); recalc_interrupts_arm(); return;
        case 0x0080'28B0: setbyte<0>(regs.SCILV2, val); recalc_interrupts_arm(); return;
        case 0x0080'28B1: setbits<8, 10>(regs.SCILV2, getbits<0, 2>(val)); recalc_interrupts_arm(); return;
        case 0x0080'28B4: setbyte<0>(regs.MC_IE, val);recalc_interrupts_sh4(); return;
        case 0x0080'28B5: setbits<8, 10>(regs.MC_IE, getbits<0, 2>(val)); recalc_interrupts_sh4(); return;
        case 0x0080'28B8: regs.MC_IF |= val & 0b100000; recalc_interrupts_sh4(); return;
        case 0x0080'28B9: return;
        case 0x0080'28BC: regs.MC_IF &= (val & 0xFF) ^ 0x7FF; recalc_interrupts_sh4(); return;
        case 0x0080'28BD: regs.MC_IF &= ((val << 8) & 0x700) ^ 0x7FF; recalc_interrupts_sh4(); return;

        case 0x0080'2C00: {
            // Level-gated ARM reset: the ARM runs iff ARMRST==0.
            // Reset the ARM on the held->released edge.
            bool releasing = (regs.ARMRST & 1) && !(val & 1);
            regs.ARMRST = val & 1;
            printf("\nAICA: ARMRST=%d (arm %s)%s", regs.ARMRST, regs.ARMRST ? "HELD" : "ENABLED", releasing ? " <reset>" : "");
            if (releasing) {
                timing.next_block_cycle = *master_clock * ARM_TSCALE;
                dbgloglog_aican(trace.cpu_reset_id, DBGLS_TRACE, "AICA: ARMRST unset. Resetting CPU");
                cpu.reset<false>();
                arm_cache_flush(); // driver swaps happen under ARMRST
#if ARM32_LOCKSTEP
                if (arm_ls.on) {
                    auto &sh = *arm_ls.shadow;
                    sh.regs = cpu.regs;
                    sh.fill_regmap();
                    sh.regs.R[15] = cpu.regs.R[15] - 8;
                    sh.reload_pipeline<false, false>();
                    arm_ls.clock = 0; arm_ls.reads.clear(); arm_ls.writes.clear();
                }
#endif
            }
            if (!arm_fold && !cpu_paused && !timing.cpu_still_sched) schedule_next_cpu_tick();
            return;
        }
        case 0x0080'2C01:
            regs.VREG = val & 0xFF;
            return;
        case 0x0080'2D00:
            regs.INTREQ = regs.INTREQ | (val & 0b11111000);
            return;
        case 0x0080'2D01: return;
        case 0x0080'2D04:
            regs.INTREQ &= (val & 0xFF) ^ 0xFF;
            return;
        case 0x0080'2D05: return;
        case 0x0081'0000:
            if (rtc.enable_write) {
                setbyte<2>(rtc.counter, val);
            }
            return;
        case 0x0081'0001:
            if (rtc.enable_write) {
                rtc.enable_write = 0;
                setbyte<3>(rtc.counter, val);
            }
            return;

        case 0x0081'0004: if (rtc.enable_write) setbyte<0>(rtc.counter, val); return;
        case 0x0081'0005: if (rtc.enable_write) setbyte<1>(rtc.counter, val); return;
        case 0x0081'0008: rtc.enable_write = val & 1; return;
        case 0x0081'0009: return;
    }
#define DSPA(a,b) if ((addr >= (a)) && (addr <= (b))) { u32 n = (addr - (a)) >> 2;
    DSPA(0x0080'3000, 0x0080'31FF)
        setbyte(dsp.COEF[n], addr & 1, val); // 16-bit reg, low 3 bits unused
        return;
    }
    DSPA(0x0080'3200, 0x0080'32FF)
        setbyte(dsp.MADRS[n], addr & 1, val);
        return;
    }
    DSPA(0x0080'3400, 0x0080'3BFF)
        dsp.dirty = true;
        switch (n & 3) {
            case 0: setbyte(dsp.MPRO[n >> 2], (addr & 1) + 6, val); return;
            case 1: setbyte(dsp.MPRO[n >> 2], (addr & 1) + 4, val); return;
            case 2: setbyte(dsp.MPRO[n >> 2], (addr & 1) + 2, val); return;
            case 3: setbyte(dsp.MPRO[n >> 2], addr & 1, val); return;
        }
        return;
    }

    DSPA(0x0080'4000, 0x0080'43FF)
        switch (n & 1) {
            case 0: if (!(addr & 1)) setbyte<0>(dsp.TEMP[n >> 1], val); return;
            case 1: setbyte(dsp.TEMP[n >> 1], 1 + (addr & 1), val); return;
        }
        return;
    }

    DSPA(0x0080'4400, 0x0080'44FF)
        switch (n & 1) {
            case 0: if (!(addr & 1)) dsp.MEMS_L[n >> 1] = val & 0xFF; return;
            case 1:
                setbyte<0>(dsp.MEMS[n >> 1], dsp.MEMS_L[n >> 1]);
                setbyte(dsp.MEMS[n >> 1], (addr & 1) + 1, val);
                return;
        }
        return;
    }

    DSPA(0x0080'4500, 0x0080'457F)
        switch (n & 1) {
            case 0: if (!(addr & 1)) setbits<0, 3>(dsp.MIXS[n >> 1], val); return;
            case 1:
                if (addr & 1) setbits<12, 19>(dsp.MIXS[n >> 1], val);
                else setbits<4, 11>(dsp.MIXS[n >> 1], val);
                return;
        }
        return;
    }

    DSPA(0x0080'4580, 0x0080'45BF)
        setbyte(dsp.EFREG[n], addr & 1, val);
        return;
    }

    DSPA(0x0080'45C0, 0x0080'45C7)
        setbyte(dsp.EXTS[n], addr & 1, val);
        return;
    }
#undef DSPA

    if (addr >= 0x0080'3000 && addr <= 0x0080'45FF) return;

    *success = false;
}


core::core(scheduler_t *scheduler_in, u64 *master_clock_in) :
    scheduler(scheduler_in),
    master_clock(master_clock_in),
    cpu(scheduler_in, master_clock_in, &cpu_waitstates)
{
    RAM = static_cast<u8 *>(malloc(2 * 1024 * 1024));
    if (RAM) memset(RAM, 0, 2 * 1024 * 1024);

    timing.master_clock_speed = 200000000;
    timing.cpu_speed = 22579200;
    timing.cpu_divisor = timing.master_clock_speed / timing.cpu_speed;
    timing.rtc_divisor = timing.master_clock_speed;
    timing.audio_divisor = timing.master_clock_speed / 44100.0;
    timing.arm_block_budget = timing.audio_divisor;
    timing.arm_budget_scaled = static_cast<u64>(timing.master_clock_speed) * ARM_TSCALE / 44100;
    timing.ram_16bit_divisor = timing.master_clock_speed / 5644800.0;
    init_arm();

    // G2 bus is 16-bit @ 25 MHz => 16 transfers per 32 bytes;
    // at 200 MHz master that is 128 cyc/32B.
    timing.transfer_32_bytes = timing.master_clock_speed / 25000000.0 * 16.0;

    for (u32 i = 0; i < 3; i++) {
        timers[i].bus = this;
        timers[i].num = i;
    }

    for (u32 i = 0; i < 64; i++) {
        auto &c = channels[i];
        c.num = i;
        c.bus = this;
        c.disable();
    }
}

core::~core() {
#if DC_ARM_JIT_STATS
    fprintf(stderr, "[arm-jit] compiled=%llu bailed=%llu\n",
                (unsigned long long)arm_jit.blocks_compiled, (unsigned long long)arm_jit.blocks_bailed);
#endif
    arm_jit.term();
    if (RAM) free(RAM);
    RAM = nullptr;
}

#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS || DC_ARM_INS
u64 g_aica_arm_ins = 0;
#endif
#if DC_DSP_HASH
u64 g_dsp_hash = 1469598103934665603ull;
#endif
#if DC_AICA_TIME
u64 g_aica_ns_arm = 0, g_aica_ns_chan = 0, g_aica_ns_dsp = 0, g_aica_ns_tick = 0, g_aica_time_ticks = 0;
#endif
#if DC_ARM_INS || DC_AICA_TIME || DC_EVCOUNT || DC_DSP_HASH
static const i32 g_arm_ins_dump = (atexit([] {
#if DC_ARM_INS
    fprintf(stderr, "[arm-ins] total=%llu dma_runs=%llu\n", (unsigned long long)g_aica_arm_ins, (unsigned long long)DREAMCAST::g_aica_dma_runs);
#endif
#if DC_AICA_TIME
    if (g_aica_time_ticks) {
        f64 n = static_cast<f64>(g_aica_time_ticks);
        fprintf(stderr, "[aica-time] ticks=%llu  ns/tick: arm=%.0f chan=%.0f dsp=%.0f other=%.0f total=%.0f  share%%: arm=%.1f chan=%.1f dsp=%.1f\n",
            (unsigned long long)g_aica_time_ticks, g_aica_ns_arm / n, g_aica_ns_chan / n, g_aica_ns_dsp / n,
            (g_aica_ns_tick - g_aica_ns_arm - g_aica_ns_chan - g_aica_ns_dsp) / n, g_aica_ns_tick / n,
            100.0 * g_aica_ns_arm / g_aica_ns_tick, 100.0 * g_aica_ns_chan / g_aica_ns_tick, 100.0 * g_aica_ns_dsp / g_aica_ns_tick);
    }
#endif
#if DC_EVCOUNT
    fprintf(stderr, "[evcount] sh4_segments=%llu events_total=%llu audio=%llu cpu=%llu rtc=%llu other=%llu\n",
        (unsigned long long)g_sh4_segments, (unsigned long long)g_ev_total,
        (unsigned long long)g_ev_audio, (unsigned long long)g_ev_cpu, (unsigned long long)g_ev_rtc,
        (unsigned long long)(g_ev_total - g_ev_audio - g_ev_cpu - g_ev_rtc));
#endif
#if DC_DSP_HASH
    fprintf(stderr, "[dsp-hash] %016llx\n", (unsigned long long)g_dsp_hash);
#endif
}), 0);
#endif

void core::rtc_tick() {
    // TODO: IRQs? ???
    rtc.counter++;
    schedule_next_rtc_tick();
}

#define CLAMP(x, low, high) ((x) < (low) ? (low) : ((x) > (high) ? (high) : (x)))

namespace {
// The AICA mixer is log (3 dB/step), 0 = mute, 0xF = 0 dB.
i32 volume_lut[16];
i32 tl_lut[1024];
const u32 SendLevel[16] = {255, 14 << 3, 13 << 3, 12 << 3, 11 << 3, 10 << 3, 9 << 3, 8 << 3,
                            7 << 3, 6 << 3, 5 << 3, 4 << 3, 3 << 3, 2 << 3, 1 << 3, 0 << 3};
inline i32 tl_att(i32 v, u32 att) { return att < 256 ? static_cast<i32>((static_cast<i64>(v) * tl_lut[att]) >> 15) : 0; }
// DSP input send: 20-bit, not 16-bit: a full-scale slot lands as a 20-bit MIXS value; the DSP then
// promotes MIXS<<4 to 24-bit.
inline i32 tl_att_dsp(i32 v, u32 att) { return att < 256 ? static_cast<i32>((static_cast<i64>(v) * tl_lut[att]) >> 11) : 0; }
inline i32 vol_att(i32 v, u32 vol) { return static_cast<i32>((static_cast<i64>(v) * volume_lut[vol & 0xF]) >> 15); }
}

static inline int16_t ymz_step(u8 step, i16 &history, i16 &step_size)
{
    static const int step_table[8] = {
        230, 230, 230, 230, 307, 409, 512, 614
    };

    i32 sign = step & 8;
    i32 delta = step & 7;
    int diff = ((1+(delta<<1)) * step_size) >> 3;
    int newval = history;
    int nstep = (step_table[delta] * step_size) >> 8;
    diff = CLAMP(diff, 0, 32767);
    if (sign > 0)
        newval -= diff;
    else
        newval += diff;
    step_size = CLAMP(nstep, 127, 24576);
    history = newval = CLAMP(newval, -32768, 32767);
    return newval;
}

void audio_channel::get_next_sample() {
    sample.history = sample.current;
    // ADPCM loop seam: save the decoder state the first time we reach the loop-start sample, and
    // restore it on every later loop.
    if ((regs.PCMS == 2 || regs.PCMS == 3) && regs.LPCTL && adpcm.sample_num == regs.LSA) {
        if (!adpcm.in_loop) {
            adpcm.in_loop = true;
            adpcm.loopstart_history = adpcm.history;
            adpcm.loopstart_step_size = adpcm.step_size;
        } else {
            adpcm.history = adpcm.loopstart_history;
            adpcm.step_size = adpcm.loopstart_step_size;
        }
    }
    switch (regs.PCMS) { // sample FORMAT
        case 0: //16-bit PCM
            sample.current = static_cast<i16>(cR16(bus->RAM, adpcm.addr));
            adpcm.addr = (adpcm.addr + 2) & 0x1F'FFFE;
            break;
        case 1: //8-bit PCM
            sample.current = static_cast<i16>(static_cast<u16>(cR8(bus->RAM, adpcm.addr) << 8));
            adpcm.addr = (adpcm.addr + 1) & 0x1F'FFFF;
            break;
        case 2: // 4-bit ADPCM
        case 3: { // 4-bit ADPCM long-stream
            // AICA reads the low nibble first, then the high nibble,
            // advancing the byte after the high nibble.
            u8 byte = cR8(bus->RAM, adpcm.addr);
            u8 step = adpcm.nibble ? (byte >> 4) : (byte & 0x0F);
            if (adpcm.nibble) adpcm.addr = (adpcm.addr + 1) & 0x1F'FFFF;
            adpcm.nibble ^= 4;
            sample.current = ymz_step(step, adpcm.history, adpcm.step_size);
            break;
        }
    }
    adpcm.sample_num++;
    // LPSLNK: when set, attack->decay1 happens when playback reaches the loop start, not when the
    // attack envelope completes; independent of LPCTL.
    if (regs.LPSLNK && regs.SGC == 0 && adpcm.sample_num >= regs.LSA)
        regs.SGC = 1;
    if (adpcm.sample_num >= regs.LEA) {
        regs.LP = 1;
        if (!regs.LPCTL) { // Processing ends at LEA...
            end_processing();
        }
        else {
            u32 start_samples = regs.LSA;
            adpcm.sample_num = regs.LSA;
            switch (regs.PCMS) {
                case 0: start_samples <<= 1; break; // 16-bit: 2 bytes/sample
                case 1: break; // 8-bit: 1 byte/sample
                case 2: case 3: start_samples >>= 1; break; // 4-bit ADPCM: 1 nibble/sample
            }
            adpcm.addr = regs.SA + start_samples;
            if (regs.PCMS == 2 || regs.PCMS == 3) // resume on the correct nibble of the LSA byte: odd LSA = high
                adpcm.nibble = (regs.LSA & 1) ? 4 : 0;
        }
    }
}

void audio_channel::tick() {
    // TODO:
    if (!keyed_on) { out_l = out_r = 0; return; }
    u32 LFO = 0;
    u32 FNS = regs.FNS + 0x400;
    // TODO: LFO
    u32 pitch_advance;
    if (regs.OCT >= 8) {
        u32 shift = (regs.OCT ^ 0xF) + 1;
        pitch_advance = LFO + FNS;
        pitch_advance >>= shift;
    }
    else {
        u32 OCT = regs.OCT;
        if (regs.PCMS == 2) {
            if (OCT >= 2) {
                FNS = 0;
                OCT = 2;
            }
        }
        pitch_advance = LFO + FNS;
        pitch_advance <<= OCT;
    }

    counter += pitch_advance;
    while (counter >= 0x400) {
        get_next_sample();
        counter -= 0x400;
    }

    i32 history_mul = 0x400 - counter;
    i32 current_mul = counter;
    i32 val = (static_cast<i32>(sample.history) * history_mul + static_cast<i32>(sample.current) * current_mul) >> 10;
    val = CLAMP(val, -0x8000, 0x7FFF);

    eg_step();
    u32 atten = eg_val >> 16;
    if (atten >= 0x3FF) { out_l = out_r = 0; return; }
    val = static_cast<i32>(val * eg_gain(atten));

    // Amplitude LFO: a free-running 0..255 oscillator; the selected waveform, scaled by depth, is
    // added to the attenuation -> tremolo. ALFOS=0 -> no modulation.
    u32 alfo = 0;
    if (regs.ALFOS) {
        i32 N = regs.LFOF, S = N >> 2, M = (~N) & 3, G = 128 >> S;
        u32 period = static_cast<u32>((G - 1) << 2) + static_cast<u32>(G) * (M + 1);
        if (lfo_counter == 0) lfo_counter = period;
        if (--lfo_counter == 0) { lfo_state++; lfo_counter = period; }
        u32 rv;
        switch (regs.ALFOWS) {
            case 0: rv = lfo_state; break; // sawtooth
            case 1: rv = (lfo_state & 0x80) ? 0xFFu : 0u; break; // square
            case 2: rv = static_cast<u32>(((lfo_state & 0x7F) ^ (lfo_state & 0x80 ? 0x7F : 0)) << 1); break; // triangle
            default: rv = static_cast<u32>((lfo_state >> 3) ^ (lfo_state << 3) ^ (lfo_state & 0xE3)); break; // noise
        }
        alfo = (rv & 0xFF) >> (8 - regs.ALFOS);
    }

    u32 total_level = regs.TL + alfo;

    // Effect send: this slot's post-EG sample -> DSP input mixer MIXS[ISEL] at the IMXL level.
    bus->dsp.MIXS[regs.ISEL & 0xF] += tl_att_dsp(val, total_level + SendLevel[regs.IMXL & 0xF]);

    // Direct output: DISDL level + DIPAN pan. DIPAN 0x1x decreases the right side and 0x0x
    // decreases the left.
    u32 att_full = total_level + SendLevel[regs.DISDL & 0xF];
    u32 att_pan = att_full + SendLevel[(~regs.DIPAN) & 0xF];
    u32 l_att = (regs.DIPAN & 0x10) ? att_full : att_pan;
    u32 r_att = (regs.DIPAN & 0x10) ? att_pan : att_full;
    out_l = static_cast<i16>(CLAMP(tl_att(val, l_att), -0x8000, 0x7FFF));
    out_r = static_cast<i16>(CLAMP(tl_att(val, r_att), -0x8000, 0x7FFF));
}

u16 audio_channel::read_LPSGCEGC() const {
    u16 v = regs.EGC;
    v |= regs.SGC << 13;
    v |= regs.LP << 15;
    return v;
}

u16 audio_channel::read_reg8(u32 addr, bool *success) {
    u32 v = 0;
    switch (addr) {
        case 0x00:
            setbits<0, 6>(v, getbits<16, 22>(regs.SA));
            setbit<7>(v, getbit<0>(regs.PCMS));
            return v;
        case 0x01:
            setbit<0>(v, getbit<1>(regs.PCMS));
            setbit<1>(v, regs.LPCTL);
            setbit<2>(v, regs.SSCTL);
            setbit<6>(v, regs.KYONB);
            setbit<7>(v, regs.KYONEX);
            return v;
        case 0x04: return getbyte<0>(regs.SA);
        case 0x05: return getbyte<1>(regs.SA);
        case 0x08: return getbyte<0>(regs.LSA);
        case 0x09: return getbyte<1>(regs.LSA);
        case 0x0C: return getbyte<0>(regs.LEA);
        case 0x0D: return getbyte<1>(regs.LEA);
        case 0x10:
            setbits<0, 4>(v, regs.AR);
            setbits<6, 7>(v, getbits<0, 1>(regs.D1R));
            return v;
        case 0x11:
            setbits<0, 2>(v, getbits<2, 4>(regs.D1R));
            setbits<3, 7>(v, regs.D2R);
            return v;
        case 0x14:
            setbits<0, 4>(v, regs.RR);
            setbits<5, 7>(v, getbits<0, 2>(regs.DL));
            return v;
        case 0x15:
            setbits<0, 1>(v, getbits<3, 4>(regs.DL));
            setbits<2, 3>(v, regs.KRS);
            setbit<6>(v, regs.LPSLNK);
            return v;
        case 0x18: return getbyte<0>(regs.FNS);
        case 0x19:
            setbits<0, 1>(v, getbits<8, 9>(regs.FNS));
            setbits<3, 6>(v, regs.OCT);
            return v;
        case 0x1C:
            setbits<0, 2>(v, regs.ALFOS);
            setbits<3, 4>(v, regs.ALFOWS);
            setbits<5, 7>(v, regs.PLFOS);;
            return v;
        case 0x1D:
            setbits<0,1>(v, regs.PLFOWS);
            setbits<2,6>(v, regs.LFOF);
            setbit<7>(v, regs.LFORE);
            return v;
        case 0x20:
            setbits<0, 3>(v, regs.ISEL);
            setbits<4, 7>(v, regs.IMXL);
            return v;
        case 0x21: return 0; // +20 high byte: reserved
        case 0x24: return regs.DIPAN;
        case 0x25:
            setbits<0, 3>(v, regs.DISDL);
            return v;
        case 0x28: return regs.Q;
        case 0x29: return regs.TL; // +28 high byte: TL[7:0]
        case 0x2C: return getbyte<0>(regs.FLV[0]);
        case 0x2D: return getbyte<1>(regs.FLV[0]);
        case 0x30: return getbyte<0>(regs.FLV[1]);
        case 0x31: return getbyte<1>(regs.FLV[1]);
        case 0x34: return getbyte<0>(regs.FLV[2]);
        case 0x35: return getbyte<1>(regs.FLV[2]);
        case 0x38: return getbyte<0>(regs.FLV[3]);
        case 0x39: return getbyte<1>(regs.FLV[3]);
        case 0x3C: return getbyte<0>(regs.FLV[4]);
        case 0x3D: return getbyte<1>(regs.FLV[4]);
        case 0x40: return regs.FD1R;
        case 0x41: return regs.FAR;
        case 0x44: return regs.FRR;
        case 0x45: return regs.FD2R;
    }
    *success = false;
    printf("\nREAD BAD AICA CH REG %08x", addr);
    return 0;
}

void audio_channel::keyon() {
    // KEY_ON acts only on a channel that is in Release: an actively-playing channel
    // is not retriggered.
    if (keyed_on && regs.SGC != 3) return;
    adsr_load_attack();
    adpcm.reset();
    regs.LP = 0;
    adpcm.addr = regs.SA;
    keyed_on = true;
    if (regs.LFORE) { lfo_state = 0; lfo_counter = 0; } // LFO reset enable: restart the oscillator phase on key-on
}

// AICA envelope generator: attack is exponential toward 0; decay1/decay2/release are linear.
namespace {
constexpr i32 EG_SHIFT = 16;
const f64 AEG_Attack_Time[64] = {
    -1, -1, 8100.0, 6900.0, 6000.0, 4800.0, 4000.0, 3400.0, 3000.0, 2400.0, 2000.0, 1700.0, 1500.0,
    1200.0, 1000.0, 860.0, 760.0, 600.0, 500.0, 430.0, 380.0, 300.0, 250.0, 220.0, 190.0, 150.0, 130.0, 110.0, 95.0,
    76.0, 63.0, 55.0, 47.0, 38.0, 31.0, 27.0, 24.0, 19.0, 15.0, 13.0, 12.0, 9.4, 7.9, 6.8, 6.0, 4.7, 3.8, 3.4, 3.0, 2.4,
    2.0, 1.8, 1.6, 1.3, 1.1, 0.93, 0.85, 0.65, 0.53, 0.44, 0.40, 0.35, 0.0, 0.0};
const f64 AEG_DSR_Time[64] = {
    -1, -1, 118200.0, 101300.0, 88600.0, 70900.0, 59100.0, 50700.0, 44300.0, 35500.0, 29600.0, 25300.0, 22200.0, 17700.0,
    14800.0, 12700.0, 11100.0, 8900.0, 7400.0, 6300.0, 5500.0, 4400.0, 3700.0, 3200.0, 2800.0, 2200.0, 1800.0, 1600.0, 1400.0, 1100.0,
    920.0, 790.0, 690.0, 550.0, 460.0, 390.0, 340.0, 270.0, 230.0, 200.0, 170.0, 140.0, 110.0, 98.0, 85.0, 68.0, 57.0, 49.0, 43.0, 34.0,
    28.0, 25.0, 22.0, 18.0, 14.0, 12.0, 11.0, 8.5, 7.1, 6.1, 5.4, 4.3, 3.6, 3.1};
u32 AEG_ATT_SPS[64], AEG_DSR_SPS[64];
f32 eg_gain_lut[1024];
bool eg_tables_ready = false;
void eg_init_tables() {
    const f64 allsteps = 1024.0 * (1 << EG_SHIFT) - 1;
    for (i32 i = 0; i < 64; i++) {
        f64 at = AEG_Attack_Time[i], dt = AEG_DSR_Time[i];
        AEG_ATT_SPS[i] = at < 0 ? 0u : at == 0 ? static_cast<u32>(1 << EG_SHIFT)
            : static_cast<u32>(llround((1.0 / (1.0 - 1.0 / pow(0x280, 1.0 / (44.1 * at)))) * (1 << EG_SHIFT)));
        AEG_DSR_SPS[i] = dt < 0 ? 0u : dt == 0 ? static_cast<u32>(allsteps) : static_cast<u32>(llround(allsteps / (44.1 * dt)));
    }
    for (i32 i = 0; i < 1024; i++) eg_gain_lut[i] = static_cast<f32>(pow(2.0, -i / 64.0));
    for (i32 v = 1; v < 16; v++) volume_lut[v] = static_cast<i32>((1 << 15) / pow(2.0, (15 - v) / 2.0));
    for (i32 i = 0; i < 256; i++) tl_lut[i] = static_cast<i32>((1 << 15) / pow(2.0, i / 16.0));
    eg_tables_ready = true;
}
}

// Effective EG rate = 2*rate + key-rate scaling, minus 0xF when KRS is the "disabled" value 0xF;
// the octave/FNS terms apply even when KRS=0xF.
u32 audio_channel::aeg_eff_rate(u32 re) const {
    s32 rv = static_cast<s32>(regs.KRS) + static_cast<s32>(regs.FNS >> 9) + static_cast<s32>(re) * 2;
    if (regs.KRS == 0xF) rv -= 0xF;
    if (regs.OCT & 8) rv -= static_cast<s32>(16 - regs.OCT) * 2;
    else rv += static_cast<s32>(regs.OCT) * 2;
    return rv < 0 ? 0u : rv > 0x3F ? 0x3Fu : static_cast<u32>(rv);
}

void audio_channel::adsr_load_attack() {
    if (!eg_tables_ready) eg_init_tables();
    eg_attack_rate = AEG_ATT_SPS[aeg_eff_rate(regs.AR)];
    eg_decay1_rate = AEG_DSR_SPS[aeg_eff_rate(regs.D1R)];
    eg_decay2_rate = AEG_DSR_SPS[aeg_eff_rate(regs.D2R)];
    eg_release_rate = AEG_DSR_SPS[aeg_eff_rate(regs.RR)];
    eg_decay2_value = regs.DL << 5;
    regs.SGC = 0; // attack
    eg_val = 0x280u << EG_SHIFT;
    regs.EGC = eg_val >> EG_SHIFT;
}

void audio_channel::eg_step() {
    switch (regs.SGC) {
        case 0: { // attack: exponential toward 0
            if (eg_attack_rate) {
                u32 dec = static_cast<u32>((static_cast<u64>(eg_val) << EG_SHIFT) / eg_attack_rate) + 1;
                // LPSLNK holds the attack at full volume once it completes; the attack->decay1
                // transition is instead gated on the playback address reaching LSA.
                if (dec >= eg_val) { eg_val = 0; if (!regs.LPSLNK) regs.SGC = 1; } else eg_val -= dec;
            }
            break;
        }
        case 1: // decay1: linear toward DL
            eg_val += eg_decay1_rate;
            if ((eg_val >> EG_SHIFT) >= eg_decay2_value) regs.SGC = 2;
            break;
        case 2: // decay2: linear toward silent
            eg_val += eg_decay2_rate;
            if ((eg_val >> EG_SHIFT) >= 0x3FF) { eg_val = 0x3FFu << EG_SHIFT; regs.SGC = 3; }
            break;
        case 3: // release
            eg_val += eg_release_rate;
            if ((eg_val >> EG_SHIFT) >= 0x3FF) { eg_val = 0x3FFu << EG_SHIFT; end_processing(); }
            break;
    }
    regs.EGC = eg_val >> EG_SHIFT;
}

f32 audio_channel::eg_gain(u32 atten) const {
    return eg_gain_lut[atten & 0x3FF];
}

void audio_channel::adsr_load_release() {
    eg_release_rate = AEG_DSR_SPS[aeg_eff_rate(regs.RR)];
    regs.SGC = 3;
    regs.KYONB = 0; // entering release clears KYONB
}

void audio_channel::keyoff() {
    // KEY_OFF acts only on an actively-playing channel.
    // A stopped or already-releasing channel is left alone.
    if (!keyed_on || regs.SGC == 3) return;
    adsr_load_release();
}

// A never-keyed channel reports SGC=3 / EGC=0x3FF, silent, to the MSLC monitor.
void audio_channel::disable() {
    keyed_on = false;
    regs.SGC = 3;
    regs.KYONB = 0;
    regs.LP = 0;
    eg_val = 0x3FFu << EG_SHIFT;
    regs.EGC = 0x3FF; // monitor 0x2810/0x2811 reads silent
    adpcm.sample_num = 0;
}

void audio_channel::end_processing() {
    // Park a finished channel: EG_Release, full attenuation, current-addr 0. A sound driver polls
    // the channel monitor to decide when a voice is free to reuse.
    keyed_on = false;
    regs.SGC = 3;
    eg_val = 0x3FFu << EG_SHIFT;
    regs.EGC = 0x3FF;
    adpcm.sample_num = 0;
    regs.KYONB = 0;
}

void audio_channel::update_KYONB_KYONEX(u16 val) {
    regs.KYONB = (val >> 6) & 1;
    if (val & 0x80) {
        bus->kyonex();
    }
}

void audio_channel::write_reg8(u32 addr, u16 val, bool *success) {
    switch (addr) {
        case 0x00:
            setbits<16, 22>(regs.SA, getbits<0, 6>(val));
            setbits<0, 0>(regs.PCMS, getbits<7, 7>(val));
            return;
        case 0x01:
            setbits<1, 1>(regs.PCMS, getbits<0, 0>(val));
            regs.LPCTL = getbit<1>(val);
            regs.SSCTL = getbit<2>(val);
            update_KYONB_KYONEX(val);
            return;
        case 0x04: setbyte<0>(regs.SA, val); return;
        case 0x05: setbyte<1>(regs.SA, val); return;
        case 0x08: setbyte<0>(regs.LSA, val); return;
        case 0x09: setbyte<1>(regs.LSA, val); return;
        case 0x0C: setbyte<0>(regs.LEA, val); return;
        case 0x0D: setbyte<1>(regs.LEA, val); return;
        case 0x10:
            regs.AR = getbits<0, 4>(val);
            setbits<0, 1>(regs.D1R, getbits<6, 7>(val));
            return;
        case 0x11:
            setbits<2, 4>(regs.D1R, getbits<0, 2>(val));
            regs.D2R = getbits<3, 7>(val);
            return;
        case 0x14:
            regs.RR = getbits<0, 4>(val);
            setbits<0, 2>(regs.DL, getbits<5, 7>(val));
            return;
        case 0x15:
            setbits<3, 4>(regs.DL, getbits<0, 1>(val));
            regs.KRS = getbits<2, 3>(val);
            regs.LPSLNK = getbit<6>(val);
            return;
        case 0x18: setbyte<0>(regs.FNS, val); return;
        case 0x19:
            setbits<8, 9>(regs.FNS, getbits<0, 1>(val));
            regs.OCT = getbits<3, 6>(val);
            return;
        case 0x1C:
            regs.ALFOS = getbits<0,2>(val);
            regs.ALFOWS = getbits<3,4>(val);
            regs.PLFOS = getbits<5,7>(val);
            return;
        case 0x1D:
            regs.PLFOWS = getbits<0,1>(val);
            regs.LFOF = getbits<2,6>(val);
            regs.LFORE = getbit<7>(val);
            return;
        case 0x20: // +20: ISEL[3:0] + IMXL[7:4]
            regs.ISEL = getbits<0, 3>(val);
            regs.IMXL = getbits<4, 7>(val);
            return;
        case 0x21: return;
        case 0x24: regs.DIPAN = getbits<0,4>(val); return;
        case 0x25: regs.DISDL = getbits<0, 3>(val); return; // +24 high byte: DISDL[3:0]
        case 0x28: regs.Q = getbits<0, 4>(val); return;
        case 0x29: regs.TL = getbits<0, 7>(val); return;
        case 0x2C: setbyte<0>(regs.FLV[0], val); return;
        case 0x2D: setbits<8, 12>(regs.FLV[0], val); return;
        case 0x30: setbyte<0>(regs.FLV[1], val); return;
        case 0x31: setbits<8, 12>(regs.FLV[1], val); return;
        case 0x34: setbyte<0>(regs.FLV[2], val); return;
        case 0x35: setbits<8, 12>(regs.FLV[2], val); return;
        case 0x38: setbyte<0>(regs.FLV[3], val); return;
        case 0x39: setbits<8, 12>(regs.FLV[3], val); return;
        case 0x3C: setbyte<0>(regs.FLV[4], val); return;
        case 0x3D: setbits<8, 12>(regs.FLV[4], val); return;
        case 0x40: regs.FD1R = getbits<0, 4>(val); return;
        case 0x41: regs.FAR = getbits<0, 4>(val); return;
        case 0x44: regs.FRR = getbits<0, 4>(val); return;
        case 0x45: regs.FD2R = getbits<0, 4>(val); return;
    }
}

template<bool do_debug>
void core::audio_tick() {
    u64 schedule_target = *master_clock * ARM_TSCALE;
    for (u32 s = 0, n = audio_batch ? audio_batch : 1; s < n; s++) {
        schedule_target += timing.arm_budget_scaled;
        gen_one_sample<do_debug>(schedule_target);
    }
    schedule_next_audio_tick();
}

template<bool do_debug>
void core::gen_one_sample(u64 schedule_target) {
#if DC_AICA_TIME
    auto now_ns = [] { return std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()) .count(); };
    i64 t0 = now_ns(), t1 = 0, t2 = 0, t3 = 0;
#endif
    if (arm_fold) run_arm_block<do_debug>(schedule_target);
#if DC_AICA_TIME
    t1 = now_ns();
#endif
    if (!eg_tables_ready) eg_init_tables();
    i32 out_l = 0, out_r = 0;
    raise_interrupt(10);
    for (auto &t : timers) t.tick();

    for (auto &m : dsp.MIXS) m = 0;
    for (auto &c: channels) {
        c.tick();
        out_l += c.out_l;
        out_r += c.out_r;
    }
#if DC_AICA_TIME
    t2 = now_ns();
#endif

    // External input -> EXTS for the DSP.
    if (cdda_mix) { i32 cl = 0, cr = 0; cdda_mix(cdda_ctx, cl, cr);
        dsp.EXTS[0] = static_cast<u16>(static_cast<i16>(CLAMP(cl, -0x8000, 0x7FFF)));
        dsp.EXTS[1] = static_cast<u16>(static_cast<i16>(CLAMP(cr, -0x8000, 0x7FFF)));
        out_l += cl; out_r += cr; }

#if DC_AICA_TIME
    t3 = now_ns();
#endif
    if (dsp.dirty) {
        dsp_decode();
        u64 h = dsp_mpro_hash();
        if (h != dsp.jit_hash) { dsp.jit = nullptr; dsp.jit_pending = true; dsp.jit_hash = h; }
    }
    if (!dsp.stopped && !dsp_off) {
        // Hardware runs all 128 steps every output sample, so the wave-RAM delay line and MDEC_CT
        // always advance at 44.1 kHz.
        if (dsp.jit) dsp.jit(this); else run_dsp(); // 128 steps: MIXS/EXTS/MEMS -> EFREG
#if DC_DSP_HASH
        {
            u64 h = g_dsp_hash;
            for (u32 i = 0; i < 16; i++) { h ^= dsp.EFREG[i]; h *= 1099511628211ull; }
            for (u32 i = 0; i < 128; i++) { h ^= dsp.TEMP[i];  h *= 1099511628211ull; }
            for (u32 i = 0; i < 32; i++) { h ^= dsp.MEMS[i];  h *= 1099511628211ull; }
            h ^= dsp.MDEC_CT; h *= 1099511628211ull; g_dsp_hash = h; }
#endif
        // Effect return: mix EFREG[0..15] to the output via each slot's send level + pan;
        // the near side gets the full EFSDL-scaled value, the far side gets an extra pan
        // attenuation; 0x1x = left.
        for (u32 i = 0; i < 16; i++) {
            u32 sdl = regs.DSP_OUT_1[i].EFSDL & 0xF;
            if (!sdl) continue;
            i32 temp = vol_att(static_cast<i16>(dsp.EFREG[i]), sdl);
            u32 pan = regs.DSP_OUT_1[i].EFPAN & 0x1F;
            i32 sc = vol_att(temp, 0xF - (pan & 0xF));
            if (pan & 0x10) { out_l += temp; out_r += sc; } else { out_l += sc; out_r += temp; }
        }
    }

#if DC_AICA_TIME
    {
        i64 t4 = now_ns();
        g_aica_ns_arm += t1 - t0; g_aica_ns_chan += t2 - t1; g_aica_ns_dsp += t4 - t3;
        g_aica_ns_tick += t4 - t0; g_aica_time_ticks++;
    }
#endif
    // Master volume: scales the final mix; 0xF = unity, 0 = mute.
    i32 mv = volume_lut[regs.MVOL & 0xF];
    out_l = static_cast<i32>((static_cast<i64>(out_l) * mv) >> 15);
    out_r = static_cast<i32>((static_cast<i64>(out_r) * mv) >> 15);

    out_l = CLAMP(out_l, -0x8000, 0x7FFF);
    out_r = CLAMP(out_r, -0x8000, 0x7FFF);

    if (out_ring) out_ring->push(out_l / 32768.0f, out_r / 32768.0f);

    if (vmu_beep_ring) {
        constexpr i32 SLOPE = 500;
        if (vmu_beep.period == 0) {
            if (vmu_beep.value > 0) vmu_beep.value = vmu_beep.value > SLOPE ? vmu_beep.value - SLOPE : 0;
            else if (vmu_beep.value < 0) vmu_beep.value = vmu_beep.value < -SLOPE ? vmu_beep.value + SLOPE : 0;
        } else {
            if (vmu_beep.counter <= vmu_beep.on) vmu_beep.value = CLAMP(vmu_beep.value + SLOPE, -16384, 16383);
            else vmu_beep.value = CLAMP(vmu_beep.value - SLOPE, -16384, 16383);
            vmu_beep.counter = (vmu_beep.counter + 1) % vmu_beep.period;
        }
        f32 s = vmu_beep.value / 32768.0f;
        vmu_beep_ring->push(s, s);
    }
}

// The VMU timer's T1LR / T1LC: a period of 0, an "on" of 0, or on<period silences the buzzer.
void core::set_vmu_beep(i32 on, i32 period) {
    if (on == 0 || period == 0 || on < period) {
        vmu_beep.on = 0;
        vmu_beep.period = 0;
    } else {
        vmu_beep.on = (256 - on) * 8;
        vmu_beep.period = (256 - period) * 8;
        vmu_beep.counter = 0;
    }
}

void core::setRTC_now() {
    time_t rawtime = time(NULL);
    tm localtm, gmtm;
    localtm = *localtime(&rawtime);
    gmtm = *gmtime(&rawtime);
    gmtm.tm_isdst = -1;
    time_t time_offset = mktime(&localtm) - mktime(&gmtm);
    // 1/1/50 to 1/1/70 is 20 years and 5 leap days
    rtc.counter = static_cast<u32>((20 * 365 + 5) * 24 * 60 * 60 + rawtime + time_offset);
}

void core::kyonex() {
    // KYONEX latches every channel to its KYONB at once.
    for (auto & c : channels) {
        if (c.regs.KYONB) c.keyon();
        else c.keyoff();
    }
}

void core::reset() {
    cpu.reset<false>();
    arm_block_cache.reset();
    arm_code_lo = 0xFFFF'FFFF; arm_code_hi = 0;
    for (auto &c : channels) c.disable();
    regs.MOEMP = 1;

    regs.ARMRST = 1;
    regs.VREG = 0;
    cpu_paused = false;
    timing.last_ram_cycle = 0;
    timing.next_audio_cycle = timing.next_rtc_cycle = 0;
    timing.next_block_cycle = 0;
    setRTC_now();
}
}
