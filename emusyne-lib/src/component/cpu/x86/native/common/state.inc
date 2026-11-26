
    enum : u8 {
        FPV_32 = 0,
        FPV_64 = 1,
        FPV_ANY = 2,
        FPV_32_WIDE = 3,
        FPV_NONE = 4,
        FPV_COUNT = 4,
    };
    enum : u8 {
        X87_NOTE_SHARED = 0,
        X87_NOTE_DIRECT = 1,
        X87_NOTE_NONE = 2,
        X87_NOTE_SPECIALIZED = 3,
    };
    struct native_family;

    struct fault_site {
        u32 guest_offset{};
        u32 settle_prefix{};
        u16 decoded_cycles{};
        u16 cell{};
        u16 recipe{UINT16_MAX};
        u8 asize32{};
        u8 kind{};
        u16 x87_opc{}; // last completed x87 FOP | 0x8000 (FOP 0 is real), zero when unchanged
        u32 x87_eip_offset{};
        i8 x87_data_seg{-1};
        u8 x87_note_recipe_slot{UINT8_MAX};
        u8 x87_dirty_mask{};
        u8 x87_live_mask{};
        u8 mmx_live_mask{};
        u8 xmm_live_mask{};
        u8 xmm_recipe_slot{UINT8_MAX};
        u8 x87_top_recipe_slot{UINT8_MAX};
        i8 x87_top_adjust{};
        u8 x87_value_width{};
        bool x87_exact_bank{};
        u8 x87_wide_clear{};
        u8 x87_side_mask{};
        u8 rep_cycle_recipe_slot{UINT8_MAX}; // the REP's count: ECX, or CX with a16.
        bool rep_entry_count{};
        u32 rep_element_cycles{};
        u8 x87_meta_recipe_slot{UINT8_MAX};
        u8 region_recipe_slot{UINT8_MAX};
        u8 flag_context_mask{}; // A SUB-family producer's carry is ARM's no-borrow, inverted for x86's CF.
        bool nzcv_in_pstate{};
        bool nzcv_carry_inverted{};
        bool x87_c1_clear{};
        bool x64_native_flags{};
        u8 x64_string_opcode{}; // a 16-bit address: SI/DI wrap at 64K.
        u8 x64_string_based{};
        u8 x64_string_segs{};
        u8 x64_rep_recipe_slot{UINT8_MAX};
        u16 x64_cell_end{};
        u8 x64_cell_length{};
        u16 x64_cell_cycles{};
        bool x64_cell_end_c1_clear{};
    };
    static constexpr u16 X64_CELL_TERMINAL = UINT16_MAX;
    enum fault_site_kind : u8 {
        FSK_RAW_ACCESS = 0,
        FSK_RAW_COMMIT = 1,
        FSK_HELPER_RETURN = 2,
        FSK_DIVIDE_ERROR = 3,
        FSK_ALIGNED_ACCESS = 4,
        FSK_SERVICE_THUNK = 5,
        FSK_REP_CHECKPOINT = 6,
        FSK_FP_EXCEPTION = 7,
    };
    // #MF 16, #XM 19. #XM leaves its destination as it was; #MF reports an earlier instruction's
    // error before this one runs.
    static bool reflect_fp_error(C &cpu, u8 vector, u64 pc, const u64 *gprs,
                                 const u64 *simd_low, const u64 *flags, const void *fxsave) {
#if defined(EMUSYNE_X64_PARA)
        typename C::native_fault_site_info owner;
        if (!cpu.native_executing || !gprs || !flags || !fxsave ||
           !cpu.native_fault_site_lookup(pc, owner) ||
           (owner.kind != FSK_FP_EXCEPTION && owner.kind != FSK_RAW_ACCESS && owner.kind != FSK_ALIGNED_ACCESS))
            return false;
        cpu.host_mmu_fault_publish_native(gprs, pc, simd_low, flags, fxsave);
        {
            static std::atomic<u64> delivered[2]{};
            const u64 n = delivered[vector == 19].fetch_add(1, std::memory_order_relaxed) + 1;
            if (n <= 8 || !(n & (n - 1)))
                fprintf(stderr, "[para-fp] #%s %llu at eip=%08x cw=%04x sw=%04x mxcsr=%08x cr0.ne=%u cr4.osxmmexcpt=%u\n",
                    vector == 19 ? "XM" : "MF", static_cast<unsigned long long>(n), owner.guest_eip, cpu.fpu.cw,
                    cpu.fpu.status(), cpu.mxcsr, (cpu.regs.CR0 >> 5) & 1, (cpu.regs.CR4 >> 10) & 1);
        }
        if (vector == 19) {
            if (cpu.regs.CR4 & (1u << 10)) cpu.fault(19); // #XM when the OS requested it
            cpu.fault(6); // otherwise the PIII reports #UD
        }
        // CR0.NE=0: FERR#, IRQ 13.
        if (!(cpu.regs.CR0 & 0x20)) cpu.host_mmu_bail(false);
        cpu.fault(16);
#else
        return false;
#endif
    }

    // TS and EM checks raise the guest's #NM or #UD.
    static bool reflect_device_unavailable(C &cpu, u64 pc, const u64 *gprs,
                                           const u64 *simd_low, const u64 *flags, const void *fxsave) {
#if defined(EMUSYNE_X64_PARA)
        typename C::native_fault_site_info owner;
        // TEMP: why a #NM wasn't the guest's
        if (!cpu.native_executing) { x86_nm_why[0]++; return false; }
        if (!gprs || !flags || !fxsave) { x86_nm_why[1]++; return false; }
        if (!cpu.native_fault_site_lookup(pc, owner)) { x86_nm_why[2]++; return false; }
        if (owner.kind != FSK_FP_EXCEPTION && owner.kind != FSK_RAW_ACCESS && owner.kind != FSK_ALIGNED_ACCESS) { x86_nm_why[3]++; x86_nm_kind[owner.kind & 15]++; return false; }
        x86_nm_kind[owner.kind & 15]++;
        if (!owner.ci_owner || owner.cell == UINT16_MAX) { x86_nm_why[4]++; return false; }
        const auto *block = static_cast<const typename C::decoded_block *>(owner.ci_owner);
        if (owner.cell >= block->cells.size()) { x86_nm_why[5]++; return false; }
        const auto &c = block->cells[owner.cell];
        const u32 op = c.opcode, two = c.opcode2;
        const bool fpu = op == 0x9b || (op >= 0xd8 && op <= 0xdf) ||
            (op == 0x0f && ((two >= 0x10 && two <= 0x17) || (two >= 0x28 && two <= 0x2f) || (two >= 0x50 && two <= 0x7f) ||
                          two == 0xae || two == 0xc2 || (two >= 0xc4 && two <= 0xc6) || two >= 0xd0));
        if (!fpu) { x86_nm_why[6]++; x86_nm_op[two == 0 || op != 0x0f ? (op & 255) : 256 + two]++; return false; }
        x86_nm_why[7]++;
        cpu.host_mmu_fault_publish_native(gprs, pc, simd_low, flags, fxsave);
        cpu.host_mmu_bail(false);
#else
        return false;
#endif
    }

    static bool reflect_alignment_error(C &cpu, u64 pc, const u64 *gprs,
                                         const u64 *simd_low, const u64 *flags,
                                         const void *fxsave) {
#if defined(EMUSYNE_X64_PARA)
        typename C::native_fault_site_info owner;
        if (!cpu.native_executing || !gprs || !flags ||
           !cpu.native_fault_site_lookup(pc, owner) || owner.kind != FSK_ALIGNED_ACCESS) return false;
        cpu.host_mmu_fault_publish_native(gprs, pc, simd_low, flags, fxsave);
        cpu.fault(13);
#else
        return false;
#endif
    }

    static bool reflect_divide_error(C &cpu, u64 pc, const u64 *gprs,
                                     const u64 *simd_low, const u64 *flags,
                                     const void *fxsave) {
#if defined(EMUSYNE_X64_PARA)
        typename C::native_fault_site_info owner;
        if (!cpu.native_executing || !gprs || !flags ||
           !cpu.native_fault_site_lookup(pc, owner) || owner.kind != FSK_DIVIDE_ERROR) return false;
        cpu.host_mmu_fault_publish_native(gprs, pc, simd_low, flags, fxsave);
        cpu.fault_keep_flags(0);
#else
        return false;
#endif
    }
    struct fault_marker {
        size_t code_offset{};
        u32 site{};
        u16 base_reg{UINT16_MAX};
        u16 recipe{UINT16_MAX};
        u16 access{UINT16_MAX};
    };
    static constexpr u32 RECONSTRUCTION_LOCATION_MAX = 56;
    static_assert(RECONSTRUCTION_LOCATION_MAX >=
                  1 + 8 + 6 + 1 + 1 + 8 + 1 + 8 + 8 + 1 + 1 + 2 + 3);
    static_assert(RECONSTRUCTION_LOCATION_MAX >= 1 + 8 + 6 + 1 + 1 + 8 + 8 + 8 + 1 + 1 + 3 + 3);
    enum reconstruction_location_kind : u8 {
        RL_HREG,
        RL_STACK32,
        RL_STACK64,
        RL_CONSTANT,
        RL_STACK128,
    };
    struct reconstruction_location {
        u64 value{};
        u8 kind{};
        u8 reg{};
    };
    struct reconstruction_recipe {
        u8 count{};
        reconstruction_location location[RECONSTRUCTION_LOCATION_MAX]{};
    };
    struct memory_access_recipe {
        i64 displacement{};
        u64 constant{};
        u16 base{UINT16_MAX}, index{UINT16_MAX};
        u8 scale{1}, size{}, value_register{UINT8_MAX};
        u8 value_register2{UINT8_MAX};
        bool store{}, constant_value{};
        bool operator==(const memory_access_recipe &) const = default;
    };

#if defined(PC_CI_RUNTIME_PROFILES)
    enum profile_marker_kind : u32 {
        PM_BLOCK_ENTRY = 1,
        PM_BLOCK_BODY,
        PM_BLOCK_CELL,
        PM_BLOCK_EPILOGUE,
        PM_BLOCK_BOUNDARY,
        PM_BLOCK_SIDE_EXIT,
        PM_BLOCK_TRAMPOLINE,
        PM_DRIVER_ENTRY = 16,
        PM_DRIVER_RESUME,
        PM_DRIVER_DEADLINE,
        PM_DRIVER_RETSTACK,
        PM_DRIVER_EDGE,
        PM_DRIVER_APERTURE,
        PM_DRIVER_L1,
        PM_DRIVER_L2,
        PM_DRIVER_HOST_DISPATCH,
        PM_DRIVER_RESOLVER,
        PM_DRIVER_EXIT,
        PM_DRIVER_L2_WAY,
        PM_DRIVER_L2_REFILL,
        PM_DRIVER_L2_MISS,
        PM_DRIVER_RESOLVER_CALL,
        PM_DRIVER_RESOLVER_RELOAD,
        PM_DRIVER_VALIDATION,
        PM_DRIVER_HASH,
        PM_DRIVER_SLOW_LOOKUP,
        PM_DRIVER_GUARD_CI,
        PM_DRIVER_OWNER_CI,
        PM_DRIVER_VALIDATE_CI,
        PM_ENTRY_THUNK = 40,
        PM_NATIVE_C_SEAM,
        PM_NATIVE_X87_PUBLISH,
        PM_PARA_ENTRY = 100,
        PM_PARA_BODY,
        PM_PARA_RETIRE,
        PM_PARA_SCHEDULER,
        PM_PARA_APERTURE,
        PM_PARA_COLD,
        PM_PARA_LOOP_BOOKKEEPING,
    };
    static constexpr u64 PROFILE_MARKER_BIT = UINT64_C(1) << 63;
    struct profile_marker {
        size_t code_offset{};
        u32 kind{};
        u32 index{};
    };
    struct profile_cell {
        u32 guest_eip{};
        u8 opcode{}, opcode2{}, modrm{}, length{};
    };
    struct profile_record {
        u64 sequence{}, generation{};
        u64 born_unix_ns{}, retired_unix_ns{};
        uintptr_t code_base{};
        size_t code_len{}, context{};
        u32 guest_eip{}, physical_start{}, icount{}, byte_span{};
        u32 cfg_blocks{};
        u64 code_hash{}, required_mask{};
        u8 mode{}, fp_variant{}, memory_tier{};
        bool driver{};
        bool entry_thunk{};
        std::vector<profile_marker> markers;
        std::vector<profile_cell> cells;
        std::vector<u8> code;
        std::vector<u8> guest_code;
    };

#endif
    struct native_block {
        key_t key{};
        native_family *family{};
        void *entry{};
        void *machine_code{};
        size_t machine_code_len{};
        void *para_body{};
        size_t para_bytes{};
#if X86_JIT_X64_PIN
        bool para_attempted{};
        void *x64_flags_entry{};
#endif
        u8 para_reject_reason{};
        u16 para_reject_opcode{};
        u64 modeled_sum{};
        std::atomic<u32> hotness{0};
        u32 upgrade_trigger{};
#if defined(PC_CI_RUNTIME_PROFILES)
        u32 enqueue_hotness{};
#endif
        u32 icount{};
        bool mutates_mask{};
        bool synchronous_exit{};
        u64 required_mask{~0ull};
        u64 snap_mask{};
        u8 snap_x87mode{};
        u32 cs_pin_limit{};
        u8 fp_variant{FPV_ANY};
        u32 source_span_start[2]{UINT32_MAX, UINT32_MAX};
        u32 source_span_end[2]{};
        struct source_span { u32 begin{}, end{}; };
        std::vector<source_span> extra_source_spans;
        u32 source_count{};
        source_span source(u32 n) const {
            return n < 2 ? source_span{source_span_start[n], source_span_end[n]}
                         : extra_source_spans[n - 2];
        }
        bool checked_write{};
        bool checked_write_all{};
        std::vector<u64> checked_write_cells;
        std::vector<u64> checked_memory_cells;
        std::vector<u64> sse_exact_cells;
        bool checked_memory{};
#if defined(PC_CI_RUNTIME_PROFILES)
        u8 compiled_once{};
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        bool lockstep_checked_once{};
#endif
        u32 *owner_vp{};
        // The slow link cache's sets that have held this code, while there are few of them.
        static constexpr u32 slow_sets_kept = 14;
        std::array<u16, slow_sets_kept> slow_sets{};
        u8 slow_set_count{};
        void note_slow_set(u32 set) {
            if (slow_set_count > slow_sets_kept) return;
            for (u32 n = 0; n < slow_set_count; ++n)
                if (slow_sets[n] == set) return;
            if (slow_set_count < slow_sets_kept) slow_sets[slow_set_count] = static_cast<u16>(set);
            ++slow_set_count;
        }
        u32 edge_eip[2]{};
        void *edge_entry[2]{};
        u64 edge_req[2]{};
        u64 edge_agen{};
        u32 edge_vv[2]{};
        native_block *edge_tgt[2]{}; // rs_call: near-CALL terminal, E8 / FF /2. rs_ret: near-RET terminal, C2/C3.
        u8 rs_call{}, rs_ret{};
        u32 rs_fallthrough{};
        bool wait_loop{};
        // An interrupt window: the kernel's idle loop, sti; nop; nop; cli.
        i32 wait_cycle_delta{};
        u32 wait_cycle_cost{};
        u16 wait_cycle_icount{};
        bool wait_cycle_window{};
        u8 wait_chain_role{};
        i32 wait_chain_pred{};
        i32 wait_chain_head{};
        u32 wait_chain_cost{};
        u16 wait_chain_icount{};
        bool wait_chain_window{};
        u32 redge_eip{};
        u64 redge_req{};
        u64 redge_agen{};
        u32 redge_vv{};
        void *redge_entry{};
        u8 state{};
        u8 optimization_level{2};
        bool baseline_attempted{};
        bool upgrade_requested{};
        native_block *upgrade_from{};
        native_block *ready_next{};
        std::unique_ptr<native_block> optimized;
        std::vector<cell_t> cells;
        std::unique_ptr<native_region_layout> region;
        u16 ci_cell(u32 instruction) const {
            return static_cast<u16>(region ? region->sites[instruction].ci_cell : instruction);
        }

        bool has_ci_cell(u32 cell) const {
            return region ? region->has_ci_cell(cell) : cell < icount;
        }
        std::vector<fault_site> fault_sites;
        std::vector<fault_marker> fault_markers;
        std::vector<std::pair<u32, u32>> checkpoint_exits;
        std::vector<reconstruction_recipe> reconstruction_recipes;
        std::vector<memory_access_recipe> memory_access_recipes;
        std::optional<native_ci::sequence::publication> baseline_publication;
        bool copied_baseline{};
        struct service_site {
            cell_t *cell{};
            void (*service)(C *, cell_t *, u32, u32, u64, u32, u64){};
            u32 guest_offset{}, prefix{}, next_offset{}, gate_cycles{};
            u32 fault_site{UINT32_MAX};
            u16 ci_cell{};
        };
        std::vector<service_site> service_sites;
        std::vector<u8> landing_checks;
        u64 baseline_required_mask{};
        const std::vector<reconstruction_recipe> *shared_recipes{};
        const std::vector<reconstruction_recipe> &recipe_table() const {
            return shared_recipes ? *shared_recipes : reconstruction_recipes;
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        std::vector<profile_marker> profile_markers;
#endif
        std::atomic<u8> async_state{0};
        void *async_entry{};
        size_t code_context{};
        u32 dbg_eip{};
        u32 catalog_compiled_linear{};
        u64 catalog_priority{UINT64_MAX};
        u64 catalog_current_order{UINT64_MAX};
        std::atomic<u8> catalog_state{0};
        typename C::host_dispatch_owner host_dispatch_owner_cell{};
    };

    struct catalog_key {
        key_t key{};
        u32 compiled_linear{};
        u8 fp_variant{};
        u8 memory_tier{};
        bool operator==(const catalog_key &o) const {
            return key == o.key && compiled_linear == o.compiled_linear &&
                   fp_variant == o.fp_variant && memory_tier == o.memory_tier;
        }
    };
    struct catalog_key_hash {
        size_t operator()(const catalog_key &k) const {
            size_t h = key_hash_t{}(k.key);
            h ^= static_cast<size_t>(k.compiled_linear) * size_t{0x9e3779b1u};
            h ^= (static_cast<size_t>(k.fp_variant) << 1) |
                 (static_cast<size_t>(k.memory_tier) << 4);
            return h;
        }
    };

    struct link_cache_entry {
        u64 req{};
        u64 agen{};
        void *entry{};
        u32 eip{};
        u32 tphys{};
        u32 vv{};
        u64 mode_key{};
    };


    struct fault_range {
        uintptr_t lo{}, hi{};
        native_block *block{};
    };
    static constexpr u32 LINK_CACHE_DEFAULT = 4096;
    static constexpr u32 SLOW_LINK_DEFAULT = 65536;

    struct native_family {
        key_t key{};
        u32 compiled_linear{};
        bool precision_variants{};
        std::unique_ptr<native_block> artifact[FPV_COUNT][3];
        u8 memory_tier{};
        bool checked_write_all{};
        std::vector<u64> checked_write_cells;
        std::vector<u64> checked_memory_cells;
        std::vector<u64> sse_exact_cells;
        std::unordered_map<u32, u32> sse_cold_exits;
        std::vector<u8> demotion_strikes;
        std::vector<std::unique_ptr<native_block>> retired_artifacts;
        native_block *copied_continuation[FPV_COUNT][3]{};
        bool copied_continuation_attempted[FPV_COUNT][3]{};
        std::unordered_map<u32, native_block *> code_write_continuation;
        void retire_continuations() {
            for (auto &precision : copied_continuation)
                for (auto *&body : precision) body = nullptr;
            for (auto &precision : copied_continuation_attempted)
                for (bool &attempted : precision) attempted = false;
            code_write_continuation.clear();
        }
        bool deferred_tail{};
    };

    [[nodiscard]] static bool checked_write_cell(const std::vector<u64> &mask, u32 cell) {
        const size_t word = cell >> 6;
        return word < mask.size() && (mask[word] & (UINT64_C(1) << (cell & 63))) != 0;
    }

    static void set_checked_write_cell(std::vector<u64> &mask, u32 cell) {
        const size_t word = cell >> 6;
        if (mask.size() <= word) mask.resize(word + 1);
        mask[word] |= UINT64_C(1) << (cell & 63);
    }
    static constexpr u8 checked_demotion_strikes = 3;
    static constexpr u32 checked_demotion_run = 4096;
    static u32 checked_ram_slot(const u32 *site) {
        return static_cast<u32>(((reinterpret_cast<uintptr_t>(site) >> 2) * UINT64_C(0x9E3779B97F4A7C15)) >> 52);
    }

    static bool clear_checked_write_cell(std::vector<u64> &mask, u32 cell) {
        if (!checked_write_cell(mask, cell)) return false;
        mask[cell >> 6] &= ~(UINT64_C(1) << (cell & 63));
        return true;
    }

    [[nodiscard]] static bool any_checked_cell(const std::vector<u64> &mask) {
        for (u64 word : mask)
            if (word) return true;
        return false;
    }

    static void apply_checked_write_policy(native_block &artifact,
                                           const native_family &family) {
        artifact.checked_write = family.memory_tier >= 1;
        artifact.checked_memory = family.memory_tier >= 2;
        artifact.checked_write_all = family.checked_write_all;
        artifact.checked_write_cells = family.checked_write_cells;
        artifact.checked_memory_cells = family.checked_memory_cells;
        artifact.sse_exact_cells = family.sse_exact_cells;
    }

    static void apply_ci_checked_write_policy(C *cpu, block_t &block, const native_family &family) {
        if (family.memory_tier != 1) return;
        if (const auto *region = block.region_data()) {
            for (u32 cell : region->node_cells) {
                if (checked_write_cell(family.checked_memory_cells, cell))
                    cpu->promote_ci_checked_memory(block, cell);
                if (family.checked_write_all || checked_write_cell(family.checked_write_cells, cell))
                    cpu->promote_ci_checked_write(block, cell);
            }
            return;
        }
        const u32 count = std::min<u32>(block.instruction_count, block.cells.size());
        for (u32 cell = 0; cell < count; cell++) {
            if (checked_write_cell(family.checked_memory_cells, cell))
                cpu->promote_ci_checked_memory(block, cell);
            if (family.checked_write_all ||
                checked_write_cell(family.checked_write_cells, cell))
                cpu->promote_ci_checked_write(block, cell);
        }
    }

#if defined(PC_CI_RUNTIME_PROFILES)
    enum admission_reason : u8 {
        AR_ENTRY_NOT_LIVE,
        AR_ENTRY_RAW_DEMOTE,
        AR_ENTRY_RF,
        AR_ENTRY_BAIL_ONCE,
        AR_ENTRY_MASK,
        AR_LINK_NOT_LIVE,
        AR_LINK_RAW_DEMOTE,
        AR_LINK_RF,
        AR_LINK_BAIL_ONCE,
        AR_LINK_MASK,
        AR_GENERATED_GUARD,
        AR_DEADLINE,
        AR_SYNC_FLAGS,
        AR_LINK_NULL,
        AR_SIDE_EXIT,
        AR_COUNT,
    };

    enum link_not_live_reason : u8 {
        LNL_UNSUPPORTED_MODE,
        LNL_MIRROR_ALIAS,
        LNL_NO_FAMILY,
        LNL_NO_ARTIFACT,
        LNL_COLD,
        LNL_IN_FLIGHT,
        LNL_COMPILED_UNADOPTED,
        LNL_REJECTED,
        LNL_LIVE_UNPUBLISHED,
        LNL_OTHER,
        LNL_COUNT,
    };

    enum artifact_reject_reason : u8 {
        ARR_DISABLED_FAMILY,
        ARR_CCALL_DISABLED,
        ARR_MIDBLOCK_STATE_MUTATOR,
        ARR_RESERVED_HYPERCALL,
        ARR_OTHER,
        ARR_COUNT,
    };

    struct admission_frame_sample {
        u64 rejected{};
        u64 mask_rejected{};
        u64 x87_rejected{};
        u64 mmx_rejected{};
        u64 native_entries{};
        u64 reasons[AR_COUNT]{};
        u64 link_not_live[LNL_COUNT]{};
        u64 rejected_artifact[ARR_COUNT]{};
        u64 rejected_opcode[512]{};
        u64 mask_bits[64]{};
    };

#endif
#if defined(PC_CI_NATIVE_CCALL_PROFILE)
    enum ccall_helper_kind : u32 {
        CPH_BURST, CPH_READ_CACHED, CPH_WRITE_CACHED, CPH_READ_DIRECT, CPH_WRITE_DIRECT,
        CPH_RMW_RESOLVE, CPH_RMW_COMMIT, CPH_WRITE_RESOLVE,
        CPH_PUSH32, CPH_POP32, CPH_PUSH16, CPH_POP16, CPH_RET32,
        CPH_EXEC_CELL, CPH_X87_REG, CPH_X87_MEM, CPH_X87_SPILL_ONE, CPH_X87_SPILL_ALL,
        CPH_X87_NOTE,
        CPH_DIV_DE, CPH_GP13,
        CPH_MASK_REFRESH, CPH_IRQ_BOUNDARY, CPH_SEG_LOAD, CPH_HYPERCALL,
        CPH_COUNT
    };
#endif

    struct state {
#if defined(X86_SLOW_PROFILE)
        bool slow_census{};
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        std::shared_ptr<cfg_diagnostic::session> compile_diagnostics;
        boundary_diagnostic_config boundary_diagnostics;
        native_memory_watch_config memory_watch;
#endif
        u32 timestamp_tick_divisor{1};
        u32 timestamp_rate_numerator{};
        bool xbox_cpuid{};
        u32 instruction_tick_scale{1};
        MIR_context_t ctx{};
        std::vector<MIR_context_t> worker_ctx;
        std::unordered_map<key_t, std::unique_ptr<native_family>, key_hash_t> cache;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        std::atomic<u64> attempts{0};
        u64 attempt_frame_seq{};
        u64 attempt_frame_last{};
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        bool stats{};
        bool compile_report{};
#endif
        bool ccall{true};
        bool x87fast{true};
        bool x87bulkspill{true};
        bool retstack{true};
        bool spec{true};
        u32 cold_floor{4};
        u32 cold_limit{};
        u32 threshold{};
        bool linkcache{true};
#if defined(PC_CI_NATIVE_HOST_DISPATCH)
        bool host_dispatch{};
        bool host_dispatch_only{};
        u64 host_dispatch_fills{}, host_dispatch_excluded{};
#if defined(PC_CI_NATIVE_HOST_DISPATCH_CI_OWNER)
        u64 host_dispatch_ci_owner_fills{};
#if defined(PC_CI_RUNTIME_PROFILES)
        u64 host_dispatch_ci_handoffs{};
#endif
#endif
#endif
        u32 lc_entries{LINK_CACHE_DEFAULT};
        u32 lc_assoc{1};
        struct link_cache_free {
            void operator()(link_cache_entry *p) const { std::free(p); }
        };
        using link_cache_table = std::unique_ptr<link_cache_entry[], link_cache_free>;
        static link_cache_table allocate_link_cache(u32 entries) {
            static_assert(std::is_trivially_copyable_v<link_cache_entry> &&
                          std::is_trivially_destructible_v<link_cache_entry>);
            return link_cache_table(
                static_cast<link_cache_entry *>(std::calloc(entries, sizeof(link_cache_entry))));
        }
        link_cache_table lcache;
        bool slowlink{true};
        bool sl_refill{true};
        u32 sl_entries{SLOW_LINK_DEFAULT};
        u32 sl_assoc{4};
        link_cache_table slcache;
        u8 x87notemode{X87_NOTE_SPECIALIZED};
        u8 x87precision{X87::core::NATIVE_MIXED};
#if defined(EMUSYNE_X64_PARA)
        bool real_ts{};
        bool real_ts_check{}; // TEMP PARA_REAL_TS_CHECK: every cell checks real TS against the guest's
        bool fpu_guard{};
        i32 fpu_guard_offset{};
        bool x64_host_x87{};
        bool para_skip_x87{};
        bool para_deferred{};
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        native_diagnostic_config diagnostics;
        struct cfg_path_record {
            u64 master{}, cpu{}, region{}, lhs{}, rhs{};
            u32 pc{}, cell{}, block{}, local_cycles{}, kind{}, result{};
        };
        static_assert(sizeof(cfg_path_record) == 64);
        static constexpr u32 cfg_path_capacity = 4096;
        u64 cfg_path_count{}, cfg_path_dumped{};
        std::array<cfg_path_record, cfg_path_capacity> cfg_path{};
#endif
        std::atomic<u64> ccall_cells{0};
        std::atomic<u64> p6simd_cells{0};
        std::atomic<u64> v128_cells{0};
        std::atomic<u64> sse_runs{0}, sse_run_cells{0};
        u64 sse_run_fallbacks{};
        std::atomic<u64> p6_helper_cells{0};
        std::atomic<u64> para_helper_cells{0};
        std::atomic<u64> x87fast_cells{0};
        bool x87inline{true};
        native_block *trace_last_exit{};
        bool para_enabled{}, para_report{}, para_report_gameplay{}, para_stats{};
        bool para_only{};
        bool para_helper{true};
        bool dynamic_timing{};
        bool dynamic_charges{true};
        bool wait_loops_idle{};
        bool region_supervisor_memory{};
        bool sse_v128{true};
        bool sse_runs_enabled{true};
        bool sse_exact_arms{};
        bool sse_fast{};
        bool rep_bulk{true};
        std::atomic<u32> sse_mxcsr_sample{0x1f80};
        bool para_loop_fast_deadline{true};
        bool para_regions_pinned{true};
        bool para_real_mode{true};
        bool para_segmented{false};
        bool para_device{true};
        bool para_regions{true};
        u32 para_helper_mode{15};
        std::vector<u16> para_helper_ops;
        u64 para_report_entry_base{};
        static constexpr u32 para_reason_count = 6, para_opcode_count = 512;
        std::atomic<u64> para_reject_compiles[para_reason_count]{};
        std::atomic<u64> para_opcode_compiles[para_opcode_count]{};
        u64 para_reject_entries[para_reason_count]{}, para_opcode_entries[para_opcode_count]{};
        static constexpr const char *para_reason_name[para_reason_count]{
            "direct", "artifact-policy", "instruction-attributes", "checked-site",
            "memory-capability", "missing-encoding"};
        std::atomic<u64> para_compiles{0};
        u64 para_device_promotions{}, para_device_promote_rejects{};
        u64 para_cs_pinned{}, para_cs_pin_rejects{}, para_cs_pin_retired{};
        struct para_cs_shape { u32 sel, base, limit; u8 mode; u64 compiles; };
        std::vector<para_cs_shape> para_cs_shapes;
        u32 para_cs_limit_pin{0xFFFF'FFFFu};
        bool para_cs_pin_hot{};
        u64 para_entries{}, para_cells{};
        std::atomic<u64> x87inline_cells{0};
#if defined(PC_CI_RUNTIME_PROFILES)
        u64 fistp64_bail_empty{}, fistp64_bail_special{};
        u64 fistp64_bail_low{}, fistp64_bail_high{};
#endif
        std::atomic<u64> string_native_cells{0};
        bool async{};
        bool tiered_compilation{};
        bool mir_upgrades{true};
        u32 baseline_threshold{2};
        u64 baseline_attempts{}, baseline_attempt_ns{};
        native_ci::sequence baseline_image;
        bool baseline_image_busy{};
        native_ci::code_arena copied_code;
        u64 baseline_compiles{}, baseline_rejects{}, baseline_publish_failures{};
        u64 baseline_cs_pinned{};
        u64 mir_cs_pinned{};
        u64 baseline_sse_twins{};
        u64 baseline_host_conditions{};
        std::string baseline_last_error;
        std::map<std::string, u64> baseline_reject_reasons;
        u64 x87_exact_forms[1024]{};
        u64 simd_exact_forms[4096]{};
        std::array<u64, 512> baseline_unsupported_opcode{};
        std::array<u64, 512> gameplay_baseline_unsupported_opcode_base{};
        std::deque<native_block *> upgrade_waiting;
        static constexpr u32 UPGRADE_RING = 1u << 16;
        struct upgrade_ring_t {
            u64 pushes{};
            std::atomic<u32> *slot[UPGRADE_RING]{};
        };
        std::unique_ptr<upgrade_ring_t> upgrade_ring;
        u64 upgrade_ring_drained{}, upgrade_ring_lost{};
        static constexpr size_t UPGRADE_CANDIDATES = 4096;
        std::vector<native_block *> upgrade_candidates;
        std::atomic<native_block *> upgrade_ready{nullptr};
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        native_block *upgrade_deferred{};
#endif
        u64 upgrades_adopted{}, upgrades_discarded{};
        std::atomic<u64> quick_compiles{0}, quick_compile_ns{0};
        std::atomic<u64> upgrade_compiles{0}, upgrade_compile_ns{0};
        x86_native_hypercall_plan_t native_hypercall_plan{};
        x86_mir_layout layout{};
        bool layout_ready{};
        void *driver{};
        void *driver_cold_resume{};
#if X86_JIT_X64_PIN
        void *x64_flags_release{};
        void *x64_canonical_resume{};
        void *x64_raw_canonical_resume{};
        std::array<void *, 9> x64_driver_labels{};
#endif
        std::atomic<i32> seq{0};
        std::atomic<u64> submitted{0}, completed{0}, adopted{0};
#if defined(PC_CI_RUNTIME_PROFILES)
        std::atomic<u64> peak_depth{0}, enqueue_full{0};
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        struct compile_frame_budget {
            u64 wall_ns{}, submitted{}, started{}, completed{}, adopted{}, compile_ns{};
        };
        FILE *compile_frame_record{};
        bool compile_frame_schedule_configured{};
        std::vector<compile_frame_budget> compile_frame_replay;
        std::chrono::steady_clock::time_point compile_frame_begin{};
        size_t compile_frame_index{};
        std::atomic<u64> worker_started{0};
        std::atomic<u64> replay_start_limit{0}, replay_adopt_limit{0};
        std::atomic<u32> replay_workers_active{0};
        std::atomic<bool> replay_frame_open{false};
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        std::atomic<u64> hot_pre_snapshot_full{0}, hot_late_enqueue_full{0};
#endif
        std::string catalog_path;
        bool catalog_load_attempted{}, catalog_loaded{}, catalog_started{};
        std::atomic<bool> catalog_stop{false};
        std::atomic<size_t> catalog_next{0};
        std::atomic<u64> catalog_current_seq{0};
        size_t catalog_limit{SIZE_MAX};
        size_t catalog_workers{1};
        std::vector<std::unique_ptr<native_block>> catalog_owned;
        std::vector<native_block *> catalog_compile_order;
        std::unordered_map<catalog_key, size_t, catalog_key_hash> catalog_lookup;
        std::atomic<u64> catalog_compiled{0}, catalog_rejected{0};
        u64 catalog_hits{}, catalog_misses{};
        u64 catalog_ready_hits{}, catalog_inflight_hits{}, catalog_live_steals{};
        std::mutex idle_m;
        std::condition_variable idle_cv;
        std::atomic<bool> draining{false};
        static constexpr u64 ASYNC_CAP = 2048;
        std::atomic<native_block *> pend_ring[ASYNC_CAP]{};
        std::atomic<u64> pend_head{0};
        std::atomic<u64> pend_drained{0};
        static constexpr u32 PEND_BANDS = 8;
        std::mutex pend_m;
        std::vector<native_block *> pend[PEND_BANDS];
#if defined(PC_CI_RUNTIME_PROFILES)
        u64 cold_submitted{};
        u64 snapshot_count{}, snapshot_bytes{}, snapshot_repeats{};
        std::atomic<u64> promoted_pops{0};
        std::atomic<u64> scan_items{0}, scan_max{0};
        std::atomic<u64> dbg_jobs{0}, dbg_pops{0}, dbg_nullpops{0}, dbg_drained{0};
#endif
        typename C::template rmw_access<u8> rmw8{};
        typename C::template rmw_access<u16> rmw16{};
        typename C::template rmw_access<u32> rmw32{};
        typename C::template rmw_access<u64> rmw64{};
        std::atomic<u64> compiles{0};
#if defined(PC_CI_RUNTIME_PROFILES)
        std::atomic<u64> rejects{0};
#endif
        std::atomic<u64> x87_wide_compiles{0};
        u64 entries_native{}, entries_ci{};
#if defined(PC_CI_RUNTIME_PROFILES)
        u64 attaches{}, reattaches{};
#endif
        u64 indexed_ci_resumes{}, indexed_ci_resume_misses{};
        u64 copied_continuations{}, copied_continuation_builds{};
        u64 guard_copied_resumes{};
        u64 fpu_demotions{};
        u64 guard_rebound_resumes{};
        u64 guard_sibling_jumps{};
        void *copied_landing{};
        void *region_continuation{};
        u64 deferred_fetch_arms{}, deferred_continuations{};
        u64 x87_exact_arms{};
        u64 simd_exact_calls{};
        u64 baseline_cold_islands{};
        u64 continuation_target_offset{};
        std::atomic<u64> compile_ns_total{0};
        std::atomic<u64> para_compile_ns{0}, para_reject_ns{0}, para_rejects{0};
        std::vector<reconstruction_recipe> para_recipes;
        std::vector<reconstruction_recipe> copied_recipes;
        std::unordered_map<u32, std::pair<u16, u8>> copied_recipe_index;
#if defined(PC_CI_RUNTIME_PROFILES)
        std::atomic<u64> compile_ns_max{0}, mir_insns{0};
        u64 gameplay_mir_insns_base{};
        bool compile_stage_report{};
        std::atomic<u64> snapshot_ns_total{0}, frontend_ns_total{0}, mir_ns_total{0};
        std::atomic<u64> finalize_ns_total{0}, adopt_ns_total{0}, adopt_count{0};
#endif
        u64 gameplay_compile_ns_base{}, gameplay_compiles_base{};
        u64 gameplay_baseline_attempts_base{}, gameplay_baseline_attempt_ns_base{};
        u64 gameplay_baseline_compiles_base{}, gameplay_baseline_rejects_base{};
        u64 gameplay_baseline_publish_failures_base{};
#if defined(PC_CI_RUNTIME_PROFILES)
        u64 gameplay_snapshot_count_base{};
        u64 gameplay_snapshot_ns_base{}, gameplay_frontend_ns_base{}, gameplay_mir_ns_base{};
        u64 gameplay_finalize_ns_base{}, gameplay_adopt_ns_base{}, gameplay_adopt_count_base{};
        u64 gameplay_submitted_base{}, gameplay_completed_base{}, gameplay_adopted_base{};
        u64 gameplay_attaches_base{}, gameplay_reattaches_base{}, gameplay_cold_base{};
        u64 gameplay_promoted_base{}, gameplay_raw_promotions_base{}, gameplay_checked_base{};
        u64 gameplay_q4_base{}, gameplay_outstanding_base{};
        std::vector<native_block *> gameplay_submitted_artifacts;
        struct compile_report_tag { u32 frame{}; bool gameplay{}; };
        struct compile_report_sample {
            native_block *block{};
            u32 enqueue_frame{}, complete_frame{};
            u64 compile_ns{};
            bool gameplay{};
        };
        std::atomic<u32> compile_report_frame{0};
        std::mutex compile_report_m;
        std::unordered_map<native_block *, compile_report_tag> compile_report_pending;
        std::vector<compile_report_sample> compile_report_samples;
        std::unordered_set<u32> compile_report_seen_physical;
        std::unordered_set<u64> compile_report_seen_phys_hash;
        u64 gameplay_new_physical{}, gameplay_new_content{}, gameplay_new_shape{};
#endif
        bool gameplay_compile_base_valid{};
#if defined(PC_CI_RUNTIME_PROFILES)
        bool compile_time_report{};
        bool profile_map{};
        bool profile_map_code{true};
        std::string profile_map_path;
        std::mutex profile_map_m;
        static constexpr size_t profile_capacity = size_t{1} << 19;
        std::vector<profile_record> profile_records;
        u64 profile_dropped{};
        struct profile_guest_snapshot { u64 hash{}; std::vector<u8> bytes; };
        std::unordered_map<native_block *, profile_guest_snapshot> profile_guest_snapshots;
        std::atomic<u64> profile_record_seq{0};
        u64 profile_generation{};
#endif
        static constexpr size_t CTX_MAX = static_cast<size_t>(WorkPool::CAP) + 1;
        std::mutex code_context_mutex[CTX_MAX];
        std::atomic<uintptr_t> code_lo[CTX_MAX]{}, code_hi[CTX_MAX]{};
#if defined(PC_CI_RUNTIME_PROFILES)
        std::atomic<u64> bail[512]{};
#endif
#ifdef PC_CI_NATIVE_CCALL_PROFILE
        static constexpr u32 ccall_exec_keys = 512 * 256;
        static constexpr u32 ccall_site_slots = 1u << 18;
        struct ccall_site_sample {
            uintptr_t pc{};
            u64 count{};
            u32 kind{};
        };
        u64 ccall_exec[ccall_exec_keys]{};
        u64 hypercall_exec[256]{};
        u64 string_exec[10 * 3 * 2 * 2]{};
        u64 x87fast_exec[256]{};
        u64 x87fast_rf_exec[256 * 8]{};
        u64 x87fast_fallback_exec[8]{};
        u64 x87fast_reason_kind_exec[8 * 256]{};
        u64 ccall_helper[CPH_COUNT]{};
        std::unique_ptr<ccall_site_sample[]> ccall_sites{
            std::make_unique<ccall_site_sample[]>(ccall_site_slots)};
        u64 ccall_site_overflow{};
        u64 ccall_boundary_success[2]{};
        u64 ccall_boundary_exit[2]{};
        u64 ccall_boundary_input[4][2]{};
        u64 ccall_aperture_after[3]{};
        u64 ccall_aperture_publish[6]{};
        u64 ccall_aperture_fallback_stage[3]{};
        u64 ccall_mem_seg[4][6]{};
        u64 ccall_mem_width[4][4]{};
        u64 ccall_mem_flat[4]{};
        u64 ccall_mem_straddle[4]{};
        u64 ccall_mem_linear_bin[4][16]{};
        u64 ccall_mem_checked[4]{};
        static constexpr u32 ccall_write_page_slots = 1u << 14;
        struct ccall_write_page_sample {
            u32 page_tag{};
            u64 count{};
        };
        std::unique_ptr<ccall_write_page_sample[]> ccall_write_pages{
            std::make_unique<ccall_write_page_sample[]>(ccall_write_page_slots)};
        u64 ccall_write_page_overflow{};
        std::unique_ptr<ccall_write_page_sample[]> ccall_write_phys_pages{
            std::make_unique<ccall_write_page_sample[]>(ccall_write_page_slots)};
        u64 ccall_write_phys_page_overflow{};
        u64 ccall_write_phys_unresolved{};
        u64 ccall_write_phys_nonram{};
        u64 x87_spill_slots{};
        u64 ccall_profile_frames{};
#endif
        u64 bs_side{}, bs_deadline{};
#if defined(PC_CI_RUNTIME_PROFILES)
        u64 bs_flags{}, bs_linknull{}, bs_notlive{}, bs_rf{}, bs_mask{};
        bool admission_census{};
        admission_frame_sample admission_frame{};
        std::vector<admission_frame_sample> admission_frames;
        u64 admission_native_entry_base{};
        std::unordered_set<native_block *> admission_unique_rejected;
        std::unordered_set<native_block *> admission_unique_x87;
        std::unordered_set<native_block *> admission_unique_mmx;
        std::unordered_map<native_block *, u64> admission_x87_narrow_rejected;
        std::unordered_map<native_block *, u32> admission_reject_class;
        bool stage_census{}, flag_census{};
        u64 flag_census_frame{};
        bool div_census{};
        bool frame_coverage{};
#endif
        u8 write_through_mask{};
        bool el1_direct_read{};
        bool fault_ucontext{};
        bool fault_site_meta{};
        bool fault_flag_pin{};
        bool fault_flag_nzcv{};
        std::vector<fault_range> fault_ranges[CTX_MAX];
        struct fault_memo {
            uintptr_t pc{};
            u64 epoch{};
            const native_block *block{};
            const fault_marker *marker{};
        };
        mutable std::array<fault_memo, 256> fault_memos{};
        u64 fault_clear_epoch{1}, fault_publish_epoch{1};
        size_t fault_sites_published{};
        u64 raw_commit_faults{};
        u64 raw_write_promotions{};
        u64 wait_chain_renotes{};
        u64 checked_memory_promotions{};
        u64 checked_demotions{};
        u64 checked_repromotions{};
        struct checked_ram_run { const u32 *site; u32 count; };
        std::array<checked_ram_run, 4096> checked_ram_runs{};
        std::vector<std::pair<native_block *, u32>> checked_demotion_queue;
        u64 sse_exact_promotions{};
        u64 sse_cold_exits{};
#if defined(PC_CI_RUNTIME_PROFILES)
        u64 sc_stage_fault{};
        u64 sc_fstore{};
        u64 sc_fstore_bytes{};
        u64 sc_raw_stage{};
        u64 sc_raw_flag_bytes{};
        u64 sc_nzcv_producer{}, sc_nzcv_mrs{}, sc_nzcv_commit{};
        u64 sc_nzcv_pstate_bool{}, sc_nzcv_pstate_branch{}, sc_nzcv_packed_branch{};
        u64 sc_nzcv_cfg_branch{}, sc_nzcv_cfg_restore{};
        u64 sc_nzcv_mrs_reason[8]{};
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        u64 sc_div[6]{}; // DIV8, IDIV8, DIV16, IDIV16, DIV32, IDIV32
        u64 gameplay_sc_div_base[6]{};
        u64 sc_code_offspan{};
        u64 edge_fills{};
        u64 edge_refreshes{};
        u64 rs_fills{};
        u64 mirror_va{};
        u64 lc_fills{}, lc_conflicts{}, lc_refreshes{};
        u64 sl_fills{}, sl_conflicts{}, sl_refreshes{};
        u64 sl_hits{}, sl_misses{}, sl_refills{};
        u64 lc_m_cs{}, lc_m_walk{}, lc_m_remap{}, lc_m_mask{}, lc_m_version{}, lc_m_ghost{};
        u64 q4_recompiles{};
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        u64 tc_kind[8]{};
        u64 tc_xpage[8]{};
        u64 rs_slot[8]{};
        u64 rs_guard_why[4]{};
        u64 rs_after_raw{};
        std::unordered_map<u32, std::array<u64, 3>> rs_eip;
        std::unordered_map<u64, std::array<u64, 2>> rs_slow_key;
        u64 flushes{};
#endif
        static constexpr size_t CAP = size_t{1} << 20;
    };

    static bool checked_cell_runs_done(const state *st, const native_block &nb, u32 cell) {
        const uintptr_t code = reinterpret_cast<uintptr_t>(nb.machine_code);
        for (const auto &marker : nb.fault_markers) {
            if (marker.site >= nb.fault_sites.size()) continue;
            const auto &fault = nb.fault_sites[marker.site];
            if (fault.cell != cell || (fault.kind != FSK_RAW_ACCESS && fault.kind != FSK_RAW_COMMIT)) continue;
            const auto *site = reinterpret_cast<const u32 *>(code + marker.code_offset);
            const auto &run = st->checked_ram_runs[checked_ram_slot(site)];
            if (run.site != site || run.count < checked_demotion_run) return false;
        }
        return true;
    }
