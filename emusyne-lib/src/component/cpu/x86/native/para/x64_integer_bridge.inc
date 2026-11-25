template<variants V>
bool x86_native_jit<V>::emit_para_integer_block(ectx &e) {
#if defined(EMUSYNE_X64_PARA) && !X86_JIT_X64_PIN
        auto *nb = e.nb;
        if (!e.st->para_enabled || nb->region || e.st->tiered_compilation || nb->synchronous_exit ||
           nb->icount < 2 || !(nb->key.mode & 1u)) return false;
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (e.lockstep_block) return false;
#endif
        x64::integer_body body;
        uint32_t next = 0;
        i32 condition = -1;
        int32_t relative = 0;
        for (u32 n = 0; n < nb->icount; ++n) {
            const auto &c = nb->cells[n];
            if (c.has_lock || c.rep || !c.osize32 ||
               (c.prefix_cycles & C::decoded_cell_shadow_successor)) return false;
            next += c.length;
            const bool jcc = (c.opcode >= 0x70 && c.opcode <= 0x7f) ||
                (c.opcode == 0x0f && c.opcode2 >= 0x80 && c.opcode2 <= 0x8f);
            if (jcc || c.opcode == 0xe9 || c.opcode == 0xeb) {
                if (n + 1 != nb->icount) return false;
                condition = jcc ? ((c.opcode == 0x0f ? c.opcode2 : c.opcode) & 15) : -1;
                relative = c.opcode == 0xeb || (c.opcode >= 0x70 && c.opcode <= 0x7f)
                    ? static_cast<i8>(c.immediate0) : static_cast<i32>(c.immediate0);
            } else if (!body.cell(c)) return false;
        }
        body.continuation(next, condition, relative);
        body.charge(static_cast<uint32_t>(nb->modeled_sum));
        void *code = _MIR_publish_code(e.mc, body.code.data(), body.code.size());
        if (!code) abort();
        nb->para_body = code;
        nb->para_bytes = body.code.size();
        e.st->para_compiles.fetch_add(1, std::memory_order_relaxed);
        const auto bank = MIR_new_func_reg(e.mc, e.fi->u.func, MIR_T_I64, "para_bank");
        e.put(MIR_new_insn(e.mc, MIR_ALLOCA, e.r(bank), e.i(sizeof(x64::integer_state))));
        for (u32 n = 0; n < 8; ++n)
            e.e2(MIR_MOV, e.m(MIR_T_U32, n * 4, bank), e.r(e.GR(n)));
        e.e2(MIR_MOV, e.r(e.tval), e.i(2));
        const i64 flags[]{e.L->f_cf, e.L->f_pf, e.L->f_af, e.L->f_zf, e.L->f_sf, e.L->f_df, e.L->f_of};
        const u32 bits[]{0, 2, 4, 6, 7, 10, 11};
        for (u32 n = 0; n < 7; ++n) {
            e.ldf_bit(flags[n], e.t0);
            if (bits[n]) e.e3(MIR_LSH, e.r(e.t0), e.r(e.t0), e.i(bits[n]));
            e.e3(MIR_OR, e.r(e.tval), e.r(e.tval), e.r(e.t0));
        }
        e.e2(MIR_MOV, e.m(MIR_T_U32, 32, bank), e.r(e.tval));
        e.e2(MIR_MOV, e.m(MIR_T_U32, 36, bank), e.r(e.veip));
        e.e2(MIR_MOV, e.m(MIR_T_I64, 48, bank), e.r(e.cpu));
        e.e2(MIR_MOV, e.r(e.t0), e.i(reinterpret_cast<i64>(&e.nb->machine_code)));
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, 0, e.t0));
        e.e2(MIR_MOV, e.m(MIR_T_I64, 56, bank), e.r(e.t0));
        e.e2(MIR_MOV, e.m(MIR_T_I64, 40, bank), e.r(e.gbudget));
        const std::string pn = std::string(e.fi->u.func->name) + "_para";
        const auto proto = MIR_new_proto(e.mc, pn.c_str(), 0, nullptr, 2, MIR_T_P, "state", MIR_T_P, "body");
        e.e2(MIR_MOV, e.r(e.tfn), e.i(reinterpret_cast<i64>(&x64::emusyne_x64_enter_integer)));
        e.e2(MIR_MOV, e.r(e.t0), e.i(reinterpret_cast<i64>(code)));
        e.put(MIR_new_call_insn(e.mc, 4, MIR_new_ref_op(e.mc, proto), e.r(e.tfn), e.r(bank), e.r(e.t0)));
        for (u32 n = 0; n < 8; ++n) {
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, n * 4, bank));
            e.set32(n, e.t0);
        }
        e.e2(MIR_MOV, e.r(e.tval), e.m(MIR_T_U32, 32, bank));
        for (u32 n = 0; n < 7; ++n) {
            if (n == 5 ? !body.df_written : !body.flags_written) continue;
            e.e3(MIR_URSH, e.r(e.t0), e.r(e.tval), e.i(bits[n]));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.i(1));
            if (n == 1) e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.i(1));
            e.stf(flags[n], e.t0);
        }
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, 36, bank));
        e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->eip, e.cpu), e.r(e.t0));
        e.did_eip = true;
        if (e.st->para_stats) for (auto [counter, increment] : {std::pair<u64 *, u64>{&e.st->para_entries, 1},
                                      {&e.st->para_cells, nb->icount}}) {
            e.e2(MIR_MOV, e.r(e.t1), e.i(reinterpret_cast<i64>(counter)));
            e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_I64, 0, e.t1));
            e.e3(MIR_ADD, e.r(e.t0), e.r(e.t0), e.i(increment));
            e.e2(MIR_MOV, e.m(MIR_T_I64, 0, e.t1), e.r(e.t0));
        }
        return true;
#else
        return false;
#endif
    }


template<variants V>
bool x86_native_jit<V>::compile_pinned_integer(MIR_context_t mc, state *st, native_block *nb, size_t ctx_index) {
#if X86_JIT_X64_PIN
        nb->para_reject_reason = 1;
        bool service_boundary = nb->icount && nb->cells[nb->icount - 1].opcode == 0x0f &&
            nb->cells[nb->icount - 1].opcode2 == 0xff &&
            (nb->cells[nb->icount - 1].immediate0 & C::decoded_native_hypercall_service);
        bool scalar_boundary = false;
        if (nb->icount && st->native_hypercall_plan) {
            const auto &last = nb->cells.back();
            native_hypercall_plan plan{};
            scalar_boundary = last.opcode == 0x0f && last.opcode2 == 0xff &&
                st->native_hypercall_plan(static_cast<u8>(last.immediate0), plan) &&
                !plan.host_service && plan.terminal;
        }
        for (u32 n = 0; (service_boundary || scalar_boundary) && n + 1 < nb->icount; ++n)
            if (C::decoded_cell_may_set_synchronous_exit(nb->cells[n],
                    (nb->cells[n].immediate0 & C::decoded_native_hypercall_interior) != 0))
                service_boundary = scalar_boundary = false;
        // Real mode: PE clear, so never V86; paging off.
        const bool real_mode = !(nb->key.mode & 2u);
        const bool segmented = st->para_segmented && (nb->key.mode & 6u) == 2u;
        const native_region_layout *region = nb->region.get();
        if (!st->para_enabled || !st->host_dispatch || !st->host_dispatch_only ||
           (region && !st->para_regions) || st->tiered_compilation || !nb->icount ||
           !((nb->key.mode & 1u) || (real_mode && st->para_real_mode) || segmented)) return false;
        // SS.B, not the code size, sizes the stack pointer: SP wraps at 64K on a 16-bit stack.
        const bool ss16 = !(nb->snap_mask & C::NSM_SS32) && (real_mode || segmented);
        const u64 pin_bit = nb->snap_mask & C::NSM_CS_PIN_MASK;
        const auto pin_fits = [&]() -> bool {
            const u64 pin = st->para_cs_limit_pin, eip = nb->dbg_eip;
            u64 end = 0, target = 0;
            const auto static_target = [&](const auto &c, u32 at) {
                const u32 op = c.opcode;
                const bool jcc = (op >= 0x70 && op <= 0x7f) || (op == 0x0f && c.opcode2 >= 0x80 && c.opcode2 <= 0x8f);
                const bool rel8 = (op >= 0x70 && op <= 0x7f) || op == 0xeb || (op >= 0xe0 && op <= 0xe3);
                if (!jcc && op != 0xe9 && op != 0xeb && op != 0xe8 && !(op >= 0xe0 && op <= 0xe3)) return;
                const i64 rel = rel8 ? static_cast<i8>(c.immediate0) : c.osize32 ? static_cast<i32>(c.immediate0) : static_cast<i16>(c.immediate0);
                u64 t = static_cast<u32>(static_cast<i64>(eip) + at + rel);
                if (!c.osize32) t &= 0xffffu;
                target = std::max(target, t);
            };
            if (region) {
                for (const auto &site : region->sites) end = std::max<u64>(end, u64(static_cast<u32>(eip + site.next_offset - 1)) + 1);
                for (const auto &blk : region->blocks) {
                    for (const auto &e : blk.successors)
                        if (e.block == region::no_index) target = std::max<u64>(target, static_cast<u32>(eip + e.guest_offset));
                    if (blk.terminal == region::flow::exit && blk.count) {
                        const u32 n = blk.first + blk.count - 1;
                        static_target(nb->cells[n], region->sites[n].next_offset);
                    }
                }
            } else {
                u32 span = 0; for (u32 n = 0; n < nb->icount; ++n) span += nb->cells[n].length;
                end = eip + span;
                if (nb->icount) static_target(nb->cells[nb->icount - 1], span);
            }
            return end && end - 1 <= pin && target <= pin;
        };
        const bool pinned_cs = !real_mode && st->para_segmented && (nb->key.mode & 0x80u) != 0 && pin_bit && pin_fits();
        const bool pinned_hot = pinned_cs && st->para_cs_pin_hot;
        const bool flat_cs = !real_mode && ((nb->snap_mask & (C::NSM_FLAT0 << SEG_CS)) != 0 || pinned_hot);
        const bool linear_cs = real_mode || (!flat_cs && st->para_segmented);
        const bool limited_cs = !real_mode && !pinned_hot && st->para_segmented && (nb->key.mode & 0x80u) != 0;
        const bool code16 = !(nb->key.mode & 1u);
        if (region && (!flat_cs || linear_cs || limited_cs || code16 || real_mode)) return false;
        const auto bb_last = [&](u32 n) {
            const auto &b = region->blocks[region->sites[n].block];
            return n + 1 == b.first + b.count;
        };
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        if (st->diagnostics.replay.enabled) return false;
#endif
        if (auto filter = x64::compile_filter.load(std::memory_order_relaxed)) {
            u32 pc = nb->dbg_eip;
            for (const auto &c : nb->cells) {
                if (!filter(pc, c.opcode, c.modrm)) return false;
                pc += c.length;
            }
        }
        const auto &l = st->layout;
        x64::pinned_integer_artifact body;
        const auto host_x87_register_cell = [](const auto &c) {
            if (c.opcode < 0xd8 || c.opcode > 0xdf || !c.has_modrm || !c.ea.is_reg) return false;
            const u32 op = c.opcode, m = c.modrm, sub = (m >> 3) & 7;
            switch (op) {
                case 0xd8: case 0xdc: return true; // arithmetic and FCOM[P]
                case 0xd9:
                    return (m >= 0xc0 && m <= 0xcf) || m == 0xd0 || m == 0xe0 || m == 0xe1 ||
                           m == 0xe4 || m == 0xe5 || (m >= 0xe8 && m <= 0xee) || (m >= 0xf0);
                case 0xda: return m <= 0xdf || m == 0xe9; // FCMOVcc, FUCOMPP
                case 0xdb: return m <= 0xdf || m == 0xe2 ||
                                  (m >= 0xe8 && m <= 0xf7); // FCMOVcc, FNCLEX, F[U]COMI
                case 0xdd: return m <= 0xef; // FFREE/FST[P]/FUCOM[P]
                case 0xde: return m <= 0xcf || m == 0xd9 || m >= 0xe0; // arithmetic-pop, FCOMPP
                case 0xdf: return m <= 0xc7 || m == 0xe0 ||
                                  (m >= 0xe8 && m <= 0xf7); // FFREEP, FNSTSW, F[U]COMIP
            }
            return false;
        };
        // FNCLEX, FNINIT, the 32-bit environment images FLDENV/FNSTENV/FRSTOR/FNSAVE and the
        // FXSAVE group.
        const auto host_x87_state_cell = [](const auto &c) {
            if (!c.has_modrm) return false;
            const u32 sub = (c.modrm >> 3) & 7;
            if (c.opcode == 0xdb) return c.modrm == 0xe2 || c.modrm == 0xe3;
            if (c.ea.is_reg) return false;
            if (c.opcode == 0xd9 || c.opcode == 0xdd) return c.osize32 && (sub == 4 || sub == 6);
            return c.opcode == 0x0f && c.opcode2 == 0xae && sub <= 3 &&
                (sub <= 1 ? C::traits::isa_fxsr : C::traits::isa_sse);
        };
        bool has_host_x87 = false, read_base_in_gpr = false, has_saved_edi_recipe = false;
        constexpr u16 saved_edi_recipe = 3;
        const bool fp_errors = X86::host_fp_errors && st->fault_site_meta;
        const u64 para_fpu_ok = (fp_errors && st->real_ts) || st->fpu_guard ? 0 : C::NSM_FPU_OK;
        const u64 host_x87_mask = para_fpu_ok | C::NSM_PROT_NOT_V86 | (fp_errors ? 0 : C::NSM_FP_MASKED);
        const u64 host_x87_compile_mask = host_x87_mask & ~C::NSM_FPU_OK;
        const bool host_x87_candidate = st->x64_host_x87 &&
            (nb->snap_mask & host_x87_compile_mask) == host_x87_compile_mask;
        const auto host_x87_memory_width = [](const auto &c) -> u32 {
            if (!c.has_modrm || c.ea.is_reg) return 0;
            const u32 sub = (c.modrm >> 3) & 7;
            if (c.opcode == 0xd8 || c.opcode == 0xda) return 4; // float32 / int32 arithmetic
            if (c.opcode == 0xdc) return 8; // float64 arithmetic
            if (c.opcode == 0xde) return 2; // int16 arithmetic
            if ((c.opcode == 0xd9 && (sub == 5 || sub == 7)) || (c.opcode == 0xdd && sub == 7))
                return 2; // FLDCW / FNSTCW / FNSTSW
            if ((c.opcode == 0xd9 || c.opcode == 0xdd) && (sub == 0 || sub == 2 || sub == 3))
                return c.opcode == 0xd9 ? 4 : 8;
            if (c.opcode == 0xdb && (sub == 5 || sub == 7)) return 10;
            if (c.opcode == 0xdb && (sub == 0 || sub == 2 || sub == 3)) return 4;
            if (c.opcode == 0xdf && (sub == 0 || sub == 2 || sub == 3)) return 2;
            if (c.opcode == 0xdf && (sub == 5 || sub == 7)) return 8;
            if (c.opcode == 0xdf && (sub == 4 || sub == 6)) return 10; // packed BCD load/store
            return 0;
        };
        std::vector<fault_site> sites;
        std::vector<fault_marker> markers;
        struct x87_note_state { bool live{}; u16 opc{}; u32 eip{}; bool data{}; i8 seg{-1}; bool c1{}; };
        x87_note_state note;
        const auto emit_note = [&](auto &e, const x87_note_state &s) {
            if (s.c1) {
                e.bytes({0x45, 0x0f, 0xb7, 0x8f}); e.imm32(static_cast<u32>(l.fsw)); // movzx r9d,word fsw
                e.bytes({0xc4, 0x43, 0x7b, 0xf0, 0xc9, 10, 0x47, 0x8d, 0x0c, 0x09, 0xc4, 0x43, 0x7b, 0xf0, 0xc9, 23});
                e.byte(0x66); e.mem(0x89, 9, 15, l.fsw);
            }
            if (s.live) {
                e.mem(0x8d, 9, 11, s.eip); e.mem(0x89, 9, 15, l.fins_off);
                e.byte(0x66); e.mem(0x8b, 9, 15, l.cs); e.byte(0x66); e.mem(0x89, 9, 15, l.fins_sel);
                e.byte(0x66); e.mem(0xc7, 0, 15, l.fopc); e.byte(s.opc & 0xff); e.byte(s.opc >> 8);
            }
            if (s.data) {
                e.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xd9}); e.mem(0x89, 9, 15, l.fdata_off); // movq r9,xmm11
                e.byte(0x66); e.mem(0x8b, 9, 15, l.segsel[s.seg]); e.byte(0x66); e.mem(0x89, 9, 15, l.fdata_sel);
            }
        };
        const auto flush_note = [&] {emit_note(body,note);note={}; };
        struct ci_exit { std::vector<size_t> patches; u32 cell, offset, prefix; x64::integer_body flags;
                        bool on_stack{true}; x87_note_state note{}; };
        std::vector<ci_exit> ci_exits;
        struct device_access { size_t patch, access; u32 prefix, bytes; bool write; };
        std::vector<device_access> device_accesses;
        struct rep_exit { size_t patch; u32 offset, next, prefix, retired, iteration; i32 condition{-1}; };
        std::vector<rep_exit> rep_exits;
        struct state_exit { std::vector<size_t> patches; u32 next, charge; u8 request; bool dynamic{};
                           x87_note_state note{}; };
        std::vector<state_exit> state_exits;
        bool sync_terminal = false;
        bool shadow_tail_check = false;
        const auto movzx_ecx = [](auto &e, i64 home) {e.bytes({0x41,0x0f,0xb6,0x8f});e.imm32(static_cast<u32>(home)); };
        const auto set_test = [&](auto &e, i64 home) -> size_t {
            e.bytes({0x49, 0x89, 0xc9}); movzx_ecx(e, home); e.bytes({0xe3, 8, 0x4c, 0x89, 0xc9, 0xe9});
            const size_t patch = e.code.size(); e.imm32(0); e.bytes({0x4c, 0x89, 0xc9}); return patch;
        };
        const auto shadow_irq_test = [&](auto &e) -> size_t { // pin_INTR && IF
            e.bytes({0x49, 0x89, 0xc9}); movzx_ecx(e, l.pin_intr); e.bytes({0xe3, 18});
            movzx_ecx(e, l.f_if); e.bytes({0xe3, 8, 0x4c, 0x89, 0xc9, 0xe9});
            const size_t patch = e.code.size(); e.imm32(0); e.bytes({0x4c, 0x89, 0xc9}); return patch;
        };
        const auto popf_irq_test = [&](auto &e) -> std::vector<size_t> { // NMI || (INTR && IF && !inhibit)
            e.bytes({0x49, 0x89, 0xc9}); movzx_ecx(e, l.pin_nmi); e.bytes({0xe3, 8, 0x4c, 0x89, 0xc9, 0xe9});
            const size_t nmi = e.code.size(); e.imm32(0);
            movzx_ecx(e, l.pin_intr); e.bytes({0xe3, 30});
            movzx_ecx(e, l.f_if); e.bytes({0xe3, 20});
            movzx_ecx(e, l.interrupt_inhibit); e.bytes({0xe3, 2, 0xeb, 8, 0x4c, 0x89, 0xc9, 0xe9});
            const size_t intr = e.code.size(); e.imm32(0); e.bytes({0x4c, 0x89, 0xc9});
            return {nmi, intr};
        };
        u64 required = real_mode || limited_cs ? 0 : pinned_hot ? pin_bit : C::NSM_CS4G;
        if (pinned_cs) required |= pin_bit;
        u32 next = 0, prefix = 0; i32 condition = -1, counted_edge = -1; i32 relative = 0;
        bool dynamic_target = false, mmx_ready = false, counted_word = false, helper_successor = false;
        bool ip16 = false; // near transfer, 16-bit operand: IP wraps at 64K
        bool raw_stack_cached = false, raw_stack_write = false;
        i32 raw_stack_offset = 0;
        constexpr u16 status_flags = 0x8d5, flag_cf = 1, flag_zf = 0x40;
        const auto flag_effect = [=](const auto &c) -> std::pair<u16, u16> {
            const u32 op = c.opcode, op2 = c.opcode2, sub = (c.modrm >> 3) & 7;
            const u16 all = status_flags, none = 0;
            if (op < 0x40 && (op & 7) < 6 && op != 0x0f && op != 0x26 && op != 0x2e && op != 0x36 && op != 0x3e &&
               op != 0x27 && op != 0x2f && op != 0x37 && op != 0x3f)
                return {((op >> 3) == 2 || (op >> 3) == 3) ? flag_cf : none, all}; // ALU; ADC/SBB read CF
            if (op >= 0x80 && op <= 0x83) return {(sub == 2 || sub == 3) ? flag_cf : none, all};
            if (op == 0x84 || op == 0x85 || op == 0xa8 || op == 0xa9) return {none, all};
            if (op >= 0x40 && op <= 0x4f) return {none, u16(all & ~flag_cf)}; // INC/DEC keep CF
            if ((op == 0xfe || op == 0xff) && sub <= 1) return {none, u16(all & ~flag_cf)};
            if (op == 0xff || op == 0x8f || op == 0x8d || (op >= 0x88 && op <= 0x8b) || op == 0x86 || op == 0x87 ||
               (op >= 0x90 && op <= 0x99) || (op >= 0x50 && op <= 0x61) || op == 0x68 || op == 0x6a ||
               (op >= 0xa0 && op <= 0xa5) || (op >= 0xaa && op <= 0xab) || (op >= 0xac && op <= 0xad) ||
               (op >= 0xb0 && op <= 0xbf) || op == 0xc6 || op == 0xc7 || op == 0xc9 ||
               op == 0xe8 || op == 0xe9 || op == 0xeb || op == 0xc2 || op == 0xc3 || op == 0xe2 || op == 0xe3 ||
               op == 0xfc || op == 0xfd || op == 0x9b)
                return {none, none};
            // P6 MUL/IMUL write CF/OF and keep the undefined SZAP.
            if (op == 0xf6 || op == 0xf7) return {none, sub == 2 ? none : sub == 4 || sub == 5 ? u16(0x801) : all};
            if (op == 0x69 || op == 0x6b) return {none, u16(0x801)};
            if (op == 0xf8 || op == 0xf9) return {none, flag_cf};
            if (op == 0x9e) return {none, u16(all & ~0x800)}; // SAHF: all but OF
            if (op == 0x9f) return {u16(all & ~0x800), none}; // LAHF
            if (op == 0xa6 || op == 0xa7 || op == 0xae || op == 0xaf) return {none, c.rep ? none : all};
            if (op >= 0xd8 && op <= 0xdf) {
                const u32 m = c.modrm;
                if (c.has_modrm && c.ea.is_reg && (op == 0xda || op == 0xdb) && m <= 0xdf) return {all, none}; // FCMOVcc
                if (c.has_modrm && c.ea.is_reg && (op == 0xdb || op == 0xdf) && m >= 0xe8 && m <= 0xf7) return {none, all};
                return {none, none};
            }
            if (op == 0x0f) {
                if (op2 == 0xaf) return {none, u16(0x801)};
                if (op2 == 0xb0 || op2 == 0xb1 || op2 == 0xc0 || op2 == 0xc1 ||
                   op2 == 0x2e || op2 == 0x2f) return {none, all};
                if (op2 == 0xa3 || op2 == 0xab || op2 == 0xb3 || op2 == 0xbb || op2 == 0xba) return {none, flag_cf};
                if (op2 == 0xc7) return {none, flag_zf};
                if ((op2 >= 0x80 && op2 <= 0x8f) || (op2 >= 0x90 && op2 <= 0x9f) || (op2 >= 0x40 && op2 <= 0x4f) ||
                   op2 == 0xff) return {all, none};
                if (op2 == 0xb6 || op2 == 0xb7 || op2 == 0xbe || op2 == 0xbf || (op2 >= 0xc8 && op2 <= 0xcf) ||
                   op2 == 0x31 || op2 == 0x1f || op2 == 0xa4 || op2 == 0xa5 || op2 == 0xac || op2 == 0xad ||
                   op2 == 0xbc || op2 == 0xbd) return {none, none};
                if (op2 >= 0x10 && op2 <= 0x7f && op2 != 0x2e && op2 != 0x2f) return {none, none}; // SSE/MMX moves+math
                if (op2 >= 0xd0 && op2 <= 0xfe) return {none, none}; // MMX/SSE integer
                if (op2 == 0xc2 || op2 == 0xc6 || op2 == 0xae) return {none, none};
                return {all, none};
            }
            if (op == 0xc0 || op == 0xc1 || (op >= 0xd0 && op <= 0xd3)) {
                const u16 reads = (sub == 2 || sub == 3) ? flag_cf : none;
                // A known nonzero shift count defines every status flag (AF and
                // multi-bit OF are undefined); rotates touch only CF/OF.
                const bool known = op == 0xd0 || op == 0xd1 || ((op == 0xc0 || op == 0xc1) && (c.immediate0 & 31));
                return {reads, known && sub >= 4 ? all : none};
            }
            return {all, none};
        };
        std::vector<u16> flags_live(nb->icount + 1, status_flags);
        for (u32 n = nb->icount; n-- > 0;) {
            const auto [reads, writes] = flag_effect(nb->cells[n]);
            const u16 out = region && bb_last(n) ? status_flags : flags_live[n + 1];
            flags_live[n] = static_cast<u16>((out & ~writes) | reads);
        }
        std::vector<size_t> helper_exits;
        const auto note_transparent = [&](const auto &c) {
            const u32 op = c.opcode, op2 = c.opcode2, sub = (c.modrm >> 3) & 7;
            if (op >= 0xd8 && op <= 0xdf) {
                if (c.ea.is_reg) return true;
                if ((op == 0xd9 || op == 0xdd) && (sub == 4 || sub == 6)) return false; // environment images
                const u32 seg = c.seg_override >= 0 ? c.seg_override : c.ea.default_seg;
                const u64 m = nb->snap_mask;
                return (m & ((C::NSM_FLAT0 | C::NSM_ED0) << seg)) && (m & ((C::NSM_FLATW0 | C::NSM_EDW0) << seg));
            }
            if (op == 0x0f)
                return (op2 >= 0x80 && op2 <= 0x9f) || (op2 >= 0x40 && op2 <= 0x4f) || op2 == 0xb6 || op2 == 0xb7 ||
                    op2 == 0xbe || op2 == 0xbf || op2 == 0xa3 || op2 == 0xab || op2 == 0xb3 || op2 == 0xbb ||
                    op2 == 0xba || op2 == 0xa4 || op2 == 0xa5 || op2 == 0xac || op2 == 0xad || op2 == 0xaf ||
                    op2 == 0xbc || op2 == 0xbd || (op2 >= 0xc8 && op2 <= 0xcf) || op2 == 0xc0 || op2 == 0xc1 ||
                    op2 == 0xb0 || op2 == 0xb1;
            if ((op >= 0xa4 && op <= 0xa7) || (op >= 0xaa && op <= 0xaf) || (op >= 0x6c && op <= 0x6f) ||
               (op >= 0xe4 && op <= 0xe7) || (op >= 0xec && op <= 0xef)) return false; // strings, port I/O
            if (op == 0x8e || op == 0x07 || op == 0x17 || op == 0x1f || op == 0xc4 || op == 0xc5) return false;
            if (op == 0x9a || op == 0xea || op == 0xca || op == 0xcb || (op >= 0xcc && op <= 0xcf) || op == 0xf1 ||
               op == 0x62 || op == 0xf4 || (op == 0xff && (sub == 3 || sub == 5))) return false;
            return true;
        };
        // Win9x Win32 DS and SS are expand-down, base zero, limit 0xFFF.
        const auto gpr_writes = [](const auto &c) -> u32 {
            const u32 op = c.opcode, op2 = c.opcode2, sub = (c.modrm >> 3) & 7, rm = c.modrm & 7;
            constexpr u32 EAX = 1, ECX = 2, EDX = 4, EBX = 8, ESP = 16, ALL = 0x1ff;
            if (c.rep || c.has_lock) return ALL;
            const auto byte_reg = [](u32 r) { return 1u << (r & 3); }; // AL..BL, AH..BH
            const bool byte_op = op < 0x40 ? !(op & 1) : op == 0x86 || op == 0x88 || op == 0x8a || op == 0xc6 ||
                op == 0x80 || op == 0x82 || op == 0xc0 || op == 0xd0 || op == 0xd2 || op == 0xf6 || op == 0xfe;
            const u32 R = byte_op ? byte_reg(sub) : 1u << sub;
            const u32 M = !c.has_modrm || !c.ea.is_reg ? 0 : byte_op ? byte_reg(rm) : 1u << rm;
            if (op < 0x40) {
                const u32 f = op & 7;
                if (f > 5 || op == 0x0f) return ALL; // segment push/pop, BCD, 0F
                const bool cmp = (op >> 3) == 7;
                if (f < 2) return cmp ? 0 : M;
                if (f < 4) return cmp ? 0 : R;
                return cmp ? 0 : EAX;
            }
            if (op < 0x50) return 1u << (op & 7); // INC/DEC r32
            if (op < 0x58) return ESP;
            if (op < 0x60) return ESP | (1u << (op & 7));
            if (op == 0x68 || op == 0x6a || op == 0x9c) return ESP;
            if (op == 0x69 || op == 0x6b) return R;
            if ((op >= 0x70 && op <= 0x7f) || op == 0xeb || op == 0xe9 || op == 0x90 || op == 0x9b || op == 0x9e ||
               op == 0x84 || op == 0x85 || op == 0xa8 || op == 0xa9 || op == 0xa2 || op == 0xa3 ||
               (op >= 0xf8 && op <= 0xfd) || op == 0xf5) return 0;
            if (op >= 0x80 && op <= 0x83) return sub == 7 ? 0 : M;
            if (op == 0x86 || op == 0x87) return R | M;
            if (op == 0x88 || op == 0x89 || op == 0x8c || op == 0xc6 || op == 0xc7 || op == 0xc0 || op == 0xc1 ||
               (op >= 0xd0 && op <= 0xd3)) return M;
            if (op == 0x8a || op == 0x8b || op == 0x8d) return R;
            if (op >= 0x91 && op <= 0x97) return EAX | (1u << (op & 7));
            if (op == 0x98 || op == 0x9f || op == 0xa0 || op == 0xa1 || op == 0xd7) return EAX;
            if (op == 0x99) return EDX;
            if (op >= 0xb0 && op <= 0xb7) return byte_reg(op & 7);
            if (op >= 0xb8 && op <= 0xbf) return 1u << (op & 7);
            if (op == 0xe8 || op == 0xc2 || op == 0xc3) return ESP;
            if (op == 0xf6 || op == 0xf7) return sub < 2 ? 0 : sub < 4 ? M : EAX | EDX;
            if (op == 0xfe || op == 0xff) return sub < 2 ? M : sub == 2 || sub == 6 ? ESP : sub == 4                                                          ? 0 : ALL;
            if (op >= 0xd8 && op <= 0xdf) return op == 0xdf && c.modrm == 0xe0 ? EAX : 0; // FNSTSW AX
            if (op == 0x0f) {
                if ((op2 >= 0x80 && op2 <= 0x8f) || op2 == 0xa3 || (op2 == 0xba && sub == 4)) return 0;
                if (op2 >= 0x90 && op2 <= 0x9f) return c.ea.is_reg ? byte_reg(rm) : 0;
                if ((op2 >= 0x40 && op2 <= 0x4f) || op2 == 0xaf || op2 == 0xb6 || op2 == 0xb7 || op2 == 0xbe ||
                   op2 == 0xbf || op2 == 0xbc || op2 == 0xbd) return 1u << sub;
                if (op2 == 0xab || op2 == 0xb3 || op2 == 0xbb || op2 == 0xba || op2 == 0xa4 || op2 == 0xa5 ||
                   op2 == 0xac || op2 == 0xad) return c.ea.is_reg ? 1u << rm : 0;
                if (op2 >= 0xc8 && op2 <= 0xcf) return 1u << (op2 & 7);
                if (op2 == 0xc0 || op2 == 0xc1) return (1u << sub) | (c.ea.is_reg ? 1u << rm : 0);
                if (op2 == 0xb0 || op2 == 0xb1) return EAX | (c.ea.is_reg ? 1u << rm : 0);
                if (op2 == 0x31) return EAX | EDX;
                if (op2 == 0xa2) return EAX | ECX | EDX | EBX;
            }
            return ALL;
        };
        const auto unconditional_access = [](const auto &c) {
            const u32 op = c.opcode, op2 = c.opcode2, sub = (c.modrm >> 3) & 7;
            if (op < 0x40) return (op & 7) < 4 && op != 0x0f;
            return (op >= 0x80 && op <= 0x8b && op != 0x8d) || op == 0xc6 || op == 0xc7 || op == 0x69 ||
                op == 0x6b || (op >= 0xa0 && op <= 0xa3) || ((op == 0xf6 || op == 0xf7) && sub < 4) ||
                ((op == 0xfe || op == 0xff) && sub < 2) || (op >= 0xd8 && op <= 0xdf) ||
                (op == 0x0f && (op2 == 0xb6 || op2 == 0xb7 || op2 == 0xbe || op2 == 0xbf || op2 == 0xaf));
        };
        struct ea_group { u8 seg; i32 lo, hi; u32 members; };
        std::vector<ea_group> ea_groups;
        std::vector<i32> cell_group(nb->icount, -1);
        {
            i32 open[8][9];
            for (auto &s : open) for (auto &g : s) g = -1;
            for (u32 k = 0; k < nb->icount; ++k) {
                const auto &c = nb->cells[k];
                if (region && !region->sites[k].local_retired) for (auto &s : open) for (auto &g : s) g = -1;
                const u32 op = c.opcode, op2 = c.opcode2;
                const bool moffs = op >= 0xa0 && op <= 0xa3;
                const bool plain = c.asize32 && !c.rep && (moffs || (c.has_modrm && !c.ea.is_reg &&
                    c.ea.index == 0xFF && op != 0x8d && !(op == 0x0f && (op2 == 0x18 || op2 == 0x1f ||
                    op2 == 0xa3 || op2 == 0xab || op2 == 0xb3 || op2 == 0xbb))));
                if (plain) {
                    const u32 seg = c.seg_override >= 0 ? c.seg_override : moffs ? SEG_DS : c.ea.default_seg;
                    const u32 base = moffs || c.ea.base > 7 ? 8 : c.ea.base;
                    const i32 disp = moffs ? static_cast<i32>(c.immediate0) : c.ea.displacement;
                    i32 &g = open[seg][base];
                    if (g >= 0) {
                        const auto &e = ea_groups[g];
                        const i64 lo = std::min<i64>(e.lo, disp), hi = std::max<i64>(e.hi, disp);
                        if (hi - lo > 0x100000) g = -1;
                    }
                    if (g < 0) { g = static_cast<i32>(ea_groups.size()); ea_groups.push_back({static_cast<u8>(seg), disp, disp, 0}); }
                    auto &e = ea_groups[g];
                    e.lo = std::min(e.lo, disp); e.hi = std::max(e.hi, disp); e.members++;
                    cell_group[k] = g;
                }
                const u32 w = gpr_writes(c);
                if (w & 0x100) { for (auto &s : open) for (auto &g : s) g = -1; }
                else for (u32 r = 0; r < 8; ++r) if (w & (1u << r)) for (auto &s : open) s[r] = -1;
            }
        }
        std::vector<u32> group_proven(ea_groups.size(), 0);
        i64 last_dword_store = -2;
        const auto plain_dword_store = [](const auto &c) {
            return c.opcode == 0x89 && c.osize32 && c.asize32 && !c.has_lock && !c.rep &&
                c.has_modrm && !c.ea.is_reg && c.ea.index == 0xFF;
        };
        static const bool bmi2 = __builtin_cpu_supports("bmi2"); // P6 MUL/IMUL keep the undefined SZAP. AMD Zen does too; a host which computes them from
                                                               // the product: Intel P4 and later.
        static const bool host_multiply_keeps_szap = [] {
            const auto run = [](u64 flags_in, u32 a, u32 b) {
                u64 out;
                asm volatile("push %[in]\n\tpopfq\n\timull %%ecx,%%eax\n\tpushfq\n\tpop %[out]"
                             : [out] "=r"(out), "+a"(a) : [in] "r"(flags_in), "c"(b) : "cc");
                return out & 0xd4;
            };
            const bool keeps = run(0x2d6, 3, 5) == 0xd4 && run(0x202, 0, 0) == 0 && run(0x202, 0x80000000u, 1) == 0;
            const char *force = test_env("PARA_SZAP_MERGE");
            const bool forced = force && (*force == '0' || *force == '1');
            const bool result = forced ? *force == '0' : keeps;
            if (console_diagnostics) std::fprintf(stderr, "[x86-para] the host's multiply %s SF/ZF/AF/PF: %s around MUL/IMUL%s\n",
                         keeps ? "keeps" : "computes", result ? "no merge" : "guest flags merged",
                         forced ? " (PARA_SZAP_MERGE)" : "");
            return result;
        }();
        const bool exit_deadline = !st->dynamic_timing;
        const bool count_cycles = st->dynamic_charges;
        std::vector<bool> lap_parks;
        if (region && !exit_deadline && st->wait_loops_idle && !nb->checked_memory)
            for (const auto &lap : region->wait_laps) {
                bool raw = true;
                for (const u32 b : lap)
                    for (u32 n = region->blocks[b].first; n < region->blocks[b].first + region->blocks[b].count; ++n)
                        raw = raw && !checked_write_cell(nb->checked_memory_cells, nb->ci_cell(n)) &&
                            !checked_write_cell(nb->checked_write_cells, nb->ci_cell(n));
                lap_parks.push_back(raw);
            }
        std::vector<i64> bb_label(region ? region->blocks.size() : 0, -1);
        std::vector<std::pair<size_t, u32>> bb_jumps;
        struct region_checkpoint { size_t patch; u32 offset; };
        std::vector<region_checkpoint> region_checkpoints;
        std::vector<size_t> body_dues;
        const auto region_dispatch = [&] {
            body.mem(0x89, 11, 15, l.eip);
            size_t exhausted = 0;
            if (!exit_deadline) {
            } else if (bmi2) {
                body.bytes({0x49, 0x89, 0xca, 0xb9, 63, 0, 0, 0, 0xc4, 0xc2, 0xf3, 0xf7, 0xcd}); // r10=rcx; shrx
                body.bytes({0xe3, 0}); exhausted = body.code.size();
                body.bytes({0x4c, 0x89, 0xd1});
            } else body_dues.push_back(body.deadline_neutral());
            body.mem(0x8b, 8, 15, l.host_dispatch_aperture, true);
            body.bytes({0x4f, 0x8b, 0x34, 0xd8, 0x41, 0xff, 0xe6}); // mov r14,[r8+r11*8]; jmp r14
            if (exhausted) {
                body.code[exhausted - 1] = static_cast<u8>(body.code.size() - exhausted);
                body.bytes({0x4c, 0x89, 0xd1, 0xe9}); body_dues.push_back(body.code.size()); body.imm32(0);
            }
        };
        bool fpu_guarded = false;
        for (u32 n = 0; n < nb->icount; ++n) {
            const auto &c = nb->cells[n];
            if (region) {
                const auto &site = region->sites[n];
                next = site.guest_offset; prefix = site.local_cycles;
                if (!site.local_retired) {
                    bb_label[site.block] = static_cast<i64>(body.code.size());
                    raw_stack_cached = false; mmx_ready = false; fpu_guarded = false;
                    condition = -1; counted_edge = -1; relative = 0; dynamic_target = false; ip16 = false;
                    if (n) body.flags_written = body.df_written = true;
                }
            }
            if (!note_transparent(c)) flush_note();
            i32 cell_led_group = -1;
            const x87_note_state cell_note = note;
            const size_t cell_state = state_exits.size();
            const size_t cell_code = body.code.size(), cell_sites = sites.size(),
                cell_markers = markers.size(), cell_ci = ci_exits.size(), cell_rep = rep_exits.size(),
                cell_device = device_accesses.size();
            const u64 cell_required = required;
            const bool cell_flags = body.flags_written, cell_df = body.df_written;
            const i32 cell_condition = condition, cell_counted = counted_edge;
            const i32 cell_relative = relative;
            const bool cell_dynamic = dynamic_target, cell_ip16 = ip16;
            const u32 cell_next = next;
            const u32 check_op = c.opcode, check_two = c.opcode2;
            if (st->real_ts_check && (check_op == 0x9b || (check_op >= 0xd8 && check_op <= 0xdf) ||
               (check_op == 0x0f && ((check_two >= 0x10 && check_two <= 0x17) || (check_two >= 0x28 && check_two <= 0x2f) ||
                (check_two >= 0x50 && check_two <= 0x7f) || check_two == 0xae || check_two == 0xc2 ||
                (check_two >= 0xc4 && check_two <= 0xc6) || check_two >= 0xd0)))) { // TEMP PARA_REAL_TS_CHECK: a border missed stops at the guest's FPU cell, the only place TS matters
                body.bytes({0x9c, 0x50, 0x0f, 0x20, 0xc0, 0xc1, 0xe8, 3, 0x83, 0xe0, 1}); // pushfq; push rax; mov rax,cr0; shr eax,3; and eax,1
                body.bytes({0x41, 0x3a, 0x87}); body.imm32(static_cast<u32>(l.guest_ts)); // cmp al,[r15+guest_ts]
                body.bytes({0x74, 2, 0x0f, 0x0b, 0x58, 0x9d}); // je +2; ud2; pop rax; popfq
            }
            // CR0.TS or EM: #NM (#UD for SSE with EM) at x87, MMX, SSE and FXSAVE-family instructions.
            const bool fpu_cell = check_op == 0x9b || (check_op >= 0xd8 && check_op <= 0xdf) ||
                (check_op == 0x0f && ((check_two >= 0x10 && check_two <= 0x17) || (check_two >= 0x28 && check_two <= 0x2f) ||
                 (check_two >= 0x50 && check_two <= 0x7f) || check_two == 0xc2 || (check_two >= 0xc4 && check_two <= 0xc6) ||
                 check_two >= 0xd0 || (check_two == 0xae && !c.ea.is_reg && ((c.modrm >> 3) & 7) <= 3)));
            bool cell_fpu_guard = false;
            if (st->fpu_guard && fpu_cell && !fpu_guarded) {
                fault_site site{next, prefix, C::decoded_prefix_cycles(c), nb->ci_cell(n), 0,
                                static_cast<u8>(c.asize32), FSK_FP_EXCEPTION};
                site.x64_native_flags = true;
                markers.push_back({body.code.size(), static_cast<u32>(sites.size()), 8, 0});
                sites.push_back(site);
                body.mem(0x89, 13, 15, st->fpu_guard_offset, true); // mov [r15+guard],r13
                cell_fpu_guard = fpu_guarded = true;
            }
            const bool native_cell = [&]() -> bool {
            nb->para_reject_opcode = c.opcode == 0x0f ? 256 + c.opcode2 : c.opcode;
            nb->para_reject_reason = 2;
            const bool scalar_sse = c.rep == 0xf3 && c.opcode == 0x0f && C::traits::isa_sse && katmai_xmm_0f(c.opcode2);
            const bool native_string = (c.opcode >= 0xa4 && c.opcode <= 0xa7) ||
                (c.opcode >= 0xaa && c.opcode <= 0xaf);
            if ((c.has_lock && !body.lock_memory_cell(c)) ||
               (c.rep && !scalar_sse && !native_string)) return false;
            if (native_string && (nb->checked_memory || checked_write_cell(nb->checked_memory_cells, nb->ci_cell(n))))
                return false;
            if (c.prefix_cycles & C::decoded_cell_shadow_successor) body.store8(l.interrupt_inhibit, 0);
            const u32 offset = next, op = c.opcode, sub = (c.modrm >> 3) & 7;
            const bool stack_pin_cell = (op >= 0x50 && op <= 0x61) || op == 0x68 || op == 0x6a ||
                (c.has_modrm && c.ea.is_reg && ((op == 0xff && sub == 6) || (op == 0x8f && sub == 0)));
            if (!stack_pin_cell) raw_stack_cached = false;
            if (st->para_skip_x87 && op >= 0xd8 && op <= 0xdf) return false;
            next += c.length;
            const bool byte_memory = op == 0x86 || op == 0x88 || op == 0x8a || op == 0xc6 || op == 0xa0 || op == 0xa2 ||
                op == 0x80 || op == 0x82 || op == 0x84 || op == 0xf6 || op == 0xfe ||
                op == 0xc0 || op == 0xd0 || op == 0xd2 ||
                (op < 0x40 && ((op & 7) == 0 || (op & 7) == 2)) ||
                (op == 0x0f && ((c.opcode2 >= 0x90 && c.opcode2 <= 0x9f) || c.opcode2 == 0xb0 || c.opcode2 == 0xc0));
            const bool extension = op == 0x0f && (c.opcode2 == 0xb6 || c.opcode2 == 0xb7 || c.opcode2 == 0xbe || c.opcode2 == 0xbf);
            const u32 memory_size = byte_memory ? 1 : extension ? (c.opcode2 & 1 ? 2 : 1) : c.osize32                                     ? 4 : 2;
            const auto segment_kind = [&](u32 seg, bool write) {
                if (nb->snap_mask & ((write ? C::NSM_FLATW0 : C::NSM_FLAT0) << seg)) return 0;
                if (nb->snap_mask & ((write ? C::NSM_EDW0 : C::NSM_ED0) << seg)) return 1;
                if (nb->snap_mask & ((write ? C::NSM_SEGW0 : C::NSM_SEG0) << seg)) return 2;
                return -1;
            };
            const auto admission = [&](u32 seg, bool write) {
                nb->para_reject_reason = 4;
                if (!st->fault_site_meta) return false;
                const i32 kind = segment_kind(seg, write);
                if (kind < 0) return false;
                const u64 read_bit = kind == 0 ? C::NSM_FLAT0 : kind == 1 ? C::NSM_ED0 : C::NSM_SEG0;
                const u64 write_bit = kind == 0 ? C::NSM_FLATW0 : kind == 1 ? C::NSM_EDW0 : C::NSM_SEGW0;
                const u64 assumptions = (real_mode ? 0 : C::NSM_PG) | C::NSM_AC_OFF | C::NSM_HOST_MMU |
                    (read_bit << seg) | (write ? write_bit << seg : 0) |
                    (seg == SEG_SS ? (ss16 ? C::NSM_SS16 : C::NSM_SS32) : 0);
                if ((nb->snap_mask & assumptions) != assumptions) return false;
                required |= assumptions; return true;
            };
            const auto segment_address = [&](u32 seg, bool write, u32 size, bool ea = false) {
                const i32 kind = segment_kind(seg, write);
                if (!kind) return;
                const i32 g = ea && kind == 1 && cell_group[n] >= 0 && ea_groups[cell_group[n]].seg == seg
                    ? cell_group[n] : -1;
                if (g >= 0 && group_proven[g] && group_proven[g] - 1 < n) return;
                ci_exit slow{{}, nb->ci_cell(n), offset, prefix, {}};
                slow.flags.flags_written = body.flags_written; slow.flags.df_written = body.df_written;
                const auto fail = [&](u32 cc) { slow.patches.push_back(body.branch(cc)); };
                const auto leave_if_negative = [&] {
                    body.bytes({0x4c, 0x87, 0xc9, 0x48, 0x0f, 0xc9, 0x0f, 0xb6, 0xc9}); // xchg rcx,r9; bswap rcx; movzx ecx,cl
                    body.bytes({0xe3, 8}); // jrcxz ok
                    body.bytes({0x4c, 0x89, 0xc9}); // mov rcx,r9
                    body.byte(0xe9); slow.patches.push_back(body.code.size()); body.imm32(0);
                    body.bytes({0x4c, 0x89, 0xc9}); // ok: mov rcx,r9
                };
                const auto base = l.segd + seg * l.segd_stride;
                const bool save = (flags_live[n] & status_flags) != 0;
                if (g >= 0 && ea_groups[g].members > 1 && unconditional_access(c)) {
                    const auto &grp = ea_groups[g];
                    const i64 own = (op >= 0xa0 && op <= 0xa3) ? static_cast<i32>(c.immediate0) : c.ea.displacement;
                    const i32 delta = static_cast<i32>(grp.lo - own), span = grp.hi - grp.lo;
                    slow.on_stack = false;
                    if (delta) body.mem(0x8d, 8, 8, delta); // lea r8d,[r8+delta]
                    if (save) {
                        body.mem(0x8b, 9, 15, base + l.sg_limit); // mov r9d,limit
                        body.bytes({0x49, 0xf7, 0xd1}); // not r9
                        body.bytes({0x4f, 0x8d, 0x0c, 0x08}); // lea r9,[r8+r9]
                        leave_if_negative();
                        if (span) {
                            body.mem(0x8d, 9, 8, static_cast<i64>(span) - 0x80000000ll, true);
                            body.mem(0x8d, 9, 9, -0x80000000ll, true);
                            body.bytes({0x49, 0xf7, 0xd1}); // not r9
                            leave_if_negative();
                        }
                    } else {
                        body.mem(0x3b, 8, 15, base + l.sg_limit); fail(6); // cmp r8d,limit; jbe
                        if (span) {
                            body.mem(0x8d, 9, 8, span, true); // lea r9,[r8+span]
                            body.bytes({0x49, 0xc1, 0xe9, 32}); fail(5); // shr r9,32; jnz
                        }
                    }
                    if (delta) body.mem(0x8d, 8, 8, -static_cast<i64>(delta));
                    group_proven[g] = n + 1; cell_led_group = g;
                    ci_exits.push_back(std::move(slow));
                    return;
                }
                if (save) {
                    slow.on_stack = false;
                    body.mem(0x8b, 9, 15, base + l.sg_limit); // mov r9d,limit
                    if (kind == 1) {
                        body.bytes({0x49, 0xf7, 0xd1}); // not r9
                        body.bytes({0x4f, 0x8d, 0x0c, 0x08}); // lea r9,[r8+r9]
                    } else {
                        body.bytes({0x49, 0xf7, 0xd0}); // not r8
                        body.bytes({0x4f, 0x8d, 0x8c, 0x01}); // lea r9,[r9+r8+2-size]
                        body.imm32(static_cast<u32>(2 - static_cast<i32>(size)));
                        body.bytes({0x49, 0xf7, 0xd0}); // not r8
                    }
                    leave_if_negative();
                    if (kind == 2) {
                        body.mem(0x8b, 9, 15, base + l.sg_base);
                        body.bytes({0x47, 0x8d, 0x04, 0x08}); // lea r8d,[r8+r9]
                    }
                    ci_exits.push_back(std::move(slow));
                    return;
                }
                slow.on_stack = false;
                if (kind == 1) {
                    // Win9x expand-down stack: base zero, offset strictly above limit.
                    body.mem(0x3b, 8, 15, base + l.sg_limit); fail(6);
                } else {
                    body.mem(0x8b, 9, 15, base + l.sg_limit);
                    if (size > 1) {
                        body.bytes({0x41, 0x83, 0xf9, size - 1}); fail(2);
                        body.bytes({0x41, 0x83, 0xe9, size - 1});
                    }
                    body.rr(0x39, 9, 8); fail(7);
                    body.mem(0x03, 8, 15, base + l.sg_base); // 32-bit linear wrap after the segment base
                }
                ci_exits.push_back(std::move(slow));
            };
            const auto address = [&](bool write) {
                const bool moffs = op >= 0xa0 && op <= 0xa3;
                const u32 seg = c.seg_override >= 0 ? c.seg_override : moffs ? SEG_DS : c.ea.default_seg;
                if (!admission(seg, write)) return false;
                if (moffs) body.mov_imm(8, c.asize32 ? c.immediate0 : static_cast<u16>(c.immediate0));
                else body.effective_address(c.ea);
                segment_address(seg, write, memory_size, true); return true;
            };
            const auto checked = [&](bool write) {
                return nb->checked_memory || checked_write_cell(nb->checked_memory_cells, nb->ci_cell(n)) ||
                    (write && (nb->checked_write_all || checked_write_cell(nb->checked_write_cells, nb->ci_cell(n))));
            };
            const auto device_site = [&](u32 size) {
                const u32 bytes = std::max(size, memory_size);
                return st->para_device && !real_mode && (bytes == 1 || bytes == 2 || bytes == 4) &&
                       (nb->checked_memory || checked_write_cell(nb->checked_memory_cells, nb->ci_cell(n)));
            };
#if defined(PC_PARA_VIEWS)
            constexpr bool para_view = true;
#else
            constexpr bool para_view = false;
#endif
            const auto resolve = [&](bool write, u32 size = 4) {
                if (device_site(size)) {
                    if (!write || para_view) {
                        read_base_in_gpr = true;
                        body.bytes({0x4f, 0x8d, 0x04, 0x30}); // lea r8,[r8+r14]
                    } else {
                        body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xf9}); // movq r9,xmm15
                        body.bytes({0x4f, 0x8d, 0x04, 0x08});
                    }
                    body.byte(0xe9); const size_t patch = body.code.size(); body.imm32(0);
                    device_accesses.push_back({patch, body.code.size(), prefix, std::max(size, memory_size), write});
                    return;
                }
                if (!checked(write) || (!write && !real_mode)) {
                    if (X86::host_zero_base) return;
                    if (!write || para_view) {
                        read_base_in_gpr = true;
                        body.bytes({0x4f, 0x8d, 0x04, 0x30}); // lea r8,[r8+r14]
                    } else {
                        body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xf9}); // movq r9,xmm15
                        body.bytes({0x4f, 0x8d, 0x04, 0x08});
                    }
                    return;
                }
                std::vector<size_t> raw;
                const auto reject = [&](u32 cc) { raw.push_back(body.branch(cc)); };
                const bool save = (flags_live[n] & status_flags) != 0;
                if (save) body.byte(0x9c);
                const auto decoded_bytes_clean = [&](u32 bytes) {
                    body.mem(0x8b, 10, 15, l.code_spans, true);
                    body.bytes({0x4d, 0x85, 0xd2}); reject(4);
                    body.bytes({0x41, 0xc1, 0xe9, 6}); // shr r9d,6
                    body.bytes({0x4d, 0x0f, 0xa3, 0x0a}); // bt [r10],r9
                    const size_t last_hit = body.branch(2);
                    body.rr(0x89, 8, 9); body.bytes({0x41, 0xc1, 0xe9, 6});
                    body.bytes({0x4d, 0x0f, 0xa3, 0x0a});
                    const size_t first_hit = body.branch(2);
                    body.byte(0xe9); const size_t clean = body.code.size(); body.imm32(0);
                    body.bind(last_hit); body.bind(first_hit);
                    body.rr(0x89, 8, 9); body.bytes({0x41, 0x81, 0xe1}); body.imm32(0xfff);
                    body.bytes({0x41, 0x81, 0xf9}); body.imm32(0x1000u - bytes); reject(7);
                    body.mem(0x8b, 10, 15, l.code_byte_index, true);
                    body.bytes({0x4d, 0x85, 0xd2}); reject(4);
                    body.rr(0x89, 8, 9); body.bytes({0x41, 0xc1, 0xe9, 12});
                    body.bytes({0x47, 0x8b, 0x0c, 0x8a}); // mov r9d,[r10+r9*4]
                    body.bytes({0x45, 0x85, 0xc9}); reject(4);
                    body.mem(0x8b, 10, 15, l.code_byte_maps, true);
                    body.bytes({0x4f, 0x8b, 0x54, 0xca, 0xf8});
                    body.rr(0x89, 8, 9); body.bytes({0x41, 0x81, 0xe1}); body.imm32(0xfff);
                    for (u32 k = 0; k < bytes; ++k) {
                        body.bytes({0x4d, 0x0f, 0xa3, 0x0a}); reject(2);
                        if (k + 1 < bytes) body.mem(0x8d, 9, 9, 1);
                    }
                    body.bind(clean);
                };
                const auto unwatched = [&] {
                    body.mem(0x8b, 10, 15, l.htable_refs, true);
                    body.bytes({0x4d, 0x85, 0xd2}); const size_t no_tables = body.branch(4);
                    body.bytes({0x66, 0x43, 0x83, 0x3c, 0x4a, 0x00}); reject(5); // cmp word [r10+r9*2],0
                    body.bind(no_tables);
                    body.mem(0x8b, 10, 15, l.hfetch_a, true);
                    body.bytes({0x4d, 0x85, 0xd2}); const size_t no_fetch = body.branch(4);
                    body.bytes({0x43, 0x80, 0x3c, 0x0a, 0x00}); reject(5); // cmp byte [r10+r9],0
                    body.bind(no_fetch);
                };
                const u32 bytes = std::min(size, memory_size);
                if (real_mode) {
                    // conventional memory below A0000h: no A20 or adapter hole.
                    ci_exit outside{{}, nb->ci_cell(n), offset, prefix, {}};
                    outside.flags.flags_written = body.flags_written;
                    outside.flags.df_written = body.df_written;
                    outside.on_stack = save;
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xea}); // movq XMM13,r10
                    body.mem(0x8d, 9, 8, static_cast<i32>(bytes - 1));
                    body.bytes({0x41, 0x81, 0xf9}); body.imm32(0x9ffffu);
                    outside.patches.push_back(body.branch(7)); // cmp r9d; ja
                    body.mem(0x81, 7, 15, l.fast_ram_limit); body.imm32(0xa0000u);
                    outside.patches.push_back(body.branch(2));
                    if (write) {
                        body.rr(0x89, 8, 9); body.bytes({0x41, 0xc1, 0xe9, 12});
                        unwatched();
                        body.mem(0x8d, 9, 8, static_cast<i32>(bytes - 1));
                        decoded_bytes_clean(bytes);
                    }
                    body.mem(0x8b, 9, 15, l.fast_ram, true);
                    body.bytes({0x4d, 0x01, 0xc8}); // add r8,r9
                    if (!raw.empty()) {
                        body.byte(0xe9); const size_t done = body.code.size(); body.imm32(0);
                        for (const auto patch : raw) body.bind(patch);
                        body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xf9}); // movq r9,XMM15
                        body.bytes({0x4f, 0x8d, 0x04, 0x08}); // lea r8,[r8+r9]
                        body.bind(done);
                    }
                    body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xea});
                    if (st->real_ts) x64::ts_border_leave(body, l.guest_ts);
                    if (save) body.byte(0x9d);
                    ci_exits.push_back(std::move(outside));
                    return;
                }
                body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe2}); // movq XMM12,r10
                body.rr(0x89, 8, 9); body.bytes({0x41, 0x81, 0xe1}); body.imm32(0xfff);
                body.bytes({0x41, 0x81, 0xf9}); body.imm32(0x1000u - bytes); reject(7);
                body.rr(0x89, 8, 9); body.bytes({0x41, 0xc1, 0xe9, 12});
                body.mem(0x8b, 10, 15, l.hflags, true);
                body.bytes({0x4d, 0x85, 0xd2}); reject(4);
                body.bytes({0x43, 0x80, 0x3c, 0x0a, 0x00}); reject(4);
                body.mem(0x8b, 10, 15, l.hperm, true);
                body.bytes({0x47, 0x0f, 0xb6, 0x14, 0x0a}); // movzx r10d,byte [r10+r9]
                if (((nb->key.mode >> 3) & 3) == 3) {
                    body.bytes({0x41, 0x83, 0xe2, 7, 0x41, 0x83, 0xfa, 7}); reject(5);
                } else {
                    body.bytes({0x41, 0xf6, 0xc2, 4}); reject(4);
                    body.bytes({0x41, 0xf6, 0xc2, 2}); const size_t writable = body.branch(5);
                    body.bytes({0x41, 0xf7, 0x87}); body.imm32(l.cr0); body.imm32(0x10000);
                    reject(5); // CR0.WP: read-only
                    body.bind(writable);
                }
                body.mem(0x8b, 10, 15, l.hphys, true);
                body.bytes({0x47, 0x8b, 0x0c, 0x8a}); // mov r9d,[r10+r9*4]
                body.bytes({0x45, 0x85, 0xc9}); reject(4);
                body.bytes({0x41, 0xff, 0xc9});
                body.mem(0x8b, 10, 15, l.code_state, true);
                body.bytes({0x4d, 0x85, 0xd2}); reject(4);
                body.bytes({0x43, 0x80, 0x3c, 0x0a, 0x01}); reject(5); // cmp byte [r10+r9],1
                unwatched();
                body.bytes({0x41, 0xc1, 0xe1, 12}); // shl r9d,12
                body.mem(0x8d, 10, 9, 0x1000);
                body.mem(0x3b, 10, 15, l.fast_ram_limit); reject(7);
                body.mem(0x8d, 10, 9, -0xa0000); // not the adapter hole
                body.bytes({0x41, 0x81, 0xfa}); body.imm32(0x60000); reject(2);
                body.rr(0x89, 8, 10); body.bytes({0x41, 0x81, 0xe2}); body.imm32(0xfff);
                body.rr(0x01, 10, 9);
                body.rr(0x89, 9, 8);
                body.mem(0x8d, 9, 8, static_cast<i32>(bytes - 1));
                decoded_bytes_clean(bytes);
                body.mem(0x8b, 9, 15, l.fast_ram, true);
                body.bytes({0x4d, 0x01, 0xc8}); // add r8,r9
                body.byte(0xe9); const size_t done = body.code.size(); body.imm32(0);
                for (const auto patch : raw) body.bind(patch);
                body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xe8}); // movq r8,XMM13
                body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xf9}); // movq r9,XMM15
                body.bytes({0x4f, 0x8d, 0x04, 0x08}); // lea r8,[r8+r9]
                body.bind(done);
                body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xe2});
                if (st->real_ts) x64::ts_border_leave(body, l.guest_ts);
                if (save) body.byte(0x9d);
            };
            const auto record_fault = [&](bool write, u8 kind = FSK_RAW_ACCESS) {
                fault_site site{offset, prefix, C::decoded_prefix_cycles(c),
                                nb->ci_cell(n), 0, static_cast<u8>(c.asize32), kind};
                site.x64_native_flags = true;
                markers.push_back({body.code.size(), static_cast<u32>(sites.size()), 8, 0});
                sites.push_back(site);
            };
            const auto fault = [&](bool write, u32 size = 4, u8 kind = FSK_RAW_ACCESS) {
                if (checked(write) && !device_site(size)) {
                    if (st->real_ts) x64::ts_border_enter_neutral(body, l.guest_ts);
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe8}); // movq XMM13,r8
                }
                resolve(write, size); record_fault(write, kind);
            };
            const auto stack_at = [&](bool write, u32 size, i32 displacement) {
                if (!admission(SEG_SS, write)) return false;
                const bool raw_flat = !checked(write) && segment_kind(SEG_SS, write) == 0;
                if (raw_flat && raw_stack_cached && raw_stack_write == write) {
                    const i32 delta = displacement - raw_stack_offset;
                    if (delta) body.mem(0x8d, 8, 8, delta, true);
                    record_fault(write);
                } else {
                    body.mem(0x8d, 8, 12, displacement);
                    if (ss16) body.bytes({0x45, 0x0f, 0xb7, 0xc0}); // movzx r8d,r8w: SP wraps at 64K
                    segment_address(SEG_SS, write, size); fault(write, size);
                }
                raw_stack_cached = raw_flat; raw_stack_write = write; raw_stack_offset = displacement;
                return true;
            };
            const auto stack = [&](bool write, u32 size = 4) {
                return stack_at(write, size, write ? -static_cast<i32>(size) : 0);
            };
            const auto commit_sp = [&](i32 delta) {
                if (ss16) body.byte(0x66); // LEA SP: a 16-bit stack keeps ESP's upper half
                body.mem(0x8d, 12, 12, delta);
                if (raw_stack_cached) raw_stack_offset -= delta;
            };
            const auto narrow_service = [&](const void *fn, auto &&args) {
                body.bytes({0x9c, 0xfc}); // pushfq; cld for C
                if (st->real_ts) x64::ts_border_enter(body, l.guest_ts);
                body.bytes({0x50, 0x51, 0x52, 0x41, 0x52, 0x41, 0x53}); // push rax,rcx,rdx,r10,r11
                body.bytes({0x49, 0x89, 0xe2, 0x48, 0x83, 0xe4, 0xf0}); // mov r10,rsp; and rsp,-16
                body.bytes({0x48, 0x81, 0xec}); body.imm32(160);
                body.bytes({0x4c, 0x89, 0x94, 0x24}); body.imm32(136); // mov [rsp+136],r10
                for (u32 x = 0; x < 6; ++x) { body.bytes({0xf3, 0x0f, 0x7f, 0x84u | (x << 3), 0x24}); body.imm32(32 + x * 16); }
                body.bytes({0x0f, 0xae, 0x9c, 0x24}); body.imm32(128); // stmxcsr [rsp+128]
                body.bytes({0x41, 0x0f, 0xae, 0x97}); body.imm32(static_cast<u32>(l.c_mxcsr));
                body.mem(0x8d, 8, 11, offset); body.mem(0x89, 8, 15, l.eip);
                body.materialize_clock(l);
                body.mem(0x8b, 8, 15, l.cycles, true); body.mem(0x89, 8, 15, l.fault_cycle_base, true);
                body.mem(0x8d, 8, 8, prefix, true); body.mem(0x89, 8, 15, l.cycles, true);
                args();
                body.bytes({0x4c, 0x89, 0xf9}); // mov rcx,r15
                body.mov64(10, reinterpret_cast<u64>(fn));
                body.bytes({0x41, 0xff, 0xd2}); // call r10
                markers.push_back({body.code.size(), static_cast<u32>(sites.size()), 0, 0});
                sites.push_back({offset, prefix, C::decoded_prefix_cycles(c), nb->ci_cell(n),
                                 UINT16_MAX, static_cast<u8>(c.asize32), FSK_HELPER_RETURN});
                body.mem(0x8b, 8, 15, l.cycles, true);
                body.mem(0x8d, 8, 8, -static_cast<i64>(prefix), true); body.mem(0x89, 8, 15, l.cycles, true);
                body.mem(0x8b, 8, 15, l.ccmc, true); body.mem(0x8b, 13, 8, 0, true);
                body.mem(0x2b, 13, 15, l.ccdl, true);
                body.bytes({0x0f, 0xae, 0x94, 0x24}); body.imm32(128); // ldmxcsr [rsp+128]
                for (u32 x = 0; x < 6; ++x) { body.bytes({0xf3, 0x0f, 0x6f, 0x84u | (x << 3), 0x24}); body.imm32(32 + x * 16); }
                body.bytes({0x48, 0x8b, 0xa4, 0x24}); body.imm32(136); // mov rsp,[rsp+136]
                body.bytes({0x49, 0x89, 0xc1}); // mov r9,rax
                if (st->real_ts) x64::ts_border_leave(body, l.guest_ts);
                body.bytes({0x41, 0x5b, 0x41, 0x5a, 0x5a, 0x59, 0x58, 0x9d}); // pop r11,r10,rdx,rcx,rax; popfq
            };
            const auto narrow_end = [&] {
                state_exits.push_back({{set_test(body, l.vbe)}, next, prefix + c.modeled_cycles, 0});
            };
            // P6 MUL/IMUL write CF/OF only and keep the undefined SZAP.
            const bool keep_szap = !host_multiply_keeps_szap &&
                ((region && bb_last(n) ? status_flags : flags_live[n + 1]) & 0xd4) != 0;
            const auto szap_begin = [&] {if (keep_szap)body.byte(0x9c); }; // pushfq
            const auto szap_end = [&] {
                if (!keep_szap) return;
                body.bytes({0x9c, 0x41, 0x59}); // pushfq; pop r9
                body.bytes({0x41, 0x81, 0xe1}); body.imm32(0x801); // and r9d,CF|OF
                body.bytes({0x41, 0x5a}); // pop r10
                body.bytes({0x41, 0x81, 0xe2}); body.imm32(~0x801u); // and r10d,~(CF|OF)
                body.bytes({0x45, 0x09, 0xca, 0x41, 0x52, 0x9d}); // or r10d,r9d; push r10; popfq
            };
            const bool jcc = (op >= 0x70 && op <= 0x7f) ||
                (op == 0x0f && c.opcode2 >= 0x80 && c.opcode2 <= 0x8f);
            const bool counted = op >= 0xe0 && op <= 0xe3;
            const bool call = op == 0xe8 || (op == 0xff && sub == 2);
            const bool indirect = op == 0xff && (sub == 2 || sub == 4);
            const bool ret = op == 0xc3 || op == 0xc2;
            bool write = false;
            if (jcc || counted || op == 0xe9 || op == 0xeb || call || indirect || ret) {
                if ((region ? !bb_last(n) : n + 1 != nb->icount) || (!c.osize32 && !code16)) return false;
                if (region && counted) return false;
                const u32 width = c.osize32 ? 4 : 2;
                ip16 = !c.osize32;
                // A dynamic near target beyond a limited CS: the transfer raises #GP(0) before
                // anything is committed.
                const auto target_in_limit = [&] {
                    if (!limited_cs && !pinned_cs) return;
                    ci_exit slow{{}, nb->ci_cell(n), offset, prefix, {}};
                    slow.flags.flags_written = body.flags_written; slow.flags.df_written = body.df_written;
                    const bool save = (flags_live[n] & status_flags) != 0;
                    if (save && bmi2) {
                        // JRCXZ, and RCX goes back by XCHG. R8 and R9 are scratch; R11 keeps the
                        // block's entry for the slow exit.
                        slow.on_stack = false;
                        body.mem(0x8b, 9, 15, l.segd + SEG_CS * l.segd_stride + l.sg_limit); // mov r9d,limit
                        body.bytes({0x49, 0xf7, 0xd1}); // not r9
                        body.bytes({0x4f, 0x8d, 0x0c, 0x0a}); // lea r9,[r10+r9]
                        body.bytes({0x41, 0xb8, 63, 0, 0, 0}); // mov r8d,63
                        body.bytes({0xc4, 0x42, 0xbb, 0xf7, 0xc9}); // shrx r9,r9,r8
                        body.bytes({0x49, 0x87, 0xc9}); // xchg r9,rcx
                        body.bytes({0xe3, 0x05}); // jrcxz
                        body.bytes({0x49, 0x87, 0xc9, 0xeb, 0x08}); // xchg r9,rcx; jmp
                        body.bytes({0x49, 0x87, 0xc9, 0xe9}); // xchg r9,rcx; jmp
                        slow.patches.push_back(body.code.size()); body.imm32(0);
                        raw_stack_cached = false;
                        ci_exits.push_back(std::move(slow));
                        return;
                    }
                    slow.on_stack = save;
                    if (save) body.byte(0x9c);
                    body.mem(0x3b, 10, 15, l.segd + SEG_CS * l.segd_stride + l.sg_limit); // cmp r10d,limit
                    slow.patches.push_back(body.branch(7));
                    if (save) body.byte(0x9d);
                    ci_exits.push_back(std::move(slow));
                };
                const auto load_target = [&] {
                    if (width == 4) body.mem(0x8b, 10, 8, 0);
                    else { body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 8, 0); }
                };
                if (counted) {
                    counted_edge = op; counted_word = !c.asize32;
                    if (op != 0xe3) {
                        if (counted_word) body.byte(0x66);
                        body.mem(0x8d, 1, 1, -1); // LEA [E]CX,[RCX-1]
                    }
                    condition = op == 0xe0 ? 5 : op == 0xe1 ? 4 : -1;
                    relative = static_cast<i8>(c.immediate0);
                } else if (indirect) {
                    if (c.ea.is_reg) {
                        const u32 source = body.pin(c.modrm & 7);
                        if (width == 4) body.rr(0x89, source, 10);
                        else { body.byte(0x44 | (source >> 3)); body.bytes({0x0f, 0xb7, 0xd0 | (source & 7)}); } // movzx r10d,r16
                    } else {
                        if (!address(false)) return false; fault(false, width); load_target();
                    }
                    target_in_limit();
                    dynamic_target = true;
                } else if (ret) {
                    if (!stack(false, width)) return false;
                    load_target(); target_in_limit(); commit_sp(static_cast<i32>(width) + (op == 0xc2 ? static_cast<u16>(c.immediate0) : 0));
                    dynamic_target = true;
                } else {
                    condition = jcc ? ((op == 0x0f ? c.opcode2 : op) & 15) : -1;
                    relative = op == 0xeb || (op >= 0x70 && op <= 0x7f)
                        ? static_cast<i8>(c.immediate0)
                        : width == 4 ? static_cast<i32>(c.immediate0) : static_cast<i16>(c.immediate0);
                }
                if (call) {
                    if (!admission(SEG_SS, true)) return false;
                    body.mem(0x8d, 8, 12, -static_cast<i32>(width));
                    if (ss16) body.bytes({0x45, 0x0f, 0xb7, 0xc0}); // movzx r8d,r8w
                    segment_address(SEG_SS, true, width);
                    if (checked(true)) body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe8});
                    resolve(true, width); body.mem(0x8d, 9, 11, next); record_fault(true);
                    if (width == 2) body.byte(0x66);
                    body.mem(0x89, 9, 8, 0); commit_sp(-static_cast<i32>(width));
                }
            } else if (op == 0x0f && c.opcode2 == 0xff && service_boundary && n + 1 == nb->icount) {
#include "x64_device_call_bridge.inc"
            } else if (op == 0x0f && c.opcode2 == 0xff) {
#include "x64_scalar_call_bridge.inc"
            } else if (native_string) {
#include "x64_string_bridge.inc"
            } else if (C::traits::isa686 && (op == 0xc0 || op == 0xc1 || (op >= 0xd0 && op <= 0xd3))) {
                // Group 2 is identical at guest width in long mode. Byte registers retain legacy
                // AH/CH/DH/BH encodings without REX.
                if (!c.has_modrm) return false;
                if (!c.ea.is_reg) { if (!address(true)) return false; fault(true, memory_size); }
                if ((op & 1) && !c.osize32) body.byte(0x66);
                if (c.ea.is_reg) {
                    if (!(op & 1)) body.bytes({op, c.modrm});
                    else body.rr(op, sub, body.pin(c.modrm & 7));
                } else body.mem(op, sub, 8, 0);
                if (op == 0xc0 || op == 0xc1) body.byte(c.immediate0);
                body.flags_written = true;
            } else if ((op == 0xf6 || op == 0xf7) && sub >= 4) {
                if constexpr (!C::traits::isa686) return false;
                const bool divide = sub >= 6;
                if (divide && (!st->fault_site_meta || !native_recovery::divide_error_ready)) return false;
                const u8 kind = divide ? FSK_DIVIDE_ERROR : FSK_RAW_ACCESS;
                if (!c.ea.is_reg) {
                    if (!address(false)) return false;
                    if (!divide) szap_begin();
                    fault(false, memory_size, kind);
                }
                else if (divide) record_fault(false, kind);
                else szap_begin();
                if (op == 0xf6 && c.ea.is_reg) {
                    // The legacy byte bank includes AH/CH/DH/BH, not ESP.
                    body.bytes({op, c.modrm});
                } else {
                    const u32 src = c.ea.is_reg ? body.pin(c.modrm & 7) : 8;
                    if (op == 0xf7 && !c.osize32) body.byte(0x66);
                    if (src >= 8) body.byte(0x41);
                    body.byte(op);
                    if (c.ea.is_reg) body.byte(0xc0 | (sub << 3) | (src & 7));
                    else body.memory_operand(sub, src, 0);
                }
                if (!divide) szap_end();
                body.flags_written = true;
            } else if (C::traits::isa686 && op == 0x0f && c.has_modrm &&
                      (c.opcode2 == 0xa3 || c.opcode2 == 0xab || c.opcode2 == 0xb3 ||
                       c.opcode2 == 0xbb || (c.opcode2 == 0xba && sub >= 4))) {
                const bool immediate = c.opcode2 == 0xba;
                const bool modifies = immediate ? sub != 4 : c.opcode2 != 0xa3;
                u32 bitreg = immediate ? sub : body.pin(sub);
                const u32 operand = c.ea.is_reg ? body.pin(c.modrm & 7) : 8;
                if (!c.ea.is_reg) {
                    const u32 seg = c.seg_override >= 0 ? c.seg_override : c.ea.default_seg;
                    if (!admission(seg, modifies)) return false;
                    body.effective_address(c.ea);
                    if (!immediate) {
                        // Register memory indices are signed bit strings; BT-family must
                        // preserve ZF.
                        if (c.osize32) body.rr(0x89, bitreg, 9);
                        else { body.byte(0x44 | (bitreg >> 3)); body.bytes({0x0f, 0xbf, 0xc8 | (bitreg & 7)}); }
                        body.bytes({0x66, 0x45, 0x0f, 0x6e, 0xe1}); // movd xmm12,r9d
                        body.bytes({0x66, 0x41, 0x0f, 0x72, 0xe4, c.osize32 ? 5u : 4u}); // psrad
                        body.bytes({0x66, 0x41, 0x0f, 0x72, 0xf4, c.osize32 ? 2u : 1u}); // pslld
                        body.bytes({0x66, 0x45, 0x0f, 0x7e, 0xe1}); // movd r9d,xmm12
                        body.bytes({0x47, 0x8d, 0x04, 0x08}); // lea r8d,[r8+r9]
                        if (!c.asize32) body.bytes({0x45, 0x0f, 0xb7, 0xc0});
                    }
                    segment_address(seg, modifies, memory_size);
                    if (checked(modifies)) body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe8});
                    resolve(modifies, memory_size);
                    if (!immediate) {
                        body.byte(0x66); body.byte(0x44 | (bitreg >> 3));
                        body.bytes({0x0f, 0x6e, 0xe0 | (bitreg & 7)}); // movd xmm12
                        const u32 shift = c.osize32 ? 27 : 28;
                        body.bytes({0x66, 0x41, 0x0f, 0x72, 0xf4, shift});
                        body.bytes({0x66, 0x41, 0x0f, 0x72, 0xd4, shift});
                        body.bytes({0x66, 0x45, 0x0f, 0x7e, 0xe1});
                        bitreg = 9;
                    }
                    record_fault(modifies);
                }
                if (c.has_lock) body.byte(0xf0);
                if (!c.osize32) body.byte(0x66);
                const u32 rex = 0x40 | ((bitreg >> 3) << 2) | (operand >> 3);
                if (rex != 0x40) body.byte(rex);
                body.bytes({0x0f, c.opcode2});
                if (c.ea.is_reg) body.byte(0xc0 | ((bitreg & 7) << 3) | (operand & 7));
                else body.memory_operand(bitreg, operand, 0);
                if (immediate) body.byte(c.immediate0);
                body.flags_written = true;
            } else if (C::traits::isa686 && op == 0x0f && c.opcode2 == 0xc7 && sub == 1 &&
                      c.has_modrm && !c.ea.is_reg) {
                // CMPXCHG8B: long mode only needs a REX.B, never W.
                const u32 seg = c.seg_override >= 0 ? c.seg_override : c.ea.default_seg;
                if (!admission(seg, true)) return false;
                body.effective_address(c.ea); segment_address(seg, true, 8); fault(true, 8);
                if (c.has_lock) body.byte(0xf0);
                body.bytes({0x41, 0x0f, 0xc7, 0x08}); body.flags_written = true;
            } else if (C::traits::isa686 && op == 0x0f &&
                      (c.opcode2 == 0xbc || c.opcode2 == 0xbd || c.opcode2 == 0xb0 ||
                       c.opcode2 == 0xb1 || c.opcode2 == 0xc0 || c.opcode2 == 0xc1)) {
                if (!c.has_modrm) return false;
                const u32 so = c.opcode2;
                const bool scan = so == 0xbc || so == 0xbd, byte = so == 0xb0 || so == 0xc0;
                const bool high = byte && !c.ea.is_reg && sub >= 4;
                if (!c.ea.is_reg) { if (!address(!scan)) return false; }
                if (high) body.extract_high_byte(sub & 3);
                if (!c.ea.is_reg) fault(!scan, memory_size);
                if (c.has_lock) body.byte(0xf0);
                if (!byte && !c.osize32) body.byte(0x66);
                if (byte && c.ea.is_reg) body.bytes({0x0f, so, c.modrm});
                else {
                    const u32 reg = high ? 10 : byte ? sub : body.pin(sub);
                    const u32 rm = c.ea.is_reg ? body.pin(c.modrm & 7) : 8;
                    const u32 rex = 0x40 | ((reg >> 3) << 2) | (rm >> 3);
                    if (rex != 0x40) body.byte(rex);
                    body.bytes({0x0f, so});
                    if (c.ea.is_reg) body.byte(0xc0 | ((reg & 7) << 3) | (rm & 7));
                    else body.memory_operand(reg, rm, 0);
                }
                if (high && so == 0xc0) body.insert_high_byte(sub & 3);
                body.flags_written = true;
            } else if (C::traits::isa686 && op == 0x0f &&
                      (c.opcode2 == 0xa4 || c.opcode2 == 0xa5 || c.opcode2 == 0xac || c.opcode2 == 0xad)) {
                // Even a zero-count memory operation needs write intent.
                if (!c.has_modrm) return false;
                if (!c.ea.is_reg) { if (!address(true)) return false; fault(true, memory_size); }
                const u32 src = body.pin(sub), dst = c.ea.is_reg ? body.pin(c.modrm & 7) : 8;
                if (!c.osize32) body.byte(0x66);
                const u32 rex = 0x40 | ((src >> 3) << 2) | (dst >> 3);
                if (rex != 0x40) body.byte(rex);
                body.bytes({0x0f, c.opcode2});
                if (c.ea.is_reg) body.byte(0xc0 | ((src & 7) << 3) | (dst & 7));
                else body.memory_operand(src, dst, 0);
                if (!(c.opcode2 & 1)) body.byte(c.immediate0);
                body.flags_written = true;
            } else if (op == 0x69 || op == 0x6b || (op == 0x0f && c.opcode2 == 0xaf)) {
                // Only CF/OF are architecturally defined.
                if constexpr (!C::traits::isa686) return false;
                if (!c.ea.is_reg) { if (!address(false)) return false; szap_begin(); fault(false, memory_size); }
                else szap_begin();
                const u32 dst = body.pin(sub), src = c.ea.is_reg ? body.pin(c.modrm & 7) : 8;
                if (!c.osize32) body.byte(0x66);
                const u32 rex = 0x40 | ((dst >> 3) << 2) | (src >> 3);
                if (rex != 0x40) body.byte(rex);
                if (op == 0x0f) body.bytes({0x0f, 0xaf}); else body.byte(op);
                if (c.ea.is_reg) body.byte(0xc0 | ((dst & 7) << 3) | (src & 7));
                else body.memory_operand(dst, src, 0);
                if (op != 0x0f) for (u32 byte = 0; byte < (op == 0x6b ? 1u : c.osize32 ? 4u : 2u); ++byte)
                    body.byte(c.immediate0 >> (byte * 8));
                szap_end();
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
                static const bool planted = [] {
                    const char *v = test_env("PARA_LOCKSTEP_SELFTEST");
                    if (v && *v == '1') std::fprintf(stderr, "[x86-para] PARA_LOCKSTEP_SELFTEST: every 32-bit IMUL is wrong\n");
                    return v && *v == '1';
                }();
                if (planted && c.osize32) body.mem(0x8d, dst, dst, 1); // lea dst,[dst+1]
#endif
                body.flags_written = true;
            } else if (op == 0x0f && c.opcode2 == 0x31) {
                nb->para_reject_reason = 4;
                if (!(nb->snap_mask & C::NSM_RDTSC)) return false;
                required |= C::NSM_RDTSC;
                if (st->dynamic_timing) {
                    // MULX/RORX/NOT/LEA keep every flag.
                    if (!bmi2) return false;
                    body.bytes({0x0f, 0x31}); // rdtsc
                    body.bytes({0xc4, 0xe3, 0xfb, 0xf0, 0xd2, 32}); // rorx rdx,rdx,32
                    body.bytes({0x48, 0x8d, 0x04, 0x10}); // lea rax,[rax+rdx]
                    body.mem(0x8b, 8, 15, l.dynamic_tsc_counter_start, true);
                    body.bytes({0x49, 0xf7, 0xd0}); // not r8
                    body.bytes({0x4a, 0x8d, 0x44, 0x00, 0x01}); // lea rax,[rax+r8+1]
                    body.mem(0x8b, 2, 15, l.dynamic_tsc_per_tick, true);
                    body.bytes({0xc4, 0x62, 0xbb, 0xf6, 0xc8}); // mulx r9,r8,rax
                    body.bytes({0xc4, 0x43, 0xfb, 0xf0, 0xc0, 32}); // rorx r8,r8,32
                    body.bytes({0x45, 0x89, 0xc0}); // mov r8d,r8d
                    body.bytes({0xc4, 0x43, 0xfb, 0xf0, 0xc9, 32}); // rorx r9,r9,32
                    body.bytes({0x4f, 0x8d, 0x04, 0x08}); // lea r8,[r8+r9]
                    body.mem(0x8b, 0, 15, l.dynamic_tsc_base, true);
                    body.bytes({0x4a, 0x8d, 0x04, 0x00}); // lea rax,[rax+r8]
                    body.mem(0x8b, 8, 15, l.tsc_offset, true);
                    body.bytes({0x4a, 0x8d, 0x04, 0x00}); // lea rax,[rax+r8]
                    body.bytes({0xc4, 0xe3, 0xfb, 0xf0, 0xd0, 32}); // rorx rdx,rax,32
                    body.rr(0x89, 2, 2); // zero-extend EDX
                    body.rr(0x89, 0, 0); // zero-extend EAX
                    return true;
                }
                if (st->timestamp_rate_numerator) return false;
                const u32 divisor = st->timestamp_tick_divisor;
                if (divisor > 1 && !bmi2) return false;
                body.materialize_clock(l);
                body.mem(0x8b, 0, 15, l.cycles, true);
                if (prefix) body.mem(0x8d, 0, 0, prefix, true);
                if (divisor > 1) body.udiv_rax(divisor);
                body.mem(0x8b, 8, 15, l.tsc_offset, true);
                body.bytes({0x4a, 0x8d, 0x04, 0x00}); // lea rax,[rax+r8]
                if (bmi2) body.bytes({0xc4, 0xe3, 0xfb, 0xf0, 0xd0, 32, 0x89, 0xd2}); // rorx rdx,rax,32; mov edx,edx
                else {
                body.bytes({0x66, 0x4c, 0x0f, 0x6e, 0xe0}); // movq xmm12,rax
                body.bytes({0x66, 0x41, 0x0f, 0x73, 0xd4, 32}); // psrlq xmm12,32
                body.bytes({0x66, 0x4c, 0x0f, 0x7e, 0xe2}); // movq rdx,xmm12
                }
                body.rr(0x89, 0, 0); // zero-extend EAX
            } else if ((op >= 0x50 && op <= 0x57) || op == 0x68 || op == 0x6a || (op == 0xff && sub == 6)) {
                const u32 width = c.osize32 ? 4 : 2;
                u32 source = 10;
                if (op >= 0x50 && op <= 0x57) source = body.pin(op & 7);
                else if (op == 0x68 || op == 0x6a) body.mov_imm(10, op == 0x6a ? static_cast<i8>(c.immediate0) : c.immediate0);
                else if (c.ea.is_reg) source = body.pin(c.modrm & 7);
                else {
                    if (!address(false)) return false; fault(false, width);
                    if (width == 2) body.byte(0x66); body.mem(0x8b, 10, 8, 0);
                }
                if (!stack(true, width)) return false;
                if (width == 2) body.byte(0x66); body.mem(0x89, source, 8, 0); commit_sp(-static_cast<i32>(width));
            } else if ((op >= 0x58 && op <= 0x5f) || (op == 0x8f && sub == 0)) {
                const u32 width = c.osize32 ? 4 : 2;
                if (!stack(false, width)) return false;
                const u32 popped = op == 0x8f ? c.modrm & 7 : op & 7;
                if (width == 4 && (op != 0x8f || c.ea.is_reg) && body.pin(popped) != 12) {
                    body.mem(0x8b, body.pin(popped), 8, 0); commit_sp(width);
                } else {
                    if (width == 2) body.byte(0x66); body.mem(0x8b, 10, 8, 0);
                    if (op == 0x8f && !c.ea.is_reg) {
                        const u32 seg = c.seg_override >= 0 ? c.seg_override : c.ea.default_seg;
                        if (!admission(seg, true)) return false;
                        // POP [ESP+...] computes its destination after the stack increment.
                        auto ea = c.ea; if (ea.base == 4) ea.displacement = static_cast<i32>(static_cast<u32>(ea.displacement) + width);
                        raw_stack_cached = false;
                        body.effective_address(ea); segment_address(seg, true, width); fault(true, width);
                        if (width == 2) body.byte(0x66); body.mem(0x89, 10, 8, 0); commit_sp(width);
                    } else {
                        const u32 destination = body.pin(popped);
                        commit_sp(width); if (width == 2) body.byte(0x66);
                        body.rr(0x89, 10, destination); // POP [E]SP overwrites the increment at operand width
                        if (destination == 12) raw_stack_cached = false;
                    }
                }
            } else if (op == 0xc9) {
                const u32 width = c.osize32 ? 4 : 2;
                if (ss16) return false;
                if (!admission(SEG_SS, false)) return false;
                body.rr(0x89, 5, 8); segment_address(SEG_SS, false, width); fault(false, width);
                if (width == 2) body.byte(0x66); body.mem(0x8b, 10, 8, 0);
                body.mem(0x8d, 12, 5, width);
                if (width == 2) body.byte(0x66); body.rr(0x89, 10, 5);
            } else if (op == 0x60 || op == 0x61) {
                const u32 width = c.osize32 ? 4 : 2;
                const bool pushing = op == 0x60;
                if (!admission(SEG_SS, pushing)) return false;
                for (u32 slot = 0; slot < 8; ++slot) {
                    const i32 displacement = static_cast<i32>(slot * width) - static_cast<i32>(pushing ? 8 * width : 0);
                    if (!stack_at(pushing, width, displacement)) return false;
                    if (width == 2) body.byte(0x66);
                    if (pushing) body.mem(0x89, body.pin(7 - slot), 8, 0);
                    else {
                        // POPA reads and discards the saved ESP slot without changing ESP.
                        body.mem(0x8b, slot == 3 ? 10 : body.pin(7 - slot), 8, 0);
                    }
                }
                // PUSHA stores the original ESP value.
                commit_sp(pushing ? -static_cast<i32>(8 * width) : 8 * width);
            } else if (op == 0x8d && c.has_modrm && !c.ea.is_reg) {
                body.effective_address(c.ea); if (!c.osize32) body.byte(0x66); body.rr(0x89, 8, body.pin(sub));
            } else if (fp_errors && host_x87_candidate && host_x87_state_cell(c)) {
#include "x64_fp_state_bridge.inc"
            } else if (op == 0x9b && host_x87_candidate) {
                // FWAIT: a pending unmasked exception raises #MF here.
                has_host_x87 = true; required |= host_x87_mask;
                if (fp_errors) record_fault(false, FSK_FP_EXCEPTION);
                body.byte(0x9b);
            } else if (host_x87_candidate && (host_x87_register_cell(c) || host_x87_memory_width(c))) {
                has_host_x87 = true; required |= host_x87_mask;
                const u32 width = host_x87_memory_width(c);
                const bool load_cw = width && op == 0xd9 && sub == 5;
                if (width) {
                    const bool store = ((op & 1) && (sub == 2 || sub == 3 || sub == 7)) || (op == 0xdf && sub == 6);
                    const u32 seg = c.seg_override >= 0 ? c.seg_override : c.ea.default_seg;
                    if (!admission(seg, store)) return false;
                    body.effective_address(c.ea);
                    segment_address(seg, store, width, true);
                    if (checked(store)) body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe8});
                    resolve(store, width);
                    record_fault(store);
                    sites.back().decoded_cycles += 10;
                    sites.back().x87_data_seg = static_cast<i8>(seg);
                    if (load_cw && !fp_errors) {
                        body.bytes({0x45, 0x0f, 0xb7, 0x08}); // movzx r9d,word [r8]
                        body.bytes({0x66, 0x4c, 0x0f, 0x6e, 0xe9}); // RCX -> XMM13
                        body.bytes({0x66, 0x45, 0x0f, 0x6e, 0xe1});
                        body.bytes({0x66, 0x41, 0x0f, 0x73, 0xf4, 58, 0x66, 0x41, 0x0f, 0x73, 0xd4, 58});
                        body.bytes({0x66, 0x4c, 0x0f, 0x7e, 0xe1}); // low six mask bits -> RCX
                        body.mem(0x8d, 1, 1, -63, true);
                        body.bytes({0xe3, 11}); // all masked
                        body.bytes({0x66, 0x4c, 0x0f, 0x7e, 0xe9, 0x9c, 0xe9});
                        ci_exit slow{{body.code.size()}, nb->ci_cell(n), offset, prefix, {}};
                        slow.flags.flags_written = body.flags_written; slow.flags.df_written = body.df_written;
                        body.imm32(0); ci_exits.push_back(std::move(slow));
                        body.bytes({0x66, 0x4c, 0x0f, 0x7e, 0xe9}); // FLDCW has no register form.
                        body.bytes({0x41, 0x51, 0xd9, 0x2c, 0x24, 0x41, 0x59});
                    } else body.mem(op, sub, 8, 0);
                } else {
                    if (fp_errors) record_fault(false, FSK_FP_EXCEPTION);
                    body.bytes({op, c.modrm});
                }
                const bool fcomi = (op == 0xdb || op == 0xdf) && c.modrm >= 0xe8 && c.modrm <= 0xf7;
                if (fcomi) { body.flags_written = true; }
            } else if (op == 0x0f && C::traits::isa_sse && katmai_xmm_0f(c.opcode2)) {
#include "x64_sse_bridge.inc"
            } else if (op == 0x0f && st->x64_host_x87 &&
                      (original_mmx_0f(c.opcode2) || (C::traits::isa_sse && katmai_mmx_0f(c.opcode2)))) {
#include "x64_native_mmx_bridge.inc"
            } else if ((op == 0x0f && original_mmx_0f(c.opcode2)) || (op >= 0xd8 && op <= 0xdf)) {
                nb->para_reject_reason = 5;
                return false;
            } else if (real_mode && !c.osize32 && n + 1 == nb->icount &&
                      (op == 0xcd || op == 0xcc || op == 0xcf || op == 0xcb || op == 0xca ||
                       op == 0xea || op == 0x9a ||
                       (op == 0xff && (sub == 3 || sub == 5) && !c.ea.is_reg))) {
                // Real-mode INT n / INT3 / IRET / RETF / far JMP / far CALL with a 16-bit operand.
                // A real-mode CS load changes only the selector and base.
                nb->para_reject_reason = 4;
                const u64 cs_class = (C::NSM_SEG0 | C::NSM_SEGW0) << SEG_CS;
                if ((nb->snap_mask & cs_class) != cs_class || !(nb->snap_mask & C::NSM_HOST_MMU) ||
                   !(nb->snap_mask & C::NSM_AC_OFF)) return false;
                required |= cs_class | C::NSM_HOST_MMU | C::NSM_AC_OFF;
                const auto push16 = [&](i32 displacement) -> bool {
                    if (!stack_at(true, 2, displacement)) return false;
                    body.byte(0x66); body.mem(0x89, 10, 8, 0); return true;
                };
                const auto pop16 = [&](i32 displacement) -> bool {
                    if (!stack_at(false, 2, displacement)) return false;
                    body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 8, 0); return true;
                };
                const auto push_cs = [&](i32 displacement) -> bool {
                    body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 15, l.segsel[SEG_CS]);
                    return push16(displacement);
                };
                const auto push_return = [&](i32 displacement) -> bool {
                    body.mem(0x8d, 10, 11, next);
                    return push16(displacement);
                };
                const auto load_cs = [&] {
                    body.byte(0x66); body.mem(0x89, 9, 15, l.segsel[SEG_CS]);
                    body.rr(0x89, 9, 8); // mov r8d,r9d
                    body.bytes({0x46, 0x8d, 0x0c, 0xcd, 0, 0, 0, 0, 0x47, 0x8d, 0x0c, 0x09}); // r9d = sel*16
                    body.mem(0x89, 9, 15, l.segd + SEG_CS * l.segd_stride + l.sg_base);
                    body.mem(0xc6, 0, 15, l.segd + SEG_CS * l.segd_stride + l.sg_pl); body.byte(0); // real mode: CPL 0
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe9, 0x66, 0x41, 0x0f, 0x73, 0xf5, 32, 0x66, 0x4d, 0x0f, 0x7e, 0xe9});
                    body.bytes({0x4f, 0x8d, 0x04, 0x08}); // lea r8,[r8+r9]
                    body.mem(0x8d, 8, 8, static_cast<i64>(nb->key.mode) << 16, true);
                    body.mem(0x89, 8, 15, l.link_mode_key, true);
                };
                const auto selector_from_r10_high = [&] {
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xea, 0x66, 0x41, 0x0f, 0x73, 0xd5, 16, 0x66, 0x4d, 0x0f, 0x7e, 0xe9});
                };
                const auto flags_image16 = [&] {
                    body.bytes({0x9c, 0x4c, 0x8b, 0x14, 0x24});
                    body.bytes({0x41, 0x81, 0xe2}); body.imm32(0x0cd5u);
                    body.bytes({0x41, 0x81, 0xca}); body.imm32(C::traits::ffixed16);
                    const auto control = [&](i64 home, u32 bit, u32 field) {
                        body.byte(0x45); body.bytes({0x0f, 0xb6}); body.memory_operand(9, 15, home);
                        if (field != 1) { body.bytes({0x41, 0x83, 0xe1}); body.byte(field); }
                        body.bytes({0x41, 0xc1, 0xe1}); body.byte(bit);
                        body.bytes({0x45, 0x09, 0xca});
                    };
                    control(l.f_tf, 8, 1); control(l.f_if, 9, 1); control(l.f_iopl, 12, 3); control(l.f_nt, 14, 1);
                    body.byte(0x9d);
                };
                if (op == 0xcd || op == 0xcc) {
                    const u32 vector = op == 0xcc ? 3u : (c.immediate0 & 0xffu);
                    body.mem(0x8b, 8, 15, l.idtr_base); body.mem(0x8d, 8, 8, vector * 4);
                    fault(false, 4); body.mem(0x8b, 10, 8, 0);
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe2}); // movq xmm12,r10
                    flags_image16();
                    if (!push16(-2) || !push_cs(-4) || !push_return(-6)) return false;
                    commit_sp(-6);
                    body.store8(l.f_if, 0); body.store8(l.f_tf, 0);
                    body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xe2}); // movq r10,xmm12
                    selector_from_r10_high(); load_cs();
                    body.bytes({0x45, 0x0f, 0xb7, 0xd2}); // movzx r10d,r10w
                } else if (op == 0xcf) {
                    if (!pop16(2)) return false;
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xda}); // movq xmm11,r10
                    if (!pop16(4)) return false;
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe2}); // movq xmm12,r10
                    if (!pop16(0)) return false;
                    commit_sp(6);
                    body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xd9}); // movq r9,xmm11
                    load_cs();
                    // IRET16 writes the low word only, so AC/ID stay.
                    body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xe0}); // movq r8,xmm12
                    const auto control = [&](i64 home, u32 bit, u32 field) {
                        body.rr(0x89, 8, 9);
                        body.bytes({0x41, 0xc1, 0xe9}); body.byte(bit);
                        body.bytes({0x41, 0x83, 0xe1}); body.byte(field);
                        body.mem(0x88, 9, 15, home);
                    };
                    control(l.f_tf, 8, 1); control(l.f_if, 9, 1); control(l.f_iopl, 12, 3); control(l.f_nt, 14, 1);
                    body.rr(0x89, 8, 9);
                    body.bytes({0x41, 0x81, 0xe1}); body.imm32(0x0cd5u);
                    body.bytes({0x41, 0x81, 0xc9}); body.imm32(0x0202u);
                    body.bytes({0x41, 0x51, 0x9d}); // push r9; popfq
                    body.flags_written = body.df_written = true;
                    const u32 charge = prefix + c.modeled_cycles;
                    state_exits.push_back({{set_test(body, l.f_tf)}, 0, charge, 0, true});
                    state_exits.push_back({popf_irq_test(body), 0, charge, 1, true});
                } else if (op == 0xcb || op == 0xca) {
                    if (!pop16(2)) return false;
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xda}); // movq xmm11,r10
                    if (!pop16(0)) return false;
                    commit_sp(4 + (op == 0xca ? static_cast<i32>(static_cast<u16>(c.immediate0)) : 0));
                    body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xd9}); // movq r9,xmm11
                    load_cs();
                } else if (op == 0xff) {
                    // Indirect far CALL/JMP: offset, then selector at offset + 2 (wrapping as the
                    // address size does); both reads precede the pushes.
                    const u32 mseg = c.seg_override >= 0 ? c.seg_override : c.ea.default_seg;
                    if (!admission(mseg, false)) return false;
                    body.effective_address(c.ea); segment_address(mseg, false, 2); fault(false, 2);
                    body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 8, 0);
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xda}); // movq xmm11,r10
                    body.effective_address(c.ea); body.mem(0x8d, 8, 8, 2);
                    if (!c.asize32) body.bytes({0x45, 0x0f, 0xb7, 0xc0}); // movzx r8d,r8w
                    segment_address(mseg, false, 2); fault(false, 2);
                    body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 8, 0);
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe2}); // movq xmm12,r10
                    if (sub == 3 && (!push_cs(-2) || !push_return(-4))) return false;
                    if (sub == 3) commit_sp(-4);
                    body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xe1}); // movq r9,xmm12
                    load_cs();
                    body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xda}); // movq r10,xmm11
                } else {
                    if (op == 0x9a && (!push_cs(-2) || !push_return(-4))) return false;
                    if (op == 0x9a) commit_sp(-4);
                    body.mov_imm(9, static_cast<u16>(c.ea.displacement));
                    load_cs();
                    body.mov_imm(10, static_cast<u16>(c.immediate0));
                }
                dynamic_target = true; sync_terminal = true;
            } else if (real_mode &&
                      ((op == 0x8e && c.has_modrm && sub < 6 && sub != SEG_CS) ||
                       op == 0x07 || op == 0x17 || op == 0x1f ||
                       ((op == 0xc4 || op == 0xc5) && !c.ea.is_reg) ||
                       (op == 0x0f && (c.opcode2 == 0xa1 || c.opcode2 == 0xa9)) ||
                       (op == 0x0f && (c.opcode2 == 0xb2 || c.opcode2 == 0xb4 || c.opcode2 == 0xb5) &&
                        !c.ea.is_reg))) {
                // Real-mode segment loads, MOV Sreg, POP Sreg, LDS/LES/LSS/LFS/LGS: selector,
                // base = selector * 16, CPL 0.
                nb->para_reject_reason = 4;
                const u32 seg = op == 0x8e ? sub : op == 0x07 || op == 0xc4 ? SEG_ES : op == 0x17                                            ? SEG_SS :
                    op == 0x1f || op == 0xc5                              ? SEG_DS : c.opcode2 == 0xa1 || c.opcode2 == 0xb4                ? SEG_FS :
                    c.opcode2 == 0xa9 || c.opcode2 == 0xb5                ? SEG_GS : SEG_SS;
                const u64 seg_class = (C::NSM_SEG0 | C::NSM_SEGW0) << seg;
                if ((nb->snap_mask & seg_class) != seg_class) return false;
                required |= seg_class;
                const bool pointer = op == 0xc4 || op == 0xc5 || (op == 0x0f && c.opcode2 >= 0xb2);
                const u32 width = c.osize32 ? 4 : 2;
                if (op == 0x8e) {
                    if (c.ea.is_reg) { // movzx r10d,r/m16
                        const u32 rm = body.pin(c.modrm & 7);
                        body.byte(0x44 | (rm >= 8 ? 1 : 0)); body.bytes({0x0f, 0xb7}); body.byte(0xd0 | (rm & 7));
                    } else {
                        if (!address(false)) return false; fault(false, 2);
                        body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 8, 0);
                    }
                } else if (!pointer) { // POP Sreg: a word is read; the stack moves by the operand
                    if (!stack(false, width)) return false;
                    body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 8, 0);
                    commit_sp(static_cast<i32>(width));
                } else {
                    // The offset, then the selector at offset + width (wrapping as the
                    // address size does); both reads precede any register write.
                    const u32 mseg = c.seg_override >= 0 ? c.seg_override : c.ea.default_seg;
                    if (!admission(mseg, false)) return false;
                    body.effective_address(c.ea); segment_address(mseg, false, width); fault(false, width);
                    if (width == 4) body.mem(0x8b, 10, 8, 0);
                    else { body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 8, 0); }
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xda}); // movq xmm11,r10
                    body.effective_address(c.ea); body.mem(0x8d, 8, 8, width);
                    if (!c.asize32) body.bytes({0x45, 0x0f, 0xb7, 0xc0}); // movzx r8d,r8w
                    segment_address(mseg, false, 2); fault(false, 2);
                    body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 8, 0);
                }
                const i64 sd = l.segd + seg * l.segd_stride;
                body.byte(0x66); body.mem(0x89, 10, 15, l.segsel[seg]);
                body.bytes({0x46, 0x8d, 0x0c, 0xd5, 0, 0, 0, 0, 0x47, 0x8d, 0x0c, 0x09}); // r9d = sel*16
                body.mem(0x89, 9, 15, sd + l.sg_base);
                body.mem(0xc6, 0, 15, sd + l.sg_pl); body.byte(0);
                if (seg == SEG_SS) {
                    body.mem(0xc7, 0, 15, l.stack_cache_page); body.imm32(0xffffffffu);
                    raw_stack_cached = false;
                    if (op != 0x0f) body.store8(l.interrupt_inhibit, 1); // MOV/POP SS: LSS opens no shadow
                }
                body.mem(0x8b, 9, 15, sd + l.sg_limit); body.bytes({0x41, 0xf7, 0xd1}); // not r9d
                body.bytes({0x49, 0x89, 0xc8, 0x44, 0x89, 0xc9, 0xe3, 5, 0x4c, 0x89, 0xc1, 0xeb}); // mov r8,rcx; mov ecx,r9d; jrcxz
                const size_t fast = body.code.size(); body.byte(0);
                body.bytes({0x4c, 0x89, 0xc1, 0x9c}); // restore rcx; pushfq
                body.bytes({0x45, 0x85, 0xd2, 0x41, 0x0f, 0x94, 0xc1}); // test r10d,r10d; sete r9b
                body.mem(0x88, 9, 15, sd + l.sg_flat); body.mem(0x88, 9, 15, sd + l.sg_flatw);
                body.byte(0x9d);
                if (pointer) {
                    body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xd9}); // movq r9,xmm11
                    if (width == 2) body.byte(0x66); body.rr(0x89, 9, body.pin(sub));
                }
                body.byte(0xe9); const size_t unreal = body.code.size(); body.imm32(0);
                body.code[fast] = static_cast<u8>(body.code.size() - fast - 1);
                if (pointer) {
                    body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xd9}); // movq r9,xmm11
                    if (width == 2) body.byte(0x66); body.rr(0x89, 9, body.pin(sub));
                    if (sub == 4) raw_stack_cached = false;
                }
                state_exits.push_back({{unreal}, next, prefix + c.modeled_cycles, 2});
            } else if (op == 0x06 || op == 0x0e || op == 0x16 || op == 0x1e ||
                      (op == 0x0f && (c.opcode2 == 0xa0 || c.opcode2 == 0xa8))) {
                // PUSH Sreg: the selector, zero-extended to the operand size.
                const u32 seg = op == 0x0f ? (c.opcode2 == 0xa0 ? SEG_FS : SEG_GS) : (op >> 3) & 3u;
                const u32 width = c.osize32 ? 4 : 2;
                body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 15, l.segsel[seg]);
                if (!stack(true, width)) return false;
                if (width == 2) body.byte(0x66); body.mem(0x89, 10, 8, 0); commit_sp(-static_cast<i32>(width));
            } else if (op == 0x8c && c.has_modrm && sub < 6) {
                // MOV r/m,Sreg: a register destination is zero-extended at o32; memory is 16-bit.
                body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 15, l.segsel[sub]);
                if (c.ea.is_reg) {
                    if (!c.osize32) body.byte(0x66);
                    body.rr(0x89, 10, body.pin(c.modrm & 7));
                } else {
                    if (!address(true)) return false; fault(true, 2);
                    body.byte(0x66); body.mem(0x89, 10, 8, 0);
                }
            } else if (op == 0xfa || op == 0xfb) {
                // CLI/STI: real mode and CPL0 are always permitted. STI opens a
                // one-instruction shadow.
                if (!real_mode && (((nb->key.mode >> 3) & 3u) || (nb->key.mode & 4u))) {
                    nb->para_reject_reason = 4;
                    if (!(nb->snap_mask & C::NSM_IOPL_OK)) return false;
                    required |= C::NSM_IOPL_OK;
                }
                body.store8(l.f_if, op == 0xfb ? 1 : 0);
                if (op == 0xfb) body.store8(l.interrupt_inhibit, 1);
            } else if (op == 0x9c && !(nb->key.mode & 4u)) {
                const u32 width = c.osize32 ? 4 : 2;
                const u32 visible = c.osize32 ? C::traits::eflags_mask32 : C::traits::fmask16;
                const u32 fixed = c.osize32 ? 0x0002u : C::traits::ffixed16;
                body.bytes({0x9c, 0x4c, 0x8b, 0x14, 0x24}); // pushfq; mov r10,[rsp]
                body.bytes({0x41, 0x81, 0xe2}); body.imm32(0x0cd5u & visible); // and r10d,status|DF
                body.bytes({0x41, 0x81, 0xca}); body.imm32(fixed); // or r10d,fixed
                const auto control = [&](i64 home, u32 bit, u32 field) {
                    if (!(visible & (field << bit))) return;
                    body.byte(0x45); body.bytes({0x0f, 0xb6}); body.memory_operand(9, 15, home); // movzx r9d,byte
                    if (field != 1) { body.bytes({0x41, 0x83, 0xe1}); body.byte(field); }
                    if (bit) { body.bytes({0x41, 0xc1, 0xe1}); body.byte(bit); } // shl r9d,bit
                    body.bytes({0x45, 0x09, 0xca}); // or r10d,r9d
                };
                control(l.f_tf, 8, 1); control(l.f_if, 9, 1); control(l.f_iopl, 12, 3);
                control(l.f_nt, 14, 1); control(l.f_ac, 18, 1); control(l.f_id, 21, 1);
                body.byte(0x9d); // popfq
                if (!stack(true, width)) return false;
                if (width == 2) body.byte(0x66); body.mem(0x89, 10, 8, 0); commit_sp(-static_cast<i32>(width));
            } else if (op == 0x9d && n + 1 == nb->icount && !(nb->key.mode & 4u)) {
                // A 16-bit POPF writes the low word only; IOPL only at CPL0; IF only at
                // CPL <= IOPL, else it is kept; a POPF at CPL>0 cannot change IOPL.
                const u32 cpl = real_mode ? 0u : (nb->key.mode >> 3) & 3u;
                const u32 width = c.osize32 ? 4 : 2;
                if (!stack(false, width)) return false;
                if (width == 4) body.mem(0x8b, 10, 8, 0);
                else { body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(10, 8, 0); }
                commit_sp(static_cast<i32>(width));
                raw_stack_cached = false;
                const u32 writable = C::traits::eflags_mask32 & (width == 4 ? ~0u : 0xffffu) & (cpl ? ~0x3000u : ~0u);
                const auto control = [&](i64 home, u32 bit, u32 field) {
                    if (!(writable & (field << bit))) return;
                    body.rr(0x89, 10, 9); // mov r9d,r10d
                    if (bit) { body.bytes({0x41, 0xc1, 0xe9}); body.byte(bit); } // shr r9d,bit
                    body.bytes({0x41, 0x83, 0xe1}); body.byte(field); // and r9d,field
                    body.mem(0x88, 9, 15, home); // mov [home],r9b
                };
                control(l.f_tf, 8, 1);
                if (cpl && (writable & 0x200u)) {
                    body.byte(0x45); body.bytes({0x0f, 0xb6}); body.memory_operand(9, 15, l.f_iopl); // movzx r9d,IOPL
                    body.bytes({0x41, 0x83, 0xf9}); body.byte(cpl); // cmp r9d,CPL
                    const size_t kept = body.branch(2); // jb: IF is not writable
                    control(l.f_if, 9, 1);
                    body.bind(kept);
                } else control(l.f_if, 9, 1);
                control(l.f_iopl, 12, 3); control(l.f_nt, 14, 1);
                const bool ac_exit = cpl == 3 && (writable & (1u << 18));
                if (ac_exit) {
                    // CR0.AM (bit 18)
                    body.rr(0x89, 10, 8); // mov r8d,r10d
                    body.bytes({0x41, 0xc1, 0xe8, 18}); // shr r8d,18
                    body.byte(0x45); body.bytes({0x0f, 0xb6}); body.memory_operand(9, 15, l.f_ac); // movzx r9d,AC
                    body.rr(0x31, 9, 8); // xor r8d,r9d
                    body.byte(0x45); body.bytes({0x0f, 0xb6}); body.memory_operand(9, 15, l.cr0 + 2); // movzx r9d,CR0[23:16]
                    body.bytes({0x41, 0xc1, 0xe9, 2}); // shr r9d,2
                    body.rr(0x21, 9, 8); // and r8d,r9d
                    body.bytes({0x41, 0x83, 0xe0, 1}); // and r8d,1
                }
                control(l.f_ac, 18, 1); control(l.f_id, 21, 1);
                body.rr(0x89, 10, 9);
                body.bytes({0x41, 0x81, 0xe1}); body.imm32(0x0cd5u); // and r9d,status|DF
                body.bytes({0x41, 0x81, 0xc9}); body.imm32(0x0202u); // or r9d,bit 1|IF
                body.bytes({0x41, 0x51, 0x9d}); // push r9; popfq
                body.flags_written = body.df_written = true;
                const u32 charge = prefix + c.modeled_cycles;
                state_exits.push_back({{set_test(body, l.f_tf)}, next, charge, 0});
                if (ac_exit) {
                    body.bytes({0x49, 0x89, 0xc9, 0x44, 0x89, 0xc1}); // mov r9,rcx; mov ecx,r8d
                    body.bytes({0xe3, 8, 0x4c, 0x89, 0xc9, 0xe9}); // jrcxz; mov rcx,r9; jmp
                    const size_t patch = body.code.size(); body.imm32(0);
                    body.bytes({0x4c, 0x89, 0xc9}); // ok: mov rcx,r9
                    state_exits.push_back({{patch}, next, charge, 3});
                }
                state_exits.push_back({popf_irq_test(body), next, charge, 1});
                sync_terminal = true;
            } else if (op == 0xcf && C::traits::isa386 && !real_mode && n + 1 == nb->icount && !region &&
                      c.osize32 && !ss16 && !(nb->key.mode & 4u) && !((nb->key.mode >> 3) & 3u)) {
                nb->para_reject_reason = 4;
                if (checked(false)) return false;
                if (st->real_ts) x64::ts_border_enter_neutral(body, l.guest_ts);
                for (u32 k = 0; k < 3; ++k) { // EIP, CS, EFLAGS
                    if (!stack_at(false, 4, static_cast<i32>(4 * k))) return false;
                    body.mem(0x8b, 10, 8, 0); // mov r10d,[r8]
                    body.bytes({0x66, 0x4d, 0x0f, 0x6e, k == 0 ? 0xdau : k == 1 ? 0xeau : 0xe2u}); // movq xmm11/13/12,r10
                }
                // CS's descriptor: with RPL and TI clear, it lies at GDTR.base + selector.
                body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(9, 15, l.segsel[SEG_CS]); // movzx r9d,CS
                body.mem(0x8b, 8, 15, l.gdtr_base); // mov r8d,GDTR.base
                body.bytes({0x47, 0x8d, 0x04, 0x08}); // lea r8d,[r8+r9]
                fault(false, 8);
                body.mem(0x8b, 9, 8, 0, true); // mov r9,[r8]
                raw_stack_cached = false;
                ci_exit slow{{}, nb->ci_cell(n), offset, prefix, {}};
                slow.flags.flags_written = body.flags_written; slow.flags.df_written = body.df_written;
                slow.on_stack = true;
                const auto fail = [&](u32 cc) { slow.patches.push_back(body.branch(cc)); };
                const i64 cs = l.segd + SEG_CS * l.segd_stride;
                body.byte(0x9c); // pushfq
                body.mem(0x80, 7, 15, l.f_nt); body.byte(0); fail(5); // NT: a task return
                body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xea}); // movq r10,xmm13
                body.bytes({0x45, 0x0f, 0xb7, 0xd2}); // movzx r10d,r10w
                body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(8, 15, l.segsel[SEG_CS]); // movzx r8d,CS
                body.rr(0x39, 8, 10); fail(5);
                body.bytes({0x41, 0xf7, 0xc2}); body.imm32(7); fail(5); // RPL or TI set
                body.bytes({0x41, 0xf7, 0xc2}); body.imm32(0xfff8); fail(4); // null
                body.mem(0x8d, 10, 10, 7); // lea r10d,[r10+7]
                body.byte(0x45); body.bytes({0x0f, 0xb7}); body.memory_operand(8, 15, l.gdtr_limit); // movzx r8d,GDTR.limit
                body.rr(0x39, 8, 10); fail(7); // beyond the GDT
                body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xe2}); // movq r10,xmm12
                body.bytes({0x41, 0xf7, 0xc2}); body.imm32(0x30000); fail(5); // VM or RF
                body.bytes({0x4d, 0x89, 0xc8, 0x49, 0xc1, 0xe8, 40}); // mov r8,r9; shr r8,40
                body.bytes({0x41, 0x81, 0xe0}); body.imm32(0xf9); // and r8d,P|DPL|S|E|A
                body.bytes({0x41, 0x81, 0xf8}); body.imm32(0x99); fail(5); // cmp r8d,P|S|E|A
                // Its cache (descriptor_cache: base, limit, D; a code segment's is never writable
                // or expand-down; RPL 0, valid) must be the live one: nothing to load.
                body.bytes({0x4d, 0x89, 0xc8, 0x49, 0xc1, 0xe8, 16}); // mov r8,r9; shr r8,16
                body.bytes({0x41, 0x81, 0xe0}); body.imm32(0xffffff); // and r8d: base 23:0
                body.bytes({0x4d, 0x89, 0xca, 0x49, 0xc1, 0xea, 56}); // mov r10,r9; shr r10,56
                body.bytes({0x41, 0xc1, 0xe2, 24}); // shl r10d,24: base 31:24
                body.rr(0x09, 10, 8); // or r8d,r10d
                body.mem(0x3b, 8, 15, cs + l.sg_base); fail(5);
                body.bytes({0x45, 0x0f, 0xb7, 0xc1}); // movzx r8d,r9w: limit 15:0
                body.bytes({0x4d, 0x89, 0xca, 0x49, 0xc1, 0xea, 48}); // mov r10,r9; shr r10,48
                body.bytes({0x41, 0x83, 0xe2, 0x0f, 0x41, 0xc1, 0xe2, 16}); // and r10d,15; shl r10d,16
                body.rr(0x09, 10, 8); // or r8d,r10d: limit 19:0
                body.bytes({0x49, 0x0f, 0xba, 0xe1, 55}); // bt r9,55: G
                const size_t byte_granular = body.branch(3); // jnc
                body.bytes({0x41, 0xc1, 0xe0, 12}); // shl r8d,12
                body.bytes({0x41, 0x81, 0xc8}); body.imm32(0xfff); // or r8d,0xfff
                body.bind(byte_granular);
                body.mem(0x3b, 8, 15, cs + l.sg_limit); fail(5);
                body.bytes({0x49, 0x0f, 0xba, 0xe1, 54}); // bt r9,54: D
                body.bytes({0x41, 0x0f, 0x92, 0xc0}); // setc r8b
                body.mem(0x3a, 8, 15, cs + l.sg_db); fail(5);
                for (const i64 field : {l.sg_wr, l.sg_ed, l.sg_pl}) { body.mem(0x80, 7, 15, cs + field); body.byte(0); fail(5); }
                body.mem(0x80, 7, 15, cs + l.sg_valid); body.byte(0); fail(4);
                body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xda}); // movq r10,xmm11
                body.mem(0x3b, 10, 15, cs + l.sg_limit); fail(7); // past the limit: #GP
                ci_exits.push_back(std::move(slow));
                body.bytes({0x48, 0x8d, 0x64, 0x24, 0x08}); // lea rsp,[rsp+8]
                commit_sp(12);
                body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xe2}); // movq r10,xmm12
                const auto control = [&](i64 home, u32 bit, u32 field) {
                    if (!(C::traits::eflags_mask32 & (field << bit))) return; // CPL0: IOPL and IF too
                    body.rr(0x89, 10, 9); // mov r9d,r10d
                    if (bit) { body.bytes({0x41, 0xc1, 0xe9}); body.byte(bit); } // shr r9d,bit
                    body.bytes({0x41, 0x83, 0xe1}); body.byte(field); // and r9d,field
                    body.mem(0x88, 9, 15, home); // mov [home],r9b
                };
                control(l.f_tf, 8, 1); control(l.f_if, 9, 1); control(l.f_iopl, 12, 3); control(l.f_nt, 14, 1);
                control(l.f_ac, 18, 1); control(l.f_id, 21, 1);
                body.rr(0x89, 10, 9);
                body.bytes({0x41, 0x81, 0xe1}); body.imm32(0x0cd5u); // and r9d,status|DF
                body.bytes({0x41, 0x81, 0xc9}); body.imm32(0x0202u); // or r9d,bit 1|IF
                body.bytes({0x41, 0x51, 0x9d}); // push r9; popfq
                body.flags_written = body.df_written = true;
                if (count_cycles) body.mem(0x8d, 13, 13, static_cast<i64>(10 - 7) * st->instruction_tick_scale, true);
                body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xda}); // movq r10,xmm11
                if (st->real_ts) x64::ts_border_leave_neutral(body, l.guest_ts);
                const u32 charge = prefix + c.modeled_cycles;
                state_exits.push_back({{set_test(body, l.f_tf)}, 0, charge, 0, true});
                state_exits.push_back({popf_irq_test(body), 0, charge, 1, true});
                dynamic_target = true; sync_terminal = true;
            } else if (op == 0x0f && c.opcode2 == 0xae && c.modrm == 0xf8 && !c.rep && C::traits::isa_sse &&
                      c.osize32 != code16) {
                // SFENCE
                body.bytes({0x0f, 0xae, 0xf8});
            } else if (op == 0x0f && c.opcode2 == 0x20 && !(nb->key.mode & 4u) && !((nb->key.mode >> 3) & 3u) &&
                      (sub == 0 || sub == 2 || sub == 3 || (sub == 4 && C::traits::isa586))) {
                // MOV r32,CRn: the mod bits are ignored; r/m names the GPR.
                body.mem(0x8b, body.pin(c.modrm & 7), 15, sub == 0 ? l.cr0 : sub == 2 ? l.cr2 : sub == 3                                                    ? l.cr3 : l.cr4);
            } else if (((op >= 0xe4 && op <= 0xe7) || (op >= 0xec && op <= 0xef))) {
                // IN/OUT: real mode and CPL0 always may; under CPL <= IOPL, no permission bitmap.
                if (!real_mode && (((nb->key.mode >> 3) & 3u) || (nb->key.mode & 4u))) {
                    nb->para_reject_reason = 4;
                    if (!(nb->snap_mask & C::NSM_IOPL_OK)) return false;
                    required |= C::NSM_IOPL_OK;
                }
                const u32 size = (op & 1) ? (c.osize32 ? 4u : 2u) : 1u;
                const bool out = (op & 2) != 0;
                narrow_service(para_c_entry(&h_para_port), [&] {
                    if (op >= 0xec) body.bytes({0x0f, 0xb7, 0xd2}); // movzx edx,dx
                    else body.mov_imm(2, c.immediate0 & 0xffu); // mov edx,imm8
                    if (out) body.rr(0x89, 0, 8); // mov r8d,eax
                    body.mov_imm(9, (out ? 4u : 0u) | (size == 1 ? 0u : size == 2 ? 1u : 2u)); // mode
                });
                if (!out) {
                    if (size == 1) body.bytes({0x44, 0x88, 0xc8});
                    else if (size == 2) body.bytes({0x66, 0x44, 0x89, 0xc8});
                    else body.bytes({0x44, 0x89, 0xc8});
                }
                narrow_end();
            } else if (op == 0x0f && c.opcode2 == 0x01 && sub == 7 && !c.ea.is_reg && C::traits::isa486 &&
                      !(nb->key.mode & 4u) && !((nb->key.mode >> 3) & 3u)) {
                // INVLPG: the linear address, segment base + offset.
                const u32 seg = c.seg_override >= 0 ? c.seg_override : c.ea.default_seg;
                narrow_service(para_c_entry(&h_para_invlpg), [&] {
                    body.effective_address(c.ea);
                    body.mem(0x03, 8, 15, l.segd + seg * l.segd_stride + l.sg_base); // add r8d,base
                    body.rr(0x89, 8, 2); // mov edx,r8d
                });
                narrow_end();
            } else if (op == 0x0f && c.opcode2 == 0x22 && sub == 0 && !(nb->key.mode & 4u) && !((nb->key.mode >> 3) & 3u)) {
                // MOV CR0,r32: PG without PE takes #GP.
                const u32 source = body.pin(c.modrm & 7);
                ci_exit slow{{}, nb->ci_cell(n), offset, prefix, {}};
                slow.flags.flags_written = body.flags_written; slow.flags.df_written = body.df_written;
                slow.on_stack = true;
                body.byte(0x9c); // pushfq
                body.rr(0x89, source, 10); // mov r10d,source
                body.bytes({0x41, 0x0f, 0xba, 0xe2, 31}); // bt r10d,31: PG
                const size_t paging_off = body.branch(3); // jnc
                body.bytes({0x41, 0x0f, 0xba, 0xe2, 0}); // bt r10d,0: PE
                slow.patches.push_back(body.branch(3)); // jnc: #GP
                body.bind(paging_off);
                body.byte(0x9d); // popfq
                ci_exits.push_back(std::move(slow));
                narrow_service(para_c_entry(&h_para_cr0), [&] {
                    body.rr(0x89, source, 2); // mov edx,source
                    body.bytes({0x81, 0xe2}); body.imm32(C::traits::cr0_mask); // and edx,mask
                });
                narrow_end();
            } else if (body.memory_cell(c, write)) {
                // A following 64-bit load then forwards from one store instead of stalling on two
                // narrower ones.
                const auto &prev = nb->cells[n ? n - 1 : 0];
                const bool pair = bmi2 && last_dword_store + 1 == static_cast<i64>(n) && plain_dword_store(c) &&
                    (!region || region->sites[n].local_retired) &&
                    plain_dword_store(prev) && prev.ea.base == c.ea.base &&
                    (prev.seg_override >= 0 ? prev.seg_override : prev.ea.default_seg) ==
                    (c.seg_override >= 0 ? c.seg_override : c.ea.default_seg) &&
                    static_cast<i64>(prev.ea.displacement) + 4 == static_cast<i64>(c.ea.displacement) &&
                    !checked(true);
                // The host sign-extends a displacement.
#if defined(PC_PARA_VIEWS)
                const bool moffs = op >= 0xa0 && op <= 0xa3;
                const u32 fold_seg = c.seg_override >= 0 ? c.seg_override : moffs ? SEG_DS : c.ea.default_seg;
                const u32 disp = moffs ? c.immediate0 : static_cast<u32>(c.ea.displacement);
                const bool zero = X86::host_zero_base, fs = !zero && X86::host_fs_base;
                const bool absolute = moffs || (c.ea.base == 255 && c.ea.index == 255);
                const bool form = absolute ? disp < 0x80000000u
                    : (zero || fs || c.ea.index == 255) && (disp < 0x80000000u || disp >= 0xf0000000u);
                if (!pair && !real_mode && c.asize32 && !checked(write) && !device_site(memory_size) &&
                   form && segment_kind(fold_seg, write) == 0) {
                    if (!admission(fold_seg, write)) return false;
                    if (zero || fs) body.fold = {true, fs, absolute || c.ea.base == 255 ? 16u : body.pin(c.ea.base),
                                      absolute || c.ea.index == 255 ? 16u : body.pin(c.ea.index),
                                      absolute ? 0u : c.ea.scale, static_cast<i32>(disp)};
                    else {
                        body.fold = {true, false, 14, absolute ? 16u : body.pin(c.ea.base), 0, static_cast<i32>(disp)};
                        read_base_in_gpr = true;
                    }
                    body.memory_prepare(c);
                    record_fault(write); body.memory_instruction(c); body.fold.on = false; body.memory_commit(c);
                    if (plain_dword_store(c)) last_dword_store = n;
                    return true;
                }
#endif
                if (!address(write)) return false;
                if (pair) {
                    const u32 low = body.pin((prev.modrm >> 3) & 7), high = body.pin(sub);
                    body.mem(0x8d, 8, 8, -4); // lea r8d,[r8-4]
                    // Integer code touches no FP state, CR0.TS or not. Neither instruction takes
                    // flags.
                    body.bytes({0xc4, (high >> 3) ? 0x43u : 0x63u, 0xfb, 0xf0, 0xc8u | (high & 7), 32}); // rorx r9,high,32
                    body.bytes({0x4du | ((low >> 3) << 1), 0x8d, 0x0c, ((low & 7) << 3) | 1}); // lea r9,[r9+low]
                    fault(write, 8);
                    body.bytes({0x4d, 0x89, 0x08}); // mov [r8],r9
                } else {
                    body.memory_prepare(c);
                    fault(write, memory_size); body.memory_instruction(c); body.memory_commit(c);
                }
                if (plain_dword_store(c)) last_dword_store = n;
            } else { nb->para_reject_reason = 5; if (!body.extend_register(c) && !body.cell(c)) return false; }
            return true;
            }();
            if (!native_cell) {
                if (!st->para_helper || (c.prefix_cycles & C::decoded_cell_shadow_successor) ||
                   st->para_skip_x87) return false;
                {
                    const u32 o = c.opcode, o2 = c.opcode2;
                    const bool fp = (o >= 0xd8 && o <= 0xdf) || o == 0x9b ||
                        (o == 0x0f && (o2 == 0xae || o2 == 0x77 || (o2 >= 0x10 && o2 <= 0x7f) ||
                                     (o2 >= 0xc2 && o2 <= 0xc6) || o2 >= 0xd0) && o2 != 0xff);
                    const bool terminal = n + 1 == nb->icount;
                    const u32 m = st->para_helper_mode;
                    if (!(m & (fp ? 1u : 2u)) || !(m & (terminal ? 4u : 8u))) return false;
                    if (m & 16u) {
                        static std::atomic<u8> seen[1024]{};
                        const u16 key = static_cast<u16>((o == 0x0f ? 0x100 + o2 : o) | (terminal ? 0x200 : 0));
                        if (!seen[key].exchange(1))
                            fprintf(stderr, "[x86-para-helper] op=%03x modrm=%02x rep=%02x lock=%d terminal=%d eip=%08x\n",
                                o == 0x0f ? 0x100 + o2 : o, c.modrm, c.rep, c.has_lock ? 1 : 0, terminal ? 1 : 0, nb->dbg_eip);
                    }
                    if (!st->para_helper_ops.empty()) {
                        const u16 key = static_cast<u16>(o == 0x0f ? 0x100 + o2 : o);
                        bool allowed = false;
                        for (const u16 k : st->para_helper_ops) allowed |= k == key;
                        if (!allowed) return false;
                    }
                }
                st->para_helper_cells.fetch_add(1, std::memory_order_relaxed);
                body.rollback(cell_code); sites.resize(cell_sites); markers.resize(cell_markers);
                ci_exits.resize(cell_ci); rep_exits.resize(cell_rep); device_accesses.resize(cell_device);
                if (cell_fpu_guard) fpu_guarded = false;
                required = cell_required;
                body.flags_written = cell_flags; body.df_written = cell_df;
                condition = cell_condition; counted_edge = cell_counted; relative = cell_relative;
                dynamic_target = cell_dynamic; ip16 = cell_ip16; next = cell_next + c.length;
                raw_stack_cached = false; mmx_ready = false;
                note = cell_note; flush_note();
                if (cell_led_group >= 0) group_proven[cell_led_group] = 0;
                const u32 offset = cell_next;
                body.bytes({0x9c, 0x41, 0x5a, 0xfc}); // C runs with DF clear
                { x64::integer_body all; all.flags_written = all.df_written = true; body.export_flags(l, all); }
                if (st->real_ts) x64::ts_border_enter(body, l.guest_ts);
                for (u32 r = 0; r < 8; ++r) body.mem(0x89, body.pin(r), 15, l.reg[r]);
                body.store8(l.gpr_pins_live, 0);
                body.mem(0x8d, 8, 11, offset); body.mem(0x89, 8, 15, l.eip);
                body.mem(0x89, 11, 15, l.cbse);
                body.materialize_clock(l);
                body.mem(0x8b, 8, 15, l.cycles, true); body.mem(0x89, 8, 15, l.fault_cycle_base, true);
                body.mem(0x8d, 8, 8, prefix, true); body.mem(0x89, 8, 15, l.cycles, true);
                body.mov_imm(8, prefix); body.mem(0x89, 8, 15, l.settle_prefix);
                const bool fp_cell = true;
                if (fp_cell) emit_x64_x87_ownership(body, st, true);
                else {
                    body.bytes({0x48, 0x83, 0xec, 112}); // sub rsp,112
                    for (u32 x = 0; x < 6; ++x) { body.bytes({0xf3, 0x0f, 0x7f, 0x84 | (x << 3), 0x24}); body.imm32(x * 16); }
                    body.bytes({0x0f, 0xae, 0x9c, 0x24}); body.imm32(96); // stmxcsr [rsp+96]
                    body.bytes({0x41, 0x0f, 0xae, 0x97}); body.imm32(l.host_x87_ambient + 24);
                }
                body.bytes({0x48, 0x83, 0xec, 32, 0x4c, 0x89, 0xf9}); // shadow space
                body.mov64(2, reinterpret_cast<u64>(&nb->cells[n]));
                body.mov_imm(8, nb->ci_cell(n) | (!region && n + 1 == nb->icount ? 0x8000'0000u : 0u));
                body.mov64(9, reinterpret_cast<u64>(para_c_entry(&h_para_exec_cell)));
                body.bytes({0x41, 0xff, 0xd1}); // call r9
                markers.push_back({body.code.size(), static_cast<u32>(sites.size()), 0, 0});
                sites.push_back({offset, prefix, C::decoded_prefix_cycles(c), nb->ci_cell(n),
                                 UINT16_MAX, static_cast<u8>(c.asize32), FSK_HELPER_RETURN});
                body.bytes({0x48, 0x83, 0xc4, 32});
                body.bytes({0x49, 0x89, 0xc6}); // mov r14,rax
                for (u32 r = 0; r < 8; ++r) body.mem(0x8b, body.pin(r), 15, l.reg[r]);
                body.store8(l.gpr_pins_live, 1);
                if (fp_cell) emit_x64_x87_ownership(body, st, false);
                else {
                    body.bytes({0x0f, 0xae, 0x94, 0x24}); body.imm32(96); // ldmxcsr [rsp+96]
                    for (u32 x = 0; x < 6; ++x) { body.bytes({0xf3, 0x0f, 0x6f, 0x84 | (x << 3), 0x24}); body.imm32(x * 16); }
                    body.bytes({0x48, 0x83, 0xc4, 112}); // add rsp,112
                }
#if defined(PC_PARA_VIEWS)
                body.mem(0x8b, 8, 15, l.hpara, true); body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf0});
                if (X86::host_fs_base) body.bytes({0xf3, 0x49, 0x0f, 0xae, 0xd0}); // wrfsbase r8
                body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf8});
#else
                body.mem(0x8b, 8, 15, l.hread, true); body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf0});
                body.mem(0x8b, 8, 15, l.hwrite, true); body.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xf8});
#endif
                body.mem(0x8b, 8, 15, l.ccmc, true); body.mem(0x8b, 13, 8, 0, true);
                body.mem(0x2b, 13, 15, l.ccdl, true);
                body.bytes({0x45, 0x85, 0xf6}); helper_exits.push_back(body.branch(5)); // test r14d
                body.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xf6}); // movq r14,xmm14
                if (st->real_ts) x64::ts_border_leave(body, l.guest_ts);
                body.mem(0x8b, 8, 15, l.cycles, true);
                body.mem(0x8d, 8, 8, -static_cast<i64>(prefix + c.modeled_cycles), true);
                body.mem(0x89, 8, 15, l.cycles, true);
                body.import_flags(l, l.native_pointer + NP_PARITY * sizeof(void *));
                body.mem(0x8b, 11, 15, l.eip);
                if (region && bb_last(n) &&
                   region->blocks[region->sites[n].block].terminal != region::flow::next)
                    return false;
                if (!region && n + 1 == nb->icount) {
                    body.rr(0x89, 11, 10); dynamic_target = true;
                    helper_successor = st->para_segmented;
                }
                body.mem(0x8d, 11, 11, -static_cast<i64>(offset + c.length));
                body.flags_written = body.df_written = true;
            }
            if (native_cell && (c.prefix_cycles & C::decoded_cell_shadow_successor) &&
               !C::decoded_cell_starts_interrupt_shadow(c)) {
                if (n + 1 < nb->icount)
                    state_exits.push_back({{shadow_irq_test(body)}, cell_next + c.length,
                                           prefix + c.modeled_cycles, 1});
                else shadow_tail_check = true;
            }
            if (native_cell) {
                for (size_t k = cell_ci; k < ci_exits.size(); ++k) ci_exits[k].note = cell_note;
                for (size_t k = cell_state; k < state_exits.size(); ++k) state_exits[k].note = note;
                for (size_t k = cell_markers; k < markers.size(); ++k) {
                    auto &site = sites[markers[k].site];
                    if (site.kind == FSK_HELPER_RETURN) continue;
                    site.x87_c1_clear = cell_note.c1; site.x64_cell_end_c1_clear = note.c1;
                }
                if (cell_note.live) for (size_t k = cell_markers; k < markers.size(); ++k) {
                    auto &site = sites[markers[k].site];
                    if (site.x87_opc || site.kind == FSK_HELPER_RETURN) continue;
                    site.x87_opc = 0x8000 | cell_note.opc; site.x87_eip_offset = cell_note.eip;
                    if (cell_note.data) {
                        if (markers[k].recipe != 0) {
                            fprintf(stderr, "[x86-para] pending x87 note at a recipe-%u site, block %08x\n",
                                    markers[k].recipe, nb->dbg_eip);
                            abort();
                        }
                        site.x87_data_seg = cell_note.seg; site.x87_note_recipe_slot = 10;
                        markers[k].recipe = 4;
                    }
                }
            }
            for (size_t k = cell_markers; k < markers.size(); ++k) {
                auto &site = sites[markers[k].site];
                if (site.kind != FSK_RAW_ACCESS) continue;
                const bool dispatches = region ? bb_last(n) &&
                    region->blocks[region->sites[n].block].terminal == region::flow::exit :
                    n + 1 == nb->icount;
                site.x64_cell_end = dispatches ? X64_CELL_TERMINAL :
                    static_cast<u16>(body.code.size() - markers[k].code_offset);
                site.x64_cell_length = static_cast<u8>(c.length);
                site.x64_cell_cycles = static_cast<u16>(c.modeled_cycles);
            }
            prefix += c.modeled_cycles;
            if (region && bb_last(n)) {
                const auto &blk = region->blocks[region->sites[n].block];
                flush_note();
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
                if (!st->profile_map) body.add_mem_neutral(15, l.ccret, blk.count, false);
#endif
                if (count_cycles) body.mem(0x8d, 13, 13, static_cast<i64>(blk.raw_cycles), true);
                const u32 layout_next = n + 1 < nb->icount ? region->sites[n + 1].block : region::no_index;
                const auto jump_to = [&](u32 target) {
                    body.byte(0xe9); bb_jumps.push_back({body.code.size(), target}); body.imm32(0);
                };
                const auto parks = [&](const native_region_layout::edge &e) {
                    return e.park && e.lap < lap_parks.size() && lap_parks[e.lap];
                };
                // As emit_wait_call_edge, the guest's RFLAGS kept: R less the budget at the last lap against the
                // wait's cycles, and two marks before the laps to the deadline are passed over.
                const auto wait_call = [&](const native_region_layout::edge &e) {
                    const u32 cost = e.wait_cost, mark = e.wait_mark, again = wait_call_second_mark(mark);
                    body.byte(0x9c); // pushfq
                    body.mem(0x8b, 8, 15, l.wait_cycle_budget, true); // mov r8,[budget]
                    body.mem(0x89, 13, 15, l.wait_cycle_budget, true); // mov [budget],r13
                    body.bytes({0x4d, 0x89, 0xe9}); // mov r9,r13
                    body.bytes({0x4d, 0x29, 0xc1}); // sub r9,r8
                    body.bytes({0x49, 0x81, 0xf9}); body.imm32(cost); // cmp r9,cost
                    const auto lap = body.branch(0x5); // jne
                    body.mem(0x8b, 8, 15, l.wait_cycle_from); // mov r8d,[from]
                    body.bytes({0x41, 0x81, 0xf8}); body.imm32(mark); // cmp r8d,mark
                    const auto second = body.branch(0x4); // je
                    body.bytes({0x41, 0x81, 0xf8}); body.imm32(again); // cmp r8d,again
                    const auto other = body.branch(0x5); // jne
                    body.mem(0xc7, 0, 15, l.wait_cycle_from); body.imm32(0);
                    body.bytes({0x4d, 0x85, 0xed}); // test r13,r13
                    const auto due = body.branch(0xd); // jge
                    body.bytes({0x50, 0x52}); // push rax; push rdx
                    body.bytes({0x4c, 0x89, 0xe8, 0x48, 0xf7, 0xd0}); // mov rax,r13; not rax
                    if (cost > 1) body.udiv_rax(cost);
                    body.mov64(2, cost);
                    body.bytes({0xc4, 0x62, 0xbb, 0xf6, 0xc8}); // mulx r9,r8,rax
                    body.bytes({0x4f, 0x8d, 0x2c, 0x28}); // lea r13,[r8+r13]
                    body.mem(0x8b, 9, 15, l.wait_idle_ticks, true);
                    body.bytes({0x4f, 0x8d, 0x0c, 0x08}); // lea r9,[r8+r9]
                    body.mem(0x89, 9, 15, l.wait_idle_ticks, true);
                    body.add_mem_neutral(15, l.wait_idles, 1);
                    body.bytes({0x5a, 0x58}); // pop rdx; pop rax
                    body.byte(0xe9); const auto passed = body.code.size(); body.imm32(0);
                    body.bind(second);
                    body.mem(0xc7, 0, 15, l.wait_cycle_from); body.imm32(again);
                    body.byte(0xe9); const auto marked = body.code.size(); body.imm32(0);
                    body.bind(lap); body.bind(other);
                    body.mem(0xc7, 0, 15, l.wait_cycle_from); body.imm32(mark);
                    body.bind(due); body.bind(passed); body.bind(marked);
                    body.byte(0x9d); // popfq
                };
                const auto edge = [&](const native_region_layout::edge &e, bool last) {
                    if (wait_call_idles(st, e)) wait_call(e);
                    if (e.block == region::no_index) {
                        body.mem(0x8d, 11, 11, e.guest_offset); region_dispatch(); return;
                    }
                    if (parks(e)) {
                        body.store8(l.wait_parked, e.park);
                        body.mem(0x8d, 9, 11, e.guest_offset); body.mem(0x89, 9, 15, l.eip);
                        body.store8(l.vbe, 1);
                        body.mem(0x8b, 14, 15, l.host_dispatch_forced_boundary, true); body.bytes({0x41, 0xff, 0xe6});
                        return;
                    }
                    if (e.checkpoint && !exit_deadline) {
                        body.mem(0x89, 13, 15, -40, true); // mov [r15-40],r13
                        jump_to(e.block);
                        body.mem(0x8d, 9, 11, e.guest_offset); body.mem(0x89, 9, 15, l.eip);
                        body.store8(l.vbe, 1);
                        body.mem(0x8b, 14, 15, l.host_dispatch_forced_boundary, true); body.bytes({0x41, 0xff, 0xe6});
                        return;
                    }
                    if (e.checkpoint) {
                        if (bmi2) {
                            body.bytes({0x49, 0x89, 0xca, 0xb9, 63, 0, 0, 0, 0xc4, 0xc2, 0xf3, 0xf7, 0xcd, 0xe3, 8});
                            body.bytes({0x4c, 0x89, 0xd1}); jump_to(e.block);
                            body.bytes({0x4c, 0x89, 0xd1, 0xe9});
                            region_checkpoints.push_back({body.code.size(), e.guest_offset}); body.imm32(0);
                        } else {
                            region_checkpoints.push_back({body.deadline_neutral(), e.guest_offset});
                            jump_to(e.block);
                        }
                        return;
                    }
                    if (!last || e.block != layout_next) jump_to(e.block);
                };
                if (blk.terminal == region::flow::exit) {
                    if (dynamic_target) body.rr(0x89, 10, 11);
                    else if (relative) body.mem(0x8d, 11, 11, static_cast<i64>(next) + relative);
                    else return false;
                    region_dispatch();
                } else if (blk.terminal == region::flow::conditional) {
                    if (condition < 0 || blk.successors.size() != 2) return false;
                    const auto &fall = blk.successors[0], &taken = blk.successors[1];
                    if (taken.block != region::no_index && !taken.checkpoint && !parks(taken)) {
                        bb_jumps.push_back({body.branch(condition), taken.block});
                        edge(fall, true);
                    } else {
                        const size_t other = body.branch(condition);
                        edge(fall, false);
                        body.bind(other);
                        edge(taken, true);
                    }
                } else {
                    if (blk.successors.size() != 1) return false;
                    edge(blk.successors[0], true);
                }
            }
        }
        if (region) {
            for (const auto &[patch, target] : bb_jumps) {
                if (bb_label[target] < 0) return false;
                const u32 rel = static_cast<u32>(bb_label[target] - static_cast<i64>(patch + 4));
                for (u32 k = 0; k < 4; ++k) body.code[patch + k] = static_cast<u8>(rel >> (8 * k));
            }
        }
        flush_note();
        x64::pinned_integer_artifact a;
#if defined(PC_CI_RUNTIME_PROFILES)
        std::vector<profile_marker> profile_spans{{0, PM_PARA_ENTRY, 0}};
#define X64_PARA_PROFILE_AT(kind) profile_spans.push_back({a.code.size(),kind,0})
#else
#define X64_PARA_PROFILE_AT(kind) ((void)0)
#endif
        nb->required_mask = required;
        const bool segmented_entry = !real_mode && linear_cs;
        size_t mode_patch = 0;
        if (segmented_entry) {
            a.bytes({0x45, 0x0f, 0xb6, 0x87}); a.imm32(static_cast<u32>(l.link_mode_key + 2)); // movzx r8d,mode
            a.mem(0x8d, 8, 8, -static_cast<i64>(nb->key.mode), true); // lea r8,[r8-mode]
            a.bytes({0x49, 0x89, 0xca, 0x4c, 0x89, 0xc1}); // save rcx; mov rcx,r8
            a.bytes({0xe3, 8, 0x4c, 0x89, 0xd1, 0xe9});
            mode_patch = a.code.size(); a.imm32(0);
            a.bytes({0x4c, 0x89, 0xd1});
        }
        const auto guard = segmented_entry ? nb->required_mask : nb->required_mask & host_dispatch_volatile_mask;
        size_t guard_patch = 0;
        std::vector<size_t> dues;
        if (guard) {
            if (flags_live[0] & status_flags) guard_patch = a.mask_rejected_neutral(15, l.nsm, guard);
            else {
                if (guard <= 0xffffffffull) { a.mem(0xf7, 0, 15, l.nsm); a.imm32(static_cast<u32>(guard)); }
                else if (!(guard & 0xffffffffull)) { a.mem(0xf7, 0, 15, l.nsm + 4); a.imm32(static_cast<u32>(guard >> 32)); }
                else { a.mov64(9, guard); a.mem(0x85, 9, 15, l.nsm, true); }
                guard_patch = a.branch(5);
            }
        }
        std::vector<size_t> limit_patches;
        if (pinned_cs) {
            const bool static_taken = !service_boundary && !dynamic_target &&
                (counted_edge >= 0 || condition >= 0 || relative);
            const u64 pin = st->para_cs_limit_pin;
            const u64 end = static_cast<u64>(nb->dbg_eip) + next - 1;
            u64 target = 0;
            if (static_taken) {
                target = static_cast<u32>(static_cast<i64>(nb->dbg_eip) + static_cast<i64>(next) + relative);
                if (ip16) target &= 0xffffu;
            }
            if (end > pin || target > pin) { st->para_cs_pin_rejects++; nb->para_reject_reason = 6; return false; }
            st->para_cs_pinned++;
        } else if (limited_cs) {
            // end = EIP+span-1 and the static taken target must not exceed the CS limit, and a
            // 16-bit IP must not pass 0xFFFF.
            const i64 cs_limit = l.segd + SEG_CS * l.segd_stride + l.sg_limit;
            const bool static_taken = !service_boundary && !dynamic_target &&
                (counted_edge >= 0 || condition >= 0 || relative);
            const i64 taken = static_cast<i64>(next) + relative;
            a.mem(0x8d, 9, 11, static_cast<i64>(next) - 1, true); // lea r9,[r11+span-1]
            a.mem(0x8b, 8, 15, cs_limit); // mov r8d,limit
            if (flags_live[0] & status_flags) {
                a.bytes({0x49, 0xf7, 0xd1}); // not r9
                a.bytes({0x4f, 0x8d, 0x44, 0x08, 0x01}); // lea r8,[r8+r9+1]
                a.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe8}); // movq xmm13,r8
                if (code16) {
                    a.bytes({0x4d, 0x8d, 0x81}); a.imm32(0x10000); // lea r8,[r9+0x10000]
                    a.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe0}); // movq xmm12,r8
                    a.bytes({0x66, 0x45, 0x0f, 0xeb, 0xec}); // por xmm13,xmm12
                }
                if (static_taken) {
                    a.mem(0x8d, 9, 11, taken); // lea r9d,[r11+taken]: 32-bit wrap
                    if (ip16) a.bytes({0x45, 0x0f, 0xb7, 0xc9}); // movzx r9d,r9w
                    a.bytes({0x49, 0xf7, 0xd1}); // not r9
                    a.mem(0x8b, 8, 15, cs_limit);
                    a.bytes({0x4f, 0x8d, 0x44, 0x08, 0x01}); // lea r8,[r8+r9+1]
                    a.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe0}); // movq xmm12,r8
                    a.bytes({0x66, 0x45, 0x0f, 0xeb, 0xec}); // por xmm13,xmm12
                }
                a.bytes({0x66, 0x41, 0x0f, 0x73, 0xd5, 63}); // psrlq xmm13,63
                a.bytes({0x49, 0x89, 0xca, 0x66, 0x4c, 0x0f, 0x7e, 0xe9}); // save rcx; movq rcx,xmm13
                a.bytes({0xe3, 8, 0x4c, 0x89, 0xd1, 0xe9});
                limit_patches.push_back(a.code.size()); a.imm32(0);
                a.bytes({0x4c, 0x89, 0xd1});
            } else {
                a.bytes({0x4d, 0x39, 0xc1}); limit_patches.push_back(a.branch(7)); // cmp r9,r8; ja
                if (code16) { a.bytes({0x49, 0x81, 0xf9}); a.imm32(0xffff); limit_patches.push_back(a.branch(7)); }
                if (static_taken) {
                    a.mem(0x8d, 9, 11, taken);
                    if (ip16) a.bytes({0x45, 0x0f, 0xb7, 0xc9});
                    a.bytes({0x4d, 0x39, 0xc1}); limit_patches.push_back(a.branch(7));
                }
            }
        }
        for (const auto &c : nb->cells)
            if (exit_deadline && c.rep &&
               ((c.opcode >= 0xa4 && c.opcode <= 0xa7) || (c.opcode >= 0xaa && c.opcode <= 0xaf))) {
                dues.push_back(a.deadline_neutral()); break;
            }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (st->frame_coverage) {
            a.add_mem_neutral(15, l.frame_native_blocks, 1); a.add_mem_neutral(15, l.frame_native_cells, nb->icount);
        }
#endif
        if (st->para_stats) for (auto [counter, count] : {std::pair<u64 *, u64>{&st->para_entries, 1},
                                  {&st->para_cells, nb->icount}}) {
            a.mov64(8, reinterpret_cast<u64>(counter)); a.add_mem_neutral(8, 0, count);
        }
#if defined(PC_PARA_VIEWS)
        if (read_base_in_gpr) a.mem(0x8b, 14, 15, l.hpara, true);
#else
        if (read_base_in_gpr) a.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xf6}); // movq r14,xmm14
#endif
        if (!sites.empty() || !ci_exits.empty() || has_host_x87) {
            nb->shared_recipes = &st->para_recipes;
            for (auto &marker : markers) marker.code_offset += a.code.size();
            nb->fault_sites = std::move(sites); nb->fault_markers = std::move(markers);
        }
        const size_t body_base = a.code.size();
        X64_PARA_PROFILE_AT(PM_PARA_BODY);
        a.code.insert(a.code.end(), body.code.begin(), body.code.end());
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
        const bool force_exit = st->boundary_diagnostics.force_every_boundary ||
            st->boundary_diagnostics.force_window.has_value();
#else
        constexpr bool force_exit = false;
#endif
        const bool local_self_edge = !region && !force_exit && !dynamic_target && relative &&
            static_cast<i64>(next) + static_cast<i64>(relative) == 0;
        const auto checked_edge = [](i64) { return true; };
        X64_PARA_PROFILE_AT(PM_PARA_RETIRE);
        std::vector<size_t> local_exits;
        if (local_self_edge) {
            const auto count_iteration = [&] {
                if (st->para_stats) for (auto [counter, count] : {std::pair<u64 *, u64>{&st->para_entries, 1},
                                          {&st->para_cells, nb->icount}}) {
                    a.mov64(8, reinterpret_cast<u64>(counter)); a.add_mem_neutral(8, 0, count);
                }
#if defined(PC_CI_RUNTIME_PROFILES)
                if (st->frame_coverage) {
                    a.add_mem_neutral(15, l.frame_native_blocks, 1);
                    a.add_mem_neutral(15, l.frame_native_cells, nb->icount);
                }
#endif
            };
            if (counted_edge >= 0) local_exits.push_back(a.count_branch(counted_edge != 0xe3, counted_word));
            if (condition >= 0) local_exits.push_back(a.branch(condition ^ 1));
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            if (!st->profile_map) a.add_mem_neutral(15, l.ccret, nb->icount, false);
#endif
            X64_PARA_PROFILE_AT(PM_PARA_SCHEDULER);
            if (!exit_deadline) {
                if (count_cycles) a.mem(0x8d, 13, 13, static_cast<i64>(nb->modeled_sum), true);
                if (count_cycles && nb->wait_loop && nb->modeled_sum) a.add_mem_neutral(15, l.wait_loop_cycles, static_cast<u32>(nb->modeled_sum));
            } else {
                if (!helper_exits.empty()) a.mem(0x89, 11, 15, l.eip);
                if (!(flags_live[0] & status_flags) && st->para_loop_fast_deadline && !wait_loop_idles(st, *nb)) {
                    // One macro-fused ADD/JGE.
                    a.bytes({0x49, 0x81, 0xc5}); a.imm32(static_cast<u32>(nb->modeled_sum)); // add r13,imm32
                    dues.push_back(a.branch(0xd)); // jge
                } else {
                    a.mem(0x8d, 13, 13, static_cast<i64>(nb->modeled_sum), true);
                    dues.push_back(a.deadline_neutral());
                }
                if (wait_loop_idles(st, *nb)) {
                    // Guest RFLAGS stay: LEA, MULX, SHRX.
                    const u64 cost = nb->modeled_sum;
                    a.bytes({0x50, 0x52}); // push rax; push rdx
                    a.bytes({0x4c, 0x89, 0xe8, 0x48, 0xf7, 0xd0}); // mov rax,r13; not rax
                    a.mem(0x8d, 0, 0, static_cast<i64>(cost), true); // lea rax,[rax+cost]
                    if (cost > 1) a.udiv_rax(cost);
                    a.mov64(2, cost);
                    a.bytes({0xc4, 0x62, 0xbb, 0xf6, 0xc8}); // mulx r9,r8,rax
                    a.bytes({0x4f, 0x8d, 0x2c, 0x28}); // lea r13,[r8+r13]
                    a.mem(0x8b, 9, 15, l.wait_idle_ticks, true);
                    a.bytes({0x4f, 0x8d, 0x0c, 0x08}); // lea r9,[r8+r9]
                    a.mem(0x89, 9, 15, l.wait_idle_ticks, true);
                    a.add_mem_neutral(15, l.wait_idles, 1);
                    a.bytes({0x5a, 0x58}); // pop rdx; pop rax
                    a.byte(0xe9); dues.push_back(a.code.size()); a.imm32(0);
                }
            }
            X64_PARA_PROFILE_AT(PM_PARA_LOOP_BOOKKEEPING);
            count_iteration();
            if (!exit_deadline && wait_loop_idles(st, *nb)) {
                a.store8(l.wait_parked, 1);
                a.mem(0x89, 11, 15, l.eip);
                a.store8(l.vbe, 1);
                a.mem(0x8b, 14, 15, l.host_dispatch_forced_boundary, true); a.bytes({0x41, 0xff, 0xe6});
            } else {
            if (!exit_deadline) a.mem(0x89, 13, 15, -40, true); // mov [r15-40],r13
            a.byte(0xe9);
            const auto backedge = a.code.size();
            a.imm32(static_cast<u32>(static_cast<i64>(body_base) -
                                     static_cast<i64>(backedge + 4)));
            if (!exit_deadline) {
                a.mem(0x89, 11, 15, l.eip);
                a.store8(l.vbe, 1);
                a.mem(0x8b, 14, 15, l.host_dispatch_forced_boundary, true); a.bytes({0x41, 0xff, 0xe6});
            }
            }
            for (const auto patch : local_exits) a.bind(patch);
            X64_PARA_PROFILE_AT(PM_PARA_RETIRE);
        }
        if (!region) {
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            if (!st->profile_map) a.add_mem_neutral(15, l.ccret, nb->icount, false);
#endif
            if (count_cycles) a.mem(0x8d, 13, 13, static_cast<i64>(nb->modeled_sum), true);
            if (st->dynamic_timing && count_cycles && nb->wait_loop && nb->modeled_sum)
                a.add_mem_neutral(15, l.wait_loop_cycles, static_cast<u32>(nb->modeled_sum));
        }
        X64_PARA_PROFILE_AT(PM_PARA_SCHEDULER);
        std::vector<size_t> tail_irq;
        // BMI2 SHRX moves the sign bit without touching RFLAGS.
        const auto dispatch = [&](bool check) {
            a.mem(0x89, 11, 15, l.eip);
            if (force_exit) { a.byte(0xe9); dues.push_back(a.code.size()); a.imm32(0); return; }
            if (shadow_tail_check) tail_irq.push_back(shadow_irq_test(a));
            size_t exhausted = 0;
            check = check && exit_deadline;
            if (check && bmi2) {
                a.bytes({0x49, 0x89, 0xca}); // mov r10,rcx
                a.bytes({0xb9, 63, 0, 0, 0}); // mov ecx,63
                a.bytes({0xc4, 0xc2, 0xf3, 0xf7, 0xcd}); // shrx rcx,r13,rcx
                a.bytes({0xe3, 0}); exhausted = a.code.size(); // jrcxz
                a.bytes({0x4c, 0x89, 0xd1}); // mov rcx,r10
            } else if (check) dues.push_back(a.deadline_neutral());
            const auto close_exhausted = [&] {
                if (!exhausted) return;
                a.code[exhausted - 1] = static_cast<u8>(a.code.size() - exhausted);
                a.bytes({0x4c, 0x89, 0xd1, 0xe9}); // mov rcx,r10; jmp
                dues.push_back(a.code.size()); a.imm32(0);
            };
            X64_PARA_PROFILE_AT(PM_PARA_APERTURE);
            a.mem(0x8b, 8, 15, l.host_dispatch_aperture, true);
            if (linear_cs || helper_successor) {
                a.mem(0x8b, 9, 15, l.segd + SEG_CS * l.segd_stride + l.sg_base);
                a.bytes({0x47, 0x8d, 0x0c, 0x19}); // lea r9d,[r9+r11]
                a.bytes({0x4f, 0x8b, 0x34, 0xc8}); // mov r14,[r8+r9*8]
            } else {
                a.bytes({0x4f, 0x8b, 0x34, 0xd8}); // mov r14,[r8+r11*8]
            }
            a.bytes({0x41, 0xff, 0xe6}); // jmp r14
            close_exhausted();
        };
        size_t service_exit = 0;
        if (region) {
        } else if (service_boundary) {
            a.mem(0x8b, 11, 15, l.eip);
            a.byte(0x9c); a.mem(0x80, 7, 15, l.vbe); a.byte(0);
            service_exit = a.branch(5); a.byte(0x9d);
            dispatch(true);
        } else if (dynamic_target) {
            a.rr(0x89, 10, 11); dispatch(true);
        } else {
            const i64 taken = static_cast<i64>(next) + relative;
            const bool relay_member = wait_cycle_idles(st, *nb) || wait_chain_idles(st, *nb);
            std::vector<size_t> not_taken;
            if (counted_edge >= 0) not_taken.push_back(a.count_branch(counted_edge != 0xe3, counted_word));
            if (condition >= 0) not_taken.push_back(a.branch(condition ^ 1));
            const bool branches = !not_taken.empty();
            if (branches || relative) {
                a.mem(0x8d, 11, 11, taken); // 32-bit guest EIP wrap
                if (ip16) a.bytes({0x45, 0x0f, 0xb7, 0xdb}); // movzx r11d,r11w: 16-bit IP wrap
                const auto park_tail = [&](u64 cycle, bool window) {
                    a.mem(0xc7, 0, 15, l.wait_cycle_from); a.imm32(0); // mov dword [wait_cycle_from],0
                    if (!exit_deadline) {
                        a.store8(l.wait_parked, window ? 2 : 1);
                        a.byte(0x9d); // popfq
                        a.mem(0x89, 11, 15, l.eip);
                        a.byte(0xe9); dues.push_back(a.code.size()); a.imm32(0);
                    } else {
                        a.bytes({0x4d, 0x85, 0xed}); // test r13,r13
                        const auto spent = a.branch(0xd); // jge
                        a.bytes({0x50, 0x52}); // push rax; push rdx
                        a.bytes({0x4c, 0x89, 0xe8, 0x48, 0xf7, 0xd0}); // mov rax,r13; not rax
                        if (cycle > 1) a.udiv_rax(cycle);
                        a.mov64(2, cycle);
                        a.bytes({0xc4, 0x62, 0xbb, 0xf6, 0xc8}); // mulx r9,r8,rax
                        a.bytes({0x4f, 0x8d, 0x2c, 0x28}); // lea r13,[r8+r13]
                        a.mem(0x8b, 9, 15, l.wait_idle_ticks, true);
                        a.bytes({0x4f, 0x8d, 0x0c, 0x08}); // lea r9,[r8+r9]
                        a.mem(0x89, 9, 15, l.wait_idle_ticks, true);
                        a.add_mem_neutral(15, l.wait_idles, 1);
                        a.bytes({0x5a, 0x58}); // pop rdx; pop rax
                        a.bind(spent);
                    }
                };
                if (!ip16 && taken == nb->wait_cycle_delta && wait_cycle_idles(st, *nb)) {
                    a.byte(0x9c); // pushfq
                    a.mem(0x8b, 8, 15, l.wait_cycle_from); // mov r8d,[wait_cycle_from]
                    a.rr(0x39, 11, 8); // cmp r8d,r11d
                    const auto went_round = a.branch(0x4); // je
                    a.mem(0x8d, 8, 11, -static_cast<i64>(taken)); // lea r8d,[r11-taken]
                    a.mem(0x89, 8, 15, l.wait_cycle_from);
                    a.byte(0xe9); const auto done = a.code.size(); a.imm32(0);
                    a.bind(went_round);
                    park_tail(nb->modeled_sum + nb->wait_cycle_cost, nb->wait_cycle_window);
                    a.bind(done);
                    a.byte(0x9d); // popfq
                } else if (!ip16 && nb->wait_chain_role == 2 && taken == nb->wait_chain_head && wait_chain_idles(st, *nb)) {
                    a.byte(0x9c); // pushfq
                    a.mem(0x8b, 8, 15, l.wait_cycle_from); // mov r8d,[wait_cycle_from]
                    a.mem(0x8d, 9, 11, static_cast<i64>(nb->wait_chain_pred) - taken); // lea r9d,[r11-taken+pred]
                    a.rr(0x39, 9, 8); // cmp r8d,r9d
                    const auto went_round = a.branch(0x4); // je
                    a.mem(0x8d, 8, 11, -static_cast<i64>(taken)); // lea r8d,[r11-taken]
                    a.mem(0x89, 8, 15, l.wait_cycle_from);
                    a.byte(0xe9); const auto done = a.code.size(); a.imm32(0);
                    a.bind(went_round);
                    park_tail(nb->wait_chain_cost, nb->wait_chain_window);
                    a.bind(done);
                    a.byte(0x9d); // popfq
                } else if (relay_member) {
                    a.mem(0xc7, 0, 15, l.wait_cycle_from); a.imm32(0); // mov dword [wait_cycle_from],0
                }
                dispatch(checked_edge(taken));
            }
            if (branches || !relative) {
                for (const auto patch : not_taken) a.bind(patch);
                a.mem(0x8d, 11, 11, next);
                if (!ip16 && nb->wait_chain_role == 1 && wait_chain_idles(st, *nb)) {
                    a.byte(0x9c); // pushfq
                    a.mem(0x8b, 8, 15, l.wait_cycle_from); // mov r8d,[wait_cycle_from]
                    a.mem(0x8d, 9, 11, static_cast<i64>(nb->wait_chain_pred) - static_cast<i64>(next)); // lea r9d,[r11-next+pred]
                    a.rr(0x39, 9, 8); // cmp r8d,r9d
                    const auto stop = a.branch(0x5); // jne
                    a.mem(0x8d, 8, 11, -static_cast<i64>(next)); // lea r8d,[r11-next]
                    a.mem(0x89, 8, 15, l.wait_cycle_from);
                    a.byte(0xe9); const auto passed = a.code.size(); a.imm32(0);
                    a.bind(stop);
                    a.mem(0xc7, 0, 15, l.wait_cycle_from); a.imm32(0); // mov dword [wait_cycle_from],0
                    a.bind(passed);
                    a.byte(0x9d); // popfq
                } else if (relay_member) {
                    a.mem(0xc7, 0, 15, l.wait_cycle_from); a.imm32(0);
                }
                dispatch(sync_terminal || checked_edge(next));
            }
        }
        X64_PARA_PROFILE_AT(PM_PARA_COLD);
        if (!dues.empty() || !body_dues.empty()) {
            for (const auto patch : dues) a.bind(patch);
            for (const auto patch : body_dues) a.bind(body_base + patch);
            a.store8(l.vbe, 1);
            a.mem(0x8b, 14, 15, l.host_dispatch_forced_boundary, true); a.bytes({0x41, 0xff, 0xe6});
        }
        for (const auto &cp : region_checkpoints) {
            a.bind(body_base + cp.patch);
            a.mem(0x8d, 9, 11, cp.offset); a.mem(0x89, 9, 15, l.eip);
            a.store8(l.vbe, 1);
            a.mem(0x8b, 14, 15, l.host_dispatch_forced_boundary, true); a.bytes({0x41, 0xff, 0xe6});
        }
        if (service_boundary) {
            a.bind(service_exit); a.byte(0x9d);
            a.mem(0x8b, 14, 15, l.host_dispatch_forced_boundary, true); a.bytes({0x41, 0xff, 0xe6});
        }
        if (!helper_exits.empty()) {
            for (const auto patch : helper_exits) a.bind(body_base + patch);
            a.import_flags(l, l.native_pointer + NP_PARITY * sizeof(void *));
            a.store8(l.vbe, 1);
            a.mem(0x8b, 14, 15, l.host_dispatch_forced_boundary, true); a.bytes({0x41, 0xff, 0xe6});
        }
        for (const auto &exit : state_exits) {
            for (const auto patch : exit.patches) a.bind(body_base + patch);
            emit_note(a, exit.note);
            if (count_cycles) a.mem(0x8d, 13, 13, static_cast<i64>(exit.charge), true);
            if (exit.dynamic) a.mem(0x89, 10, 15, l.eip);
            else { a.mem(0x8d, 9, 11, exit.next); a.mem(0x89, 9, 15, l.eip); }
            if (exit.request) a.store8(l.para_request, exit.request);
            a.store8(l.vbe, 1);
            a.mem(0x8b, 14, 15, l.host_dispatch_forced_boundary, true); a.bytes({0x41, 0xff, 0xe6});
        }
        if (!tail_irq.empty()) {
            for (const auto patch : tail_irq) a.bind(patch);
            a.store8(l.para_request, 1); a.store8(l.vbe, 1);
            a.mem(0x8b, 14, 15, l.host_dispatch_forced_boundary, true); a.bytes({0x41, 0xff, 0xe6});
        }
        for (const auto &slow : rep_exits) {
            a.bind(body_base + slow.patch);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            a.add_mem_neutral(15, l.ccret, slow.retired, false);
#endif
            a.mem(0x8d, 14, 11, slow.next);
            const auto complete = a.count_branch(true);
            const auto compared = slow.condition >= 0 ? a.branch(slow.condition ^ 1) : 0;
            a.mem(0x8d, 14, 11, slow.offset); a.bind(complete);
            if (compared) a.bind(compared);
            a.mem(0x89, 14, 15, l.eip); a.store8(l.vbe, 1);
            a.mem(0x8b, 14, 15, l.host_dispatch_forced_boundary, true); a.bytes({0x41, 0xff, 0xe6});
        }
        const auto load_ci_owner = [&] {
            a.bytes({0x4c, 0x8b, 0x05}); // mov r8,[rip+disp32]
            a.imm32(static_cast<u32>(-16 - static_cast<i64>(a.code.size() + 4)));
        };
        if (mode_patch) {
            a.bind(mode_patch);
            a.mem(0x8b, 14, 15, l.host_dispatch_fallback, true); a.bytes({0x41, 0xff, 0xe6});
        }
        if (guard || !limit_patches.empty()) {
            if (guard) a.bind(guard_patch);
            for (const auto patch : limit_patches) a.bind(patch);
            load_ci_owner(); a.mem(0x89, 8, 15, l.nbci, true);
            a.mem(0x8b, 14, 15, l.host_dispatch_guard_handoff, true); a.bytes({0x41, 0xff, 0xe6});
        }
        for (const auto &slow : ci_exits) {
            for (auto patch : slow.patches) a.bind(body_base + patch);
            emit_note(a, slow.note);
            if (!slow.on_stack) a.byte(0x9c);
            a.bytes({0x41, 0x5a, 0xfc});
            auto seam_flags = slow.flags;
            seam_flags.flags_written = seam_flags.df_written = true;
            a.export_flags(l, seam_flags);
            a.mem(0x8d, 9, 11, slow.offset); a.mem(0x89, 9, 15, l.eip);
            a.mem(0x8b, 8, 15, l.cycles, true);
            a.mem(0x8d, 8, 8, slow.prefix, true); a.mem(0x89, 8, 15, l.cycles, true);
            load_ci_owner(); a.mem(0x89, 8, 15, l.nbci, true);
            a.mov_imm(8, slow.cell); a.mem(0x89, 8, 15, l.nbci_cell);
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
            {
                a.mem(0x89, 8, 15, l.settled_cells); a.add_mem(15, l.ccret, slow.cell, false);
            }
#endif
            a.mov_imm(8, slow.prefix); a.mem(0x89, 8, 15, l.settled_cycles);
            a.mov_imm(8, 0); a.mem(0x89, 8, 15, l.nbp, true); a.store8(l.bail1, 1);
            for (u32 n = 0; n < 8; ++n) {
                const auto r = body.pin(n);
                a.byte(0x48 | ((r >> 3) << 2) | (r >> 3)); a.byte(0x63); a.byte(0xc0 | ((r & 7) << 3) | (r & 7));
            }
            a.mov64(8, reinterpret_cast<u64>(&st->x64_canonical_resume));
            a.mem(0x8b, 14, 8, 0, true); a.bytes({0x41, 0xff, 0xe6});
        }
        const auto device_call = [&](u32 prefix_cycles, u32 bytes, u32 mode) {
            a.bytes({0x50, 0x51, 0x52, 0x41, 0x52, 0x41, 0x53}); // push rax,rcx,rdx,r10,r11
            a.bytes({0x49, 0x89, 0xe2, 0x48, 0x83, 0xe4, 0xf0}); // mov r10,rsp; and rsp,-16
            a.bytes({0x48, 0x81, 0xec}); a.imm32(160);
            a.bytes({0x4c, 0x89, 0x94, 0x24}); a.imm32(136); // mov [rsp+136],r10
            for (u32 x = 0; x < 6; ++x) { a.bytes({0xf3, 0x0f, 0x7f, static_cast<u8>(0x84 | (x << 3)), 0x24}); a.imm32(32 + x * 16); }
            a.bytes({0x0f, 0xae, 0x9c, 0x24}); a.imm32(128); // stmxcsr [rsp+128]
            a.bytes({0x41, 0x0f, 0xae, 0x97}); a.imm32(static_cast<u32>(l.c_mxcsr));
            a.materialize_clock(l);
            a.mem(0x8b, 8, 15, l.cycles, true); a.mem(0x89, 8, 15, l.fault_cycle_base, true);
            a.mem(0x8d, 8, 8, prefix_cycles, true); a.mem(0x89, 8, 15, l.cycles, true);
            a.bytes({0x4c, 0x89, 0xf9}); // mov rcx,r15
            a.bytes({0x66, 0x4c, 0x0f, 0x7e, 0xea}); // movq rdx,xmm13
            a.mov_imm(8, bytes); a.mov_imm(9, mode);
            a.mov64(10, reinterpret_cast<u64>(para_c_entry(&h_para_device)));
            a.bytes({0x41, 0xff, 0xd2}); // call r10
            a.mem(0x8b, 8, 15, l.cycles, true);
            a.mem(0x8d, 8, 8, -static_cast<i64>(prefix_cycles), true); a.mem(0x89, 8, 15, l.cycles, true);
            a.mem(0x8b, 8, 15, l.ccmc, true); a.mem(0x8b, 13, 8, 0, true);
            a.mem(0x2b, 13, 15, l.ccdl, true);
            a.bytes({0x0f, 0xae, 0x94, 0x24}); a.imm32(128); // ldmxcsr [rsp+128]
            for (u32 x = 0; x < 6; ++x) { a.bytes({0xf3, 0x0f, 0x6f, static_cast<u8>(0x84 | (x << 3)), 0x24}); a.imm32(32 + x * 16); }
            a.bytes({0x48, 0x8b, 0xa4, 0x24}); a.imm32(136); // mov rsp,[rsp+136]
            a.bytes({0x49, 0x89, 0xc1}); // mov r9,rax
            a.bytes({0x41, 0x5b, 0x41, 0x5a, 0x5a, 0x59, 0x58}); // pop r11,r10,rdx,rcx,rax
        };
        const auto device_raw = [&]() -> size_t { // bt r9,63; jc
            a.bytes({0x49, 0x0f, 0xba, 0xe1, 63}); return a.branch(2);
        };
        for (const auto &slow : device_accesses) {
            a.bind(body_base + slow.patch);
            const auto back = [&](size_t to) {
                a.byte(0xe9);
                a.imm32(static_cast<u32>(static_cast<i64>(body_base + to) - static_cast<i64>(a.code.size() + 4)));
            };
            X86::host_fault::access op{};
            if (slow.write) {
                std::uint64_t probe_regs[16];
                for (u32 r = 0; r < 16; ++r) probe_regs[r] = r == 8 ? 0 : 0x10000ull * (r + 1);
                if (!X86::host_fault::decode_x64_access(body.code.data() + slow.access, probe_regs, 0, nullptr, op) ||
                   op.kind == X86::host_fault::access::form::string || op.address || op.size != slow.bytes ||
                   op.mask != 0xffffu) {
                    back(slow.access);
                    continue;
                }
            }
            const bool store = slow.write && op.kind == X86::host_fault::access::form::store;
            const bool commit = slow.write && op.kind != X86::host_fault::access::form::load;
            std::vector<size_t> raw;
            a.bytes({0x9c, 0xfc}); // pushfq; cld for C
            const auto arm_enter = [&] {if (st->real_ts)x64::ts_border_enter(a,l.guest_ts); };
            const auto arm_leave = [&] {if (st->real_ts)x64::ts_border_leave(a,l.guest_ts); };
            arm_enter();
            if (slow.write) a.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xf9, 0x4d, 0x29, 0xc8}); // movq r9,xmm15; sub r8,r9
            else a.bytes({0x4d, 0x29, 0xf0}); // sub r8,r14
            a.bytes({0x66, 0x4d, 0x0f, 0x6e, 0xe8}); // movq xmm13,r8
            a.mem(0x8b, 9, 15, l.hflags, true);
            a.bytes({0x4d, 0x85, 0xc9}); const size_t no_table = a.branch(4);
            a.bytes({0x41, 0xc1, 0xe8, 12}); // shr r8d,12
            a.bytes({0x43, 0x80, 0x3c, 0x01, 0x00}); // cmp byte [r9+r8],0
            raw.push_back(a.branch(5));
            a.bind(no_table);
            if (!slow.write && slow.bytes == 4) {
                a.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xe8}); // movq r8,xmm13
                a.mem(0x3b, 8, 15, l.getter_linear); // cmp r8d,[r15+linear]
                const auto calls = a.branch(5);
                a.mem(0x8b, 8, 15, l.getter_word, true);
                a.mem(0x8b, 9, 15, l.getter_zero);
                a.bytes({0x41, 0x83, 0x38, 0x00}); // cmp dword [r8],0
                a.bytes({0x45, 0x0f, 0x45, 0x8f}); a.imm32(static_cast<u32>(l.getter_nonzero)); // cmovne r9d,[r15+nonzero]
                a.mem(0x89, 9, 15, l.device_value, true);
                a.mem(0x8d, 8, 15, l.device_value, true); // lea r8,[r15+value]
                arm_leave();
                a.byte(0x9d); back(slow.access); // popfq
                a.bind(calls);
            }
            if (!store) {
                device_call(slow.prefix, slow.bytes, slow.write ? 1 : 0);
                raw.push_back(device_raw());
                a.mem(0x89, 9, 15, l.device_value, true);
            }
            a.mem(0x8d, 8, 15, l.device_value, true); // lea r8,[r15+value]
            arm_leave();
            if (!slow.write) {
                a.byte(0x9d); back(slow.access); // popfq
            } else {
                a.byte(0x9d);
                a.code.insert(a.code.end(), body.code.begin() + slow.access,
                              body.code.begin() + slow.access + op.length);
                a.bytes({0x9c, 0xfc}); // cld for C
                arm_enter();
                if (commit) {
                    device_call(slow.prefix, slow.bytes, store ? 2 : 3);
                    if (store) raw.push_back(device_raw());
                }
                arm_leave();
                a.byte(0x9d); back(slow.access + op.length);
            }
            for (const auto patch : raw) a.bind(patch);
            a.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xe8}); // movq r8,xmm13
            if (slow.write) a.bytes({0x66, 0x4d, 0x0f, 0x7e, 0xf9, 0x4f, 0x8d, 0x04, 0x08});
            else a.bytes({0x4f, 0x8d, 0x04, 0x30}); // lea r8,[r8+r14]
            arm_leave();
            a.byte(0x9d); back(slow.access);
        }
        auto *entry = _MIR_publish_thunk(mc, a.code.data(), a.code.size());
        if (!entry) abort();
        if constexpr (C::hot_slow)
            initialize_dispatch_prefix(mc, entry, __atomic_load_n(&nb->host_dispatch_owner_cell.owner,
                                       __ATOMIC_ACQUIRE), &C::cached_block_native_prefix_entry);
        nb->async_entry = nb->machine_code = nb->para_body = entry;
        nb->machine_code_len = nb->para_bytes = a.code.size();
#undef X64_PARA_PROFILE_AT
        note_code(st, entry, ctx_index, a.code.size());
#if defined(PC_CI_RUNTIME_PROFILES)
        nb->profile_markers = std::move(profile_spans);
        record_profile_block(st, nb, ctx_index);
#endif
        nb->para_reject_reason = 0;
        st->para_compiles.fetch_add(1, std::memory_order_relaxed);
        return true;
#else
        return false;
#endif
    }
