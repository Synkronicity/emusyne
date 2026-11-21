#include <cstdio>

#include "helpers/setbits.h"

#include "dc_aica.h"
#include "../dc_bus.h"
#include "../dc_debugger.h"

namespace DREAMCAST::AICA {

void timer::write(u16 val, u8 byte_index) {
    if (!byte_index) {
        regs.TIM = val & 0xFF;
    }
    else {
        regs.CTL = val & 7;
        u32 new_step = 1u << regs.CTL;
        if (new_step != m_step) {
            m_step = new_step;
            c_step = static_cast<s32>(m_step);
        }
    }
}

u16 timer::read(u8 byte_index) {
    if (!byte_index) return regs.TIM;
    return regs.CTL;
}

static constexpr u32 mszmask[9] = {0, 0xF'FFFF, 0xF'FFFE, 0, 0xF'FFFC, 0, 0, 0, 0xF'FFF8};

#define DSPA(a,b) if ((addr >= (a)) && (addr <= (b))) { u32 n = (addr - (a)) >> 2;
u64 core::read_reg8(u32 addr, bool *success) {
    if ((addr & 3) > 1) return 0;
    if (addr < 0x80'2000) {
        return channels[getbits<7, 12>(addr)].read_reg8(addr & 0x7F, success);
    }
    if (addr < 0x80'2048) { // DSP-out mixer block: EFREG0-15 + EXTS0/1, TWO bytes each -- 0x2044's
        return addr & 1 ? regs.DSP_OUT_1[(addr >> 2) & 0x1F].EFSDL : regs.DSP_OUT_1[(addr >> 2) & 0x1F].EFPAN;
    }
    u32 result = 0;
    switch (addr) {
        case 0x0080'2800:
            setbits<0, 3>(result, regs.MVOL);
            setbits<4, 7>(result, regs.VER);
            return result;
        case 0x0080'2801:
            setbit<0>(result, regs.DAC18B);
            setbit<1>(result, regs.MEM8MB);
            setbit<7>(result, regs.MONO);
            return result;
        case 0x0080'2804: return getbits<11, 18>(regs.RBP);
        case 0x0080'2805:
            setbits<0, 3>(result, getbits<19, 22>(regs.RBP));
            setbits<5, 6>(result, regs.RBL);
            setbit<7>(result, regs.TSTB0);
            return result;
        case 0x0080'2808: return 0;
        case 0x0080'2809: return 0;
        case 0x0080'280C: return 0;
        case 0x0080'280D:
            setbits<0, 5>(result, regs.MSLC);
            setbit<6>(result, regs.AFSET);
            return result;
        case 0x0080'2810: return getbyte<0>(channels[regs.MSLC].regs.EGC);
        case 0x0080'2811: {
            auto &channel = channels[regs.MSLC];
            setbits<0, 4>(result, getbits<8, 12>(channel.regs.EGC));
            setbits<5, 6>(result, channel.regs.SGC);
            setbit<7>(result, channel.regs.LP);
            channel.regs.LP = 0; // LP (loop-end) status is READ-TO-CLEAR (Flycast sgc_if.cpp: looped=0 after read at
            return result;
        }
        case 0x0080'2814: return getbyte<0>(channels[regs.MSLC].adpcm.sample_num);
        case 0x0080'2815: return getbyte<1>(channels[regs.MSLC].adpcm.sample_num);

        case 0x0080'2880:
            setbits<0, 3>(result, regs.MRWINH);
            setbit<4>(result, regs.TSTB0);
            setbits<5, 7>(result, regs.TSCD);
            return result;
        case 0x0080'2881:
            setbits<1, 7>(result, getbits<16, 22>(regs.DMEA));
            return result;
        case 0x0080'2884: return getbyte<0>(regs.DMEA);
        case 0x0080'2885: return getbyte<1>(regs.DMEA);
        case 0x0080'2888: return regs.DRGA << 1;
        case 0x0080'2889:
            setbits<0, 6>(result, getbits<8, 14>(regs.DRGA));
            setbit<7>(result, regs.DGATE);
            return result;
        case 0x0080'288C:
            setbits<1, 7>(result, getbits<1, 7>(regs.DLG));
            setbit<0>(result, regs.DEXE);
            return result;
        case 0x0080'288D:
            setbits<0, 6>(result, getbits<8, 14>(regs.DLG));
            setbit<7>(result, regs.DDIR);
            return result;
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
        u64 mpro_word = dsp.MPRO[n >> 2];
        switch (n & 3) {
            case 0: return getbyte(mpro_word >> 48, addr & 1);
            case 1: return getbyte((mpro_word >> 32) & 0xFFFF, addr & 1);
            case 2: return getbyte((mpro_word >> 16) & 0xFFFF, addr & 1);
            case 3: return getbyte(mpro_word & 0xFFFF, addr & 1);
        }
    }

    DSPA(0x0080'4000, 0x0080'43FF)
        result = dsp.TEMP[n >> 1];
        switch (n & 1) {
            case 0: return getbyte(result & 0xFF, addr & 1);
            case 1: return getbyte(result >> 8, addr & 1);
        }
    }

    DSPA(0x0080'4400, 0x0080'44FF)
        result = dsp.MEMS[n >> 1];
        switch (n & 1) {
            case 0: return getbyte(result & 0xFF, addr & 1);
            case 1: return getbyte(result >> 8, addr & 1);
        }
    }

    DSPA(0x0080'4500, 0x0080'457F)
        result = dsp.MIXS[n >> 1];
        switch (n & 1) {
            case 0: return getbyte(result & 0xF, addr & 1);
            case 1: return getbyte(result >> 4, addr & 1);
        }
    }

    DSPA(0x0080'4580, 0x0080'45BF)
        return getbyte(dsp.EFREG[n], addr & 1);
    }

    DSPA(0x0080'45C0, 0x0080'45C7)
        return getbyte(dsp.EXTS[n], addr & 1);
    }
    *success = false;
    return 0;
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
        else regs.DSP_OUT_1[(addr >> 2) & 0x1F].EFPAN = val & 0x1F;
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
            auto &channel = channels[regs.MSLC];
            setbits<8, 12>(channel.regs.EGC, getbits<0, 4>(val));
            channel.regs.SGC = getbits<5, 6>(val);
            channel.regs.LP = getbit<7>(val);
            return;
        }

        case 0x0080'2814:
        case 0x0080'2815: {
            auto &channel = channels[regs.MSLC];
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
        case 0x0080'28B4: setbyte<0>(regs.MC_IE, val); recalc_interrupts_sh4(); return;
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
                    auto &shadow = *arm_ls.shadow;
                    shadow.regs = cpu.regs;
                    shadow.fill_regmap();
                    shadow.regs.R[15] = cpu.regs.R[15] - 8;
                    shadow.reload_pipeline<false, false>();
                    arm_ls.clock = 0;
                    arm_ls.reads.clear();
                    arm_ls.writes.clear();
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

    if (addr >= 0x0080'3000 && addr <= 0x0080'45FF) return;

    *success = false;
}
#undef DSPA

u16 audio_channel::read_LPSGCEGC() const {
    u16 result = regs.EGC;
    result |= regs.SGC << 13;
    result |= regs.LP << 15;
    return result;
}

u16 audio_channel::read_reg8(u32 addr, bool *success) {
    u32 result = 0;
    switch (addr) {
        case 0x00:
            setbits<0, 6>(result, getbits<16, 22>(regs.SA));
            setbit<7>(result, getbit<0>(regs.PCMS));
            return result;
        case 0x01:
            setbit<0>(result, getbit<1>(regs.PCMS));
            setbit<1>(result, regs.LPCTL);
            setbit<2>(result, regs.SSCTL);
            setbit<6>(result, regs.KYONB);
            setbit<7>(result, regs.KYONEX);
            return result;
        case 0x04: return getbyte<0>(regs.SA);
        case 0x05: return getbyte<1>(regs.SA);
        case 0x08: return getbyte<0>(regs.LSA);
        case 0x09: return getbyte<1>(regs.LSA);
        case 0x0C: return getbyte<0>(regs.LEA);
        case 0x0D: return getbyte<1>(regs.LEA);
        case 0x10:
            setbits<0, 4>(result, regs.AR);
            setbits<6, 7>(result, getbits<0, 1>(regs.D1R));
            return result;
        case 0x11:
            setbits<0, 2>(result, getbits<2, 4>(regs.D1R));
            setbits<3, 7>(result, regs.D2R);
            return result;
        case 0x14:
            setbits<0, 4>(result, regs.RR);
            setbits<5, 7>(result, getbits<0, 2>(regs.DL));
            return result;
        case 0x15:
            setbits<0, 1>(result, getbits<3, 4>(regs.DL));
            setbits<2, 3>(result, regs.KRS);
            setbit<6>(result, regs.LPSLNK);
            return result;
        case 0x18: return getbyte<0>(regs.FNS);
        case 0x19:
            setbits<0, 1>(result, getbits<8, 9>(regs.FNS));
            setbits<3, 6>(result, regs.OCT);
            return result;
        case 0x1C:
            setbits<0, 2>(result, regs.ALFOS);
            setbits<3, 4>(result, regs.ALFOWS);
            setbits<5, 7>(result, regs.PLFOS);
            return result;
        case 0x1D:
            setbits<0, 1>(result, regs.PLFOWS);
            setbits<2, 6>(result, regs.LFOF);
            setbit<7>(result, regs.LFORE);
            return result;
        case 0x20:
            setbits<0, 3>(result, regs.ISEL);
            setbits<4, 7>(result, regs.IMXL);
            return result;
        case 0x21: return 0; // +20 high byte: reserved
        case 0x24: return regs.DIPAN;
        case 0x25:
            setbits<0, 3>(result, regs.DISDL);
            return result;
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
            regs.ALFOS = getbits<0, 2>(val);
            regs.ALFOWS = getbits<3, 4>(val);
            regs.PLFOS = getbits<5, 7>(val);
            return;
        case 0x1D:
            regs.PLFOWS = getbits<0, 1>(val);
            regs.LFOF = getbits<2, 6>(val);
            regs.LFORE = getbit<7>(val);
            return;
        case 0x20: // +20: ISEL[3:0] + IMXL[7:4]
            regs.ISEL = getbits<0, 3>(val);
            regs.IMXL = getbits<4, 7>(val);
            return;
        case 0x21: return;
        case 0x24: regs.DIPAN = getbits<0, 4>(val); return;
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

}
