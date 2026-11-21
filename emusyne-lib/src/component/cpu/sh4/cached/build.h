#pragma once
#include "../sh4.h"
#include "../interpreter/opcodes.h"

namespace SH4 {

// FIPR/FTRV/FSCA/FSRRA are single-precision-only: they compute at PR=0 and are a silent NOP at
// PR=1.
static inline bool sh4_is_pr_pin_op(u16 opcode) {
    if ((opcode & 0xF000u) != 0xF000u) return false;
    return (opcode & 0xF0FFu) == 0xF0EDu // FIPR  FVm,FVn
        || (opcode & 0xF0FFu) == 0xF07Du // FSRRA FRn
        || (opcode & 0xF3FFu) == 0xF1FDu // FTRV  XMTRX,FVn  (excludes FRCHG/FSCHG)
        || (opcode & 0xF1FFu) == 0xF0FDu; // FSCA  FPUL,DRn   (excludes FRCHG/FSCHG)
}

inline void core::accumulate_slice_sens(const ins_t (*slice_tables)[65536]) {
    for (u32 op = 0; op < 65536; op++) {
        if (!slice_sens[op])
            for (u32 s = 1; s < 4; s++)
                if (memcmp(&slice_tables[0][op], &slice_tables[s][op], sizeof(ins_t)) != 0) {
                    slice_sens[op] = 1;
                    break;
                }
        if (!sz_sens[op] && memcmp(&slice_tables[0][op], &slice_tables[2][op], sizeof(ins_t)) != 0) sz_sens[op] = 1;
    }
}

inline void core::build_end_class_table() {
    accumulate_slice_sens(decoded_chain);
    for (u32 op = 0; op < 65536; op++) {
        ins_func handler = decoded[0][0][0][op].exec;
        u8 end_kind = 0;
        if (handler == &core::ins_BFS<false, false> || handler == &core::ins_BTS<false, false> ||
            handler == &core::ins_BRA<false, false> || handler == &core::ins_BRAF<false, false> ||
            handler == &core::ins_BSR<false, false> || handler == &core::ins_BSRF<false, false> ||
            handler == &core::ins_JMP<false, false> || handler == &core::ins_JSR<false, false> ||
            handler == &core::ins_RTS<false, false> || handler == &core::ins_RTE<false, false>)
            end_kind = 2;
        else if (handler == &core::ins_BF<false, false> || handler == &core::ins_BT<false, false> ||
                 handler == &core::ins_TRAPA<false, false> || handler == &core::ins_SLEEP<false, false> ||
                 handler == &core::ins_LDSFPSCR<false, false> || handler == &core::ins_LDSMFPSCR<false, false> ||
                 handler == &core::ins_FSCHG<false, false> || handler == &core::ins_EMPTY<false, false>)
            end_kind = 1;
        end_class[op] = end_kind;
        needs_pc[op] = (end_kind != 0)
            || handler == &core::ins_MOVA<false, false>
            || handler == &core::ins_MOVWI<false, false>
            || handler == &core::ins_MOVLI<false, false>;
    }
}

inline void core::build_block(sh4_block_t *block, u32 off, u8 slice) {
    if (!block->valid) {
        dbg_c_first++;
#if DC_PRPIN_STATS
        block->dbg_seen_sz = 0;
#endif
    }
    else if (block->sens && block->slice != slice) dbg_c_slice++;
    else if (dbg_vfail == 2) dbg_c_stub++;
    else dbg_c_hash++;
    block->ins.clear();
    block->slice = slice;
    block->link_next = block->link_alt = nullptr;
    block->prof_cnt[0] = block->prof_cnt[1] = 0;
    block->bake_requeues = 0;
    ins_t *decode_table = (mmu_on ? decoded_chain_mmu : decoded_chain)[slice];
    u32 fetch_off = off;
    u8 sens = 0, sz_only = 0;
    bool pr_pin = false;
    for (u32 i = 0; i < decode_cap; i++) {
        u32 ram_off = fetch_off & 0x00FF'FFFF;
        u16 opcode = *reinterpret_cast<u16 *>(ram_at(ram_off));
        sens |= slice_sens[opcode];
        sz_only |= sz_sens[opcode];
        pr_pin |= sh4_is_pr_pin_op(opcode);
        block->ins.push_back(decode_table[opcode]);
        if (needs_pc[opcode]) block->ins.back().imm = static_cast<u16>(fetch_off - off);
        u8 end_kind = end_class[opcode];
        fetch_off += 2;
        if (end_kind) {
#if SH4_HARDLINK_AUDIT
            {
                u32 branch_off = (fetch_off - 2) & 0x00FF'FFFF;
                u32 high_nibble = opcode & 0xF000, high_byte = opcode & 0xFF00;
                block->hl_kind = 0;
                if (high_nibble == 0xA000 || high_nibble == 0xB000) { // BRA / BSR
                    block->hl_kind = 1;
                    block->hl_va[0] = (branch_off + 4 + static_cast<u32>(sign_extend<12>(opcode & 0xFFF)) * 2) & 0x00FF'FFFF;
                } else if (high_byte == 0x8900 || high_byte == 0x8B00) { // BT / BF (non-delayed)
                    block->hl_kind = 2;
                    block->hl_va[0] = (branch_off + 4 + static_cast<u32>(sign_extend<8>(opcode & 0xFF)) * 2) & 0x00FF'FFFF;
                    block->hl_va[1] = (branch_off + 2) & 0x00FF'FFFF;
                } else if (high_byte == 0x8D00 || high_byte == 0x8F00) { // BTS / BFS (delayed)
                    block->hl_kind = 2;
                    block->hl_va[0] = (branch_off + 4 + static_cast<u32>(sign_extend<8>(opcode & 0xFF)) * 2) & 0x00FF'FFFF;
                    block->hl_va[1] = (branch_off + 4) & 0x00FF'FFFF;
                }
            }
#endif
            if (end_kind == 2) fetch_off += 2;
            break;
        }
        if ((fetch_off & 0x00FF'FFFF) == 0) break;
        if (mmu_on && (fetch_off & 0x3FFu) == 0) break;
    }
    block->n = static_cast<u16>(block->ins.size());
#if SH4_TAILCALL
    ins_t term{};
    term.exec = &core::ins_BLOCKEND;
    block->ins.push_back(term);
#endif
    block->byte_span = fetch_off - off;
    if (timing_model) {
        sh4_timing_state timing;
        const u16 *timing_attrs = sh4_timing_attr[slice & 3];
        u32 cycles = 0;
        for (u32 i = 0; i < block->n; i++) cycles += timing.step(timing_attrs[block->ins[i].opcode], mmu_on);
        bool delayed = block->byte_span > block->n * 2u;
        if (delayed) {
            u16 slot = *reinterpret_cast<u16 *>(ram_at((off + block->byte_span - 2) & 0x00FF'FFFF));
            cycles += timing.step(timing_attrs[slot], mmu_on);
        }
        if (!cycles) cycles = 1;
        block->tcyc = static_cast<u16>(delayed ? cycles - 1 : cycles);
    } else
        block->tcyc = block->n;
    block->hash = block_hash(off, block->byte_span);
    block->code_prot = 0;
    bool pinned = fp_pr_pin && pr_pin && !sz_only && !(slice & 1u);
    block->sens = pinned ? 0 : sens;
#if DC_PRPIN_STATS
    dbg_prpin_blocks++;
    if (sz_only) dbg_szsens_blocks++;
    if (block->sens) dbg_slicesens_blocks++;
    if (sz_only) {
        u8 sz_bit = static_cast<u8>(1u << ((slice >> 1) & 1u));
        if (!block->dbg_seen_sz) dbg_szsens_first++;
        else if (!(block->dbg_seen_sz & sz_bit)) dbg_multi_sz_blocks++;
        block->dbg_seen_sz |= sz_bit;
    }
    if (pr_pin) {
        dbg_prpin_cand++;
        if (pinned) dbg_prpin_pinned++;
        else if (sz_only) dbg_prpin_szblock++;
        else if (slice & 1u) dbg_prpin_oddslice++;
    }
#endif
    block->valid = 1;
    block->has_fpu = 0;
    if (mmu_on) {
        for (u32 i = 0; i < block->n; i++)
            if (is_fpu_opcode(block->ins[i].opcode)) {
                block->has_fpu = 1;
                break;
            }
        if (!block->has_fpu && block->byte_span > block->n * 2u) {
            u16 slot = *reinterpret_cast<u16 *>(ram_at((off + block->byte_span - 2) & 0x00FF'FFFF));
            if (is_fpu_opcode(slot)) block->has_fpu = 1;
        }
    }

    if (!mmu_on) {
        for (u32 i = 0; i < block->n; i++) {
            ins_t &cell = block->ins[i];
            bool is_l = (cell.exec == &core::ins_MOVLI<true, false, true>);
            bool is_w = (cell.exec == &core::ins_MOVWI<true, false, true>);
            if (!is_l && !is_w) continue;
            u32 cell_off = (off + cell.imm) & 0x00FF'FFFF;
            u32 lit_off = is_l ? ((cell_off & ~3u) + static_cast<u32>(cell.disp) * 4 + 4)
                                : (cell_off + static_cast<u32>(cell.disp) * 2 + 4);
            if (lit_off >= sh4_block_store::RAM_SIZE) continue;
            u8 bake_state = bake_state_fn ? bake_state_fn(lit_off) : 2;
            if (bake_state != 2) {
                if (bake_state == 0) bake_protect_fn(lit_off);
                u32 literal = is_l ? *reinterpret_cast<const u32 *>(ram_at(lit_off))
                             : static_cast<u32>(*reinterpret_cast<const u16 *>(ram_at(lit_off)));
                cell.imm = static_cast<u16>(literal & 0xFFFF);
                cell.disp = static_cast<i16>(static_cast<u16>(literal >> 16));
                cell.exec = is_l ? &core::ins_MOVLI_CONST<true, false, true> : &core::ins_MOVWI_CONST<true, false, true>;
            } else {
                cell.imm = static_cast<u16>(lit_off & 0xFFFF);
                cell.disp = static_cast<i16>(static_cast<u16>(lit_off >> 16));
                cell.exec = is_l ? &core::ins_MOVLI_RAM<true, false, true> : &core::ins_MOVWI_RAM<true, false, true>;
            }
        }
    } else {
        const bool translated = regs.MMUCR.at && ((regs.PC < 0x8000'0000u) || ((regs.PC & 0xE000'0000u) == 0xC000'0000u));
        u32 entry_pa, offset_mask;
        block->lit_page_ofm = 0;
        if (translated && passive_xlate(regs.PC, entry_pa, offset_mask)) {
            block->lit_page_ofm = offset_mask;
            const u32 page_base_va = regs.PC & ~offset_mask;
            const u32 page_base_pa = entry_pa & ~offset_mask;
            for (u32 i = 0; i < block->n; i++) {
                ins_t &cell = block->ins[i];
                bool is_l = cell.exec == &core::ins_MOVLI<true, false, true, 1>;
                bool is_w = cell.exec == &core::ins_MOVWI<true, false, true, 1>;
                if (!is_l && !is_w) continue;
                u32 cell_va = regs.PC + cell.imm;
                u32 lit_va = is_l ? ((cell_va & ~3u) + static_cast<u32>(cell.disp) * 4 + 4)
                                   : (cell_va + static_cast<u32>(cell.disp) * 2 + 4);
#if SH4_MMU_LIT_AUDIT
                {
                    bool same_page = (lit_va & ~offset_mask) == page_base_va;
                    bool same_1k = (lit_va & ~0x3FFu) == (regs.PC & ~0x3FFu);
                    g_mmu_lit_audit.sites++;
                    if (same_1k) g_mmu_lit_audit.same1k++;
                    if (same_page) g_mmu_lit_audit.samepage++;
                    else g_mmu_lit_audit.crosspage++;
                }
#endif
                if ((lit_va & ~offset_mask) != page_base_va) continue;
                u32 lit_pa = page_base_pa | (lit_va & offset_mask);
                if (static_cast<u32>(lit_pa - 0x0C00'0000u) >= 0x0200'0000u) continue;
                u32 lit_off = lit_pa & 0x00FF'FFFF;
                cell.imm = static_cast<u16>(lit_off & 0xFFFF);
                cell.disp = static_cast<i16>(static_cast<u16>(lit_off >> 16));
                cell.exec = is_l ? &core::ins_MOVLI_RAM<true, false, true, true> : &core::ins_MOVWI_RAM<true, false, true, true>;
            }
        }
    }

    block_store.snapshot(block);
    block->verified_gen = ici_gen;
}

} // namespace SH4
