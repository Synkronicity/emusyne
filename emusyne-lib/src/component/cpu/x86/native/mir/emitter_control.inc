        static bool pstate_clobber(MIR_insn_code_t c) {
#if X86_JIT_FLAG_NZCV
            return (c >= MIR_EQ && c <= MIR_LDGE)
                || (c >= MIR_ADDO && c <= MIR_UMULOS);
#else
            return false;
#endif
        }

        void emit_x87_comparison(bool wide, MIR_reg_t lhs, MIR_reg_t rhs,
                                 bool allow_forward = false) {
            bool forward = false;
            const bool straight_line = k + 2 < ncells &&
                (!nb->region ||
                 (nb->region->sites[k].block == nb->region->sites[k + 1].block &&
                  nb->region->sites[k].block == nb->region->sites[k + 2].block));
            if (allow_forward && straight_line) {
                const auto &status = cells[k + 1];
                const auto &test = cells[k + 2];
                const u32 mask = test.immediate0 & 255;
                forward = status.opcode == 0xDF && status.modrm == 0xE0
                       && test.opcode == 0xF6 && test.modrm == 0xC4
                       && test.ea.is_reg && mask && !(mask & ~0x41u);
            }
            const auto dst = forward ? x87_compare_ah : t0;
#if defined(__aarch64__)
            if (keep_pstate_across_internal_op()) {
                save_live_pstate(NZR_CLOBBER);
                MIR_op_t ops[] = {r(dst), r(freg[2]), r(lhs), r(rhs), r(pstate_save_tmp)};
                put(MIR_new_insn_arr(mc, wide ? MIR_DCMPX87PSTATE : MIR_FCMPX87PSTATE,
                                    std::size(ops), ops));
#if defined(PC_CI_RUNTIME_PROFILES)
                flag_census_bump(&st->sc_nzcv_cfg_restore);
#endif
            } else {
                preserve_pstate(NZR_CLOBBER);
                put(MIR_new_insn(mc, wide ? MIR_DCMPX87 : MIR_FCMPX87,
                                 r(dst), r(lhs), r(rhs)));
            }
#else
            e3(wide ? MIR_DEQ : MIR_FEQ, r(dst), r(lhs), r(rhs));
            e3(wide ? MIR_DLT : MIR_FLT, r(t2), r(lhs), r(rhs));
            e3(MIR_LSH, r(dst), r(dst), i(6));
            e3(MIR_OR, r(dst), r(dst), r(t2));
#endif
            if (forward) x87_compare_test_cell = k + 2;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
            cfg_path_mark(wide ? 2 : 1, lhs, rhs, dst);
#endif
            e3(MIR_LSH, r(t0), r(dst), i(8));
        }

        bool keep_pstate_across_internal_op() const {
#if X86_JIT_NZCV_CFG
            return nzcv_pending && pstate_live;
#else
            return false;
#endif
        }

        void save_live_pstate(nzcv_reason reason) {
#if X86_JIT_NZCV_CFG
            put(MIR_new_insn(mc, MIR_PSTATE_GET, r(pstate_save_tmp), r(freg[2])));
#if defined(PC_CI_RUNTIME_PROFILES)
            flag_census_bump(&st->sc_nzcv_mrs);
            flag_census_bump(&st->sc_nzcv_mrs_reason[reason]);
#endif
#else
#endif
        }

        void restore_live_pstate() {
#if X86_JIT_NZCV_CFG
            put(MIR_new_insn(mc, MIR_PSTATE_SET, r(freg[2]), r(pstate_save_tmp)));
#if defined(PC_CI_RUNTIME_PROFILES)
            flag_census_bump(&st->sc_nzcv_cfg_restore);
#endif
#endif
        }

        void e2(MIR_insn_code_t c, MIR_op_t d, MIR_op_t a) {
            const bool keep = pstate_clobber(c) && keep_pstate_across_internal_op();
            if (keep) save_live_pstate(NZR_CLOBBER);
            else if (pstate_clobber(c)) preserve_pstate(NZR_CLOBBER);
            put(MIR_new_insn(mc, c, d, a));
            if (keep) restore_live_pstate();
            if (x87_c1_pending && c == MIR_MOV && d.mode == MIR_OP_REG &&
                a.mode == MIR_OP_MEM && a.u.mem.type == MIR_T_U16 &&
                a.u.mem.disp == L->fsw && a.u.mem.base == cpu)
                put(MIR_new_insn(mc, MIR_AND, d, d, i(~static_cast<i64>(X87::SW_C1))));
        }

        void e3(MIR_insn_code_t c, MIR_op_t d, MIR_op_t a, MIR_op_t b) {
            const bool keep = pstate_clobber(c) && keep_pstate_across_internal_op();
            if (keep) save_live_pstate(NZR_CLOBBER);
            else if (pstate_clobber(c)) preserve_pstate(NZR_CLOBBER);
            put(MIR_new_insn(mc, c, d, a, b));
            if (keep) restore_live_pstate();
        }

        cfg_owner current_cfg_owner() const {
            return {nzcv_pending, pstate_live, pstate_sub, pstate_mask, pstate_cell};
        }

        static bool same_cfg_owner(const cfg_owner &a, const cfg_owner &b) {
            if (a.pending != b.pending) return false;
            if (!a.pending) return true;
            return a.live == b.live && a.sub == b.sub && a.mask == b.mask && a.cell == b.cell;
        }

        void adopt_cfg_owner(const cfg_owner &o) {
            nzcv_pending = o.pending;
            pstate_live = o.live;
            pstate_sub = o.sub;
            pstate_mask = o.mask;
            pstate_cell = o.cell;
        }

        void emit_cfg_owner_conversion(const cfg_owner &from, const cfg_owner &to) {
#if X86_JIT_NZCV_CFG
            if (same_cfg_owner(from, to)) return;
            MIR_reg_t raw = pstate_save_tmp;
            if (from.pending) {
                if (from.live)
                    put(MIR_new_insn(mc, MIR_PSTATE_GET, r(raw), r(freg[2])));
                else
                    put(MIR_new_insn(mc, MIR_MOV, r(raw), r(freg[2])));
                if (from.sub)
                    put(MIR_new_insn(mc, MIR_XOR, r(raw), r(raw), i(INT64_C(1) << 29)));
                put(MIR_new_insn(mc, MIR_MOV, r(freg[0]), r(raw)));
                aux_pack(freg[1]);
            }
            if (to.pending) {
                put(MIR_new_insn(mc, MIR_MOV, r(raw), r(freg[0])));
                if (to.sub)
                    put(MIR_new_insn(mc, MIR_XOR, r(raw), r(raw), i(INT64_C(1) << 29)));
                put(MIR_new_insn(mc, MIR_PSTATE_SET, r(freg[2]), r(raw)));
                aux_unpack(freg[1]);
            }
#else
#endif
        }

        void queue_cfg_edge_conversion(MIR_insn_t branch, MIR_label_t target,
                                       const cfg_owner &from, const cfg_owner &to) {
#if X86_JIT_NZCV_CFG
            MIR_label_t trampoline = lab();
            branch->ops[0] = MIR_new_label_op(mc, trampoline);
            cfg_trampolines.push_back({trampoline, target, from, to});
#else
#endif
        }

        void note_cfg_edge(MIR_insn_t branch, MIR_label_t target) {
#if X86_JIT_NZCV_CFG
            auto &ls = cfg_labels[target];
            const cfg_owner from = current_cfg_owner();
            if (ls.placed && ls.owner_set) {
                if (!same_cfg_owner(from, ls.owner))
                    queue_cfg_edge_conversion(branch, target, from, ls.owner);
            } else {
                ls.incoming.push_back({branch, from});
            }
#else
#endif
        }

        void put_branch(MIR_insn_t branch, MIR_label_t target) {
            put(branch);
            note_cfg_edge(branch, target);
        }

        MIR_label_t lab() { return MIR_new_label(mc); }

        void place(MIR_label_t l) {
#if X86_JIT_NZCV_CFG
            auto &ls = cfg_labels[l];
            cfg_owner wanted = current_cfg_owner();
            if (!cfg_reachable && !ls.incoming.empty()) wanted = ls.incoming.front().owner;
            if (cfg_reachable && !same_cfg_owner(current_cfg_owner(), wanted)) {
                emit_cfg_owner_conversion(current_cfg_owner(), wanted);
                adopt_cfg_owner(wanted);
            }
            for (const auto &edge : ls.incoming)
                if (!same_cfg_owner(edge.owner, wanted))
                    queue_cfg_edge_conversion(edge.branch, l, edge.owner, wanted);
            ls.incoming.clear();
            ls.placed = ls.owner_set = true;
            ls.owner = wanted;
            adopt_cfg_owner(wanted);
            cfg_reachable = true;
#endif
            put(l);
        }

        void flush_cfg_trampolines() {
#if X86_JIT_NZCV_CFG
            for (const auto &t : cfg_trampolines) {
                put(t.entry);
                emit_cfg_owner_conversion(t.from, t.to);
                put(MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, t.target)));
            }
            cfg_trampolines.clear();
#endif
        }

        void br(MIR_insn_code_t c, MIR_label_t l, MIR_op_t a, MIR_op_t b) {
#if X86_JIT_NZCV_CFG
            if (keep_pstate_across_internal_op()) {
                if (c == MIR_BEQ || c == MIR_BNE) {
                    MIR_reg_t test = pstate_branch_tmp;
                    if (a.mode == MIR_OP_REG && b.mode == MIR_OP_INT && b.u.i == 0) test = a.u.reg;
                    else e3(MIR_XOR, r(test), a, b);
#if defined(PC_CI_RUNTIME_PROFILES)
                    flag_census_bump(&st->sc_nzcv_cfg_branch);
#endif
                    MIR_insn_t branch = MIR_new_insn(mc, c == MIR_BEQ ? MIR_BF : MIR_BT,
                                                     MIR_new_label_op(mc, l), r(test));
                    put_branch(branch, l);
                    return;
                }
                if ((c == MIR_BGE || c == MIR_BLT) && a.mode == MIR_OP_REG &&
                    b.mode == MIR_OP_INT && b.u.i == 0) {
                    // CBZ/CBNZ leave NZCV alone.
                    e3(MIR_URSH, r(pstate_branch_tmp), a, i(63));
#if defined(PC_CI_RUNTIME_PROFILES)
                    flag_census_bump(&st->sc_nzcv_cfg_branch);
#endif
                    MIR_insn_t branch = MIR_new_insn(mc, c == MIR_BGE ? MIR_BF : MIR_BT,
                                                     MIR_new_label_op(mc, l), r(pstate_branch_tmp));
                    put_branch(branch, l);
                    return;
                }
            }
#endif
            commit_deferred_nzcv(NZR_BRANCH);
            MIR_insn_t branch = MIR_new_insn(mc, c, MIR_new_label_op(mc, l), a, b);
            put_branch(branch, l);
        }

        bool can_preserve_pstate_diamond() const {
#if X86_JIT_NZCV_CFG
            return nzcv_pending && pstate_live;
#else
            return false;
#endif
        }

        void br_eq_preserve(MIR_insn_code_t c, MIR_label_t l, MIR_op_t a, MIR_op_t b,
                            bool preserve) {
#if X86_JIT_NZCV_CFG
            if (preserve && can_preserve_pstate_diamond() &&
                (c == MIR_BEQ || c == MIR_BNE)) {
                MIR_reg_t test = pstate_branch_tmp;
                if (a.mode == MIR_OP_REG && b.mode == MIR_OP_INT && b.u.i == 0) {
                    test = a.u.reg;
                } else {
                    // EOR and CBZ/CBNZ are both NZCV-transparent on AArch64.
                    e3(MIR_XOR, r(test), a, b);
                }
#if defined(PC_CI_RUNTIME_PROFILES)
                flag_census_bump(&st->sc_nzcv_cfg_branch);
#endif
                MIR_insn_t branch = MIR_new_insn(mc, c == MIR_BEQ ? MIR_BF : MIR_BT,
                                                 MIR_new_label_op(mc, l), r(test));
                put_branch(branch, l);
                return;
            }
#else
#endif
            br(c, l, a, b);
        }

        void br_straddle_preserve(MIR_label_t l, MIR_reg_t page_off, u32 size,
                                   bool preserve) {
#if X86_JIT_NZCV_CFG
            if (preserve && can_preserve_pstate_diamond()) {
                // ADD/AND/TBNZ leave PSTATE untouched.
                e3(MIR_ADD, r(pstate_branch_tmp), r(page_off), i(size - 1));
                e3(MIR_AND, r(pstate_branch_tmp), r(pstate_branch_tmp), i(0x1000));
#if defined(PC_CI_RUNTIME_PROFILES)
                flag_census_bump(&st->sc_nzcv_cfg_branch);
#endif
                MIR_insn_t branch = MIR_new_insn(mc, MIR_BT, MIR_new_label_op(mc, l),
                                                 r(pstate_branch_tmp));
                put_branch(branch, l);
                return;
            }
#else
#endif
            br(MIR_UBGT, l, r(page_off), i(0x1000ll - size));
        }
#if defined(__aarch64__)
        void loop_checkpoint(MIR_label_t exit) {
            e3(MIR_SUB, r(checkpoint_base), r(cpu), i(4096));
            MIR_insn_t store = MIR_new_insn(
                mc, MIR_FAULT_STORE, MIR_new_label_op(mc, exit),
                MIR_new_mem_op(mc, MIR_T_I64, static_cast<MIR_disp_t>(X86::dynamic_exit_checkpoint_offset),
                               checkpoint_base, 0, 1),
                r(gbudget));
            put_branch(store, exit);
        }
#endif
        void jmp(MIR_label_t l) {
            MIR_insn_t branch = MIR_new_insn(mc, MIR_JMP, MIR_new_label_op(mc, l));
            put_branch(branch, l);
#if X86_JIT_NZCV_CFG
            cfg_reachable = false;
#endif
        }

        void ret_imm(i64 v) {
            e2(MIR_MOV, r(t5), i(v));
            put(MIR_new_ret_insn(mc, 1, r(t5)));
        }
