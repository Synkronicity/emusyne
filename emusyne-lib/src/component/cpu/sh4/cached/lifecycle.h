#pragma once
#include "../sh4.h"

namespace SH4 {

    inline u32 core::block_hash(u32 off, u32 byte_span) const {
        u32 hash = 2166136261u, halfwords = byte_span >> 1;
        const u16 *code = reinterpret_cast<const u16 *>(ram_base + (off & 0x00FF'FFFF));
        for (u32 i = 0; i < halfwords; i++) hash = (hash ^ code[i]) * 16777619u;
        return hash;
    }

    inline u32 core::region_hash(u32 start_off, const u32 *segments, u32 segment_count) const {
        u32 hash = 2166136261u;
        const u32 page = start_off & 0xFF'F000u;
        for (u32 q = 0; q < segment_count; q++) {
            const u16 *code = reinterpret_cast<const u16 *>(ram_base + page + (segments[q] >> 16));
            for (u32 i = 0, halfwords = (segments[q] & 0xFFFFu) >> 1; i < halfwords; i++) hash = (hash ^ code[i]) * 16777619u;
        }
        return hash;
    }

    inline u32 core::region_hash(const sh4_block_t *block) const { return region_hash(block->start_off, block->rgn_seg, block->rgn_n); }

    inline bool core::region_overlaps(const sh4_block_t *block, u32 off, u32 len) const {
        const u32 page = block->start_off & 0xFF'F000u;
        for (u32 q = 0; q < block->rgn_n; q++) {
            const u32 seg_start = page + (block->rgn_seg[q] >> 16), seg_end = seg_start + (block->rgn_seg[q] & 0xFFFFu);
            if (seg_start < off + len && off < seg_end) return true;
        }
        return false;
    }

    inline bool core::block_smc_dirty(sh4_block_t *block, u32 off) {
        if (!block_store.stale(block)) return false;
        if (block_hash(off, block->byte_span) == block->hash) {
            block_store.snapshot(block);
            dbg_selfcheck++;
            return false;
        }
        return true;
    }

    inline void core::timed_drain() {
        if (!jit_async) return;
#if DC_SUBSYS_TIMING
        auto drain_start = std::chrono::steady_clock::now();
#endif
        async_jit.drain();
#if DC_SUBSYS_TIMING
        dbg_drain_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - drain_start).count());
        dbg_drain_calls++;
#endif
    }

    [[gnu::always_inline]] inline void core::unlink_in_edges(sh4_block_t *block) {
        if (block->in_edges.empty()) return;
        for (void **slot : block->in_edges) *slot = nullptr;
        block->in_edges.clear();
    }

    [[gnu::cold]] inline void core::bake_note_flush() { if (jit_bakelink == 3 && !mmu_on) jit_flush_pending.store(true, std::memory_order_relaxed); }

    [[gnu::cold]] inline void core::bake_requeue(sh4_block_t *block) {
        block->bake_want = 0;
        if (block->bake_requeues >= SH4_BAKE_CAP) return;
        block->bake_requeues++;
#if DC_JIT_STATS
        dbg_bake_requeue++;
#endif
        if (block->jit_state != 1) return;
        if (jit_async) {
            block->bake_rq = 1;
            return;
        }
        block->native = nullptr;
        block->native_fi = nullptr;
        block->jit_state = 0;
        block->jit_va = 0;
        block->jit_hot = static_cast<u16>(jit_hot_n - 1);
        block->native_gen++;
        unlink_in_edges(block);
        if (block->has_bakes) {
            block->has_bakes = 0;
            bake_note_flush();
        }
    }

    [[gnu::cold]] inline void core::unlink_all_edges() {
        for (u32 p = 0; p < sh4_block_store::NPAGES; p++) {
            sh4_block_t **slots = block_store.l2[p];
            if (!slots) continue;
            for (u32 s = 0; s < sh4_block_store::PAGE_SLOTS; s++) {
                sh4_block_t *block = slots[s];
                if (!block) continue;
                block->edge_block[0] = block->edge_block[1] = nullptr;
                block->in_edges.clear();
                block->native_gen++;
            }
        }
    }

    [[gnu::always_inline]] inline void core::fill_edge(sh4_block_t *prev_block, sh4_block_t *next_block, u32 va) {
        if (!prev_block->edge_kind) return;
        i32 edge = (prev_block->edge_va[0] == va) ? 0 : (prev_block->edge_kind == 2 && prev_block->edge_va[1] == va) ? 1 : -1;
        if (edge < 0) return;
        if (__builtin_expect(next_block->has_fpu && prev_block->fd_unguarded, 0)) return;
        if (__builtin_expect(prev_block->bake_want & (1u << edge), 0)) {
            bake_requeue(prev_block);
            return;
        }
        if (prev_block->edge_block[edge] == next_block) return;
        prev_block->edge_block[edge] = next_block;
        next_block->in_edges.push_back(&prev_block->edge_block[edge]);
#if DC_JIT_STATS
        dbg_hl_fill++;
#endif
    }

    [[gnu::always_inline]] inline void core::bake_prof_record(sh4_block_t *block, u32 exit_va) {
        if (block->prof_cnt[0] && block->prof_va[0] == exit_va) { if (block->prof_cnt[0] < 255) block->prof_cnt[0]++; }
        else if (block->prof_cnt[1] && block->prof_va[1] == exit_va) { if (block->prof_cnt[1] < 255) block->prof_cnt[1]++; }
        else if (!block->prof_cnt[0]) {
            block->prof_va[0] = exit_va;
            block->prof_cnt[0] = 1;
        } else if (!block->prof_cnt[1]) {
            block->prof_va[1] = exit_va;
            block->prof_cnt[1] = 1;
        }
    }

    inline u8 core::detect_static_edges(u32 pc, u32 start_off, u32 byte_span, u32 va_out[2]) {
        u32 ins_count = byte_span >> 1;
        if (ins_count >= 2) {
            u16 branch_op = *reinterpret_cast<u16 *>(ram_at((start_off + (ins_count - 2) * 2) & 0xFF'FFFFu));
            u32 branch_pc = pc + (ins_count - 2) * 2;
            if ((branch_op & 0xF000) == 0xA000 || (branch_op & 0xF000) == 0xB000) { // BRA / BSR
                va_out[0] = branch_pc + 4 + static_cast<u32>(sign_extend<12>(branch_op & 0xFFF)) * 2;
                return 1;
            }
            if ((branch_op & 0xFF00) == 0x8D00 || (branch_op & 0xFF00) == 0x8F00) { // BT/S / BF/S
                va_out[0] = branch_pc + 4 + static_cast<u32>(sign_extend<8>(branch_op & 0xFF)) * 2;
                va_out[1] = branch_pc + 4;
                return 2;
            }
        }
        if (ins_count >= 1) {
            u16 branch_op = *reinterpret_cast<u16 *>(ram_at((start_off + (ins_count - 1) * 2) & 0xFF'FFFFu));
            u32 branch_pc = pc + (ins_count - 1) * 2;
            if ((branch_op & 0xFF00) == 0x8900 || (branch_op & 0xFF00) == 0x8B00) { // BT / BF
                va_out[0] = branch_pc + 4 + static_cast<u32>(sign_extend<8>(branch_op & 0xFF)) * 2;
                va_out[1] = branch_pc + 2;
                return 2;
            }
        }
        return 0;
    }

    inline sh4_block_t *core::resolve_bake_target(u32 va, u8 slice, u32 src_pc, u32 src_off, u32 offset_mask) {
        u32 off;
        if (!mmu_on) {
            u32 pa = va & 0x1FFF'FFFFu;
            if (pa - 0x0C00'0000u >= 0x0200'0000u) return nullptr;
            off = pa & 0xFF'FFFFu;
        } else {
            if ((va & ~offset_mask) != (src_pc & ~offset_mask)) return nullptr;
            off = ((src_off & ~offset_mask) | (va & offset_mask)) & 0xFF'FFFFu;
        }
        sh4_block_t *target = block_store.get(off);
        if (!target->valid || target->jit_state != 1 || !target->native_fi || target->jit_va != va) return nullptr;
        if (target->sens) return nullptr;
        if (target->has_fpu && regs.SR.FD) return nullptr; // Instruction-precise FPU-disable exceptions.
#if SH4_SMC_FLUSH_ONLY
        if (!verify_gen(target, target->start_off)) return nullptr;
#else
        if (block_store.stale(target)) return nullptr;
#endif
        return target;
    }

    inline u8 core::fd_guard_omit(sh4_block_t *block, u32 pc) {
        if (!mmu_on || !jit_hardlink) return 0;
        u32 offset_mask = (jit_lit_fullpage && block->lit_page_ofm) ? block->lit_page_ofm : 0x3FFu;
        u32 edge_targets[2] = {0, 0};
        u8 edge_count = detect_static_edges(pc, block->start_off, block->byte_span, edge_targets);
        if (!edge_count) return 0;
        for (u32 i = 0; i < edge_count; i++) {
            if ((edge_targets[i] & ~offset_mask) != (pc & ~offset_mask)) return 0;
            u32 off = ((block->start_off & ~offset_mask) | (edge_targets[i] & offset_mask)) & 0xFF'FFFFu;
            sh4_block_t *target = block_store.get(off);
            if (!target->valid || target->has_fpu) return 0;
        }
#if DC_FD_COUNT
        dbg_fdg_omit++;
#endif
        return 1;
    }

    inline void core::bake_plan(sh4_block_t *block, u32 pc, u8 slice, sh4_bake_req &request) {
        if (!jit_bakelink || !jit_hardlink || block->bake_requeues >= SH4_BAKE_CAP) return;
        // MMU: 1K WinCE minimum, a subset of any larger page.
        u32 offset_mask = (mmu_on && jit_lit_fullpage && block->lit_page_ofm) ? block->lit_page_ofm : 0x3FFu;
        u32 edge_targets[2] = {0, 0};
        u8 edge_count = detect_static_edges(pc, block->start_off, block->byte_span, edge_targets);
        if (!edge_count) return;
        for (u32 i = 0; i < edge_count; i++) if (edge_targets[i] == pc) return;
        for (u32 i = 0; i < edge_count; i++) {
            if (jit_bakelink >= 2) {
                u32 profiled = static_cast<u32>(block->prof_cnt[0]) + block->prof_cnt[1];
                if (profiled < 2) {
                    if (!mmu_on) request.want |= 1u << i;
                    continue;
                }
                bool warm = false;
                for (u32 j = 0; j < 2; j++)
                    if (block->prof_va[j] == edge_targets[i] && block->prof_cnt[j] >= 2 && block->prof_cnt[j] * 4u >= profiled * 3u) warm = true;
                if (!warm) continue;
            }
            if (sh4_block_t *target = resolve_bake_target(edge_targets[i], slice, pc, block->start_off, offset_mask)) {
                request.blk[i] = target;
                request.fi[i] = target->native_fi;
                request.va[i] = edge_targets[i];
                request.gen[i] = target->native_gen;
            } else if (!mmu_on) request.want |= 1u << i;
        }
    }

    inline void core::ic_invalidate_blocks() {
#if DC_SH4_PROF
        sh4prof_scope sprof(&g_sh4p_ici);
        g_sh4p_ici_n++;
#endif
        dbg_ici_count++;
        ici_gen++;
        dbg_ici_scanned += susp_list.size();
        size_t kept = 0;
        for (size_t r = 0; r < susp_list.size(); r++) {
            sh4_block_t *block = susp_list[r];
            if (block->jit_state == 1 && !block->code_prot) {
                block->jit_va = 0;
                // WinCE recycles slot-0 user pages constantly.
                unlink_in_edges(block);
                block->native_gen++;
                susp_list[kept++] = block;
            }
            else block->on_susp = 0;
        }
        susp_list.resize(kept);
        if (scheduler && !ici_break_sched)
            scheduler->only_add_abs(scheduler->current_time(), 0, this, &sch_ici_break, &ici_break_sched);
    }

    [[gnu::always_inline]] inline bool core::verify_gen(sh4_block_t *block, u32 off) {
        if (block->code_prot) {
            block->verified_gen = ici_gen;
            return true;
        }
        if (block->verified_gen == ici_gen) return true;
        if (block_hash(off, block->byte_span) != block->hash) {
            dbg_vfail = 1;
            return false;
        }
        if (block->jit_state == 1 && block->rgn_n && region_hash(block) != block->rgn_hash) {
            dbg_vfail = 3;
            return false;
        }
        if (block->jit_state == 1 && block->devirt) {
            if (*reinterpret_cast<const u16 *>(ram_at(block->devirt_stub_off)) != 0x000Bu ||
                *reinterpret_cast<const u16 *>(ram_at(block->devirt_stub_off + 2u)) != 0x0009u) {
                dbg_vfail = 2;
                return false;
            }
        }
        block->verified_gen = ici_gen;
        if (block->jit_state == 1 && !block->jit_va) block->jit_va = block->native_va;
        return true;
    }

    inline bool core::codeprot_try(sh4_block_t *block) {
        if (!codeprot_on || !codeprot_protect_cb) return false;
        if (!codeprot_protect_cb(block->start_off, block->byte_span)) return false;
        if (block->devirt && !codeprot_protect_cb(block->devirt_stub_off, 4)) return false;
        for (u32 q = 0; q < block->rgn_n; q++)
            if (!codeprot_protect_cb((block->start_off & 0xFF'F000u) + (block->rgn_seg[q] >> 16), block->rgn_seg[q] & 0xFFFFu)) return false;
        if (block_hash(block->start_off, block->byte_span) != block->hash) return false;
        if (block->rgn_n && region_hash(block) != block->rgn_hash) return false;
        if (block->devirt && (*reinterpret_cast<const u16 *>(ram_at(block->devirt_stub_off)) != 0x000Bu ||
                           *reinterpret_cast<const u16 *>(ram_at(block->devirt_stub_off + 2u)) != 0x0009u)) return false;
        return true;
    }

    inline void core::invalidate_code_range(u32 off, u32 len) {
        off &= 0xFF'FFFF;
        if (!len) return;
        u32 first_page = off >> 12, last_page = (off + len - 1) >> 12;
        if (last_page >= sh4_block_store::NPAGES) last_page = sh4_block_store::NPAGES - 1;
        bool has_blocks = false;
        for (u32 p = first_page; p <= last_page && !has_blocks; p++) if (block_store.l2[p]) has_blocks = true;
        if (!has_blocks) return;
        bool any = false;
        for (u32 p = first_page; p <= last_page; p++) {
            sh4_block_t **slots = block_store.l2[p];
            if (!slots) continue;
            for (u32 s = 0; s < sh4_block_store::PAGE_SLOTS; s++) {
                sh4_block_t *block = slots[s];
                if (!block) continue;
                bool overlaps = block->start_off < off + len && off < block->start_off + block->byte_span;
                if (block->valid && overlaps && block_hash(block->start_off, block->byte_span) != block->hash) {
                    block->valid = 0;
                    block->native = nullptr;
                    block->native_fi = nullptr;
                    block->jit_state = 0;
                    block->jit_hot = 0;
                    block->jit_va = 0;
                    block->devirt = 0;
                    unlink_in_edges(block);
                    block->native_gen++;
                    if (block->has_bakes) {
                        block->has_bakes = 0;
                        bake_note_flush();
                    }
                    any = true;
                } else if (block->valid && block->jit_state == 1 && block->rgn_n && region_overlaps(block, off, len)
                           && region_hash(block) != block->rgn_hash) {
                    block->native = nullptr;
                    block->native_fi = nullptr;
                    block->jit_state = 0;
                    block->jit_hot = 0;
                    block->jit_va = 0;
                    block->devirt = 0;
                    unlink_in_edges(block);
                    block->native_gen++;
                    any = true;
                }
            }
        }
        if (any && scheduler && !ici_break_sched)
            scheduler->only_add_abs(scheduler->current_time(), 0, this, &sch_ici_break, &ici_break_sched);
    }

    inline void core::dma_wrote_code(u32 off, u32 len) {
#if SH4_SMC_FLUSH_ONLY
        invalidate_code_range(off, len);
#else
        block_store.mark_dirty_range(off, len);
#endif
    }

    inline void core::note_fastmem_fault() {
        if (sh4_block_t *block = cur_block) {
            if (block->no_fastmem) return;
#if DC_HOSTMMU_DIAG
            dbg_hm_demotes++;
            dbg_hm_note_pc(cur_base_pc);
#endif
            if (block->rgn_n && (block->jit_state == 1 || block->no_region)) {
                if (block->no_region) return;
                block->no_region = 1;
            } else block->no_fastmem = 1;
            block->native = nullptr;
            block->native_fi = nullptr;
            block->jit_state = 0;
            block->jit_va = 0;
            unlink_in_edges(block);
            block->native_gen++;
        }
        if (scheduler && !ici_break_sched)
            scheduler->only_add_abs(scheduler->current_time(), 0, this, &sch_ici_break, &ici_break_sched);
    }

    [[gnu::cold]] inline void core::fastmem_mark_block() {
        cur_block->no_fastmem = 1;
#ifdef DC_DIAG_JIT
        static u64 marked = 0;
        if (((++marked) & 0x3FF) == 1) fprintf(stderr, "[fastmem] warmup-marked blocks=%llu\n", (unsigned long long)marked);
#endif
    }

    [[gnu::noinline]] inline sh4_block_t *core::link_slow(u32 off, u8 slice) {
        sh4_block_t *block = block_store.get(off);
        if (sh4_block_t *prev_block = cur_block) {
            if (prev_block->link_next != block) {
                prev_block->link_alt = prev_block->link_next;
                prev_block->link_next = block;
            }
            prev_block->link_epoch = tlb_epoch;
            prev_block->link_asid = static_cast<u8>(regs.PTEH.asid);
        }
        if (!block->valid || (block->sens && block->slice != slice)
#if SH4_SMC_FLUSH_ONLY
            || !verify_gen(block, off)
#else
            || block_smc_dirty(block, off)
#endif
           ) {
            build_block(block, off, slice);
            block->native = nullptr;
            block->native_fi = nullptr;
            block->jit_state = 0;
            block->jit_hot = 0;
            block->jit_va = 0;
            unlink_in_edges(block);
            block->native_gen++;
            if (block->has_bakes) {
                block->has_bakes = 0;
                bake_note_flush();
            }
        }
        cur_block = block;
        return block;
    }

    [[gnu::always_inline]] inline sh4_block_t *core::link_fast(u32 off, u8 slice) {
        if (sh4_block_t *prev_block = cur_block) {
            sh4_block_t *candidate = prev_block->link_next;
            if (candidate && candidate->start_off == off && candidate->valid && (!candidate->sens || candidate->slice == slice)
#if SH4_SMC_FLUSH_ONLY
                && candidate->verified_gen == ici_gen
#else
                && !block_store.stale(candidate)
#endif
               ) {
                cur_block = candidate;
                return candidate;
            }
            candidate = prev_block->link_alt;
            if (candidate && candidate->start_off == off && candidate->valid && (!candidate->sens || candidate->slice == slice)
#if SH4_SMC_FLUSH_ONLY
                && candidate->verified_gen == ici_gen
#else
                && !block_store.stale(candidate)
#endif
               ) {
                cur_block = candidate;
                return candidate;
            }
        }
        return link_slow(off, slice);
    }


} // namespace SH4
