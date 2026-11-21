#pragma once

#include "helpers/int.h"
#include "helpers/scheduler.h"
#include <deque>
#include "component/cpu/arm32/arm32.h"
#include "component/cpu/arm32/arm32_mir.h"
#include "system/dreamcast/dc_diag.h"
namespace DREAMCAST {
    struct core;
}

namespace DREAMCAST::AICA {

// 200MHz master / 22.5792MHz ARM = 15625/1764; one 16-bit wave-RAM access, 4 cpu cycles.
static constexpr u64 ARM_TSCALE = 1764;
static constexpr u64 ARM_CYC = 15625;
static constexpr u64 ARM_R16 = 62500;
#if DC_LOCKSTEP_DIAG
u32 rtc_fifo(u32 live);
void rtc_fifo_record();
void rtc_fifo_replay();
#endif
struct core;
struct timer {
    core *bus{};
    u32 num{};
    void tick();

    struct {
        u8 TIM{}; // 8-bit count; the IRQ fires on its 0xFF->0x00 overflow
        u32 CTL{}; // prescale: TIM increments once per samples
    } regs;
    u32 m_step{1};
    s32 c_step{1};

    void write(u16 val, u8 byte_index);
    u16 read(u8 byte_index);
};

typedef union r16s {
    u8 b[2];
    u16 u{};
} r16s;

struct YMZ_decode {
    void reset() {
        history = 0;
        nibble = 0;
        step_size = 127;
        sample_num = 0;
        in_loop = false;
        loopstart_history = 0;
        loopstart_step_size = 127;
    }
    i16 history{};
    u32 nibble{};
    u32 sample_num{};
    int16_t step_size{127};
    u32 addr{};
    bool in_loop{};
    i16 loopstart_history{};
    int16_t loopstart_step_size{127};
};

struct audio_channel {
    core *bus{};
    u32 num{};
    void tick();
    u16 read_LPSGCEGC() const;
    u16 read_reg8(u32 addr, bool *success);
    void write_reg8(u32 addr, u16 val, bool *success);
    void update_KYONB_KYONEX(u16 val);
    void adsr_load_attack();
    void adsr_load_release();
    void disable();
    void keyon();
    void keyoff();
    void end_processing();
    bool keyed_on{};
    i16 out_l{}, out_r{};
    YMZ_decode adpcm{};

    struct {
        u32 PCMS{}; // 0=16-bit PCm. 1=8-bit PCM. 2=4-bit ADPCM. 3=prohibited
        u32 PCLT{};
        u32 SSCTL{}; // 0=SDRAM input data. 1=noise input data
        u32 LPCTL{}; // 0=loop off (procesisng ends at LEA). 1=loop on
        u32 KYONB{}; // KEYON/OFF
        u32 KYONEX{}; // KYONB takes effect

        u32 LP{}; // loop end reached
        u32 SGC{}; // 0-3 envelope stage
        u32 EGC{}; // envelope level

       u32 SA{}; // Start address of sound data, in bytes


        u32 LEA{}, LSA{};

        u32 AR{}; // Attack rate 5bit
        u32 D1R{}; // Decay 1 rate 5bit
        u32 D2R{}; // Decay 2 rate 5bit
        u32 RR{}; // Release rate 5bit
        u32 DL{}; // Decay1->2 transition level, 5bit
        u32 KRS{}; // Envelope key-scaling 0...E. F = off, 0=minimum
        u32 LPSLNK{}; // Loop start link. EG go to decay 1 when read addr > loop start address. "When EG=00 there is no transition"

        u32 FNS{}; // Specifies sound pitch setting to FNS and OCT register, 10 bits.
        // FNS=0 Octave=0 = 44100kHz
        u32 OCT{}; // Octave, signed 4-bit

        u32 ALFOS{};
        u32 ALFOWS{};
        u32 PLFOS{};
        u32 PLFOWS{};
        u32 LFOF{};
        u32 LFORE{};

        u32 ISEL{};
        u32 TL{};

        u32 DIPAN{};
        u32 DISDL{};
        u32 IMXL{};

        u32 Q{};

        u32 FLV[5];

        u32 FAR{}, FD1R{};
        u32 FRR{}, FD2R{};
    } regs{};

    struct {
        i16 history{}, current{};
    } sample{};

    void get_next_sample();
    void eg_step();
    f32 eg_gain(u32 atten) const;
    u32 aeg_eff_rate(u32 rate) const;

    u32 counter{};
    u32 eg_val{};
    u32 eg_attack_rate{}, eg_decay1_rate{}, eg_decay2_rate{}, eg_release_rate{}, eg_decay2_value{};
    // Amplitude LFO: the waveform scaled by depth is added to the attenuation -> tremolo.
    u32 lfo_counter{};
    u8 lfo_state{};
};

struct core {
    explicit core(scheduler_t *scheduler_in, u64 *master_clock_in);
    scheduler_t *scheduler{};
    u64 *master_clock{};
    ~core();

#if DC_SUBSYS_TIMING
    u64 dbg_t_arm{}, dbg_t_snd{};
#endif

    audio_channel channels[64];
    struct audio_output_ring *out_ring{};
    void *cdda_ctx{};
    void (*cdda_mix)(void *, i32 &, i32 &){};
    timer timers[3];

    // VMU buzzer. The piezo on a VMU is electrically independent of the AICA DAC.
    struct audio_output_ring *vmu_beep_ring{};
    struct { i32 on{}, period{}, counter{}; i32 value{}; } vmu_beep;
    void set_vmu_beep(i32 on, i32 period);

    ARM32::core<ARM32::AT_ARM7DI, scheduler_t> cpu;

    u64 cpu_waitstates{};

    static constexpr u32 ARM_CACHED_MAX_BLOCK = 32;
    block_cache_better<0x20'0000, 1024, 4, ARM_CACHED_MAX_BLOCK * 4,
                       ARM32::core<ARM32::AT_ARM7DI, scheduler_t>::cached_block_t> arm_block_cache;
    bool arm_cached{};
    u8 arm_fold{1};
    static constexpr u32 default_audio_batch = 1;
    u32 audio_batch{default_audio_batch};
    bool dsp_off{};
    u32 arm_code_lo{0xFFFF'FFFF}, arm_code_hi{0};
    u64 arm_sched_clock{};
    scheduler_t arm_sched{&arm_sched_clock};
    void arm_force_event();
    ARM32::arm32_mir<ARM32::AT_ARM7DI> arm_jit;
#if defined(_WIN32) || (defined(__linux__) && defined(__x86_64__))
    bool arm_jit_on{true};
#else
    bool arm_jit_on{};
#endif

#if ARM32_LOCKSTEP
    struct arm_lockstep_t {
        bool on{};
        struct rec { u32 addr, val; u8 sz; };
        std::deque<rec> reads, writes;
        ARM32::core<ARM32::AT_ARM7DI, scheduler_t> *shadow{};
        u64 clock{};
        u64 dummy_clock{}, dummy_waits{};
        u64 fails{};
        core *owner{};
    } arm_ls;
    void arm_lockstep_enable();
    void arm_lockstep_step_shadow(u64 n_instructions, u32 block_pc, u64 primary_delta);
#endif
    void arm_ci_flush() {
        arm_block_cache.clear_all_blocks();
        arm_code_lo = 0xFFFF'FFFF;
        arm_code_hi = 0;
    }

    void arm_cache_flush() {
        arm_ci_flush();
        arm_jit.flush();
        arm_force_event();
    }

    void mark_code_dirty(u32 off, u8 sz) {
        if (!arm_cached && !arm_jit_on) return;
        off &= 0x1F'FFFF;
        if (off < arm_code_hi && off + sz > arm_code_lo) arm_ci_flush();
        if (arm_jit_on && arm_jit.covers(off, sz)) arm_jit.flush();
    }

    // The AICA decodes only the low 24 bits of the ARM7's address bus: bit23 clear = wave RAM (the 2MB
    // is mirrored across 0x000000-0x7FFFFF), bit23 set = the 32KB register file (mirrored 0x800000-up).
    // So a wild pointer never faults on HW: it just wraps.
    template<u8 sz, bool do_debug>
    u32 arm_read(u32 addr, u8 access, bool has_effect) {
        addr &= 0x00FF'FFFF;
        if (addr < 0x80'0000) {
            if (has_effect) cpu_mem_delay(sz);
            u32 value;
            if constexpr (sz == 1) value = static_cast<u8 *>(RAM)[addr & 0x1F'FFFF];
            else if constexpr (sz == 2) value = static_cast<u16 *>(RAM)[(addr & 0x1F'FFFF) >> 1];
            else if constexpr (sz == 4) value = static_cast<u32 *>(RAM)[(addr & 0x1F'FFFF) >> 2];
            else {
                NOGOHERE;
                value = 0;
            }
#if ARM32_LOCKSTEP
            if (arm_ls.on && has_effect && !(access & ARM32P_code)) arm_ls.reads.push_back({addr, value, sz});
#endif
            return value;
        }
        timing.next_block_cycle += ARM_CYC;
        bool success = true;
        u32 value = static_cast<u32>(read_reg<sz, do_debug>(0x80'0000 | (addr & 0x7FFF), &success));
#if ARM32_LOCKSTEP
        if (arm_ls.on && has_effect && !(access & ARM32P_code)) arm_ls.reads.push_back({addr, value, sz});
#endif
        return value;
    }

    template<u8 sz, bool do_debug>
    void arm_write(u32 addr, u8 access, u32 val) {
        addr &= 0x00FF'FFFF;
#if ARM32_LOCKSTEP
        if (arm_ls.on) arm_ls.writes.push_back({addr, val, sz});
#endif
        if (addr < 0x80'0000) {
            cpu_mem_delay(sz);
            if constexpr(sz == 1) static_cast<u8 *>(RAM)[addr & 0x1F'FFFF] = val;
            else if constexpr(sz == 2) static_cast<u16 *>(RAM)[(addr & 0x1F'FFFF) >> 1] = val;
            else if constexpr(sz == 4) static_cast<u32 *>(RAM)[(addr & 0x1F'FFFF) >> 2] = val;
            else if constexpr(sz == 8) static_cast<u64 *>(RAM)[(addr & 0x1F'FFFF) >> 3] = val;
            else NOGOHERE;
            return;
        }
        timing.next_block_cycle += ARM_CYC;
        bool success = true;
        write_reg<sz, do_debug>(0x80'0000 | (addr & 0x7FFF), val, &success);
    }

    void cpu_mem_delay(u8 sz);

    template<u8 sz, bool do_debug>
    u64 read_reg(u32 addr, bool *success) {
        static constexpr u32 mszmask[9] = { 0, 0xF'FFFF, 0xF'FFFE, 0, 0xF'FFFC, 0, 0, 0, 0xF'FFF8 };
        addr &= mszmask[sz];
        addr |= 0x80'0000;
        u64 value = read_reg8(addr, success);
        if constexpr (sz >= 2) value |= read_reg8(addr + 1, success) << 8;
        if constexpr (sz >= 4) {
            value |= read_reg8(addr + 2, success) << 16;
            value |= read_reg8(addr + 3, success) << 24;
        }
        if constexpr (sz == 8) {
            value |= read_reg8(addr + 4, success) << 32;
            value |= read_reg8(addr + 5, success) << 40;
            value |= read_reg8(addr + 6, success) << 48;
            value |= read_reg8(addr + 7, success) << 56;
        }
        if (!*success) {
            static u32 last_warned = 0xFFFFFFFF;
            if (addr != last_warned) {
                DC_DIAGF("\nAICA missed reg read %08x(%d)", addr, sz);
                last_warned = addr;
            }
        }
        return value;
    }

    template<u8 sz, bool do_debug>
    void write_reg(u32 addr, u64 val, bool *success) {
        static constexpr u32 mszmask[9] = { 0, 0xF'FFFF, 0xF'FFFE, 0, 0xF'FFFC, 0, 0, 0, 0xF'FFF8 };
        addr &= mszmask[sz];
        addr |= 0x80'0000;
        write_reg8(addr, val & 0xFF, success);
        if constexpr (sz >= 2) write_reg8(addr+1, (val >> 8) & 0xFF, success);
        if constexpr (sz >= 4) {
            write_reg8(addr+2, (val >> 16) & 0xFF, success);
            write_reg8(addr+3, (val >> 24) & 0xFF, success);
        }
        if constexpr (sz == 8) {
            write_reg8(addr+4, (val >> 32) & 0xFF, success);
            write_reg8(addr+5, (val >> 40) & 0xFF, success);
            write_reg8(addr+6, (val >> 48) & 0xFF, success);
            write_reg8(addr+7, (val >> 56) & 0xFF, success);
        }
        if (!*success) {
            static u32 last_warned = 0xFFFFFFFF;
            if (addr != last_warned) {
                printf("\nAICA missed reg write to %08x(%d): %08llx", addr, sz, val);
                last_warned = addr;
            }
        }
    }

    u64 read_reg8(u32 addr, bool *success);

    struct {
        u32 cpu_reset_id{};
    } trace{};

    void write_reg8(u32 addr, u16 val, bool *success);

    void schedule_first();
    void try_dma();
    void pause_cpu();
    void unpause_cpu();

    bool cpu_paused{};

    u8 regsmem[0x8000]{};
    struct {
        u32 ARMRST{};
        // 0x2C01, the high byte of the ARMRST word: kept as written and read back. Its bits 1-0 (the word's
        // bits 9-8) select the video output: the boot ROM writes 0 with a VGA cable and 3 with a TV one, and
        // games read the cable type back from it (0 VGA, 2 RGB, 3 composite).
        u8 VREG{};

        u32 MVOL{}; // Main volume??
        u32 VER{};
        u32 DAC18B{};
        u32 MEM8MB{};
        u32 MONO{};
        u32 MSLC{}; // Monitor channel #

        union {
            struct {
                u32 EFPAN : 5;
                u32 _ : 3;
                u32 EFSDL : 4;
            };
            u32 u{};
        } DSP_OUT_1[18]; // 0..15 = EFREG[0..15], 16/17 = EXTS L/R

        u32 RBP{};

        u32 DMEA{};
        u32 DGATE{};
        u32 DRGA{};
        u32 DDIR{};
        u32 DEXE{};
        u32 DLG{};

        u32 MRWINH{};
        u32 TSCD{};

        u8 MIBUF{}, MOBUF{};
        u32 TSTB0{};
        u32 RBL{};
        u32 MOFUL{};
        u32 MOEMP{1};
        u32 MIOVF{};
        u32 MIFUL{};
        u32 AFSET{};

        // SCIPD - irq.IF
        // SCIEB - irq.IE
        // SCIRE - no value stored
        u32 SCILV0{0x18}, SCILV1{0x50}, SCILV2{0x08};

        u32 MC_IE{}; // MCIEB
        u32 MC_IF{}; // MCIPD
        u32 RP{};
        // MCIRE - no value stored

        u32 INTREQ{}; // Interrupt request #
    } regs{};
    struct {
        u16 COEF[128];
        u32 MADRS[64];
        u64 MPRO[128];
        u32 TEMP[128];
        u32 MEMS[32];
        u32 MEMS_L[32]; // lower value to latch on write to HI
        u32 MIXS[16];
        u32 EFREG[16];
        u32 EXTS[2];

        u32 MDEC_CT{1}; // ring-buffer sample counter, -1 each sample, reloads at 0
        bool stopped{true};
        bool dirty{true};
        struct dsp_op {
            u8 TRA, TWA, IWA, EWA, MASA, IRA, YSEL, SHFT;
            bool TWT, XSEL, IWT, TABLE, MWT, MRD, EWT, ADRL, FRCL, YRL, NEGB, ZERO, BSEL, NOFL, ADREB, NXADR;
        } op[128]{};
        void (*jit)(core *){};
        u64 jit_hash{};
        bool jit_pending{};
        void *mir_ctx{};
    } dsp{};

    struct {
        double master_clock_speed{};
        double cpu_speed{};

        double cpu_divisor{};
        f64 arm_block_budget{};
        double rtc_divisor{};
        double audio_divisor{};
        double ram_16bit_divisor{};
        double transfer_32_bytes{};

        f64 last_ram_cycle{};
        f64 next_rtc_cycle{};
        f64 next_audio_cycle{};
        u64 next_block_cycle{};
        u64 arm_budget_scaled{};

        double cpu_accumulated_waits{};
        i64 cpu_surplus{};

        bool cpu_still_sched{};
        u32 cpu_sched_id{};
    } timing{};
    struct {
        u32 counter{};
        u32 enable_write{};
    } rtc{};

    void reset();
    void *RAM{};

    void init_arm();
    template<bool do_debug> void cpu_tick();
    template<bool do_debug> void run_arm_block();
    template<bool do_debug> void run_arm_block(u64 block_end);
    void rtc_tick();
    template<bool do_debug> void audio_tick();
    template<bool do_debug> void gen_one_sample(u64 schedule_target);
    void dsp_decode();
    void run_dsp();
    void compile_dsp();
    void compile_dsp_if_pending();
    u64 dsp_mpro_hash() const;
    void raise_interrupt(int num);
    void recalc_interrupts_arm();
    void recalc_interrupts_sh4();
    void kyonex();
    u32 old_interrupt_out{};

    void *ext_irq_ptr{};
    void (*ext_irq)(void *ptr, bool is_true);

    struct {
        u32 IE{};//{0x48};
        u32 IF{};
    } irq{};

    DBG_START
    DBG_LOG_VIEW_SIMPLE
    DBG_END

private:
    void schedule_next_cpu_tick();
    void schedule_next_rtc_tick();
    void schedule_next_audio_tick();
    void setRTC_now();
    void deschedule_cpu();
};
}
