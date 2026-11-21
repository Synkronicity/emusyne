static u64 jit_tramp_read(void *cpu, u32 addr, u32 sz) {
#ifdef DC_DIAG_JIT
    static_cast<core *>(cpu)->dbg_bus_r++;
    g_bus_hist_r.note(addr);
#endif
    return static_cast<core *>(cpu)->jit_bus_read(addr, static_cast<u8>(sz)); }

static void jit_tramp_write(void *cpu, u32 addr, u32 sz, u64 v) {
#ifdef DC_DIAG_JIT
    static_cast<core *>(cpu)->dbg_bus_w++;
    g_bus_hist_w.note(addr);
#endif
    static_cast<core *>(cpu)->jit_bus_write(addr, static_cast<u8>(sz), v); }

static void jit_tramp_dirty(void *cpu, u32 ram_off) { static_cast<core *>(cpu)->block_store.mark_dirty(ram_off); }
#ifdef DC_DIAG_JIT
u64 g_dbg_sqrt_f, g_dbg_sqrt_d;
#define TRAMP_CNT(c, k) (c)->dbg_tramp[core::k]++
#else
#define TRAMP_CNT(c, k) ((void)0)
#endif
static f32 jit_tramp_sqrt(f32 x) {
#ifdef DC_DIAG_JIT
    g_dbg_sqrt_f++;
#endif
    return sh4_sqrtf(x); }

static f64 jit_tramp_sqrt_d(f64 x) {
#ifdef DC_DIAG_JIT
    g_dbg_sqrt_d++;
#endif
    return sh4_sqrt(x); }

static void jit_tramp_frchg(void *cpu) {
    auto *c = static_cast<core *>(cpu);
    TRAMP_CNT(c, TRAMP_FRCHG);
    c->regs.FPSCR.FR ^= 1;
    c->regs.FPSCR_bankswitch();
}

static void jit_tramp_ldsfpscr(void *cpu, u32 val) {
    auto *c = static_cast<core *>(cpu);
    TRAMP_CNT(c, TRAMP_LDSFPSCR);
    c->regs.FPSCR_set(val);
    c->update_decode_slice();
}

static void jit_tramp_ldcsr(void *cpu, u32 val) {
    auto *c = static_cast<core *>(cpu);
    TRAMP_CNT(c, TRAMP_LDCSR);
    c->sr_write(val & 0x700083F3);
    c->irq_recheck();
}

static void jit_tramp_rte(void *cpu) {
    auto *c = static_cast<core *>(cpu);
    TRAMP_CNT(c, TRAMP_RTE);
    c->sr_write(c->regs.SSR);
    c->irq_recheck();
}

static void jit_tramp_ldtlb(void *cpu) {
    TRAMP_CNT(static_cast<core *>(cpu), TRAMP_LDTLB);
    static_cast<core *>(cpu)->jit_ldtlb();
}

static void jit_tramp_fschg(void *cpu) {
    auto *c = static_cast<core *>(cpu);
    TRAMP_CNT(c, TRAMP_FSCHG);
    c->regs.FPSCR.SZ ^= 1;
    c->update_decode_slice();
}

static void jit_tramp_ftrv(void *cpu, u32 n) { // FTRV, PR=0: FV[n] = XMTRX * FV[n].
    #pragma clang fp contract(off)
    auto *c = static_cast<core *>(cpu);
    f32 *fr = &c->regs.fb[0].FP32[n];
    const f32 *xf = c->regs.fb[1].FP32;
    f32 f0 = fr[1], f1 = fr[0], f2 = fr[3], f3 = fr[2];
    f32 r0 = xf[0] * f0 + xf[4] * f1 + xf[8] * f2 + xf[12] * f3;
    f32 r1 = xf[1] * f0 + xf[5] * f1 + xf[9] * f2 + xf[13] * f3;
    f32 r2 = xf[2] * f0 + xf[6] * f1 + xf[10] * f2 + xf[14] * f3;
    f32 r3 = xf[3] * f0 + xf[7] * f1 + xf[11] * f2 + xf[15] * f3;
    fr[0] = r0;
    fr[1] = r1;
    fr[2] = r2;
    fr[3] = r3;
}
#if DC_FLATCHK
u64 g_flat1k_soft = 0;
static struct flat1k_init_t { flat1k_init_t() { atexit([] {
    if (g_flat1k_soft)
        fprintf(stderr, "[flat-1kb] software-served 1KB accesses (resume-at-fault, no re-run): %llu\n",
                (unsigned long long)g_flat1k_soft); }); } } g_flat1k_init;
#endif
#if DC_SH4_PROF
static struct sh4prof_init_t {
    sh4prof_init_t() {
        g_sh4p_t0 = emu_rdtsc();
        atexit([] {
            unsigned long long s = emu_rdtsc() - g_sh4p_t0;
            if (!s) return;
            fprintf(stderr, "[sh4-prof] of wall: ICI-walk %.2f%% (%llu ICIs) SQ-flush %.2f%% (%llu flushes) TLB-refill %.2f%% (%llu walks)\n",
                    100.0*(f64)g_sh4p_ici/(f64)s, g_sh4p_ici_n, 100.0*(f64)g_sh4p_sq/(f64)s, g_sh4p_sq_n,
                    100.0*(f64)g_sh4p_refill/(f64)s, g_sh4p_refill_n);
        });
    }
} g_sh4prof_init;
#endif

static void jit_tramp_pref(void *cpu, u32 addr) {
#if DC_SH4_PROF
    sh4prof_scope sprof(&g_sh4p_sq);
    g_sh4p_sq_n++;
#endif
    core *c = static_cast<core *>(cpu);
    TRAMP_CNT(c, TRAMP_PREF);
#if DC_HOSTMMU_DIAG
    c->dbg_pref_calls++;
#endif
    if ((addr & 0xEC000000) != 0xE0000000) return;
    u32 sq = (addr >> 5) & 1;
#if DC_DIAG
    c->dbg_sq_flushes++;
#endif
#ifdef DC_DIAG_JIT
    { u32 d = c->regs.MMUCR.at ? (c->sq_remap[(addr >> 20) & 0x3F] | (addr & 0x000FFFE0))
                               : ((c->regs.QACR[sq] & 0x1C) << 24) | (addr & 0x03FFFFE0);
      g_pref_dest[(d >> 24) & 0xFF]++; }
#endif
    if (c->regs.MMUCR.at) {
        c->regs.MMUCR.urc++;
        if (c->regs.MMUCR.urb == c->regs.MMUCR.urc) c->regs.MMUCR.urc = 0;
        u32 naddr = c->sq_remap[(addr >> 20) & 0x3F] | (addr & 0x000FFFE0);
        if (c->sq_flush_phys_enable && c->sq_flush_phys && c->sq_flush_phys(c->mptr, naddr, c->SQ[sq])) return;
        for (u32 i = 0; i < 8; i++)
            c->jit_bus_write(naddr + (i << 2), 4, *reinterpret_cast<u32 *>(&c->SQ[sq][i << 2]));
    } else {
        u32 naddr = (addr & 0x03FFFFE0) | ((c->regs.QACR[sq] & 0x1C) << 24);
        if (c->sq_flush[sq])
            c->sq_flush[sq](c->mptr, naddr, c->SQ[sq]);
        else
            for (u32 i = 0; i < 8; i++)
                c->jit_bus_write(naddr + (i << 2), 4, *reinterpret_cast<u32 *>(&c->SQ[sq][i << 2]));
    }
}

#ifndef SH4_JIT_HOT
#define SH4_JIT_HOT 4
#endif

static void *jit_tramp_link(void *cpu) { return static_cast<core *>(cpu)->jit_link(); }

static u32 jit_tramp_xlate_rd(void *cpu, u32 va, u32 fault_pc, u32) {
    core *c = static_cast<core *>(cpu);
#ifdef DC_DIAG_JIT
    c->dbg_xl_r++;
#endif
    if (!c->xlate_data_needed(va)) {
        c->dxl_fill(c->dxl_r, va, va);
        return va;
    }
    u32 t = c->translate_slow<false, false>(va, fault_pc);
    if (t) c->dxl_fill(c->dxl_r, va, t);
    return t;
}

static u32 jit_tramp_xlate_wr(void *cpu, u32 va, u32 fault_pc, u32) {
    core *c = static_cast<core *>(cpu);
#ifdef DC_DIAG_JIT
    c->dbg_xl_w++;
#endif
    if (__builtin_expect((va & 0xFC00'0000u) == 0xE000'0000u, 0)) {
        if (!c->sq_fault_check(va, fault_pc)) return 0u;
        c->dxl_fill(c->dxl_w, va, va);
        return va;
    }
    if (!c->xlate_data_needed(va)) {
        c->dxl_fill(c->dxl_w, va, va);
        return va;
    }
    u32 t = c->translate_slow<true, false>(va, fault_pc);
    if (t) c->dxl_fill(c->dxl_w, va, t);
    return t;
}

static i64 core_off(core *c, const void *field) {
    return static_cast<const char *>(field) - reinterpret_cast<const char *>(c);
}

static sh4_mir_layout make_layout(core *c) {
    return sh4_mir_layout{
        core_off(c, &c->regs.R[0]), core_off(c, &c->regs.PC),
        core_off(c, &c->regs.SR.u), core_off(c, &c->regs.MACL),
        core_off(c, &c->regs.MACH), core_off(c, &c->ram_base),
        core_off(c, &c->regs.PR),
        core_off(c, &c->tmu.master_cycles),
        core_off(c, &c->regs.fb[0]), core_off(c, &c->regs.fb[1]), core_off(c, &c->regs.FPUL),
        core_off(c, &c->regs.GBR), core_off(c, &c->block_store.page_ver[0]),
        core_off(c, &c->scheduler),
        core_off(c, &c->SQ[0][0]),
        core_off(c, &c->regs.VBR), core_off(c, &c->regs.SSR), core_off(c, &c->regs.SPC),
        core_off(c, &c->regs.SGR), core_off(c, &c->regs.DBR), core_off(c, &c->regs.FPSCR.u),
        core_off(c, &c->regs.R_[0]),
        core_off(c, &c->fastmem_base),
        core_off(c, &c->mmu_win_base), core_off(c, &c->mmu_bail_target),
        core_off(c, &c->mmu_fault_pc),
        core_off(c, &c->interrupt_highest_priority),
        core_off(c, &c->regs.CCR.u), core_off(c, &c->OC[0]),
        core_off(c, &c->decoded_slice[0][0]), core_off(c, &c->clk_acc),
        core_off(c, &c->retired_instr),
        static_cast<i64>(offsetof(scheduler_t, next_event_tc)),
        core_off(c, &c->regs.PTEH.u), core_off(c, &c->tlb_epoch),
        core_off(c, &c->dxl_r[0]), core_off(c, &c->dxl_w[0])};
}

void wire_mir_trampolines(sh4_mir *jit) {
    jit->bus_read = &jit_tramp_read;
    jit->bus_write = &jit_tramp_write;
    jit->pref = &jit_tramp_pref;
#if SH4_SMC_FLUSH_ONLY
    jit->mark_dirty = nullptr;
#else
    jit->mark_dirty = &jit_tramp_dirty;
#endif
    jit->fsqrt_f = &jit_tramp_sqrt;
    jit->fsqrt_d = &jit_tramp_sqrt_d;
    jit->fsca_table = sin_table;
    jit->frchg = &jit_tramp_frchg;
    jit->ldsfpscr = &jit_tramp_ldsfpscr;
    jit->ftrv = &jit_tramp_ftrv;
    jit->ldcsr = &jit_tramp_ldcsr;
    jit->rte = &jit_tramp_rte;
    jit->ldtlb = &jit_tramp_ldtlb;
    jit->fschg = &jit_tramp_fschg;
    jit->link_resolve = &jit_tramp_link;
    jit->xlate_rd = &jit_tramp_xlate_rd;
    jit->xlate_wr = &jit_tramp_xlate_wr;
}

static void wire_mir_ctx(sh4_mir *jit, core *c) {
    wire_mir_trampolines(jit);
    jit->ram_ptr = c->ram_base;
    jit->bake_state = c->bake_state_fn;
    jit->hardlink = c->jit_hardlink;
    jit->hw_fastmem = c->hw_fastmem;
    jit->mmu_hostmem = c->mmu_hostmem;
    jit->timing = c->timing_model;
    jit->icount = c->jit_icount;
    jit->clk_inv_q16 = c->clk_inv_q16;
    jit->dxl_on = c->dxl_on;
}

void *core::ensure_jit() {
    sh4_mir *jit = static_cast<sh4_mir *>(jit_ctx);
    if (!jit) {
        jit = new sh4_mir();
        jit->init();
        wire_mir_ctx(jit, this);
        jit_ctx = jit;
    }
#if SH4_VAMAP
    if (!vamap_checked) {
        vamap_checked = true;
#if defined(_WIN32) || (defined(__linux__) && defined(__x86_64__))
        constexpr bool legs_default = true;
#else
        constexpr bool legs_default = false;
#endif
        const char *e = test_env("SH4_VAMAP");
        vamap_on = e ? atoi(e) != 0 : legs_default;
        if (vamap_on && !vamap) vamap = static_cast<vamap_slot *>(calloc(VAMAP_N, sizeof(vamap_slot)));
        if (vamap_on) fprintf(stderr, "[vamap] driver probe leg ON (%u slots, %zu MB)\n", VAMAP_N, (VAMAP_N * sizeof(vamap_slot)) >> 20);
        const char *d = test_env("SH4_DXL");
        dxl_on = d ? atoi(d) != 0 : legs_default;
        if (dxl_on) fprintf(stderr, "[dxl] inline data-translate probe ON\n");
    }
    jit->vamap_base = vamap;
    jit->vamap_mask = VAMAP_MASK;
    jit->vamap_on = vamap_on;
    jit->dxl_on = dxl_on;
#endif
    if (!jit_regions_checked) {
        jit_regions_checked = true;
#if defined(_WIN32) || (defined(__linux__) && defined(__x86_64__))
        constexpr u8 rgn_default = 1;
#else
        constexpr u8 rgn_default = 0;
#endif
        const char *rg = test_env("SH4_REGION");
        jit_regions = rg ? static_cast<u8>(atoi(rg)) : rgn_default;
        if (jit_regions) fprintf(stderr, "[region] multi-block region natives ON (%s)\n", jit_regions >= 2 ? "MMU code too" : "non-MMU code");
    }
    if (!jit_hot_checked) {
        jit_hot_checked = true;
        if (const char *h = test_env("SH4_JIT_HOT_N")) jit_hot_n = static_cast<u16>(atoi(h) < 1 ? 1 : atoi(h));
        if (jit_hot_n != SH4_JIT_HOT) fprintf(stderr, "[jit-hot] blocks compile at run %u (SH4_JIT_HOT_N)\n", jit_hot_n);
    }
    if (!codeprot_checked) {
        codeprot_checked = true;
        const char *cw = test_env("SH4_CODEPROT");
        codeprot_on = !cw || atoi(cw) != 0;
        if (codeprot_on) fprintf(stderr, "[codeprot] SMC write-protection ON (protected blocks skip the ICI walk)\n");
    }
    jit->hw_fastmem = hw_fastmem;
    jit->mmu_hostmem = mmu_hostmem;
    jit->ram_ptr = ram_base;
    jit->fm_base_v = fastmem_base;
    jit->bake_state = bake_state_fn;
    jit->hardlink = jit_hardlink;
    jit->timing = timing_model;
    jit->icount = jit_icount;
    jit->clk_inv_q16 = clk_inv_q16;
    for (void *w : async_ctxs) {
        auto *ww = static_cast<sh4_mir *>(w);
        ww->timing = timing_model;
        ww->icount = jit_icount;
        ww->clk_inv_q16 = clk_inv_q16;
    }
    sh4_rpin_base = jit_rpin_base;
    jit->regpin = static_cast<u8>(jit_regpin > 16u - jit_rpin_base ? 16u - jit_rpin_base : jit_regpin);
    if (!jit->driver_entry || jit->driver_regpin != jit->regpin || jit->driver_rpbase != jit_rpin_base
        || jit->driver_vamap != jit->vamap_on) {
        jit->driver_regpin = jit->regpin;
        jit->driver_rpbase = jit_rpin_base;
        jit->driver_vamap = jit->vamap_on;
        sh4_mir_layout L = make_layout(this);
        sh4_block_t bt;
        auto bt_off = [&bt](const void *field) -> i64 {
            return static_cast<const char *>(field) - reinterpret_cast<const char *>(&bt);
        };
        sh4_mir_dispatch D{
            core_off(this, &cur_block),
            core_off(this, &regs.FPSCR.u),
            core_off(this, &regs.SR.u),
            core_off(this, &block_store.page_ver[0]),
            bt_off(&bt.start_off), bt_off(&bt.byte_span),
            bt_off(&bt.ver[0]), bt_off(&bt.slice),
            bt_off(&bt.sens),
            bt_off(&bt.jit_state), bt_off(&bt.jit_va),
            bt_off(&bt.native_fi), bt_off(&bt.link_next),
            bt_off(&bt.link_alt),
            bt_off(&bt.has_fpu),
            bt_off(&bt.edge_block[0]), bt_off(&bt.edge_va[0]),
            core_off(this, &mmu_on),
            core_off(this, &jit_no_fastmem),
            core_off(this, &dbg_drv_fast),
            bt_off(&bt.valid), bt_off(&bt.verified_gen),
            bt_off(&bt.code_prot),
            core_off(this, &tlb_epoch), core_off(this, &regs.PTEH.u), core_off(this, &ici_gen),
#if SH4_VAMAP
            core_off(this, &dbg_vamap_hit)
#else
            0
#endif
        };
        jit->driver_entry = jit->build_driver(L, D);
#if SH4_EPI_SHARE
        jit->epi_native = jit->build_epi_handler(L, D);
#endif
    }
#if SH4_EPI_SHARE
    for (void *w : async_ctxs) static_cast<sh4_mir *>(w)->epi_native = jit->epi_native;
#endif
    if (jit_async && !async_jit.running()) {
        g_work_pool.start_default();
        i32 n = g_work_pool.size();
        if (n < 1) {
            jit_async = false;
            fprintf(stderr, "[jit-async] no spare cores for a compile worker -- async compile off (synchronous compile)\n");
        } else {
            async_ctxs.reserve(static_cast<size_t>(n));
            for (i32 i = 0; i < n; i++) {
                sh4_mir *w = new sh4_mir();
                w->init();
                wire_mir_ctx(w, this);
#if SH4_EPI_SHARE
                w->epi_native = jit->epi_native;
#endif
                async_ctxs.push_back(w);
            }
            n_async_workers = n;
            async_jit.start([this](const sh4_compile_job &j, i32 wid) { this->async_compile(j, wid); }, n);
            fprintf(stderr, "[jit-async] %d compile worker%s on shared pool (per-worker MIR context)\n", n, n == 1 ? "" : "s");
        }
    }
    return jit;
}


void core::async_compile(const sh4_compile_job &j, i32 wid) {
    sh4_mir *ejit = static_cast<sh4_mir *>(jit_ctx);
    sh4_mir *jit = static_cast<sh4_mir *>(async_ctxs[static_cast<size_t>(wid)]);
    jit->ram_ptr = ejit->ram_ptr;
    jit->bake_state = ejit->bake_state;
    jit->hardlink = ejit->hardlink;
    jit->hw_fastmem = ejit->hw_fastmem;
    jit->mmu_hostmem = ejit->mmu_hostmem;
#if SH4_EPI_SHARE
    jit->epi_native = ejit->epi_native;
#endif
    jit->fm_base_v = fastmem_base;
    sh4_block_t *bl = j.bl;
    sh4_mir_layout L = make_layout(this);
    jit->cur_no_fastmem = j.blk_no_fastmem;
    sh4_rpin_base = jit_rpin_base;
    jit->regpin = static_cast<u8>(jit_regpin > 16u - jit_rpin_base ? 16u - jit_rpin_base : jit_regpin);
#if DC_JIT_STATS
    auto ct0 = std::chrono::steady_clock::now();
#endif
    void *code = nullptr;
    u32 ops_hash = 2166136261u;
    bl->async_edge_kind = 0;
    bl->async_edge_va[0] = 0;
    bl->async_edge_va[1] = 0;
    bl->async_baked_mask = 0;
    bl->async_bake_want = 0;
    {
        u32 nj = j.byte_span >> 1;
        for (u32 i = 0; i < nj; i++) ops_hash = (ops_hash ^ *reinterpret_cast<u16 *>(ram_at(j.start_off + i * 2))) * 16777619u;
    }
    if (!code) {
        u32 nj = j.byte_span >> 1;
        u16 ops[SH4_CACHED_CAP + 2];
        for (u32 i = 0; i < nj; i++) ops[i] = *reinterpret_cast<u16 *>(ram_at(j.start_off + i * 2));
        sh4_mir_link lk;
        lk.start_pc = j.pc;
        lk.page_ver = &block_store.page_ver[j.start_off >> 12];
        lk.npages = 0;
        lk.edge_slot = &bl->edge_block[0];
        lk.blk_off = j.start_off;
        lk.lit_pg_mask = j.lit_pg_mask;
        lk.cur_block_off = static_cast<i64>(offsetof(core, cur_block));
        lk.native_fi_off = static_cast<i64>(offsetof(sh4_block_t, native_fi));
        lk.sens_off = static_cast<i64>(offsetof(sh4_block_t, sens));
        lk.slice_off = static_cast<i64>(offsetof(sh4_block_t, slice));
        for (u32 i = 0; i < 2; i++) {
            lk.bake_block[i] = j.bake_block[i];
            lk.bake_fi[i] = j.bake_fi[i];
            lk.bake_va[i] = j.bake_va[i];
            lk.bake_gen[i] = j.bake_gen[i];
        }
        lk.native_gen_off = static_cast<i64>(offsetof(sh4_block_t, native_gen));
        lk.bake_unguarded = j.bake_unguarded;
        lk.fd_omit = j.fd_omit;
        u16 rops[SH4_RGN_MAX - 1][SH4_CACHED_CAP + 2];
        sh4_mir_seg xs[SH4_RGN_MAX - 1];
        u32 nx = 0;
        if (j.rgn.n > 1) {
            u32 h = 2166136261u;
            for (u32 q = 1; q < j.rgn.n; q++) {
                const u32 cnt = j.rgn.span[q] >> 1;
                for (u32 i = 0; i < cnt; i++) {
                    rops[q - 1][i] = *reinterpret_cast<u16 *>(ram_at(j.rgn.off[q] + i * 2));
                    h = (h ^ rops[q - 1][i]) * 16777619u;
                }
                xs[q - 1] = {rops[q - 1], cnt, j.rgn.pc[q], j.rgn.off[q], j.rgn.blk[q]};
            }
            if (h == j.rgn.hash) nx = j.rgn.n - 1u;
        }
        const sh4_mir_link lk0 = lk;
        code = reinterpret_cast<void *>(jit->compile_block(ops, nj, L, j.pc + j.byte_span, j.slice, &lk, j.mmu_on, j.no_fastmem, xs, nx));
        if (!code && nx) {
            nx = 0;
            lk = lk0;
            code = reinterpret_cast<void *>(jit->compile_block(ops, nj, L, j.pc + j.byte_span, j.slice, &lk, j.mmu_on, j.no_fastmem));
        }
        bl->async_rgn_n = code ? static_cast<u8>(nx) : 0;
        for (u32 q = 0; q < nx; q++) bl->async_rgn_seg[q] = ((j.rgn.off[q + 1] & 0xFFFu) << 16) | j.rgn.span[q + 1];
        bl->async_rgn_hash = j.rgn.hash;
        bl->async_edge_kind = lk.out_edge_kind;
        bl->async_edge_va[0] = lk.out_edge_va[0];
        bl->async_edge_va[1] = lk.out_edge_va[1];
        bl->async_baked_mask = code ? lk.out_baked_mask : 0;
        bl->async_bake_want = j.bake_want;
    }
#if DC_JIT_STATS
    async_jit.note_compile_ns(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - ct0).count()));
#endif
    note_compile(code, jit->code_lo, jit->code_hi);
    bl->async_native = code;
    bl->async_native_fi = code ? jit->compiled_fi : nullptr;
    bl->async_pc = j.pc;
    bl->async_byte_span = j.byte_span;
    bl->async_hash = ops_hash;
    bl->async_slice = j.slice;
    bl->async_devirt = (code && jit->last_devirt) ? 1 : 0;
    bl->async_devirt_stub = (code && jit->last_devirt) ? jit->last_devirt_stub : 0;
    bl->async_fd_unguarded = (code && j.fd_omit) ? 1 : 0;
    bl->async_blk_nofast = j.blk_no_fastmem;
    std::atomic_ref<u8>(bl->async_state).store(code ? 2 : 3, std::memory_order_release);
}

void core::jit_full_flush() {
    const bool cap_hit = jit_flush_pending.load(std::memory_order_relaxed);
    if (jit_async) async_jit.drain();
    if (sh4_mir *jit = static_cast<sh4_mir *>(jit_ctx)) jit->reset();
    for (void *c : async_ctxs) static_cast<sh4_mir *>(c)->reset();
    for (u32 p = 0; p < sh4_block_store::NPAGES; p++) {
        sh4_block_t **tbl = block_store.l2[p];
        if (!tbl) continue;
        for (u32 s = 0; s < sh4_block_store::PAGE_SLOTS; s++) {
            sh4_block_t *bl = tbl[s];
            if (!bl) continue;
            bl->native = nullptr;
            bl->native_fi = nullptr;
            bl->jit_va = 0;
            bl->async_state = 0;
            bl->edge_block[0] = bl->edge_block[1] = nullptr;
            bl->in_edges.clear();
            bl->native_gen++;
            bl->bake_want = 0;
            bl->has_bakes = 0;
            if (bl->jit_state == 1) bl->jit_state = 0;
        }
    }
    cur_block = nullptr;
    jit_flush_pending.store(false, std::memory_order_relaxed);
    dbg_jit_flushes++;
    if (cap_hit)
        fprintf(stderr, "[jit-flush] #%llu: code arena CAP hit at %llu compiles -- FULL recompile (expect a stall + a warm-up dip)\n",
                static_cast<unsigned long long>(dbg_jit_flushes), static_cast<unsigned long long>(dbg_jit_compiles.load(std::memory_order_relaxed)));
}


void core::plan_region(sh4_block_t *bl, u32 pc, u8 slice, sh4_region_plan &rp) {
    rp = sh4_region_plan{};
    rp.pc[0] = pc;
    rp.off[0] = bl->start_off;
    rp.span[0] = static_cast<u16>(bl->byte_span);
    rp.blk[0] = bl;
    if (!jit_regions || (mmu_on && jit_regions < 2) || !jit_hardlink || jit_bakelink || jit_no_fastmem || bl->no_region || bl->no_fastmem) return;
    const u32 ofm = mmu_on ? ((jit_lit_fullpage && bl->lit_page_ofm) ? bl->lit_page_ofm : 0x3FFu) : 0xFFFu;
    const u32 page = bl->start_off & 0xFF'F000u;
    auto in_plan = [&](u32 va, u32 k) {
        for (u32 q = 0; q < k; q++) if (rp.pc[q] == va) return true;
        return false;
    };
    u32 n = 1, ops = bl->byte_span >> 1;
    auto slice_writer = [&](u32 q) {
        for (u32 k = 0; k < (rp.span[q] >> 1u); k++) if (sh4_slice_write(*reinterpret_cast<u16 *>(ram_at(rp.off[q] + k * 2)))) return true;
        return false;
    };
    for (u32 q = 0; q < n; q++) {
        u32 eva[2] = {0, 0};
        const u8 ek = slice_writer(q) ? 0 : detect_static_edges(rp.pc[q], rp.off[q], rp.span[q], eva);
        for (u32 i = 0; i < ek && n < SH4_RGN_MAX; i++) {
            const u32 t = eva[i];
            if (in_plan(t, n) || ((t ^ pc) & ~0xFFFu)) continue;
            u32 toff;
            if (mmu_on) {
                if ((t ^ pc) & ~ofm) continue;
                toff = ((bl->start_off & ~ofm) | (t & ofm)) & 0xFF'FFFFu;
            } else {
                const u32 pa = t & 0x1FFF'FFFFu;
                if (pa - 0x0C00'0000u >= 0x0200'0000u) continue;
                toff = pa & 0xFF'FFFFu;
            }
            if ((toff & 0xFF'F000u) != page) continue;
            sh4_block_t *tb = block_store.peek(toff);
            if (!tb || !tb->valid || tb->no_fastmem || !tb->byte_span) continue;
            if (((toff + tb->byte_span - 1) & 0xFF'F000u) != page || ops + (tb->byte_span >> 1) > SH4_CACHED_CAP) continue;
            if (block_hash(toff, tb->byte_span) != tb->hash) continue;
            bool ok = true;
            for (u32 k = 0; k < (tb->byte_span >> 1) && ok; k++) {
                const u16 o = *reinterpret_cast<u16 *>(ram_at(toff + k * 2));
                ok = sh4_mir::supported(o, slice) && (bl->sens || !slice_sens[o]);
            }
            if (!ok) continue;
            rp.pc[n] = t;
            rp.off[n] = toff;
            rp.span[n] = static_cast<u16>(tb->byte_span);
            rp.blk[n] = tb;
            n++;
            ops += tb->byte_span >> 1;
        }
    }
    for (; n > 1; n--) {
        u32 ext[2] = {0, 0}, ne = 0;
        bool over = false;
        for (u32 q = 0; q < n && !over; q++) {
            u32 eva[2] = {0, 0};
            const u8 ek = detect_static_edges(rp.pc[q], rp.off[q], rp.span[q], eva);
            const bool sw = slice_writer(q);
            for (u32 i = 0; i < ek && !over; i++) {
                if ((!sw && in_plan(eva[i], n)) || (ne > 0 && ext[0] == eva[i]) || (ne > 1 && ext[1] == eva[i])) continue;
                if (ne == 2) over = true;
                else ext[ne++] = eva[i];
            }
        }
        if (!over) break;
    }
    rp.n = static_cast<u8>(n);
    u32 h = 2166136261u;
    for (u32 q = 1; q < n; q++)
        for (u32 k = 0; k < (rp.span[q] >> 1u); k++) h = (h ^ *reinterpret_cast<u16 *>(ram_at(rp.off[q] + k * 2))) * 16777619u;
    rp.hash = h;
}

bool core::enqueue_compile(sh4_block_t *bl, u8 slice) {
    sh4_compile_job j{bl, regs.PC, bl->start_off, bl->byte_span, slice, mmu_on, jit_no_fastmem,
                       bl->no_fastmem != 0, 0};
    j.lit_pg_mask = (mmu_on && jit_lit_fullpage) ? bl->lit_page_ofm : 0;
    plan_region(bl, regs.PC, slice, j.rgn);
    j.fd_omit = j.rgn.n > 1 ? 0 : fd_guard_omit(bl, regs.PC);
    if (jit_bakelink) {
        sh4_bake_req q;
        bake_plan(bl, regs.PC, slice, q);
        for (u32 i = 0; i < 2; i++) {
            j.bake_block[i] = q.blk[i];
            j.bake_fi[i] = q.fi[i];
            j.bake_va[i] = q.va[i];
            j.bake_gen[i] = q.gen[i];
        }
        j.bake_want = q.want;
        j.bake_unguarded = (jit_bakelink == 3);
    }
    std::atomic_ref<u8> async_state(bl->async_state);
    u8 expected = 0;
    if (!async_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel,
                                             std::memory_order_acquire))
        return false;
    if (async_jit.try_enqueue(j)) {
#if DC_JIT_STATS
        st_enq++;
#endif
        return true;
    }
    async_state.store(0, std::memory_order_release);
    return false;
}

bool core::jit_ensure(sh4_block_t *bl, u8 slice) {
    if (bl->jit_state == 2) return false;
    sh4_mir *jit = static_cast<sh4_mir *>(ensure_jit());
    if (jit_async) {
        u8 as = std::atomic_ref<u8>(bl->async_state).load(std::memory_order_acquire);
        if (as == 2) {
            const bool rgn_ok = !bl->async_rgn_n || (!bl->no_region
                && region_hash(bl->start_off, bl->async_rgn_seg, bl->async_rgn_n) == bl->async_rgn_hash);
            if (rgn_ok && bl->valid && (bl->slice == bl->async_slice || !bl->sens) && bl->byte_span == bl->async_byte_span && bl->async_native
                && bl->hash == bl->async_hash
                && bl->no_fastmem == bl->async_blk_nofast) {
#if defined(__aarch64__)
                asm volatile("isb" ::: "memory");
#endif
                bl->native = bl->async_native;
                bl->native_fi = bl->async_native_fi;
                bl->jit_va = bl->async_pc;
                bl->native_va = bl->async_pc;
                bl->jit_state = 1;
                bl->edge_kind = bl->async_edge_kind;
                bl->edge_va[0] = bl->async_edge_va[0];
                bl->edge_va[1] = bl->async_edge_va[1];
                bl->edge_block[0] = bl->edge_block[1] = nullptr;
#if DC_JIT_STATS
                if (bl->async_edge_kind) dbg_hl_detect++;
#endif
                unlink_in_edges(bl);
                bl->native_gen++;
                bl->bake_want = bl->async_bake_want;
                bl->has_bakes = bl->async_baked_mask ? 1 : 0;
#if DC_JIT_STATS
                for (u32 i = 0; i < 2; i++) if (bl->async_baked_mask & (1u << i)) dbg_bake_baked++;
#endif
                bl->devirt = bl->async_devirt;
                bl->devirt_stub_off = bl->async_devirt_stub;
                bl->fd_unguarded = bl->async_fd_unguarded;
                bl->rgn_n = bl->async_rgn_n;
                memcpy(bl->rgn_seg, bl->async_rgn_seg, sizeof bl->rgn_seg);
                bl->rgn_hash = bl->async_rgn_hash;
                bl->code_prot = codeprot_try(bl) ? 1 : 0;
                if (!bl->code_prot) susp_register(bl);
            }
            std::atomic_ref<u8>(bl->async_state).store(0, std::memory_order_relaxed);
        } else if (as == 3) {
            if (bl->valid && (bl->slice == bl->async_slice || !bl->sens) && bl->byte_span == bl->async_byte_span) {
                bl->jit_state = 2;
                bl->jit_va = 0;
            }
            std::atomic_ref<u8>(bl->async_state).store(0, std::memory_order_relaxed);
        } else if (as == 1) {
#if DC_JIT_STATS
            st_ran_pending++;
#endif
            if (bl->jit_state != 1) return false;
        }
        if (bl->jit_state == 1 && __builtin_expect(bl->bake_rq, 0)
            && std::atomic_ref<u8>(bl->async_state).load(std::memory_order_relaxed) == 0) {
            bl->bake_rq = 0;
            enqueue_compile(bl, slice);
        }
    }
    if (bl->jit_state == 2) return false;
    if (bl->jit_state == 0) {
        if (++bl->jit_hot < jit_hot_n) return false;
#if DC_FLATCHK
        {
            g_flat_blk_total++;
            if (bl->flat_unsafe) g_flat_blk_unsafe++;
        }
#endif
        if (jit_async) {
            enqueue_compile(bl, slice);
            return false;
        }
        sh4_mir_layout L = make_layout(this);
        sh4_rpin_base = jit_rpin_base;
        jit->regpin = static_cast<u8>(jit_regpin > 16u - jit_rpin_base ? 16u - jit_rpin_base : jit_regpin);
        u32 nj = bl->byte_span >> 1;
        u16 ops[SH4_CACHED_CAP + 2];
        for (u32 i = 0; i < nj; i++)
            ops[i] = *reinterpret_cast<u16 *>(ram_at(bl->start_off + i * 2));
        sh4_mir_link lk;
        lk.start_pc = regs.PC;
        lk.page_ver = &block_store.page_ver[bl->start_off >> 12];
#if SH4_SMC_FLUSH_ONLY
        lk.npages = 0;
#else
        lk.npages = block_store.span_pages(bl);
        for (u32 i = 0; i < lk.npages && i < 3; i++) lk.ver[i] = bl->ver[i];
#endif
        lk.edge_slot = &bl->edge_block[0];
        lk.blk_off = bl->start_off;
        lk.lit_pg_mask = (mmu_on && jit_lit_fullpage) ? bl->lit_page_ofm : 0;
        lk.cur_block_off = static_cast<i64>(offsetof(core, cur_block));
        lk.native_fi_off = static_cast<i64>(offsetof(sh4_block_t, native_fi));
        lk.sens_off = static_cast<i64>(offsetof(sh4_block_t, sens));
        lk.slice_off = static_cast<i64>(offsetof(sh4_block_t, slice));
        lk.fd_omit = fd_guard_omit(bl, regs.PC);
        sh4_bake_req q;
        if (jit_bakelink) {
            bake_plan(bl, regs.PC, slice, q);
            for (u32 i = 0; i < 2; i++) {
                lk.bake_block[i] = q.blk[i];
                lk.bake_fi[i] = q.fi[i];
                lk.bake_va[i] = q.va[i];
                lk.bake_gen[i] = q.gen[i];
            }
            lk.native_gen_off = static_cast<i64>(offsetof(sh4_block_t, native_gen));
            lk.bake_unguarded = (jit_bakelink == 3);
        }
        auto jit_t0 = std::chrono::steady_clock::now();
        jit->cur_no_fastmem = bl->no_fastmem || jit_no_fastmem;
        bl->native = reinterpret_cast<void *>(jit->compile_block(ops, nj, L, regs.PC + bl->byte_span, slice, &lk, mmu_on, jit_no_fastmem));
        bl->edge_kind = lk.out_edge_kind;
        bl->edge_va[0] = lk.out_edge_va[0];
        bl->edge_va[1] = lk.out_edge_va[1];
        bl->edge_block[0] = bl->edge_block[1] = nullptr;
        unlink_in_edges(bl);
        bl->native_gen++;
        if (bl->native) {
            bl->bake_want = q.want;
            bl->has_bakes = lk.out_baked_mask ? 1 : 0;
#if DC_JIT_STATS
            for (u32 i = 0; i < 2; i++) if (lk.out_baked_mask & (1u << i)) dbg_bake_baked++;
#endif
        }
#if DC_JIT_STATS
        if (lk.out_edge_kind) dbg_hl_detect++;
#endif
        dbg_jit_compile_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - jit_t0).count());
        note_compile(bl->native, jit->code_lo, jit->code_hi);
        bl->native_fi = jit->compiled_fi;
        bl->jit_va = bl->native ? regs.PC : 0;
        bl->native_va = bl->jit_va;
        bl->jit_state = bl->native ? 1 : 2;
        bl->devirt = (bl->native && jit->last_devirt) ? 1 : 0;
        bl->devirt_stub_off = bl->devirt ? jit->last_devirt_stub : 0;
        bl->fd_unguarded = (bl->native && lk.fd_omit) ? 1 : 0;
        bl->rgn_n = 0;
        bl->code_prot = (bl->native && codeprot_try(bl)) ? 1 : 0;
        if (bl->native && !bl->code_prot) susp_register(bl);
#ifdef DC_DIAG_JIT
        {
            static u64 ok = 0, no = 0;
            (bl->native ? ok : no)++;
            if (((ok + no) & 0xFFF) == 1) fprintf(stderr, "[jit] compiled: jittable=%llu unjittable=%llu\n", (unsigned long long)ok, (unsigned long long)no);
        }
#endif
        if (!bl->native) return false;
    }
    if (bl->jit_va != regs.PC) {
        if (bl->jit_state == 1 && bl->jit_va) {
            dbg_mirror_va++;
#if DC_DIAG
            if (dbg_mirror_va <= 8) fprintf(stderr, "[mirror-va] off=%06x native_va=%08x entered_va=%08x\n",
                                            bl->start_off, bl->jit_va, regs.PC);
#endif
        }
        return false;
    }
    return true;
}

#if SH4_VAMAP
void core::vamap_fill(u32 va, u8 slice, sh4_block_t *bl) {
    vamap_slot &e = vamap[(va >> 1) & VAMAP_MASK];
    e.blk = bl;
    e.va = va;
    e.epoch = tlb_epoch;
    e.asid = static_cast<u16>(regs.PTEH.asid);
    e.slice = slice;
    e.sens = bl->sens;
}

void *core::jit_link() {
    if (!vamap_on) return jit_link_inner();
    u32 va0 = regs.PC;
    u8 sl0 = static_cast<u8>((regs.FPSCR.SZ << 1) | regs.FPSCR.PR);
    void *r = jit_link_inner();
    if (r && cur_block && cur_base_pc == va0) vamap_fill(va0, sl0, cur_block);
    return r;
}

void *core::jit_link_inner() {
#else
void *core::jit_link() {
#endif
#ifdef DC_DIAG_JIT
    dbg_link_calls++;
#endif
    if (!jit_enable) return nullptr;
    u32 va = regs.PC, pa;
    u8 slice = static_cast<u8>((regs.FPSCR.SZ << 1) | regs.FPSCR.PR);
    if (mmu_on && jit_xpage_link) {
        if (sh4_block_t *cb = cur_block) {
            sh4_block_t *s = cb->link_next;
            if (s && s->jit_va == va && cb->link_epoch == tlb_epoch && cb->link_asid == static_cast<u8>(regs.PTEH.asid)
                && s->jit_state == 1 && s->valid && (!s->sens || s->slice == slice)
                && !(s->has_fpu && regs.SR.FD)
#if !SH4_SMC_FLUSH_ONLY
                && !block_store.stale(s)
#endif
               ) {
                fill_edge(cb, s, va);
#ifdef DC_DIAG_JIT
                dbg_link_fast++;
#endif
                cur_block = s;
                cur_base_pc = va;
                return s->native_fi;
            }
        }
    }
    if (mmu_on) {
#if DC_LOCKSTEP_DIAG
        mmu_xlat_link++;
        if (tlb_diag && tlb_diag_disp) fprintf(tlb_diag, "D l %08x\n", va);
#endif
        u32 t = translate_slow<false, true>(va, va);
        if (!t) {
#ifdef DC_DIAG_JIT
            dbg_link_mmu++;
#endif
            return nullptr;
        }
        pa = t & 0x1FFF'FFFFu;
    }
    else pa = va & 0x1FFF'FFFFu;
    if (static_cast<u32>(pa - 0x0C00'0000u) >= 0x0200'0000u) {
#ifdef DC_DIAG_JIT
        dbg_link_nonram++;
#endif
        return nullptr;
    }
    u32 off = pa & 0x00FF'FFFFu;
    if (sh4_block_t *cb = cur_block) {
        sh4_block_t *s = cb->link_next;
        if (s && s->start_off == off && (!s->sens || s->slice == slice) && s->jit_state == 1 && s->jit_va == va && s->valid
            && !(s->has_fpu && regs.SR.FD)
#if !SH4_SMC_FLUSH_ONLY
            && !block_store.stale(s)
#endif
           ) {
            fill_edge(cb, s, va);
#ifdef DC_DIAG_JIT
            dbg_link_fast++;
#endif
            cur_block = s;
            cur_base_pc = va;
            return s->native_fi;
        }
        s = cb->link_alt;
        if (s && s->start_off == off && (!s->sens || s->slice == slice) && s->jit_state == 1 && s->jit_va == va && s->valid
            && !(s->has_fpu && regs.SR.FD)
#if !SH4_SMC_FLUSH_ONLY
            && !block_store.stale(s)
#endif
           ) {
            fill_edge(cb, s, va);
#ifdef DC_DIAG_JIT
            dbg_link_fast++;
#endif
            cur_block = s;
            cur_base_pc = va;
            return s->native_fi;
        }
    }
    return jit_link_slow(off, va, slice);
}

[[gnu::noinline]] void *core::jit_link_slow(u32 off, u32 va, u8 slice) {
    sh4_block_t *bl = block_store.get(off);
    if (sh4_block_t *cb = cur_block) {
        if (cb->link_next != bl) {
            cb->link_alt = cb->link_next;
            cb->link_next = bl;
        }
        cb->link_epoch = tlb_epoch;
        cb->link_asid = static_cast<u8>(regs.PTEH.asid);
    }
    if (!bl->valid || (bl->sens && bl->slice != slice)
#if SH4_SMC_FLUSH_ONLY
        || !verify_gen(bl, off)
#else
        || block_smc_dirty(bl, off)
#endif
       ) {
        build_block(bl, off, slice);
        bl->native = nullptr;
        bl->native_fi = nullptr;
        bl->jit_state = 0;
        bl->jit_hot = 0;
        bl->jit_va = 0;
        unlink_in_edges(bl);
        bl->native_gen++;
        if (bl->has_bakes) {
            bl->has_bakes = 0;
            bake_note_flush();
        }
    }
    if (__builtin_expect(bl->has_fpu && regs.SR.FD, 0)) {
#ifdef DC_DIAG_JIT
        dbg_link_fd++;
#endif
        return nullptr; }
    if (!jit_ensure(bl, slice)) {
#ifdef DC_DIAG_JIT
        dbg_link_notready++;
#endif
        return nullptr; }
    if (sh4_block_t *cb = cur_block) fill_edge(cb, bl, va);
    cur_block = bl;
    cur_base_pc = va;
    return bl->native_fi;
}

void core::sch_ici_break(void *, u64, u64, u32) {}

bool core::try_run_native(sh4_block_t *bl, u8 slice) {
    if (__builtin_expect(bl->has_fpu && regs.SR.FD, 0)) return false;
    if (!jit_ensure(bl, slice)) return false;
#if SH4_RPIN_AUDIT
    g_rpin_audit[3]++;
#endif
    cur_block = bl;
    cur_base_pc = regs.PC;
#if DC_PC_HEARTBEAT
    {
        static u64 e = 0;
        if (((++e) & 0x1FFFF) == 0) fprintf(stderr, "[pc-hb] PC=%08x SR=%08x block_off=%06x\n", regs.PC, regs.SR.u, bl->start_off);
    }
#endif
#ifdef DC_DIAG_JIT
    {
        static u64 e = 0;
        if (((++e) & 0x3FFFFF) == 1) {
            u64 tot = *tmu.master_cycles ? *tmu.master_cycles : 1;
            fprintf(stderr, "[jit-prof] ins=%lluM cached=%.2f%% | native-bursts=%lluK (null: nonram=%lluK notready=%lluK mmu=%lluK) | C/Mins: bus_r=%.0f bus_w=%.0f xl=%.0f\n",
            (unsigned long long)(tot / 1000000), 100.0 * dbg_cached_ins / tot, (unsigned long long)(dbg_native_dispatch / 1000),
            (unsigned long long)(dbg_link_nonram / 1000), (unsigned long long)(dbg_link_notready / 1000), (unsigned long long)(dbg_link_mmu / 1000),
            1e6 * dbg_bus_r / tot, 1e6 * dbg_bus_w / tot, 1e6 * (dbg_xl_r + dbg_xl_w) / tot);
        }
    }
#endif
    in_native = true;
    sh4_jit_enter(reinterpret_cast<mir_block_fn>(static_cast<sh4_mir *>(jit_ctx)->driver_entry), this, bl->native_fi);
    in_native = false;
    return true;
}
