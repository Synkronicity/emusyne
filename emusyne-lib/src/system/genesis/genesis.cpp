#include <cassert>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <string>

#include "component/controller/genesis3/genesis3.h"
#include "component/controller/genesis6/genesis6.h"
#include "helpers/hardware_catalog.h"
#include "helpers/hardware_session.h"
#include "genesis.h"
#include "genesis_debugger.h"
#include "genesis_bus.h"
#include "genesis_cart.h"
#include "helpers/user.h"
#include "genesis_vdp.h"
#include "genesis_serialize.h"
#include "mars/mars.h"

#define TAG_SCANLINE 1
#define TAG_FRAME 2

jsm_system *genesis_new(jsm::systems kind)
{
    return new genesis::core(kind);
}

void genesis_delete(jsm_system *sys) {
    auto *th = dynamic_cast<genesis::core *>(sys);
    if (th->pios.cartridge.cartridge_port.unload_cart)
        th->pios.cartridge.cartridge_port.unload_cart(sys);
    delete th->mars;
}

namespace genesis {
u32 read_trace_z80(void *ptr, u32 addr) {
    auto *th = static_cast<core *>(ptr);
    return th->z80_bus_read<false>(addr, th->z80.pins.D, false);
}

u32 read_trace_m68k(void *ptr, u32 addr, u32 UDS, u32 LDS) {
    auto *th = static_cast<core *>(ptr);
    return th->mainbus_read<false>(addr, UDS, LDS, th->io.m68k.open_bus_data, false);
}

void core::audio_rings_ready()
{
    audio.ym_ring = pios.ym_audio.audio_channel.ring;
    audio.psg_ring = pios.psg_audio.audio_channel.ring;
    audio.master_cycles_per_audio_sample = static_cast<f64>(clock.ym2612.clock_divisor);
    if (mars) mars->pwm_ring = pios.pwm_audio.audio_channel.ring;
}

template<bool do_debug>
[[gnu::always_inline]] inline void core::cycle_m68k()
{
    timing.m68k_cycles++;
    refresh.external++; refresh.ram++;
    if constexpr(do_debug) {
        if (io.m68k.stuck) dbg_printf("\nSTUCK cyc %lld", *m68k.trace.cycles);
    }
    if (vdp.io.bus_locked) {
        if (m68k.pins.AS && !m68k.pins.DTACK) return;
    }

    m68k.cycle<do_debug>();
    if (m68k.pins.FC == 7) {
        // Auto-vector interrupts!
        m68k.pins.VPA = 1;
        refresh.prev_as = m68k.pins.AS;
        return;
    }
    {
        const bool as_rising = m68k.pins.AS && !refresh.prev_as;
        refresh.prev_as = m68k.pins.AS;
        if (as_rising && !vdp.io.bus_locked) {
            const u32 a = m68k.pins.Addr & 0xFFFFFF;
            if (a <= 0x7FFFFF) {
                while (refresh.external >= 128) refresh.external -= 128;
                if (refresh.external >= 121) { const i32 w = 128 - refresh.external; refresh.stall = w < 2 ? w : 2; refresh.external -= 128; }
            }
            else if (a >= 0xE00000) {
                while (refresh.ram >= 132) refresh.ram -= 132;
                if (refresh.ram >= 113) { const i32 w = 132 - refresh.ram; refresh.stall = w < 3 ? w : 3; refresh.ram = 0; }
            }
        }
    }
    if (m68k.pins.AS && (!m68k.pins.DTACK) && (!io.m68k.stuck) && (!vdp.io.bus_locked)) {
        if (refresh.stall > 0) { refresh.stall--; return; }
        if (!m68k.pins.RW) { // read
            io.m68k.open_bus_data = m68k.pins.D = mainbus_read<do_debug>(m68k.pins.Addr, m68k.pins.UDS, m68k.pins.LDS, m68k.regs.IRC & 0xFFFF, 1);

            m68k.pins.DTACK = !(io.m68k.VDP_FIFO_stall | io.m68k.VDP_prefetch_stall);
        }
        else { // write
            mainbus_write<do_debug>(m68k.pins.Addr, m68k.pins.UDS, m68k.pins.LDS, m68k.pins.D);
            m68k.pins.DTACK = !(io.m68k.VDP_FIFO_stall | io.m68k.VDP_prefetch_stall);
            if (io.m68k.VDP_FIFO_stall | io.m68k.VDP_prefetch_stall) io.m68k.stuck = 1;
        }
    }
}

template<bool do_debug>
static void c_vdp_z80_m68k(core* th, gensched_item *e)
{
    th->clock.master_cycle_count += e->clk_add_vdp;
    th->vdp.do_cycle<do_debug>();

    th->clock.master_cycle_count += e->clk_add_z80;
    th->cycle_z80<do_debug>();

    th->clock.master_cycle_count += e->clk_add_m68k;
    th->cycle_m68k<do_debug>();

    //assert((e->clk_add_m68k+e->clk_add_vdp+e->clk_add_z80) == 7);
}

template<bool do_debug>
static void c_z80_vdp_m68k(core* th, gensched_item *e)
{
    th->clock.master_cycle_count += e->clk_add_z80;
    th->cycle_z80<do_debug>();

    th->clock.master_cycle_count += e->clk_add_vdp;
    th->vdp.do_cycle<do_debug>();

    th->clock.master_cycle_count += e->clk_add_m68k;
    th->cycle_m68k<do_debug>();
    //assert((e->clk_add_m68k+e->clk_add_vdp+e->clk_add_z80) == 7);
}

template<bool do_debug>
static void c_vdp_m68k(core* th, gensched_item *e)
{
    th->clock.master_cycle_count += e->clk_add_vdp;
    th->vdp.do_cycle<do_debug>();

    th->clock.master_cycle_count += e->clk_add_m68k;
    th->cycle_m68k<do_debug>();
    //assert((e->clk_add_m68k+e->clk_add_vdp) == 7);
}

template<bool do_debug>
static void c_z80_m68k(core* th, gensched_item *e)
{
    th->clock.master_cycle_count += e->clk_add_z80;
    th->cycle_z80<do_debug>();

    th->clock.master_cycle_count += e->clk_add_m68k;
    th->cycle_m68k<do_debug>();
    //assert((e->clk_add_m68k+e->clk_add_z80) == 7);
}

template<bool do_debug>
static void c_m68k(core* th, gensched_item *e)
{
    th->cycle_m68k<do_debug>();
    th->clock.master_cycle_count += 7;
}

void core::create_scheduling_lookup_table()
{
    u32 lookup_add = 0;
    for (i32 cycles=16; cycles<24; cycles+=4) { // 4 and 5 are the two possible vdp divisors
        for (i32 tbl_entry = 0; tbl_entry < NUM_GENSCHED; tbl_entry++) {
            i32 z80_cycles = (tbl_entry / GENSCHED_MUL) + 1; // 0-14/1-15
            i32 vdp_cycles = (tbl_entry % GENSCHED_MUL) + 1; // 0-19/1-20
            assert(z80_cycles < 16);
            assert(vdp_cycles < 21);

            // Apply m68k divider, 7
            static constexpr i32 m68k_cycles = 7;

            z80_cycles -= m68k_cycles; // 6 = -1
            vdp_cycles -= m68k_cycles; // 7 = 0

            gensched_item *item_n = &scheduler_lookup[lookup_add + tbl_entry];
            gensched_item *item_y = &scheduler_lookup_debug[lookup_add + tbl_entry];

            // Determine which function to use
            if ((z80_cycles <= 0) && (vdp_cycles <= 0)) {
                if (z80_cycles < vdp_cycles) {
                    item_n->callback = &c_z80_vdp_m68k<false>;
                    item_y->callback = &c_z80_vdp_m68k<true>;

                    i32 num = m68k_cycles + z80_cycles;
                    item_n->clk_add_z80 = item_y->clk_add_z80 = num;

                    num = vdp_cycles - z80_cycles;
                    item_n->clk_add_vdp = item_y->clk_add_vdp = num;

                    item_n->clk_add_m68k = item_y->clk_add_m68k = m68k_cycles - (item_n->clk_add_z80 + item_n->clk_add_vdp);
                }
                else {
                    item_n->callback = &c_vdp_z80_m68k<false>;
                    item_y->callback = &c_vdp_z80_m68k<true>;

                    i32 num = m68k_cycles + vdp_cycles;
                    item_n->clk_add_vdp = item_y->clk_add_vdp = num;

                    num = z80_cycles - vdp_cycles;
                    item_n->clk_add_z80 = item_y->clk_add_z80 = num;

                    item_n->clk_add_m68k = item_y->clk_add_m68k = m68k_cycles - (item_n->clk_add_z80 + item_n->clk_add_vdp);
                }
                z80_cycles += 15;
                vdp_cycles += cycles;
            }
            else if (z80_cycles <= 0) { // just Z80
                item_n->callback = &c_z80_m68k<false>;
                item_y->callback = &c_z80_m68k<true>;

                i32 num = m68k_cycles + z80_cycles;
                item_n->clk_add_z80 = item_y->clk_add_z80 = num;

                item_n->clk_add_m68k = item_y->clk_add_m68k = m68k_cycles - item_n->clk_add_z80;

                z80_cycles += 15;
            }
            else if (vdp_cycles <= 0) { // just VDP
                item_n->callback = &c_vdp_m68k<false>;
                item_y->callback = &c_vdp_m68k<true>;

                i32 num = m68k_cycles + vdp_cycles;
                item_n->clk_add_vdp = item_y->clk_add_vdp = num;

                item_n->clk_add_m68k = item_y->clk_add_m68k = m68k_cycles - item_n->clk_add_vdp;

                vdp_cycles += cycles;
            }
            else {
                item_n->callback = &c_m68k<false>;
                item_y->callback = &c_m68k<true>;
            }

            // Encode values of next to tbl_entry
            // Index = (z80-1 * x) + vdp-1
            assert(z80_cycles>0);
            assert(z80_cycles < 16);
            assert(vdp_cycles>0);
            assert(vdp_cycles<21);
            u32 ni = ((z80_cycles - 1) * GENSCHED_MUL) + (vdp_cycles - 1);
            assert(ni < NUM_GENSCHED);
            item_y->next_index = ni;
            item_n->next_index = ni;
        }
        lookup_add += NUM_GENSCHED;
    }
}

template<bool do_debug>
void core::block_step(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    u32 lu = ((th->clock.vdp.clock_divisor >> 2) - 4);
    assert(lu <= 1);
    lu *= NUM_GENSCHED;

    gensched_item *e;
    if constexpr(do_debug) {
        e = &th->scheduler_lookup_debug[lu + th->scheduler_index];
    }
    else {
        e = &th->scheduler_lookup[lu + th->scheduler_index];
    }
    e->callback(th, e);
    u32 ni = e->next_index;
    th->scheduler_index = ni;
}

template<bool do_debug>
static u16 gen_speed_read16(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u32 *out_wait)
{
    auto *th = static_cast<core *>(ptr);
    *out_wait = 0;
    u16 v = th->mainbus_read<do_debug>(addr, uds, lds, th->m68k.regs.IRC & 0xFFFF, 1);
    th->io.m68k.open_bus_data = v;
    if (th->vdp.fifo.len != 0 || th->vdp.command.pending || th->io.m68k.stuck) th->m68k.speed_break = true;
    return v;
}

template<bool do_debug>
static void gen_speed_write16(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u16 data, u32 *out_wait)
{
    auto *th = static_cast<core *>(ptr);
    *out_wait = 0;
    th->mainbus_write<do_debug>(addr, uds, lds, data);
    if (th->vdp.fifo.len != 0 || th->vdp.command.pending || th->io.m68k.stuck) th->m68k.speed_break = true;
}

void core::set_m68k_speed_mode(bool on)
{
    if (on)
        m68k.set_speed_mode(this, &gen_speed_read16<false>, &gen_speed_read16<true>,
                                  &gen_speed_write16<false>, &gen_speed_write16<true>);
    else
        m68k.mode = M68x::exec_mode::cycle_stepped;
}

template<bool do_debug>
void core::block_step_fast(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);

    if (th->vdp.command.pending || th->vdp.fifo.len != 0) {
        block_step<do_debug>(ptr, key, clock, jitter);
        return;
    }

    if (th->m68k.mode == M68x::exec_mode::speed_68000) {
        // m68k: master cycles, 7/clock
        i64 n = static_cast<i64>(key) / 7;
        if (n < 1) n = 1;
        i64 ran = th->m68k.run_speed<do_debug>(n);
        th->fast_z80_accum += 7 * ran;
        while (th->fast_z80_accum >= 15) { th->fast_z80_accum -= 15; th->cycle_z80<do_debug>(); }
        th->clock.master_cycle_count += 7 * ran;
        return;
    }

    const i64 horizon = th->scheduler.run_horizon;
    for (;;) {
        th->fast_z80_accum += 7;
        if (th->fast_z80_accum >= 15) {
            th->fast_z80_accum -= 15;
            th->cycle_z80<do_debug>();
        }

        th->cycle_m68k<do_debug>();
        th->clock.master_cycle_count += 7;

        const i64 now = static_cast<i64>(th->clock.master_cycle_count);
        if constexpr (do_debug) {
            if (::dbg.do_break) return;
        }
        if (th->scheduler.next_event_tc <= now || now >= horizon) return;
        if (th->vdp.command.pending || th->vdp.fifo.len != 0 || th->m68k.mode == M68x::exec_mode::speed_68000) return;
    }
}

void core::apply_vdp_mode()
{
    if (fast_vdp) {
        scheduler.run.func[0] = &block_step_fast<false>;
        scheduler.run.func[1] = &block_step_fast<true>;
    }
    else {
        scheduler.run.func[0] = &block_step<false>;
        scheduler.run.func[1] = &block_step<true>;
    }
}

core::core(jsm::systems in_kind) :
    clock(in_kind),
    scheduler(&clock.master_cycle_count),
    ym2612(YM2612::OPN2V_ym2612, &clock.master_cycle_count, 32 * 7 * 6),
    vdp(this)
{
    kind = in_kind;
    io.controller_port1.index = 0;
    io.controller_port1.host = {&clock.master_cycle_count, clock.timing.second.cycles_per};
    io.controller_port2.index = 1;
    io.controller_port2.host = {&clock.master_cycle_count, clock.timing.second.cycles_per};
    io.controller_port_ext.index = 2;
    io.controller_port_ext.host = {&clock.master_cycle_count, clock.timing.second.cycles_per};
    has.load_BIOS = false;
    has.save_state = true;
    create_scheduling_lookup_table();
    scheduler.max_block_size = 20;
    fast_vdp = core_option_default(kind, "fast_vdp") != 0;
    scheduler.run.ptr = this;
    apply_vdp_mode();
    if (core_option_default(kind, "m68k_speed") != 0) set_m68k_speed_mode(true);
    PAL = kind == jsm::systems::MEGADRIVE_PAL || kind == jsm::systems::MEGADRIVE_PAL_32X;
    snprintf(label, sizeof(label), "Sega Genesis");

    jsm_debug_read_trace dt;
    dt.read_trace = &read_trace_z80;
    dt.read_trace_m68k = &read_trace_m68k;
    dt.ptr = static_cast<void *>(this);

    m68k.setup_tracing(&dt, &timing.m68k_trace_cycles);
    z80.setup_tracing(&dt, &clock.master_cycle_count);
    jsm.described_inputs = false;

    if (kind == jsm::systems::SEGA_32X || kind == jsm::systems::MEGADRIVE_PAL_32X) {
        snprintf(label, sizeof(label), PAL ? "Sega 32X (PAL)" : "Sega 32X");
        has.load_BIOS = true;
        mars = new MARS(this);
        mars->attach(&scheduler);
        mars->set_interleave(core_option_default(kind, "sh2_interleave"));
        bool sh2_cached = core_option_default(kind, "sh2_cached") != 0;
        mars->msh2.cached_mode = sh2_cached;
        mars->ssh2.cached_mode = sh2_cached;
    }

    register_scheduler_callbacks();
}

void core::load_symbols() {
    // Hard-coded to sonic 1 symbols atm
    FILE *f = fopen((std::string(get_user_dir()) + "/s1symbols").c_str(), "r");
    if (!f) abort();
    char buf[200];
    debugging.num_symbols = 0;
    while (fgets(buf, sizeof(buf), f)) {
        char *name = strchr(buf, '=');
        if (!name) continue;
        *name++ = 0;
        name[strcspn(name, "\n")] = 0;
        u32 addr = atoi(buf);
        debugging.symbols[debugging.num_symbols].addr = addr;
        snprintf(debugging.symbols[debugging.num_symbols].name, 50, "%s", name);
        debugging.num_symbols++;
        if (debugging.num_symbols >= 20000) abort();
    }
    fclose(f);
}

static inline f32 i16_to_float(i16 val)
{
    return ((static_cast<f32>(static_cast<i32>(val) + 32768) / 65535.0f) * 2.0f) - 1.0f;
}

static void run_ym2612(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    th->timing.ym2612_cycles++;
    u64 cur = clock - jitter;
    th->scheduler.only_add_abs(cur+th->clock.ym2612.clock_divisor, 0, th, &run_ym2612, nullptr);
    th->ym2612.cycle();

    f32 ym_l = 0.0f, ym_r = 0.0f;
    if (th->ym2612.ext_enable) {
        // full-scale = 6 channels x +/-8192
        ym_l = static_cast<f32>(th->ym2612.mix.left_output) * (1.0f / 49152.0f);
        ym_r = static_cast<f32>(th->ym2612.mix.right_output) * (1.0f / 49152.0f);
    }
    th->audio.ym_ring->push(ym_l, ym_r);
}

static void run_psg(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    th->timing.psg_cycles++;
    u64 cur = clock - jitter;
    th->scheduler.only_add_abs(cur+th->clock.psg.clock_divisor, 0, th, &run_psg, nullptr);
    th->psg.cycle();
    if (th->audio.psg_ring) {
        f32 raw = static_cast<f32>(th->psg.mix_sample(false)) / 32764.0f;
        if (raw < -1.0f) raw = -1.0f;
        if (raw > 1.0f) raw = 1.0f;
        f32 psg = th->psg.ext_enable ? raw : 0.0f;
        f32 &lp = th->audio.psg_lpf_state;
        lp += 0.0767f * (psg - lp); // console RC one-pole ~2840 Hz @ 223.7 kHz
        th->audio.psg_ring->push(lp, lp);
    }
}

static void sample_audio_debug_max(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    debug_waveform *psg_dw = &th->dbg.waveforms_psg.main.get();
    debug_waveform *ym_dw = &th->dbg.waveforms_ym2612.main.get();
    debug_waveform *pwm_dw = th->mars ? &th->dbg.waveforms_pwm.main.get() : nullptr;
    debug_waveform *pwm_l = th->mars ? &th->dbg.waveforms_pwm.chan[0].get() : nullptr;
    debug_waveform *pwm_r = th->mars ? &th->dbg.waveforms_pwm.chan[1].get() : nullptr;
    bool psg_full = psg_dw->user.buf_pos >= psg_dw->samples_requested;
    bool ym_full = ym_dw->user.buf_pos >= ym_dw->samples_requested;
    bool pwm_full = !pwm_dw || (pwm_dw->user.buf_pos >= pwm_dw->samples_requested &&
                                pwm_l->user.buf_pos >= pwm_l->samples_requested &&
                                pwm_r->user.buf_pos >= pwm_r->samples_requested);
    if (psg_full && ym_full && pwm_full) return;
    if (!psg_full) {
        static_cast<f32 *>(psg_dw->buf.ptr)[psg_dw->user.buf_pos] = i16_to_float(th->psg.mix_sample(true));
        psg_dw->user.buf_pos++;
    }
    if (!ym_full) {
        static_cast<f32 *>(ym_dw->buf.ptr)[ym_dw->user.buf_pos] = i16_to_float(th->ym2612.mix.mono_output);
        ym_dw->user.buf_pos++;
    }
    if (pwm_dw) {
        if (pwm_dw->user.buf_pos < pwm_dw->samples_requested)
            static_cast<f32 *>(pwm_dw->buf.ptr)[pwm_dw->user.buf_pos++] = 0.5f * (th->mars->pwm_held_l + th->mars->pwm_held_r);
        if (pwm_l->user.buf_pos < pwm_l->samples_requested)
            static_cast<f32 *>(pwm_l->buf.ptr)[pwm_l->user.buf_pos++] = th->mars->pwm_held_l;
        if (pwm_r->user.buf_pos < pwm_r->samples_requested)
            static_cast<f32 *>(pwm_r->buf.ptr)[pwm_r->user.buf_pos++] = th->mars->pwm_held_r;
    }
    th->audio.next_sample_cycle_max += th->audio.master_cycles_per_max_sample;
    th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_sample_cycle_max), 0, th, &sample_audio_debug_max, nullptr);
}

static void sample_audio_debug_min(void *ptr, u64 key, u64 clock, u32 jitter)
{
    auto *th = static_cast<core *>(ptr);
    bool any_remaining = false;
    for (u32 j = 0; j < 4; j++) {
        debug_waveform *dw = &th->dbg.waveforms_psg.chan[j].get();
        if (dw->user.buf_pos < dw->samples_requested) {
            static_cast<f32 *>(dw->buf.ptr)[dw->user.buf_pos] = i16_to_float(th->psg.sample_channel(j) * 4);
            dw->user.buf_pos++;
            any_remaining = true;
        }
    }
    for (u32 j = 0; j < 6; j++) {
        debug_waveform *dw = &th->dbg.waveforms_ym2612.chan[j].get();
        if (dw->user.buf_pos < dw->samples_requested) {
            dw->user.next_sample_cycle += dw->user.cycle_stride;
            static_cast<f32 *>(dw->buf.ptr)[dw->user.buf_pos] = i16_to_float(th->ym2612.sample_channel(j) << 2);
            dw->user.buf_pos++;
            any_remaining = true;
        }
    }
    if (!any_remaining) return;
    th->audio.next_sample_cycle_min += th->audio.master_cycles_per_min_sample;
    th->scheduler.only_add_abs(static_cast<i64>(th->audio.next_sample_cycle_min), 0, th, &sample_audio_debug_min, nullptr);
}

void core::reset_audio_schedule(u64 now)
{
    audio.cycles = 0;
    audio.next_debug_cycle = 0;
    audio.next_sample_cycle_max = audio.master_cycles_per_max_sample > 0 ? now + audio.master_cycles_per_max_sample : 0;
    audio.next_sample_cycle_min = audio.master_cycles_per_min_sample > 0 ? now + audio.master_cycles_per_min_sample : 0;
    audio.next_sample_cycle = audio.master_cycles_per_audio_sample > 0 ? now + audio.master_cycles_per_audio_sample : 0;
}

void core::schedule_first()
{
    const u64 now = clock.master_cycle_count;
    const u64 ym_divisor = clock.ym2612.clock_divisor > 0 ? static_cast<u64>(clock.ym2612.clock_divisor) : 1;
    const u64 psg_divisor = clock.psg.clock_divisor > 0 ? static_cast<u64>(clock.psg.clock_divisor) : 1;

    scheduler.only_add_abs(static_cast<i64>(now + ym_divisor), 0, this, &run_ym2612, nullptr);
    scheduler.only_add_abs(static_cast<i64>(now + psg_divisor), 0, this, &run_psg, nullptr);
    vdp.schedule_first();
}

void core::reschedule_from_state()
{
    scheduler.clear();

    const u64 now = clock.master_cycle_count;
    reset_audio_schedule(now);

    const u64 ym_divisor = clock.ym2612.clock_divisor > 0 ? static_cast<u64>(clock.ym2612.clock_divisor) : 1;
    const u64 psg_divisor = clock.psg.clock_divisor > 0 ? static_cast<u64>(clock.psg.clock_divisor) : 1;
    scheduler.only_add_abs(static_cast<i64>(now + ym_divisor), 0, this, &run_ym2612, nullptr);
    scheduler.only_add_abs(static_cast<i64>(now + psg_divisor), 0, this, &run_psg, nullptr);
    vdp.reschedule_from_state();
    if (mars) mars->reschedule_from_state();
}

void core::register_scheduler_callbacks()
{
    scheduler.register_callback(this, &run_ym2612, &run_ym2612, nullptr);
    scheduler.register_callback(this, &run_psg, &run_psg, nullptr);
    scheduler.register_callback(this, &sample_audio_debug_max, &sample_audio_debug_max, nullptr);
    scheduler.register_callback(this, &sample_audio_debug_min, &sample_audio_debug_min, nullptr);
    vdp.register_scheduler_callbacks(scheduler);
    if (mars) mars->register_scheduler_callbacks();
}

static void genesisIO_load_cart(jsm_system *sys, multi_file_set &mfs, physical_io_device &which_pio)
{
    auto *th = dynamic_cast<core *>(sys);
    BUF* b = &mfs.files[0].buf;

    th->cart.load_ROM_from_RAM(static_cast<char *>(b->ptr), b->size, &which_pio, &th->io.SRAM_enabled);

    // Everdrive Extended-SSF bank-31 battery SRAM
    physical_io_device &sram = th->pios.sram;
    th->cart.ssf_sram31 = nullptr;
    if (th->cart.kind == sc_ssf) {
        sram.nvram.store.requested_size = 0x40000;
        sram.nvram.store.persistent = true;
        th->cart.ssf_sram31 = &sram.nvram.store;
    } else {
        sram.nvram.store.requested_size = 0;
    }

    if ((th->cart.header.region_japan) && (!th->cart.header.region_usa)) {
        th->v_opts.JP = 1;
    }
    else
        th->v_opts.JP = 0;
}

static void genesisIO_unload_cart(jsm_system *sys)
{
}

void core::setup_crt(JSM_DISPLAY &d)
{
    d.kind = jsm::CRT;
    d.enabled = true;

    // Exact fps derived from crystal in genesis_clock (~59.922 NTSC, ~49.86 PAL)
    d.fps = clock.timing.second.frames_per;

    d.pixelometry.cols.left_hblank = 0; // 0
    d.pixelometry.cols.visible = 1280;
    d.pixelometry.cols.max_visible = 1280;
    d.pixelometry.cols.right_hblank = 430;
    d.pixelometry.offset.x = 0;

    d.pixelometry.rows.top_vblank = 0;
    d.pixelometry.rows.visible = clock.vdp.bottom_max_rendered_line;
    d.pixelometry.rows.max_visible = clock.vdp.bottom_max_rendered_line;
    d.pixelometry.rows.bottom_vblank = 76; // TODO: update these for PAL. they're currently not really used
    d.pixelometry.offset.y = 0;

    if (PAL) {
        d.geometry.physical_aspect_ratio.width = 5;
        d.geometry.physical_aspect_ratio.height = 4;
    }
    else {
        d.geometry.physical_aspect_ratio.width = 4;
        d.geometry.physical_aspect_ratio.height = 3;
    }
    d.geometry.aspect_anchor = DAA_Y;
    d.geometry.native_minimum.width = 320;
    d.geometry.native_minimum.height = 240;

    d.pixelometry.overscan.left = d.pixelometry.overscan.right = 0;
    d.pixelometry.overscan.top = d.pixelometry.overscan.bottom = 0;
}

void core::setup_audio()
{
    u32 sample_rate = static_cast<u32>(static_cast<f64>(clock.timing.second.cycles_per) / static_cast<f64>(clock.ym2612.clock_divisor));

    // YM2612 stream
    physical_io_device *pio = &pios.ym_audio;
    pio->init(HID_AUDIO_CHANNEL, true, true, false, true);
    JSM_AUDIO_CHANNEL *chan = &pio->audio_channel;
    chan->sample_rate = sample_rate;
    chan->left = chan->right = 1;
    chan->num = 2;
    chan->low_pass_filter = 0;
    chan->mix_volume = 1.0f;

    // SN76489 stream
    pio = &pios.psg_audio;
    pio->init(HID_AUDIO_CHANNEL, true, true, false, true);
    chan = &pio->audio_channel;
    sample_rate = static_cast<u32>(static_cast<f64>(clock.timing.second.cycles_per) / static_cast<f64>(clock.psg.clock_divisor));
    chan->sample_rate = sample_rate;
    chan->left = chan->right = 1;
    chan->num = 2;
    chan->low_pass_filter = 0;
    chan->mix_volume = 0.3f;

    if (mars) {
        pio = &pios.pwm_audio;
        pio->init(HID_AUDIO_CHANNEL, true, true, false, true);
        chan = &pio->audio_channel;
        chan->sample_rate = 96000;
        chan->left = chan->right = 1;
        chan->num = 2;
        chan->low_pass_filter = 16000;
        chan->mix_volume = 0.85f;
    }
}

void core::option_changed(const char *key, i32 value)
{
    if (strcmp(key, "sh2_interleave") == 0) {
        if (mars) mars->set_interleave(value);
    }
    else if (strcmp(key, "sh2_boot_interleave") == 0) {
        if (mars) { mars->boot_interleave = value > 0 ? static_cast<u32>(value) : 0u;
                    mars->refresh_interleave(); }
    }
    else if (strcmp(key, "sh2_boot_frames") == 0) {
        if (mars) { mars->boot_interleave_frames = value > 0 ? static_cast<u32>(value) : 0u;
                    mars->refresh_interleave(); }
    }
    else if (strcmp(key, "fast_vdp") == 0) {
        fast_vdp = value != 0;
        apply_vdp_mode();
    }
    else if (strcmp(key, "vdp_trace") == 0) v_opts.vdp.ex_trace = value != 0;
    else if (strcmp(key, "sh2_cached") == 0) {
        if (mars) {
            bool on = value != 0;
            mars->msh2.cached_mode = on;
            mars->ssh2.cached_mode = on;
        }
    }
    else if (strcmp(key, "m68k_speed") == 0) {
        set_m68k_speed_mode(value != 0);
    }
}

void core::describe_io()
{
    if (jsm.described_inputs) return;
    jsm.described_inputs = true;
    physical_io_device *chassis = &pios.chassis;
    chassis->init(HID_CHASSIS, 1, 1, 1, 1);
    HID_digital_button* b;

    b = &chassis->chassis.digital_buttons.emplace_back();
    snprintf(b->name, sizeof(b->name), "Power");
    b->state = 1;
    b->common_id = DBCID_ch_power;

    b = &chassis->chassis.digital_buttons.emplace_back();
    b->common_id = DBCID_ch_reset;
    snprintf(b->name, sizeof(b->name), "Reset");
    b->state = 0;

    physical_io_device *d = &pios.cartridge;
    d->init(HID_CART_PORT, 1, 1, 1, 0);
    d->cartridge_port.load_cart = &genesisIO_load_cart;
    d->cartridge_port.unload_cart = &genesisIO_unload_cart;

    d = &pios.sram;
    d->init(HID_NVRAM, 1, 1, 0, 0);
    snprintf(d->nvram.label, sizeof(d->nvram.label), "Everdrive SSF bank-31 SRAM");
    snprintf(d->nvram.store.ext, sizeof(d->nvram.store.ext), "ssfsram");
    d->nvram.store.fill_value = 0xFF; // matches Everdrive's blank/erased-flash convention

    d = &pios.display;
    d->init(HID_DISPLAY, 1, 1, 0, 1);
    d->display.allocate_output(0, 1280 * 480 * 2);
    d->display.allocate_output(1, 1280 * 480 * 2);
    d->display.output_debug_metadata[0] = nullptr;
    d->display.output_debug_metadata[1] = nullptr;
    setup_crt(d->display);
    vdp.display_ptr.bind(*d);
    d->display.active_draw_buffer = 0;
    clock.current_back_buffer = 0;
    clock.current_front_buffer = 1;
    vdp.cur_output = static_cast<u16 *>(d->display.output[0]);

    setup_audio();

    vdp.display = &vdp.display_ptr.get().display;
}

bool core::populate_hardware_session(emulation_session &session, u64 root_id, session_error &error) {
    const device_type_description *controller_type =
        get_hardware_catalog().find_device_type({"genesis.controller.6button"});
    if (!controller_type) {
        error.kind = SEK_unknown_device_type;
        error.item_id = "genesis.controller.6button";
        error.message = "Genesis controller type is not registered";
        return false;
    }
    for (i32 port = 0; port < 2; ++port) {
        device_instance *device = session.create_independent_device(*controller_type, 0, error);
        if (!device) return false;
        if (!session.attach(root_id, {port == 0 ? "controller.1" : "controller.2"}, device->id, {"console"},
            DR_attached, error))
            return false;
    }
    return true;
}

void core::play()
{
}

void core::pause()
{
}

void core::stop()
{
}

void core::get_framevars(framevars& out)
{
    out.master_frame = clock.master_frame;
    out.x = clock.vdp.hcount;
    out.scanline = clock.vdp.vcount;
    out.master_cycle = clock.master_cycle_count;
}

void core::reset()
{
    z80.reset();
    m68k.reset();
    psg.reset();
    ym2612.reset();
    clock.reset();
    vdp.reset();
    cart.reset_eeprom();
    if (cart.sf004) cart.sf004_reset();
    reset_audio_schedule(0);
    io.z80.reset_line = true;
    io.z80.bus_request = io.z80.bus_ack = true;
    io.m68k.VDP_FIFO_stall = false;
    io.m68k.VDP_prefetch_stall = false;
    scheduler_index = 0;
    fast_z80_accum = 0;

    scheduler.clear();
    apply_vdp_mode();
    schedule_first();
    if (mars) {
        mars->reset();
        mars->attach(&scheduler);
    }
    //printf("\nGenesis reset!");
}

u32 core::finish_frame()
{
    if (::dbg.do_debug && dbg.waveforms_psg.main.vec != nullptr) {
        const u64 now = clock.master_cycle_count;
        const f32 cyc = clock.timing.frame.cycles_per;

        // PSG main waveform (shared timing with YM2612 main via sample_audio_debug_max)
        if (dbg_wf_schedule(dbg.waveforms_psg.main.get(), cyc, now, psg.ext_enable,
                       audio.master_cycles_per_max_sample, audio.next_sample_cycle_max))
            scheduler.only_add_abs(static_cast<i64>(audio.next_sample_cycle_max), 0, this, &sample_audio_debug_max, nullptr);

        // PSG channel waveforms
        for (u32 i = 0; i < 4; i++) {
            debug_waveform &cw = dbg.waveforms_psg.chan[i].get();
            if (i < 3) dbg_wf_setup(cw, cyc, psg.sw[i].ext_enable);
            else dbg_wf_setup(cw, cyc, psg.noise.ext_enable);
        }

        // YM2612 main waveform (also sampled by sample_audio_debug_max)
        dbg_wf_setup(dbg.waveforms_ym2612.main.get(), cyc, ym2612.ext_enable);

        debug_waveform &min_wf = dbg.waveforms_ym2612.chan[0].get().samples_requested
                               ? dbg.waveforms_ym2612.chan[0].get()
                               : dbg.waveforms_psg.chan[0].get();
        if (dbg_wf_cadence(min_wf, cyc, now, audio.master_cycles_per_min_sample, audio.next_sample_cycle_min))
            scheduler.only_add_abs(static_cast<i64>(audio.next_sample_cycle_min), 0, this, &sample_audio_debug_min, nullptr);

        for (u32 i = 0; i < 6; i++)
            dbg_wf_setup(dbg.waveforms_ym2612.chan[i].get(), cyc, ym2612.channel[i].ext_enable);

        if (mars) {
            dbg_wf_setup(dbg.waveforms_pwm.main.get(), cyc, mars->pwm.ext_enable);
            dbg_wf_setup(dbg.waveforms_pwm.chan[0].get(), cyc, mars->pwm.ext_enable_l);
            dbg_wf_setup(dbg.waveforms_pwm.chan[1].get(), cyc, mars->pwm.ext_enable_r);
        }
    }

    if (::dbg.do_debug) scheduler.run_til_tag<true>(TAG_FRAME);
    else scheduler.run_til_tag<false>(TAG_FRAME);

    return vdp.display->active_draw_buffer;
}

u32 core::finish_scanline()
{
    if (::dbg.do_debug) scheduler.run_til_tag<true>(TAG_SCANLINE);
    else scheduler.run_til_tag<false>(TAG_SCANLINE);

    return vdp.display->active_draw_buffer;
}

u32 core::step_master(u32 howmany)
{
    scheduler.run_for_cycles(howmany);
    return 0;
}

void core::load_BIOS(multi_file_set &mfs)
{
    if (!mars) return;
    const u8 *g = nullptr, *m = nullptr, *s = nullptr;
    size_t gn = 0, mn = 0, sn = 0;
    if (mfs.files.size() > 0) { g = static_cast<u8 *>(mfs.files[0].buf.ptr); gn = mfs.files[0].buf.size; }
    if (mfs.files.size() > 1) { m = static_cast<u8 *>(mfs.files[1].buf.ptr); mn = mfs.files[1].buf.size; }
    if (mfs.files.size() > 2) { s = static_cast<u8 *>(mfs.files[2].buf.ptr); sn = mfs.files[2].buf.size; }
    mars->load_bios(g, gn, m, mn, s, sn);
}
}
