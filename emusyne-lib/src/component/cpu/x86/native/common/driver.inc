    static i64 h_burst_step(void *cpu) {
        C *c = static_cast<C *>(cpu);
        // D8-D15 are callee-saved by AAPCS64.
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_BURST);
#endif
        const i64 next = static_cast<i64>(c->native_burst_step());
        if (next) {
            c->clear_access_cpl();
            c->clear_cached_instruction_transients();
            c->native_clock_bias = c->cycles - *c->cached_chain_master_cycles;
        }
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        const u32 hot = c->native_host_dispatch_user_key_valid ? 1u : 0u;
        (next ? S(c)->ccall_boundary_success[hot] : S(c)->ccall_boundary_exit[hot])++;
#endif
        return next;
    }
#if X86_JIT_SHARED_BOUNDARY
    static i64
    h_burst_step_shared(void *cpu, void *source, i64 source_eip) {
        C *c = static_cast<C *>(cpu);
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
        cprof(c, CPH_BURST);
#endif
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        const u32 input = !source
            ? (c->virtual_end() ? 0u : 1u)
            : c->native_dispatch_validation_owner ? 2u : 3u;
        const u32 input_eip = c->regs.EIP;
#endif
        const i64 next = static_cast<i64>(
            c->native_burst_step(source, static_cast<u32>(source_eip)));
        if (next) {
            c->clear_access_cpl();
            c->clear_cached_instruction_transients();
            c->native_clock_bias = c->cycles - *c->cached_chain_master_cycles;
        }
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        const u32 hot = c->native_host_dispatch_user_key_valid ? 1u : 0u;
        (next ? S(c)->ccall_boundary_success[hot] : S(c)->ccall_boundary_exit[hot])++;
        S(c)->ccall_boundary_input[input][next ? 1u : 0u]++;
        if (input == 3 && next && c->native_host_dispatch_aperture) {
            auto **slots = static_cast<void **>(c->native_host_dispatch_aperture);
            void *after = __atomic_load_n(&slots[input_eip], __ATOMIC_ACQUIRE);
            const u32 kind = after == c->native_host_dispatch_fallback ? 0u
                : after == reinterpret_cast<void *>(next)              ? 1u : 2u;
            S(c)->ccall_aperture_after[kind]++;
        }
#endif
        return next;
    }
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#if X86_JIT_X64_PIN
    static i64 h_x64_validate_owner(void *opaque, void *, i64) {
        auto *cpu = static_cast<C *>(opaque);
        auto *owner = static_cast<typename C::decoded_block *>(cpu->native_dispatch_validation_owner);
        if (owner && cpu->cached_dispatch_validate(*owner)) {
            cpu->native_dispatch_validation_owner = nullptr;
            auto **slots = static_cast<void **>(cpu->native_host_dispatch_aperture);
            return reinterpret_cast<i64>(__atomic_load_n(
                &slots[static_cast<u32>(cpu->segd[SEG_CS].base + cpu->regs.EIP)], __ATOMIC_ACQUIRE));
        }
        cpu->native_burst_ci = nullptr;
        cpu->native_burst_prev = nullptr;
        cpu->native_burst_exit_reason = 4;
        cpu->native_burst_exit_eip = cpu->regs.EIP;
        return 0;
    }
#endif
    static bool h_validation_rearm(void *cpu, u32 first, u32 second) {
        return static_cast<C *>(cpu)->host_mmu_rearm_code_pages(first, second);
    }

    static bool h_validation_rearm_many(void *cpu, void *owner) {
        return static_cast<C *>(cpu)->rearm_cached_block_sources(
            *static_cast<typename C::decoded_block *>(owner));
    }
#endif
    static void X86_PARA_C_ABI h_x64_x87_acquire(void *opaque) {
#if X86_JIT_X64_PIN
        auto *cpu = static_cast<C *>(opaque);
        const u16 cw = cpu->fpu.cw;
        const u8 wide = cpu->fpu.native_wide_mask;
        u32 mxcsr = 0;
        if constexpr (C::traits::isa_sse) mxcsr = cpu->mxcsr;
        if (!cpu->native_host_x87_dirty || !cpu->native_host_x87_commit()) abort();
        bool changed = cw != cpu->fpu.cw || wide != cpu->fpu.native_wide_mask;
        if constexpr (C::traits::isa_sse) changed |= mxcsr != cpu->mxcsr;
        if (changed) cpu->native_mask_refresh();
#else
#endif
    }

    static void X86_PARA_C_ABI h_x64_x87_release(void *opaque) {
#if X86_JIT_X64_PIN
        if (!static_cast<C *>(opaque)->native_host_x87_prepare()) abort();
#else
#endif
    }
    static void emit_x64_x87_ownership(x64::pinned_integer_artifact &a, state *st, bool acquire);
    static void *make_x64_flags_entry(MIR_context_t mc, state *st, void *target, bool indirect = false,
                                      bool native_flags = true);
    static void build_x64_flags_release(MIR_context_t mc, state *st);

    static void build_driver(C *c, state *st) {
        MIR_context_t mc = st->ctx;
        build_x64_flags_release(mc, st);
#if defined(__aarch64__) && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW) && \
    X86_JIT_GPR_PIN_CALLER && X86_JIT_FLAG_NZCV
        const auto validator_hash = make_native_span_hash(mc);
        size_t validator_bytes{};
        void *const validator = make_native_validator(mc, st->layout.validator, validator_hash,
                                                       &validator_bytes);
        if (!validator_hash.entry || !validator) abort();
#if defined(PC_CI_RUNTIME_PROFILES)
        record_profile_driver(st, validator, validator_bytes, {{0, PM_DRIVER_VALIDATION, 0}});
        record_profile_driver(st, validator_hash.entry, validator_hash.bytes,
                              {{0, PM_DRIVER_HASH, 0}});
#endif
        const auto validator_many_hash = make_native_span_hash(
            mc, true, st->layout.validator.window);
        size_t validator_many_bytes{};
        void *const validator_many = make_native_validator(
            mc, st->layout.validator, validator_many_hash, &validator_many_bytes, true);
        if (!validator_many_hash.entry || !validator_many) abort();
#if defined(PC_CI_RUNTIME_PROFILES)
        record_profile_driver(st, validator_many, validator_many_bytes,
                              {{0, PM_DRIVER_VALIDATION, 0}});
        record_profile_driver(st, validator_many_hash.entry, validator_many_hash.bytes,
                              {{0, PM_DRIVER_HASH, 0}});
#endif
        const auto validator_region_hash = make_native_region_hash(
            mc, st->layout.validator.window,
            st->layout.validator.eip, st->layout.validator.pc_resident);
        size_t validator_region_bytes{};
        void *const validator_region = make_native_validator(
            mc, st->layout.validator, validator_region_hash, &validator_region_bytes, true, true);
        if (!validator_region_hash.entry || !validator_region) abort();
#if defined(PC_CI_RUNTIME_PROFILES)
        record_profile_driver(st, validator_region, validator_region_bytes,
                              {{0, PM_DRIVER_VALIDATION, 0}});
        record_profile_driver(st, validator_region_hash.entry, validator_region_hash.bytes,
                              {{0, PM_DRIVER_HASH, 0}});
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH) && X86_JIT_SHARED_BOUNDARY
        if (st->host_dispatch) {
            c->native_host_dispatch_validation_handoff = validator;
            c->native_host_dispatch_validation_many_handoff = validator_many;
            c->native_host_dispatch_validation_region_handoff = validator_region;
            for (u32 n = 0; n < 4; ++n) {
                c->native_validation_load_pc[n] = validator_hash.load_pc[n];
                c->native_validation_load_pc[4 + n] = validator_many_hash.load_pc[n];
            }
            for (u32 n = 0; n < 2; ++n)
                c->native_validation_load_pc[8 + n] = validator_region_hash.load_pc[n];
        }
#endif
#endif
        if (install_shared_driver(st)) return;
#if defined(PC_CI_RUNTIME_PROFILES)
        std::vector<profile_marker> driver_profile_markers;
        machine_marker_sink driver_marker_sink{nullptr, &driver_profile_markers};
#endif
        MIR_item_t fi = emit_driver(mc, st, 0
#if defined(PC_CI_RUNTIME_PROFILES)
                                    , st->profile_map ? &driver_marker_sink : nullptr
#endif
                                    );
        MIR_load_module(mc, fi->module);
        MIR_link(mc, MIR_set_gen_interface, nullptr);
        st->driver = MIR_gen(mc, fi);
        dump_driver(fi->u.func->machine_code, fi->u.func->machine_code_len);
        note_code(st, st->driver, 0);
#if defined(PC_CI_RUNTIME_PROFILES)
        record_profile_driver(st, fi->u.func->machine_code, fi->u.func->machine_code_len,
                              std::move(driver_profile_markers));
#endif
    }

    static MIR_item_t emit_driver(MIR_context_t mc, state *st, u32 instance = 0,
                                  machine_marker_sink *marker_sink = nullptr) {
        const std::string suffix = instance ? "_" + std::to_string(instance) : std::string();
        MIR_module_t mod = MIR_new_module(mc, ("x86drvmod" + suffix).c_str());
        MIR_type_t rt = MIR_T_I64;
#if X86_JIT_SHARED_BOUNDARY
        MIR_item_t pstep = MIR_new_proto(mc, ("x86drvstep" + suffix).c_str(), 1, &rt, 3, MIR_T_P,
                                         "cpu", MIR_T_P, "source", MIR_T_I64, "source_eip");
#else
        MIR_item_t pstep = MIR_new_proto(mc, ("x86drvstep" + suffix).c_str(), 1, &rt, 1, MIR_T_P,
                                         "cpu");
#endif
        MIR_item_t fi = MIR_new_func(mc, ("x86driver" + suffix).c_str(), 0, nullptr, 2, MIR_T_P,
                                     "cpu", MIR_T_P, "entry");
        MIR_func_t fn = fi->u.func;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (marker_sink) {
            fn->machine_code_marker = &note_machine_marker;
            fn->machine_code_marker_data = marker_sink;
        }
#endif
        MIR_reg_t arg = MIR_reg(mc, "cpu", fn);
        MIR_reg_t earg = MIR_reg(mc, "entry", fn);
        MIR_reg_t gcpu = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gcpu", X86_JIT_HR_CPU);
#if X86_JIT_X64_PIN
        MIR_reg_t gret = MIR_new_func_reg(mc, fn, MIR_T_I64, "gret");
#else
        MIR_reg_t gret = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gret", X86_JIT_HR_RET);
#endif
#if X86_JIT_PC_RESIDENT
        MIR_reg_t gpc = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gpc", X86_JIT_HR_PC);
#endif
#if X86_JIT_X64_PIN || (X86_JIT_GPR_PIN && !X86_JIT_GPR_PIN_CALLER)
        MIR_reg_t gmask = MIR_new_func_reg(mc, fn, MIR_T_I64, "gmask");
#else
        MIR_reg_t gmask = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gmask", X86_JIT_HR_MASK);
#endif
        MIR_reg_t gbudget =
            MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gbudget", X86_JIT_HR_BUDGET);
#if X86_JIT_GPR_PIN
        static constexpr const char *ghr[8] = {
            X86_JIT_HR_G0, X86_JIT_HR_G1, X86_JIT_HR_G2, X86_JIT_HR_G3,
            X86_JIT_HR_G4, X86_JIT_HR_G5, X86_JIT_HR_G6, X86_JIT_HR_G7
        };
        MIR_reg_t gg[8]{};
        for (u32 n = 0; n < 8; n++) {
            char rn[8];
            snprintf(rn, sizeof rn, "gg%u", n);
            gg[n] = MIR_new_global_func_reg(mc, fn, MIR_T_I64, rn, ghr[n]);
        }
#elif X86_JIT_REGPIN_COUNT
        MIR_reg_t gg0 = MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gg0", X86_JIT_HR_G0);
#endif
#if X86_JIT_FLAG_NZCV
        MIR_reg_t fnzcv =
            MIR_new_global_func_reg(mc, fn, MIR_T_I64, "fnzcv", "r6");
#if X86_JIT_NZCV_AUX_RESIDENT
        MIR_reg_t faux =
            MIR_new_global_func_reg(mc, fn, MIR_T_I64, "faux", "r12");
#endif
#endif
#if X86_JIT_SHARED_BOUNDARY
#if X86_JIT_GPR_PIN && !X86_JIT_GPR_PIN_CALLER
        MIR_reg_t gsource = MIR_new_func_reg(mc, fn, MIR_T_I64, "gsource");
        MIR_reg_t gentry = MIR_new_func_reg(mc, fn, MIR_T_I64, "gentry");
#else
#if X86_JIT_X64_PIN
        MIR_reg_t gsource = MIR_new_func_reg(mc, fn, MIR_T_I64, "gsource");
#else
        MIR_reg_t gsource =
            MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gsource", X86_JIT_HR_SOURCE);
#endif
        MIR_reg_t gentry =
            MIR_new_global_func_reg(mc, fn, MIR_T_I64, "gentry", X86_JIT_HR_ENTRY);
#endif
#endif
        MIR_reg_t t = MIR_new_func_reg(mc, fn, MIR_T_I64, "t");
#if defined(__aarch64__)
        {
            for (u32 n = 19; n <= 28; ++n) {
                char name[32], reg[8];
                snprintf(name, sizeof name, "chain_scratch_%u", n);
                snprintf(reg, sizeof reg, "r%u", n);
                (void)MIR_new_global_func_reg(mc, fn, MIR_T_I64, name, reg);
            }
            for (u32 n = 8; n <= 15; ++n) {
                char name[32], reg[8];
                snprintf(name, sizeof name, "chain_simd_scratch_%u", n);
                snprintf(reg, sizeof reg, "v%u", n);
                (void)MIR_new_global_func_reg(mc, fn, MIR_T_D, name, reg);
            }
        }
#endif
        MIR_reg_t t2 = MIR_new_func_reg(mc, fn, MIR_T_I64, "t2");
        MIR_reg_t t3 = MIR_new_func_reg(mc, fn, MIR_T_I64, "t3");
        MIR_reg_t t4 = MIR_new_func_reg(mc, fn, MIR_T_I64, "t4");
        MIR_reg_t t5 = MIR_new_func_reg(mc, fn, MIR_T_I64, "t5");
        MIR_reg_t tfn = MIR_new_func_reg(mc, fn, MIR_T_I64, "tfn");
        MIR_label_t Lloop = MIR_new_label(mc), Lret = MIR_new_label(mc);
#if X86_JIT_SHARED_BOUNDARY
        MIR_label_t Lcall = MIR_new_label(mc), Lcall_published = MIR_new_label(mc);
        MIR_label_t Lscheduled_exit = MIR_new_label(mc);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        MIR_label_t Lhost_fallback = MIR_new_label(mc);
        MIR_label_t Lowner_ci = MIR_new_label(mc);
        MIR_label_t Lowner_validate = MIR_new_label(mc);
        MIR_label_t Lnative_guard_ci = MIR_new_label(mc);
#if X86_JIT_X64_PIN
        MIR_label_t Lcall_reload = MIR_new_label(mc);
        MIR_label_t Lcompile_exit = MIR_new_label(mc);
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        MIR_label_t Lfldcw_boundary = MIR_new_label(mc);
        MIR_label_t Lhost_dispatch = MIR_new_label(mc);
#endif
#endif
#endif
        const auto AP = [&](MIR_insn_t in) {
#if X86_JIT_X64_PIN
            if (st->x64_flags_release && in->code == MIR_MOV && in->ops[0].mode == MIR_OP_MEM &&
               in->ops[0].u.mem.base == gcpu) {
                const i64 offsets[]{st->layout.host_dispatch_resolver, st->layout.host_dispatch_owner_handoff,
                    st->layout.host_dispatch_guard_handoff, st->layout.host_dispatch_validation_handoff,
                    st->layout.host_dispatch_validation_many_handoff, st->layout.host_dispatch_validation_region_handoff,
                    st->layout.host_dispatch_dynamic_boundary, st->layout.host_dispatch_forced_boundary
#if defined(PC_CI_NATIVE_HOST_DISPATCH_COMPANION)
                    , st->layout.host_dispatch_ci_thunk
#endif
                };
                for (u32 n = 0; n < std::size(offsets); ++n) if (in->ops[0].u.mem.disp == offsets[n]) {
                    auto *slot = &st->x64_driver_labels[n];
                    MIR_append_insn(mc, fi, MIR_new_insn(mc, MIR_MOV, MIR_new_reg_op(mc, tfn),
                        MIR_new_int_op(mc, reinterpret_cast<i64>(slot))));
                    MIR_append_insn(mc, fi, MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_I64, 0, tfn, 0, 1), in->ops[1]));
                    in->ops[1] = MIR_new_int_op(mc, reinterpret_cast<i64>(make_x64_flags_entry(mc, st, slot, true)));
                    break;
                }
            }
            if (in->code == MIR_JMPI) {
                MIR_append_insn(mc, fi, MIR_new_insn(mc, MIR_MOV, MIR_new_reg_op(mc, gentry), in->ops[0]));
                in->ops[0] = MIR_new_reg_op(mc, gentry);
                if (st->x64_flags_release) {
                    MIR_op_t live = MIR_new_reg_op(mc, gentry);
                    MIR_append_insn(mc, fi, MIR_new_insn_arr(mc, MIR_USE, 1, &live));
                    MIR_append_insn(mc, fi, MIR_new_insn(mc, MIR_MOV, MIR_new_reg_op(mc, tfn),
                        MIR_new_int_op(mc, reinterpret_cast<i64>(st->x64_flags_release))));
                    in->ops[0] = MIR_new_reg_op(mc, tfn);
                }
            }
#endif
            MIR_append_insn(mc, fi, in);
        };
        const auto R = [&](MIR_reg_t x) { return MIR_new_reg_op(mc, x); };
        const auto CPU = [&](MIR_type_t type, i64 offset) {
            return MIR_new_mem_op(mc, type, offset, gcpu, 0, 1);
        };
        const auto publish_master = [&]() {
            AP(MIR_new_insn(mc, MIR_MOV, R(t2), CPU(MIR_T_I64, st->layout.ccdl)));
            AP(MIR_new_insn(mc, MIR_ADD, R(t2), R(t2), R(gbudget)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t3), CPU(MIR_T_I64, st->layout.ccmc)));
            AP(MIR_new_insn(mc, MIR_MOV, MIR_new_mem_op(mc, MIR_T_I64, 0, t3, 0, 1), R(t2)));
        };
        const auto publish_boundary_cycles = [&]() {
            AP(MIR_new_insn(mc, MIR_MOV, R(t2), CPU(MIR_T_I64, st->layout.ccdl)));
            AP(MIR_new_insn(mc, MIR_ADD, R(t2), R(t2), R(gbudget)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t3), CPU(MIR_T_I64, st->layout.clock_bias)));
            AP(MIR_new_insn(mc, MIR_ADD, R(t2), R(t2), R(t3)));
            AP(MIR_new_insn(mc, MIR_MOV, CPU(MIR_T_I64, st->layout.cycles), R(t2)));
        };
        const auto reload_budget = [&]() {
            AP(MIR_new_insn(mc, MIR_MOV, R(t3), CPU(MIR_T_I64, st->layout.ccmc)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t3), MIR_new_mem_op(mc, MIR_T_I64, 0, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t2), CPU(MIR_T_I64, st->layout.ccdl)));
            AP(MIR_new_insn(mc, MIR_SUB, R(gbudget), R(t3), R(t2)));
        };
#if defined(PC_CI_RUNTIME_PROFILES)
        const auto PM = [&](u32 kind, u32 index = 0) {
            if (!st->profile_map) return;
            const u64 id = PROFILE_MARKER_BIT | (static_cast<u64>(kind) << 32) | index;
            MIR_op_t ops[] = {MIR_new_int_op(mc, static_cast<i64>(MIR_USE_PROFILE_MARKER)),
                              MIR_new_int_op(mc, static_cast<i64>(id))};
            AP(MIR_new_insn_arr(mc, MIR_USE, 2, ops));
        };
#endif

#if X86_JIT_FLAG_NZCV
        const auto load_nzcv_bank = [&]() {
            AP(MIR_new_insn(mc, MIR_MOV, R(fnzcv),
                            MIR_new_mem_op(mc, MIR_T_U32, st->layout.f_nzcv, gcpu, 0, 1)));
#if X86_JIT_NZCV_AUX_RESIDENT
            AP(MIR_new_insn(mc, MIR_MOV, R(faux),
                            MIR_new_mem_op(mc, MIR_T_U16, st->layout.f_pa, gcpu, 0, 1)));
#endif
        };
        const auto store_nzcv_bank = [&]() {
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_U32, st->layout.f_nzcv, gcpu, 0, 1),
                            R(fnzcv)));
#if X86_JIT_NZCV_AUX_RESIDENT
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_U16, st->layout.f_pa, gcpu, 0, 1), R(faux)));
#endif
        };
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_ENTRY);
#endif
        AP(MIR_new_insn(mc, MIR_MOV, R(gcpu), R(arg)));
#if defined(PC_CI_NATIVE_HOST_DISPATCH) && X86_JIT_SHARED_BOUNDARY
        if (st->host_dispatch) {
            AP(MIR_new_insn(mc, MIR_LADDR, R(t), MIR_new_label_op(mc,
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                                                                  Lhost_fallback
#else
                                                                  Lcall
#endif
                                                                  )));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64,
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
                                           st->layout.host_dispatch_resolver, gcpu, 0, 1),
#else
                                           st->layout.host_dispatch_fallback, gcpu, 0, 1),
#endif
                            R(t)));
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            AP(MIR_new_insn(mc, MIR_LADDR, R(t), MIR_new_label_op(mc, Lowner_ci)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64,
                                           st->layout.host_dispatch_owner_handoff,
                                           gcpu, 0, 1),
                            R(t)));
            AP(MIR_new_insn(mc, MIR_LADDR, R(t),
                            MIR_new_label_op(mc, Lnative_guard_ci)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64,
                                           st->layout.host_dispatch_guard_handoff,
                                           gcpu, 0, 1),
                            R(t)));
            AP(MIR_new_insn(mc, MIR_LADDR, R(t),
                            MIR_new_label_op(mc, Lowner_validate)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64, st->layout.validation_fault_handoff,
                                           gcpu, 0, 1), R(t)));
#if !defined(__aarch64__) || !X86_JIT_GPR_PIN_CALLER || !X86_JIT_FLAG_NZCV
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64,
                                           st->layout.host_dispatch_validation_many_handoff,
                                           gcpu, 0, 1), R(t)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64,
                                           st->layout.host_dispatch_validation_region_handoff,
                                           gcpu, 0, 1), R(t)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64,
                                           st->layout.host_dispatch_validation_handoff,
                                           gcpu, 0, 1),
                            R(t)));
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            AP(MIR_new_insn(mc, MIR_LADDR, R(t), MIR_new_label_op(mc, Lfldcw_boundary)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64,
                                           st->layout.host_dispatch_dynamic_boundary,
                                           gcpu, 0, 1),
                            R(t)));
            AP(MIR_new_insn(mc, MIR_LADDR, R(t), MIR_new_label_op(mc, Lret)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64,
                                           st->layout.host_dispatch_forced_boundary,
                                           gcpu, 0, 1),
                            R(t)));
#endif
#endif
        }
#endif
#if X86_JIT_PC_RESIDENT
        AP(MIR_new_insn(mc, MIR_MOV, R(gpc),
                        MIR_new_mem_op(mc, MIR_T_U32, st->layout.eip, gcpu, 0, 1)));
#endif
#if X86_JIT_GPR_PIN
        for (u32 n = 0; n < 8; n++)
            AP(MIR_new_insn(mc, MIR_MOV, R(gg[n]),
                            MIR_new_mem_op(mc, MIR_T_I32, st->layout.reg[n], gcpu, 0, 1)));
#elif X86_JIT_REGPIN_COUNT
        AP(MIR_new_insn(mc, MIR_MOV, R(gg0),
                        MIR_new_mem_op(mc, MIR_T_I32, st->layout.reg[0], gcpu, 0, 1)));
#endif
#if X86_JIT_FLAG_NZCV
        load_nzcv_bank();
#endif
#if !X86_JIT_GPR_PIN || X86_JIT_GPR_PIN_CALLER
        AP(MIR_new_insn(mc, MIR_MOV, R(gmask),
                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.nsm, gcpu, 0, 1)));
#endif
        reload_budget();
        AP(MIR_new_insn(mc, MIR_LADDR, R(t), MIR_new_label_op(mc, Lloop)));
        AP(MIR_new_insn(mc, MIR_MOV, R(gret), R(t)));
#if X86_JIT_X64_PIN
        AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                        MIR_new_int_op(mc, reinterpret_cast<i64>(&st->driver_cold_resume))));
        if (st->x64_flags_release) {
            AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                MIR_new_int_op(mc, reinterpret_cast<i64>(&st->x64_raw_canonical_resume))));
            AP(MIR_new_insn(mc, MIR_MOV, MIR_new_mem_op(mc, MIR_T_I64, 0, tfn, 0, 1), R(t)));
            st->x64_canonical_resume = make_x64_flags_entry(mc, st, &st->x64_raw_canonical_resume, true, false);
            const auto native_resume = make_x64_flags_entry(mc, st, &st->x64_raw_canonical_resume, true);
            AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                MIR_new_int_op(mc, reinterpret_cast<i64>(&st->driver_cold_resume))));
            AP(MIR_new_insn(mc, MIR_MOV, MIR_new_mem_op(mc, MIR_T_I64, 0, tfn, 0, 1),
                MIR_new_int_op(mc, reinterpret_cast<i64>(native_resume))));
        } else {
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64, 0, tfn, 0, 1), R(t)));
        }
#endif
#if X86_JIT_PC_RESIDENT
        { MIR_op_t op = R(gpc); AP(MIR_new_insn_arr(mc, MIR_USE, 1, &op)); }
#endif
        AP(MIR_new_insn(mc, MIR_JMPI, R(earg)));
        AP(Lloop);
#if X86_JIT_X64_PIN
        AP(MIR_new_insn(mc, MIR_MOV, R(gsource), MIR_new_int_op(mc, 0)));
        AP(MIR_new_insn(mc, MIR_MOV, R(gmask), MIR_new_mem_op(mc, MIR_T_I64, st->layout.nsm, gcpu, 0, 1)));
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_RESUME);
#endif
#if X86_JIT_GPR_PIN && !X86_JIT_GPR_PIN_CALLER
        AP(MIR_new_insn(mc, MIR_MOV, R(gsource),
                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.boundary_source, gcpu, 0, 1)));
        AP(MIR_new_insn(mc, MIR_MOV, R(gentry),
                        MIR_new_mem_op(mc, MIR_T_U32, st->layout.boundary_entry, gcpu, 0, 1)));
        AP(MIR_new_insn(mc, MIR_MOV, R(gmask),
                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.nsm, gcpu, 0, 1)));
#endif
#if X86_JIT_SHARED_BOUNDARY
        AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Lcall_published), R(gsource),
                        MIR_new_int_op(mc, 0)));
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_DEADLINE);
#endif
        AP(MIR_new_insn(mc, MIR_BGE, MIR_new_label_op(mc, Lscheduled_exit), R(gbudget),
                        MIR_new_int_op(mc, 0)));
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        AP(MIR_new_insn(mc, MIR_MOV, R(t), CPU(MIR_T_I64, st->layout.ccdl)));
        AP(MIR_new_insn(mc, MIR_ADD, R(t), R(t), R(gbudget)));
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st->boundary_diagnostics.force_every_boundary) {
            AP(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, Lcall)));
        } else if (const auto &window = st->boundary_diagnostics.force_window) {
            MIR_label_t outside = MIR_new_label(mc);
            AP(MIR_new_insn(mc, MIR_UBLT, MIR_new_label_op(mc, outside), R(t),
                            MIR_new_int_op(mc, window->first)));
            AP(MIR_new_insn(mc, MIR_UBLE, MIR_new_label_op(mc, Lcall), R(t),
                            MIR_new_int_op(mc, window->last)));
            AP(outside);
        }
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st->diagnostics.replay.enabled) {
            AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                            MIR_new_mem_op(mc, MIR_T_U8,
                                           st->layout.lockstep_single_artifact, gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lcall), R(t2),
                            MIR_new_int_op(mc, 0)));
        }
#endif

#if X86_JIT_PC_RESIDENT
        AP(MIR_new_insn(mc, MIR_MOV, R(t4), R(gpc)));
#else
        AP(MIR_new_insn(mc, MIR_MOV, R(t4),
                        MIR_new_mem_op(mc, MIR_T_U32, st->layout.eip, gcpu, 0, 1)));
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if (!st->host_dispatch_only) {
#endif
        native_block probe{};
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_RETSTACK);
#endif
        {
            MIR_label_t Lrs_notret = MIR_new_label(mc), Lrs_edges = MIR_new_label(mc);
            MIR_label_t Lrs_fill = MIR_new_label(mc);
            const i64 o_rsret = off2(&probe, &probe.rs_ret);
            const i64 o_rscall = off2(&probe, &probe.rs_call);
            const i64 o_rsft = off2(&probe, &probe.rs_fallthrough);
            const i64 o_reip = off2(&probe, &probe.redge_eip);
            const i64 o_rreq = off2(&probe, &probe.redge_req);
            const i64 o_ragen = off2(&probe, &probe.redge_agen);
            const i64 o_rvp = off2(&probe, &probe.owner_vp);
            const i64 o_rvv = off2(&probe, &probe.redge_vv);
            const i64 o_rent = off2(&probe, &probe.redge_entry);
            AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                            MIR_new_mem_op(mc, MIR_T_U8, o_rsret, gsource, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Lrs_notret), R(t2),
                            MIR_new_int_op(mc, 0)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t5),
                            MIR_new_mem_op(mc, MIR_T_U32, st->layout.rsp, gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Lrs_edges), R(t5),
                            MIR_new_int_op(mc, 0)));
            AP(MIR_new_insn(mc, MIR_SUB, R(t5), R(t5), MIR_new_int_op(mc, 1)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_U32, st->layout.rsp, gcpu, 0, 1), R(t5)));
            AP(MIR_new_insn(mc, MIR_AND, R(t3), R(t5),
                            MIR_new_int_op(mc, C::NATIVE_RET_STACK - 1)));
            AP(MIR_new_insn(mc, MIR_LSH, R(t3), R(t3), MIR_new_int_op(mc, 4)));
            AP(MIR_new_insn(mc, MIR_ADD, R(t3), R(t3), R(gcpu)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t5),
                            MIR_new_mem_op(mc, MIR_T_I64, st->layout.rstack, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lrs_edges), R(t5), R(t4)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t3),
                            MIR_new_mem_op(mc, MIR_T_I64, st->layout.rstack + 8, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t5),
                            MIR_new_mem_op(mc, MIR_T_I64, o_rent, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Lrs_fill), R(t5),
                            MIR_new_int_op(mc, 0)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                            MIR_new_mem_op(mc, MIR_T_U32, o_reip, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_XOR, R(t2), R(t2), R(t4)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t),
                            MIR_new_mem_op(mc, MIR_T_I64, o_rreq, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_AND, R(t), R(t), R(gmask)));
            AP(MIR_new_insn(mc, MIR_OR, R(t2), R(t2), R(t)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t),
                            MIR_new_mem_op(mc, MIR_T_I64, o_ragen, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                            MIR_new_mem_op(mc, MIR_T_I64, st->layout.fetchagen, gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_XOR, R(t), R(t), R(tfn)));
            AP(MIR_new_insn(mc, MIR_OR, R(t2), R(t2), R(t)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t),
                            MIR_new_mem_op(mc, MIR_T_I64, o_rvp, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t), MIR_new_mem_op(mc, MIR_T_U32, 0, t, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                            MIR_new_mem_op(mc, MIR_T_U32, o_rvv, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_XOR, R(t), R(t), R(tfn)));
            AP(MIR_new_insn(mc, MIR_OR, R(t2), R(t2), R(t)));
            AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lrs_edges), R(t2),
                            MIR_new_int_op(mc, 0)));
            AP(MIR_new_insn(mc, MIR_JMPI, R(t5)));
            AP(Lrs_fill);
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64, st->layout.rfill_rec, gcpu, 0, 1),
                            R(t3)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_U32, st->layout.rfill_eip, gcpu, 0, 1),
                            R(t4)));
            AP(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, Lrs_edges)));
            AP(Lrs_notret);
            AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                            MIR_new_mem_op(mc, MIR_T_U8, o_rscall, gsource, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Lrs_edges), R(t2),
                            MIR_new_int_op(mc, 0)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t5),
                            MIR_new_mem_op(mc, MIR_T_U32, st->layout.rsp, gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_AND, R(t3), R(t5),
                            MIR_new_int_op(mc, C::NATIVE_RET_STACK - 1)));
            AP(MIR_new_insn(mc, MIR_LSH, R(t3), R(t3), MIR_new_int_op(mc, 4)));
            AP(MIR_new_insn(mc, MIR_ADD, R(t3), R(t3), R(gcpu)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                            MIR_new_mem_op(mc, MIR_T_U32, o_rsft, gsource, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64, st->layout.rstack, t3, 0, 1), R(t2)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I64, st->layout.rstack + 8, t3, 0, 1),
                            R(gsource)));
            AP(MIR_new_insn(mc, MIR_ADD, R(t5), R(t5), MIR_new_int_op(mc, 1)));
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_U32, st->layout.rsp, gcpu, 0, 1), R(t5)));
            AP(Lrs_edges);
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_EDGE);
#endif
        MIR_label_t Ledges_done = MIR_new_label(mc);
        const i64 o_edge_agen = off2(&probe, &probe.edge_agen);
        AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                        MIR_new_mem_op(mc, MIR_T_U64, o_edge_agen, gsource, 0, 1)));
        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                        MIR_new_mem_op(mc, MIR_T_U64, st->layout.fetchagen, gcpu, 0, 1)));
        AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Ledges_done), R(t2), R(t)));
        for (u32 slot = 0; slot < 2; slot++) {
            MIR_label_t Lnext = MIR_new_label(mc);
            const i64 oe = off2(&probe, &probe.edge_entry[slot]);
            const i64 oi = off2(&probe, &probe.edge_eip[slot]);
            const i64 orq = off2(&probe, &probe.edge_req[slot]);
            const i64 ovp = off2(&probe, &probe.owner_vp);
            const i64 ovv = off2(&probe, &probe.edge_vv[slot]);
            AP(MIR_new_insn(mc, MIR_MOV, R(t3),
                            MIR_new_mem_op(mc, MIR_T_I64, oe, gsource, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Lnext), R(t3),
                            MIR_new_int_op(mc, 0)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                            MIR_new_mem_op(mc, MIR_T_U32, oi, gsource, 0, 1)));
            AP(MIR_new_insn(mc, MIR_XOR, R(t2), R(t2), R(t4)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t5),
                            MIR_new_mem_op(mc, MIR_T_I64, orq, gsource, 0, 1)));
            AP(MIR_new_insn(mc, MIR_AND, R(t5), R(t5), R(gmask)));
            AP(MIR_new_insn(mc, MIR_OR, R(t2), R(t2), R(t5)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t5),
                            MIR_new_mem_op(mc, MIR_T_I64, ovp, gsource, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t5), MIR_new_mem_op(mc, MIR_T_U32, 0, t5, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t),
                            MIR_new_mem_op(mc, MIR_T_U32, ovv, gsource, 0, 1)));
            AP(MIR_new_insn(mc, MIR_XOR, R(t5), R(t5), R(t)));
            AP(MIR_new_insn(mc, MIR_OR, R(t2), R(t2), R(t5)));
            AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lnext), R(t2),
                            MIR_new_int_op(mc, 0)));
            AP(MIR_new_insn(mc, MIR_JMPI, R(t3)));
            AP(Lnext);
        }
        AP(Ledges_done);
        if (st->linkcache) {
#if defined(PC_CI_RUNTIME_PROFILES)
            PM(PM_DRIVER_L1);
#endif
            MIR_label_t Llc_miss = MIR_new_label(mc);
            link_cache_entry eprobe{};
            const i64 o_eip = off2(&eprobe, &eprobe.eip);
            const i64 o_mode_key = off2(&eprobe, &eprobe.mode_key);
            const i64 o_tphys = off2(&eprobe, &eprobe.tphys);
            const i64 o_req = off2(&eprobe, &eprobe.req);
            const i64 o_vv = off2(&eprobe, &eprobe.vv);
            const i64 o_agen = off2(&eprobe, &eprobe.agen);
            const i64 o_entry = off2(&eprobe, &eprobe.entry);
            AP(MIR_new_insn(mc, MIR_MOV, R(t3),
                            MIR_new_mem_op(mc, MIR_T_I64, st->layout.lcache, gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Llc_miss), R(t3),
                            MIR_new_int_op(mc, 0)));
            AP(MIR_new_insn(mc, MIR_URSH, R(t2), R(t4), MIR_new_int_op(mc, 2)));
            AP(MIR_new_insn(mc, MIR_AND, R(t2), R(t2),
                            MIR_new_int_op(mc, st->lc_entries / st->lc_assoc - 1)));
            AP(MIR_new_insn(mc, MIR_MUL, R(t2), R(t2),
                            MIR_new_int_op(mc, st->lc_assoc * sizeof(link_cache_entry))));
            AP(MIR_new_insn(mc, MIR_ADD, R(t3), R(t3), R(t2)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t2), MIR_new_mem_op(mc, MIR_T_U32, o_eip, t3, 0, 1)));
            if (st->lc_assoc == 2) {
                MIR_label_t Lway = MIR_new_label(mc);
                AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Lway), R(t2), R(t4)));
                AP(MIR_new_insn(mc, MIR_ADD, R(t3), R(t3),
                                MIR_new_int_op(mc, sizeof(link_cache_entry))));
                AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                                MIR_new_mem_op(mc, MIR_T_U32, o_eip, t3, 0, 1)));
                AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Llc_miss), R(t2), R(t4)));
                AP(Lway);
            } else {
                AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Llc_miss), R(t2), R(t4)));
            }
            AP(MIR_new_insn(mc, MIR_MOV, R(t2), MIR_new_mem_op(mc, MIR_T_U64, o_mode_key, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t5),
                            MIR_new_mem_op(mc, MIR_T_U64, st->layout.link_mode_key, gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Llc_miss), R(t2), R(t5)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t5), MIR_new_mem_op(mc, MIR_T_I64, o_entry, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Llc_miss), R(t5),
                            MIR_new_int_op(mc, 0)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                            MIR_new_mem_op(mc, MIR_T_U64, o_agen, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t),
                            MIR_new_mem_op(mc, MIR_T_U64, st->layout.fetchagen, gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Llc_miss), R(t2), R(t)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t4),
                            MIR_new_mem_op(mc, MIR_T_U32, o_tphys, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t2), MIR_new_mem_op(mc, MIR_T_I64, o_req, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_AND, R(t2), R(t2), R(gmask)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t),
                            MIR_new_mem_op(mc, MIR_T_I64,
                                           st->layout.native_pointer + NP_CPV * sizeof(void *),
                                           gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t), MIR_new_mem_op(mc, MIR_T_U32, 0, t, t4, 4)));
            AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                            MIR_new_mem_op(mc, MIR_T_U32, o_vv, t3, 0, 1)));
            AP(MIR_new_insn(mc, MIR_XOR, R(t), R(t), R(tfn)));
            AP(MIR_new_insn(mc, MIR_OR, R(t2), R(t2), R(t)));
            AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Llc_miss), R(t2),
                            MIR_new_int_op(mc, 0)));
            AP(MIR_new_insn(mc, MIR_JMPI, R(t5)));
            AP(Llc_miss);
            if (st->slowlink && st->slcache) {
#if defined(PC_CI_RUNTIME_PROFILES)
                PM(PM_DRIVER_L2);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
                const auto emit_counter = [&](u64 *counter) {
                    AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                                    MIR_new_int_op(mc, reinterpret_cast<i64>(counter))));
                    AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                    MIR_new_mem_op(mc, MIR_T_U64, 0, t2, 0, 1)));
                    AP(MIR_new_insn(mc, MIR_ADD, R(t), R(t), MIR_new_int_op(mc, 1)));
                    AP(MIR_new_insn(mc, MIR_MOV,
                                    MIR_new_mem_op(mc, MIR_T_U64, 0, t2, 0, 1), R(t)));
                };
#endif
                AP(MIR_new_insn(mc, MIR_MOV, R(t3),
                                MIR_new_mem_op(mc, MIR_T_I64, st->layout.slcache, gcpu, 0, 1)));
                AP(MIR_new_insn(mc, MIR_URSH, R(t2), R(t4), MIR_new_int_op(mc, 2)));
                AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                MIR_new_mem_op(mc, MIR_T_U64, st->layout.fetchagen,
                                               gcpu, 0, 1)));
                AP(MIR_new_insn(mc, MIR_XOR, R(t2), R(t2), R(t)));
                AP(MIR_new_insn(mc, MIR_URSH, R(tfn), R(t), MIR_new_int_op(mc, 32)));
                AP(MIR_new_insn(mc, MIR_XOR, R(t2), R(t2), R(tfn)));
                AP(MIR_new_insn(mc, MIR_AND, R(t2), R(t2),
                                MIR_new_int_op(mc, st->sl_entries / st->sl_assoc - 1)));
                AP(MIR_new_insn(mc, MIR_MUL, R(t2), R(t2),
                                MIR_new_int_op(mc,
                                               st->sl_assoc * sizeof(link_cache_entry))));
                AP(MIR_new_insn(mc, MIR_ADD, R(t3), R(t3), R(t2)));
                for (u32 way = 0; way < st->sl_assoc; way++) {
#if defined(PC_CI_RUNTIME_PROFILES)
                    PM(PM_DRIVER_L2_WAY, way);
#endif
                    MIR_label_t Lnext = MIR_new_label(mc);
                    const i64 woff = static_cast<i64>(way * sizeof(link_cache_entry));
                    AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                                    MIR_new_mem_op(mc, MIR_T_U32, woff + o_eip,
                                                   t3, 0, 1)));
                    AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lnext), R(t2), R(t4)));
                    AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                                    MIR_new_mem_op(mc, MIR_T_U64, woff + o_mode_key,
                                                   t3, 0, 1)));
                    AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                                    MIR_new_mem_op(mc, MIR_T_U64, st->layout.link_mode_key,
                                                   gcpu, 0, 1)));
                    AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lnext), R(t2), R(tfn)));
                    AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                                    MIR_new_mem_op(mc, MIR_T_U64, woff + o_agen,
                                                   t3, 0, 1)));
                    AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                    MIR_new_mem_op(mc, MIR_T_U64, st->layout.fetchagen,
                                                   gcpu, 0, 1)));
                    AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lnext), R(t2), R(t)));
                    AP(MIR_new_insn(mc, MIR_MOV, R(t5),
                                    MIR_new_mem_op(mc, MIR_T_I64, woff + o_entry,
                                                   t3, 0, 1)));
                    AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Lnext), R(t5),
                                    MIR_new_int_op(mc, 0)));
                    AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                                    MIR_new_mem_op(mc, MIR_T_U64, woff + o_req,
                                                   t3, 0, 1)));
                    AP(MIR_new_insn(mc, MIR_AND, R(t2), R(t2), R(gmask)));
                    AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                                    MIR_new_mem_op(mc, MIR_T_I64,
                                        st->layout.native_pointer + NP_CPV * sizeof(void *),
                                        gcpu, 0, 1)));
                    AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                    MIR_new_mem_op(mc, MIR_T_U32, woff + o_tphys,
                                                   t3, 0, 1)));
                    AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                                    MIR_new_mem_op(mc, MIR_T_U32, 0, tfn, t, 4)));
                    AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                    MIR_new_mem_op(mc, MIR_T_U32, woff + o_vv,
                                                   t3, 0, 1)));
                    AP(MIR_new_insn(mc, MIR_XOR, R(tfn), R(tfn), R(t)));
                    AP(MIR_new_insn(mc, MIR_OR, R(t2), R(t2), R(tfn)));
                    AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lnext), R(t2),
                                    MIR_new_int_op(mc, 0)));
                    if (st->sl_refill) {
#if defined(PC_CI_RUNTIME_PROFILES)
                        PM(PM_DRIVER_L2_REFILL, way);
#endif
                        AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.lcache,
                                                       gcpu, 0, 1)));
                        AP(MIR_new_insn(mc, MIR_URSH, R(t), R(t4), MIR_new_int_op(mc, 2)));
                        AP(MIR_new_insn(mc, MIR_AND, R(t), R(t),
                                        MIR_new_int_op(mc,
                                            st->lc_entries / st->lc_assoc - 1)));
                        AP(MIR_new_insn(mc, MIR_MUL, R(t), R(t),
                                        MIR_new_int_op(mc,
                                            st->lc_assoc * sizeof(link_cache_entry))));
                        AP(MIR_new_insn(mc, MIR_ADD, R(t2), R(t2), R(t)));
                        if (st->lc_assoc == 2) {
                            const i64 way1 = sizeof(link_cache_entry);
                            AP(MIR_new_insn(mc, MIR_MOV,
                                            MIR_new_mem_op(mc, MIR_T_I64,
                                                way1 + o_entry, t2, 0, 1),
                                            MIR_new_int_op(mc, 0)));
                            for (const auto [type, off] : {
                                     std::pair{MIR_T_U32, o_eip},
                                     std::pair{MIR_T_U64, o_mode_key},
                                     std::pair{MIR_T_U32, o_tphys},
                                     std::pair{MIR_T_U64, o_req},
                                     std::pair{MIR_T_U32, o_vv},
                                     std::pair{MIR_T_U64, o_agen}}) {
                                AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                                MIR_new_mem_op(mc, type, off, t2, 0, 1)));
                                AP(MIR_new_insn(mc, MIR_MOV,
                                                MIR_new_mem_op(mc, type, way1 + off,
                                                               t2, 0, 1), R(t)));
                            }
                            AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                            MIR_new_mem_op(mc, MIR_T_I64,
                                                o_entry, t2, 0, 1)));
                            AP(MIR_new_insn(mc, MIR_MOV,
                                            MIR_new_mem_op(mc, MIR_T_I64,
                                                way1 + o_entry, t2, 0, 1), R(t)));
                        }
                        AP(MIR_new_insn(mc, MIR_MOV,
                                        MIR_new_mem_op(mc, MIR_T_I64, o_entry, t2, 0, 1),
                                        MIR_new_int_op(mc, 0)));
                        AP(MIR_new_insn(mc, MIR_MOV,
                                        MIR_new_mem_op(mc, MIR_T_U32, o_eip, t2, 0, 1),
                                        R(t4)));
                        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                        MIR_new_mem_op(mc, MIR_T_U64, woff + o_mode_key,
                                                       t3, 0, 1)));
                        AP(MIR_new_insn(mc, MIR_MOV,
                                        MIR_new_mem_op(mc, MIR_T_U64, o_mode_key, t2, 0, 1), R(t)));
                        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                        MIR_new_mem_op(mc, MIR_T_U32, woff + o_tphys,
                                                       t3, 0, 1)));
                        AP(MIR_new_insn(mc, MIR_MOV,
                                        MIR_new_mem_op(mc, MIR_T_U32, o_tphys, t2, 0, 1), R(t)));
                        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                        MIR_new_mem_op(mc, MIR_T_U64, woff + o_req,
                                                       t3, 0, 1)));
                        AP(MIR_new_insn(mc, MIR_MOV,
                                        MIR_new_mem_op(mc, MIR_T_U64, o_req, t2, 0, 1), R(t)));
                        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                        MIR_new_mem_op(mc, MIR_T_U32, woff + o_vv,
                                                       t3, 0, 1)));
                        AP(MIR_new_insn(mc, MIR_MOV,
                                        MIR_new_mem_op(mc, MIR_T_U32, o_vv, t2, 0, 1), R(t)));
                        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                        MIR_new_mem_op(mc, MIR_T_U64, woff + o_agen,
                                                       t3, 0, 1)));
                        AP(MIR_new_insn(mc, MIR_MOV,
                                        MIR_new_mem_op(mc, MIR_T_U64, o_agen, t2, 0, 1), R(t)));
                        AP(MIR_new_insn(mc, MIR_MOV,
                                        MIR_new_mem_op(mc, MIR_T_I64, o_entry, t2, 0, 1), R(t5)));
#if defined(PC_CI_RUNTIME_PROFILES)
                        if (st->stats) emit_counter(&st->sl_refills);
#endif
                    }
#if defined(PC_CI_RUNTIME_PROFILES)
                    if (st->stats) emit_counter(&st->sl_hits);
#endif
                    AP(MIR_new_insn(mc, MIR_JMPI, R(t5)));
                    AP(Lnext);
                }
#if defined(PC_CI_RUNTIME_PROFILES)
                PM(PM_DRIVER_L2_MISS);
                if (st->stats) emit_counter(&st->sl_misses);
#endif
            }
        }
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        }
        if (st->host_dispatch) {
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            AP(Lhost_dispatch);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
            PM(PM_DRIVER_HOST_DISPATCH);
#endif
            AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                            MIR_new_mem_op(mc, MIR_T_I64,
                                           st->layout.host_dispatch_aperture, gcpu, 0, 1)));
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Lcall), R(t2),
                            MIR_new_int_op(mc, 0)));
#endif
#if X86_JIT_PC_RESIDENT
            AP(MIR_new_insn(mc, MIR_MOV, R(t4), R(gpc)));
#else
            AP(MIR_new_insn(mc, MIR_MOV, R(t4),
                            MIR_new_mem_op(mc, MIR_T_U32, st->layout.eip, gcpu, 0, 1)));
#endif
            AP(MIR_new_insn(mc, MIR_MOV, R(t), MIR_new_mem_op(mc, MIR_T_U32,
                st->layout.segd + SEG_CS * st->layout.segd_stride + st->layout.sg_base, gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_ADD, R(t4), R(t4), R(t)));
            AP(MIR_new_insn(mc, MIR_UEXT32, R(t4), R(t4)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t5),
                            MIR_new_mem_op(mc, MIR_T_I64, 0, t2, t4, sizeof(void *))));
            AP(MIR_new_insn(mc, MIR_JMPI, R(t5)));
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
            AP(Lfldcw_boundary);
            AP(MIR_new_insn(mc, MIR_MOV, R(gmask),
                            MIR_new_mem_op(mc, MIR_T_I64, st->layout.nsm, gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_LADDR, R(gret), MIR_new_label_op(mc, Lloop)));
            AP(MIR_new_insn(mc, MIR_BGE, MIR_new_label_op(mc, Lscheduled_exit), R(gbudget),
                            MIR_new_int_op(mc, 0)));
            AP(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, Lhost_dispatch)));
#endif
        }
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        AP(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, Lcall)));
        AP(Lhost_fallback);
#if X86_JIT_X64_PIN
        AP(MIR_new_insn(mc, MIR_MOV, R(gmask), MIR_new_mem_op(mc, MIR_T_I64, st->layout.nsm, gcpu, 0, 1)));
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_SLOW_LOOKUP);
#endif
        if (st->dynamic_timing) {
            AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                            MIR_new_mem_op(mc, MIR_T_U8, st->layout.dynamic_break_pending,
                                           gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lcall), R(t2),
                            MIR_new_int_op(mc, 0)));
        }
        AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                        MIR_new_mem_op(mc, MIR_T_U8,
                                       st->layout.host_dispatch_user_key_valid,
                                       gcpu, 0, 1)));
        AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc,
#if X86_JIT_X64_PIN
                        Lcompile_exit
#else
                        Lcall
#endif
                        ), R(t2), MIR_new_int_op(mc, 0)));
        if (st->slowlink && st->slcache) {
#if X86_JIT_PC_RESIDENT
            AP(MIR_new_insn(mc, MIR_MOV, R(t4), R(gpc)));
#else
            AP(MIR_new_insn(mc, MIR_MOV, R(t4),
                            MIR_new_mem_op(mc, MIR_T_U32, st->layout.eip,
                                           gcpu, 0, 1)));
#endif
            link_cache_entry slow_probe{};
            const i64 o_eip = off2(&slow_probe, &slow_probe.eip);
            const i64 o_mode_key = off2(&slow_probe, &slow_probe.mode_key);
            const i64 o_tphys = off2(&slow_probe, &slow_probe.tphys);
            const i64 o_req = off2(&slow_probe, &slow_probe.req);
            const i64 o_vv = off2(&slow_probe, &slow_probe.vv);
            const i64 o_agen = off2(&slow_probe, &slow_probe.agen);
            const i64 o_entry = off2(&slow_probe, &slow_probe.entry);
            AP(MIR_new_insn(mc, MIR_MOV, R(t3),
                            MIR_new_mem_op(mc, MIR_T_I64, st->layout.slcache, gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_URSH, R(t2), R(t4), MIR_new_int_op(mc, 2)));
            AP(MIR_new_insn(mc, MIR_MOV, R(t),
                            MIR_new_mem_op(mc, MIR_T_U64, st->layout.fetchagen,
                                           gcpu, 0, 1)));
            AP(MIR_new_insn(mc, MIR_XOR, R(t2), R(t2), R(t)));
            AP(MIR_new_insn(mc, MIR_URSH, R(tfn), R(t), MIR_new_int_op(mc, 32)));
            AP(MIR_new_insn(mc, MIR_XOR, R(t2), R(t2), R(tfn)));
            AP(MIR_new_insn(mc, MIR_AND, R(t2), R(t2),
                            MIR_new_int_op(mc, st->sl_entries / st->sl_assoc - 1)));
            AP(MIR_new_insn(mc, MIR_MUL, R(t2), R(t2),
                            MIR_new_int_op(mc,
                                st->sl_assoc * sizeof(link_cache_entry))));
            AP(MIR_new_insn(mc, MIR_ADD, R(t3), R(t3), R(t2)));
            for (u32 way = 0; way < st->sl_assoc; way++) {
                MIR_label_t Lnext = MIR_new_label(mc);
                const i64 woff = static_cast<i64>(way * sizeof(link_cache_entry));
                AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                                MIR_new_mem_op(mc, MIR_T_U32, woff + o_eip,
                                               t3, 0, 1)));
                AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lnext),
                                R(t2), R(t4)));
                AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                                MIR_new_mem_op(mc, MIR_T_U64, woff + o_mode_key,
                                               t3, 0, 1)));
                AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                                MIR_new_mem_op(mc, MIR_T_U64, st->layout.link_mode_key,
                                               gcpu, 0, 1)));
                AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lnext),
                                R(t2), R(tfn)));
                AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                                MIR_new_mem_op(mc, MIR_T_U64, woff + o_agen,
                                               t3, 0, 1)));
                AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                MIR_new_mem_op(mc, MIR_T_U64, st->layout.fetchagen,
                                               gcpu, 0, 1)));
                AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lnext), R(t2), R(t)));
                AP(MIR_new_insn(mc, MIR_MOV, R(t5),
                                MIR_new_mem_op(mc, MIR_T_I64, woff + o_entry,
                                               t3, 0, 1)));
                AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Lnext), R(t5),
                                MIR_new_int_op(mc, 0)));
                AP(MIR_new_insn(mc, MIR_MOV, R(t2),
                                MIR_new_mem_op(mc, MIR_T_U64, woff + o_req,
                                               t3, 0, 1)));
                AP(MIR_new_insn(mc, MIR_AND, R(t2), R(t2), R(gmask)));
                AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                                MIR_new_mem_op(mc, MIR_T_I64,
                                    st->layout.native_pointer + NP_CPV * sizeof(void *),
                                    gcpu, 0, 1)));
                AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                MIR_new_mem_op(mc, MIR_T_U32, woff + o_tphys,
                                               t3, 0, 1)));
                AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                                MIR_new_mem_op(mc, MIR_T_U32, 0, tfn, t, 4)));
                AP(MIR_new_insn(mc, MIR_MOV, R(t),
                                MIR_new_mem_op(mc, MIR_T_U32, woff + o_vv,
                                               t3, 0, 1)));
                AP(MIR_new_insn(mc, MIR_XOR, R(tfn), R(tfn), R(t)));
                AP(MIR_new_insn(mc, MIR_OR, R(t2), R(t2), R(tfn)));
                AP(MIR_new_insn(mc, MIR_BNE, MIR_new_label_op(mc, Lnext), R(t2),
                                MIR_new_int_op(mc, 0)));
                AP(MIR_new_insn(mc, MIR_JMPI, R(t5)));
                AP(Lnext);
            }
        }
        AP(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, Lcall)));
        AP(Lnative_guard_ci);
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_GUARD_CI);
#endif
#if X86_JIT_X64_PIN
        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.nbci, gcpu, 0, 1)));
#elif X86_JIT_GPR_PIN && !X86_JIT_GPR_PIN_CALLER
        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                        MIR_new_mem_op(mc, MIR_T_I64,
                                       st->layout.boundary_source, gcpu, 0, 1)));
#else
        AP(MIR_new_insn(mc, MIR_MOV, R(t), R(gsource)));
#endif
#if !X86_JIT_X64_PIN
        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                        MIR_new_mem_op(mc, MIR_T_I64,
                                       offsetof(typename C::host_dispatch_owner, owner),
                                       t, 0, 1)));
#endif
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.nbci, gcpu, 0, 1), R(t)));
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.nbp, gcpu, 0, 1),
                        MIR_new_int_op(mc, 0)));
#if X86_JIT_REGPIN_COUNT && !X86_JIT_GPR_PIN
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_I32, st->layout.reg[0], gcpu, 0, 1),
                        R(gg0)));
#endif
        publish_boundary_cycles();
        AP(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, Lret)));
        AP(Lowner_validate);
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_VALIDATE_CI);
#endif
        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                        MIR_new_mem_op(mc, MIR_T_I64, -16, gentry, 0, 1)));
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_I64,
                                       st->layout.dispatch_validation_owner,
                                       gcpu, 0, 1),
                        R(t)));
#if X86_JIT_X64_PIN
        publish_boundary_cycles();
        publish_master();
        for (u32 n = 0; n < 8; n++)
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I32, st->layout.reg[n], gcpu, 0, 1), R(gg[n])));
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_U8, st->layout.gpr_pins_live, gcpu, 0, 1),
                        MIR_new_int_op(mc, 0)));
        AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                        MIR_new_int_op(mc, reinterpret_cast<i64>(&h_x64_validate_owner))));
        AP(MIR_new_call_insn(mc, 6, MIR_new_ref_op(mc, pstep), R(tfn), R(t), R(gcpu),
                             MIR_new_int_op(mc, 0), MIR_new_int_op(mc, 0)));
        AP(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, Lcall_reload)));
#else
        AP(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, Lcall)));
#endif
        AP(Lowner_ci);
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_OWNER_CI);
#endif
        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                        MIR_new_mem_op(mc, MIR_T_I64, -16, gentry, 0, 1)));
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.nbci, gcpu, 0, 1), R(t)));
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.nbp, gcpu, 0, 1),
                        MIR_new_int_op(mc, 0)));
#if X86_JIT_REGPIN_COUNT && !X86_JIT_GPR_PIN
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_I32, st->layout.reg[0], gcpu, 0, 1),
                        R(gg0)));
#endif
        publish_boundary_cycles();
        AP(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, Lret)));
#endif
#if X86_JIT_X64_PIN && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        AP(Lcompile_exit);
        AP(MIR_new_insn(mc, MIR_MOV, R(t),
                        MIR_new_mem_op(mc, MIR_T_U32, st->layout.eip, gcpu, 0, 1)));
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_U32, st->layout.burst_exit_eip, gcpu, 0, 1), R(t)));
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_U32, st->layout.burst_exit_reason, gcpu, 0, 1),
                        MIR_new_int_op(mc, 4)));
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.nbci, gcpu, 0, 1),
                        MIR_new_int_op(mc, 0)));
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.nbp, gcpu, 0, 1),
                        MIR_new_int_op(mc, 0)));
        publish_boundary_cycles();
        AP(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, Lret)));
#endif
        AP(Lscheduled_exit);
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_U8, st->layout.vbe, gcpu, 0, 1),
                        MIR_new_int_op(mc, 1)));
        publish_boundary_cycles();
        AP(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, Lret)));
        AP(Lcall);
        publish_boundary_cycles();
        AP(Lcall_published);
        publish_master();
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_RESOLVER);
#endif
#if X86_JIT_SOURCE_BOUNDARY
        if (st->host_dispatch_only) {
            AP(MIR_new_insn(mc, MIR_MOV, R(gsource), MIR_new_int_op(mc, 0)));
#if X86_JIT_PC_RESIDENT
            AP(MIR_new_insn(mc, MIR_MOV, R(gentry), R(gpc)));
#else
            AP(MIR_new_insn(mc, MIR_MOV, R(gentry),
                            MIR_new_mem_op(mc, MIR_T_U32, st->layout.eip, gcpu, 0, 1)));
#endif
        }
#endif
#if X86_JIT_GPR_PIN_CALLER
        // Ordinary AAPCS calls may overwrite x0-x5/x7/x8.
        for (u32 n = 0; n < 8; n++)
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I32, st->layout.reg[n], gcpu, 0, 1),
                            R(gg[n])));
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_U8, st->layout.gpr_pins_live, gcpu, 0, 1),
                        MIR_new_int_op(mc, 0)));
#endif
#if X86_JIT_PC_RESIDENT
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_U32, st->layout.eip, gcpu, 0, 1), R(gpc)));
#endif
#if X86_JIT_FLAG_NZCV
        store_nzcv_bank();
#endif
#if X86_JIT_REGPIN_COUNT && !X86_JIT_GPR_PIN
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_I32, st->layout.reg[0], gcpu, 0, 1), R(gg0)));
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_RESOLVER_CALL);
#endif
        AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                        MIR_new_int_op(mc, reinterpret_cast<i64>(&h_burst_step_shared))));
        AP(MIR_new_call_insn(mc, 6, MIR_new_ref_op(mc, pstep), R(tfn), R(t), R(gcpu),
                             R(gsource), R(gentry)));
#else
        publish_master();
        AP(MIR_new_insn(mc, MIR_MOV, R(tfn),
                        MIR_new_int_op(mc, reinterpret_cast<i64>(&h_burst_step))));
        AP(MIR_new_call_insn(mc, 4, MIR_new_ref_op(mc, pstep), R(tfn), R(t), R(gcpu)));
#endif
#if X86_JIT_X64_PIN && defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        AP(Lcall_reload);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_RESOLVER_RELOAD);
#endif
        reload_budget();
#if X86_JIT_GPR_PIN_CALLER
        for (u32 n = 0; n < 8; n++)
            AP(MIR_new_insn(mc, MIR_MOV, R(gg[n]),
                            MIR_new_mem_op(mc, MIR_T_I32, st->layout.reg[n], gcpu, 0, 1)));
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_U8, st->layout.gpr_pins_live, gcpu, 0, 1),
                        MIR_new_int_op(mc, 1)));
#endif
#if !X86_JIT_GPR_PIN || X86_JIT_GPR_PIN_CALLER
        // r22 survived the C call by ABI.
        AP(MIR_new_insn(mc, MIR_MOV, R(gmask),
                        MIR_new_mem_op(mc, MIR_T_I64, st->layout.nsm, gcpu, 0, 1)));
#endif
#if X86_JIT_PC_RESIDENT
        AP(MIR_new_insn(mc, MIR_MOV, R(gpc),
                        MIR_new_mem_op(mc, MIR_T_U32, st->layout.eip, gcpu, 0, 1)));
        // The C call may clobber caller-saved x15.
        AP(MIR_new_insn(mc, MIR_LADDR, R(gret), MIR_new_label_op(mc, Lloop)));
#endif
#if X86_JIT_REGPIN_COUNT && !X86_JIT_GPR_PIN
        AP(MIR_new_insn(mc, MIR_MOV, R(gg0),
                        MIR_new_mem_op(mc, MIR_T_I32, st->layout.reg[0], gcpu, 0, 1)));
#endif
#if X86_JIT_FLAG_NZCV
        // x6/x12 are caller-saved.
        load_nzcv_bank();
#endif
        AP(MIR_new_insn(mc, MIR_BEQ, MIR_new_label_op(mc, Lret), R(t), MIR_new_int_op(mc, 0)));
#if X86_JIT_PC_RESIDENT
        { MIR_op_t op = R(gpc); AP(MIR_new_insn_arr(mc, MIR_USE, 1, &op)); }
#endif
        AP(MIR_new_insn(mc, MIR_JMPI, R(t)));
        AP(Lret);
#if defined(PC_CI_RUNTIME_PROFILES)
        PM(PM_DRIVER_EXIT);
#endif
        publish_master();
#if X86_JIT_PC_RESIDENT
        AP(MIR_new_insn(mc, MIR_MOV,
                        MIR_new_mem_op(mc, MIR_T_U32, st->layout.eip, gcpu, 0, 1), R(gpc)));
#endif
#if X86_JIT_GPR_PIN
        for (u32 n = 0; n < 8; n++)
            AP(MIR_new_insn(mc, MIR_MOV,
                            MIR_new_mem_op(mc, MIR_T_I32, st->layout.reg[n], gcpu, 0, 1),
                            R(gg[n])));
#endif
#if X86_JIT_FLAG_NZCV
        store_nzcv_bank();
#endif
        AP(MIR_new_ret_insn(mc, 0));
        MIR_finish_func(mc);
        MIR_finish_module(mc);
        return fi;
    }
    static void dump_driver(const void *machine_code, size_t bytes) {
        if (!getenv("PC_CI_NATIVE_DUMP_DRIVER")) return;
        fprintf(stderr, "[x86-native] driver code=%p bytes=%zu hex=", machine_code, bytes);
        const auto *code = static_cast<const u8 *>(machine_code);
        for (size_t i = 0; i < bytes; ++i) fprintf(stderr, "%02x", code[i]);
        fputc('\n', stderr);
    }
