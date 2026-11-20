#pragma once

#include "sh2.h"
#include "helpers/scheduler.h"

#include "bsc.h"
#include "cache.h"
#include "divu.h"
#include "dmac.h"
#include "frt.h"
#include "sci.h"
#include "wdt.h"
#include <algorithm>

struct serialized_state;

namespace SH7604 {

struct core {
    core();
    void reset();
    void setup_tracing(jsm_debug_read_trace &rt, u64 *trace_cycles_in);
    void serialize(serialized_state &state);
    void deserialize(serialized_state &state);

    REGS regs{};

    i32 cycles{};
    i32 waitstates{};
    i32 pp_last_m{};
    i32 pp_last_n{};

    // IF/MA contention: single cache/bus port shared by fetch and data access.
    // Fetch is 32-bit, so only a 4-aligned PC touches the port; a real fetch
    // stalls until a pending data access frees it. Pending load writeback:
    // EX-stage consumers of that register stall one cycle, load-use interlock.
    u64 sh2_clk{};
    u64 ma_until{};
    u64 wb_until{};
    u64 mm_until{};
    u64 mm_res_until{};
    u64 st_until{};
    i32 wb_reg{-1};
    i32 ma_tail{};
    i32 last_ma_tail{};
    i32 stall_pending{};
    bool ma_this{};

    inline i32 hazard_pre(u16 hz, const ins_t *ins) {
        ma_this = false;
        u64 ready = sh2_clk;
        // A real fetch waits for this core's own cache port; a cache hit is naturally
        // immune to the peer hammering memory.
        if ((regs.PC & 2) == 0 && ma_until > ready) ready = ma_until;
        if ((hz & (HZ_EX_RN | HZ_EX_RM | HZ_EX_R0)) && sh2_clk < wb_until) {
            const bool hit = ((hz & HZ_EX_RN) && ins->Rn == wb_reg)
                          || ((hz & HZ_EX_RM) && ins->Rm == wb_reg)
                          || ((hz & HZ_EX_R0) && wb_reg == 0);
            if (hit && wb_until > ready) ready = wb_until;
        }
        if ((hz & (HZ_MUL_W | HZ_MUL_L | HZ_MAC_L)) && mm_until > ready) ready = mm_until;
        if ((hz & HZ_MM_USE) && mm_res_until > ready) ready = mm_res_until;
        if ((hz & HZ_STORE) && st_until > ready) ready = st_until;
        stall_pending = static_cast<i32>(ready - sh2_clk);
        return stall_pending;
    }
    inline void hazard_post(u16 hz, const ins_t *ins) {
        if (hz & (HZ_LOAD_RN | HZ_LOAD_R0)) {
            wb_reg = (hz & HZ_LOAD_R0) ? 0 : ins->Rn;
            // a consumer sees the value ~2 cycles before the burst drains
            const i32 fwd = last_ma_tail > 2 ? last_ma_tail - 2 : 0;
            wb_until = sh2_clk + 1 + static_cast<u64>(fwd);
            // a store right after a load waits +2; after a miss the burst tail overlaps most of it
            st_until = sh2_clk + (last_ma_tail ? 1 : 2);
        }
        if (hz & (HZ_MUL_W | HZ_MUL_L)) {
            mm_until = sh2_clk + ((hz & HZ_MUL_L) ? 4 : 2);
            mm_res_until = sh2_clk + ((hz & HZ_MUL_L) ? 5 : 2);
        }
        if (hz & (HZ_MAC_W | HZ_MAC_L)) {
            // chained MAC.L +2, STS MACL after MAC.W +2
            if (hz & HZ_MAC_L) mm_until = sh2_clk + 2;
            mm_res_until = sh2_clk + 2;
        }
    }
    inline i32 charge_instr(i32 base, i32 stall) {
        const i32 dc = base + stall + waitstates;
        last_ma_tail = ma_tail;
        if (ma_this | (ma_tail != 0)) {
            // The burst tail keeps this core's port busy: early resume, but the next own
            // fetch/data waits. The SAME burst also occupies the shared bus so the peer waits.
            const i32 hold = ma_tail ? waitstates + ma_tail
                                     : 1 + (waitstates > 0 ? waitstates : 1);
            const u64 done = sh2_clk + static_cast<u64>(stall + hold);
            if (done > ma_until) ma_until = done;
            ma_this = false;
            ma_tail = 0;
        }
        stall_pending = 0;
        sh2_clk += static_cast<u64>(dc);
        return dc;
    }

    struct {
        jsm_string str{100};
        bool ok{};
        u64 *cycles{};
        u64 my_cycles{};
        u32 ins_id{};
        u32 irq_id{};
    } trace{};

    jsm_debug_read_trace read_trace{};

    IRQ_SOURCE interrupt_sources[SH2I_NUM]{};
    IRQ_SOURCE *interrupt_map[SH2I_NUM]{};
    u32 interrupt_highest_priority{};
    bool irq_pending{};
    inline void update_irq_line() { irq_pending = interrupt_highest_priority > regs.SR.IMASK; }

    bool in_delay_slot{};
    u32 delay_pc{};

    u64 master_cycles{};
    scheduler_t scheduler{&master_cycles};

    CACHE cache;
    DIVU divu;
    FRT frt;
    DMAC dmac;
    SCI sci;
    WDT wdt;
    BSC bsc;

    SH7604::memaccess_t ext_bus{};

    template<bool do_debug>
    void run_cycles(i32 howmany) {
        master_cycles += static_cast<u64>(howmany);
        if (cached_mode) { run_cycles_cached<do_debug>(howmany); return; }
        cycles += howmany;
        while (cycles > 0) {
            if constexpr (do_debug) {
                if (::dbg.do_break) {
                    cycles = 0;
                    break;
                }
            }
            const u64 start = cycle_pos();
            cur_start = start;
            fetch_and_exec<do_debug>(false);
            if (rv_stall) { rv_stall_backout(); break; }
            if (irq_pending) {
                pin_stepped(start);
                interrupt<do_debug>();
            }
        }
    }

    void run_ahead(u64 target, u64 until) {
        const i32 n = static_cast<i32>(target - master_cycles);
        master_cycles += static_cast<u64>(n);
        run_cycles_cached<false>(n, until);
    }

    bool rv_stall{};
    inline void rv_stall_backout() { master_cycles = static_cast<u64>(static_cast<i64>(master_cycles) - cycles); cycles = 0; }

    inline void pin_stepped(u64 start) {
        const i64 next = static_cast<i64>(master_cycles) - cycles;
        master_cycles = start + 1;
        cycles = static_cast<i32>(static_cast<i64>(master_cycles) - next);
    }

    [[nodiscard]] u64 cycle_pos() const {
        i64 d = static_cast<i64>(master_cycles) - (cycles > 0 ? cycles : 0);
        return d < 0 ? 0 : static_cast<u64>(d);
    }

    bool cached_mode{};
    template<bool do_debug> void run_cycles_cached(i32 howmany, u64 ahead_from = ~0ull);

    // 32X: the peer's transmit writes this core's SCI receiver.
    static constexpr u32 RA_MAX = 64;
    u64 ra_start[RA_MAX]{};
    u32 ra_n{};
    u64 cur_start{};
    u64 cur_ahead_from{~0ull};

    [[nodiscard]] u64 clk_as_seen(u64 t, bool this_is_master) const {
        const u64 next = master_cycles - static_cast<u64>(static_cast<i64>(cycles));
        for (u32 i = 0; i < ra_n; i++) {
            const u64 r = ra_start[i];
            if (this_is_master ? r > t : r >= t) return sh2_clk - (next - r);
        }
        return sh2_clk;
    }
    [[nodiscard]] bool ra_data_ok(u32 addr) const {
        switch (addr >> 29) {
            case 0: return cache.resident(addr);
            case 4: case 6: case 7: return true; // data array, on-chip modules (reads)
            default: return false;
        }
    }
    [[nodiscard]] bool ra_load_ok(u8 cls, const ins_t *ins, u32 pc) const {
        const u32 *R = regs.R;
        switch (cls) {
            case RA_LD_PCW: return ra_data_ok(pc + 4 + static_cast<u32>(ins->disp) * 2);
            case RA_LD_PCL: return ra_data_ok(((pc + 4) & 0xFFFFFFFC) + static_cast<u32>(ins->disp) * 4);
            case RA_LD_RM: return ra_data_ok(R[ins->Rm]);
            case RA_LD_DRM1: return ra_data_ok(R[ins->Rm] + static_cast<u32>(ins->disp));
            case RA_LD_DRM2: return ra_data_ok(R[ins->Rm] + static_cast<u32>(ins->disp) * 2);
            case RA_LD_DRM4: return ra_data_ok(R[ins->Rm] + static_cast<u32>(ins->disp) * 4);
            case RA_LD_R0RM: return ra_data_ok(R[0] + R[ins->Rm]);
            case RA_LD_GBR1: return ra_data_ok(regs.GBR + static_cast<u32>(ins->disp));
            case RA_LD_GBR2: return ra_data_ok(regs.GBR + static_cast<u32>(ins->disp) * 2);
            case RA_LD_GBR4: return ra_data_ok(regs.GBR + static_cast<u32>(ins->disp) * 4);
            case RA_LD_R0GBR: return ra_data_ok(R[0] + regs.GBR);
            case RA_MACL: return ra_data_ok(R[ins->Rn]) && ra_data_ok(ins->Rm == ins->Rn ? R[ins->Rn] + 4 : R[ins->Rm]);
            case RA_MACW: return ra_data_ok(R[ins->Rn]) && ra_data_ok(ins->Rm == ins->Rn ? R[ins->Rn] + 2 : R[ins->Rm]);
            default: return false;
        }
    }
    [[nodiscard]] static bool ra_load_reads(u8 cls, const ins_t *ins, i32 r, bool gbr) {
        switch (cls) {
            case RA_LD_RM: case RA_LD_DRM1: case RA_LD_DRM2: case RA_LD_DRM4: return ins->Rm == r;
            case RA_LD_R0RM: return r == 0 || ins->Rm == r;
            case RA_LD_GBR1: case RA_LD_GBR2: case RA_LD_GBR4: return gbr;
            case RA_LD_R0GBR: return gbr || r == 0;
            case RA_MACL: case RA_MACW: return ins->Rm == r || ins->Rn == r;
            default: return false;
        }
    }
    [[nodiscard]] bool ra_next_ok(const line_block *blk, u32 i, i32 r, bool gbr) const {
        if (i == 7) return false;
        const u8 nc = blk->ra[i + 1];
        if (nc == RA_ALU) return true;
        const ins_t *nx = &blk->op[i + 1];
        return nc >= RA_LD_PCW && nc <= RA_MACW && !ra_load_reads(nc, nx, r, gbr) && ra_load_ok(nc, nx, regs.PC + 2);
    }
    [[nodiscard]] bool ra_safe(u8 cls, const ins_t *ins, const line_block *blk = nullptr, u32 i = 7) const {
        switch (cls) {
            case RA_ALU: return true;
            case RA_DS: {
                if (i == 7) return false;
                const u8 sc = blk->ra[i + 1];
                return sc == RA_ALU || (sc >= RA_LD_RM && sc <= RA_MACW && ra_load_ok(sc, &blk->op[i + 1], regs.PC + 2));
            }
            case RA_XN: return ra_next_ok(blk, i, -1, false);
            case RA_XN_WN: return ra_next_ok(blk, i, ins->Rn, false);
            case RA_XN_GBR: return ra_next_ok(blk, i, -1, true);
            case RA_XN_LD: return ra_data_ok(regs.R[ins->Rm]) && ra_next_ok(blk, i, ins->Rm, false);
            case RA_XN_LDGBR: return ra_data_ok(regs.R[ins->Rm]) && ra_next_ok(blk, i, ins->Rm, true);
            default: return ra_load_ok(cls, ins, regs.PC);
        }
    }

    template<ins_func F, u8 CYC, u16 HZ>
    static void step(core *cpu, ins_t *ins) {
        const i32 stall = cpu->hazard_pre(HZ, ins);
        F(cpu, ins);
        cpu->cycles -= cpu->charge_instr(CYC, stall);
        cpu->hazard_post(HZ, ins);
        cpu->waitstates = 0;
    }

    // each nop and dt 1 state, the taken bf 3
    static void step_dloop(core *cpu, ins_t *ins) {
        step<&core::ins_BF<false>, 1, 0>(cpu, ins);
        if (!cpu->regs.SR.T) cpu->dloop_skip(ins->imm >> 8, ins->imm & 0xFF);
    }
    static void step_dloop_x(core *cpu, ins_t *ins) {
        step<&core::ins_BF<false>, 1, 0>(cpu, ins);
        if (!cpu->regs.SR.T && (cpu->regs.PC >> 29) == 0) cpu->dloop_skip_x(ins->imm & 0xF, ins->imm >> 4);
    }
    void dloop_skip_x(u32 t, u32 j) {
        const u32 a = regs.PC & 0x1FFFFFF0u;
        i32 rn = -1;
        for (u32 k = t; k < 8 + j; k++) {
            bool hit;
            const u16 o = cache.cached_op(a + 2 * k, hit);
            if (!hit) return;
            if (o == 0x0009) continue;
            if ((o & 0xF0FF) == 0x4010 && rn < 0) rn = (o >> 8) & 0xF;
            else return;
        }
        if (rn >= 0) dloop_skip(static_cast<u32>(rn), 8 - t + j);
    }
    void dloop_skip(u32 rn, u32 body) {
        if (irq_pending | rv_stall | (cycles <= 0)) return;
        if (sh2_clk < ma_until || (sh2_clk < wb_until && wb_reg == static_cast<i32>(rn))) return;
        const u64 c = body + 3, p = cycle_pos();
        const u32 r = regs.R[rn];
        u64 k = r == 0 ? 0xFFFFFFFFull : r - 1;
        k = std::min<u64>(k, static_cast<u64>(cycles - 1) / c);
        if (p + body < cur_ahead_from)
            k = std::min<u64>(k, (cur_ahead_from - 1 - p - body) / c + 1);
        else if (p >= cur_ahead_from) {
            k = std::min<u64>(k, (RA_MAX - ra_n) / (body + 1));
            for (u64 i = 0; i < k; i++)
                for (u32 o = 0; o <= body; o++) ra_start[ra_n++] = p + i * c + o;
        } else return;
        if (!k) return;
        regs.R[rn] -= static_cast<u32>(k);
        sh2_clk += k * c;
        cycles -= static_cast<i32>(k * c);
        cur_start = p + (k - 1) * c + body;
    }

    line_block *resume_blk{};
    u32 resume_line{};
    u32 resume_gen{};

    bool is_in_instruction{};
    bool end_block{};
    void set_current_ins_ends_block() { if (is_in_instruction) end_block = true; }

    u8 *cur_lru{};
    u8 cur_lru_and{};
    u8 cur_lru_or{};
    inline void bump_code_lru() { if (cur_lru) *cur_lru = (*cur_lru & cur_lru_and) | cur_lru_or; }

    void set_IRL(u32 level);
    void interrupt_pend(IRQ_SOURCES source, u32 onoff);
    u64 ma_read(u32 addr, u8 sz, bool *success);
    void ma_write(u32 addr, u8 sz, u64 val, bool *success);

    // UBC break registers (0xFFFFFF40-49, 60-79): After Burner stores slave
    // audio state here and reads it back
    u8 ubc[0x40]{};
    [[nodiscard]] u64 ubc_read(u32 addr, u8 sz) const {
        u64 v = 0;
        for (u8 i = 0; i < sz; i++) v = (v << 8) | ubc[(addr + i) & 0x3F];
        return v;
    }
    void ubc_write(u32 addr, u8 sz, u64 val) {
        for (u8 i = 0; i < sz; i++) ubc[(addr + i) & 0x3F] = static_cast<u8>(val >> (8 * (sz - 1 - i)));
    }

    void give_memaccess(memaccess_t *ext) { ext_bus = *ext; }
    void wire_peripheral_clocks(scheduler_t *sched, u32 mul, u32 div);
    void set_sci_peer(core *peer) { sci.peer = &peer->sci; }
    void set_bsc_master(bool is_master) { bsc.is_master = is_master; }
    void dmac_dreq(u32 ch, u32 level) { dmac.channels[ch].dreq(level); }
    void reschedule_from_state();
    void register_scheduler_callbacks() { frt.register_callbacks(); wdt.register_callbacks(); bsc.register_callbacks(); }

    DBG_START
        DBG_LOG_VIEW_SIMPLE
    DBG_END

    // an access that reaches the external bus first waits out any burst tail
    // still draining from a previous access
    inline void charge_bus(u32 phys, u8 kind, u8 sz) {
        if (ext_bus.access_cost) {
            const u64 now = sh2_clk + static_cast<u64>(waitstates + stall_pending);
            if (ma_until > now) waitstates += static_cast<i32>(ma_until - now);
            const u32 v = ext_bus.access_cost(ext_bus.ptr, phys, kind, sz);
            waitstates += static_cast<i32>(v & 0xFFFF);
            ma_tail += static_cast<i32>((v >> 16) & 0x7FFF);
            if (v & BUS_POSTED) ma_this = false;
        }
    }

    template<u8 sz, bool do_debug, bool peek = false>
    u64 bus_read(u32 addr, bool *success, bool is_fetch = false) {
        if constexpr (!peek) { if (!is_fetch) ma_this = true; }
        switch (addr >> 29) {
            case 0:
                if constexpr (peek) return phys_read<sz, do_debug>(addr, success);
                return cache.read_fast(addr & 0x1FFFFFFF, sz, is_fetch, success);
            case 1:
            case 5:
                if constexpr (!peek) {
                    // instruction fetches are 32-bit: the even-word fetch brings both
                    // halves, the odd slot is served from the fetch buffer
                    if (!is_fetch) charge_bus(addr & 0x1FFFFFFF, BUS_READ, sz);
                    else if ((addr & 2) == 0) charge_bus(addr & 0x1FFFFFFF, BUS_IFETCH, 4);
                }
                return phys_read<sz, do_debug>(addr, success);
            case 2: {
                if constexpr (!peek) cache.purge_assoc(addr & 0x1FFFFFFF);
                u32 v = (addr & 1) ? 0x12231223 : 0x23122312;
                u32 mask = (sz == 4) ? 0xFFFFFFFF : (sz == 2 ? 0xFFFF : 0xFF);
                return v & mask;
            }
            case 3:
                return cache.addr_array_read(addr, sz);
            case 4:
            case 6:
                return cache.data_array_read(addr, sz);
            default:
                return io_read(addr, sz, success);
        }
    }

    template<u8 sz, bool do_debug>
    void bus_write(u32 addr, u64 val, bool *success) {
        ma_this = true;
        switch (addr >> 29) {
            case 0:
                charge_bus(addr & 0x1FFFFFFF, BUS_WRITE, sz);
                return cache.write(addr & 0x1FFFFFFF, sz, val, success);
            case 1:
            case 5:
                charge_bus(addr & 0x1FFFFFFF, BUS_WRITE, sz);
                return phys_write<sz, do_debug>(addr, val, success);
            case 2:
                return cache.purge_assoc(addr & 0x1FFFFFFF);
            case 3:
                return cache.addr_array_write(addr, sz, val);
            case 4:
            case 6:
                return cache.data_array_write(addr, sz, val);
            default:
                io_write(addr, sz, val, success);
        }
    }

    template<u8 sz, bool do_debug>
    u64 phys_read(u32 phys, bool *success) {
        phys &= 0x1FFFFFFF;
        if constexpr (do_debug) {
            if constexpr (sz == 1) return ext_bus.read8_debug(ext_bus.ptr, phys, success);
            else if constexpr (sz == 2) return ext_bus.read16_debug(ext_bus.ptr, phys, success);
            else return ext_bus.read32_debug(ext_bus.ptr, phys, success);
        } else {
            if constexpr (sz == 1) return ext_bus.read8(ext_bus.ptr, phys, success);
            else if constexpr (sz == 2) return ext_bus.read16(ext_bus.ptr, phys, success);
            else return ext_bus.read32(ext_bus.ptr, phys, success);
        }
    }

    template<u8 sz, bool do_debug>
    void phys_write(u32 phys, u64 val, bool *success) {
        phys &= 0x1FFFFFFF;
        if constexpr (do_debug) {
            if constexpr (sz == 1) ext_bus.write8_debug(ext_bus.ptr, phys, val, success);
            else if constexpr (sz == 2) ext_bus.write16_debug(ext_bus.ptr, phys, val, success);
            else ext_bus.write32_debug(ext_bus.ptr, phys, val, success);
        } else {
            if constexpr (sz == 1) ext_bus.write8(ext_bus.ptr, phys, val, success);
            else if constexpr (sz == 2) ext_bus.write16(ext_bus.ptr, phys, val, success);
            else ext_bus.write32(ext_bus.ptr, phys, val, success);
        }
    }

    u64 bus_read(u32 addr, u8 sz, bool *success, bool is_fetch = false);
    void bus_write(u32 addr, u8 sz, u64 val, bool *success);
    u64 phys_read(u32 phys, u8 sz, bool *success);
    void phys_write(u32 phys, u8 sz, u64 val, bool *success);

    u64 dma_read(u32 addr, u8 sz, bool *success);
    void dma_write(u32 addr, u8 sz, u64 val, bool *success);
    u64 io_read(u32 addr, u8 sz, bool *success);
    void io_write(u32 addr, u8 sz, u64 val, bool *success);

private:
    template<u8 sz, bool do_debug>
    u64 mem_read(u32 addr) { bool ok = true; return bus_read<sz, do_debug>(addr, &ok); }

    template<u8 sz, bool do_debug>
    void mem_write(u32 addr, u64 val) { bool ok = true; bus_write<sz, do_debug>(addr, val, &ok); }

    void trace_format(ins_t *ins);
    template<bool do_debug> void exec_interrupt(IRQ_SOURCE *src);
    template<bool do_debug> void interrupt();
    void sort_interrupts();
    void IRQ_set_highest_priority();
    void do_sh2_decode();
    void IPR_update();

    template<bool do_debug>
    void fetch_and_exec(bool is_delay_slot) {
        in_delay_slot = is_delay_slot;
        bool ok = true;
        u32 opcode = static_cast<u32>(bus_read<2, do_debug>(regs.PC, &ok, true));
        ins_t *ins = &decoded[static_cast<u32>(do_debug)][opcode];
        if constexpr (!do_debug) {
            step_exec[opcode](this, ins);
            return;
        }
        const u16 hz = hazard_flags[opcode];
        i32 stall = hazard_pre(hz, ins);
        if constexpr (do_debug)
            trace_format(ins);
        ins->exec(this, ins);
        cycles -= charge_instr(cycle_states[opcode], stall);
        hazard_post(hz, ins);
        waitstates = 0;
    }

#define ins(x) template<bool do_debug> static void ins_##x(core *cpu, ins_t *ins)
    ins(EMPTY);
    ins(MOV); ins(MOVI); ins(MOVA); ins(MOVWI); ins(MOVLI);
    ins(MOVBL); ins(MOVWL); ins(MOVLL);
    ins(MOVBS); ins(MOVWS); ins(MOVLS);
    ins(MOVBP); ins(MOVWP); ins(MOVLP);
    ins(MOVBM); ins(MOVWM); ins(MOVLM);
    ins(MOVBL4); ins(MOVWL4); ins(MOVLL4);
    ins(MOVBS4); ins(MOVWS4); ins(MOVLS4);
    ins(MOVBL0); ins(MOVWL0); ins(MOVLL0);
    ins(MOVBS0); ins(MOVWS0); ins(MOVLS0);
    ins(MOVBLG); ins(MOVWLG); ins(MOVLLG);
    ins(MOVBSG); ins(MOVWSG); ins(MOVLSG);
    ins(MOVT);
    ins(SWAPB); ins(SWAPW); ins(XTRCT);
    ins(ADD); ins(ADDI); ins(ADDC); ins(ADDV);
    ins(CMPIM); ins(CMPEQ); ins(CMPHS); ins(CMPGE);
    ins(CMPHI); ins(CMPGT); ins(CMPPL); ins(CMPPZ); ins(CMPSTR);
    ins(DIV0S); ins(DIV0U); ins(DIV1);
    ins(DMULS); ins(DMULU); ins(DT);
    ins(EXTSB); ins(EXTSW); ins(EXTUB); ins(EXTUW);
    ins(MACL); ins(MACW);
    ins(MULL); ins(MULS); ins(MULU);
    ins(NEG); ins(NEGC);
    ins(SUB); ins(SUBC); ins(SUBV);
    ins(AND); ins(ANDI); ins(ANDM);
    ins(NOT); ins(OR); ins(ORI); ins(ORM);
    ins(TAS); ins(TST); ins(TSTI); ins(TSTM);
    ins(XOR); ins(XORI); ins(XORM);
    ins(ROTCL); ins(ROTCR); ins(ROTL); ins(ROTR);
    ins(SHAL); ins(SHAR);
    ins(SHLL); ins(SHLL2); ins(SHLL8); ins(SHLL16);
    ins(SHLR); ins(SHLR2); ins(SHLR8); ins(SHLR16);
    ins(BF); ins(BFS); ins(BT); ins(BTS);
    ins(BRA); ins(BRAF); ins(BSR); ins(BSRF);
    ins(JMP); ins(JSR); ins(RTS);
    ins(CLRMAC); ins(CLRT);
    ins(LDCSR); ins(LDCMSR);
    ins(LDCGBR); ins(LDCMGBR);
    ins(LDCVBR); ins(LDCMVBR);
    ins(LDSMACH); ins(LDSMMACH);
    ins(LDSMACL); ins(LDSMMACL);
    ins(LDSPR); ins(LDSMPR);
    ins(NOP); ins(RTE); ins(SETT); ins(SLEEP);
    ins(STCSR); ins(STCMSR);
    ins(STCGBR); ins(STCMGBR);
    ins(STCVBR); ins(STCMVBR);
    ins(STSMACH); ins(STSMMACH);
    ins(STSMACL); ins(STSMMACL);
    ins(STSPR); ins(STSMPR);
    ins(TRAPA);
#undef ins
};

}
