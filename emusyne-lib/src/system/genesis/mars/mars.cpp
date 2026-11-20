#include "mars.h"
#include "../genesis_bus.h"

namespace genesis {

MARS::MARS(core *gen_in) :
    gen(gen_in)
{
    wire_sh2_bus();

    vdp.md_vdp = &gen->vdp;

    msh2.set_sci_peer(&ssh2);
    ssh2.set_sci_peer(&msh2);

    msh2.set_bsc_master(true);
    ssh2.set_bsc_master(false);

    msh2.wire_peripheral_clocks(&gen->scheduler, 7, 3);
    ssh2.wire_peripheral_clocks(&gen->scheduler, 7, 3);

    reset();
}

void MARS::reset()
{
    memset(sdram, 0, sizeof(sdram));
    memset(fb, 0, sizeof(fb));
    vector_l4 = 0;

    msh2.reset();
    ssh2.reset();
    vdp.reset();
    vdp.bitmap_mode.pal = gen->PAL ? 0 : 1; // 32X region bit reads inverse of MD version PAL; cart security stub traps on mismatch
    pwm.reset();
    sys = {};
    sys.cart_absent = (gen->cart.ROM.size == 0);
    sys.ren = true;
    sys.adapter_reset = true;
    for (auto &h : comm_hist) h = {};
    hint_counter = 0;
    fb_fill_done = 0;
    bus_until = 0;
    wr_end[0] = wr_end[1] = 0;
    for (auto &q : fb_q) for (auto &e : q) e = 0;
    fb_q_pos[0] = fb_q_pos[1] = 0;
    fb_drain_end[0] = fb_drain_end[1] = 0;
    bus_last_owner = 2;
    bus_touch[0] = bus_touch[1] = 0;
    pwm_tm_div = 0;
    pwm_held_l = pwm_held_r = 0.0f;
    pwm_next_period = 0;
    msh2.set_IRL(0);
    ssh2.set_IRL(0);
    frames_since_reset = 0;
    apply_per_game_defaults();
    refresh_interleave();
}

void MARS::load_bios(const u8 *g, size_t gn, const u8 *m, size_t mn, const u8 *s, size_t sn)
{
    if (g && gn) memcpy(bios_68k, g, gn < sizeof(bios_68k) ? gn : sizeof(bios_68k));
    if (m && mn) memcpy(bios_m, m, mn < sizeof(bios_m) ? mn : sizeof(bios_m));
    if (s && sn) memcpy(bios_s, s, sn < sizeof(bios_s) ? sn : sizeof(bios_s));
    have_bios = (m && mn) && (s && sn);
}

void MARS::apply_per_game_defaults()
{
    boot_interleave = 0;
    boot_interleave_frames = 0;

    const auto &rom = gen->cart.ROM;
    if (!rom.ptr || rom.size < 0x190) return;
    const char *serial = static_cast<const char *>(rom.ptr) + 0x180;
    auto serial_has = [&](const char *needle) -> bool {
        size_t nl = 0; while (needle[nl]) nl++;
        for (size_t i = 0; i + nl <= 14; i++) {
            size_t j = 0; while (j < nl && serial[i + j] == needle[j]) j++;
            if (j == nl) return true;
        }
        return false;
    };

    if (serial_has("MK-84518")) {
        boot_interleave = 3;
        boot_interleave_frames = 300;
    }
}

void MARS::vdp_enter_vblank()
{
    vdp.fb_display = vdp.fs_pending;
    vdp.frame_ctrl |= 0x8000;
    hint_counter = sys.hcount;
    raise_v(2);

    if (boot_interleave && frames_since_reset < boot_interleave_frames) {
        frames_since_reset++;
        refresh_interleave();
    }
}

void MARS::vdp_active_line(u32 line)
{
    if (line == 0) {
        vdp.frame_ctrl &= ~0x8000;
        sys.sh[0].pend_v = false;
        sys.sh[1].pend_v = false;
        recompute_irl(0);
        recompute_irl(1);
    }
    if (hint_counter == 0) { raise_h(2); hint_counter = sys.hcount; }
    else hint_counter--;
}

void MARS::vdp_vblank_line()
{
    if (!sys.hen) return;
    if (hint_counter == 0) { raise_h(2); hint_counter = sys.hcount; }
    else hint_counter--;
}

void MARS::vdp_composite_line(u16 *md_line, u32 line, bool h40)
{
    vdp.composite_line(fb[vdp.fb_display], md_line, line, h40);
}

} // namespace genesis
