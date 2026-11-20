#pragma once

template<bool do_debug>
void core::run_cycles_cached(i32 howmany, u64 ahead_from)
{
    cycles += howmany;
    cur_ahead_from = ahead_from;
    while (cycles > 0) {
        if constexpr (do_debug) {
            if (::dbg.do_break) { cycles = 0; break; }
        }
        if (rv_stall) { rv_stall_backout(); break; }

        cur_start = master_cycles - static_cast<u64>(cycles);
        line_block *blk = nullptr;
        if (!do_debug && resume_blk && resume_gen == cache.gen && (regs.PC & ~0xFu) == resume_line) {
            blk = resume_blk;
        } else {
            const u32 region = regs.PC >> 29;
            if (!do_debug && master_cycles - static_cast<u64>(cycles) >= ahead_from
                && !(region == 4 || region == 6 || (region == 0 && cache.resident(regs.PC)))) {
                rv_stall_backout();
                resume_blk = nullptr;
                break;
            }
            switch (region) {
                case 0:
                    blk = cache.fetch_hit(regs.PC & 0x1FFFFFFF, cur_lru, cur_lru_and, cur_lru_or);
                    if (!blk) blk = cache.fetch_block(regs.PC & 0x1FFFFFFF);
                    break;
                case 4: case 6: cur_lru = nullptr; blk = cache.data_array_block(regs.PC); break; // code in cache-as-RAM
                default: break;
            }
        }
        resume_blk = nullptr;
        if (!blk) {
            const u64 start = cycle_pos();
            cur_start = start;
            fetch_and_exec<do_debug>(false);
            if (irq_pending | rv_stall) pin_stepped(start);
            if (irq_pending) interrupt<do_debug>();
            continue;
        }
        const u32 line_base = regs.PC & ~0xFu;
        for (;;) {
            if constexpr (do_debug) {
                if (::dbg.do_break) { cycles = 0; break; }
            }
            in_delay_slot = false;
            u32 i = (regs.PC >> 1) & 7;
            ins_t *ins = &blk->op[i];
            const u64 start = cycle_pos();
            if (!do_debug && start >= ahead_from) {
                const u8 rc = blk->ra[i];
                if (ra_n == RA_MAX || irq_pending || (rc != RA_ALU && !ra_safe(rc, ins, blk, i))) {
                    rv_stall_backout();
                    if (!end_block && blk->valid) {
                        resume_blk = blk;
                        resume_line = line_base;
                        resume_gen = cache.gen;
                    }
                    return;
                }
                ra_start[ra_n++] = start;
            }
            cur_start = start;
            bump_code_lru();
            is_in_instruction = true;
            if constexpr (do_debug) {
                ins = &decoded[1][ins->opcode];
                trace_format(ins);
                const u16 hz = blk->hz[i];
                i32 stall = hazard_pre(hz, ins);
                ins->exec(this, ins);
                is_in_instruction = false;
                cycles -= charge_instr(blk->cyc[i], stall);
                hazard_post(hz, ins);
                waitstates = 0;
            } else {
                ins->exec(this, ins);
                is_in_instruction = false;
            }
            if (irq_pending | rv_stall) pin_stepped(start);
            if (irq_pending) { interrupt<do_debug>(); break; }
            if (cycles <= 0) {
                if (!do_debug && !end_block && blk->valid && (regs.PC & ~0xFu) == line_base) {
                    resume_blk = blk;
                    resume_line = line_base;
                    resume_gen = cache.gen;
                }
                break;
            }
            if (end_block) { end_block = false; break; }
            if (!blk->valid) break;
            if ((regs.PC & ~0xFu) != line_base) break;
        }
    }
}
