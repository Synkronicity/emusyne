        void charge(i64 cycles) {
            if (cycles) e3(MIR_ADD, r(gbudget), r(gbudget), i(cycles));
        }

        void store_cycles(u32 upto) {
            e2(MIR_MOV, r(tclk), m(MIR_T_I64, L->ccdl, cpu));
            e3(MIR_ADD, r(tclk), r(tclk), r(gbudget));
            e2(MIR_MOV, r(tclk2), m(MIR_T_I64, L->clock_bias, cpu));
            e3(MIR_ADD, r(tclk), r(tclk), r(tclk2));
            if (prefix[upto]) e3(MIR_ADD, r(tclk), r(tclk), i(static_cast<i64>(prefix[upto])));
            e2(MIR_MOV, m(MIR_T_I64, L->cycles, cpu), r(tclk));
        }

        void store_boundary_cycles() {
            e2(MIR_MOV, r(tclk), m(MIR_T_I64, L->ccdl, cpu));
            e3(MIR_ADD, r(tclk), r(tclk), r(gbudget));
            e2(MIR_MOV, r(tclk2), m(MIR_T_I64, L->clock_bias, cpu));
            e3(MIR_ADD, r(tclk), r(tclk), r(tclk2));
            e2(MIR_MOV, m(MIR_T_I64, L->cycles, cpu), r(tclk));
        }

        void publish_master() {
            e2(MIR_MOV, r(tclk), m(MIR_T_I64, L->ccdl, cpu));
            e3(MIR_ADD, r(tclk), r(tclk), r(gbudget));
            e2(MIR_MOV, r(tclk2), m(MIR_T_I64, L->ccmc, cpu));
            e2(MIR_MOV, m(MIR_T_I64, 0, tclk2), r(tclk));
        }

        void reload_budget() {
            e2(MIR_MOV, r(tclk2), m(MIR_T_I64, L->ccmc, cpu));
            e2(MIR_MOV, r(tclk), m(MIR_T_I64, 0, tclk2));
            e2(MIR_MOV, r(tclk2), m(MIR_T_I64, L->ccdl, cpu));
            e3(MIR_SUB, r(gbudget), r(tclk), r(tclk2));
        }

        u16 staged_decoded_cycles() const {
            const u8 op = cell().opcode;
            const bool dynamic_rep =
                (C::traits::timing_p5 || C::traits::timing_p6) && cell().rep &&
                ((op >= 0xA4 && op <= 0xA7) || (op >= 0xAA && op <= 0xAF));
            return dynamic_rep
                       ? 0
                       : static_cast<u16>(C::decoded_prefix_cycles(cell()) + stage_cyc_extra);
        }

        void stage_fault_x87(bool release_phys = true, bool publish_fault_note = true) {
            mmx_spill(true);
            if (x87_fault_opc && publish_fault_note) {
                const u16 saved_opc = x87_last_opc;
                const u32 saved_eip = x87_last_eip;
                const i32 saved_seg = x87_last_seg;
                x87_last_opc = x87_fault_opc;
                x87_last_eip = x87_fault_eip;
                x87_last_seg = x87_fault_seg;
                x87_spill(true);
                x87_last_opc = saved_opc;
                x87_last_eip = saved_eip;
                x87_last_seg = saved_seg;
            } else {
                x87_spill(true);
            }
        }

        void rep_progress_cycles(MIR_reg_t dst) {
            if (cell().asize32) e2(MIR_UEXT32, r(dst), r(GR(1)));
            else e3(MIR_AND, r(dst), r(GR(1)), i(0xFFFF));
            e3(MIR_SUB, r(dst), r(rep_entry), r(dst));
            e3(MIR_MUL, r(dst), r(dst), i(rep_m));
        }

        void stage_fault(bool publish_gregs = false, bool restart_image = true) {
#if defined(PC_CI_RUNTIME_PROFILES)
            census_bump(&st->sc_stage_fault, 1);
#endif
            stage_fault_x87();
#if X86_JIT_GPR_PIN
            if (publish_gregs) store_dirty_gregs();
#else
            store_dirty_gregs();
#endif
            store_cycles(k);
            if (rep_cycle_live) {
                rep_progress_cycles(t0);
                e2(MIR_MOV, m(MIR_T_I32, L->settle_dynamic, cpu), r(t0));
                e2(MIR_MOV, r(t1), m(MIR_T_I64, L->cycles, cpu));
                e3(MIR_ADD, r(t1), r(t1), r(t0));
                e2(MIR_MOV, m(MIR_T_I64, L->cycles, cpu), r(t1));
            }
            if (restart_image) {
                e3(MIR_ADD, r(t5), r(veip), i(offs[k]));
                e2(MIR_MOV, m(MIR_T_I32, L->sr_eip, cpu), r(t5));
                e2(MIR_MOV, m(MIR_T_I32, L->d_start_ip, cpu), r(t5));
                e2(MIR_MOV, r(t5), i(staged_decoded_cycles()));
                e2(MIR_MOV, m(MIR_T_I32, L->d_cyc, cpu), r(t5));
                e2(MIR_MOV, r(t5), i(cell().asize32 ? 1 : 0));
                e2(MIR_MOV, m(MIR_T_U8, L->d_asize32, cpu), r(t5));
                e2(MIR_MOV, r(t5), i(1));
                e2(MIR_MOV, m(MIR_T_U8, L->restart_eip_only, cpu), r(t5));
            }
            e2(MIR_MOV, r(t5), i(prefix[k]));
            e2(MIR_MOV, m(MIR_T_I32, L->settle_prefix, cpu), r(t5));
        }

        void fault_site_marker(u8 kind) {
            const u32 id = static_cast<u32>(nb->fault_sites.size());
            fault_site site{offs[k], prefix[k],
                            staged_decoded_cycles(), nb->ci_cell(k), UINT16_MAX,
                            static_cast<u8>(cell().asize32), kind};
            MIR_op_t ops[RECONSTRUCTION_LOCATION_MAX + 2];
            ops[0] = MIR_new_int_op(mc, static_cast<i64>(MIR_USE_CODE_MARKER));
            ops[1] = MIR_new_int_op(mc, id);
            ops[2] = i(0);
            for (u32 n = 0; n < 8; n++) ops[n + 3] = r(GR(n));
            size_t nops = 11;
            const u8 live = fault_live_flags();
            site.x87_c1_clear = x87_c1_pending;
            if (st->fault_flag_nzcv) {
                const bool nzcv = live & 0x39, aux = live & 0x06; // CF ZF SF OF | PF AF
#if X86_JIT_FLAG_NZCV && defined(__aarch64__)
                if (nzcv_pending && pstate_live && pstate_cell != k && (nzcv || aux)) {
                    site.nzcv_in_pstate = true;
                    site.nzcv_carry_inverted = pstate_sub;
                    ops[11] = r(freg[4]);
                    ops[12] = r(freg[3]);
                    site.flag_context_mask = 0;
                    nops = 13;
                } else
#endif
                {
                    ops[11] = nzcv ? r(freg[0]) : i(0);
                    ops[12] = aux ? r(freg[1]) : i(0);
                    site.flag_context_mask = static_cast<u8>((nzcv ? 0 : 1) | (aux ? 0 : 2));
                    nops = 13;
                }
            } else if (st->fault_flag_pin) {
                for (u32 n = 0; n < 6; n++) ops[n + 11] = live & (1u << n) ? r(freg[n]) : i(0);
                site.flag_context_mask = static_cast<u8>(~live & 0x3f);
                nops = 17;
            }
#if X86_JIT_PC_RESIDENT
            ops[nops++] = r(nb->region ? veip : gpc);
#elif defined(EMUSYNE_X64_PARA)
            ops[nops++] = r(veip);
#else
            if (nb->region) ops[nops++] = r(veip);
#endif
            if (x87_inline) {
                site.x87_top_adjust = static_cast<i8>(-xu);
                site.x87_value_width = x87_double ? 8 : 4;
                const bool plain_merge = region_x87 && region_x87_plain_merge();
                if (region_x87) {
                    if (plain_merge) site.x87_wide_clear = region_x87_wide_clear();
                    else region_x87_merge();
                    site.x87_exact_bank = true;
                    site.x87_value_width = x87_float_bank ? 4 : 8;
                }
                if (vtop_valid) {
                    site.x87_top_recipe_slot = static_cast<u8>(nops - 2);
                    ops[nops++] = r(vtop);
                }
                for (u32 n = 0; n < 8; n++)
                    if ((region_x87 && (region_x87_slots & (1u << n))) ||
                        ((xs[n].res == XS_RES || xs[n].res == XS_GHOST) &&
                        x87_value_needs_store(n))) {
                        site.x87_live_mask |= static_cast<u8>(1u << n);
                        ops[nops++] = r(region_x87 && !(plain_merge && region_x87_merges(n))
                                            ? region_x87_payload[n] : xs[n].v);
                    }
                if (region_x87_dual) {
                    site.x87_side_mask = region_x87_slots;
                    for (u32 n = 0; n < 8; ++n)
                        if (region_x87_slots & (1u << n)) ops[nops++] = r(region_x87_side[n]);
                }
            }
            for (u32 n = 0; n < 8; n++)
                if (mmx[n].dirty) {
                    site.mmx_live_mask |= static_cast<u8>(1u << n);
                    ops[nops++] = r(mmx[n].v);
                }
#if defined(__aarch64__)
            for (u32 n = 0; n < 8; n++)
                if (xmm_dirty[n]) {
                    if (!site.xmm_live_mask) site.xmm_recipe_slot = static_cast<u8>(nops - 2);
                    site.xmm_live_mask |= static_cast<u8>(1u << n);
                    ops[nops++] = r(xmm_v[n]);
                }
#endif
            if (x87_last_opc && x87_note_mode != X87_NOTE_NONE) {
                site.x87_opc = x87_last_opc;
                site.x87_eip_offset = x87_last_eip;
                site.x87_data_seg = static_cast<i8>(
                    x87_last_seg >= 0 ? x87_last_seg : (x87_data_valid ? x87_data_seg : -1));
                if (site.x87_data_seg >= 0) {
                    const MIR_reg_t note_data_ea = x87_last_seg >= 0 && x87_fault_opc
                        ? x87_fault_ea : xlea;
                    site.x87_note_recipe_slot = static_cast<u8>(nops - 2);
                    ops[nops++] = r(note_data_ea);
                }
            }
            // A fault occurs before the current element commits ECX.
            if (rep_cycle_live) {
                site.rep_cycle_recipe_slot = static_cast<u8>(nops - 2);
                site.rep_entry_count = true;
                site.rep_element_cycles = static_cast<u32>(rep_m);
                ops[nops++] = r(rep_entry);
            }
            if (xmeta_valid && xmeta_dirty) {
                site.x87_meta_recipe_slot = static_cast<u8>(nops - 2);
                ops[nops++] = r(xtags);
                ops[nops++] = r(xraw);
                if (region_x87) ops[nops++] = r(region_x87_wide);
            }
            if (nb->region) {
                site.region_recipe_slot = static_cast<u8>(nops - 2);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                ops[nops++] = r(region_retired);
#else
                ops[nops++] = i(0);
#endif
            }
            nb->fault_sites.push_back(site);
            put(MIR_new_insn_arr(mc, MIR_USE, nops, ops));
            pending_fault_marker = id + 1;
        }

        void helper_return_marker() {
            if (!st->fault_site_meta) return;
            const u32 id = static_cast<u32>(nb->fault_sites.size());
            nb->fault_sites.push_back({offs[k], prefix[k],
                                       staged_decoded_cycles(), nb->ci_cell(k), UINT16_MAX,
                                       static_cast<u8>(cell().asize32), FSK_HELPER_RETURN});
            MIR_op_t ops[] = {i(static_cast<i64>(MIR_USE_PROFILE_MARKER)), i(id)};
            put(MIR_new_insn_arr(mc, MIR_USE, 2, ops));
        }

        void rep_checkpoint() {
            const u32 id = static_cast<u32>(nb->fault_sites.size());
            nb->fault_sites.push_back({offs[k], prefix[k],
                                       staged_decoded_cycles(), nb->ci_cell(k), UINT16_MAX,
                                       static_cast<u8>(cell().asize32), FSK_REP_CHECKPOINT});
            MIR_op_t ops[] = {i(static_cast<i64>(MIR_USE_CODE_MARKER)), i(id), r(rep_left)};
            put(MIR_new_insn_arr(mc, MIR_USE, 3, ops));
            pending_fault_marker = id + 1;
            e2(MIR_MOV, m(MIR_T_I64, -24, cpu), i(0));
        }

        void stage_raw_access(u8 kind = 0) {
#if X86_JIT_FLAG_NZCV
            if (nzcv_pending) {
                if (pstate_cell == k) preserve_pstate(NZR_RAW_FAULT);
                else if (!pstate_live && fault_live_flags()) commit_deferred_nzcv(NZR_RAW_FAULT);
            }
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
            census_bump(&st->sc_raw_stage, 1);
            census_bump(&st->sc_raw_flag_bytes, static_cast<u64>(std::popcount(fwritten)));
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            if (st->diagnostics.verify_fault_pins) store_dirty_gregs();
#endif
            if (!st->fault_flag_pin
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                || st->diagnostics.verify_fault_pins
#endif
            ) {
                fstore_written(nzcv_pending && pstate_cell == k);
                fault_anchor(true);
            }
            if (st->fault_site_meta) {
                if (xmm_bank_written) fault_anchor(true);
                fault_site_marker(kind);
            } else {
                stage_fault(!st->fault_ucontext);
                fault_anchor(true);
            }
        }

        void gpr_call_save() {
#if X86_JIT_GPR_PIN_CALLER
            store_dirty_gregs();
            gpr_pin_release();
#endif
        }

        void gpr_call_restore() {
#if X86_JIT_GPR_PIN_CALLER
            reload_after_exec_cell();
            gpr_pin_acquire();
#endif
        }
        struct nzcv_call_state {
            bool restore{}, sub{}, current_cell{};
            u8 mask{};
            u32 cell{};
            MIR_reg_t raw_access{};
        };
        nzcv_call_state call_begin(bool preserve_nzcv = true) {
            nzcv_call_state saved{};
#if X86_JIT_NZCV_CFG
            if (preserve_nzcv && can_preserve_pstate_diamond()) {
                saved = {true, pstate_sub, pstate_cell == k, pstate_mask, pstate_cell};
                if (saved.current_cell) {
                    put(MIR_new_insn(mc, MIR_PSTATE_GET, r(fpack_tmp), r(freg[2])));
                    e2(MIR_MOV, r(freg[2]), r(fpack_tmp));
#if defined(PC_CI_RUNTIME_PROFILES)
                    flag_census_bump(&st->sc_nzcv_mrs);
                    flag_census_bump(&st->sc_nzcv_mrs_reason[NZR_CALL]);
#endif
                }
            }
#else
#endif
#if X86_JIT_FLAG_NZCV
            if (!saved.current_cell) commit_deferred_nzcv(NZR_CALL);
#endif
            fstore_written();
            xmm_spill(true);
            publish_master();
            gpr_call_save();
            if (checked_read_active()) {
                saved.raw_access = checked_helper_raw;
                e2(MIR_MOV, r(saved.raw_access), m(MIR_T_U8, L->ci_raw_access, cpu));
                e2(MIR_MOV, m(MIR_T_U8, L->ci_raw_access, cpu), i(0));
            }
            return saved;
        }
        void call_end(nzcv_call_state saved = {}) {
            if (saved.raw_access)
                e2(MIR_MOV, m(MIR_T_U8, L->ci_raw_access, cpu), r(saved.raw_access));
            reload_budget();
            gpr_call_restore();
            xmm_reload();
            if (X86_JIT_FLAG_NZCV || st->fault_flag_pin) fload_all();
#if X86_JIT_NZCV_CFG
            if (saved.restore) {
                MIR_reg_t raw = freg[2];
                if (!saved.current_cell) {
                    aux_unpack(freg[1]);
                    raw = freg[0];
                    if (saved.sub) {
                        e3(MIR_XOR, r(fpack_tmp), r(freg[0]), i(INT64_C(1) << 29));
                        raw = fpack_tmp;
                    }
                }
                put(MIR_new_insn(mc, MIR_PSTATE_SET, r(freg[2]), r(raw)));
#if defined(PC_CI_RUNTIME_PROFILES)
                flag_census_bump(&st->sc_nzcv_cfg_restore);
#endif
                nzcv_pending = true;
                pstate_live = true;
                pstate_sub = saved.sub;
                pstate_mask = saved.mask;
                pstate_cell = saved.cell;
            }
#else
#endif
        }

        void call_rv2(const void *f, MIR_item_t proto, MIR_reg_t ret, MIR_op_t a1, MIR_op_t a2,
                      bool preserve_nzcv = true, bool reconstruct_fault = false) {
            const auto saved = call_begin(preserve_nzcv);
            e2(MIR_MOV, r(tfn), m(MIR_T_I64,
                                  L->native_pointer + native_pointer_index(f) * sizeof(void *), cpu));
            put(MIR_new_call_insn(mc, 6, MIR_new_ref_op(mc, proto), r(tfn), r(ret), r(cpu), a1, a2));
            if (reconstruct_fault || self_write_check_pending) helper_return_marker();
            call_end(saved);
        }

        void call_v3(const void *f, MIR_item_t proto, MIR_op_t a1, MIR_op_t a2, MIR_op_t a3,
                     bool preserve_nzcv = true, bool reconstruct_fault = false) {
            const auto saved = call_begin(preserve_nzcv);
            e2(MIR_MOV, r(tfn), m(MIR_T_I64,
                                  L->native_pointer + native_pointer_index(f) * sizeof(void *), cpu));
            put(MIR_new_call_insn(mc, 6, MIR_new_ref_op(mc, proto), r(tfn), r(cpu), a1, a2, a3));
            if (reconstruct_fault || self_write_check_pending) helper_return_marker();
            call_end(saved);
        }

        void call_v1(const void *f, MIR_item_t proto, MIR_op_t a1,
                     bool preserve_nzcv = true, bool reconstruct_fault = false) {
            const auto saved = call_begin(preserve_nzcv);
            e2(MIR_MOV, r(tfn), m(MIR_T_I64,
                                  L->native_pointer + native_pointer_index(f) * sizeof(void *), cpu));
            put(MIR_new_call_insn(mc, 4, MIR_new_ref_op(mc, proto), r(tfn), r(cpu), a1));
            if (reconstruct_fault || self_write_check_pending) helper_return_marker();
            call_end(saved);
        }

        void call_rv0(const void *f, MIR_item_t proto, MIR_reg_t ret,
                      bool preserve_nzcv = true, bool reconstruct_fault = false) {
            const auto saved = call_begin(preserve_nzcv);
            e2(MIR_MOV, r(tfn), m(MIR_T_I64,
                                  L->native_pointer + native_pointer_index(f) * sizeof(void *), cpu));
            put(MIR_new_call_insn(mc, 4, MIR_new_ref_op(mc, proto), r(tfn), r(ret), r(cpu)));
            if (reconstruct_fault || self_write_check_pending) helper_return_marker();
            call_end(saved);
        }

        void call_direct_rv0(const void *f, MIR_reg_t ret) {
            const auto saved = call_begin();
            e2(MIR_MOV, r(tfn), i(reinterpret_cast<i64>(f)));
            put(MIR_new_call_insn(mc, 4, MIR_new_ref_op(mc, p_r0), r(tfn), r(ret), r(cpu)));
            call_end(saved);
        }

        void call_direct_rv2(const void *f, MIR_reg_t ret, MIR_op_t a1, MIR_op_t a2) {
            const auto saved = call_begin();
            e2(MIR_MOV, r(tfn), i(reinterpret_cast<i64>(f)));
            put(MIR_new_call_insn(mc, 6, MIR_new_ref_op(mc, p_r), r(tfn), r(ret), r(cpu), a1,
                                  a2));
            call_end(saved);
        }

        void ensure_x87_host_control() {
            if (x87_host_control_clean) return;
            MIR_label_t Lclean = lab();
            e2(MIR_MOV, r(t0), m(MIR_T_U8, L->fhost_control_pending, cpu));
            br(MIR_BEQ, Lclean, r(t0), i(0));
            call_direct_rv0(reinterpret_cast<const void *>(&h_x87_apply_host_control), t0);
            place(Lclean);
            x87_host_control_clean = true;
            sse_forget();
        }

        void call_rv3(const void *f, MIR_item_t proto, MIR_reg_t ret, MIR_op_t a1, MIR_op_t a2,
                      MIR_op_t a3, bool preserve_nzcv = true,
                      bool reconstruct_fault = false) {
            const auto saved = call_begin(preserve_nzcv);
            e2(MIR_MOV, r(tfn), m(MIR_T_I64,
                                  L->native_pointer + native_pointer_index(f) * sizeof(void *), cpu));
            put(MIR_new_call_insn(mc, 7, MIR_new_ref_op(mc, proto), r(tfn), r(ret), r(cpu), a1, a2,
                                  a3));
            if (reconstruct_fault || self_write_check_pending) helper_return_marker();
            call_end(saved);
        }

        void call_xspill(const void *f, MIR_item_t proto, MIR_reg_t ret, MIR_op_t mask,
                         MIR_op_t (&bits)[8]) {
            const auto saved = call_begin();
            e2(MIR_MOV, r(tfn), m(MIR_T_I64,
                                  L->native_pointer + native_pointer_index(f) * sizeof(void *), cpu));
            put(MIR_new_call_insn(mc, 13, MIR_new_ref_op(mc, proto), r(tfn), r(ret), r(cpu),
                                  mask, bits[0], bits[1], bits[2], bits[3], bits[4], bits[5],
                                  bits[6], bits[7]));
            call_end(saved);
        }
