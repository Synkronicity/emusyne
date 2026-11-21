    static MIR_reg_t emit_cond(ectx &e, u8 cc) {
        const x86_mir_layout *L = e.L;
#if X86_JIT_FLAG_NZCV
        if (e.nzcv_pending && e.pstate_live) {
            MIR_insn_code_t native{};
            bool direct = true;
            switch ((cc >> 1) & 7) {
                case 0: native = MIR_PSTATE_O; break;
                case 1: native = e.pstate_sub ? MIR_PSTATE_NC : MIR_PSTATE_C; break;
                case 2: native = MIR_PSTATE_Z; break;
                case 3:
                    // SUB/CMP's x86 below-or-equal is ARM LS because ARM C is no-borrow.
                    if (e.pstate_sub) native = MIR_PSTATE_LS;
                    else direct = false; // ADD's C|Z has no single AArch64 condition code
                    break;
                case 4: native = MIR_PSTATE_S; break;
                case 5: direct = false; break;
                case 6: native = MIR_PSTATE_L; break;
                default: native = MIR_PSTATE_LE; break;
            }
            if (direct) {
                e.put(MIR_new_insn(e.mc, native, e.r(e.t0), e.r(e.freg[2])));
#if defined(PC_CI_RUNTIME_PROFILES)
                e.flag_census_bump(&e.st->sc_nzcv_pstate_bool);
#endif
                if (cc & 1) e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.i(1));
#if !X86_JIT_NZCV_CFG
                e.commit_deferred_nzcv(ectx::NZR_COND);
#endif
                return e.t0;
            }
        }
#endif
        switch ((cc >> 1) & 7) {
            case 0: e.ldf(L->f_of, e.t0); break;
            case 1: e.ldf(L->f_cf, e.t0); break;
            case 2: e.ldf(L->f_zf, e.t0); break;
            case 3:
                e.ldf(L->f_cf, e.t0);
                e.ldf(L->f_zf, e.t5);
                e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t5));
                break;
            case 4: e.ldf(L->f_sf, e.t0); break;
            case 5:
                e.ldf(L->f_pf, e.t0);
#if !X86_JIT_FLAG_NZCV
                e.e2(MIR_MOV, e.r(e.t5), e.m(MIR_T_I64,
                                             L->native_pointer + NP_PARITY * sizeof(void *), e.cpu));
                e.e3(MIR_ADD, e.r(e.t5), e.r(e.t5), e.r(e.t0));
                e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U8, 0, e.t5));
#endif
                break;
            case 6:
                e.ldf(L->f_sf, e.t0);
                e.ldf(L->f_of, e.t5);
                e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.r(e.t5));
                break;
            default:
                e.ldf(L->f_sf, e.t0);
                e.ldf(L->f_of, e.t5);
                e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.r(e.t5));
                e.ldf(L->f_zf, e.t5);
                e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(e.t5));
                break;
        }
        if (cc & 1) e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.i(1));
        return e.t0;
    }

    static void emit_cond_branch(ectx &e, u8 cc, MIR_label_t taken) {
#if X86_JIT_FLAG_NZCV
        if (e.nzcv_pending && e.pstate_live) {
            MIR_insn_code_t branch{};
            bool direct = true;
            const bool inv = cc & 1;
            switch ((cc >> 1) & 7) {
                case 0: branch = inv ? MIR_PSTATE_BVC : MIR_PSTATE_BVS; break;
                case 1:
                    if (e.pstate_sub) branch = inv ? MIR_PSTATE_BCS : MIR_PSTATE_BCC;
                    else branch = inv ? MIR_PSTATE_BCC : MIR_PSTATE_BCS;
                    break;
                case 2: branch = inv ? MIR_PSTATE_BNE : MIR_PSTATE_BEQ; break;
                case 3:
                    if (e.pstate_sub) branch = inv ? MIR_PSTATE_BHI : MIR_PSTATE_BLS;
                    else direct = false;
                    break;
                case 4: branch = inv ? MIR_PSTATE_BPL : MIR_PSTATE_BMI; break;
                case 5: direct = false; break;
                case 6: branch = inv ? MIR_PSTATE_BGE : MIR_PSTATE_BLT; break;
                default: branch = inv ? MIR_PSTATE_BGT : MIR_PSTATE_BLE; break;
            }
            if (direct) {
#if defined(PC_CI_RUNTIME_PROFILES)
                e.flag_census_bump(&e.st->sc_nzcv_pstate_branch);
#endif
                MIR_insn_t bi = MIR_new_insn(e.mc, branch, MIR_new_label_op(e.mc, taken),
                                             e.r(e.freg[2]));
                e.put_branch(bi, taken);
                return;
            }
        }
        e.commit_deferred_nzcv(ectx::NZR_COND);
        MIR_insn_code_t packed{};
        bool packed_direct = true;
        const bool inv = cc & 1;
        switch ((cc >> 1) & 7) {
            case 0: packed = inv ? MIR_NZCV_BVC : MIR_NZCV_BVS; break;
            case 1: packed = inv ? MIR_NZCV_BCC : MIR_NZCV_BCS; break;
            case 2: packed = inv ? MIR_NZCV_BNE : MIR_NZCV_BEQ; break;
            case 4: packed = inv ? MIR_NZCV_BPL : MIR_NZCV_BMI; break;
            default: packed_direct = false; break;
        }
        if (packed_direct) {
#if defined(PC_CI_RUNTIME_PROFILES)
            e.flag_census_bump(&e.st->sc_nzcv_packed_branch);
#endif
            MIR_insn_t bi = MIR_new_insn(e.mc, packed, MIR_new_label_op(e.mc, taken),
                                         e.r(e.freg[0]));
            e.put_branch(bi, taken);
            return;
        }
#endif
        const MIR_reg_t cond = emit_cond(e, cc);
        MIR_insn_t bi = MIR_new_insn(e.mc, MIR_BT, MIR_new_label_op(e.mc, taken), e.r(cond));
        e.put_branch(bi, taken);
    }

    static u32 ea_seg(const cell_t &c) {
        return c.seg_override < 0 ? static_cast<u32>(c.ea.default_seg)
                                  : static_cast<u32>(c.seg_override);
    }

    static MIR_reg_t emit_ea(ectx &e, const cell_t &c) {
        const i64 displacement = static_cast<i64>(c.ea.displacement);
        bool started = false;
        if (c.ea.base != 0xFF) {
            e.e2(MIR_MOV, e.r(e.tea), e.r(e.GR(c.ea.base)));
            started = true;
        }
        if (c.ea.index != 0xFF) {
            const MIR_reg_t scaled = started ? e.t0 : e.tea;
            if (c.ea.scale) e.e3(MIR_LSHS, e.r(scaled), e.r(e.GR(c.ea.index)), e.i(c.ea.scale));
            else e.e2(MIR_MOV, e.r(scaled), e.r(e.GR(c.ea.index)));
            if (started) e.e3(MIR_ADDS, e.r(e.tea), e.r(e.tea), e.r(e.t0));
            started = true;
        }
        if (!started) e.e2(MIR_MOV, e.r(e.tea), e.i(displacement));
        else if (displacement) e.e3(MIR_ADDS, e.r(e.tea), e.r(e.tea), e.i(displacement));
        if (!c.ea.address32) e.e2(MIR_UEXT16, e.r(e.tea), e.r(e.tea));
        return e.tea;
    }

    // Target checks precede CALL/RET stack commits: exception delivery retains its original EIP
    // and register image.
    static void check_code_target(ectx &e, MIR_reg_t target) {
        if ((e.snap & C::NSM_CS4G) && !e.cs_pin_bit) { e.req |= C::NSM_CS4G; return; }
        MIR_label_t valid = e.lab();
        e.e2(MIR_MOV, e.r(e.t0), e.m(MIR_T_U32, e.sgd(SEG_CS, e.L->sg_limit), e.cpu));
        e.br(MIR_UBLE, valid, e.r(target), e.r(e.t0));
        ectx cold = e;
        emit_indexed_ci_bail(cold, e.nb, e.k);
        e.cfg_reachable = false;
        e.place(valid);
    }

    static void branch_target(ectx &e, MIR_reg_t dst, i64 delta) {
        e.e3(MIR_ADD, e.r(dst), e.r(e.veip), e.i(delta));
        if (!e.cell().osize32 || !(e.snap & (C::NSM_FLAT0 << SEG_CS)))
            e.e2(e.cell().osize32 ? MIR_UEXT32 : MIR_UEXT16, e.r(dst), e.r(dst));
        if (!e.cs_pin_bit) check_code_target(e, dst);
    }

    static void store_eip(ectx &e, i64 delta, bool branch = false) {
        if (branch) branch_target(e, e.t5, delta);
        else {
            e.e3(MIR_ADD, e.r(e.t5), e.r(e.veip), e.i(delta));
            if (!(e.snap & (C::NSM_FLAT0 << SEG_CS)))
                e.e2(MIR_UEXT32, e.r(e.t5), e.r(e.t5));
        }
#if X86_JIT_PC_RESIDENT
        e.e2(MIR_UEXT32, e.r(e.gpc), e.r(e.t5));
#else
        if (e.nb->region) e.e2(MIR_MOV, e.r(e.region_pc), e.r(e.t5));
        else e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(e.t5));
#endif
        e.did_eip = true;
    }

    static void store_eip_reg(ectx &e, MIR_reg_t v) {
#if X86_JIT_PC_RESIDENT
        e.e2(MIR_UEXT32, e.r(e.gpc), e.r(v));
#else
        if (e.nb->region) e.e2(MIR_MOV, e.r(e.region_pc), e.r(v));
        else e.e2(MIR_MOV, e.m(MIR_T_I32, e.L->eip, e.cpu), e.r(v));
#endif
        e.did_eip = true;
    }

    static void sx32(ectx &e, MIR_reg_t v) { e.e2(MIR_EXT32, e.r(v), e.r(v)); }

    static void load_reg_operand(ectx &e, u32 idx, u32 bits, MIR_reg_t dst) {
        if (bits == 8) e.get8(idx, dst);
        else if (bits == 16) e.get16(idx, dst);
        else e.e2(MIR_MOV, e.r(dst), e.r(e.GR(idx)));
    }

    static void store_reg_operand(ectx &e, u32 idx, u32 bits, MIR_reg_t src) {
        if (bits == 8) e.set8(idx, src);
        else if (bits == 16) e.set16(idx, src);
        else e.set32(idx, src);
    }

    static i64 imm_for(const cell_t &c, u32 bits) { // grp1/ALU immediate with 83's sign-extension
        const u32 v = c.immediate0;
        if (c.opcode == 0x83)
            return bits == 32 ? static_cast<i64>(static_cast<i32>(static_cast<i8>(v)))
                              : static_cast<i64>(static_cast<u16>(static_cast<i16>(static_cast<i8>(v))));
        if (bits == 32) return static_cast<i64>(static_cast<i32>(v));
        if (bits == 16) return static_cast<i64>(v & 0xFFFF);
        return static_cast<i64>(v & 0xFF);
    }
