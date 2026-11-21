#include <ctime>
#include <cmath>
#include <algorithm>
#include <chrono>

#include "helpers/multisize_memaccess.h"

#include "dc_aica.h"
#include "../dc_bus.h"
#include "system/dreamcast/dc_diag.h"

#include <cstdlib>
#include <cstring>
#include <deque>

#if DC_EVCOUNT
extern u64 g_ev_total, g_sh4_segments;
#endif
#if DC_ARM_INS
namespace DREAMCAST { extern u64 g_aica_dma_runs; }
#endif

namespace DREAMCAST::AICA {
#if DC_LOCKSTEP_DIAG
std::deque<u32> g_rtc_fifo;
i32 g_rtc_replay = 0;
u32 rtc_fifo(u32 live) {
    if (g_rtc_replay == 1) {
        g_rtc_fifo.push_back(live);
        return live;
    }
    if (g_rtc_replay == 2 && !g_rtc_fifo.empty()) {
        u32 value = g_rtc_fifo.front();
        g_rtc_fifo.pop_front();
        return value;
    }
    return live;
}

void rtc_fifo_record() {
    g_rtc_replay = 1;
    g_rtc_fifo.clear();
}

void rtc_fifo_replay() { g_rtc_replay = 2; }
#endif
void timer::tick() {
    // AICA timer: an 8-bit count; the interrupt fires when the count overflows 0xFF->0x00.
    if (--c_step == 0) {
        c_step = m_step;
        regs.TIM++;
        if (regs.TIM == 0) bus->raise_interrupt(6 + num);
    }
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
                u32 level0 = (regs.SCILV0 >> sci_idx) & 1;
                u32 level1 = (regs.SCILV1 >> sci_idx) & 1;
                u32 level2 = (regs.SCILV2 >> sci_idx) & 1;
                regs.INTREQ &= ~7;
                regs.INTREQ |= level0 | (level1 << 1) | (level2 << 2);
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
    u64 t0 = dbg_now_ns();
    th->cpu_tick<do_debug>();
    th->dbg_t_arm += dbg_now_ns() - t0;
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
    u64 t0 = dbg_now_ns();
    th->audio_tick<do_debug>();
    th->dbg_t_snd += dbg_now_ns() - t0;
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

void core::deschedule_cpu() {
    if (timing.cpu_still_sched) {
        scheduler->delete_if_exist(timing.cpu_sched_id);
    }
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
        auto &channel = channels[i];
        channel.num = i;
        channel.bus = this;
        channel.disable();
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
        f64 ticks = static_cast<f64>(g_aica_time_ticks);
        fprintf(stderr, "[aica-time] ticks=%llu  ns/tick: arm=%.0f chan=%.0f dsp=%.0f other=%.0f total=%.0f  share%%: arm=%.1f chan=%.1f dsp=%.1f\n",
            (unsigned long long)g_aica_time_ticks, g_aica_ns_arm / ticks, g_aica_ns_chan / ticks, g_aica_ns_dsp / ticks,
            (g_aica_ns_tick - g_aica_ns_arm - g_aica_ns_chan - g_aica_ns_dsp) / ticks, g_aica_ns_tick / ticks,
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
inline i32 tl_att(i32 sample, u32 att) { return att < 256 ? static_cast<i32>((static_cast<i64>(sample) * tl_lut[att]) >> 15) : 0; }
// DSP input send: 20-bit, not 16-bit: a full-scale slot lands as a 20-bit MIXS value; the DSP then
// promotes MIXS<<4 to 24-bit.
inline i32 tl_att_dsp(i32 sample, u32 att) { return att < 256 ? static_cast<i32>((static_cast<i64>(sample) * tl_lut[att]) >> 11) : 0; }
inline i32 vol_att(i32 sample, u32 vol) { return static_cast<i32>((static_cast<i64>(sample) * volume_lut[vol & 0xF]) >> 15); }
}

#include "channel.inc"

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
    if (cdda_mix) {
        i32 cdda_left = 0, cdda_right = 0;
        cdda_mix(cdda_ctx, cdda_left, cdda_right);
        dsp.EXTS[0] = static_cast<u16>(static_cast<i16>(CLAMP(cdda_left, -0x8000, 0x7FFF)));
        dsp.EXTS[1] = static_cast<u16>(static_cast<i16>(CLAMP(cdda_right, -0x8000, 0x7FFF)));
        out_l += cdda_left;
        out_r += cdda_right;
    }

#if DC_AICA_TIME
    t3 = now_ns();
#endif
    if (dsp.dirty) {
        dsp_decode();
        u64 mpro_hash = dsp_mpro_hash();
        if (mpro_hash != dsp.jit_hash) {
            dsp.jit = nullptr;
            dsp.jit_pending = true;
            dsp.jit_hash = mpro_hash;
        }
    }
    if (!dsp.stopped && !dsp_off) {
        // Hardware runs all 128 steps every output sample, so the wave-RAM delay line and MDEC_CT
        // always advance at 44.1 kHz.
        if (dsp.jit) dsp.jit(this); // 128 steps: MIXS/EXTS/MEMS -> EFREG
        else run_dsp();
#if DC_DSP_HASH
        {
            u64 hash = g_dsp_hash;
            for (u32 i = 0; i < 16; i++) {
                hash ^= dsp.EFREG[i];
                hash *= 1099511628211ull;
            }
            for (u32 i = 0; i < 128; i++) {
                hash ^= dsp.TEMP[i];
                hash *= 1099511628211ull;
            }
            for (u32 i = 0; i < 32; i++) {
                hash ^= dsp.MEMS[i];
                hash *= 1099511628211ull;
            }
            hash ^= dsp.MDEC_CT;
            hash *= 1099511628211ull;
            g_dsp_hash = hash;
        }
#endif
        // Effect return: mix EFREG[0..15] to the output via each slot's send level + pan;
        // the near side gets the full EFSDL-scaled value, the far side gets an extra pan
        // attenuation; 0x1x = left.
        for (u32 i = 0; i < 16; i++) {
            u32 sdl = regs.DSP_OUT_1[i].EFSDL & 0xF;
            if (!sdl) continue;
            i32 temp = vol_att(static_cast<i16>(dsp.EFREG[i]), sdl);
            u32 pan = regs.DSP_OUT_1[i].EFPAN & 0x1F;
            i32 far_side = vol_att(temp, 0xF - (pan & 0xF));
            if (pan & 0x10) {
                out_l += temp;
                out_r += far_side;
            } else {
                out_l += far_side;
                out_r += temp;
            }
        }
    }

#if DC_AICA_TIME
    {
        i64 t4 = now_ns();
        g_aica_ns_arm += t1 - t0;
        g_aica_ns_chan += t2 - t1;
        g_aica_ns_dsp += t4 - t3;
        g_aica_ns_tick += t4 - t0;
        g_aica_time_ticks++;
    }
#endif
    // Master volume: scales the final mix; 0xF = unity, 0 = mute.
    i32 master_volume = volume_lut[regs.MVOL & 0xF];
    out_l = static_cast<i32>((static_cast<i64>(out_l) * master_volume) >> 15);
    out_r = static_cast<i32>((static_cast<i64>(out_r) * master_volume) >> 15);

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
        f32 beep_sample = vmu_beep.value / 32768.0f;
        vmu_beep_ring->push(beep_sample, beep_sample);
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
    arm_code_lo = 0xFFFF'FFFF;
    arm_code_hi = 0;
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
