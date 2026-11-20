#pragma once
#include "../sh4.h"
#include "../interpreter/opcodes.h"

namespace SH4 {

// FIPR/FTRV/FSCA/FSRRA are single-precision-only: they compute at PR=0 and are a silent NOP at
// PR=1.
static inline bool sh4_is_pr_pin_op(u16 op) {
    if ((op & 0xF000u) != 0xF000u) return false;
    return (op & 0xF0FFu) == 0xF0EDu // FIPR  FVm,FVn
        || (op & 0xF0FFu) == 0xF07Du // FSRRA FRn
        || (op & 0xF3FFu) == 0xF1FDu // FTRV  XMTRX,FVn  (excludes FRCHG/FSCHG)
        || (op & 0xF1FFu) == 0xF0FDu; // FSCA  FPUL,DRn   (excludes FRCHG/FSCHG)
}

inline void core::accumulate_slice_sens(const ins_t (*tbl)[65536]) {
    for (u32 op = 0; op < 65536; op++) {
        if (!slice_sens[op])
            for (u32 s = 1; s < 4; s++)
                if (memcmp(&tbl[0][op], &tbl[s][op], sizeof(ins_t)) != 0) { slice_sens[op] = 1; break; }
        if (!sz_sens[op] && memcmp(&tbl[0][op], &tbl[2][op], sizeof(ins_t)) != 0) sz_sens[op] = 1;
    }
}

inline void core::build_end_class_table() {
    accumulate_slice_sens(decoded_chain);
    for (u32 op = 0; op < 65536; op++) {
        ins_func f = decoded[0][0][0][op].exec;
        u8 c = 0;
        if (f == &core::ins_BFS<false, false> || f == &core::ins_BTS<false, false> ||
            f == &core::ins_BRA<false, false> || f == &core::ins_BRAF<false, false> ||
            f == &core::ins_BSR<false, false> || f == &core::ins_BSRF<false, false> ||
            f == &core::ins_JMP<false, false> || f == &core::ins_JSR<false, false> ||
            f == &core::ins_RTS<false, false> || f == &core::ins_RTE<false, false>)
            c = 2;
        else if (f == &core::ins_BF<false, false> || f == &core::ins_BT<false, false> ||
                 f == &core::ins_TRAPA<false, false> || f == &core::ins_SLEEP<false, false> ||
                 f == &core::ins_LDSFPSCR<false, false> || f == &core::ins_LDSMFPSCR<false, false> ||
                 f == &core::ins_FSCHG<false, false> || f == &core::ins_EMPTY<false, false>)
            c = 1;
        end_class[op] = c;
        needs_pc[op] = (c != 0)
            || f == &core::ins_MOVA<false, false>
            || f == &core::ins_MOVWI<false, false>
            || f == &core::ins_MOVLI<false, false>;
    }
}

inline void core::compile_block(sh4_block_t *bl, u32 off, u8 slice) {
    if (!bl->valid) {
        dbg_c_first++;
#if DC_PRPIN_STATS
        bl->dbg_seen_sz = 0;
#endif
    }
    else if (bl->sens && bl->slice != slice) dbg_c_slice++;
    else if (dbg_vfail == 2) dbg_c_stub++;
    else dbg_c_hash++;
    bl->ins.clear();
    bl->slice = slice;
    bl->link_next = bl->link_alt = nullptr;
    bl->prof_cnt[0] = bl->prof_cnt[1] = 0;
    bl->bake_requeues = 0;
    ins_t *tbl = (mmu_on ? decoded_chain_mmu : decoded_chain)[slice];
    u32 a = off;
    u8 sens = 0, sz_only = 0; bool pr_pin = false;
    for (u32 i = 0; i < decode_cap; i++) {
        u32 ao = a & 0x00FF'FFFF;
        u16 opcode = *reinterpret_cast<u16 *>(ram_at(ao));
        sens |= slice_sens[opcode];
        sz_only |= sz_sens[opcode];
        pr_pin |= sh4_is_pr_pin_op(opcode);
        bl->ins.push_back(tbl[opcode]);
        if (needs_pc[opcode])
            bl->ins.back().imm = static_cast<u16>(a - off);
        u8 c = end_class[opcode];
        a += 2;
        if (c) {
#if SH4_HARDLINK_AUDIT
            { u32 toff = (a - 2) & 0x00FF'FFFF; u32 hi = opcode & 0xF000, hh = opcode & 0xFF00; bl->hl_kind = 0;
              if (hi == 0xA000 || hi == 0xB000) { bl->hl_kind = 1; // BRA / BSR
                  bl->hl_va[0] = (toff + 4 + static_cast<u32>(sign_extend<12>(opcode & 0xFFF)) * 2) & 0x00FF'FFFF; }
              else if (hh == 0x8900 || hh == 0x8B00) { bl->hl_kind = 2; // BT / BF (non-delayed)
                  bl->hl_va[0] = (toff + 4 + static_cast<u32>(sign_extend<8>(opcode & 0xFF)) * 2) & 0x00FF'FFFF; bl->hl_va[1] = (toff + 2) & 0x00FF'FFFF; }
              else if (hh == 0x8D00 || hh == 0x8F00) { bl->hl_kind = 2; // BTS / BFS (delayed)
                  bl->hl_va[0] = (toff + 4 + static_cast<u32>(sign_extend<8>(opcode & 0xFF)) * 2) & 0x00FF'FFFF; bl->hl_va[1] = (toff + 4) & 0x00FF'FFFF; } }
#endif
            if (c == 2) a += 2; break; }
        if ((a & 0x00FF'FFFF) == 0) break;
        if (mmu_on && (a & 0x3FFu) == 0) break;
    }
    bl->n = static_cast<u16>(bl->ins.size());
#if SH4_TAILCALL
    ins_t term{};
    term.exec = &core::ins_BLOCKEND;
    bl->ins.push_back(term);
#endif
    bl->byte_span = a - off;
    if (timing_model) {
        sh4_timing_state st;
        const u16 *tab = sh4_timing_attr[slice & 3];
        u32 tc = 0;
        for (u32 i = 0; i < bl->n; i++) tc += st.step(tab[bl->ins[i].opcode], mmu_on);
        bool delayed = bl->byte_span > bl->n * 2u;
        if (delayed) {
            u16 slot = *reinterpret_cast<u16 *>(ram_at((off + bl->byte_span - 2) & 0x00FF'FFFF));
            tc += st.step(tab[slot], mmu_on);
        }
        if (!tc) tc = 1;
        bl->tcyc = static_cast<u16>(delayed ? tc - 1 : tc);
    } else
        bl->tcyc = bl->n;
    bl->hash = block_hash(off, bl->byte_span);
    bl->code_prot = 0;
    bool pinned = fp_pr_pin && pr_pin && !sz_only && !(slice & 1u);
    bl->sens = pinned ? 0 : sens;
#if DC_PRPIN_STATS
    dbg_prpin_blocks++;
    if (sz_only) dbg_szsens_blocks++;
    if (bl->sens) dbg_slicesens_blocks++;
    if (sz_only) {
        u8 cur = static_cast<u8>(1u << ((slice >> 1) & 1u));
        if (!bl->dbg_seen_sz) dbg_szsens_first++;
        else if (!(bl->dbg_seen_sz & cur)) dbg_multi_sz_blocks++;
        bl->dbg_seen_sz |= cur;
    }
    if (pr_pin) {
        dbg_prpin_cand++;
        if (pinned) dbg_prpin_pinned++;
        else if (sz_only) dbg_prpin_szblock++;
        else if (slice & 1u) dbg_prpin_oddslice++;
    }
#endif
    bl->valid = 1;
    bl->has_fpu = 0;
    if (mmu_on) {
        for (u32 i = 0; i < bl->n; i++)
            if (is_fpu_opcode(bl->ins[i].opcode)) { bl->has_fpu = 1; break; }
        if (!bl->has_fpu && bl->byte_span > bl->n * 2u) {
            u16 slot = *reinterpret_cast<u16 *>(ram_at((off + bl->byte_span - 2) & 0x00FF'FFFF));
            if (is_fpu_opcode(slot)) bl->has_fpu = 1;
        }
    }

    if (!mmu_on) {
        for (u32 i = 0; i < bl->n; i++) {
            ins_t &c = bl->ins[i];
            bool is_l = (c.exec == &core::ins_MOVLI<true, false, true>);
            bool is_w = (c.exec == &core::ins_MOVWI<true, false, true>);
            if (!is_l && !is_w) continue;
            u32 cell_off = (off + c.imm) & 0x00FF'FFFF;
            u32 lit_off = is_l ? ((cell_off & ~3u) + static_cast<u32>(c.disp) * 4 + 4)
                                : (cell_off + static_cast<u32>(c.disp) * 2 + 4);
            if (lit_off >= sh4_block_store::RAM_SIZE) continue;
            u8 bs = bake_state_fn ? bake_state_fn(lit_off) : 2;
            if (bs != 2) {
                if (bs == 0) bake_protect_fn(lit_off);
                u32 v = is_l ? *reinterpret_cast<const u32 *>(ram_at(lit_off))
                             : static_cast<u32>(*reinterpret_cast<const u16 *>(ram_at(lit_off)));
                c.imm = static_cast<u16>(v & 0xFFFF);
                c.disp = static_cast<i16>(static_cast<u16>(v >> 16));
                c.exec = is_l ? &core::ins_MOVLI_CONST<true, false, true>
                              : &core::ins_MOVWI_CONST<true, false, true>;
            } else {
                c.imm = static_cast<u16>(lit_off & 0xFFFF);
                c.disp = static_cast<i16>(static_cast<u16>(lit_off >> 16));
                c.exec = is_l ? &core::ins_MOVLI_RAM<true, false, true>
                              : &core::ins_MOVWI_RAM<true, false, true>;
            }
        }
    } else {
        const bool translated = regs.MMUCR.at && ((regs.PC < 0x8000'0000u) || ((regs.PC & 0xE000'0000u) == 0xC000'0000u));
        u32 entry_pa, ofm;
        bl->lit_page_ofm = 0;
        if (translated && passive_xlate(regs.PC, entry_pa, ofm)) {
            bl->lit_page_ofm = ofm;
            const u32 page_base_va = regs.PC & ~ofm;
            const u32 page_base_pa = entry_pa & ~ofm;
            for (u32 i = 0; i < bl->n; i++) {
                ins_t &c = bl->ins[i];
                bool is_l = c.exec == &core::ins_MOVLI<true, false, true, 1>;
                bool is_w = c.exec == &core::ins_MOVWI<true, false, true, 1>;
                if (!is_l && !is_w) continue;
                u32 cell_va = regs.PC + c.imm;
                u32 lit_va = is_l ? ((cell_va & ~3u) + static_cast<u32>(c.disp) * 4 + 4)
                                   : (cell_va + static_cast<u32>(c.disp) * 2 + 4);
#if SH4_MMU_LIT_AUDIT
                { bool sp = (lit_va & ~ofm) == page_base_va;
                  bool s1k = (lit_va & ~0x3FFu) == (regs.PC & ~0x3FFu);
                  g_mmu_lit_audit.sites++;
                  if (s1k) g_mmu_lit_audit.same1k++;
                  if (sp) g_mmu_lit_audit.samepage++; else g_mmu_lit_audit.crosspage++; }
#endif
                if ((lit_va & ~ofm) != page_base_va) continue;
                u32 lit_pa = page_base_pa | (lit_va & ofm);
                if (static_cast<u32>(lit_pa - 0x0C00'0000u) >= 0x0200'0000u) continue;
                u32 lit_off = lit_pa & 0x00FF'FFFF;
                c.imm = static_cast<u16>(lit_off & 0xFFFF);
                c.disp = static_cast<i16>(static_cast<u16>(lit_off >> 16));
                c.exec = is_l ? &core::ins_MOVLI_RAM<true, false, true, true> : &core::ins_MOVWI_RAM<true, false, true, true>;
            }
        }
    }

    block_store.snapshot(bl);
    bl->verified_gen = ici_gen;
}

template<bool icount>
inline void core::execute_block(sh4_block_t *bl) {
    ins_t *p = bl->ins.data();
    cur_block = bl;
    cur_base_pc = regs.PC;
    u32 n = bl->n;
    *tmu.master_cycles += clk_charge(bl->tcyc);
    if constexpr (icount) retired_instr += n;
    regs.PC = cur_base_pc + bl->byte_span;
    for (u32 i = 0; i < n; i++) {
        p[i].exec(this, &p[i]);
        if (block_abort) { block_abort = false; break; }
    }
}

inline void core::run_cycles_cached(i32 howmany) {
    if (jit_icount) run_cycles_cached_as<true>(howmany);
    else run_cycles_cached_as<false>(howmany);
}

template<bool icount>
inline void core::run_cycles_cached_as(i32) {
    in_instruction = true;
#if DC_JIT_PROFILE
    sh4_jitprof::start();
#endif
#if SH4_CI_WIN_OK
    if (ci_win && SH4_CI_SETJMP(ci_jmp)) {
#if !defined(_WIN32)
        sigset_t _ss; sigemptyset(&_ss); sigaddset(&_ss, SIGSEGV); sigaddset(&_ss, SIGBUS);
        sigprocmask(SIG_UNBLOCK, &_ss, nullptr); // POSIX: signals stay blocked in the handler after the jump
#endif
        mmu_ds_branch_pc = 0;
        block_abort = false;
        cur_block = nullptr;
    }
#endif
#if SH4_HARDLINK_AUDIT
    hl_prev = nullptr;
#endif
    while (static_cast<i64>(*tmu.master_cycles) < scheduler->next_event_tc) {
        if (mmu_reset_pending) {
            mmu_reset_pending = false;
            drop_block_cache();
            if (mmu_relayout) mmu_relayout(mmu_relayout_ctx);
            continue;
        }
        if (jit_flush_pending.load(std::memory_order_relaxed)) jit_full_flush();
        if (__builtin_expect(bake_flush_fn != nullptr, 1) && __builtin_expect(bake_flush_fn(), 0)) drop_block_cache();
        u32 va = regs.PC;
        if (mmu_needed_at_fetch(va)) { enable_mmu_runtime(); continue; }
        if (mmu_on) {
#if DC_LOCKSTEP_DIAG
            mmu_xlat_rcc++;
            if (tlb_diag && tlb_diag_disp) fprintf(tlb_diag, "D r %08x\n", va);
#endif
            va = translate_slow<false, true>(va, va);
            if (!va) continue;
        }
        u32 pa = va & 0x1FFF'FFFF;
        if (static_cast<u32>(pa - 0x0C00'0000) >= 0x0200'0000) {
            fetch_and_exec<false>(false);
            continue;
        }
        u32 off = pa & 0x00FF'FFFF;
        sh4_block_t *bl = block_store.get(off);
#if SH4_HARDLINK_AUDIT
        if (sh4_block_t *hlp = hl_prev; hlp && hlp->hl_kind && hlp->valid) { u32 k = hlp->hl_kind;
              g_hl_audit.exits[k]++;
              bool st = (off == hlp->hl_va[0]) || (k == 2 && off == hlp->hl_va[1]);
              if (st) { g_hl_audit.static_edge[k]++; if (bl->valid) g_hl_audit.hit[k]++; } }
        hl_prev = bl;
#endif
        u8 slice = static_cast<u8>((regs.FPSCR.SZ << 1) | regs.FPSCR.PR);
#if SH4_SMC_FLUSH_ONLY
        if (!bl->valid || (bl->sens && bl->slice != slice) || !verify_gen(bl, off)) {
#else
        if (!bl->valid || (bl->sens && bl->slice != slice) || block_smc_dirty(bl, off)) {
#endif
            if (bl->valid && bl->slice == slice) dbg_recompiles++;
            dbg_compiles++;
            compile_block(bl, off, slice);
            bl->native = nullptr; bl->native_fi = nullptr; bl->jit_state = 0; bl->jit_hot = 0; bl->jit_va = 0;
            unlink_in_edges(bl);
            bl->native_gen++;
            if (bl->has_bakes) { bl->has_bakes = 0; bake_note_flush(); }
        }
#if SH4_BAKE_AUDIT
        if (bl->jit_hot < SH4_JIT_HOT && ++bl->jit_hot == SH4_JIT_HOT) {
            g_bake_audit.hot_blocks++;
            g_bake_audit.protect_range(off, bl->byte_span);
            for (u32 i = 0; i < bl->n; i++) {
                const ins_t &c = bl->ins[i];
                bool lit = c.exec == &core::ins_MOVLI_RAM<true, false, true> || c.exec == &core::ins_MOVWI_RAM<true, false, true>
                        || c.exec == &core::ins_MOVLI_RAM<true, false, true, true> || c.exec == &core::ins_MOVWI_RAM<true, false, true, true>;
                if (!lit) continue;
                u32 lo = (static_cast<u32>(static_cast<u16>(c.disp)) << 16) | static_cast<u32>(c.imm);
                g_bake_audit.protect_range(lo, 4);
                g_bake_audit.lit_sites++;
            }
        }
#endif
#if SH4_FPX_AUDIT
        if (!bl->fpx_scanned && bl->valid) {
            u32 rd = 0, wr = 0;
            for (u32 i = 0; i < bl->n; i++) {
                u16 op = *reinterpret_cast<const u16 *>(ram_at(off + i * 2));
                u32 ord = 0, owr = 0;
                sh4_fpx_scan_op(op, bl->slice, ord, owr);
                rd |= ord & ~wr; wr |= owr;
            }
            bl->fpx_in = static_cast<u16>(rd); bl->fpx_out = static_cast<u16>(wr); bl->fpx_scanned = 1;
        }
        if (sh4_block_t *fp = fpx_prev; fp && bl->fpx_scanned) {
            u32 carry = fp->fpx_out & bl->fpx_in;
            g_fpx_audit.edges++;
            if (bl->fpx_in) g_fpx_audit.edges_fpin++;
            if (carry) { g_fpx_audit.carry_edges++; u32 c = static_cast<u32>(__builtin_popcount(carry));
                         g_fpx_audit.carry_regs += c; g_fpx_audit.carry_hist[c]++;
                         for (u32 r = carry; r;) { u32 b = static_cast<u32>(__builtin_ctz(r)); g_fpx_audit.carry_reg[b]++; r &= r - 1; } }
            g_fpx_audit.in_regs += __builtin_popcount(bl->fpx_in);
        }
        fpx_prev = bl;
#endif
        if (__builtin_expect(bl->has_fpu && regs.SR.FD, 0)) {
#if DC_FD_COUNT
            dbg_fd_interp_ins++;
#endif
            fetch_and_exec<false>(false); continue;
        }
        if (jit_enable && (jit_mmu || !mmu_on) && try_run_native(bl, slice)) {
#ifdef DC_DIAG_JIT
            dbg_native_dispatch++;
#endif
#if DC_JIT_STATS
            st_native_disp++;
#endif
            continue;
        }
#ifdef DC_DIAG_JIT
        dbg_cached_ins += bl->n;
#endif
#if DC_JIT_STATS
        if (jit_enable) st_cached_disp++;
#endif
        mmio_probe = hw_fastmem;
#if SH4_TAILCALL
        ins_t *i0 = bl->ins.data();
        cur_block = bl;
        cur_base_pc = regs.PC;
        *tmu.master_cycles += clk_charge(bl->tcyc);
        if constexpr (icount) retired_instr += bl->n;
        i0->exec(this, i0);
#else
        execute_block<icount>(bl);
#endif
        mmio_probe = false;
    }
    in_instruction = false;
}

SH4_PRESERVE_NONE inline void core::ins_BLOCKEND(core *cpu, ins_t *) {
    cpu->regs.PC = cpu->cur_base_pc + cpu->cur_block->byte_span;
}

} // namespace SH4
