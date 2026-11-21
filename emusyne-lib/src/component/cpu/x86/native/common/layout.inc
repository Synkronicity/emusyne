    static x86_mir_layout make_layout(C *c) {
        x86_mir_layout L{};
        const auto base = reinterpret_cast<const char *>(c);
        const auto off = [&](const void *p) {
            return static_cast<i64>(reinterpret_cast<const char *>(p) - base);
        };
        const u32 *r32[8] = {&c->regs.EAX, &c->regs.ECX, &c->regs.EDX, &c->regs.EBX,
                             &c->regs.ESP, &c->regs.EBP, &c->regs.ESI, &c->regs.EDI};
        for (u32 n = 0; n < 8; n++) L.reg[n] = off(r32[n]);
        L.eip = off(&c->regs.EIP);
#if X86_JIT_FLAG_NZCV
        L.f_nzcv = off(&c->regs.F.NZCV);
        L.f_pa = off(&c->regs.F.PA);
        L.f_cf = -101;
        L.f_pf = -102;
        L.f_af = -103;
        L.f_zf = -104;
        L.f_sf = -105;
        L.f_of = -106;
#else
        L.f_cf = off(&c->regs.F.CF);
        L.f_pf = off(&c->regs.F.PF);
        L.f_af = off(&c->regs.F.AF);
        L.f_zf = off(&c->regs.F.ZF);
        L.f_sf = off(&c->regs.F.SF);
        L.f_of = off(&c->regs.F.OF);
#endif
        L.f_df = off(&c->regs.F.DF);
        L.f_if = off(&c->regs.F.IF);
        L.f_tf = off(&c->regs.F.TF);
        L.f_iopl = off(&c->regs.F.IOPL);
        L.f_nt = off(&c->regs.F.NT);
        L.f_ac = off(&c->regs.F.AC);
        L.f_id = off(&c->regs.F.ID);
        L.interrupt_inhibit = off(&c->interrupt_inhibit);
        L.halted = off(&c->halted);
        L.pin_nmi = off(&c->pin_NMI);
        L.pin_intr = off(&c->pin_INTR);
        L.rf_pending = off(&c->rf_pending_clear);
        L.wait_parked = off(&c->wait_parked);
        L.wait_cycle_from = off(&c->wait_cycle_from);
        L.wait_cycle_budget = off(&c->wait_cycle_budget);
        L.f_rf = off(&c->regs.F.RF);
        // ldrb/strb: an unscaled 12-bit offset
        assert(L.interrupt_inhibit < 4096 && L.halted < 4096 && L.pin_intr < 4096 &&
               L.pin_nmi < 4096 && L.rf_pending < 4096 && L.f_tf < 4096 && L.wait_parked < 4096);
        L.cr0 = off(&c->regs.CR0);
        L.cr4 = off(&c->regs.CR4);
        L.gdtr_base = off(&c->regs.GDTR.base);
        L.idtr_base = off(&c->regs.IDTR.base);
        L.stack_cache_page = off(&c->stack_cache_linear_page);
        L.fast_ram = off(&c->fast_ram);
        L.fast_ram_limit = off(&c->fast_ram_limit);
        static_assert(sizeof(c->code_page_spans) == sizeof(void *));
        L.code_spans = off(&c->code_page_spans);
        static_assert(sizeof(c->code_byte_map_index) == sizeof(void *));
        L.code_byte_index = off(&c->code_byte_map_index);
        L.code_byte_maps = off(&c->code_byte_maps);
        L.gdtr_limit = off(&c->regs.GDTR.limit);
        L.ldtr_base = off(&c->regs.LDTR.base);
        L.ldtr_limit = off(&c->regs.LDTR.limit);
        L.idtr_base = off(&c->regs.IDTR.base);
        L.idtr_limit = off(&c->regs.IDTR.limit);
        L.ldtr_sel = off(&c->regs.LDTR.sel);
        L.tr_sel = off(&c->regs.TR.sel);
        L.cr2 = off(&c->regs.CR2);
        L.port_value = off(&c->native_port_value);
        L.rep_yield = off(&c->native_rep_yield);
        L.dr[0] = off(&c->regs.DR0);
        L.dr[1] = off(&c->regs.DR1);
        L.dr[2] = off(&c->regs.DR2);
        L.dr[3] = off(&c->regs.DR3);
        L.dr[4] = L.dr[6] = off(&c->regs.DR6);
        L.dr[5] = L.dr[7] = off(&c->regs.DR7);
        L.segd = off(&c->segd[0]);
        L.segd_stride = static_cast<i64>(sizeof(c->segd[0]));
        L.sg_base = off(&c->segd[0].base) - L.segd;
        L.sg_limit = off(&c->segd[0].limit) - L.segd;
        L.sg_db = off(&c->segd[0].db) - L.segd;
        L.sg_wr = off(&c->segd[0].wr) - L.segd;
        L.sg_ed = off(&c->segd[0].ed) - L.segd;
        L.sg_flat = off(&c->segd[0].flat) - L.segd;
        L.sg_flatw = off(&c->segd[0].flat_write) - L.segd;
        L.sg_valid = off(&c->segd[0].valid) - L.segd;
        L.sg_pl = off(&c->segd[0].pl) - L.segd;
        L.cycles = off(&c->cycles);
        L.tsc_offset = off(&c->tsc_offset);
        L.dynamic_tsc_counter_start = off(&c->dynamic_tsc_counter_start);
        L.wait_loop_cycles = off(&c->wait_loop_cycles);
        L.wait_idle_ticks = off(&c->wait_idle_ticks);
        L.wait_idles = off(&c->wait_idles);
        L.dynamic_tsc_base = off(&c->dynamic_tsc_base);
        L.dynamic_tsc_per_tick = off(&c->dynamic_tsc_per_tick);
        L.timestamp_rate_denominator = off(&c->timestamp_rate_denominator);
        L.timestamp_epoch_cycles = off(&c->timestamp_epoch_cycles);
        L.timestamp_epoch_value = off(&c->timestamp_epoch_value);
        L.apic_base = off(&c->apic_base.value);
        L.ccmc = off(&c->cached_chain_master_cycles);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        L.ccret = off(&c->cached_chain_retired);
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        L.lockstep_retired_hint = off(&c->native_lockstep_retired_hint);
        L.lockstep_retired_base = off(&c->native_lockstep_retired_base);
        L.lockstep_single_artifact = off(&c->native_lockstep_single_artifact);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        L.frame_native_blocks = off(&c->ctrans_native_blocks_total);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        L.frame_native_cells = off(&c->ctrans_native_cells_total);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        L.frame_native_x87 = off(&c->ctrans_native_x87_total);
#endif
#if defined(PC_CODE_WRITE_PROFILE)
        L.cwp_touches = off(&c->code_write_frame_current.touches);
        L.cwp_bytes = off(&c->code_write_frame_current.bytes);
        L.cwp_unique = off(&c->code_write_frame_current.unique_pages);
        L.cwp_span = off(&c->code_write_frame_current.span_hits);
        L.cwp_offspan = off(&c->code_write_frame_current.offspan);
        L.cwp_bumps = off(&c->code_write_frame_current.version_bumps);
        L.cwp_unique_bumped = off(&c->code_write_frame_current.unique_bumped_pages);
        L.cwp_epoch = off(&c->code_write_frame_epoch);
#endif
        L.rstack = off(&c->native_ret_stack[0]);
        L.rsp = off(&c->native_ret_sp);
        L.rfill_rec = off(&c->native_ret_fill_rec);
        L.rfill_eip = off(&c->native_ret_fill_eip);
        L.lcache = off(&c->native_link_cache);
        L.slcache = off(&c->native_slow_link_cache);
        L.fetchagen = off(&c->fetch_a_link_epoch);
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        L.host_dispatch_aperture = off(&c->native_host_dispatch_aperture);
#if defined(X86_SLOW_PROFILE)
        L.slow_counts = off(&c->slow_counts);
#endif
        L.host_dispatch_fallback = off(&c->native_host_dispatch_fallback);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        L.host_dispatch_resolver = off(&c->native_host_dispatch_resolver);
        L.host_dispatch_user_key_valid = off(&c->native_host_dispatch_user_key_valid);
        L.dynamic_break_pending = off(&c->dynamic_break_pending);
        L.host_dispatch_dynamic_boundary = off(&c->native_host_dispatch_dynamic_boundary);
        L.host_dispatch_forced_boundary = off(&c->native_host_dispatch_forced_boundary);
        L.host_dispatch_owner_handoff = off(&c->native_host_dispatch_owner_handoff);
        L.host_dispatch_guard_handoff = off(&c->native_host_dispatch_guard_handoff);
        L.host_dispatch_validation_handoff =
            off(&c->native_host_dispatch_validation_handoff);
        L.host_dispatch_validation_many_handoff =
            off(&c->native_host_dispatch_validation_many_handoff);
        L.host_dispatch_validation_region_handoff =
            off(&c->native_host_dispatch_validation_region_handoff);
        L.validation_load_pc = off(&c->native_validation_load_pc);
        L.validation_fault_handoff = off(&c->native_validation_fault_handoff);
        auto &vl = L.validator;
        vl.window = off(&c->host_mmu_window);
        vl.physical_pages = off(&c->host_mmu_physical_page);
        vl.context = off(&c->native_host_dispatch_context_aperture);
        vl.active_bank = off(&c->native_host_dispatch_active_bank);
        vl.eip = off(&c->regs.EIP);
        vl.slow = L.validation_fault_handoff;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (!c->code_page_state || !c->code_page_version) {
            fprintf(stderr, "[x86-native] validator layout built without code-page tables\n");
            abort();
        }
#endif
        vl.page_states = reinterpret_cast<uintptr_t>(c->code_page_state.get());
        vl.page_versions = reinterpret_cast<uintptr_t>(c->code_page_version.get());
        vl.rearm = reinterpret_cast<uintptr_t>(&h_validation_rearm);
        vl.rearm_many = reinterpret_cast<uintptr_t>(&h_validation_rearm_many);
        using DB = typename C::decoded_block;
        using DS = typename DB::overflow_source;
        static_assert(sizeof(DS) == 8);
        static_assert(sizeof(decltype(DB::extra_sources)) == sizeof(void *));
        vl.extra_sources = offsetof(DB, extra_sources);
        vl.region_pointer = offsetof(typename DB::cold_owner_data, region);
        vl.region_table = offsetof(typename C::decoded_region, validation);
        vl.extra_physical = offsetof(DS, physical); vl.extra_version = offsetof(DS, version);
        vl.extra_shift = 3;
        vl.valid = offsetof(DB, valid); vl.linear = offsetof(DB, start_linear);
        vl.bytes = offsetof(DB, byte_span); vl.pages = offsetof(DB, page_count);
        vl.page = offsetof(DB, page); vl.version = offsetof(DB, page_version);
        vl.hash = offsetof(DB, code_hash); vl.owner_rearm = offsetof(DB, host_dispatch_rearm);
        vl.chain = offsetof(DB, host_dispatch_validations) +
                   offsetof(host_dispatch_validation_chain, first);
        using VP = host_dispatch_validation_state;
        vl.next = offsetof(VP, next); vl.slot = offsetof(VP, slot);
        vl.entry = offsetof(VP, entry); vl.record_context = offsetof(VP, context);
        vl.record_linear = offsetof(VP, linear); vl.bank = offsetof(VP, bank);
        vl.primary_invalid = offsetof(VP, primary_invalid);
        vl.suffix_invalid = offsetof(VP, suffix_invalid);
        vl.record_rearm = offsetof(VP, rearm);
        vl.pc_resident = X86_JIT_PC_RESIDENT;
#endif
#endif
        L.cr3 = off(&c->regs.CR3);
        L.hread = off(&c->host_mmu_window);
#if defined(PC_CI_ONE_WINDOW)
        L.hwrite = L.hread;
#else
        L.hwrite = off(&c->host_mmu_write_window);
#endif
        L.hpara = off(&c->host_mmu_para_window);
        L.hflags = off(&c->host_mmu_mapping_flags);
        L.hperm = off(&c->host_mmu_permissions);
        L.hphys = off(&c->host_mmu_physical_page);
        L.code_state = off(&c->code_page_state);
        L.htable_refs = off(&c->host_mmu_table_refs);
        L.hfetch_a = off(&c->host_mmu_fetch_a);
        L.ci_raw_access = off(&c->cached_chain_host_mmu);
        L.hypercall_acceleration = off(&c->hypercall_acceleration.bytes[0]);
#if X86_JIT_GPR_PIN
#if !X86_JIT_X64_PIN
        L.boundary_source = off(&c->native_boundary_source);
        L.boundary_entry = off(&c->native_boundary_entry_eip);
#endif
        L.gpr_pins_live = off(&c->native_gpr_pins_live);
#endif
#if (defined(PC_CI_NATIVE_GPR_PIN) && defined(__aarch64__)) || defined(EMUSYNE_X64_PARA)
        L.fault_cycle_base = off(&c->native_fault_cycle_base);
#endif
        L.nsm = off(&c->native_state_mask);
        L.ccne = off(&c->cached_chain_next_event);
        L.ccfb = off(&c->cached_chain_fallback_deadline);
        L.ccdl = off(&c->cached_chain_deadline);
        L.clock_bias = off(&c->native_clock_bias);
        L.para_request = off(&c->native_para_exit_request);
        L.device_value = off(&c->native_device_value);
        L.guest_ts = off(&c->native_guest_ts);
        L.getter_linear = off(&c->native_getter_linear);
        L.getter_zero = off(&c->native_getter_zero);
        L.getter_nonzero = off(&c->native_getter_nonzero);
        L.getter_word = off(&c->native_getter_word);
        L.c_mxcsr = off(&c->native_c_mxcsr);
        L.string_count_upper = off(&c->native_string_count_upper);
        L.cs = off(&c->regs.CS);
        L.link_mode_key = off(&c->native_link_mode_key);
        L.srcs = off(&c->start_regs.CS);
        L.reo = off(&c->restart_eip_only);
        L.vbe = off(&c->d.virtual_block_end);
        L.d_acpl = off(&c->d.access_cpl);
#if defined(PC_CHURN_CENSUS)
        L.churn_seam_entry = off(&c->churn.seam_entry);
        L.churn_seam_release = off(&c->churn.seam_release);
        L.churn_seam_kind = off(&c->churn.seam_kind[0]);
#endif
        L.cbse = off(&c->cached_block_start_eip);
        L.d_reset = off(&c->d.virtual_block_end);
        L.d_cyc = off(&c->d.cyc);
        L.d_asize32 = off(&c->d.asize32);
        L.d_start_ip = off(&c->d.start_IP);
        L.sr_eip = off(&c->start_regs.EIP);
        L.sr_cs = off(&c->start_regs.CS);
        L.restart_eip_only = off(&c->restart_eip_only);
        L.settle_prefix = off(&c->native_settle_prefix);
        L.settle_dynamic = off(&c->native_settle_dynamic);
        L.fsw = off(&c->fpu.sw);
        L.fcw = off(&c->fpu.cw);
        L.ftop = off(&c->fpu.top);
        L.ftag = off(&c->fpu.tag[0]);
        L.fhost_rounding_applied = off(&c->fpu.host_rounding_applied);
        L.fhost_control_valid = off(&c->fpu.host_control_valid);
        L.fhost_control_pending = off(&c->fpu.host_control_pending);
        L.xmm = off(&c->xmm[0]);
        L.mxcsr = off(&c->mxcsr);
        L.fmmx = off(&c->fpu.mmx[0]);
        L.fmmx_raw_mask = off(&c->fpu.mmx_raw_mask);
        L.fst_raw = off(&c->fpu.st[0]);
        L.fnative_precision = off(&c->fpu.native_precision);
        L.fwide = off(&c->fpu.native_wide_mask);
        L.fst_d = off(&c->fpu.st_d[0]);
        L.fst_f = off(&c->fpu.st_f[0]);
#if defined(EMUSYNE_X64_PARA)
        L.host_x87_guest = off(&c->native_host_x87_guest[0]);
        L.host_x87_ambient = off(&c->native_host_x87_ambient[0]);
        L.host_x87_enabled = off(&c->native_host_x87_enabled);
        L.host_x87_dirty = off(&c->native_host_x87_dirty);
#endif
        L.rmw_direct_host = off(&c->native_rmw_direct_host);
        L.fopc = off(&c->fpu.opcode);
        L.fins_sel = off(&c->fpu.ins_sel);
        L.fins_off = off(&c->fpu.ins_off);
        L.fdata_sel = off(&c->fpu.data_sel);
        L.fdata_off = off(&c->fpu.data_off);
        L.f_vm = off(&c->regs.F.VM);
        L.ftop_adj = off(&c->native_top_adjust);
        L.nbp = off(&c->native_burst_prev);
        L.nbci = off(&c->native_burst_ci);
        L.nbci_cell = off(&c->native_burst_ci_cell);
        L.sse_cold_exit = off(&c->native_sse_cold_exit);
        L.burst_exit_reason = off(&c->native_burst_exit_reason);
        L.burst_exit_eip = off(&c->native_burst_exit_eip);
        L.dispatch_validation_owner = off(&c->native_dispatch_validation_owner);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        L.settled_cells = off(&c->cached_chain_settled_cells);
#endif
        L.settled_cycles = off(&c->cached_chain_settled_cycles);
        L.bail1 = off(&c->native_bail_once);
        for (u32 n = 0; n < 2; n++) {
            L.checked_source_start[n] = off(&c->native_checked_write_source_start[n]);
            L.checked_source_end[n] = off(&c->native_checked_write_source_end[n]);
        }
        L.checked_self_invalidated = off(&c->native_checked_write_self_invalidated);
        const u16 *sel[6] = {&c->regs.ES, &c->regs.CS, &c->regs.SS,
                             &c->regs.DS, &c->regs.FS, &c->regs.GS};
        for (u32 n = 0; n < 6; n++) L.segsel[n] = off(sel[n]);
        L.te_tag = off2(&c->tlb[0], &c->tlb[0].tag);
        L.te_user_tag = off2(&c->tlb[0], &c->tlb[0].user_tag);
        L.te_phys = off2(&c->tlb[0], &c->tlb[0].physical_page);
        L.te_host = off2(&c->tlb[0], &c->tlb[0].host_page);
        L.te_perm = off2(&c->tlb[0], &c->tlb[0].permissions);
        L.te_stride = static_cast<i64>(sizeof(tlb_entry));
        L.native_pointer = off(&c->native_pointer[0]);
        return L;
    }

    static i64 off2(const void *base, const void *p) {
        return static_cast<i64>(reinterpret_cast<const char *>(p) -
                                reinterpret_cast<const char *>(base));
    }
