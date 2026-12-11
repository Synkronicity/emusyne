    // The edge that closes a wait around a call (decode/wait_calls.inc): after two laps of its cycles, one after the
    // other, the laps up to the next event are passed over on a fixed clock, as a one-block wait's are; under dynamic
    // timing the lap parks at the head instead. `static_pc`: the head is the unit's start plus `head`, else EIP holds it.
    static void emit_wait_call_edge(ectx &e, const region::wait_costs &costs, u32 mark, bool static_pc, i64 head) {
        const x86_mir_layout &L = *e.L;
        const MIR_label_t first = e.lab(), second = e.lab(), done = e.lab();
        const u32 cost = costs[0];
        const bool several = costs[1] != 0; // the lap measured is one of them: t2 holds it
        e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_I64, L.wait_cycle_budget, e.cpu));
        e.e2(MIR_MOV, e.m(MIR_T_I64, L.wait_cycle_budget, e.cpu), e.r(e.gbudget));
        e.e2(MIR_MOV, e.r(e.t1), e.m(MIR_T_U32, L.wait_cycle_from, e.cpu));
        e.e3(MIR_SUB, e.r(e.t2), e.r(e.gbudget), e.r(e.t2));
        if (several) {
            const MIR_label_t matched = e.lab();
            for (size_t n = 0; n < costs.size() && costs[n]; ++n) e.br(MIR_BEQ, matched, e.r(e.t2), e.i(costs[n]));
            e.jmp(first);
            e.place(matched);
        } else {
            e.br(MIR_BNE, first, e.r(e.t2), e.i(cost));
        }
        e.br(MIR_BEQ, second, e.r(e.t1), e.i(mark));
        e.br(MIR_BNE, first, e.r(e.t1), e.i(wait_call_second_mark(mark)));
        e.e2(MIR_MOV, e.m(MIR_T_U32, L.wait_cycle_from, e.cpu), e.i(0));
        if (e.st->dynamic_timing) {
            // Out of the unit at the head, as its exit would leave, with the board told to park.
            ectx arm = e;
            arm.commit_deferred_nzcv(ectx::NZR_BOUNDARY);
            arm.mmx_spill(false);
            arm.xmm_spill(false);
            arm.x87_spill(false);
            if (arm.nb->checked_write && arm.x87_inline) arm.clear_staged_adj(true);
            arm.flush_gregs();
#if !X86_JIT_FLAG_NZCV
            arm.fstore_written();
#endif
            if (static_pc) {
                arm.e3(MIR_ADD, arm.r(arm.t5), arm.r(arm.veip), arm.i(head));
                if (!(arm.snap & (C::NSM_FLAT0 << SEG_CS))) arm.e2(MIR_UEXT32, arm.r(arm.t5), arm.r(arm.t5));
            } else {
#if X86_JIT_PC_RESIDENT
                arm.e2(MIR_MOV, arm.r(arm.t5), arm.r(arm.gpc));
#else
                arm.e2(MIR_MOV, arm.r(arm.t5), arm.r(arm.region_pc));
#endif
            }
            arm.e2(MIR_MOV, arm.m(MIR_T_I32, L.eip, arm.cpu), arm.r(arm.t5));
            arm.e2(MIR_MOV, arm.r(arm.t0), arm.i(1));
            arm.e2(MIR_MOV, arm.m(MIR_T_U8, L.wait_parked, arm.cpu), arm.r(arm.t0));
            arm.e2(MIR_MOV, arm.m(MIR_T_U8, L.vbe, arm.cpu), arm.r(arm.t0));
            arm.e2(MIR_MOV, arm.r(arm.gret), arm.m(MIR_T_I64, L.host_dispatch_forced_boundary, arm.cpu));
            arm.store_boundary_cycles();
            arm.jmp(e.Lexit);
        } else {
            e.br(MIR_BGE, done, e.r(e.gbudget), e.i(0));
            e.e2(MIR_NEG, e.r(e.t0), e.r(e.gbudget));
            e.e3(MIR_SUB, e.r(e.t0), e.r(e.t0), e.i(1));
            if (!several) e.e2(MIR_MOV, e.r(e.t2), e.i(cost));
            e.e3(MIR_UDIV, e.r(e.t1), e.r(e.t0), e.r(e.t2));
            e.e3(MIR_MUL, e.r(e.t0), e.r(e.t1), e.r(e.t2));
            e.e3(MIR_ADD, e.r(e.gbudget), e.r(e.gbudget), e.r(e.t0));
            e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_I64, L.wait_idle_ticks, e.cpu));
            e.e3(MIR_ADD, e.r(e.t2), e.r(e.t2), e.r(e.t0));
            e.e2(MIR_MOV, e.m(MIR_T_I64, L.wait_idle_ticks, e.cpu), e.r(e.t2));
            e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_I64, L.wait_idles, e.cpu));
            e.e3(MIR_ADD, e.r(e.t2), e.r(e.t2), e.i(1));
            e.e2(MIR_MOV, e.m(MIR_T_I64, L.wait_idles, e.cpu), e.r(e.t2));
            e.jmp(done);
        }
        e.place(second);
        e.e2(MIR_MOV, e.m(MIR_T_U32, L.wait_cycle_from, e.cpu), e.i(wait_call_second_mark(mark)));
        e.jmp(done);
        e.place(first);
        e.e2(MIR_MOV, e.m(MIR_T_U32, L.wait_cycle_from, e.cpu), e.i(mark));
        e.place(done);
    }

    static void emit_indexed_ci_bail_tail(ectx &e, native_block *nb, u32 index) {
        const bool graph = bool(e.nb->region);
        const auto prefix = graph ? e.r(e.region_ci_exit->prefix) : e.i(e.prefix[index]);
        const auto offset = graph ? e.r(e.region_ci_exit->offset) : e.i(e.offs[index]);
        const auto ci_index = graph ? e.r(e.region_ci_exit->index) : e.i(index);
        if (graph) {
            e.store_boundary_cycles();
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, e.L->cycles, e.cpu));
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), prefix);
            e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->cycles, e.cpu), e.r(e.t0));
        } else e.store_cycles(index);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        const auto local_retired = graph ? e.r(e.region_ci_exit->retired) : e.i(index);
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.L->ccret, e.cpu));
        if (graph) e.e3(MIR_ADDS, e.r(e.t0), e.r(e.t0), e.r(e.region_retired));
        e.e3(MIR_ADDS, e.r(e.t0), e.r(e.t0), local_retired);
        e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->ccret, e.cpu), e.r(e.t0));
#endif
        e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), offset);
        e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
        e.e2(MIR_MOV, e.r(e.t0),
             e.i(reinterpret_cast<i64>(&e.nb->host_dispatch_owner_cell.owner)));
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, 0, e.t0));
        e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nbci, e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.t0), ci_index);
        e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->nbci_cell, e.cpu), e.r(e.t0));
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        if (graph) e.e2(MIR_MOV, e.r(e.t0), e.r(e.region_ci_exit->retired));
        e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->settled_cells, e.cpu), e.r(e.t0));
#endif
        e.e2(MIR_MOV, e.r(e.t0), prefix);
        e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->settled_cycles, e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.t0), e.i(0));
        e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nbp, e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.t0), e.i(1));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->bail1, e.cpu), e.r(e.t0));
        e.jmp(e.Lexit);
    }

    static void emit_indexed_ci_bail(ectx &e, native_block *nb, u32 index) {
        const typename ectx::noreturn_arm arm(e);
        assert(index <= e.ncells);
        const auto *graph = e.nb->region.get();
        assert(!graph || index < e.ncells);
        const u32 ci_index = graph ? graph->sites[index].ci_cell : index;
        const u32 local_retired = graph ? graph->sites[index].local_retired : index;
        if (e.rep_cycle_live) {
            assert(!graph && index == e.k);
            e.rep_progress_cycles(e.t0);
            e.e3(MIR_ADD, e.r(e.gbudget), e.r(e.gbudget), e.r(e.t0));
        }
        e.mmx_spill(true);
        e.xmm_spill_exit(index);
        e.x87_spill(true, true);
        e.commit_deferred_nzcv(ectx::NZR_BOUNDARY);
        e.fstore_written();
        e.store_dirty_gregs();
        if (!graph) {
            emit_indexed_ci_bail_tail(e, nb, index);
            return;
        }
        if (!e.region_ci_exit->entry) {
            e.region_ci_exit->entry = e.lab();
            const auto temp = [&](const char *name) {
                return MIR_new_func_reg(e.mc, e.fi->u.func, MIR_T_I64, name);
            };
            e.region_ci_exit->prefix = temp("ci_exit_prefix");
            e.region_ci_exit->offset = temp("ci_exit_pc_offset");
            e.region_ci_exit->index = temp("ci_exit_index");
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            e.region_ci_exit->retired = temp("ci_exit_retired");
#endif
        }
        e.e2(MIR_MOV, e.r(e.region_ci_exit->prefix), e.i(e.prefix[index]));
        e.e2(MIR_MOV, e.r(e.region_ci_exit->offset), e.i(e.offs[index]));
        e.e2(MIR_MOV, e.r(e.region_ci_exit->index), e.i(ci_index));
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        e.e2(MIR_MOV, e.r(e.region_ci_exit->retired), e.i(local_retired));
#endif
        assert(!e.nzcv_pending);
        e.put(MIR_new_insn(e.mc, MIR_JMP, MIR_new_label_op(e.mc, e.region_ci_exit->entry)));
        e.cfg_reachable = false;
    }

    static void emit_x87_ci_bail(ectx &e, native_block *nb) {
        if (e.region_x87_ci_exit) {
            e.commit_deferred_nzcv(ectx::NZR_BOUNDARY);
            e.jmp(e.region_x87_ci_exit);
            return;
        }
        emit_indexed_ci_bail(e, nb, e.k);
    }

    static bool emit_native_hypercall(ectx &e, native_block *nb, const cell_t &c) {
        if (!e.st->native_hypercall_plan) return false;
        native_hypercall_plan plan{};
        const u8 fn = static_cast<u8>(c.immediate0);
        if (!e.st->native_hypercall_plan(fn, plan) || plan.host_service) return false;
        if (plan.eax_area_offset != UINT16_MAX &&
            static_cast<u32>(plan.eax_area_offset) + sizeof(u32) > native_hypercall_area::capacity)
            return false;

        e.commit_deferred_nzcv(ectx::NZR_BRANCH);
        constexpr i64 hbase = offsetof(native_hypercall_header, image_base);
        constexpr i64 hsize = offsetof(native_hypercall_header, image_size);
        constexpr i64 hcalls = offsetof(native_hypercall_header, calls);
        constexpr i64 hlast = offsetof(native_hypercall_header, last_call);
        constexpr i64 hregistered = offsetof(native_hypercall_header, registered);
        const i64 area = e.L->hypercall_acceleration;

        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, area + hregistered, e.cpu));
        e.e3(MIR_ADD, e.r(e.t1), e.r(e.veip),
             e.i(e.offs[e.k] + c.length - 3));
        e.e3(MIR_ADD, e.r(e.t1), e.r(e.t1),
             e.m(MIR_T_U32,
                 e.L->segd + static_cast<i64>(SEG_CS) * e.L->segd_stride + e.L->sg_base,
                 e.cpu));
        e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U32, area + hbase, e.cpu));
        e.e3(MIR_SUB, e.r(e.t1), e.r(e.t1), e.r(e.t2));
        e.e2(MIR_MOV, e.r(e.t2), e.m(MIR_T_U32, area + hsize, e.cpu));
        e.e3(MIR_ULT, e.r(e.t1), e.r(e.t1), e.r(e.t2));
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(e.t1));

        MIR_label_t Lfast = e.lab();
        e.br(MIR_BNE, Lfast, e.r(e.t0), e.i(0));
        emit_x87_ci_bail(e, nb);
        e.place(Lfast);

        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U64, area + hcalls, e.cpu));
        e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.i(1));
        e.e2(MIR_MOV, e.m(MIR_T_U64, area + hcalls, e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.t0), e.i(fn));
        e.e2(MIR_MOV, e.m(MIR_T_U8, area + hlast, e.cpu), e.r(e.t0));

        for (u32 n = 0; n < plan.stores; n++) {
            const auto &store = plan.store[n];
            e.e3(MIR_ADD, e.r(e.tea), e.r(e.GR(4)),
                 e.i(4 + static_cast<i64>(store.argument) * 4));
            mem_read(e, SEG_SS, e.tea, 4, e.tval, SK_CACHED);
            MIR_type_t type = MIR_T_U32;
            switch (store.kind) {
                case native_hypercall_store_kind::bool_value:
                    e.e3(MIR_NE, e.r(e.tval), e.r(e.tval), e.i(0));
                    type = MIR_T_U8;
                    break;
                case native_hypercall_store_kind::u8_value:
                    type = MIR_T_U8;
                    break;
                case native_hypercall_store_kind::u32_value:
                    break;
            }
            e.e2(MIR_MOV, e.m(type, area + store.area_offset, e.cpu), e.r(e.tval));
        }

        const auto &lookup = plan.lookup;
        if (lookup.values) {
            if (!lookup.fields || lookup.fields > native_hypercall_plan::max_stores ||
                !lookup.rows || !lookup.valid_rows || lookup.valid_rows > lookup.rows ||
                lookup.default_row >= lookup.rows ||
                static_cast<u32>(lookup.area_offset) + lookup.fields * sizeof(u32) >
                    native_hypercall_area::capacity)
                return false;

            e.e3(MIR_ADD, e.r(e.tea), e.r(e.GR(4)),
                 e.i(4 + static_cast<i64>(lookup.argument) * 4));
            mem_read(e, SEG_SS, e.tea, 4, e.tval, SK_CACHED);
            MIR_label_t Lrow = e.lab();
            e.br(MIR_UBLT, Lrow, e.r(e.tval), e.i(lookup.valid_rows));
            e.e2(MIR_MOV, e.r(e.tval), e.i(lookup.default_row));
            e.place(Lrow);

            e.e3(MIR_MUL, e.r(e.t1), e.r(e.tval),
                 e.i(static_cast<i64>(lookup.fields) * sizeof(u32)));
            e.e2(MIR_MOV, e.r(e.t2),
                 e.i(reinterpret_cast<i64>(lookup.values)));
            e.e3(MIR_ADD, e.r(e.t2), e.r(e.t2), e.r(e.t1));
            for (u32 n = 0; n < lookup.fields; n++) {
                e.e2(MIR_MOV, e.r(e.t0),
                     e.m(MIR_T_U32, static_cast<i64>(n) * sizeof(u32), e.t2));
                e.e2(MIR_MOV,
                     e.m(MIR_T_U32,
                         area + lookup.area_offset + static_cast<i64>(n) * sizeof(u32),
                         e.cpu),
                     e.r(e.t0));
            }
        }

        if (plan.eax_area_offset != UINT16_MAX)
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, area + plan.eax_area_offset, e.cpu));
        else
            e.e2(MIR_MOV, e.r(e.t0), e.i(plan.eax_value));
        e.set32(0, e.t0);
        return true;
    }

    static void emit_checked_write_self_boundary(ectx &e) {
        e.flush_gregs();
        e.mmx_spill(true);
        e.xmm_spill(true);
        e.x87_spill(false);
        e.commit_deferred_nzcv(ectx::NZR_BOUNDARY);
#if !X86_JIT_FLAG_NZCV
        e.fstore_written();
#endif
        e.charge(static_cast<i64>(e.prefix[e.k + 1]));
        e.store_boundary_cycles();
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.L->ccret, e.cpu));
        e.e3(MIR_ADDS, e.r(e.t0), e.r(e.t0), e.i(e.k + 1));
        e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->ccret, e.cpu), e.r(e.t0));
#endif
        if (!e.did_eip)
            e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.next_offset()));
        else {
#if X86_JIT_PC_RESIDENT
            e.e2(MIR_MOV, e.r(e.t5), e.r(e.gpc));
#else
            e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_U32, e.L->eip, e.cpu));
#endif
        }
        e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
        e.e2(MIR_MOV, e.r(e.t0), e.i(0));
        e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nbp, e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nbci, e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.t0), e.i(1));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->vbe, e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.gret),
             e.m(MIR_T_I64, e.L->host_dispatch_forced_boundary, e.cpu));
        e.jmp(e.Lexit);
    }

    // The instruction protected by STI/MOV-SS/POP-SS has completed and a maskable IRQ is now
    // deliverable.
    static void emit_shadow_irq_boundary(ectx &e) {
        e.x87_spill(false);
        e.commit_deferred_nzcv(ectx::NZR_BOUNDARY);
        e.store_dirty_gregs();
#if !X86_JIT_FLAG_NZCV
        e.fstore_written();
#endif
        e.charge(static_cast<i64>(e.prefix[e.k + 1]));
        e.store_boundary_cycles();
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.L->ccret, e.cpu));
        e.e3(MIR_ADDS, e.r(e.t0), e.r(e.t0), e.i(e.k + 1));
        e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->ccret, e.cpu), e.r(e.t0));
#endif
        if (!e.did_eip) {
            e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.next_offset()));
#if X86_JIT_PC_RESIDENT
            e.e2(MIR_UEXT32, e.r(e.gpc), e.r(e.t5));
#else
            e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
#endif
        }
#if X86_JIT_PC_RESIDENT
        e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.gpc));
#endif
        e.call_direct_rv0(reinterpret_cast<const void *>(&h_irq_boundary), e.t0);
        e.e2(MIR_MOV, e.r(e.t0), e.i(0));
        e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nbp, e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nbci, e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.t0), e.i(1));
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->vbe, e.cpu), e.r(e.t0));
        e.e2(MIR_MOV, e.r(e.gret),
             e.m(MIR_T_I64, e.L->host_dispatch_forced_boundary, e.cpu));
        e.jmp(e.Lexit);
    }

    static void emit_fldcw_conditional_boundary(ectx &e) {
        e.mmx_spill(true);
        e.xmm_spill(true);
        e.x87_spill(false);
        e.commit_deferred_nzcv(ectx::NZR_BOUNDARY);
        e.charge(static_cast<i64>(e.prefix[e.k + 1]));
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.L->ccret, e.cpu));
        e.e3(MIR_ADDS, e.r(e.t0), e.r(e.t0), e.i(e.k + 1));
        e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->ccret, e.cpu), e.r(e.t0));
#endif
        e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(e.next_offset()));
        e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
        e.e2(MIR_MOV, e.r(e.gret),
             e.m(MIR_T_I64, e.L->host_dispatch_dynamic_boundary, e.cpu));
        e.jmp(e.Lexit);
    }

    static void emit_fldcw_inline(ectx &e, MIR_reg_t raw_cw) {
        constexpr i64 cw_keep = 0x1F3F;
        constexpr i64 status_exception_mask = 0x3F;
        constexpr i64 status_es_b = X87::SW_ES | X87::SW_B;

        e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_I64, e.L->nsm, e.cpu));
        e.e3(MIR_AND, e.r(e.ob), e.r(e.t5), e.i(C::NSM_FP_MASKED));
        e.e3(MIR_AND, e.r(e.ores), e.r(raw_cw), e.i(cw_keep));
        e.e3(MIR_OR, e.r(e.ores), e.r(e.ores), e.i(0x40));
        e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fcw, e.cpu), e.r(e.ores));

        // An unmasked, already-latched exception asserts ES+B; otherwise both clear.
        MIR_label_t Lclear_es = e.lab(), Les_done = e.lab();
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U16, e.L->fsw, e.cpu));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.t0), e.i(status_exception_mask));
        e.e3(MIR_AND, e.r(e.t3), e.r(e.ores), e.i(status_exception_mask));
        e.e3(MIR_XOR, e.r(e.t3), e.r(e.t3), e.i(status_exception_mask));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.r(e.t3));
        e.br(MIR_BEQ, Lclear_es, e.r(e.t2), e.i(0));
        e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.i(status_es_b));
        e.jmp(Les_done);
        e.place(Lclear_es);
        e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(~status_es_b));
        e.place(Les_done);
        e.e2(MIR_MOV, e.m(MIR_T_U16, e.L->fsw, e.cpu), e.r(e.t0));

        MIR_label_t Lpending_done = e.lab();
        e.e3(MIR_URSH, e.r(e.t2), e.r(e.ores), e.i(10));
        e.e3(MIR_AND, e.r(e.t2), e.r(e.t2), e.i(3));
        e.e2(MIR_MOV, e.r(e.t3), e.i(1));
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, e.L->fhost_control_valid, e.cpu));
        e.br(MIR_BEQ, Lpending_done, e.r(e.t0), e.i(0));
        e.e2(MIR_MOV, e.r(e.t0),
             e.m(MIR_T_U8, e.L->fhost_rounding_applied, e.cpu));
        e.br(MIR_BNE, Lpending_done, e.r(e.t0), e.r(e.t2));
        e.e2(MIR_MOV, e.r(e.t3), e.i(0));
        e.place(Lpending_done);
        e.e2(MIR_MOV, e.m(MIR_T_U8, e.L->fhost_control_pending, e.cpu), e.r(e.t3));

        e.e3(MIR_AND, e.r(e.t2), e.r(e.ores), e.i(0x3F));
        e.e3(MIR_EQS, e.r(e.t2), e.r(e.t2), e.i(0x3F));
        e.e3(MIR_XOR, e.r(e.t2), e.r(e.t2), e.i(1));
        e.e3(MIR_LSH, e.r(e.t2), e.r(e.t2), e.i(31));
        e.e3(MIR_AND, e.r(e.t5), e.r(e.t5), e.i(~C::NSM_FP_MASKED));
        e.e3(MIR_OR, e.r(e.t5), e.r(e.t5), e.r(e.t2));
        e.e2(MIR_MOV, e.m(MIR_T_I64, e.L->nsm, e.cpu), e.r(e.t5));
        e.e2(MIR_MOV, e.r(e.gmask), e.r(e.t5));

        e.x87_host_control_clean = false;
        e.sse_forget();
        MIR_label_t Lcontinue = e.lab();
        e.e3(MIR_AND, e.r(e.oa), e.r(e.t5), e.i(C::NSM_FP_MASKED));
        e.br(MIR_BEQ, Lcontinue, e.r(e.oa), e.r(e.ob));
        emit_fldcw_conditional_boundary(e);
        e.place(Lcontinue);
    }
