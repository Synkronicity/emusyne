#include "mars.h"
#include "../genesis_bus.h"

namespace genesis {

void MARS::refresh_interleave()
{
    u32 n = (boot_interleave && frames_since_reset < boot_interleave_frames)
            ? boot_interleave : steady_block_sh2;
    if (n < 1) n = 1;
    block_sh2 = n;
    u32 p = (block_sh2 * 7) / 3;
    block_period_mclk = p < 1 ? 1 : p;
}

void MARS::set_interleave(i32 sh2_cycles)
{
    if (sh2_cycles < 1) sh2_cycles = 1;
    steady_block_sh2 = static_cast<u32>(sh2_cycles);
    refresh_interleave();
}

void MARS::set_boot_interleave(i32 sh2_cycles, i32 frames)
{
    boot_interleave = sh2_cycles > 0 ? static_cast<u32>(sh2_cycles) : 0;
    boot_interleave_frames = frames > 0 ? static_cast<u32>(frames) : 0;
    refresh_interleave();
}

void MARS::attach(scheduler_t *md_scheduler)
{
    u64 now = md_scheduler->current_time();
    sh2_next_fire = now + block_period_mclk;
    md_scheduler->only_add_abs(static_cast<i64>(sh2_next_fire), 0, this, &run_sh2s, nullptr);
    pwm_audio_period_mclk = static_cast<u64>(gen->clock.timing.second.cycles_per) / PWM_AUDIO_RATE;
    if (pwm_audio_period_mclk < 1) pwm_audio_period_mclk = 1;
    pwm_next_period = now;
    pwm_next_fire = now + pwm_audio_period_mclk;
    md_scheduler->only_add_abs(static_cast<i64>(pwm_next_fire), 0, this, &pwm_sample, nullptr);
}

void MARS::register_scheduler_callbacks()
{
    gen->scheduler.register_callback(this, &run_sh2s, &run_sh2s, nullptr);
    gen->scheduler.register_callback(this, &pwm_sample, &pwm_sample, nullptr);
    msh2.register_scheduler_callbacks();
    ssh2.register_scheduler_callbacks();
}

void MARS::reschedule_from_state()
{
    scheduler_t *sch = &gen->scheduler;
    u64 now = sch->current_time();
    sch->only_add_abs(static_cast<i64>(sh2_next_fire > now ? sh2_next_fire : now + block_period_mclk),
                      0, this, &run_sh2s, nullptr);
    if (pwm_audio_period_mclk < 1) pwm_audio_period_mclk = 1;
    sch->only_add_abs(static_cast<i64>(pwm_next_fire > now ? pwm_next_fire : now + pwm_audio_period_mclk),
                      0, this, &pwm_sample, nullptr);
    msh2.reschedule_from_state();
    ssh2.reschedule_from_state();
}

void MARS::run_sh2s(void *ptr, u64, u64 clock, u32 jitter)
{
    auto *th = static_cast<MARS *>(ptr);
    u64 now = clock - jitter;

    u64 sh2_target = (now * 3) / 7;

    if (!(th->sys.aden && th->sys.adapter_reset)) {
        th->msh2.master_cycles = sh2_target;
        th->ssh2.master_cycles = sh2_target;
    } else {
        for (;;) {
            const auto starts = [](const SH7604::core &c) {
                return c.master_cycles + (c.cycles < 0 ? static_cast<u64>(-static_cast<i64>(c.cycles)) : 0);
            };
            const u64 m_at = starts(th->msh2), s_at = starts(th->ssh2);
            const bool m_go = !th->msh2.rv_stall && m_at < sh2_target;
            const bool s_go = !th->ssh2.rv_stall && s_at < sh2_target;
            if (!m_go && !s_go) break;
            const bool pick_m = m_go && (!s_go || m_at <= s_at);
            auto *cpu = pick_m ? &th->msh2 : &th->ssh2;
            u64 until = sh2_target;
            if (pick_m ? s_go : m_go) {
                const u64 peer = pick_m ? s_at + 1 : m_at;
                if (peer < until) until = peer;
            }
            cpu->ra_n = 0;
            if (until < sh2_target && cpu->cached_mode && !cpu->sci.SCR.RE)
                cpu->run_ahead(sh2_target, until);
            else
                cpu->run_cycles<false>(static_cast<i32>(until - cpu->master_cycles));
        }
        th->msh2.ra_n = th->ssh2.ra_n = 0;
        for (auto *cpu : {&th->msh2, &th->ssh2})
            if (!cpu->rv_stall && cpu->master_cycles < sh2_target)
                cpu->run_cycles<false>(static_cast<i32>(sh2_target - cpu->master_cycles));
    }

    th->sh2_next_fire = now + th->block_period_mclk;
    th->gen->scheduler.only_add_abs(static_cast<i64>(th->sh2_next_fire), 0, th, &run_sh2s, nullptr);
}

// 32X: SDRAM burst with early restart, CPU resumes on the first word, tail occupies the port;
// cartridge ROM a flat 8 cycles per 16-bit word with no early restart; framebuffer writes
// through a small FIFO draining 5 cycles per word. The arbiter grants after the current
// transaction.
u32 MARS::bus_contend(u32 idx, u64 now_sh2, u32 occ, bool is_write, u32 dev_setup)
{
    // Ownership handoff: manual 7.10 BREQ/BACK turnaround; the 32X bus side runs at MCLK.
    // Contention does not depend on the peer's target address, only on the ownership change
    // itself. SDRAM write column cycle: 3-MCLK.
    static constexpr u64 HANDOFF = 4 * SH7604::BUS_MCLK;
    static constexpr u64 BUS_MAX_STALL = 24 * SH7604::BUS_U;
    const u64 now = now_sh2 * SH7604::BUS_U;
    bool peer_recently_active = false;
    u64 peer_now = 0;
    if (bus_last_owner == (idx ^ 1)) {
        const auto &peer_cpu = idx == 0 ? ssh2 : msh2;
        const u64 peer_clk = peer_cpu.ra_n ? peer_cpu.clk_as_seen((idx == 0 ? msh2 : ssh2).cur_start, idx == 1)
                                           : peer_cpu.sh2_clk;
        peer_now = (peer_clk + static_cast<u64>(peer_cpu.waitstates)) * SH7604::BUS_U;
        const u64 peer_idle_span = peer_now > bus_touch[idx ^ 1] ? peer_now - bus_touch[idx ^ 1] : 0;
        peer_recently_active = peer_idle_span < 4 * BUS_MAX_STALL;
    }
    // On an ownership change the incoming master also re-drives chip-select/address for its
    // target device; regions behind more glue pay more than SDRAM: ROM via the cart connector,
    // FB via the VDP side, comm via the adapter's register file.
    const u64 ho = (bus_last_owner != idx && bus_last_owner != 2) ? HANDOFF + dev_setup : 0;
    const u64 tbase = peer_recently_active && peer_now > now ? peer_now : now;
    const u64 cap = tbase + occ + ho + (peer_recently_active ? 2 * BUS_MAX_STALL : 0);
    if (is_write) {
        // One-level posted write buffer: the writer stalls only until its own previous write
        // has drained, never for the peer. The drain is still a bus transaction by this core:
        // it queues behind peer traffic and pays the handoff when it takes the bus over.
        const u64 stall = wr_end[idx] > now ? wr_end[idx] - now : 0;
        u64 drain = now + stall;
        if (drain < bus_until) drain = bus_until;
        const u64 dend = drain + occ + ho;
        wr_end[idx] = dend;
        bus_until = dend > cap ? cap : dend;
        bus_last_owner = idx;
        bus_touch[idx] = now;
        return static_cast<u32>(stall / SH7604::BUS_U);
    }
    // The peer's pending posted-write drain wins arbitration over a CPU read, so a read also
    // waits for it. Manual 7.10 priority: refresh > external device > DMAC > CPU.
    u64 w = 0;
    if (bus_until > now) {
        w = bus_until - now;
        if (w > BUS_MAX_STALL) w = BUS_MAX_STALL;
    }
    if (peer_recently_active) {
        const u64 fbw = fb_drain_end[idx ^ 1];
        u64 pw = wr_end[idx ^ 1];
        if (fbw > pw) pw = fbw;
        if (pw > now) {
            u64 wr_wait = pw - now;
            if (wr_wait > BUS_MAX_STALL) wr_wait = BUS_MAX_STALL;
            if (wr_wait > w) w = wr_wait;
        }
    }
    w += ho;
    u64 start = now + w;
    if (start < bus_until) start = bus_until;
    bus_until = start + occ;
    if (bus_until > cap) bus_until = cap;
    bus_last_owner = idx;
    bus_touch[idx] = now;
    return static_cast<u32>(w / SH7604::BUS_U);
}

u32 MARS::fb_post(u32 idx, u64 now_sh2, u32 occ, u32 dev_setup)
{
    // FB write: post into the adapter FIFO. Stall only if the FIFO is full; the drain itself
    // queues on the shared bus and pays handoff+setup like any transaction.
    const u64 now = now_sh2 * SH7604::BUS_U;
    const u64 ho = (bus_last_owner != idx && bus_last_owner != 2) ? dev_setup : 0;
    u32 &pos = fb_q_pos[idx];
    const u64 oldest = fb_q[idx][pos];
    const u64 stall = oldest > now ? oldest - now : 0;
    u64 drain = now + stall;
    if (drain < bus_until) drain = bus_until;
    const u64 dend = drain + occ + ho;
    fb_q[idx][pos] = dend;
    pos = (pos + 1) & 3;
    fb_drain_end[idx] = dend;
    bus_until = dend;
    bus_last_owner = idx;
    bus_touch[idx] = now;
    return static_cast<u32>(stall / SH7604::BUS_U);
}

u32 MARS::sh2_access_cost(void *p, u32 phys, u8 kind, u8 sz)
{
    const u32 words = (sz >= 4) ? 2 : 1; // 16-bit bus words touched
    auto *pt = static_cast<sh2_port *>(p);
    MARS *m = pt->mars;
    const u32 idx = pt->master ? 0 : 1;
    auto &cpu = pt->master ? m->msh2 : m->ssh2;

    if (phys >= 0x06000000 && phys < 0x06040000) { // SDRAM
        const u64 now = cpu.sh2_clk + static_cast<u64>(cpu.waitstates);
        switch (kind) {
            case SH7604::BUS_WRITE:
                // SH7604 BSC one-level write buffer: the write posts free and drains on the
                // shared bus in the background; the next write or read waits for it to finish,
                // but a fetch does not. Sequential writes are thus drain-rate-limited,
                // ~1 Sclk/16-bit word.
                return SH7604::BUS_POSTED | m->bus_contend(idx, now, static_cast<u32>(3 * SH7604::BUS_MCLK * words), true);
            case SH7604::BUS_IFILL: return (10 + m->bus_contend(idx, now, 2 * SH7604::BUS_U, false)) | (2 << 16); // sequential line fills pipeline
            case SH7604::BUS_FILL: return (2 + m->bus_contend(idx, now, 12 * SH7604::BUS_U, false)) | (10 << 16);
            case SH7604::BUS_IFETCH: return 10 + m->bus_contend(idx, now, 10 * SH7604::BUS_U, false);
            default: return (2 + m->bus_contend(idx, now, 11 * SH7604::BUS_U, false)) | (9 << 16);
        }
    }
    if (phys >= 0x02000000 && phys < 0x02400000) { // cartridge ROM (CS0)
        static constexpr u32 ROM_SETUP = 1 * SH7604::BUS_MCLK;
        const u64 now = cpu.sh2_clk + static_cast<u64>(cpu.waitstates);
        if (kind == SH7604::BUS_FILL || kind == SH7604::BUS_IFILL)
            return 8 * 8 + m->bus_contend(idx, now, 64 * SH7604::BUS_U, false, ROM_SETUP); // 8 words/line
        return 8 * words + m->bus_contend(idx, now, 8 * words * SH7604::BUS_U, false, ROM_SETUP);
    }
    if (phys >= 0x04000000 && phys < 0x04040000) { // framebuffer / VRAM
        // FB access during the DRAM refresh pulse stalls until it ends, and it holds the shared
        // bus the whole wait: the transaction has started; the peer inherits the refresh stall.
        static constexpr u32 FB_SETUP = 5 * SH7604::BUS_MCLK;
        const u64 ph = cpu.cycle_pos() * SH7604::BUS_U % (2131 * SH7604::BUS_MCLK);
        const u64 pulse_u = 72 * SH7604::BUS_MCLK;
        const u32 rstall = ph < pulse_u ? static_cast<u32>((pulse_u - ph) / SH7604::BUS_U) : 0;
        const u32 rstall_u = rstall * static_cast<u32>(SH7604::BUS_U);
        const u64 now = cpu.sh2_clk + static_cast<u64>(cpu.waitstates) + rstall;
        if (kind == SH7604::BUS_WRITE) // posted through the adapter FIFO
            return SH7604::BUS_POSTED | m->fb_post(idx, cpu.sh2_clk + cpu.waitstates, static_cast<u32>(5 * words * SH7604::BUS_U) + rstall_u, SH7604::BUS_MCLK * 4 + FB_SETUP);
        // FB reads are a round-trip through the VDP-side glue: the bus stays held past the
        // CPU-visible latency.
        static constexpr u32 FB_RD_RT = 6 * SH7604::BUS_MCLK;
        if (kind == SH7604::BUS_FILL || kind == SH7604::BUS_IFILL)
            return rstall + 5 * 8 + m->bus_contend(idx, now, 40 * SH7604::BUS_U + rstall_u + FB_RD_RT, false, FB_SETUP);
        return rstall + 5 * words + m->bus_contend(idx, now, 5 * words * SH7604::BUS_U + rstall_u + FB_RD_RT, false, FB_SETUP);
    }
    if (phys < 0x00004000) return 0; // on-chip boot ROM
    {
        // Comm / VDP / CRAM registers: real transactions on the shared external bus. A register
        // READ is a round-trip through the adapter, bus held until data returns; a register
        // WRITE posts into the chip's one-level write buffer like any other write. A comm-port
        // READ is a full round-trip through the adapter: the CPU pays ~4 cycles end to end, no
        // pipelining, and the bus stays held meanwhile.
        static constexpr u32 COMM_RD_OCC = 9 * SH7604::BUS_MCLK;
        static constexpr u32 COMM_WR_OCC = 15 * SH7604::BUS_MCLK;
        const u64 now = cpu.sh2_clk + static_cast<u64>(cpu.waitstates);
        if (kind == SH7604::BUS_WRITE)
            return 1 + m->bus_contend(idx, now, COMM_WR_OCC, true);
        const bool comm_port = phys >= 0x00004020 && phys < 0x00004030;
        return (comm_port ? 3 : 1) + m->bus_contend(idx, now, COMM_RD_OCC, false);
    }
}

} // namespace genesis
