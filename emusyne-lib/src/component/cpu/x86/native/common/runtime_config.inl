#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
template<variants V>
void core<V>::native_host_dispatch_init() requires(hot_slow) {
#if X86_JIT_HAVE_NATIVE
    if (native_host_dispatch_landing_context) return;
    using J = x86_native_jit<V>;
    MIR_context_t mc = J::create_mir_context();
    if (!host_dispatch_resolver_block)
        host_dispatch_resolver_block = std::make_unique<decoded_block>();
    void *fallback = J::make_dispatch_landing(
        mc, this, host_dispatch_resolver_block.get(),
        &core::cached_block_resolve_entry);
    if (!fallback) {
        MIR_gen_finish(mc);
        MIR_finish(mc);
        fprintf(stderr,
                "[x86-host-dispatch] failed to allocate machine-lifetime prefixed resolver\n");
        std::abort();
    }
    native_host_dispatch_landing_context = mc;
    native_host_dispatch_fallback = fallback;
    native_mask_refresh();
#else
    fprintf(stderr,
            "[x86-host-dispatch] HOT/SLOW requires the native MIR backend\n");
    std::abort();
#endif
}

template<variants V>
void core<V>::native_host_dispatch_destroy() requires(hot_slow) {
#if X86_JIT_HAVE_NATIVE
    auto mc = static_cast<MIR_context_t>(native_host_dispatch_landing_context);
    if (!mc) return;
    native_host_dispatch_aperture = nullptr;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#if defined(PC_CI_RUNTIME_PROFILES)
    note_aperture_profile();
#endif
#endif
    native_host_dispatch_context_aperture = nullptr;
    native_host_dispatch_slow_aperture = nullptr;
    native_host_dispatch_fallback = nullptr;
    native_host_dispatch_resolver = nullptr;
    native_host_dispatch_dynamic_boundary = nullptr;
    native_host_dispatch_forced_boundary = nullptr;
    native_host_dispatch_owner_handoff = nullptr;
    native_host_dispatch_guard_handoff = nullptr;
    native_host_dispatch_validation_handoff = nullptr;
    native_host_dispatch_validation_many_handoff = nullptr;
    native_host_dispatch_validation_region_handoff = nullptr;
    std::fill(std::begin(native_validation_load_pc), std::end(native_validation_load_pc), 0);
    native_validation_fault_handoff = nullptr;
    native_dispatch_validation_owner = nullptr;
    native_host_dispatch_landing_context = nullptr;
    MIR_gen_finish(mc);
    MIR_finish(mc);
#endif
}

template<variants V>
bool core<V>::native_host_dispatch_prefix_owner_is_direct(u32 eip, bool require_native_body) const {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return false;
    else {
#if X86_JIT_HAVE_NATIVE
    if (!native_host_dispatch_user_key_valid || !native_host_dispatch_aperture) return false;
    auto **slots = static_cast<void **>(native_host_dispatch_aperture);
    const u32 linear = segd[SEG_CS].base + eip;
    void *entry = __atomic_load_n(&slots[linear], __ATOMIC_ACQUIRE);
    if (!entry || entry == native_host_dispatch_fallback) return false;
    auto **owner_slot = reinterpret_cast<void **>(static_cast<u8 *>(entry) - 16);
    auto *owner = static_cast<decoded_block *>(
        __atomic_load_n(owner_slot, __ATOMIC_ACQUIRE));
    const bool qualified = owner && owner != host_dispatch_resolver_block.get() && owner->valid &&
           !owner->cells.empty() && owner->start_linear == linear &&
           owner->mode == cached_block_mode();
    if (!qualified || !require_native_body) return qualified;
    auto *nb = static_cast<typename x86_native_jit<V>::native_block *>(owner->native);
    return owner->native_live && nb && nb->entry == entry;
#else
    return false;
#endif
    }
}
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
template<variants V>
void core<V>::configure_native_memory_watch(const native_memory_watch_config &options) {
    const bool restart = native_state != nullptr;
    if (restart) native_destroy();
    native_memory_watch_options = options;
    if (restart) native_bring_up();
}

template<variants V>
void core<V>::configure_compile_diagnostics(const cfg_diagnostic::config &options) {
    const bool restart = native_state != nullptr;
    if (restart) native_destroy();
    compile_diagnostics = options.enabled()
        ? std::make_shared<cfg_diagnostic::session>(options) : nullptr;
    if (restart) native_bring_up();
}
#endif

template<variants V>
void core<V>::set_native_enabled(bool want) {
#if defined(PC_MEMORY_TIMING)
    if (want && memory_observer) {
        fprintf(stderr, "[memory-timing] disable the CI observer before enabling JIT\n");
        std::abort();
    }
#endif
    execution_options.native = want;
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        if (want && !native_state) native_bring_up();
        else if (!want && native_state) {
            native_destroy();
            native_report_disable();
        }
    }
}

template<variants V>
void core<V>::set_native_async(bool want) {
    execution_options.asynchronous = want;
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        native_async_want = want;
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (st && st->async != want) {
            native_destroy();
            native_bring_up();
        }
    }
}

template<variants V>
void core<V>::set_native_el1_direct_read(bool want) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        if (native_el1_direct_read_want == want) return;
        native_el1_direct_read_want = want;
        native_mask_refresh();
        if (native_state) {
            native_destroy();
            native_bring_up();
        }
    } else {
    }
}

template<variants V>
bool core<V>::configure_fpu_guard([[maybe_unused]] u8 *page, [[maybe_unused]] void (*protect)(bool)) {
#if defined(EMUSYNE_X64_PARA)
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        i64 offset = 0;
        if (page) {
            offset = reinterpret_cast<i64>(page + 4096 - 8) - reinterpret_cast<i64>(this);
            if (offset < INT32_MIN || offset > INT32_MAX) return false;
        }
        if (const char *off = test_env("PARA_FPU_GUARD"); off && !std::strcmp(off, "0")) protect = nullptr; // TEMP A/B
        native_fpu_guard_protect = page ? protect : nullptr;
        native_fpu_guard_offset = native_fpu_guard_protect ? static_cast<i32>(offset) : 0;
        native_fpu_guard_applied = -1;
        if (native_state) {
            native_destroy();
            native_bring_up();
        }
        native_mask_refresh();
        return native_fpu_guard_protect != nullptr;
    }
#endif
    return false;
}

template<variants V>
void core<V>::set_x87_mode(u8 mode) {
    const u8 old_mode = fpu.mode;
    fpu.set_mode(mode);
    if (old_mode == fpu.mode) return;
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        if (native_state) {
            native_reset();
            native_reattach_decoded();
        }
    }
}

template<variants V>
void core<V>::set_x87_native_precision(u8 precision) {
    if (precision > X87::core::NATIVE_FP32) precision = X87::core::NATIVE_FP32;
    if (fpu.native_precision == precision) return;

    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (st) native_reset();
        fpu.set_native_precision(precision);
        if (st) {
            st->x87precision = fpu.native_precision;
            native_reattach_decoded();
        }
    } else {
        fpu.set_native_precision(precision);
    }
    native_mask_refresh();
}

template<variants V>
void core<V>::set_x87_note_publication(u8 policy) {
    if (policy > X87::core::NOTE_NONE) {
        fprintf(stderr, "invalid x87 note-publication policy %u (expected 0 or 1)\n", policy);
        abort();
    }
    if (x87_note_publication == policy) return;

    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (st) native_reset();
        x87_note_publication = policy;
        if (st) {
            st->x87notemode = policy == X87::core::NOTE_NONE
                ? J::X87_NOTE_NONE : J::X87_NOTE_SPECIALIZED;
            native_reattach_decoded();
        }
    } else {
        x87_note_publication = policy;
    }
}

template<variants V>
bool core<V>::set_sse_exact_flags(bool exact) {
    if (sse_exact_flags == exact) return false;
    mxcsr_take_host_status();
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (st) native_reset();
        sse_exact_flags = exact;
        if (st) {
            st->sse_fast = !exact;
            native_reattach_decoded();
        }
    } else {
        sse_exact_flags = exact;
    }
    mxcsr_drop_host_status();
    return true;
}

template<variants V>
void core<V>::native_sample_sse_mode() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        if (auto *st = static_cast<typename J::state *>(native_state))
            st->sse_mxcsr_sample.store(mxcsr, std::memory_order_relaxed);
    }
}

template<variants V>
void core<V>::native_bring_up() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
#if X86_JIT_HAVE_NATIVE
        if (native_state) return;
        if (!cached_chain_enabled || !physical_block_cache_enabled ||
            !software_mmu_enabled || !stack_cache_enabled ||
            !extended_mode_key_enabled
#if defined(PC_CI_RUNTIME_PROFILES)
            || ci_profile || flag_profile
#endif
            ) {
            fprintf(stderr, "[x86-native] disabled: a required CI configuration is off "
                            "(needs chain/leaves/physical-blocks/software-MMU/"
                            "stack-cache/mode-key defaults, no CI/flag profile)\n");
            return;
        }
        using J = x86_native_jit<V>;
        auto *st = new typename J::state();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        st->compile_diagnostics = compile_diagnostics;
        st->boundary_diagnostics = execution_options.boundary_diagnostics;
        st->memory_watch = native_memory_watch_options;
#endif
        st->catalog_path = execution_options.catalog.path;
        st->catalog_limit = std::min<size_t>(execution_options.catalog.limit, J::state::CAP);
        st->catalog_workers = execution_options.catalog.workers;
        st->timestamp_tick_divisor = timestamp_tick_divisor;
        st->timestamp_rate_numerator = timestamp_rate_numerator;
        st->instruction_tick_scale = instruction_tick_scale;
        st->xbox_cpuid = xbox_cpuid;
        st->instruction_tick_scale = instruction_tick_scale;
        st->native_hypercall_plan = native_hypercall_planner;
        st->x87precision = fpu.native_precision;
        st->x87notemode = x87_note_publication == X87::core::NOTE_NONE
            ? J::X87_NOTE_NONE : J::X87_NOTE_SPECIALIZED;
        st->sse_fast = !sse_exact_flags;
        st->ctx = J::create_mir_context();
        st->threshold = native_threshold;
        st->baseline_threshold = native_first_entry
            ? 1u : std::max(1u, execution_options.baseline_threshold);
        st->cold_limit = static_cast<u32>(J::state::ASYNC_CAP / 2);
#if defined(PC_CI_RUNTIME_PROFILES)
        st->stats = execution_options.profiles.native_stats;
        native_stats_log = st->stats;
        st->admission_census = execution_options.profiles.native_admission;
        st->compile_report = execution_options.profiles.native_compile_report;
        st->compile_time_report = execution_options.profiles.native_compile_time;
        st->compile_stage_report = execution_options.profiles.native_compile_stages;
        st->profile_map_path = execution_options.profiles.native_map_path;
        st->profile_map_code = execution_options.profiles.native_map_code;
        st->profile_map = !st->profile_map_path.empty();
        if (st->profile_map) {
            st->profile_records.reserve(J::state::profile_capacity);
            st->profile_guest_snapshots.reserve(J::state::profile_capacity);
            fprintf(stderr, "[x86-native-profile] final-code map enabled: %s\n",
                    st->profile_map_path.c_str());
        }
        if (st->stats)
            fprintf(stderr, "edge-layout: native-block=%zu version-pointer-bytes=%zu shared=%u\n",
                    sizeof(typename J::native_block),
                    sizeof(void *), 1u);
        st->frame_coverage = native_frame_coverage;
        st->div_census = execution_options.profiles.division;
        st->stage_census = execution_options.profiles.native_staging;
        st->flag_census = execution_options.profiles.native_flags;
#endif
        st->dynamic_timing = dynamic_timing;
        st->dynamic_charges = native_charges_cycles();
        st->wait_loops_idle = wait_loops_idle && !(test_env("X86_WAIT_LOOPS_IDLE") && !std::strcmp(test_env("X86_WAIT_LOOPS_IDLE"), "0"));
        st->region_supervisor_memory = region_supervisor_memory;
        if (const char *value = test_env("PC_CI_SSE_V128")) st->sse_v128 = std::strcmp(value, "0") != 0;
        if (const char *value = test_env("PC_CI_SSE_RUNS")) st->sse_runs_enabled = std::strcmp(value, "0") != 0;
        if (const char *value = test_env("PC_CI_SSE_EXACT_ARMS")) st->sse_exact_arms = std::strcmp(value, "0") != 0;
        if (const char *value = test_env("PC_CI_REP_BULK")) st->rep_bulk = std::strcmp(value, "0") != 0;
        if (const char *value = test_env("PC_CI_SSE_FAST")) {
            sse_exact_flags = std::strcmp(value, "0") == 0;
            st->sse_fast = !sse_exact_flags;
            mxcsr_drop_host_status();
        }
#if defined(EMUSYNE_X64_PARA)
        st->para_enabled = execution_options.para;
        st->para_segmented = execution_options.para_segmented;
        if (const char *value = test_env("PC_CI_PARA")) st->para_enabled = std::strcmp(value, "1") == 0;
#if defined(EMUSYNE_X64_PARA)
        const char *const fp_errors_off = test_env("PARA_FP_ERRORS");
        st->real_ts = st->para_enabled && !(fp_errors_off && !std::strcmp(fp_errors_off, "0"));
        if (const char *const off = test_env("PARA_REAL_TS"); off && !std::strcmp(off, "0")) st->real_ts = false; // TEMP A/B
        st->fpu_guard = st->para_enabled && native_fpu_guard_protect;
        st->fpu_guard_offset = native_fpu_guard_offset;
        if (st->fpu_guard) st->real_ts = false;
        st->real_ts_check = st->real_ts && test_env("PARA_REAL_TS_CHECK");
        native_real_ts = st->real_ts;
        native_sync_ts();
#endif
        if (const char *value = test_env("PC_CI_PARA_DEVICE")) st->para_device = std::strcmp(value, "0") != 0;
        if (st->para_recipes.empty()) {
            typename J::reconstruction_recipe recipe{};
            recipe.count = 10;
            recipe.location[0] = {0, J::RL_HREG, 8};
            for (u32 n = 0; n < 8; ++n) recipe.location[1 + n] = {0, J::RL_HREG, static_cast<u8>(n == 4 ? 12 : n)};
            recipe.location[9] = {0, J::RL_HREG, 11};
            st->para_recipes.push_back(recipe);
            recipe.count = 11; recipe.location[10] = {0, J::RL_HREG, 10};
            st->para_recipes.push_back(recipe);
            recipe.count = 12; recipe.location[10] = {0, J::RL_HREG, 24}; recipe.location[11] = {0, J::RL_HREG, 25};
            st->para_recipes.push_back(recipe);
            // MASKMOVQ borrows RDI for the host address.
            recipe.count = 10; recipe.location[8] = {0, J::RL_HREG, 10};
            st->para_recipes.push_back(recipe);
            recipe.count = 11; recipe.location[8] = {0, J::RL_HREG, 7}; recipe.location[10] = {0, J::RL_HREG, 27};
            st->para_recipes.push_back(recipe);
        }
        if (const char *value = test_env("PC_CI_PARA_DEFER"))
            st->para_deferred = std::strcmp(value, "1") == 0;
        native_para_first_execution = st->para_enabled && !st->para_deferred;
        if (const char *v = test_env("PC_CI_PARA_REAL_RAW")) native_real_mode_raw = std::strcmp(v, "0") != 0;
        if (st->para_enabled) st->tiered_compilation = false;
        st->x64_host_x87 = fpu.mode == X87::core::DIRECT_HARDWARE;
        if (const char *value = test_env("PC_CI_PARA_SKIP_X87"))
            st->para_skip_x87 = std::strcmp(value, "1") == 0;
        st->para_report = st->para_enabled && getenv("PC_CI_PARA_REPORT");
        {
            const char *mir = test_env("PC_CI_PARA_MIR");
            st->para_only = st->para_enabled && !(mir && std::strcmp(mir, "1") == 0);
            if (const char *v = test_env("PC_CI_PARA_LOOP_FAST")) st->para_loop_fast_deadline = std::strcmp(v, "0") != 0;
            if (const char *v = test_env("PC_CI_PARA_REAL")) st->para_real_mode = std::strcmp(v, "0") != 0;
            if (const char *v = test_env("PC_CI_PARA_SEG")) st->para_segmented = std::strcmp(v, "1") == 0;
            if (const char *v = test_env("PC_CI_PARA_REGIONS")) st->para_regions = std::strcmp(v, "0") != 0;
            if (const char *v = test_env("PC_CI_PARA_REGIONS_PINNED")) st->para_regions_pinned = std::strcmp(v, "0") != 0;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (execution_options.native_diagnostics.para_check) st->para_regions = false;
#endif
            native_host_dispatch_segmented_hot = st->para_enabled && st->para_segmented && st->para_only;
            if (const char *v = test_env("PC_CI_PARA_SEG_HOT"))
                native_host_dispatch_segmented_hot &= std::strcmp(v, "0") != 0;
            native_cs_limit_pin_enabled = st->para_enabled && st->para_only;
            native_cs_limit_pin_hot = native_cs_limit_pin_enabled;
            if (const char *v = test_env("PC_CI_PARA_CS_PIN")) {
                native_cs_limit_pin_enabled &= std::strcmp(v, "0") != 0;
                native_cs_limit_pin_hot = native_cs_limit_pin_enabled && std::strcmp(v, "1") != 0;
            }
            st->para_cs_pin_hot = native_cs_limit_pin_hot;
            const char *helper = test_env("PC_CI_PARA_HELPER");
            st->para_helper = !(helper && std::strcmp(helper, "0") == 0);
            if (const char *mode = test_env("PC_CI_PARA_HELPER_MODE"))
                st->para_helper_mode = static_cast<u32>(strtoul(mode, nullptr, 0));
            if (const char *ops = test_env("PC_CI_PARA_HELPER_OPS")) {
                for (const char *p = ops; *p;) {
                    char *end = nullptr;
                    const unsigned long v = strtoul(p, &end, 16);
                    if (end == p) break;
                    st->para_helper_ops.push_back(static_cast<u16>(v));
                    p = *end ? end + 1 : end;
                }
            }
        }
#endif
#if defined(EMUSYNE_X64_PARA)
        const char *para_stats = getenv("PC_CI_PARA_STATS");
        st->para_stats = st->para_report || (para_stats && std::strcmp(para_stats, "1") == 0);
#if defined(PC_CI_RUNTIME_PROFILES)
        st->para_stats |= st->frame_coverage;
#endif
#endif
#if defined(X86_SLOW_PROFILE)
        st->slow_census = slow_census != nullptr;
#endif
        st->el1_direct_read = native_el1_direct_read_want;
        native_fault_ucontext = st->fault_ucontext = true;
#if defined(__aarch64__) || defined(EMUSYNE_X64_PARA)
        native_fault_site_meta = st->fault_site_meta = true;
        native_fault_flag_pin = st->fault_flag_pin = true;
#else
        native_fault_site_meta = st->fault_site_meta = false;
        native_fault_flag_pin = st->fault_flag_pin = false;
#endif
        native_fault_flag_nzcv = st->fault_flag_nzcv =
            X86_JIT_FLAG_NZCV && st->fault_flag_pin;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        st->host_dispatch = true;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        st->host_dispatch_only = true;
#endif
        if (st->host_dispatch_only) {
            st->retstack = false;
            st->linkcache = false;
            st->sl_refill = false;
        }
#endif
        if (st->linkcache && !st->lcache) {
            st->lcache = J::state::allocate_link_cache(st->lc_entries);
            native_link_cache = st->lcache.get();
        } else if (!st->linkcache) {
            native_link_cache = nullptr;
        }
        bool need_slow_directory = st->slowlink && st->linkcache;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        need_slow_directory = need_slow_directory ||
                              (st->slowlink && st->host_dispatch_only);
#endif
        if (need_slow_directory)
            st->slcache = J::state::allocate_link_cache(st->sl_entries);
        native_slow_link_cache = st->slcache.get();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        st->diagnostics = execution_options.native_diagnostics;
#endif
        native_mask_refresh();
        bool want_async = native_async_want;
        if (want_async) {
            if (!g_work_pool.active()) g_work_pool.start_default();
            const i32 n = g_work_pool.size();
            if (n > 0) {
                st->async = true;
                st->worker_ctx.resize(static_cast<size_t>(n));
            }
        }
        st->tiered_compilation = execution_options.tiered_compilation && st->async;
        st->mir_upgrades = execution_options.mir_upgrades;
        if (st->tiered_compilation) st->spec = false;
        if (st->tiered_compilation && st->mir_upgrades)
            st->upgrade_ring = std::make_unique<typename J::state::upgrade_ring_t>();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (!st->diagnostics.compile_schedule.empty() && !st->async) {
            fprintf(stderr,
                    "[x86-native-frame-schedule] record/replay requires async compilation\n");
            std::abort();
        }
#endif
        native_state = st;
        native_restart_catalog();
        native_report_enable(
            native_threshold,
            native_first_entry,
            st->async,
            st->tiered_compilation,
            "explicit JIT configuration");
        native_reattach_decoded();
#else
        static bool warned = false;
        if (!warned) {
            warned = true;
            fprintf(stderr, "[x86-native] JIT requested but this build has no native tier "
                            "(unsupported host); using the cached "
                            "interpreter\n");
        }
#endif
    }
}

#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
template<variants V>
void core<V>::native_host_dispatch_backend_ready() requires(hot_slow) {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
#if X86_JIT_HAVE_NATIVE
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st || !st->host_dispatch) return;
        native_restart_catalog();
        if (!native_host_dispatch_backend_available()) {
            fprintf(stderr,
                    "[x86-host-dispatch] fatal: unified dispatch requires its selected "
                    "aperture, a prefixed resolver, and complete backend callbacks\n");
            std::abort();
        }
#endif
    }
}
#endif

template<variants V>
void core<V>::native_destroy() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
#if X86_JIT_HAVE_NATIVE
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st) return;
        if (native_executing) {
            if (const auto *last = st->trace_last_exit) {
                fprintf(stderr, "[x86-native] last-exit guest=%x current=%x:%x cells=%u code=%p bytes=%zu hex=",
                    last->dbg_eip, regs.CS, regs.EIP, last->icount, last->machine_code,
                    static_cast<size_t>(last->machine_code_len));
                const auto *bytes = static_cast<const u8 *>(last->machine_code);
                for (size_t i = 0; i < last->machine_code_len; ++i) fprintf(stderr, "%02x", bytes[i]);
                fputc('\n', stderr);
                for (u32 i = 0; i < last->icount; ++i)
                    fprintf(stderr, "[x86-native] last-exit cell=%u op=%02x/%02x modrm=%02x len=%u\n",
                        i, last->cells[i].opcode, last->cells[i].opcode2, last->cells[i].modrm, last->cells[i].length);
            }
            fprintf(stderr, "[x86-native] fatal: native_destroy while generated code is active\n");
            abort();
        }
        native_cap_reset_pending = false;
        using J2 = J;
        J2::drain(st);
        J2::catalog_save(st);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st->compile_frame_record) {
            fclose(st->compile_frame_record);
            st->compile_frame_record = nullptr;
        }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        J2::dump_profile_map(st);
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if (st->host_dispatch) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (st->stats) {
                fprintf(stderr,
                        "[x86-host-dispatch-state] user-key-invalidates=%llu key-changes=%llu "
                        "changed-bits=%016llx\n",
                        static_cast<unsigned long long>(native_host_dispatch_state_invalidates),
                        static_cast<unsigned long long>(native_host_dispatch_key_changes),
                        static_cast<unsigned long long>(native_host_dispatch_changed_bits));
                fprintf(stderr, "[x86-host-dispatch-keys-cumulative] distinct=%u",
                        static_cast<u32>(native_host_dispatch_seen_keys));
                for (u8 n = 0; n < native_host_dispatch_seen_keys; n++)
                    fprintf(stderr, " %u:%02x/%016llx=%llu", static_cast<u32>(n),
                            static_cast<u32>(native_host_dispatch_seen_mode[n]),
                            static_cast<unsigned long long>(native_host_dispatch_seen_key[n]),
                            static_cast<unsigned long long>(native_host_dispatch_seen_count[n]));
                fputc('\n', stderr);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
                fprintf(stderr,
                        "[x86-host-dispatch-ci-owner] fills=%llu direct-handoffs=%llu\n",
                        static_cast<unsigned long long>(st->host_dispatch_ci_owner_fills),
                        static_cast<unsigned long long>(st->host_dispatch_ci_handoffs));
#endif
            }
#endif
            if (host_dispatch_reset) host_dispatch_reset(bus_ptr);
        }
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        native_host_dispatch_fallback = nullptr;
        native_host_dispatch_aperture = nullptr;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        native_host_dispatch_resolver = nullptr;
        native_host_dispatch_dynamic_boundary = nullptr;
        native_host_dispatch_forced_boundary = nullptr;
        native_host_dispatch_owner_handoff = nullptr;
        native_host_dispatch_guard_handoff = nullptr;
        native_host_dispatch_validation_handoff = nullptr;
        native_host_dispatch_validation_many_handoff = nullptr;
        native_host_dispatch_validation_region_handoff = nullptr;
        std::fill(std::begin(native_validation_load_pc), std::end(native_validation_load_pc), 0);
        native_validation_fault_handoff = nullptr;
        native_dispatch_validation_owner = nullptr;
#endif
#endif
        native_state = nullptr;
#if defined(PC_CI_RUNTIME_PROFILES)
        native_stats_log = false;
#endif
        native_fault_site_meta = false;
        native_fault_flag_pin = false;
        native_fault_flag_nzcv = false;
        for_each_retained_decoded([](decoded_block &block) {
            block.native = nullptr;
            block.native_family = nullptr;
            block.native_live = false;
            block.native_attach_attempted = false;
            block.ci_hot_qualified = false;
        });
        MIR_gen_finish(st->ctx);
        MIR_finish(st->ctx);
        J::finish_worker_contexts(st);
        if (st->para_enabled && console_diagnostics) {
            const u64 para = st->para_compiles.load(std::memory_order_relaxed);
            const u64 rejects = st->para_rejects.load(std::memory_order_relaxed);
            const u64 para_ns = st->para_compile_ns.load(std::memory_order_relaxed);
            const u64 reject_ns = st->para_reject_ns.load(std::memory_order_relaxed);
            const u64 all_ns = st->compile_ns_total.load(std::memory_order_relaxed);
            const u64 all = st->compiles.load(std::memory_order_relaxed);
#if defined(EMUSYNE_X64_PARA)
            const u32 cs_pin = native_cs_limit_pin;
            const u32 cs_pin_generation = native_cs_pin_generation;
#else
            const u32 cs_pin = 0xFFFF'FFFFu;
            const u32 cs_pin_generation = 0;
#endif
            fprintf(stderr, "[x86-para] direct-compiles=%llu entries=%llu cells=%llu "
                "device-promotions=%llu rejected=%llu cs-pinned=%llu pin-rejected=%llu pin-retired=%llu pin=%08x gen=%u "
                "region-fallbacks=%llu\n",
                static_cast<unsigned long long>(para),
                (unsigned long long)st->para_entries, (unsigned long long)st->para_cells,
                (unsigned long long)st->para_device_promotions,
                (unsigned long long)st->para_device_promote_rejects,
                (unsigned long long)st->para_cs_pinned, (unsigned long long)st->para_cs_pin_rejects,
                (unsigned long long)st->para_cs_pin_retired, cs_pin, cs_pin_generation,
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
                static_cast<unsigned long long>(para_region_fallbacks));
#else
                0ull);
#endif
            for (const auto &s : st->para_cs_shapes)
                fprintf(stderr, "[x86-para]   CS %04x base=%08x limit=%08x mode=%02x: %llu compiles\n",
                    s.sel, s.base, s.limit, u32(s.mode), (unsigned long long)s.compiles);
            fprintf(stderr, "[x86-para-compile] para=%.1f ms (%.2f us/block) rejected-attempts=%llu (%.1f ms) "
                "mir=%.1f ms (%.1f us/artifact over %llu)\n",
                para_ns / 1e6, para ? para_ns / 1e3 / para : 0.0, static_cast<unsigned long long>(rejects), reject_ns / 1e6,
                (all_ns - para_ns) / 1e6, all > para ? (all_ns - para_ns) / 1e3 / (all - para) : 0.0,
                static_cast<unsigned long long>(all > para ? all - para : 0));
        }
        if (const char *map_path = std::getenv("PC_CI_PARA_CODEMAP"); map_path && *map_path) {
            if (FILE *map = std::fopen(map_path, "w")) {
                const auto row = [&](const typename J::native_block *nb) {
                    if (!nb || !nb->para_body || !nb->para_bytes) return;
                    std::fprintf(map, "%llx %zu %08x %u %u ",
                        static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(nb->para_body)), nb->para_bytes,
                        nb->dbg_eip, u32(nb->state), u32(nb->icount));
                    const auto *bytes = static_cast<const u8 *>(nb->para_body);
                    for (size_t n = 0; n < nb->para_bytes; ++n) std::fprintf(map, "%02x", bytes[n]);
                    std::fputc(10, map);
                };
                for (auto &slot : st->cache) {
                    auto *family = slot.second.get();
                    if (!family) continue;
                    for (auto &precision : family->artifact) for (auto &artifact : precision) row(artifact.get());
                    for (auto &retired : family->retired_artifacts) row(retired.get());
                }
                std::fclose(map);
            }
        }
        if (const char *why_path = getenv("PC_CI_REGION_WHY")) { // TEMP diag
            if (FILE *wf = fopen(why_path, "w")) {
                for (const auto &[eip, why] : diag_region_why) fprintf(wf, "%08x %u %u\n", eip, why & 0xff, why >> 8);
                fclose(wf);
            }
        }
        if (st->para_report) {
            u64 mir_entries = 0;
            for (u32 n = 1; n < J::state::para_reason_count; ++n) mir_entries += st->para_reject_entries[n];
            fprintf(stderr, "[x86-para-coverage] interval=%s direct-entries=%llu mir-entries=%llu\n",
                st->para_report_gameplay ? "gameplay" : "full",
                (unsigned long long)(st->para_entries - st->para_report_entry_base),
                static_cast<unsigned long long>(mir_entries));
            for (u32 n = 1; n < J::state::para_reason_count; ++n) {
                const auto compiled = st->para_reject_compiles[n].load(std::memory_order_relaxed);
                if (compiled || st->para_reject_entries[n])
                    fprintf(stderr, "[x86-para-fallback] reason=%s compiles=%llu entries=%llu\n",
                        J::state::para_reason_name[n], (unsigned long long)compiled,
                        (unsigned long long)st->para_reject_entries[n]);
            }
            for (u32 n = 0; n < J::state::para_opcode_count; ++n) {
                const auto compiled = st->para_opcode_compiles[n].load(std::memory_order_relaxed);
                if (compiled || st->para_opcode_entries[n])
                    fprintf(stderr, "[x86-para-fallback] opcode=%03x compiles=%llu entries=%llu\n", n,
                        (unsigned long long)compiled, (unsigned long long)st->para_opcode_entries[n]);
            }
        }
        delete st;
#endif
    }
}

template<variants V>
void core<V>::native_dynamic_timing_changed() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st) return;
        st->dynamic_timing = dynamic_timing;
        st->dynamic_charges = native_charges_cycles();
        native_reset();
    }
}

template<variants V>
void core<V>::native_board_policy_changed() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st) return;
        st->wait_loops_idle = wait_loops_idle && !(test_env("X86_WAIT_LOOPS_IDLE") && !std::strcmp(test_env("X86_WAIT_LOOPS_IDLE"), "0"));
        st->region_supervisor_memory = region_supervisor_memory;
        native_reset();
    }
}

template<variants V>
void core<V>::native_reset() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st) return;
        if (native_executing) {
            fprintf(stderr, "[x86-native] fatal: native_reset while generated code is active\n");
            abort();
        }
        native_cap_reset_pending = false;
        native_fault_ci_owner = nullptr;
        native_fault_ci_cell = UINT32_MAX;
        native_code_write_ci_resume_pending = false;
        native_memory_reflect_ci_resume_pending = false;
        native_code_write_ci_resume_exit_after_retry = false;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        if (st->host_dispatch && host_dispatch_reset) host_dispatch_reset(bus_ptr);
#if !defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        native_host_dispatch_fallback = nullptr;
        native_host_dispatch_aperture = nullptr;
#endif
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        native_host_dispatch_resolver = nullptr;
        native_host_dispatch_dynamic_boundary = nullptr;
        native_host_dispatch_forced_boundary = nullptr;
        native_host_dispatch_owner_handoff = nullptr;
        native_host_dispatch_guard_handoff = nullptr;
        native_host_dispatch_validation_handoff = nullptr;
        native_host_dispatch_validation_many_handoff = nullptr;
        native_host_dispatch_validation_region_handoff = nullptr;
        std::fill(std::begin(native_validation_load_pc), std::end(native_validation_load_pc), 0);
        native_validation_fault_handoff = nullptr;
        native_dispatch_validation_owner = nullptr;
#endif
        native_host_dispatch_state_key = ~0ull;
        native_host_dispatch_user_key_valid = false;
        native_cs_limit_pin = 0xFFFF'FFFFu;
        native_cs_pin_generation = 0;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
#if defined(PC_CI_RUNTIME_PROFILES)
        note_aperture_profile();
#endif
#endif
#endif
        J::drain(st);
#if defined(EMUSYNE_X64_PARA)
        st->x64_host_x87 = fpu.mode == X87::core::DIRECT_HARDWARE;
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        J::retire_profile_generation(st);
        st->profile_generation++;
#endif
        {
            std::lock_guard<std::mutex> lk(st->pend_m);
            for (auto &v : st->pend) v.clear();
            for (auto &slot : st->pend_ring) slot.store(nullptr, std::memory_order_relaxed);
            st->pend_drained.store(st->pend_head.load(std::memory_order_relaxed),
                                   std::memory_order_relaxed);
        }
        J::catalog_save(st);
        J::catalog_clear_loaded(st);
        st->upgrade_ready.store(nullptr, std::memory_order_relaxed);
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        st->upgrade_deferred = nullptr;
#endif
        st->upgrade_waiting.clear();
        st->upgrade_candidates.clear();
        if (st->upgrade_ring) st->upgrade_ring_drained = st->upgrade_ring->pushes;
        st->checked_demotion_queue.clear();
        st->checked_ram_runs = {};
        st->cache.clear();
        if (st->lcache)
            memset(st->lcache.get(), 0,
                   sizeof(typename J::link_cache_entry) * st->lc_entries);
        if (st->slcache)
            memset(st->slcache.get(), 0,
                   sizeof(typename J::link_cache_entry) * st->sl_entries);
        for (auto &ranges : st->fault_ranges) ranges.clear();
        ++st->fault_clear_epoch;
        ++st->fault_publish_epoch;
        st->fault_sites_published = 0;
        st->copied_code.release();
        MIR_gen_finish(st->ctx);
        MIR_finish(st->ctx);
        st->ctx = J::create_mir_context();
        J::finish_worker_contexts(st);
        for (size_t n = 0; n < J::state::CTX_MAX; n++) {
            st->code_lo[n].store(0, std::memory_order_relaxed);
            st->code_hi[n].store(0, std::memory_order_relaxed);
        }
        st->layout_ready = false;
        st->driver = nullptr;
        st->region_continuation = nullptr;
        st->copied_landing = nullptr;
        for_each_retained_decoded([](decoded_block &block) {
            block.native = nullptr;
            block.native_family = nullptr;
            block.native_live = false;
            block.native_attach_attempted = false;
            block.ci_hot_qualified = false;
        });
        native_mask_refresh();
    }
}

template<variants V>
void core<V>::set_native_hypercall_planner(x86_native_hypercall_plan_t planner) {
    if (native_hypercall_planner == planner) return;
    native_hypercall_planner = planner;
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st) return;
        native_reset();
        st->native_hypercall_plan = planner;
    }
}

template<variants V>
void core<V>::native_reattach_decoded() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        if (!native_state) return;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        for (const auto &[key, block] : persistent_current) {
            if (!block || !block->valid) continue;
            if (!code_page_version) continue;
            bool current = true;
            for (u32 n = 0; n < block->page_count; n++)
                current &= code_page_version[block->source_page(n)] == block->source_version(n);
            if (!current) continue;
            native_attach(*block);
        }
#else
        for_each_retained_decoded([this](decoded_block &block) {
            if (block.valid) native_attach(block);
        });
#endif
    }
}

template<variants V>
void core<V>::native_restart_catalog() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st || st->catalog_path.empty() || !code_page_version) return;
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (!native_host_dispatch_backend_available()) return;
#endif
        J::catalog_load(st);
        J::catalog_start(this, st);
    }
}

template<variants V>
bool core<V>::native_prepare_compiler_layout() {
    if constexpr (traits::timing_p5 || traits::timing_p6) {
        using J = x86_native_jit<V>;
        auto *st = static_cast<typename J::state *>(native_state);
        if (!st) return false;
        if (st->layout_ready) return true;
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (st->host_dispatch && !native_host_dispatch_backend_available()) {
            fprintf(stderr,
                    "[x86-native] fatal: HOT/SLOW driver construction requires "
                    "the complete always-on host-MMU aperture backend\n");
            std::abort();
        }
#else
        if (st->host_dispatch &&
            (!host_dispatch_publish || !native_host_dispatch_context_aperture)) {
            fprintf(stderr,
                    "[x86-native] fatal: PC_CI_NATIVE_HOST_DISPATCH requires "
                    "the process host-MMU/context aperture\n");
            std::abort();
        }
#endif
#endif
        J::install_native_pointers(this);
        st->layout = J::make_layout(this);
        st->continuation_target_offset = static_cast<u64>(
            reinterpret_cast<uintptr_t>(&native_continuation_target) -
            reinterpret_cast<uintptr_t>(this));
        st->layout_ready = true;
        J::build_driver(this, st);
        return true;
    }
    return false;
}
