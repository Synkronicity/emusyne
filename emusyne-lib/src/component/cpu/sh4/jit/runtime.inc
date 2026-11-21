static u64 jit_tramp_read(void *cpu, u32 addr, u32 size) {
#ifdef DC_DIAG_JIT
    static_cast<core *>(cpu)->dbg_bus_r++;
    g_bus_hist_r.note(addr);
#endif
    return static_cast<core *>(cpu)->jit_bus_read(addr, static_cast<u8>(size)); }

static void jit_tramp_write(void *cpu, u32 addr, u32 size, u64 val) {
#ifdef DC_DIAG_JIT
    static_cast<core *>(cpu)->dbg_bus_w++;
    g_bus_hist_w.note(addr);
#endif
    static_cast<core *>(cpu)->jit_bus_write(addr, static_cast<u8>(size), val); }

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
    auto *cpu_core = static_cast<core *>(cpu);
    TRAMP_CNT(cpu_core, TRAMP_FRCHG);
    cpu_core->regs.FPSCR.FR ^= 1;
    cpu_core->regs.FPSCR_bankswitch();
}

static void jit_tramp_ldsfpscr(void *cpu, u32 val) {
    auto *cpu_core = static_cast<core *>(cpu);
    TRAMP_CNT(cpu_core, TRAMP_LDSFPSCR);
    cpu_core->regs.FPSCR_set(val);
    cpu_core->update_decode_slice();
}

static void jit_tramp_ldcsr(void *cpu, u32 val) {
    auto *cpu_core = static_cast<core *>(cpu);
    TRAMP_CNT(cpu_core, TRAMP_LDCSR);
    cpu_core->sr_write(val & 0x700083F3);
    cpu_core->irq_recheck();
}

static void jit_tramp_rte(void *cpu) {
    auto *cpu_core = static_cast<core *>(cpu);
    TRAMP_CNT(cpu_core, TRAMP_RTE);
    cpu_core->sr_write(cpu_core->regs.SSR);
    cpu_core->irq_recheck();
}

static void jit_tramp_ldtlb(void *cpu) {
    TRAMP_CNT(static_cast<core *>(cpu), TRAMP_LDTLB);
    static_cast<core *>(cpu)->jit_ldtlb();
}

static void jit_tramp_fschg(void *cpu) {
    auto *cpu_core = static_cast<core *>(cpu);
    TRAMP_CNT(cpu_core, TRAMP_FSCHG);
    cpu_core->regs.FPSCR.SZ ^= 1;
    cpu_core->update_decode_slice();
}

static void jit_tramp_ftrv(void *cpu, u32 n) { // FTRV, PR=0: FV[n] = XMTRX * FV[n].
    #pragma clang fp contract(off)
    auto *cpu_core = static_cast<core *>(cpu);
    f32 *vec = &cpu_core->regs.fb[0].FP32[n];
    const f32 *xmtrx = cpu_core->regs.fb[1].FP32;
    f32 in0 = vec[1], in1 = vec[0], in2 = vec[3], in3 = vec[2];
    f32 out0 = xmtrx[0] * in0 + xmtrx[4] * in1 + xmtrx[8] * in2 + xmtrx[12] * in3;
    f32 out1 = xmtrx[1] * in0 + xmtrx[5] * in1 + xmtrx[9] * in2 + xmtrx[13] * in3;
    f32 out2 = xmtrx[2] * in0 + xmtrx[6] * in1 + xmtrx[10] * in2 + xmtrx[14] * in3;
    f32 out3 = xmtrx[3] * in0 + xmtrx[7] * in1 + xmtrx[11] * in2 + xmtrx[15] * in3;
    vec[0] = out0;
    vec[1] = out1;
    vec[2] = out2;
    vec[3] = out3;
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
            unsigned long long wall_ticks = emu_rdtsc() - g_sh4p_t0;
            if (!wall_ticks) return;
            fprintf(stderr, "[sh4-prof] of wall: ICI-walk %.2f%% (%llu ICIs) SQ-flush %.2f%% (%llu flushes) TLB-refill %.2f%% (%llu walks)\n",
                    100.0 * (f64)g_sh4p_ici / (f64)wall_ticks, g_sh4p_ici_n, 100.0 * (f64)g_sh4p_sq / (f64)wall_ticks, g_sh4p_sq_n,
                    100.0 * (f64)g_sh4p_refill / (f64)wall_ticks, g_sh4p_refill_n);
        });
    }
} g_sh4prof_init;
#endif

static void jit_tramp_pref(void *cpu, u32 addr) {
#if DC_SH4_PROF
    sh4prof_scope sprof(&g_sh4p_sq);
    g_sh4p_sq_n++;
#endif
    core *cpu_core = static_cast<core *>(cpu);
    TRAMP_CNT(cpu_core, TRAMP_PREF);
#if DC_HOSTMMU_DIAG
    cpu_core->dbg_pref_calls++;
#endif
    if ((addr & 0xEC000000) != 0xE0000000) return;
    u32 sq_index = (addr >> 5) & 1;
#if DC_DIAG
    cpu_core->dbg_sq_flushes++;
#endif
#ifdef DC_DIAG_JIT
    { u32 dest = cpu_core->regs.MMUCR.at ? (cpu_core->sq_remap[(addr >> 20) & 0x3F] | (addr & 0x000FFFE0))
                               : ((cpu_core->regs.QACR[sq_index] & 0x1C) << 24) | (addr & 0x03FFFFE0);
      g_pref_dest[(dest >> 24) & 0xFF]++; }
#endif
    if (cpu_core->regs.MMUCR.at) {
        cpu_core->regs.MMUCR.urc++;
        if (cpu_core->regs.MMUCR.urb == cpu_core->regs.MMUCR.urc) cpu_core->regs.MMUCR.urc = 0;
        u32 naddr = cpu_core->sq_remap[(addr >> 20) & 0x3F] | (addr & 0x000FFFE0);
        if (cpu_core->sq_flush_phys_enable && cpu_core->sq_flush_phys && cpu_core->sq_flush_phys(cpu_core->mptr, naddr, cpu_core->SQ[sq_index])) return;
        for (u32 i = 0; i < 8; i++) cpu_core->jit_bus_write(naddr + (i << 2), 4, *reinterpret_cast<u32 *>(&cpu_core->SQ[sq_index][i << 2]));
    } else {
        u32 naddr = (addr & 0x03FFFFE0) | ((cpu_core->regs.QACR[sq_index] & 0x1C) << 24);
        if (cpu_core->sq_flush[sq_index])
            cpu_core->sq_flush[sq_index](cpu_core->mptr, naddr, cpu_core->SQ[sq_index]);
        else
            for (u32 i = 0; i < 8; i++)
                cpu_core->jit_bus_write(naddr + (i << 2), 4, *reinterpret_cast<u32 *>(&cpu_core->SQ[sq_index][i << 2]));
    }
}

#ifndef SH4_JIT_HOT
#define SH4_JIT_HOT 4
#endif

static void *jit_tramp_link(void *cpu) { return static_cast<core *>(cpu)->jit_link(); }

static u32 jit_tramp_xlate_rd(void *cpu, u32 va, u32 fault_pc, u32) {
    core *cpu_core = static_cast<core *>(cpu);
#ifdef DC_DIAG_JIT
    cpu_core->dbg_xl_r++;
#endif
    if (!cpu_core->xlate_data_needed(va)) {
        cpu_core->dxl_fill(cpu_core->dxl_read, va, va);
        return va;
    }
    u32 translated = cpu_core->translate_slow<false, false>(va, fault_pc);
    if (translated) cpu_core->dxl_fill(cpu_core->dxl_read, va, translated);
    return translated;
}

static u32 jit_tramp_xlate_wr(void *cpu, u32 va, u32 fault_pc, u32) {
    core *cpu_core = static_cast<core *>(cpu);
#ifdef DC_DIAG_JIT
    cpu_core->dbg_xl_w++;
#endif
    if (__builtin_expect((va & 0xFC00'0000u) == 0xE000'0000u, 0)) {
        if (!cpu_core->sq_fault_check(va, fault_pc)) return 0u;
        cpu_core->dxl_fill(cpu_core->dxl_write, va, va);
        return va;
    }
    if (!cpu_core->xlate_data_needed(va)) {
        cpu_core->dxl_fill(cpu_core->dxl_write, va, va);
        return va;
    }
    u32 translated = cpu_core->translate_slow<true, false>(va, fault_pc);
    if (translated) cpu_core->dxl_fill(cpu_core->dxl_write, va, translated);
    return translated;
}

static i64 core_off(core *cpu_core, const void *field) {
    return static_cast<const char *>(field) - reinterpret_cast<const char *>(cpu_core);
}

static sh4_mir_layout make_layout(core *cpu_core) {
    return sh4_mir_layout{
        core_off(cpu_core, &cpu_core->regs.R[0]), core_off(cpu_core, &cpu_core->regs.PC),
        core_off(cpu_core, &cpu_core->regs.SR.u), core_off(cpu_core, &cpu_core->regs.MACL),
        core_off(cpu_core, &cpu_core->regs.MACH), core_off(cpu_core, &cpu_core->ram_base),
        core_off(cpu_core, &cpu_core->regs.PR),
        core_off(cpu_core, &cpu_core->tmu.master_cycles),
        core_off(cpu_core, &cpu_core->regs.fb[0]), core_off(cpu_core, &cpu_core->regs.fb[1]), core_off(cpu_core, &cpu_core->regs.FPUL),
        core_off(cpu_core, &cpu_core->regs.GBR), core_off(cpu_core, &cpu_core->block_store.page_ver[0]),
        core_off(cpu_core, &cpu_core->scheduler),
        core_off(cpu_core, &cpu_core->SQ[0][0]),
        core_off(cpu_core, &cpu_core->regs.VBR), core_off(cpu_core, &cpu_core->regs.SSR), core_off(cpu_core, &cpu_core->regs.SPC),
        core_off(cpu_core, &cpu_core->regs.SGR), core_off(cpu_core, &cpu_core->regs.DBR), core_off(cpu_core, &cpu_core->regs.FPSCR.u),
        core_off(cpu_core, &cpu_core->regs.R_[0]),
        core_off(cpu_core, &cpu_core->fastmem_base),
        core_off(cpu_core, &cpu_core->mmu_win_base), core_off(cpu_core, &cpu_core->mmu_bail_target),
        core_off(cpu_core, &cpu_core->mmu_fault_pc),
        core_off(cpu_core, &cpu_core->interrupt_highest_priority),
        core_off(cpu_core, &cpu_core->regs.CCR.u), core_off(cpu_core, &cpu_core->OC[0]),
        core_off(cpu_core, &cpu_core->decoded_slice[0][0]), core_off(cpu_core, &cpu_core->clk_acc),
        core_off(cpu_core, &cpu_core->retired_instr),
        static_cast<i64>(offsetof(scheduler_t, next_event_tc)),
        core_off(cpu_core, &cpu_core->regs.PTEH.u), core_off(cpu_core, &cpu_core->tlb_epoch),
        core_off(cpu_core, &cpu_core->dxl_read[0]), core_off(cpu_core, &cpu_core->dxl_write[0])};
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

static void wire_mir_ctx(sh4_mir *jit, core *cpu_core) {
    wire_mir_trampolines(jit);
    jit->ram_ptr = cpu_core->ram_base;
    jit->bake_state = cpu_core->bake_state_fn;
    jit->hardlink = cpu_core->jit_hardlink;
    jit->hw_fastmem = cpu_core->hw_fastmem;
    jit->mmu_hostmem = cpu_core->mmu_hostmem;
    jit->timing = cpu_core->timing_model;
    jit->icount = cpu_core->jit_icount;
    jit->clk_inv_q16 = cpu_core->clk_inv_q16;
    jit->dxl_on = cpu_core->dxl_on;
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
        const char *vamap_env = test_env("SH4_VAMAP");
        vamap_on = vamap_env ? atoi(vamap_env) != 0 : legs_default;
        if (vamap_on && !vamap) vamap = static_cast<vamap_slot *>(calloc(VAMAP_N, sizeof(vamap_slot)));
        if (vamap_on) fprintf(stderr, "[vamap] driver probe leg ON (%u slots, %zu MB)\n", VAMAP_N, (VAMAP_N * sizeof(vamap_slot)) >> 20);
        const char *dxl_env = test_env("SH4_DXL");
        dxl_on = dxl_env ? atoi(dxl_env) != 0 : legs_default;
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
        const char *region_env = test_env("SH4_REGION");
        jit_regions = region_env ? static_cast<u8>(atoi(region_env)) : rgn_default;
        if (jit_regions) fprintf(stderr, "[region] multi-block region natives ON (%s)\n", jit_regions >= 2 ? "MMU code too" : "non-MMU code");
    }
    if (!jit_hot_checked) {
        jit_hot_checked = true;
        if (const char *hot_env = test_env("SH4_JIT_HOT_N")) jit_hot_n = static_cast<u16>(atoi(hot_env) < 1 ? 1 : atoi(hot_env));
        if (jit_hot_n != SH4_JIT_HOT) fprintf(stderr, "[jit-hot] blocks compile at run %u (SH4_JIT_HOT_N)\n", jit_hot_n);
    }
    if (!codeprot_checked) {
        codeprot_checked = true;
        const char *codeprot_env = test_env("SH4_CODEPROT");
        codeprot_on = !codeprot_env || atoi(codeprot_env) != 0;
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
        auto *worker_jit = static_cast<sh4_mir *>(w);
        worker_jit->timing = timing_model;
        worker_jit->icount = jit_icount;
        worker_jit->clk_inv_q16 = clk_inv_q16;
    }
    sh4_rpin_base = jit_rpin_base;
    jit->regpin = static_cast<u8>(jit_regpin > 16u - jit_rpin_base ? 16u - jit_rpin_base : jit_regpin);
    if (!jit->driver_entry || jit->driver_regpin != jit->regpin || jit->driver_rpbase != jit_rpin_base
        || jit->driver_vamap != jit->vamap_on) {
        jit->driver_regpin = jit->regpin;
        jit->driver_rpbase = jit_rpin_base;
        jit->driver_vamap = jit->vamap_on;
        sh4_mir_layout layout = make_layout(this);
        sh4_block_t sample_block;
        auto block_field_off = [&sample_block](const void *field) -> i64 {
            return static_cast<const char *>(field) - reinterpret_cast<const char *>(&sample_block);
        };
        sh4_mir_dispatch dispatch{
            core_off(this, &cur_block),
            core_off(this, &regs.FPSCR.u),
            core_off(this, &regs.SR.u),
            core_off(this, &block_store.page_ver[0]),
            block_field_off(&sample_block.start_off), block_field_off(&sample_block.byte_span),
            block_field_off(&sample_block.ver[0]), block_field_off(&sample_block.slice),
            block_field_off(&sample_block.sens),
            block_field_off(&sample_block.jit_state), block_field_off(&sample_block.jit_va),
            block_field_off(&sample_block.native_fi), block_field_off(&sample_block.link_next),
            block_field_off(&sample_block.link_alt),
            block_field_off(&sample_block.has_fpu),
            block_field_off(&sample_block.edge_block[0]), block_field_off(&sample_block.edge_va[0]),
            core_off(this, &mmu_on),
            core_off(this, &jit_no_fastmem),
            core_off(this, &dbg_drv_fast),
            block_field_off(&sample_block.valid), block_field_off(&sample_block.verified_gen),
            block_field_off(&sample_block.code_prot),
            core_off(this, &tlb_epoch), core_off(this, &regs.PTEH.u), core_off(this, &ici_gen),
#if SH4_VAMAP
            core_off(this, &dbg_vamap_hit)
#else
            0
#endif
        };
        jit->driver_entry = jit->build_driver(layout, dispatch);
#if SH4_EPI_SHARE
        jit->epi_native = jit->build_epi_handler(layout, dispatch);
#endif
    }
#if SH4_EPI_SHARE
    for (void *w : async_ctxs) static_cast<sh4_mir *>(w)->epi_native = jit->epi_native;
#endif
    if (jit_async && !async_jit.running()) {
        g_work_pool.start_default();
        i32 worker_count = g_work_pool.size();
        if (worker_count < 1) {
            jit_async = false;
            fprintf(stderr, "[jit-async] no spare cores for a compile worker -- async compile off (synchronous compile)\n");
        } else {
            async_ctxs.reserve(static_cast<size_t>(worker_count));
            for (i32 i = 0; i < worker_count; i++) {
                sh4_mir *worker_jit = new sh4_mir();
                worker_jit->init();
                wire_mir_ctx(worker_jit, this);
#if SH4_EPI_SHARE
                worker_jit->epi_native = jit->epi_native;
#endif
                async_ctxs.push_back(worker_jit);
            }
            n_async_workers = worker_count;
            async_jit.start([this](const sh4_compile_job &job, i32 worker_id) { this->async_compile(job, worker_id); }, worker_count);
            fprintf(stderr, "[jit-async] %d compile worker%s on shared pool (per-worker MIR context)\n", worker_count, worker_count == 1 ? "" : "s");
        }
    }
    return jit;
}


void core::async_compile(const sh4_compile_job &job, i32 worker_id) {
    sh4_mir *main_jit = static_cast<sh4_mir *>(jit_ctx);
    sh4_mir *jit = static_cast<sh4_mir *>(async_ctxs[static_cast<size_t>(worker_id)]);
    jit->ram_ptr = main_jit->ram_ptr;
    jit->bake_state = main_jit->bake_state;
    jit->hardlink = main_jit->hardlink;
    jit->hw_fastmem = main_jit->hw_fastmem;
    jit->mmu_hostmem = main_jit->mmu_hostmem;
#if SH4_EPI_SHARE
    jit->epi_native = main_jit->epi_native;
#endif
    jit->fm_base_v = fastmem_base;
    sh4_block_t *block = job.bl;
    sh4_mir_layout layout = make_layout(this);
    jit->cur_no_fastmem = job.blk_no_fastmem;
    sh4_rpin_base = jit_rpin_base;
    jit->regpin = static_cast<u8>(jit_regpin > 16u - jit_rpin_base ? 16u - jit_rpin_base : jit_regpin);
#if DC_JIT_STATS
    auto compile_start = std::chrono::steady_clock::now();
#endif
    void *code = nullptr;
    u32 ops_hash = 2166136261u;
    block->async_edge_kind = 0;
    block->async_edge_va[0] = 0;
    block->async_edge_va[1] = 0;
    block->async_baked_mask = 0;
    block->async_bake_want = 0;
    {
        u32 nops = job.byte_span >> 1;
        for (u32 i = 0; i < nops; i++) ops_hash = (ops_hash ^ *reinterpret_cast<u16 *>(ram_at(job.start_off + i * 2))) * 16777619u;
    }
    if (!code) {
        u32 nops = job.byte_span >> 1;
        u16 ops[SH4_CACHED_CAP + 2];
        for (u32 i = 0; i < nops; i++) ops[i] = *reinterpret_cast<u16 *>(ram_at(job.start_off + i * 2));
        sh4_mir_link link;
        link.start_pc = job.pc;
        link.page_ver = &block_store.page_ver[job.start_off >> 12];
        link.npages = 0;
        link.edge_slot = &block->edge_block[0];
        link.blk_off = job.start_off;
        link.lit_pg_mask = job.lit_pg_mask;
        link.cur_block_off = static_cast<i64>(offsetof(core, cur_block));
        link.native_fi_off = static_cast<i64>(offsetof(sh4_block_t, native_fi));
        link.sens_off = static_cast<i64>(offsetof(sh4_block_t, sens));
        link.slice_off = static_cast<i64>(offsetof(sh4_block_t, slice));
        for (u32 i = 0; i < 2; i++) {
            link.bake_block[i] = job.bake_block[i];
            link.bake_fi[i] = job.bake_fi[i];
            link.bake_va[i] = job.bake_va[i];
            link.bake_gen[i] = job.bake_gen[i];
        }
        link.native_gen_off = static_cast<i64>(offsetof(sh4_block_t, native_gen));
        link.bake_unguarded = job.bake_unguarded;
        link.fd_omit = job.fd_omit;
        u16 extra_seg_ops[SH4_RGN_MAX - 1][SH4_CACHED_CAP + 2];
        sh4_mir_seg extra_segs[SH4_RGN_MAX - 1];
        u32 n_extra_segs = 0;
        if (job.rgn.n > 1) {
            u32 seg_hash = 2166136261u;
            for (u32 q = 1; q < job.rgn.n; q++) {
                const u32 cnt = job.rgn.span[q] >> 1;
                for (u32 i = 0; i < cnt; i++) {
                    extra_seg_ops[q - 1][i] = *reinterpret_cast<u16 *>(ram_at(job.rgn.off[q] + i * 2));
                    seg_hash = (seg_hash ^ extra_seg_ops[q - 1][i]) * 16777619u;
                }
                extra_segs[q - 1] = {extra_seg_ops[q - 1], cnt, job.rgn.pc[q], job.rgn.off[q], job.rgn.blk[q]};
            }
            if (seg_hash == job.rgn.hash) n_extra_segs = job.rgn.n - 1u;
        }
        const sh4_mir_link saved_link = link;
        code = reinterpret_cast<void *>(jit->compile_block(ops, nops, layout, job.pc + job.byte_span, job.slice, &link, job.mmu_on, job.no_fastmem, extra_segs, n_extra_segs));
        if (!code && n_extra_segs) {
            n_extra_segs = 0;
            link = saved_link;
            code = reinterpret_cast<void *>(jit->compile_block(ops, nops, layout, job.pc + job.byte_span, job.slice, &link, job.mmu_on, job.no_fastmem));
        }
        block->async_rgn_n = code ? static_cast<u8>(n_extra_segs) : 0;
        for (u32 q = 0; q < n_extra_segs; q++) block->async_rgn_seg[q] = ((job.rgn.off[q + 1] & 0xFFFu) << 16) | job.rgn.span[q + 1];
        block->async_rgn_hash = job.rgn.hash;
        block->async_edge_kind = link.out_edge_kind;
        block->async_edge_va[0] = link.out_edge_va[0];
        block->async_edge_va[1] = link.out_edge_va[1];
        block->async_baked_mask = code ? link.out_baked_mask : 0;
        block->async_bake_want = job.bake_want;
    }
#if DC_JIT_STATS
    async_jit.note_compile_ns(static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - compile_start).count()));
#endif
    note_compile(code, jit->code_lo, jit->code_hi);
    block->async_native = code;
    block->async_native_fi = code ? jit->compiled_fi : nullptr;
    block->async_pc = job.pc;
    block->async_byte_span = job.byte_span;
    block->async_hash = ops_hash;
    block->async_slice = job.slice;
    block->async_devirt = (code && jit->last_devirt) ? 1 : 0;
    block->async_devirt_stub = (code && jit->last_devirt) ? jit->last_devirt_stub : 0;
    block->async_fd_unguarded = (code && job.fd_omit) ? 1 : 0;
    block->async_blk_nofast = job.blk_no_fastmem;
    std::atomic_ref<u8>(block->async_state).store(code ? 2 : 3, std::memory_order_release);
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
            sh4_block_t *block = tbl[s];
            if (!block) continue;
            block->native = nullptr;
            block->native_fi = nullptr;
            block->jit_va = 0;
            block->async_state = 0;
            block->edge_block[0] = block->edge_block[1] = nullptr;
            block->in_edges.clear();
            block->native_gen++;
            block->bake_want = 0;
            block->has_bakes = 0;
            if (block->jit_state == 1) block->jit_state = 0;
        }
    }
    cur_block = nullptr;
    jit_flush_pending.store(false, std::memory_order_relaxed);
    dbg_jit_flushes++;
    if (cap_hit)
        fprintf(stderr, "[jit-flush] #%llu: code arena CAP hit at %llu compiles -- FULL recompile (expect a stall + a warm-up dip)\n",
                static_cast<unsigned long long>(dbg_jit_flushes), static_cast<unsigned long long>(dbg_jit_compiles.load(std::memory_order_relaxed)));
}


void core::plan_region(sh4_block_t *block, u32 pc, u8 slice, sh4_region_plan &plan) {
    plan = sh4_region_plan{};
    plan.pc[0] = pc;
    plan.off[0] = block->start_off;
    plan.span[0] = static_cast<u16>(block->byte_span);
    plan.blk[0] = block;
    if (!jit_regions || (mmu_on && jit_regions < 2) || !jit_hardlink || jit_bakelink || jit_no_fastmem || block->no_region || block->no_fastmem) return;
    const u32 page_mask = mmu_on ? ((jit_lit_fullpage && block->lit_page_ofm) ? block->lit_page_ofm : 0x3FFu) : 0xFFFu;
    const u32 page = block->start_off & 0xFF'F000u;
    auto in_plan = [&](u32 va, u32 count) {
        for (u32 q = 0; q < count; q++) if (plan.pc[q] == va) return true;
        return false;
    };
    u32 seg_count = 1, ops = block->byte_span >> 1;
    auto slice_writer = [&](u32 q) {
        for (u32 k = 0; k < (plan.span[q] >> 1u); k++) if (sh4_slice_write(*reinterpret_cast<u16 *>(ram_at(plan.off[q] + k * 2)))) return true;
        return false;
    };
    for (u32 q = 0; q < seg_count; q++) {
        u32 edge_vas[2] = {0, 0};
        const u8 edge_count = slice_writer(q) ? 0 : detect_static_edges(plan.pc[q], plan.off[q], plan.span[q], edge_vas);
        for (u32 i = 0; i < edge_count && seg_count < SH4_RGN_MAX; i++) {
            const u32 target = edge_vas[i];
            if (in_plan(target, seg_count) || ((target ^ pc) & ~0xFFFu)) continue;
            u32 target_off;
            if (mmu_on) {
                if ((target ^ pc) & ~page_mask) continue;
                target_off = ((block->start_off & ~page_mask) | (target & page_mask)) & 0xFF'FFFFu;
            } else {
                const u32 pa = target & 0x1FFF'FFFFu;
                if (pa - 0x0C00'0000u >= 0x0200'0000u) continue;
                target_off = pa & 0xFF'FFFFu;
            }
            if ((target_off & 0xFF'F000u) != page) continue;
            sh4_block_t *target_block = block_store.peek(target_off);
            if (!target_block || !target_block->valid || target_block->no_fastmem || !target_block->byte_span) continue;
            if (((target_off + target_block->byte_span - 1) & 0xFF'F000u) != page || ops + (target_block->byte_span >> 1) > SH4_CACHED_CAP) continue;
            if (block_hash(target_off, target_block->byte_span) != target_block->hash) continue;
            bool ok = true;
            for (u32 k = 0; k < (target_block->byte_span >> 1) && ok; k++) {
                const u16 op = *reinterpret_cast<u16 *>(ram_at(target_off + k * 2));
                ok = sh4_mir::supported(op, slice) && (block->sens || !slice_sens[op]);
            }
            if (!ok) continue;
            plan.pc[seg_count] = target;
            plan.off[seg_count] = target_off;
            plan.span[seg_count] = static_cast<u16>(target_block->byte_span);
            plan.blk[seg_count] = target_block;
            seg_count++;
            ops += target_block->byte_span >> 1;
        }
    }
    for (; seg_count > 1; seg_count--) {
        u32 ext_targets[2] = {0, 0}, n_ext_targets = 0;
        bool over = false;
        for (u32 q = 0; q < seg_count && !over; q++) {
            u32 edge_vas[2] = {0, 0};
            const u8 edge_count = detect_static_edges(plan.pc[q], plan.off[q], plan.span[q], edge_vas);
            const bool writes_slice = slice_writer(q);
            for (u32 i = 0; i < edge_count && !over; i++) {
                if ((!writes_slice && in_plan(edge_vas[i], seg_count)) || (n_ext_targets > 0 && ext_targets[0] == edge_vas[i]) || (n_ext_targets > 1 && ext_targets[1] == edge_vas[i])) continue;
                if (n_ext_targets == 2) over = true;
                else ext_targets[n_ext_targets++] = edge_vas[i];
            }
        }
        if (!over) break;
    }
    plan.n = static_cast<u8>(seg_count);
    u32 seg_hash = 2166136261u;
    for (u32 q = 1; q < seg_count; q++)
        for (u32 k = 0; k < (plan.span[q] >> 1u); k++) seg_hash = (seg_hash ^ *reinterpret_cast<u16 *>(ram_at(plan.off[q] + k * 2))) * 16777619u;
    plan.hash = seg_hash;
}

bool core::enqueue_compile(sh4_block_t *block, u8 slice) {
    sh4_compile_job job{block, regs.PC, block->start_off, block->byte_span, slice, mmu_on, jit_no_fastmem, block->no_fastmem != 0, 0};
    job.lit_pg_mask = (mmu_on && jit_lit_fullpage) ? block->lit_page_ofm : 0;
    plan_region(block, regs.PC, slice, job.rgn);
    job.fd_omit = job.rgn.n > 1 ? 0 : fd_guard_omit(block, regs.PC);
    if (jit_bakelink) {
        sh4_bake_req bake_req;
        bake_plan(block, regs.PC, slice, bake_req);
        for (u32 i = 0; i < 2; i++) {
            job.bake_block[i] = bake_req.blk[i];
            job.bake_fi[i] = bake_req.fi[i];
            job.bake_va[i] = bake_req.va[i];
            job.bake_gen[i] = bake_req.gen[i];
        }
        job.bake_want = bake_req.want;
        job.bake_unguarded = (jit_bakelink == 3);
    }
    std::atomic_ref<u8> async_state(block->async_state);
    u8 expected = 0;
    if (!async_state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel,
                                             std::memory_order_acquire))
        return false;
    if (async_jit.try_enqueue(job)) {
#if DC_JIT_STATS
        st_enq++;
#endif
        return true;
    }
    async_state.store(0, std::memory_order_release);
    return false;
}

bool core::jit_ensure(sh4_block_t *block, u8 slice) {
    if (block->jit_state == 2) return false;
    sh4_mir *jit = static_cast<sh4_mir *>(ensure_jit());
    if (jit_async) {
        u8 async_state = std::atomic_ref<u8>(block->async_state).load(std::memory_order_acquire);
        if (async_state == 2) {
            const bool rgn_ok = !block->async_rgn_n || (!block->no_region
                && region_hash(block->start_off, block->async_rgn_seg, block->async_rgn_n) == block->async_rgn_hash);
            if (rgn_ok && block->valid && (block->slice == block->async_slice || !block->sens) && block->byte_span == block->async_byte_span && block->async_native
                && block->hash == block->async_hash
                && block->no_fastmem == block->async_blk_nofast) {
#if defined(__aarch64__)
                asm volatile("isb" ::: "memory");
#endif
                block->native = block->async_native;
                block->native_fi = block->async_native_fi;
                block->jit_va = block->async_pc;
                block->native_va = block->async_pc;
                block->jit_state = 1;
                block->edge_kind = block->async_edge_kind;
                block->edge_va[0] = block->async_edge_va[0];
                block->edge_va[1] = block->async_edge_va[1];
                block->edge_block[0] = block->edge_block[1] = nullptr;
#if DC_JIT_STATS
                if (block->async_edge_kind) dbg_hl_detect++;
#endif
                unlink_in_edges(block);
                block->native_gen++;
                block->bake_want = block->async_bake_want;
                block->has_bakes = block->async_baked_mask ? 1 : 0;
#if DC_JIT_STATS
                for (u32 i = 0; i < 2; i++) if (block->async_baked_mask & (1u << i)) dbg_bake_baked++;
#endif
                block->devirt = block->async_devirt;
                block->devirt_stub_off = block->async_devirt_stub;
                block->fd_unguarded = block->async_fd_unguarded;
                block->rgn_n = block->async_rgn_n;
                memcpy(block->rgn_seg, block->async_rgn_seg, sizeof block->rgn_seg);
                block->rgn_hash = block->async_rgn_hash;
                block->code_prot = codeprot_try(block) ? 1 : 0;
                if (!block->code_prot) susp_register(block);
            }
            std::atomic_ref<u8>(block->async_state).store(0, std::memory_order_relaxed);
        } else if (async_state == 3) {
            if (block->valid && (block->slice == block->async_slice || !block->sens) && block->byte_span == block->async_byte_span) {
                block->jit_state = 2;
                block->jit_va = 0;
            }
            std::atomic_ref<u8>(block->async_state).store(0, std::memory_order_relaxed);
        } else if (async_state == 1) {
#if DC_JIT_STATS
            st_ran_pending++;
#endif
            if (block->jit_state != 1) return false;
        }
        if (block->jit_state == 1 && __builtin_expect(block->bake_rq, 0)
            && std::atomic_ref<u8>(block->async_state).load(std::memory_order_relaxed) == 0) {
            block->bake_rq = 0;
            enqueue_compile(block, slice);
        }
    }
    if (block->jit_state == 2) return false;
    if (block->jit_state == 0) {
        if (++block->jit_hot < jit_hot_n) return false;
#if DC_FLATCHK
        {
            g_flat_blk_total++;
            if (block->flat_unsafe) g_flat_blk_unsafe++;
        }
#endif
        if (jit_async) {
            enqueue_compile(block, slice);
            return false;
        }
        sh4_mir_layout layout = make_layout(this);
        sh4_rpin_base = jit_rpin_base;
        jit->regpin = static_cast<u8>(jit_regpin > 16u - jit_rpin_base ? 16u - jit_rpin_base : jit_regpin);
        u32 nops = block->byte_span >> 1;
        u16 ops[SH4_CACHED_CAP + 2];
        for (u32 i = 0; i < nops; i++) ops[i] = *reinterpret_cast<u16 *>(ram_at(block->start_off + i * 2));
        sh4_mir_link link;
        link.start_pc = regs.PC;
        link.page_ver = &block_store.page_ver[block->start_off >> 12];
#if SH4_SMC_FLUSH_ONLY
        link.npages = 0;
#else
        link.npages = block_store.span_pages(block);
        for (u32 i = 0; i < link.npages && i < 3; i++) link.ver[i] = block->ver[i];
#endif
        link.edge_slot = &block->edge_block[0];
        link.blk_off = block->start_off;
        link.lit_pg_mask = (mmu_on && jit_lit_fullpage) ? block->lit_page_ofm : 0;
        link.cur_block_off = static_cast<i64>(offsetof(core, cur_block));
        link.native_fi_off = static_cast<i64>(offsetof(sh4_block_t, native_fi));
        link.sens_off = static_cast<i64>(offsetof(sh4_block_t, sens));
        link.slice_off = static_cast<i64>(offsetof(sh4_block_t, slice));
        link.fd_omit = fd_guard_omit(block, regs.PC);
        sh4_bake_req bake_req;
        if (jit_bakelink) {
            bake_plan(block, regs.PC, slice, bake_req);
            for (u32 i = 0; i < 2; i++) {
                link.bake_block[i] = bake_req.blk[i];
                link.bake_fi[i] = bake_req.fi[i];
                link.bake_va[i] = bake_req.va[i];
                link.bake_gen[i] = bake_req.gen[i];
            }
            link.native_gen_off = static_cast<i64>(offsetof(sh4_block_t, native_gen));
            link.bake_unguarded = (jit_bakelink == 3);
        }
        auto jit_t0 = std::chrono::steady_clock::now();
        jit->cur_no_fastmem = block->no_fastmem || jit_no_fastmem;
        block->native = reinterpret_cast<void *>(jit->compile_block(ops, nops, layout, regs.PC + block->byte_span, slice, &link, mmu_on, jit_no_fastmem));
        block->edge_kind = link.out_edge_kind;
        block->edge_va[0] = link.out_edge_va[0];
        block->edge_va[1] = link.out_edge_va[1];
        block->edge_block[0] = block->edge_block[1] = nullptr;
        unlink_in_edges(block);
        block->native_gen++;
        if (block->native) {
            block->bake_want = bake_req.want;
            block->has_bakes = link.out_baked_mask ? 1 : 0;
#if DC_JIT_STATS
            for (u32 i = 0; i < 2; i++) if (link.out_baked_mask & (1u << i)) dbg_bake_baked++;
#endif
        }
#if DC_JIT_STATS
        if (link.out_edge_kind) dbg_hl_detect++;
#endif
        dbg_jit_compile_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - jit_t0).count());
        note_compile(block->native, jit->code_lo, jit->code_hi);
        block->native_fi = jit->compiled_fi;
        block->jit_va = block->native ? regs.PC : 0;
        block->native_va = block->jit_va;
        block->jit_state = block->native ? 1 : 2;
        block->devirt = (block->native && jit->last_devirt) ? 1 : 0;
        block->devirt_stub_off = block->devirt ? jit->last_devirt_stub : 0;
        block->fd_unguarded = (block->native && link.fd_omit) ? 1 : 0;
        block->rgn_n = 0;
        block->code_prot = (block->native && codeprot_try(block)) ? 1 : 0;
        if (block->native && !block->code_prot) susp_register(block);
#ifdef DC_DIAG_JIT
        {
            static u64 jittable = 0, unjittable = 0;
            (block->native ? jittable : unjittable)++;
            if (((jittable + unjittable) & 0xFFF) == 1) fprintf(stderr, "[jit] compiled: jittable=%llu unjittable=%llu\n", (unsigned long long)jittable, (unsigned long long)unjittable);
        }
#endif
        if (!block->native) return false;
    }
    if (block->jit_va != regs.PC) {
        if (block->jit_state == 1 && block->jit_va) {
            dbg_mirror_va++;
#if DC_DIAG
            if (dbg_mirror_va <= 8) fprintf(stderr, "[mirror-va] off=%06x native_va=%08x entered_va=%08x\n",
                                            block->start_off, block->jit_va, regs.PC);
#endif
        }
        return false;
    }
    return true;
}

#if SH4_VAMAP
void core::vamap_fill(u32 va, u8 slice, sh4_block_t *block) {
    vamap_slot &slot = vamap[(va >> 1) & VAMAP_MASK];
    slot.blk = block;
    slot.va = va;
    slot.epoch = tlb_epoch;
    slot.asid = static_cast<u16>(regs.PTEH.asid);
    slot.slice = slice;
    slot.sens = block->sens;
}

void *core::jit_link() {
    if (!vamap_on) return jit_link_inner();
    u32 entry_va = regs.PC;
    u8 entry_slice = static_cast<u8>((regs.FPSCR.SZ << 1) | regs.FPSCR.PR);
    void *native = jit_link_inner();
    if (native && cur_block && cur_base_pc == entry_va) vamap_fill(entry_va, entry_slice, cur_block);
    return native;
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
        if (sh4_block_t *prev_block = cur_block) {
            sh4_block_t *next_block = prev_block->link_next;
            if (next_block && next_block->jit_va == va && prev_block->link_epoch == tlb_epoch && prev_block->link_asid == static_cast<u8>(regs.PTEH.asid)
                && next_block->jit_state == 1 && next_block->valid && (!next_block->sens || next_block->slice == slice)
                && !(next_block->has_fpu && regs.SR.FD)
#if !SH4_SMC_FLUSH_ONLY
                && !block_store.stale(next_block)
#endif
               ) {
                fill_edge(prev_block, next_block, va);
#ifdef DC_DIAG_JIT
                dbg_link_fast++;
#endif
                cur_block = next_block;
                cur_base_pc = va;
                return next_block->native_fi;
            }
        }
    }
    if (mmu_on) {
#if DC_LOCKSTEP_DIAG
        mmu_xlat_link++;
        if (tlb_diag && tlb_diag_disp) fprintf(tlb_diag, "D l %08x\n", va);
#endif
        u32 translated = translate_slow<false, true>(va, va);
        if (!translated) {
#ifdef DC_DIAG_JIT
            dbg_link_mmu++;
#endif
            return nullptr;
        }
        pa = translated & 0x1FFF'FFFFu;
    }
    else pa = va & 0x1FFF'FFFFu;
    if (static_cast<u32>(pa - 0x0C00'0000u) >= 0x0200'0000u) {
#ifdef DC_DIAG_JIT
        dbg_link_nonram++;
#endif
        return nullptr;
    }
    u32 off = pa & 0x00FF'FFFFu;
    if (sh4_block_t *prev_block = cur_block) {
        sh4_block_t *next_block = prev_block->link_next;
        if (next_block && next_block->start_off == off && (!next_block->sens || next_block->slice == slice) && next_block->jit_state == 1 && next_block->jit_va == va && next_block->valid
            && !(next_block->has_fpu && regs.SR.FD)
#if !SH4_SMC_FLUSH_ONLY
            && !block_store.stale(next_block)
#endif
           ) {
            fill_edge(prev_block, next_block, va);
#ifdef DC_DIAG_JIT
            dbg_link_fast++;
#endif
            cur_block = next_block;
            cur_base_pc = va;
            return next_block->native_fi;
        }
        next_block = prev_block->link_alt;
        if (next_block && next_block->start_off == off && (!next_block->sens || next_block->slice == slice) && next_block->jit_state == 1 && next_block->jit_va == va && next_block->valid
            && !(next_block->has_fpu && regs.SR.FD)
#if !SH4_SMC_FLUSH_ONLY
            && !block_store.stale(next_block)
#endif
           ) {
            fill_edge(prev_block, next_block, va);
#ifdef DC_DIAG_JIT
            dbg_link_fast++;
#endif
            cur_block = next_block;
            cur_base_pc = va;
            return next_block->native_fi;
        }
    }
    return jit_link_slow(off, va, slice);
}

[[gnu::noinline]] void *core::jit_link_slow(u32 off, u32 va, u8 slice) {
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
    if (__builtin_expect(block->has_fpu && regs.SR.FD, 0)) {
#ifdef DC_DIAG_JIT
        dbg_link_fd++;
#endif
        return nullptr; }
    if (!jit_ensure(block, slice)) {
#ifdef DC_DIAG_JIT
        dbg_link_notready++;
#endif
        return nullptr; }
    if (sh4_block_t *prev_block = cur_block) fill_edge(prev_block, block, va);
    cur_block = block;
    cur_base_pc = va;
    return block->native_fi;
}

void core::sch_ici_break(void *, u64, u64, u32) {}

bool core::try_run_native(sh4_block_t *block, u8 slice) {
    if (__builtin_expect(block->has_fpu && regs.SR.FD, 0)) return false;
    if (!jit_ensure(block, slice)) return false;
#if SH4_RPIN_AUDIT
    g_rpin_audit[3]++;
#endif
    cur_block = block;
    cur_base_pc = regs.PC;
#if DC_PC_HEARTBEAT
    {
        static u64 heartbeat_count = 0;
        if (((++heartbeat_count) & 0x1FFFF) == 0) fprintf(stderr, "[pc-hb] PC=%08x SR=%08x block_off=%06x\n", regs.PC, regs.SR.u, block->start_off);
    }
#endif
#ifdef DC_DIAG_JIT
    {
        static u64 report_count = 0;
        if (((++report_count) & 0x3FFFFF) == 1) {
            u64 tot = *tmu.master_cycles ? *tmu.master_cycles : 1;
            fprintf(stderr, "[jit-prof] ins=%lluM cached=%.2f%% | native-bursts=%lluK (null: nonram=%lluK notready=%lluK mmu=%lluK) | C/Mins: bus_r=%.0f bus_w=%.0f xl=%.0f\n",
            (unsigned long long)(tot / 1000000), 100.0 * dbg_cached_ins / tot, (unsigned long long)(dbg_native_dispatch / 1000),
            (unsigned long long)(dbg_link_nonram / 1000), (unsigned long long)(dbg_link_notready / 1000), (unsigned long long)(dbg_link_mmu / 1000),
            1e6 * dbg_bus_r / tot, 1e6 * dbg_bus_w / tot, 1e6 * (dbg_xl_r + dbg_xl_w) / tot);
        }
    }
#endif
    in_native = true;
    sh4_jit_enter(reinterpret_cast<mir_block_fn>(static_cast<sh4_mir *>(jit_ctx)->driver_entry), this, block->native_fi);
    in_native = false;
    return true;
}
