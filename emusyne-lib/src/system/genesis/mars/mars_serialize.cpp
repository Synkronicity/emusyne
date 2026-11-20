#include "mars.h"
#include "../genesis_bus.h"
#include "helpers/serialize/serialize.h"

namespace genesis {

void MARS::serialize(serialized_state &state)
{
    msh2.serialize(state);
    ssh2.serialize(state);
#define S(x) Sadd(state, &(x), sizeof(x))
    S(sdram); S(fb); S(vector_l4); S(sys);
    S(fb_fill_done); S(bus_until); S(wr_end); S(fb_q); S(fb_q_pos); S(fb_drain_end); S(bus_last_owner); S(bus_touch); S(comm_hist);
    S(vdp);
    S(pwm);
    S(pwm_held_l); S(pwm_held_r);
    S(block_sh2); S(block_period_mclk); S(steady_block_sh2);
    S(boot_interleave); S(boot_interleave_frames); S(frames_since_reset);
    S(hint_counter); S(pwm_tm_div); S(pwm_next_period); S(pwm_audio_period_mclk);
    S(sh2_next_fire); S(pwm_next_fire);
#undef S
}

void MARS::deserialize(serialized_state &state)
{
    msh2.deserialize(state);
    ssh2.deserialize(state);
#define L(x) Sload(state, &(x), sizeof(x))
    L(sdram); L(fb); L(vector_l4); L(sys);
    L(fb_fill_done); L(bus_until); L(wr_end); L(fb_q); L(fb_q_pos); L(fb_drain_end); L(bus_last_owner); L(bus_touch); L(comm_hist);
    auto md_vdp = vdp.md_vdp; L(vdp); vdp.md_vdp = md_vdp;
    L(pwm);
    L(pwm_held_l); L(pwm_held_r);
    L(block_sh2); L(block_period_mclk); L(steady_block_sh2);
    L(boot_interleave); L(boot_interleave_frames); L(frames_since_reset);
    L(hint_counter); L(pwm_tm_div); L(pwm_next_period); L(pwm_audio_period_mclk);
    L(sh2_next_fire); L(pwm_next_fire);
#undef L
}

} // namespace genesis
