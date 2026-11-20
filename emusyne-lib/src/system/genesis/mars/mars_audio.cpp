#include "mars.h"
#include "../genesis_bus.h"

namespace genesis {

void MARS::pwm_sample(void *ptr, u64, u64 clock, u32 jitter)
{
    auto *th = static_cast<MARS *>(ptr);
    u64 now = clock - jitter;

    M32X_PWM &p = th->pwm;
    bool ch_on = (p.ctrl.lmd == 1 || p.ctrl.lmd == 2 || p.ctrl.rmd == 1 || p.ctrl.rmd == 2);
    const u32 pwm_period = (p.cycle - 1u) & 0xFFF; // cycle=1 -> period 0 = chip off; cycle=0 -> 4095
    bool enabled = ch_on && pwm_period != 0;

    u64 period;
    if (enabled) {
        period = (static_cast<u64>(pwm_period) * 7) / 3;
        if (period < 1) period = 1;
        if (th->pwm_ring) {
            u32 hz = static_cast<u32>((th->gen->clock.timing.second.cycles_per * 3) / (static_cast<u64>(pwm_period) * 7));
            th->pwm_ring->set_input_rate(hz ? hz : 1);
        }
        p.step(th->pwm_held_l, th->pwm_held_r);
        u32 tm_interval = p.ctrl.tm ? p.ctrl.tm : 16;
        if (++th->pwm_tm_div >= tm_interval) {
            th->pwm_tm_div = 0;
            th->raise_pwm(2);
            if (p.ctrl.rtp) { th->msh2.dmac_dreq(1, 1); th->ssh2.dmac_dreq(1, 1); }
        }
        if (th->pwm_ring) {
            f32 l = (p.ext_enable && p.ext_enable_l) ? th->pwm_held_l : 0.0f;
            f32 r = (p.ext_enable && p.ext_enable_r) ? th->pwm_held_r : 0.0f;
            th->pwm_ring->push(l, r);
        }
    } else {
        period = th->pwm_audio_period_mclk ? th->pwm_audio_period_mclk : 1000;
        th->pwm_held_l = th->pwm_held_r = 0.0f;
        if (th->pwm_ring) { th->pwm_ring->set_input_rate(PWM_AUDIO_RATE); th->pwm_ring->push(0.0f, 0.0f); }
    }

    th->pwm_next_fire = now + period;
    th->gen->scheduler.only_add_abs(static_cast<i64>(th->pwm_next_fire), 0, th, &pwm_sample, nullptr);
}

} // namespace genesis
