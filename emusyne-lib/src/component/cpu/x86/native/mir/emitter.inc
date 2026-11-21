
    struct ectx {
        enum nzcv_reason : u32 {
            NZR_CLOBBER, NZR_BRANCH, NZR_CALL, NZR_PARTIAL, NZR_RAW_FAULT,
            NZR_COND, NZR_BOUNDARY, NZR_OTHER, NZR_COUNT
        };
        MIR_context_t mc{};
        MIR_item_t fi{};
        const x86_mir_layout *L{};
        state *st{};
        native_block *nb{};
        const cell_t *cells{};
        u32 ncells{};
        u8 cpl{};
        MIR_reg_t cpu{}, veip{}, gret{}, gnext{}, gmask{}, gpc{}, region_pc{};
        MIR_reg_t checkpoint_base{};
        MIR_reg_t gbudget{}, tclk{}, tclk2{};
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        MIR_reg_t region_retired{};
#endif
#if X86_JIT_SHARED_BOUNDARY && (!X86_JIT_GPR_PIN || X86_JIT_GPR_PIN_CALLER)
        MIR_reg_t gsource{}, gentry{};
#endif
        MIR_label_t Lexit{};
        struct ci_exit_state {
            MIR_label_t entry{};
            MIR_reg_t prefix{}, offset{}, index{};
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            MIR_reg_t retired{};
#endif
        };
        ci_exit_state *region_ci_exit{};
        MIR_reg_t t0{}, t1{}, t2{}, t3{}, t4{}, t5{}, raw_probe{};
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        MIR_reg_t lockstep_raw_linear{}, lockstep_segment_base{};
        MIR_reg_t raw_watch_value{}, native_load_watch_address{};
        MIR_reg_t cfg_trace_count_ptr{}, cfg_trace_count{}, cfg_trace_slot{}, cfg_trace_master{};
        MIR_reg_t cfg_trace_lhs{}, cfg_trace_rhs{};
#endif
        MIR_reg_t oa{}, ob{}, ores{}, tval{}, tea{}, tcnt{}, taddr{}, tfn{}, rmwa{}, rmwe{}, rmwm{};
#if X86_JIT_X64_PIN
        MIR_reg_t tpiece{};
#endif
        bool rep_cycle_live{};
        MIR_reg_t rep_entry{}, rep_left{};
        i64 rep_m{};
#if defined(PC_CI_NATIVE_RAW_BLOCK_BASE)
        MIR_reg_t raw_read_base{}, raw_write_base{};
#endif
        MIR_reg_t checked_helper_raw{};
        MIR_reg_t greg[8]{};
        bool gload[8]{}, gdirty[8]{};
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        bool block_force_slow{};
#endif
        bool raw_read{};
        bool raw_write{};
        bool el1_direct_read{};
        bool self_write_check_pending{};
        bool checked_read_active() const {
            return nb->checked_memory ||
                checked_write_cell(nb->checked_memory_cells, nb->ci_cell(k));
        }

        bool raw_read_active() const { return raw_read && !checked_read_active(); }
        bool checked_write_active() const {
            if (checked_read_active() || nb->checked_write_all) return true;
            return checked_write_cell(nb->checked_write_cells, nb->ci_cell(k));
        }

        bool raw_write_active() const { return raw_write && !checked_write_active(); }
        void begin_self_write_watch() {
            if (self_write_check_pending) return;
#if !(defined(__aarch64__) && X86_JIT_GPR_PIN) && !defined(EMUSYNE_X64_PARA)
            for (u32 n = 0; n < 2; n++) {
                e2(MIR_MOV, m(MIR_T_U32, L->checked_source_start[n], cpu),
                   i(nb->source_span_start[n]));
                e2(MIR_MOV, m(MIR_T_U32, L->checked_source_end[n], cpu),
                   i(nb->source_span_end[n]));
            }
#endif
            e2(MIR_MOV, m(MIR_T_U8, L->checked_self_invalidated, cpu), i(0));
            self_write_check_pending = true;
        }
        MIR_reg_t freg[6]{};
        const u8 *flags_live{};
        const u8 *flags_out{};
        bool alu_flags_read_here{};
        u8 flags_live_after() const {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (st->diagnostics.verify_fault_pins) return 0x3f;
#endif
            return flags_out && k < ncells ? flags_out[k] : 0x3f;
        }

        u8 fault_live_flags() const {
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (st->diagnostics.verify_fault_pins) return 0x3f;
#endif
            return flags_live && k < ncells ? flags_live[k] : 0x3f;
        }
        bool nzcv_pending{};
        bool pstate_live{};
        bool pstate_sub{}; // ARM C is no-borrow and must invert for x86 CF
        u8 pstate_mask{};
        u32 pstate_cell{};
        MIR_reg_t fpack_tmp{}, fparity_tmp{}, pstate_branch_tmp{}, pstate_compare_tmp{};
        MIR_reg_t fcarry_tmp{};
        MIR_reg_t faux_tmp{};
        MIR_reg_t pstate_save_tmp{};
#if defined(PC_CI_RUNTIME_PROFILES)
        MIR_reg_t diag_addr{}, diag_val{};
#endif
        MIR_reg_t mmxa{}, mmxb{}, mmxr{};
        struct mmxs { MIR_reg_t v{}; bool valid{}; bool dirty{}; } mmx[8]{};
        bool mmx_ready{};
        MIR_reg_t region_mmx_ready{MIR_NON_VAR};
        u8 region_mmx_writes{};
        void region_mmx_load() {
            for (u32 n = 0; n < 8; ++n)
                e2(MIR_DMOV, r(mmx[n].v), m(MIR_T_D, L->fmmx + n * 8, cpu));
        }

        void region_mmx_model(bool ready) {
            for (u32 n = 0; n < 8; ++n) {
                mmx[n].valid = true;
                mmx[n].dirty = (region_mmx_writes & (1u << n)) != 0;
            }
            mmx_ready = ready;
        }
        MIR_reg_t xmm_v[8]{};
        bool xmm_valid[8]{};
        bool xmm_dirty[8]{};
        u32 xmm_entry_k{UINT32_MAX};
        u8 xmm_entry_dirty{};
        bool xmm_bank_written{};
        static u32 &temp_serial() { thread_local u32 serial; return serial; }
        static void fresh_temps() { temp_serial() = 0; }
        MIR_reg_t temp(MIR_type_t type) const {
            char name[12];
            u32 value = temp_serial()++, length = 0;
            char digits[10];
            do { digits[length++] = static_cast<char>('0' + value % 10); value /= 10; } while (value);
            name[0] = '_';
            for (u32 n = 0; n < length; ++n) name[1 + n] = digits[length - 1 - n];
            name[1 + length] = 0;
            return MIR_new_func_reg(mc, fi->u.func, type, name);
        }
        bool sse_cr4_checked{};
        bool sse_fast{};
        u16 sse_gates_valid{};
        MIR_reg_t sse_gates[16]{};
        struct noreturn_arm {
            ectx &e;
            const bool stage_adj, xmm_written, cr4, x87_clean;
            const u16 gates;
            explicit noreturn_arm(ectx &context)
                : e(context), stage_adj(context.stage_adj_pending),
                  xmm_written(context.xmm_bank_written), cr4(context.sse_cr4_checked),
                  x87_clean(context.x87_host_control_clean), gates(context.sse_gates_valid) {}
            ~noreturn_arm() {
                e.stage_adj_pending = stage_adj;
                e.xmm_bank_written = xmm_written;
                e.sse_cr4_checked = cr4;
                e.x87_host_control_clean = x87_clean;
                e.sse_gates_valid = gates;
            }
        };
        void sse_forget() {
            sse_cr4_checked = false;
            sse_gates_valid = 0;
        }

        void xmm_forget() {
            for (u32 n = 0; n < 8; ++n) xmm_valid[n] = xmm_dirty[n] = false;
            sse_forget();
        }

        MIR_op_t xmm_bank_op(u32 n) {
            return MIR_new_mem_op(mc, MIR_T_V128, L->xmm + static_cast<i64>(n) * 16, cpu, 0, 1);
        }

        u8 xmm_dirty_mask() const {
            u8 mask = 0;
            for (u32 n = 0; n < 8; ++n) mask |= static_cast<u8>(xmm_dirty[n] << n);
            return mask;
        }

        void xmm_note_write() {
            if (xmm_entry_k == k) return;
            xmm_entry_k = k;
            xmm_entry_dirty = xmm_dirty_mask();
        }

        void xmm_spill(bool keep) {
            for (u32 n = 0; n < 8; ++n) {
                if (!xmm_dirty[n]) continue;
                put(MIR_new_insn(mc, MIR_VMOV, xmm_bank_op(n), r(xmm_v[n])));
                xmm_bank_written = true;
                if (!keep) xmm_dirty[n] = false;
            }
        }

        void xmm_spill_exit(u32 index) {
            const u8 dirty = index == k && xmm_entry_k == k ? xmm_entry_dirty : xmm_dirty_mask();
            for (u32 n = 0; n < 8; ++n)
                if (dirty & (1u << n)) {
                    put(MIR_new_insn(mc, MIR_VMOV, xmm_bank_op(n), r(xmm_v[n])));
                    xmm_bank_written = true;
                }
        }

        void xmm_reload() {
            for (u32 n = 0; n < 8; ++n)
                if (xmm_valid[n]) put(MIR_new_insn(mc, MIR_VMOV, r(xmm_v[n]), xmm_bank_op(n)));
        }

        void xmm_join(ectx &arm) {
            for (u32 n = 0; n < 8; ++n) {
                if (!xmm_v[n]) xmm_v[n] = arm.xmm_v[n];
                if (arm.xmm_dirty[n] && !xmm_valid[n]) {
                    put(MIR_new_insn(mc, MIR_VMOV, xmm_bank_op(n), r(arm.xmm_v[n])));
                    xmm_bank_written = true;
                }
                if (xmm_valid[n] && !arm.xmm_valid[n])
                    put(MIR_new_insn(mc, MIR_VMOV, r(xmm_v[n]), xmm_bank_op(n)));
                xmm_dirty[n] = xmm_valid[n] && (xmm_dirty[n] || arm.xmm_dirty[n]);
                arm.xmm_valid[n] = xmm_valid[n];
                arm.xmm_dirty[n] = xmm_dirty[n];
            }
            xmm_bank_written |= arm.xmm_bank_written;
        }
        MIR_reg_t xbits[8]{};
        u32 fwritten{};
        MIR_item_t p_r{}, p_w{}, p_c1{}, p_r0{}, p_x3{}, p_xspill{};
        std::vector<u32> prefix;
        std::vector<u32> offs;
        u32 k{};
        u32 stage_cyc_extra{};
        struct x87s { u8 res; u8 pin; bool dirty; MIR_reg_t v; };
        x87s xs[8]{};
        i32 xu{};
        bool x87_inline{};
        bool x87_double{};
        bool x87_float_bank{};
        bool x87_bulk_spill{};
        u8 x87_note_mode{};
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        bool lockstep_block{};
        bool raw_watch_block{};
#endif
        u32 x87_res_count{};
        MIR_reg_t vtop{};
        bool vtop_valid{};
        MIR_reg_t xtags{}, xraw{}, xmeta_shift{}, xmeta_other{}, xmeta_tmp{};
        bool xmeta_valid{}, xmeta_dirty{};
        bool x87_c1_pending{};
        MIR_reg_t x87_compare_ah{};
        u32 x87_compare_test_cell{UINT32_MAX};
        bool region_x87{};
        u8 region_x87_slots{0xff};
        MIR_reg_t region_x87_payload[8]{}, region_x87_tmp{}, region_x87_wide{};
        MIR_reg_t region_x87_side[8]{}, region_x87_side_tmp{};
        bool region_x87_dual{};
        u8 region_x87_known{}, region_x87_known_wide{};
        MIR_item_t region_x87_publish_proto{}, region_x87_publisher{};
        MIR_reg_t region_x87_call_gpr[6]{};
        MIR_label_t region_x87_ci_exit{};
#include "emitter_x87.inc"
        u64 req{};
        u64 snap{};
        u64 cs_pin_bit{};
        bool did_eip{};
        u32 pending_fault_marker{};

        struct cfg_owner {
            bool pending{}, live{}, sub{};
            u8 mask{};
            u32 cell{};
        };
        struct cfg_edge {
            MIR_insn_t branch{};
            cfg_owner owner{};
        };
        struct cfg_label_state {
            bool placed{}, owner_set{};
            cfg_owner owner{};
            std::vector<cfg_edge> incoming;
        };
        struct cfg_trampoline {
            MIR_label_t entry{}, target{};
            cfg_owner from{}, to{};
        };
        std::unordered_map<MIR_label_t, cfg_label_state> cfg_labels;
        std::vector<cfg_trampoline> cfg_trampolines;
        bool cfg_reachable{true};

        const cell_t &cell() const { return cells[k]; }
        u32 next_offset() const {
            return nb->region ? nb->region->sites[k].next_offset : offs[k + 1];
        }

        MIR_op_t r(MIR_reg_t x) { return MIR_new_reg_op(mc, x); }
        MIR_op_t i(i64 v) { return MIR_new_int_op(mc, v); }
        MIR_op_t m(MIR_type_t t, i64 disp, MIR_reg_t base) {
            MIR_op_t op = MIR_new_mem_op(mc, t, disp, base, 0, 1);
            if (pending_fault_marker) {
                op.u.mem.code_marker = pending_fault_marker;
                pending_fault_marker = 0;
            }
            return op;
        }

        MIR_op_t mi(MIR_type_t t, i64 disp, MIR_reg_t base, MIR_reg_t index) {
            return MIR_new_mem_op(mc, t, disp, base, index, 1);
        }

        void put(MIR_insn_t in) {
#if X86_JIT_X64_PIN
            if (in->code == MIR_JRET) {
                MIR_append_insn(mc, fi, MIR_new_insn(mc, MIR_MOV, r(gentry), in->ops[0]));
                in->ops[0] = r(gentry);
                if (st->x64_flags_release) {
                    MIR_op_t live = r(gentry);
                    MIR_append_insn(mc, fi, MIR_new_insn_arr(mc, MIR_USE, 1, &live));
                    MIR_append_insn(mc, fi, MIR_new_insn(mc, MIR_MOV, r(tfn),
                        i(reinterpret_cast<i64>(st->x64_flags_release))));
                    in->ops[0] = r(tfn);
                }
            }
#endif
            MIR_append_insn(mc, fi, in);
#if defined(PC_CI_RUNTIME_PROFILES)
            st->mir_insns.fetch_add(1, std::memory_order_relaxed);
#endif
        }
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        void cfg_path_mark(u32 kind = 0, MIR_reg_t lhs = MIR_NON_VAR,
                           MIR_reg_t rhs = MIR_NON_VAR, MIR_reg_t result = MIR_NON_VAR) {
            if (!cfg_trace_slot) return;
            const auto &site = nb->region->sites[k];
            using record = typename state::cfg_path_record;
            const auto mem = [&](MIR_type_t type, i64 offset, MIR_reg_t base) {
                return MIR_new_mem_op(mc, type, offset, base, 0, 1);
            };
            e2(MIR_MOV, r(cfg_trace_count_ptr), i(reinterpret_cast<i64>(&st->cfg_path_count)));
            e2(MIR_MOV, r(cfg_trace_count), mem(MIR_T_U64, 0, cfg_trace_count_ptr));
            e3(MIR_AND, r(cfg_trace_slot), r(cfg_trace_count), i(state::cfg_path_capacity - 1));
            e3(MIR_LSH, r(cfg_trace_slot), r(cfg_trace_slot), i(6));
            e3(MIR_ADD, r(cfg_trace_slot), r(cfg_trace_slot),
               i(reinterpret_cast<i64>(st->cfg_path.data())));
            e2(MIR_MOV, r(cfg_trace_master), mem(MIR_T_U64, L->ccdl, cpu));
            e3(MIR_ADD, r(cfg_trace_master), r(cfg_trace_master), r(gbudget));
            const auto put64 = [&](size_t offset, MIR_op_t value) {
                e2(MIR_MOV, mem(MIR_T_U64, offset, cfg_trace_slot), value);
            };
            const auto put32 = [&](size_t offset, MIR_op_t value) {
                e2(MIR_MOV, mem(MIR_T_U32, offset, cfg_trace_slot), value);
            };
            put64(offsetof(record, master), r(cfg_trace_master));
            e2(MIR_MOV, r(cfg_trace_lhs), mem(MIR_T_U64, L->clock_bias, cpu));
            e3(MIR_ADD, r(cfg_trace_lhs), r(cfg_trace_lhs), r(cfg_trace_master));
            put64(offsetof(record, cpu), r(cfg_trace_lhs));
            put64(offsetof(record, region), i(0));
            if (kind) {
                e2(kind == 2 ? MIR_D2IB : MIR_F2IB, r(cfg_trace_lhs), r(lhs));
                e2(kind == 2 ? MIR_D2IB : MIR_F2IB, r(cfg_trace_rhs), r(rhs));
                if (kind == 1) {
                    e2(MIR_UEXT32, r(cfg_trace_lhs), r(cfg_trace_lhs));
                    e2(MIR_UEXT32, r(cfg_trace_rhs), r(cfg_trace_rhs));
                }
            }
            put64(offsetof(record, lhs), kind ? r(cfg_trace_lhs) : i(0));
            put64(offsetof(record, rhs), kind ? r(cfg_trace_rhs) : i(0));
            put32(offsetof(record, pc), i(nb->dbg_eip + site.guest_offset));
            put32(offsetof(record, cell), i(k));
            put32(offsetof(record, block), i(site.block));
            put32(offsetof(record, local_cycles), i(site.local_cycles));
            put32(offsetof(record, kind), i(kind));
            put32(offsetof(record, result), kind ? r(result) : i(0));
            e3(MIR_ADD, r(cfg_trace_count), r(cfg_trace_count), i(1));
            e2(MIR_MOV, mem(MIR_T_U64, 0, cfg_trace_count_ptr), r(cfg_trace_count));
            MIR_op_t observe = i(static_cast<i64>(MIR_USE_ASYNC_MEMORY));
            put(MIR_new_insn_arr(mc, MIR_USE, 1, &observe));
        }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
        void profile_mark(u32 kind, u32 index = 0) {
            if (!st->profile_map) return;
            const u64 id = PROFILE_MARKER_BIT | (static_cast<u64>(kind) << 32) | index;
            MIR_op_t ops[] = {i(static_cast<i64>(MIR_USE_PROFILE_MARKER)),
                              i(static_cast<i64>(id))};
            put(MIR_new_insn_arr(mc, MIR_USE, 2, ops));
        }
#endif
        void fault_anchor(bool observe_memory = false, MIR_reg_t observed_value = MIR_NON_VAR) {
            MIR_op_t ops[X86_JIT_REGPIN_COUNT + 2];
            u32 nops = 0;
            if (observe_memory) ops[nops++] = MIR_new_int_op(mc, MIR_USE_ASYNC_MEMORY);
#if X86_JIT_GPR_PIN
            for (u32 n = 0; n < X86_JIT_REGPIN_COUNT; n++) ops[nops++] = r(greg[n]);
#endif
            // A guest read is architecturally observable even when its value and flags are
            // overwritten before use: the access can raise #PF/#GP or hit MMIO.
            if (observed_value != MIR_NON_VAR) ops[nops++] = r(observed_value);
            if (nops) put(MIR_new_insn_arr(mc, MIR_USE, nops, ops));
        }
#include "emitter_control.inc"
        i64 sgd(u32 seg, i64 field) const { return L->segd + static_cast<i64>(seg) * L->segd_stride + field; }

        MIR_reg_t GR(u32 idx) {
            if (!gload[idx]) {
                e2(MIR_MOV, r(greg[idx]), m(MIR_T_I32, L->reg[idx], cpu));
                gload[idx] = true;
            }
            return greg[idx];
        }

        void pin(u32 idx) { (void)GR(idx); }
        bool write_through(u32 idx) const { return st->write_through_mask & (1u << idx); }
        void gwt(u32 idx) {
            if (write_through(idx))
                e2(MIR_MOV, m(MIR_T_I32, L->reg[idx], cpu), r(greg[idx]));
        }

        void gwt_partial(u32 idx) { gwt(idx); }
        // On aarch64, 32-bit instructions zero-extend.
        void set32(u32 idx, MIR_reg_t src) {
            gload[idx] = true;
            e2(MIR_EXT32, r(greg[idx]), r(src));
            gdirty[idx] = true;
            gwt(idx);
        }

        void set32_sx(u32 idx, MIR_reg_t src) {
            gload[idx] = true;
            e2(MIR_MOV, r(greg[idx]), r(src));
            gdirty[idx] = true;
            gwt(idx);
        }

        void set16(u32 idx, MIR_reg_t src) {
            MIR_reg_t old = GR(idx);
#if defined(__aarch64__)
            e3(MIR_BFI16_0, r(greg[idx]), r(old), r(src));
#else
            e3(MIR_AND, r(t5), r(old), i(~0xFFFFll));
            e3(MIR_AND, r(t4), r(src), i(0xFFFF));
            e3(MIR_OR, r(t5), r(t5), r(t4));
            e2(MIR_EXT32, r(greg[idx]), r(t5));
#endif
            gdirty[idx] = true;
            gwt_partial(idx);
        }

        void set8(u32 r8, MIR_reg_t src) { // hardware reg8 order: 0-3 low byte, 4-7 high byte
            const u32 idx = r8 & 3;
            MIR_reg_t old = GR(idx);
#if defined(__aarch64__)
            e3(r8 < 4 ? MIR_BFI8_0 : MIR_BFI8_8, r(greg[idx]), r(old), r(src));
#else
            if (r8 < 4) {
                e3(MIR_AND, r(t5), r(old), i(~0xFFll));
                e3(MIR_AND, r(t4), r(src), i(0xFF));
            } else {
                e3(MIR_AND, r(t5), r(old), i(~0xFF00ll));
                e3(MIR_AND, r(t4), r(src), i(0xFF));
                e3(MIR_LSH, r(t4), r(t4), i(8));
            }
            e3(MIR_OR, r(t5), r(t5), r(t4));
            e2(MIR_EXT32, r(greg[idx]), r(t5));
#endif
            gdirty[idx] = true;
            gwt_partial(idx);
        }

        MIR_reg_t get8(u32 r8, MIR_reg_t dst) {
            if (r8 < 4) {
                e3(MIR_AND, r(dst), r(GR(r8)), i(0xFF));
            } else {
                e3(MIR_URSH, r(t5), r(GR(r8 & 3)), i(8));
                e3(MIR_AND, r(dst), r(t5), i(0xFF));
            }
            return dst;
        }

        MIR_reg_t get16(u32 idx, MIR_reg_t dst) {
            e3(MIR_AND, r(dst), r(GR(idx)), i(0xFFFF));
            return dst;
        }

        i32 fidx(i64 off) const {
            if (off == L->f_cf) return 0;
            if (off == L->f_pf) return 1;
            if (off == L->f_af) return 2;
            if (off == L->f_zf) return 3;
            if (off == L->f_sf) return 4;
            if (off == L->f_of) return 5;
            return -1;
        }

        static constexpr i32 fnzcv_shift(i32 n) {
            // CF, PF, AF, ZF, SF, OF
            constexpr i32 shifts[6] = {29, -1, -1, 30, 31, 28};
            return shifts[n];
        }

        static constexpr i32 faux_shift(i32 n) { return n == 1 ? 0 : n == 2 ? 8 : -1; }
        i64 foff(i32 n) const {
            const i64 offs6[6] = {L->f_cf, L->f_pf, L->f_af, L->f_zf, L->f_sf, L->f_of};
            return offs6[n];
        }

        void fload_all(bool load_nzcv = true, bool load_aux = true) {
#if X86_JIT_FLAG_NZCV
            if (load_nzcv) e2(MIR_MOV, r(freg[0]), m(MIR_T_U32, L->f_nzcv, cpu));
            if (load_aux) e2(MIR_MOV, r(freg[1]), m(MIR_T_U16, L->f_pa, cpu));
#else
            for (i32 n = 0; n < 6; n++) e2(MIR_MOV, r(freg[n]), m(MIR_T_U8, foff(n), cpu));
#endif
        }

        void aux_pack(MIR_reg_t dst) {
#if X86_JIT_FLAG_NZCV
            e3(MIR_XOR, r(faux_tmp), r(freg[3]), r(freg[4]));
            e3(MIR_AND, r(faux_tmp), r(faux_tmp), i(0x10));
            e3(MIR_LSH, r(faux_tmp), r(faux_tmp), i(4));
            e2(MIR_UEXT8, r(dst), r(freg[3]));
            e3(MIR_OR, r(dst), r(dst), r(faux_tmp));
#else
#endif
        }

        void aux_unpack(MIR_reg_t src) {
#if X86_JIT_FLAG_NZCV
            e2(MIR_MOV, r(freg[3]), r(src));
            e3(MIR_URSH, r(faux_tmp), r(src), i(4));
            e3(MIR_AND, r(faux_tmp), r(faux_tmp), i(0x10));
            e3(MIR_XOR, r(freg[4]), r(src), r(faux_tmp));
#else
#endif
        }

        void import_loaded_nzcv_to_pstate() {
#if X86_JIT_FLAG_NZCV && X86_JIT_NZCV_CFG
            put(MIR_new_insn(mc, MIR_PSTATE_SET, r(freg[2]), r(freg[0])));
            aux_unpack(freg[1]);
            nzcv_pending = true;
            pstate_live = true;
            pstate_sub = false;
            pstate_mask = (1u << 0) | (1u << 3) | (1u << 4) | (1u << 5);
            pstate_cell = k;
#endif
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        void census_bump(u64 *ctr, u64 delta) {
            if (!st->stage_census || !delta) return;
            e2(MIR_MOV, r(diag_addr), i(reinterpret_cast<i64>(ctr)));
            const auto dm = [&] { return MIR_new_mem_op(mc, MIR_T_I64, 0, diag_addr, 0, 1); };
            e2(MIR_MOV, r(diag_val), dm());
            e3(MIR_ADD, r(diag_val), r(diag_val), i(static_cast<i64>(delta)));
            e2(MIR_MOV, dm(), r(diag_val));
        }

        void stats_bump(u64 *ctr, u64 delta = 1) {
            if (!st->stats || !delta) return;
            e2(MIR_MOV, r(diag_addr), i(reinterpret_cast<i64>(ctr)));
            const auto dm = [&] { return MIR_new_mem_op(mc, MIR_T_I64, 0, diag_addr, 0, 1); };
            e2(MIR_MOV, r(diag_val), dm());
            e3(MIR_ADD, r(diag_val), r(diag_val), i(static_cast<i64>(delta)));
            e2(MIR_MOV, dm(), r(diag_val));
        }

        void flag_census_bump(u64 *ctr, u64 delta = 1) {
            if (!st->flag_census || !delta) return;
            e2(MIR_MOV, r(diag_addr), i(reinterpret_cast<i64>(ctr)));
            const auto dm = [&] { return MIR_new_mem_op(mc, MIR_T_I64, 0, diag_addr, 0, 1); };
            e2(MIR_MOV, r(diag_val), dm());
            e3(MIR_ADD, r(diag_val), r(diag_val), i(static_cast<i64>(delta)));
            e2(MIR_MOV, dm(), r(diag_val));
        }

        void div_census_bump(u64 *ctr) {
            if (!st->div_census) return;
            e2(MIR_MOV, r(diag_addr), i(reinterpret_cast<i64>(ctr)));
            const auto dm = [&] { return MIR_new_mem_op(mc, MIR_T_I64, 0, diag_addr, 0, 1); };
            e2(MIR_MOV, r(diag_val), dm());
            e3(MIR_ADD, r(diag_val), r(diag_val), i(1));
            e2(MIR_MOV, dm(), r(diag_val));
        }
#endif
#if defined(PC_CODE_WRITE_PROFILE)
        void code_write_bump(i64 offset, u64 delta = 1) {
            e2(MIR_MOV, r(tfn), m(MIR_T_I64, offset, cpu));
            e3(MIR_ADD, r(tfn), r(tfn), i(static_cast<i64>(delta)));
            e2(MIR_MOV, m(MIR_T_I64, offset, cpu), r(tfn));
        }
#endif
        void fstore_written(bool fault_prior = false) {
#if defined(PC_CI_RUNTIME_PROFILES)
            u64 nb = 0;
#endif
#if X86_JIT_FLAG_NZCV
            e2(MIR_MOV, m(MIR_T_U32, L->f_nzcv, cpu), r(freg[0]));
            e2(MIR_MOV, m(MIR_T_U16, L->f_pa, cpu), r(freg[1]));
#if defined(PC_CI_RUNTIME_PROFILES)
            nb = 2;
#endif
#else
            for (i32 n = 0; n < 6; n++) {
                if (fwritten & (1u << n)) {
                    e2(MIR_MOV, m(MIR_T_U8, foff(n), cpu), r(freg[n]));
#if defined(PC_CI_RUNTIME_PROFILES)
                    nb++;
#endif
                }
            }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
            census_bump(&st->sc_fstore, 1);
            census_bump(&st->sc_fstore_bytes, nb);
#endif
        }
#if X86_JIT_FLAG_NZCV
        void fstore_block_aux() {
            const u64 nb = (fwritten & ((1u << 1) | (1u << 2))) ? 1 : 0;
            if (nb) e2(MIR_MOV, m(MIR_T_U16, L->f_pa, cpu), r(freg[1]));
#if defined(PC_CI_RUNTIME_PROFILES)
            census_bump(&st->sc_fstore, 1);
            census_bump(&st->sc_fstore_bytes, nb);
#endif
        }
#endif
        void ldf(i64 off, MIR_reg_t dst) {
            const i32 n = fidx(off);
            if (n < 0) { e2(MIR_MOV, r(dst), m(MIR_T_U8, off, cpu)); return; }
#if X86_JIT_FLAG_NZCV
            MIR_reg_t live_snapshot{};
#if X86_JIT_NZCV_CFG
            if (nzcv_pending && pstate_live) {
                save_live_pstate(NZR_COND);
                restore_live_pstate();
                live_snapshot = pstate_save_tmp;
            } else
#endif
            {
                preserve_pstate(NZR_COND);
            }
            const MIR_reg_t nzcv = live_snapshot ? live_snapshot
                                                  : nzcv_pending                   ? freg[2] : freg[0];
            const MIR_reg_t aux = nzcv_pending ? freg[3] : freg[1];
            if (const i32 sh = fnzcv_shift(n); sh >= 0) {
                e3(MIR_URSH, r(dst), r(nzcv), i(sh));
                e3(MIR_AND, r(dst), r(dst), i(1));
                if (nzcv_pending && n == 0 && pstate_sub)
                    e3(MIR_XOR, r(dst), r(dst), i(1));
            } else {
                if (n == 1) {
                    e2(MIR_UEXT8, r(dst), r(aux));
                    e2(MIR_MOV, r(fparity_tmp),
                       m(MIR_T_I64, L->native_pointer + NP_PARITY * sizeof(void *), cpu));
                    e3(MIR_ADD, r(fparity_tmp), r(fparity_tmp), r(dst));
                    e2(MIR_MOV, r(dst), m(MIR_T_U8, 0, fparity_tmp));
                } else if (nzcv_pending && n == 2) {
                    e3(MIR_XOR, r(dst), r(freg[3]), r(freg[4]));
                    e3(MIR_URSH, r(dst), r(dst), i(4));
                    e3(MIR_AND, r(dst), r(dst), i(1));
                } else {
                    e3(MIR_URSH, r(dst), r(aux), i(faux_shift(n)));
                    e2(MIR_UEXT8, r(dst), r(dst));
                }
            }
#else
            e2(MIR_MOV, r(dst), r(freg[n]));
#endif
        }

        void ldf_bit(i64 off, MIR_reg_t dst) {
            ldf(off, dst);
#if !X86_JIT_FLAG_NZCV
            if (off == L->f_pf) {
                e2(MIR_MOV, r(fparity_tmp),
                   m(MIR_T_I64, L->native_pointer + NP_PARITY * sizeof(void *), cpu));
                e3(MIR_ADD, r(fparity_tmp), r(fparity_tmp), r(dst));
                e2(MIR_MOV, r(dst), m(MIR_T_U8, 0, fparity_tmp));
            }
#endif
        }

        void stf(i64 off, MIR_reg_t src) {
            const i32 n = fidx(off);
            if (n < 0) { e2(MIR_MOV, m(MIR_T_U8, off, cpu), r(src)); return; }
#if X86_JIT_FLAG_NZCV
            const auto raw3 = [&](MIR_insn_code_t c, MIR_op_t d, MIR_op_t a, MIR_op_t b) {
                put(MIR_new_insn(mc, c, d, a, b));
            };
            commit_deferred_nzcv(NZR_PARTIAL);
            MIR_reg_t nzcv_bank = freg[0];
            MIR_reg_t aux_bank = freg[1];
            if (const i32 sh = fnzcv_shift(n); sh >= 0) {
                const u64 mask = UINT64_C(1) << sh;
                raw3(MIR_AND, r(nzcv_bank), r(nzcv_bank), i(static_cast<i64>(~mask)));
                raw3(MIR_AND, r(fpack_tmp), r(src), i(1));
                raw3(MIR_LSH, r(fpack_tmp), r(fpack_tmp), i(sh));
                raw3(MIR_OR, r(nzcv_bank), r(nzcv_bank), r(fpack_tmp));
            } else {
                const i32 aux_sh = faux_shift(n);
                const u64 lane = UINT64_C(0xFF) << aux_sh;
                raw3(MIR_AND, r(aux_bank), r(aux_bank), i(static_cast<i64>(~lane)));
                e2(MIR_UEXT8, r(fpack_tmp), r(src));
                if (aux_sh) raw3(MIR_LSH, r(fpack_tmp), r(fpack_tmp), i(aux_sh));
                raw3(MIR_OR, r(aux_bank), r(aux_bank), r(fpack_tmp));
            }
#else
            e2(MIR_MOV, r(freg[n]), r(src));
#endif
            fwritten |= 1u << n;
        }

        void stf_imm(i64 off, i64 v) {
            const i32 n = fidx(off);
            if (n < 0) {
                e2(MIR_MOV, r(t5), i(v));
                e2(MIR_MOV, m(MIR_T_U8, off, cpu), r(t5));
                return;
            }
#if X86_JIT_FLAG_NZCV
            const auto raw3 = [&](MIR_insn_code_t c, MIR_op_t d, MIR_op_t a, MIR_op_t b) {
                put(MIR_new_insn(mc, c, d, a, b));
            };
            commit_deferred_nzcv(NZR_PARTIAL);
            MIR_reg_t nzcv_bank = freg[0];
            MIR_reg_t aux_bank = freg[1];
            if (const i32 sh = fnzcv_shift(n); sh >= 0) {
                const u64 mask = UINT64_C(1) << sh;
                raw3(MIR_AND, r(nzcv_bank), r(nzcv_bank), i(static_cast<i64>(~mask)));
                const bool raw_v = v;
                if (raw_v)
                    raw3(MIR_OR, r(nzcv_bank), r(nzcv_bank), i(static_cast<i64>(mask)));
            } else {
                const u64 lane = UINT64_C(0xFF) << faux_shift(n);
                raw3(MIR_AND, r(aux_bank), r(aux_bank), i(static_cast<i64>(~lane)));
                if (v)
                    raw3(MIR_OR, r(aux_bank), r(aux_bank),
                         i(static_cast<i64>((static_cast<u64>(v) & 0xFF) << faux_shift(n))));
            }
#else
            e2(MIR_MOV, r(freg[n]), i(v));
#endif
            fwritten |= 1u << n;
        }

        void store_dirty_gregs() {
            for (u32 n = 0; n < 8; n++)
                if (!write_through(n) && (n < X86_JIT_REGPIN_COUNT || gdirty[n]))
                    e2(MIR_MOV, m(MIR_T_I32, L->reg[n], cpu), r(greg[n]));
        }

        void flush_gregs() {
            for (u32 n = X86_JIT_REGPIN_COUNT; n < 8; n++)
                if (!write_through(n) && gdirty[n])
                    e2(MIR_MOV, m(MIR_T_I32, L->reg[n], cpu), r(greg[n]));
            for (u32 n = 0; n < 8; n++) gdirty[n] = false;
        }

        void reload_after_exec_cell() {
            for (u32 n = 0; n < X86_JIT_REGPIN_COUNT; n++) {
                e2(MIR_MOV, r(greg[n]), m(MIR_T_I32, L->reg[n], cpu));
                gload[n] = true;
                gdirty[n] = false;
            }
            for (u32 n = X86_JIT_REGPIN_COUNT; n < 8; n++)
                gload[n] = gdirty[n] = false;
            sse_forget();
        }
#if X86_JIT_GPR_PIN
        void gpr_pin_release() {
            e2(MIR_MOV, r(tfn), i(0));
            e2(MIR_MOV, m(MIR_T_U8, L->gpr_pins_live, cpu), r(tfn));
        }

        void gpr_pin_acquire() {
            e2(MIR_MOV, r(tfn), i(1));
            e2(MIR_MOV, m(MIR_T_U8, L->gpr_pins_live, cpu), r(tfn));
        }
#else
        void gpr_pin_release() {}
        void gpr_pin_acquire() {}
#endif
        void gpr_full_helper_release() { gpr_pin_release(); }
        void gpr_full_helper_acquire() { gpr_pin_acquire(); }
#include "emitter_calls.inc"
        void szp(MIR_reg_t v, u32 bits) {
            if (bits == 32) e3(MIR_URSHS, r(t5), r(v), i(31));
            else e3(MIR_URSH, r(t5), r(v), i(bits - 1));
            stf(L->f_sf, t5);
            if (bits == 32) e3(MIR_EQS, r(t5), r(v), i(0));
            else e3(MIR_EQ, r(t5), r(v), i(0));
            stf(L->f_zf, t5);
            e3(MIR_AND, r(t5), r(v), i(0xFF));
            stf(L->f_pf, t5);
        }

        void preserve_pstate(nzcv_reason reason = NZR_OTHER) {
#if X86_JIT_FLAG_NZCV
            if (!nzcv_pending || !pstate_live) return;
            put(MIR_new_insn(mc, MIR_PSTATE_GET, r(fpack_tmp), r(freg[2])));
            e2(MIR_MOV, r(freg[2]), r(fpack_tmp));
#if defined(PC_CI_RUNTIME_PROFILES)
            flag_census_bump(&st->sc_nzcv_mrs);
            flag_census_bump(&st->sc_nzcv_mrs_reason[reason]);
#endif
            pstate_live = false;
#endif
        }

        void commit_deferred_nzcv(nzcv_reason reason = NZR_OTHER) {
#if X86_JIT_FLAG_NZCV
            if (!nzcv_pending) return;
            preserve_pstate(reason);
            if (pstate_sub) {
                e3(MIR_XOR, r(fpack_tmp), r(freg[2]), i(INT64_C(1) << 29));
                e2(MIR_MOV, r(freg[0]), r(fpack_tmp));
            } else {
                e2(MIR_MOV, r(freg[0]), r(freg[2]));
            }
            aux_pack(freg[1]);
#if defined(PC_CI_RUNTIME_PROFILES)
            flag_census_bump(&st->sc_nzcv_commit);
#endif
            nzcv_pending = false;
            pstate_live = false;
            pstate_mask = 0;
#endif
        }

        void alu(u32 aop, u32 bits, bool store_cf = true, bool nonnegative_logic = false) {
            const bool addish = aop == ALU_add || aop == ALU_adc;
            const bool subish = aop == ALU_sub || aop == ALU_sbb || aop == ALU_cmp;
#if X86_JIT_FLAG_NZCV
            const u8 live_after = alu_flags_read_here || rep_cycle_live ? 0x3F : flags_live_after();
            const bool flag_ops = aop == ALU_add || aop == ALU_sub || aop == ALU_cmp ||
                                  ((aop == ALU_or || aop == ALU_and || aop == ALU_xor) && store_cf);
            if (flag_ops && !(live_after & (store_cf ? 0x3Fu : 0x3Eu))) {
                const bool narrow = bits != 32;
                const MIR_insn_code_t code = aop == ALU_add ? (narrow ? MIR_ADD : MIR_ADDS)
                    : aop == ALU_sub || aop == ALU_cmp      ? (narrow ? MIR_SUB : MIR_SUBS)
                    : aop == ALU_or                         ? (narrow ? MIR_OR : MIR_ORS)
                    : aop == ALU_and                        ? (narrow ? MIR_AND : MIR_ANDS) : (narrow ? MIR_XOR : MIR_XORS);
                e3(code, r(ores), r(oa), r(ob));
                if (narrow) e3(MIR_AND, r(ores), r(ores), i((INT64_C(1) << bits) - 1));
                else e2(MIR_EXT32, r(ores), r(ores));
                return;
            }
            if (!store_cf && !(live_after & 0x01u)) store_cf = true;
            const bool ordinary_arith = store_cf
                && (aop == ALU_add || aop == ALU_sub || aop == ALU_cmp);
            const bool ordinary_logic = store_cf
                && (aop == ALU_or || aop == ALU_and || aop == ALU_xor);
            if (ordinary_arith || ordinary_logic) {
                MIR_insn_code_t flag_code{};
                if (ordinary_arith) {
                    flag_code = aop == ALU_add ? MIR_ADD32PSTATE : MIR_SUB32PSTATE;
                } else {
                    flag_code = aop == ALU_or ? MIR_OR32PSTATE
                              : aop == ALU_and      ? MIR_AND32PSTATE : MIR_XOR32PSTATE;
                }
                nzcv_pending = false;
                pstate_live = false;
                MIR_reg_t pstate_a = oa, pstate_b = ob;
                const u32 narrow_shift = ordinary_logic && aop == ALU_and && nonnegative_logic
                    ? 0 : bits == 8  ? 24 : bits == 16 ? 16 : 0;
                if (narrow_shift) {
                    e3(MIR_LSH, r(t4), r(oa), i(narrow_shift));
                    e3(MIR_LSH, r(t5), r(ob), i(narrow_shift));
                    pstate_a = t4;
                    pstate_b = t5;
                }
                put(MIR_new_insn(mc, flag_code, r(t3), r(freg[2]),
                                 r(pstate_a), r(pstate_b)));
#if defined(PC_CI_RUNTIME_PROFILES)
                flag_census_bump(&st->sc_nzcv_producer);
#endif
                if (narrow_shift) e3(MIR_URSH, r(ores), r(t3), i(narrow_shift));
                else e2(MIR_EXT32, r(ores), r(t3));
                e2(MIR_MOV, r(freg[3]), r(ores));
                if (ordinary_arith) e3(MIR_XOR, r(freg[4]), r(oa), r(ob));
                else e2(MIR_MOV, r(freg[4]), r(ores));
                fwritten |= 0x3Fu;
                nzcv_pending = true;
                pstate_live = true;
                pstate_sub = ordinary_arith && aop != ALU_add;
                pstate_mask = (1u << 0) | (1u << 3) | (1u << 4) | (1u << 5);
                pstate_cell = k;
                return;
            }
            // INC/DEC: OF SF ZF AF PF from a+1/a-1, CF unchanged.
            if (!store_cf && bits == 32 && (aop == ALU_add || aop == ALU_sub)) {
                MIR_reg_t carrier = freg[0];
                bool bit0 = false;
                if (nzcv_pending && pstate_live) {
                    put(MIR_new_insn(mc, pstate_sub ? MIR_PSTATE_NC : MIR_PSTATE_C,
                                     r(fcarry_tmp), r(freg[2])));
                    carrier = fcarry_tmp;
                    bit0 = true;
                } else if (nzcv_pending) {
                    if (pstate_sub) e3(MIR_XOR, r(fcarry_tmp), r(freg[2]), i(INT64_C(1) << 29));
                    else e2(MIR_MOV, r(fcarry_tmp), r(freg[2]));
                    carrier = fcarry_tmp;
                }
                nzcv_pending = false;
                pstate_live = false;
                const bool inc = aop == ALU_add;
                put(MIR_new_insn(mc, inc ? (bit0 ? MIR_INC32PSTATEC0 : MIR_INC32PSTATEC29)
                                         : (bit0 ? MIR_DEC32PSTATEC0 : MIR_DEC32PSTATEC29),
                                 r(t3), r(freg[2]), r(oa), r(carrier)));
#if defined(PC_CI_RUNTIME_PROFILES)
                flag_census_bump(&st->sc_nzcv_producer);
#endif
                e2(MIR_EXT32, r(ores), r(t3));
                e2(MIR_MOV, r(freg[3]), r(ores));
                e3(MIR_XOR, r(freg[4]), r(oa), r(ob));
                fwritten |= 0x3Eu;
                nzcv_pending = true;
                pstate_live = true;
                pstate_sub = false;
                pstate_mask = (1u << 0) | (1u << 3) | (1u << 4) | (1u << 5);
                pstate_cell = k;
                return;
            }
#endif
            if (addish || subish) {
                MIR_reg_t wa = oa, wb = ob;
                if (bits == 32) {
                    e2(MIR_UEXT32, r(t1), r(oa));
                    e2(MIR_UEXT32, r(t2), r(ob));
                    wa = t1;
                    wb = t2;
                }
                e3(addish ? MIR_ADD : MIR_SUB, r(t3), r(wa), r(wb));
                if (aop == ALU_adc || aop == ALU_sbb) {
                    ldf(L->f_cf, t5);
                    e3(addish ? MIR_ADD : MIR_SUB, r(t3), r(t3), r(t5));
                }
                e3(MIR_URSH, r(t5), r(t3), i(bits));
                e3(MIR_AND, r(t5), r(t5), i(1));
                if (store_cf) stf(L->f_cf, t5);
                if (bits == 32) e2(MIR_EXT32, r(ores), r(t3));
                else e3(MIR_AND, r(ores), r(t3), i((1ll << bits) - 1));
                if (addish) { // OF = ((a^v) & (b^v) & sign) != 0
                    e3(MIR_XOR, r(t3), r(oa), r(ores));
                    e3(MIR_XOR, r(t5), r(ob), r(ores));
                    e3(MIR_AND, r(t3), r(t3), r(t5));
                } else { // OF = ((a^b) & (a^v) & sign) != 0
                    e3(MIR_XOR, r(t3), r(oa), r(ob));
                    e3(MIR_XOR, r(t5), r(oa), r(ores));
                    e3(MIR_AND, r(t3), r(t3), r(t5));
                }
                e3(MIR_URSH, r(t3), r(t3), i(bits - 1));
                e3(MIR_AND, r(t3), r(t3), i(1));
                stf(L->f_of, t3);
                e3(MIR_XOR, r(t3), r(oa), r(ob));
                e3(MIR_XOR, r(t3), r(t3), r(ores));
                e3(MIR_URSH, r(t3), r(t3), i(4));
                e3(MIR_AND, r(t3), r(t3), i(1));
                stf(L->f_af, t3);
            } else { // or / and / xor: CF = OF = AF = 0
                const MIR_insn_code_t c32 = aop == ALU_or ? MIR_ORS : aop == ALU_and ? MIR_ANDS : MIR_XORS;
                const MIR_insn_code_t c64 = aop == ALU_or ? MIR_OR : aop == ALU_and ? MIR_AND : MIR_XOR;
                e3(bits == 32 ? c32 : c64, r(ores), r(oa), r(ob));
                if (store_cf) stf_imm(L->f_cf, 0);
                stf_imm(L->f_of, 0);
                stf_imm(L->f_af, 0);
            }
            szp(ores, bits);
        }
    };
