#pragma once
#include "../sh4.h"

namespace SH4 {

    inline u32 core::block_hash(u32 off, u32 byte_span) const {
        u32 h = 2166136261u, cnt = byte_span >> 1;
        const u16 *p = reinterpret_cast<const u16 *>(ram_base + (off & 0x00FF'FFFF));
        for (u32 i = 0; i < cnt; i++) h = (h ^ p[i]) * 16777619u;
        return h;
    }

    inline u32 core::region_hash(u32 start_off, const u32 *seg, u32 nseg) const {
        u32 h = 2166136261u;
        const u32 page = start_off & 0xFF'F000u;
        for (u32 q = 0; q < nseg; q++) {
            const u16 *p = reinterpret_cast<const u16 *>(ram_base + page + (seg[q] >> 16));
            for (u32 i = 0, cnt = (seg[q] & 0xFFFFu) >> 1; i < cnt; i++) h = (h ^ p[i]) * 16777619u;
        }
        return h;
    }

    inline u32 core::region_hash(const sh4_block_t *bl) const { return region_hash(bl->start_off, bl->rgn_seg, bl->rgn_n); }

    inline bool core::region_overlaps(const sh4_block_t *bl, u32 off, u32 len) const {
        const u32 page = bl->start_off & 0xFF'F000u;
        for (u32 q = 0; q < bl->rgn_n; q++) {
            const u32 s = page + (bl->rgn_seg[q] >> 16), e = s + (bl->rgn_seg[q] & 0xFFFFu);
            if (s < off + len && off < e) return true;
        }
        return false;
    }

    inline bool core::block_smc_dirty(sh4_block_t *bl, u32 off) {
        if (!block_store.stale(bl)) return false;
        if (block_hash(off, bl->byte_span) == bl->hash) {
            block_store.snapshot(bl);
            dbg_selfcheck++;
            return false;
        }
        return true;
    }

    inline void core::timed_drain() {
        if (!jit_async) return;
#if DC_SUBSYS_TIMING
        auto t0 = std::chrono::steady_clock::now();
#endif
        async_jit.drain();
#if DC_SUBSYS_TIMING
        dbg_drain_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
        dbg_drain_calls++;
#endif
    }

    [[gnu::always_inline]] inline void core::unlink_in_edges(sh4_block_t *b) {
        if (b->in_edges.empty()) return;
        for (void **slot : b->in_edges) *slot = nullptr;
        b->in_edges.clear();
    }

    [[gnu::cold]] inline void core::bake_note_flush() { if (jit_bakelink == 3 && !mmu_on) jit_flush_pending.store(true, std::memory_order_relaxed); }

    [[gnu::cold]] inline void core::bake_requeue(sh4_block_t *cb) {
        cb->bake_want = 0;
        if (cb->bake_requeues >= SH4_BAKE_CAP) return;
        cb->bake_requeues++;
#if DC_JIT_STATS
        dbg_bake_requeue++;
#endif
        if (cb->jit_state != 1) return;
        if (jit_async) {
            cb->bake_rq = 1;
            return;
        }
        cb->native = nullptr;
        cb->native_fi = nullptr;
        cb->jit_state = 0;
        cb->jit_va = 0;
        cb->jit_hot = static_cast<u16>(jit_hot_n - 1);
        cb->native_gen++;
        unlink_in_edges(cb);
        if (cb->has_bakes) {
            cb->has_bakes = 0;
            bake_note_flush();
        }
    }

    [[gnu::cold]] inline void core::unlink_all_edges() {
        for (u32 p = 0; p < sh4_block_store::NPAGES; p++) {
            sh4_block_t **tbl = block_store.l2[p];
            if (!tbl) continue;
            for (u32 s = 0; s < sh4_block_store::PAGE_SLOTS; s++) {
                sh4_block_t *bl = tbl[s];
                if (!bl) continue;
                bl->edge_block[0] = bl->edge_block[1] = nullptr;
                bl->in_edges.clear();
                bl->native_gen++;
            }
        }
    }

    [[gnu::always_inline]] inline void core::fill_edge(sh4_block_t *cb, sh4_block_t *s, u32 va) {
        if (!cb->edge_kind) return;
        i32 i = (cb->edge_va[0] == va) ? 0 : (cb->edge_kind == 2 && cb->edge_va[1] == va) ? 1 : -1;
        if (i < 0) return;
        if (__builtin_expect(s->has_fpu && cb->fd_unguarded, 0)) return;
        if (__builtin_expect(cb->bake_want & (1u << i), 0)) {
            bake_requeue(cb);
            return;
        }
        if (cb->edge_block[i] == s) return;
        cb->edge_block[i] = s;
        s->in_edges.push_back(&cb->edge_block[i]);
#if DC_JIT_STATS
        dbg_hl_fill++;
#endif
    }

    [[gnu::always_inline]] inline void core::bake_prof_record(sh4_block_t *bl, u32 xva) {
        if (bl->prof_cnt[0] && bl->prof_va[0] == xva) { if (bl->prof_cnt[0] < 255) bl->prof_cnt[0]++; }
        else if (bl->prof_cnt[1] && bl->prof_va[1] == xva) { if (bl->prof_cnt[1] < 255) bl->prof_cnt[1]++; }
        else if (!bl->prof_cnt[0]) {
            bl->prof_va[0] = xva;
            bl->prof_cnt[0] = 1;
        } else if (!bl->prof_cnt[1]) {
            bl->prof_va[1] = xva;
            bl->prof_cnt[1] = 1;
        }
    }

    inline u8 core::detect_static_edges(u32 pc, u32 start_off, u32 byte_span, u32 va_out[2]) {
        u32 n = byte_span >> 1;
        if (n >= 2) {
            u16 br = *reinterpret_cast<u16 *>(ram_at((start_off + (n - 2) * 2) & 0xFF'FFFFu));
            u32 bpc = pc + (n - 2) * 2;
            if ((br & 0xF000) == 0xA000 || (br & 0xF000) == 0xB000) { // BRA / BSR
                va_out[0] = bpc + 4 + static_cast<u32>(sign_extend<12>(br & 0xFFF)) * 2;
                return 1;
            }
            if ((br & 0xFF00) == 0x8D00 || (br & 0xFF00) == 0x8F00) { // BT/S / BF/S
                va_out[0] = bpc + 4 + static_cast<u32>(sign_extend<8>(br & 0xFF)) * 2;
                va_out[1] = bpc + 4;
                return 2;
            }
        }
        if (n >= 1) {
            u16 br = *reinterpret_cast<u16 *>(ram_at((start_off + (n - 1) * 2) & 0xFF'FFFFu));
            u32 bpc = pc + (n - 1) * 2;
            if ((br & 0xFF00) == 0x8900 || (br & 0xFF00) == 0x8B00) { // BT / BF
                va_out[0] = bpc + 4 + static_cast<u32>(sign_extend<8>(br & 0xFF)) * 2;
                va_out[1] = bpc + 2;
                return 2;
            }
        }
        return 0;
    }

    inline sh4_block_t *core::resolve_bake_target(u32 va, u8 slice, u32 src_pc, u32 src_off, u32 ofm) {
        u32 off;
        if (!mmu_on) {
            u32 pa = va & 0x1FFF'FFFFu;
            if (pa - 0x0C00'0000u >= 0x0200'0000u) return nullptr;
            off = pa & 0xFF'FFFFu;
        } else {
            if ((va & ~ofm) != (src_pc & ~ofm)) return nullptr;
            off = ((src_off & ~ofm) | (va & ofm)) & 0xFF'FFFFu;
        }
        sh4_block_t *t = block_store.get(off);
        if (!t->valid || t->jit_state != 1 || !t->native_fi || t->jit_va != va) return nullptr;
        if (t->sens) return nullptr;
        if (t->has_fpu && regs.SR.FD) return nullptr; // Instruction-precise FPU-disable exceptions.
#if SH4_SMC_FLUSH_ONLY
        if (!verify_gen(t, t->start_off)) return nullptr;
#else
        if (block_store.stale(t)) return nullptr;
#endif
        return t;
    }

    inline u8 core::fd_guard_omit(sh4_block_t *bl, u32 pc) {
        if (!mmu_on || !jit_hardlink) return 0;
        u32 ofm = (jit_lit_fullpage && bl->lit_page_ofm) ? bl->lit_page_ofm : 0x3FFu;
        u32 eva[2] = {0, 0};
        u8 ek = detect_static_edges(pc, bl->start_off, bl->byte_span, eva);
        if (!ek) return 0;
        for (u32 i = 0; i < ek; i++) {
            if ((eva[i] & ~ofm) != (pc & ~ofm)) return 0;
            u32 off = ((bl->start_off & ~ofm) | (eva[i] & ofm)) & 0xFF'FFFFu;
            sh4_block_t *t = block_store.get(off);
            if (!t->valid || t->has_fpu) return 0;
        }
#if DC_FD_COUNT
        dbg_fdg_omit++;
#endif
        return 1;
    }

    inline void core::bake_plan(sh4_block_t *bl, u32 pc, u8 slice, sh4_bake_req &q) {
        if (!jit_bakelink || !jit_hardlink || bl->bake_requeues >= SH4_BAKE_CAP) return;
        // MMU: 1K WinCE minimum, a subset of any larger page.
        u32 ofm = (mmu_on && jit_lit_fullpage && bl->lit_page_ofm) ? bl->lit_page_ofm : 0x3FFu;
        u32 eva[2] = {0, 0};
        u8 ek = detect_static_edges(pc, bl->start_off, bl->byte_span, eva);
        if (!ek) return;
        for (u32 i = 0; i < ek; i++) if (eva[i] == pc) return;
        for (u32 i = 0; i < ek; i++) {
            if (jit_bakelink >= 2) {
                u32 tot = static_cast<u32>(bl->prof_cnt[0]) + bl->prof_cnt[1];
                if (tot < 2) {
                    if (!mmu_on) q.want |= 1u << i;
                    continue;
                }
                bool warm = false;
                for (u32 j = 0; j < 2; j++)
                    if (bl->prof_va[j] == eva[i] && bl->prof_cnt[j] >= 2 && bl->prof_cnt[j] * 4u >= tot * 3u) warm = true;
                if (!warm) continue;
            }
            if (sh4_block_t *t = resolve_bake_target(eva[i], slice, pc, bl->start_off, ofm)) {
                q.blk[i] = t;
                q.fi[i] = t->native_fi;
                q.va[i] = eva[i];
                q.gen[i] = t->native_gen;
            } else if (!mmu_on) q.want |= 1u << i;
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
        size_t w = 0;
        for (size_t r = 0; r < susp_list.size(); r++) {
            sh4_block_t *bl = susp_list[r];
            if (bl->jit_state == 1 && !bl->code_prot) {
                bl->jit_va = 0;
                // WinCE recycles slot-0 user pages constantly.
                unlink_in_edges(bl);
                bl->native_gen++;
                susp_list[w++] = bl;
            }
            else bl->on_susp = 0;
        }
        susp_list.resize(w);
        if (scheduler && !ici_break_sched)
            scheduler->only_add_abs(scheduler->current_time(), 0, this, &sch_ici_break, &ici_break_sched);
    }

    [[gnu::always_inline]] inline bool core::verify_gen(sh4_block_t *bl, u32 off) {
        if (bl->code_prot) {
            bl->verified_gen = ici_gen;
            return true;
        }
        if (bl->verified_gen == ici_gen) return true;
        if (block_hash(off, bl->byte_span) != bl->hash) {
            dbg_vfail = 1;
            return false;
        }
        if (bl->jit_state == 1 && bl->rgn_n && region_hash(bl) != bl->rgn_hash) {
            dbg_vfail = 3;
            return false;
        }
        if (bl->jit_state == 1 && bl->devirt) {
            if (*reinterpret_cast<const u16 *>(ram_at(bl->devirt_stub_off)) != 0x000Bu ||
                *reinterpret_cast<const u16 *>(ram_at(bl->devirt_stub_off + 2u)) != 0x0009u) {
                dbg_vfail = 2;
                return false;
            }
        }
        bl->verified_gen = ici_gen;
        if (bl->jit_state == 1 && !bl->jit_va) bl->jit_va = bl->native_va;
        return true;
    }

    inline bool core::codeprot_try(sh4_block_t *bl) {
        if (!codeprot_on || !codeprot_protect_cb) return false;
        if (!codeprot_protect_cb(bl->start_off, bl->byte_span)) return false;
        if (bl->devirt && !codeprot_protect_cb(bl->devirt_stub_off, 4)) return false;
        for (u32 q = 0; q < bl->rgn_n; q++)
            if (!codeprot_protect_cb((bl->start_off & 0xFF'F000u) + (bl->rgn_seg[q] >> 16), bl->rgn_seg[q] & 0xFFFFu)) return false;
        if (block_hash(bl->start_off, bl->byte_span) != bl->hash) return false;
        if (bl->rgn_n && region_hash(bl) != bl->rgn_hash) return false;
        if (bl->devirt && (*reinterpret_cast<const u16 *>(ram_at(bl->devirt_stub_off)) != 0x000Bu ||
                           *reinterpret_cast<const u16 *>(ram_at(bl->devirt_stub_off + 2u)) != 0x0009u)) return false;
        return true;
    }

    inline void core::invalidate_code_range(u32 off, u32 len) {
        off &= 0xFF'FFFF;
        if (!len) return;
        u32 p0 = off >> 12, p1 = (off + len - 1) >> 12;
        if (p1 >= sh4_block_store::NPAGES) p1 = sh4_block_store::NPAGES - 1;
        bool has_blocks = false;
        for (u32 p = p0; p <= p1 && !has_blocks; p++) if (block_store.l2[p]) has_blocks = true;
        if (!has_blocks) return;
        bool any = false;
        for (u32 p = p0; p <= p1; p++) {
            sh4_block_t **tbl = block_store.l2[p];
            if (!tbl) continue;
            for (u32 s = 0; s < sh4_block_store::PAGE_SLOTS; s++) {
                sh4_block_t *bl = tbl[s];
                if (!bl) continue;
                bool ov = bl->start_off < off + len && off < bl->start_off + bl->byte_span;
                if (bl->valid && ov && block_hash(bl->start_off, bl->byte_span) != bl->hash) {
                    bl->valid = 0;
                    bl->native = nullptr;
                    bl->native_fi = nullptr;
                    bl->jit_state = 0;
                    bl->jit_hot = 0;
                    bl->jit_va = 0;
                    bl->devirt = 0;
                    unlink_in_edges(bl);
                    bl->native_gen++;
                    if (bl->has_bakes) {
                        bl->has_bakes = 0;
                        bake_note_flush();
                    }
                    any = true;
                } else if (bl->valid && bl->jit_state == 1 && bl->rgn_n && region_overlaps(bl, off, len)
                           && region_hash(bl) != bl->rgn_hash) {
                    bl->native = nullptr;
                    bl->native_fi = nullptr;
                    bl->jit_state = 0;
                    bl->jit_hot = 0;
                    bl->jit_va = 0;
                    bl->devirt = 0;
                    unlink_in_edges(bl);
                    bl->native_gen++;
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
        if (sh4_block_t *bl = cur_block) {
            if (bl->no_fastmem) return;
#if DC_HOSTMMU_DIAG
            dbg_hm_demotes++;
            dbg_hm_note_pc(cur_base_pc);
#endif
            if (bl->rgn_n && (bl->jit_state == 1 || bl->no_region)) {
                if (bl->no_region) return;
                bl->no_region = 1;
            } else bl->no_fastmem = 1;
            bl->native = nullptr;
            bl->native_fi = nullptr;
            bl->jit_state = 0;
            bl->jit_va = 0;
            unlink_in_edges(bl);
            bl->native_gen++;
        }
        if (scheduler && !ici_break_sched)
            scheduler->only_add_abs(scheduler->current_time(), 0, this, &sch_ici_break, &ici_break_sched);
    }

    [[gnu::cold]] inline void core::fastmem_mark_block() {
        cur_block->no_fastmem = 1;
#ifdef DC_DIAG_JIT
        static u64 mk = 0;
        if (((++mk) & 0x3FF) == 1) fprintf(stderr, "[fastmem] warmup-marked blocks=%llu\n", (unsigned long long)mk);
#endif
    }

    [[gnu::noinline]] inline sh4_block_t *core::link_slow(u32 off, u8 slice) {
        sh4_block_t *s = block_store.get(off);
        if (sh4_block_t *cb = cur_block) {
            if (cb->link_next != s) {
                cb->link_alt = cb->link_next;
                cb->link_next = s;
            }
            cb->link_epoch = tlb_epoch;
            cb->link_asid = static_cast<u8>(regs.PTEH.asid);
        }
        if (!s->valid || (s->sens && s->slice != slice)
#if SH4_SMC_FLUSH_ONLY
            || !verify_gen(s, off)
#else
            || block_smc_dirty(s, off)
#endif
           ) {
            build_block(s, off, slice);
            s->native = nullptr;
            s->native_fi = nullptr;
            s->jit_state = 0;
            s->jit_hot = 0;
            s->jit_va = 0;
            unlink_in_edges(s);
            s->native_gen++;
            if (s->has_bakes) {
                s->has_bakes = 0;
                bake_note_flush();
            }
        }
        cur_block = s;
        return s;
    }

    [[gnu::always_inline]] inline sh4_block_t *core::link_fast(u32 off, u8 slice) {
        if (sh4_block_t *cb = cur_block) {
            sh4_block_t *s = cb->link_next;
            if (s && s->start_off == off && s->valid && (!s->sens || s->slice == slice)
#if SH4_SMC_FLUSH_ONLY
                && s->verified_gen == ici_gen
#else
                && !block_store.stale(s)
#endif
               ) {
                cur_block = s;
                return s;
            }
            s = cb->link_alt;
            if (s && s->start_off == off && s->valid && (!s->sens || s->slice == slice)
#if SH4_SMC_FLUSH_ONLY
                && s->verified_gen == ici_gen
#else
                && !block_store.stale(s)
#endif
               ) {
                cur_block = s;
                return s;
            }
        }
        return link_slow(off, slice);
    }


} // namespace SH4
