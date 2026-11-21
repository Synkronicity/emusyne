    static void sse_finite_lane(ectx &e, MIR_reg_t bits, MIR_label_t rare) {
        const auto normal = e.lab();
        e.e3(MIR_AND, e.r(e.t0), e.r(bits), e.i(0x7f800000));
        e.br(MIR_BEQ, rare, e.r(e.t0), e.i(0x7f800000));
        e.br(MIR_BNE, normal, e.r(e.t0), e.i(0));
        e.e3(MIR_AND, e.r(e.t0), e.r(bits), e.i(0x7fffff));
        e.br(MIR_BNE, rare, e.r(e.t0), e.i(0));
        e.place(normal);
    }

    // From finite operands only overflow makes an infinity; a division by zero raised ZE. A masked
    // overflow's result is infinity or the largest normal, as MXCSR.RC says, with OE and PE.
    static void sse_overflow_lane(ectx &e, MIR_reg_t bits, MIR_label_t rare) {
        const auto infinite = e.lab();
        e.e3(MIR_AND, e.r(e.t0), e.r(bits), e.i(0x7fffffff));
        e.br(MIR_BEQ, infinite, e.r(e.t0), e.i(0x7f800000));
        sse_finite_lane(e, bits, rare);
        e.place(infinite);
    }

    static void sse_magnitude_below(ectx &e, u32 k) {
        e.e3(MIR_SUB, e.r(e.t1), e.r(e.t0), e.i(k));
        e.e3(MIR_URSH, e.r(e.t1), e.r(e.t1), e.i(63));
    }

    // A denormal operand sets DE; Katmai has no DAZ.
    static void sse_operand_lane(ectx &e, MIR_reg_t bits, MIR_label_t rare, MIR_reg_t denormals) {
        const auto done = e.lab();
        e.e3(MIR_AND, e.r(e.t0), e.r(bits), e.i(0x7fffffff));
        sse_magnitude_below(e, 0x7f800001);
        e.br(MIR_BEQ, rare, e.r(e.t1), e.i(0)); // a NaN
        sse_magnitude_below(e, 0x00800000);
        e.br(MIR_BEQ, done, e.r(e.t1), e.i(0)); // normal or infinite
        e.br(MIR_BEQ, done, e.r(e.t0), e.i(0)); // zero
        e.e2(MIR_MOV, e.r(denormals), e.i(0x02));
        e.place(done);
    }

    // The smallest normal, rounded up from a tiny value, is where the host's tininess, before
    // rounding, and SoftFloat's, after, disagree on UE.
    static void sse_result_lane(ectx &e, MIR_reg_t bits, MIR_label_t rare, MIR_reg_t tiny,
                                MIR_reg_t minimum) {
        const auto normal = e.lab(), done = e.lab();
        e.e3(MIR_AND, e.r(e.t0), e.r(bits), e.i(0x7fffffff));
        sse_magnitude_below(e, 0x7f800001);
        e.br(MIR_BEQ, rare, e.r(e.t1), e.i(0)); // a NaN
        sse_magnitude_below(e, 0x00800000);
        e.br(MIR_BEQ, normal, e.r(e.t1), e.i(0));
        e.br(MIR_BEQ, done, e.r(e.t0), e.i(0)); // zero
        e.e2(MIR_MOV, e.r(tiny), e.i(1));
        e.jmp(done);
        e.place(normal);
        e.e3(MIR_XOR, e.r(e.t1), e.r(e.t0), e.i(0x00800000));
        e.br(MIR_BNE, done, e.r(e.t1), e.i(0));
        e.e2(MIR_MOV, e.r(minimum), e.i(1)); // the smallest normal
        e.place(done);
    }

    // Under FTZ and a masked UM: a subnormal result flushed to a signed zero with UE and PE.
    static void sse_arith_status(ectx &e, MIR_reg_t control, MIR_reg_t flags, MIR_reg_t denormals,
                                 MIR_reg_t tiny, MIR_reg_t minimum, std::array<MIR_reg_t, 4> &lanes,
                                 u32 count, MIR_label_t rare) {
        e.e3(MIR_OR, e.r(flags), e.r(flags), e.r(denormals));
        e.e3(MIR_URSH, e.r(e.t1), e.r(flags), e.i(4)); // UE
        e.e3(MIR_AND, e.r(e.t1), e.r(e.t1), e.r(minimum));
        e.br(MIR_BNE, rare, e.r(e.t1), e.i(0));
        const auto settled = e.lab();
        e.br(MIR_BEQ, settled, e.r(tiny), e.i(0));
        e.e3(MIR_AND, e.r(e.t0), e.r(control), e.i(0x0800));
        e.br(MIR_BEQ, rare, e.r(e.t0), e.i(0)); // UM unmasked
        e.e3(MIR_AND, e.r(e.t0), e.r(control), e.i(0x8000));
        e.br(MIR_BEQ, settled, e.r(e.t0), e.i(0)); // no FTZ
        for (u32 n = 0; n < count; ++n) {
            const auto keep = e.lab();
            e.e3(MIR_AND, e.r(e.t0), e.r(lanes[n]), e.i(0x7fffffff));
            e.br(MIR_BEQ, keep, e.r(e.t0), e.i(0));
            sse_magnitude_below(e, 0x00800000);
            e.br(MIR_BEQ, keep, e.r(e.t1), e.i(0));
            e.e3(MIR_AND, e.r(lanes[n]), e.r(lanes[n]), e.i(0x80000000ll));
            e.e3(MIR_OR, e.r(flags), e.r(flags), e.i(0x30)); // UE|PE
            e.place(keep);
        }
        e.place(settled);
    }

    static MIR_reg_t sse_fp_lane(ectx &e, MIR_insn_code_t op, MIR_reg_t a, MIR_reg_t b,
                                 MIR_reg_t control, MIR_reg_t flags, u32 lane) {
        const auto packed = sse_reg(e, "fp_packed", lane), result = sse_reg(e, "fp_result", lane);
        e.put(MIR_new_insn(e.mc, op, e.r(packed), e.r(a), e.r(b), e.r(control)));
        e.e2(MIR_UEXT32, e.r(result), e.r(packed));
        e.e3(MIR_URSH, e.r(e.t0), e.r(packed), e.i(32));
        e.e3(MIR_OR, e.r(flags), e.r(flags), e.r(e.t0));
        return result;
    }

    static std::array<MIR_reg_t, 4> sse_fp_vector(ectx &e, MIR_insn_code_t op,
            const std::array<MIR_reg_t, 4> &a, const std::array<MIR_reg_t, 4> &b,
            MIR_reg_t control, MIR_reg_t flags) {
        std::array<MIR_reg_t, 4> inputs{}, result{};
        std::array<MIR_reg_t, 2> halves{};
        const bool unary = op == MIR_F32X4SQRT || op == MIR_F32X4RCP || op == MIR_F32X4RSQRT;
        for (u32 n = 0; n < (unary ? 2u : 4u); ++n) {
            const auto &lanes = n < 2 ? a : b;
            const u32 low = (n & 1) * 2;
            inputs[n] = sse_reg(e, "fp_vector_input", n);
            e.e3(MIR_LSH, e.r(inputs[n]), e.r(lanes[low + 1]), e.i(32));
            e.e3(MIR_OR, e.r(inputs[n]), e.r(inputs[n]), e.r(lanes[low]));
        }
        for (u32 n = 0; n < 2; ++n) halves[n] = sse_reg(e, "fp_vector_half", n);
        MIR_op_t operands[8] = {e.r(halves[0]), e.r(halves[1]), e.r(flags)};
        const u32 ninputs = unary ? 2 : 4;
        for (u32 n = 0; n < ninputs; ++n) operands[3 + n] = e.r(inputs[n]);
        operands[3 + ninputs] = e.r(control);
        e.put(MIR_new_insn_arr(e.mc, op, 4 + ninputs, operands));
        for (u32 n = 0; n < 4; ++n) {
            result[n] = sse_reg(e, "fp_result", n);
            if (n & 1) e.e3(MIR_URSH, e.r(result[n]), e.r(halves[n / 2]), e.i(32));
            else e.e2(MIR_UEXT32, e.r(result[n]), e.r(halves[n / 2]));
        }
        return result;
    }

    static std::array<MIR_reg_t, 2> sse_fp_pair(ectx &e, MIR_insn_code_t op,
            MIR_reg_t source, MIR_reg_t control, MIR_reg_t flags) {
        const auto packed = sse_reg(e, "fp_pair_result");
        std::array<MIR_reg_t, 2> lanes = {sse_reg(e, "fp_result", 0), sse_reg(e, "fp_result", 1)};
        e.put(MIR_new_insn(e.mc, op, e.r(packed), e.r(flags), e.r(source), e.r(control)));
        e.e2(MIR_UEXT32, e.r(lanes[0]), e.r(packed));
        e.e3(MIR_URSH, e.r(lanes[1]), e.r(packed), e.i(32));
        return lanes;
    }

    // The host FPCR holds MXCSR.RC, MXCSR.PE is set and masked, every input is zero or normal and
    // every result normal with an exponent of 2 or more, or an exact zero. Then the host's
    // arithmetic is the instruction's, nothing else in MXCSR changes.
    static void sse_fast_input(ectx &e, MIR_reg_t bits, MIR_reg_t bad, u32 id, u32 below = 0x7f800000) {
        const auto x = sse_reg(e, "fast_in_x", id), t = sse_reg(e, "fast_in_t", id);
        e.e3(MIR_AND, e.r(x), e.r(bits), e.i(0x7fffffff));
        e.e3(MIR_SUB, e.r(t), e.r(x), e.i(0x00800000));
        e.e3(MIR_ULT, e.r(t), e.r(t), e.i(static_cast<i64>(below) - 0x00800000)); // normal and below the bound
        e.e3(MIR_EQ, e.r(x), e.r(x), e.i(0));
        e.e3(MIR_OR, e.r(t), e.r(t), e.r(x));
        e.e3(MIR_XOR, e.r(t), e.r(t), e.i(1));
        e.e3(MIR_OR, e.r(bad), e.r(bad), e.r(t));
    }

    // An overflow under a directed RC gives FLT_MAX. An exponent of 2 or more: no underflow, before
    // or after rounding. Zero: exact for add, sub and sqrt; for mul only with a zero input, for div
    // only with a zero dividend.
    static void sse_fast_result(ectx &e, MIR_reg_t bits, MIR_reg_t zero_ok, MIR_reg_t bad, u32 id) {
        const auto x = sse_reg(e, "fast_out_x", id), t = sse_reg(e, "fast_out_t", id);
        e.e3(MIR_AND, e.r(x), e.r(bits), e.i(0x7fffffff));
        e.e3(MIR_SUB, e.r(t), e.r(x), e.i(0x01000000));
        e.e3(MIR_ULT, e.r(t), e.r(t), e.i(0x7f7fffff - 0x01000000));
        e.e3(MIR_EQ, e.r(x), e.r(x), e.i(0));
        if (zero_ok != MIR_NON_VAR) e.e3(MIR_AND, e.r(x), e.r(x), e.r(zero_ok));
        e.e3(MIR_OR, e.r(t), e.r(t), e.r(x));
        e.e3(MIR_XOR, e.r(t), e.r(t), e.i(1));
        e.e3(MIR_OR, e.r(bad), e.r(bad), e.r(t));
    }

    static void sse_lane_bits(ectx &e, MIR_reg_t to, u32 n, u32 lane) {
#if defined(__aarch64__)
        if (e.xmm_valid[n & 7]) {
            e.put(MIR_new_insn(e.mc, MIR_VEXT32, e.r(to), e.r(e.xmm_v[n & 7]), e.i(lane)));
            return;
        }
#endif
        e.e2(MIR_MOV, e.r(to), e.m(MIR_T_U32, e.L->xmm + (n & 7) * 16 + lane * 4, e.cpu));
    }

    static MIR_reg_t sse_fast_zero(ectx &e, MIR_reg_t bits, u32 id) {
        const auto z = sse_reg(e, "fast_zero", id);
        e.e3(MIR_AND, e.r(z), e.r(bits), e.i(0x7fffffff));
        e.e3(MIR_EQ, e.r(z), e.r(z), e.i(0));
        return z;
    }

    static bool sse_fp_fast(ectx &e, const cell_t &c, MIR_label_t slow, std::array<MIR_reg_t, 4> &out) {
        const u8 op = c.opcode2;
        const u32 reg = (c.modrm >> 3) & 7, rm = c.modrm & 7;
        const bool scalar = c.rep == 0xf3;
        const bool arith = scalar && (op == 0x51 || op == 0x58 || op == 0x59 || op == 0x5c || op == 0x5e);
        const bool estimate = scalar && (op == 0x52 || op == 0x53);
        const bool from_int = op == 0x2a, to_int = op == 0x2c || op == 0x2d;
        if (!arith && !estimate && !from_int && !to_int) return false;
        const u32 count = scalar ? 1 : 2;
        const auto control = sse_reg(e, "fast_mxcsr");
        e.e2(MIR_MOV, e.r(control), e.m(MIR_T_U32, e.L->mxcsr, e.cpu));
        std::array<MIR_reg_t, 4> dst{}, src{};
        if (arith && op != 0x51) {
            dst[0] = sse_reg(e, "fast_lhs");
            sse_lane_bits(e, dst[0], reg, 0);
        }
        for (u32 n = 0; n < count; ++n) src[n] = sse_reg(e, "fast_source", n);
        if (op == 0x2a && scalar) {
            if (c.ea.is_reg) e.e2(MIR_UEXT32, e.r(src[0]), e.r(e.GR(rm)));
            else { const auto address = sse_address(e, c, "fast_address"); mem_read(e, ea_seg(c), address, 4, src[0], SK_CACHED); }
        } else if (c.ea.is_reg && op != 0x2a) {
            for (u32 n = 0; n < count; ++n) sse_lane_bits(e, src[n], rm, n);
        } else {
            // An MMX source (CVTPI2PS), or a memory source of one or two lanes.
            const auto bits = sse_reg(e, "fast_bits");
            if (c.ea.is_reg) e.e2(MIR_MOV, e.r(bits), e.r(mmx_peek_bits(e, rm, "fast_mmx_peek")));
            else { const auto address = sse_address(e, c, "fast_address"); mem_read(e, ea_seg(c), address, count * 4, bits, SK_CACHED); }
            e.e2(MIR_UEXT32, e.r(src[0]), e.r(bits));
            if (count > 1) e.e3(MIR_URSH, e.r(src[1]), e.r(bits), e.i(32));
        }
        const auto bad = sse_reg(e, "fast_bad");
        if (estimate) {
            // RCPSS/RSQRTSS: whatever MXCSR.RC, no flags.
            const auto applied = sse_reg(e, "fast_applied");
            e.e2(MIR_MOV, e.r(bad), e.m(MIR_T_U8, e.L->fhost_rounding_applied, e.cpu));
            e.e2(MIR_MOV, e.r(applied), e.m(MIR_T_U8, e.L->fhost_control_valid, e.cpu));
            e.e3(MIR_XOR, e.r(applied), e.r(applied), e.i(1));
            e.e3(MIR_OR, e.r(bad), e.r(bad), e.r(applied));
        } else {
            // MXCSR.PE set and PM masked
            e.e3(MIR_AND, e.r(bad), e.r(control), e.i(0x1020));
            e.e3(MIR_XOR, e.r(bad), e.r(bad), e.i(0x1020));
        }
        if (arith || from_int) {
            const auto applied = sse_reg(e, "fast_applied"), rc = sse_reg(e, "fast_rc");
            e.e3(MIR_URSH, e.r(rc), e.r(control), e.i(13));
            e.e3(MIR_AND, e.r(rc), e.r(rc), e.i(3));
            e.e2(MIR_MOV, e.r(applied), e.m(MIR_T_U8, e.L->fhost_rounding_applied, e.cpu));
            e.e3(MIR_XOR, e.r(rc), e.r(rc), e.r(applied));
            e.e3(MIR_OR, e.r(bad), e.r(bad), e.r(rc));
            e.e2(MIR_MOV, e.r(applied), e.m(MIR_T_U8, e.L->fhost_control_valid, e.cpu));
            e.e3(MIR_XOR, e.r(applied), e.r(applied), e.i(1));
            e.e3(MIR_OR, e.r(bad), e.r(bad), e.r(applied));
        } else if (op == 0x2d) {
            const auto rc = sse_reg(e, "fast_rc");
            e.e3(MIR_AND, e.r(rc), e.r(control), e.i(0x6000));
            e.e3(MIR_OR, e.r(bad), e.r(bad), e.r(rc));
        }
        for (u32 n = 0; n < count; ++n) {
            const auto result = sse_reg(e, "fast_result", n);
            if (estimate) {
                const auto b = sse_reg(e, "fast_b", n, MIR_T_F), r = sse_reg(e, "fast_r", n, MIR_T_F);
                const auto one = sse_reg(e, "fast_one", n, MIR_T_F), bits = sse_reg(e, "fast_one_bits", n);
                sse_fast_input(e, src[n], bad, n * 2);
                e.e2(MIR_I2FB, e.r(b), e.r(src[n]));
                if (op == 0x52) e.e2(MIR_FSQRT, e.r(b), e.r(b)); // RSQRTSS
                e.e2(MIR_MOV, e.r(bits), e.i(0x3f800000));
                e.e2(MIR_I2FB, e.r(one), e.r(bits));
                e.e3(MIR_FDIV, e.r(r), e.r(one), e.r(b));
                e.e2(MIR_F2IB, e.r(result), e.r(r));
                sse_fast_result(e, result, MIR_NON_VAR, bad, n);
            } else if (arith) {
                const bool unary = op == 0x51;
                const auto a = sse_reg(e, "fast_a", n, MIR_T_F), b = sse_reg(e, "fast_b", n, MIR_T_F);
                const auto r = sse_reg(e, "fast_r", n, MIR_T_F);
                sse_fast_input(e, src[n], bad, n * 2);
                e.e2(MIR_I2FB, e.r(b), e.r(src[n]));
                if (unary) e.e2(MIR_FSQRT, e.r(r), e.r(b));
                else {
                    sse_fast_input(e, dst[n], bad, n * 2 + 1);
                    e.e2(MIR_I2FB, e.r(a), e.r(dst[n]));
                    e.e3(op == 0x58 ? MIR_FADD : op == 0x59 ? MIR_FMUL : op == 0x5c                    ? MIR_FSUB : MIR_FDIV, e.r(r), e.r(a), e.r(b));
                }
                e.e2(MIR_F2IB, e.r(result), e.r(r));
                MIR_reg_t zero_ok = MIR_NON_VAR;
                if (op == 0x59) {
                    zero_ok = sse_fast_zero(e, dst[n], n * 2);
                    const auto zb = sse_fast_zero(e, src[n], n * 2 + 1);
                    e.e3(MIR_OR, e.r(zero_ok), e.r(zero_ok), e.r(zb));
                } else if (op == 0x5e) zero_ok = sse_fast_zero(e, dst[n], n * 2);
                sse_fast_result(e, result, zero_ok, bad, n);
            } else if (from_int) {
                // A signed int32 lane: zero or normal under every RC, inexact only (PE).
                const auto f = sse_reg(e, "fast_f", n, MIR_T_F);
                e.e2(MIR_EXT32, e.r(result), e.r(src[n]));
                e.e2(MIR_I2F, e.r(f), e.r(result));
                e.e2(MIR_F2IB, e.r(result), e.r(f));
            } else {
                // A float to int32 lane: zero or normal below 2^31 in magnitude, so in range after
                // rounding or truncation; inexact only (PE).
                const auto f = sse_reg(e, "fast_f", n, MIR_T_F);
                sse_fast_input(e, src[n], bad, n, 0x4f000000);
                e.e2(MIR_I2FB, e.r(f), e.r(src[n]));
                if (op == 0x2d) e.e2(MIR_FROUNDN, e.r(f), e.r(f));
                e.e2(MIR_F2I, e.r(result), e.r(f));
                e.e2(MIR_UEXT32, e.r(result), e.r(result));
            }
            out[n] = result;
        }
        e.br(MIR_BNE, slow, e.r(bad), e.i(0));
        return true;
    }

    static bool emit_sse_fp_scalar(ectx &e, const cell_t &c, MIR_label_t rare, MIR_label_t done) {
        const u8 op = c.opcode2;
        const u32 reg = (c.modrm >> 3) & 7, rm = c.modrm & 7;
        const bool scalar = c.rep == 0xf3;
        const bool arith = scalar && (op == 0x51 || op == 0x58 || op == 0x59 || op == 0x5c || op == 0x5e);
        const bool estimate = scalar && (op == 0x52 || op == 0x53);
        const bool from_int = op == 0x2a, to_int = op == 0x2c || op == 0x2d;
        if (!arith && !estimate && !from_int && !to_int) return false;
        const u32 count = scalar ? 1 : 2;
        std::array<MIR_reg_t, 4> lanes{};
        for (u32 n = 0; n < count; ++n) lanes[n] = sse_reg(e, "fp_lane", n);
        const auto tail = e.lab(), slow = e.lab();
        {
            std::array<MIR_reg_t, 4> out{};
            sse_fp_fast(e, c, slow, out);
            for (u32 n = 0; n < count; ++n) e.e2(MIR_MOV, e.r(lanes[n]), e.r(out[n]));
            e.jmp(tail);
        }
        e.place(slow);
        const auto control = sse_reg(e, "fp_control"), flags = sse_reg(e, "fp_flags");
        e.e2(MIR_MOV, e.r(control), e.m(MIR_T_U32, e.L->mxcsr, e.cpu));
        e.e2(MIR_MOV, e.r(flags), e.i(0));
        MIR_reg_t denormals = MIR_NON_VAR, tiny = MIR_NON_VAR, minimum = MIR_NON_VAR;
        if (arith) {
            denormals = sse_reg(e, "fp_denormals"); tiny = sse_reg(e, "fp_tiny"); minimum = sse_reg(e, "fp_minimum");
            for (const auto r : {denormals, tiny, minimum}) e.e2(MIR_MOV, e.r(r), e.i(0));
        }
        std::array<MIR_reg_t, 4> src{};
        for (u32 n = 0; n < count; ++n) src[n] = sse_reg(e, "fp_source", n);
        MIR_reg_t pair = MIR_NON_VAR;
        if (op == 0x2a && scalar) {
            if (c.ea.is_reg) e.e2(MIR_UEXT32, e.r(src[0]), e.r(e.GR(rm)));
            else { const auto address = sse_address(e, c); mem_read(e, ea_seg(c), address, 4, src[0], SK_CACHED); }
            pair = src[0];
        } else if (c.ea.is_reg && op != 0x2a) {
            for (u32 n = 0; n < count; ++n) sse_lane_bits(e, src[n], rm, n);
        } else {
            pair = sse_reg(e, "fp_bits");
            if (c.ea.is_reg) e.e2(MIR_MOV, e.r(pair), e.r(mmx_peek_bits(e, rm, "fp_mmx_peek")));
            else { const auto address = sse_address(e, c); mem_read(e, ea_seg(c), address, count * 4, pair, SK_CACHED); }
            e.e2(MIR_UEXT32, e.r(src[0]), e.r(pair));
            if (count > 1) e.e3(MIR_URSH, e.r(src[1]), e.r(pair), e.i(32));
        }
        if (arith || estimate) {
            const bool unary = op == 0x51 || estimate;
            const auto pad = sse_reg(e, "fp_pad");
            e.e2(MIR_MOV, e.r(pad), e.i(op == 0x5e || estimate ? 0x3f800000 : 0));
            MIR_reg_t lhs = src[0];
            if (!unary) {
                lhs = sse_reg(e, "fp_lhs");
                sse_lane_bits(e, lhs, reg, 0);
                if (estimate) sse_finite_lane(e, lhs, rare);
                else sse_operand_lane(e, lhs, rare, denormals);
            }
            if (estimate) sse_finite_lane(e, src[0], rare);
            else sse_operand_lane(e, src[0], rare, denormals);
            const std::array<MIR_reg_t, 4> a{lhs, pad, pad, pad}, b{src[0], pad, pad, pad};
            MIR_insn_code_t code = op == 0x51 ? MIR_F32X4SQRT : op == 0x58 ? MIR_F32X4ADD : op == 0x59                                               ? MIR_F32X4MUL :
                op == 0x5c                                               ? MIR_F32X4SUB : op == 0x5e                                               ? MIR_F32X4DIV : op == 0x52                                               ? MIR_F32X4RSQRT : MIR_F32X4RCP;
            MIR_reg_t vector_control = control;
            if (estimate) {
                // The reciprocals ignore RC and raise no flags.
                vector_control = sse_reg(e, "fp_estimate_control");
                e.e2(MIR_MOV, e.r(vector_control), e.i(0));
            }
            const auto result = sse_fp_vector(e, code, unary ? b : a, b, vector_control,
                                            estimate ? sse_reg(e, "fp_estimate_flags") : flags);
            if (estimate) sse_finite_lane(e, result[0], rare);
            else sse_result_lane(e, result[0], rare, tiny, minimum);
            e.e2(MIR_MOV, e.r(lanes[0]), e.r(result[0]));
            if (!estimate) sse_arith_status(e, control, flags, denormals, tiny, minimum, lanes, 1, rare);
        } else if (from_int) {
            const auto result = sse_fp_pair(e, MIR_I32X2TOF32, pair, control, flags);
            for (u32 n = 0; n < count; ++n) e.e2(MIR_MOV, e.r(lanes[n]), e.r(result[n]));
        } else {
            // Rounded as MXCSR.RC says, CVTT*: toward zero; PE when the rounded value differs.
            const auto rc = sse_reg(e, "fp_rc");
            if (op == 0x2c) e.e2(MIR_MOV, e.r(rc), e.i(3));
            else {
                e.e3(MIR_URSH, e.r(rc), e.r(control), e.i(13));
                e.e3(MIR_AND, e.r(rc), e.r(rc), e.i(3));
            }
            const auto bad = sse_reg(e, "fp_convert_bad");
            e.e2(MIR_MOV, e.r(bad), e.i(0));
            for (u32 n = 0; n < count; ++n) {
                sse_fast_input(e, src[n], bad, 8 + n, 0x4f000000);
                const auto x = sse_reg(e, "fp_convert_x", n, MIR_T_F), r = sse_reg(e, "fp_convert_r", n, MIR_T_F);
                e.e2(MIR_I2FB, e.r(x), e.r(src[n]));
                const MIR_insn_code_t rounding[4] = {MIR_FROUNDN, MIR_FROUNDM, MIR_FROUNDP, MIR_FROUNDZ};
                const auto chosen = e.lab();
                for (u32 mode = 0; mode < 4; ++mode) {
                    const auto next = e.lab();
                    if (mode < 3) e.br(MIR_BNE, next, e.r(rc), e.i(mode));
                    e.e2(rounding[mode], e.r(r), e.r(x));
                    e.jmp(chosen);
                    e.place(next);
                }
                e.place(chosen);
                const auto inexact = sse_reg(e, "fp_convert_inexact", n);
                e.e3(MIR_FNE, e.r(inexact), e.r(r), e.r(x));
                e.e3(MIR_LSH, e.r(inexact), e.r(inexact), e.i(5)); // PE
                e.e3(MIR_OR, e.r(flags), e.r(flags), e.r(inexact));
                e.e2(MIR_F2I, e.r(lanes[n]), e.r(r));
                e.e2(MIR_UEXT32, e.r(lanes[n]), e.r(lanes[n]));
            }
            e.br(MIR_BNE, rare, e.r(bad), e.i(0));
        }
        if (!estimate) {
            e.e3(MIR_AND, e.r(e.t0), e.r(flags), e.i(arith ? 0x01 : 0x17));
            e.br(MIR_BNE, rare, e.r(e.t0), e.i(0));
            e.e3(MIR_URSH, e.r(e.t0), e.r(control), e.i(7));
            e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.i(-1));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(flags));
            e.br(MIR_BNE, rare, e.r(e.t0), e.i(0));
            e.e3(MIR_OR, e.r(control), e.r(control), e.r(flags));
            e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->mxcsr, e.cpu), e.r(control));
        }
        e.place(tail);
        if (to_int && scalar) e.set32(reg, lanes[0]);
        else if (to_int) {
            mmx_enter(e);
            e.e3(MIR_LSH, e.r(e.t0), e.r(lanes[1]), e.i(32));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(lanes[0]));
            e.e2(MIR_I2DB, e.r(e.mmxr), e.r(e.t0)); mmx_store_bank(e, reg, e.mmxr);
        } else {
            if (op == 0x2a && !scalar && c.ea.is_reg) mmx_enter(e);
            sse_store_bank(e, reg, lanes, count);
        }
        e.jmp(done); e.place(rare); emit_indexed_ci_bail(e, e.nb, e.k); e.place(done);
        return true;
    }

    static void emit_sse_fp(ectx &e, const cell_t &c) {
        const u8 op = c.opcode2;
        const u32 reg = (c.modrm >> 3) & 7, rm = c.modrm & 7;
        const bool scalar = c.rep == 0xf3, to_int = op == 0x2c || op == 0x2d;
        const bool compare = op == 0x2e || op == 0x2f;
        const bool approximate = op == 0x52 || op == 0x53;
        bool native_estimate = false;
#if X86_JIT_X64_PIN
        native_estimate = approximate && X87::core::host_simd_semantics(e.nb->snap_x87mode);
        if (native_estimate) e.fi->u.func->x86_native_reciprocal_p = true;
#endif
        const u32 count = compare ? 1 : scalar ? 1 : (op >= 0x2a && op <= 0x2d)       ? 2 : 4;
        if (!c.osize32 || c.rep == 0xf2 || c.has_lock || (compare && scalar)) {
            emit_indexed_ci_bail(e, e.nb, e.k); return;
        }
        const auto rare = e.lab(), done = e.lab();
        sse_gate(e, rare);
#if defined(__aarch64__)
        if (e.nb->snap_x87mode >= 1 && !native_estimate && emit_sse_fp_scalar(e, c, rare, done)) return;
#endif
        const auto control = sse_reg(e, "fp_control"), flags = sse_reg(e, "fp_flags");
        e.e2(MIR_MOV, e.r(control), e.m(MIR_T_U32, e.L->mxcsr, e.cpu));
        e.e2(MIR_MOV, e.r(flags), e.i(0));
        auto src = sse_load_bank(e, rm, "fp_source"), dst = sse_load_bank(e, reg, "fp_lhs");
        MIR_reg_t pair_source = MIR_NON_VAR;
        if (op == 0x2a) {
            if (scalar) {
                if (c.ea.is_reg) e.e2(MIR_UEXT32, e.r(src[0]), e.r(e.GR(rm)));
                else { const auto address = sse_address(e, c); mem_read(e, ea_seg(c), address, 4, src[0], SK_CACHED); }
            } else {
                const auto bits = sse_reg(e, "fp_mmx_source");
                pair_source = bits;
                if (c.ea.is_reg) e.e2(MIR_MOV, e.r(bits), e.r(mmx_peek_bits(e, rm, "fp_mmx_peek")));
                else { const auto address = sse_address(e, c); mem_read(e, ea_seg(c), address, 8, bits, SK_CACHED); }
                e.e2(MIR_UEXT32, e.r(src[0]), e.r(bits));
                e.e3(MIR_URSH, e.r(src[1]), e.r(bits), e.i(32));
            }
        } else src = sse_read(e, c, count * 4, rare);
#if defined(__aarch64__)
        const bool special_arith = !scalar && (op == 0x51 || op == 0x58 || op == 0x59 || op == 0x5c || op == 0x5e);
#else
        const bool special_arith = false;
#endif
        MIR_reg_t denormals = MIR_NON_VAR, tiny = MIR_NON_VAR, minimum = MIR_NON_VAR;
        if (special_arith) {
            denormals = sse_reg(e, "fp_denormals"); tiny = sse_reg(e, "fp_tiny"); minimum = sse_reg(e, "fp_minimum");
            for (const auto r : {denormals, tiny, minimum}) e.e2(MIR_MOV, e.r(r), e.i(0));
        }
        if (op != 0x2a) for (u32 n = 0; n < count; ++n) {
            if (special_arith) sse_operand_lane(e, src[n], rare, denormals);
            else sse_finite_lane(e, src[n], rare);
            if (compare || op == 0xc2 || op == 0x58 || op == 0x59 || (op >= 0x5c && op <= 0x5f)) {
                if (special_arith) sse_operand_lane(e, dst[n], rare, denormals);
                else sse_finite_lane(e, dst[n], rare);
            }
        }
        MIR_reg_t eq = MIR_NON_VAR, lt = MIR_NON_VAR;
        if (approximate) e.e2(MIR_MOV, e.r(control), e.i(0)); // estimates ignore RC and raise no FP flags
        if (approximate && (!scalar || native_estimate)) {
            dst = sse_fp_vector(e, op == 0x52 ? MIR_F32X4RSQRT : MIR_F32X4RCP, src, src, control, flags);
            for (u32 n = 0; n < count; ++n) sse_finite_lane(e, dst[n], rare);
        } else if (!scalar && op == 0x2a) {
            const auto lanes = sse_fp_pair(e, MIR_I32X2TOF32, pair_source, control, flags);
            dst[0] = lanes[0]; dst[1] = lanes[1];
        } else if (!scalar && (op == 0x51 || op == 0x58 || op == 0x59 || op == 0x5c || op == 0x5e)) {
            const auto code = op == 0x51 ? MIR_F32X4SQRT : op == 0x58 ? MIR_F32X4ADD :
                op == 0x59                                          ? MIR_F32X4MUL : op == 0x5c                                          ? MIR_F32X4SUB : MIR_F32X4DIV;
            dst = sse_fp_vector(e, code, op == 0x51 ? src : dst, src, control, flags);
            for (u32 n = 0; n < 4; ++n) {
                if (special_arith) sse_result_lane(e, dst[n], rare, tiny, minimum);
                else sse_overflow_lane(e, dst[n], rare);
            }
            if (special_arith) sse_arith_status(e, control, flags, denormals, tiny, minimum, dst, 4, rare);
        } else for (u32 n = 0; n < count; ++n) {
            if (compare || op == 0xc2 || op == 0x5d || op == 0x5f) {
                const auto a = sse_reg(e, "compare_a", n, MIR_T_F), b = sse_reg(e, "compare_b", n, MIR_T_F);
                eq = sse_reg(e, "compare_eq", n); lt = sse_reg(e, "compare_lt", n);
                e.e2(MIR_I2FB, e.r(a), e.r(dst[n])); e.e2(MIR_I2FB, e.r(b), e.r(src[n]));
                e.e3(MIR_FEQ, e.r(eq), e.r(a), e.r(b)); e.e3(MIR_FLT, e.r(lt), e.r(a), e.r(b));
                if (compare) break;
                const auto result = sse_reg(e, "compare_result", n);
                if (op == 0xc2) {
                    const u32 predicate = c.immediate0 & 7;
                    if (predicate == 0 || predicate == 4) e.e2(MIR_MOV, e.r(result), e.r(eq));
                    else if (predicate == 1 || predicate == 5) e.e2(MIR_MOV, e.r(result), e.r(lt));
                    else if (predicate == 2 || predicate == 6) e.e3(MIR_OR, e.r(result), e.r(eq), e.r(lt));
                    else e.e2(MIR_MOV, e.r(result), e.i(0));
                    if (predicate >= 4) e.e3(MIR_XOR, e.r(result), e.r(result), e.i(1));
                    e.e2(MIR_NEGS, e.r(result), e.r(result));
                } else {
                    const auto selected = e.lab();
                    e.e2(MIR_MOV, e.r(result), e.r(src[n])); // second source wins equal signed zeros
                    if (op == 0x5d) e.br(MIR_BEQ, selected, e.r(lt), e.i(0));
                    else { e.e3(MIR_OR, e.r(e.t0), e.r(eq), e.r(lt)); e.br(MIR_BNE, selected, e.r(e.t0), e.i(0)); }
                    e.e2(MIR_MOV, e.r(result), e.r(dst[n])); e.place(selected);
                }
                dst[n] = result;
            } else if (approximate) {
                auto denominator = src[n];
                if (op == 0x52) denominator = sse_fp_lane(e, MIR_F32SQRT, src[n], src[n], control, flags, n + 4);
                const auto one = sse_reg(e, "reciprocal_one", n);
                e.e2(MIR_MOV, e.r(one), e.i(0x3f800000));
                dst[n] = sse_fp_lane(e, MIR_F32DIV, one, denominator, control, flags, n);
                sse_finite_lane(e, dst[n], rare);
            } else {
                MIR_insn_code_t code = op == 0x2a ? MIR_I32TOF32 : op == 0x2c ? MIR_F32TOI32Z :
                    op == 0x2d                                              ? MIR_F32TOI32 : op == 0x51                                              ? MIR_F32SQRT : op == 0x58                                              ? MIR_F32ADD :
                    op == 0x59                                              ? MIR_F32MUL : op == 0x5c                                              ? MIR_F32SUB : MIR_F32DIV;
                const bool unary = op == 0x2a || to_int || op == 0x51;
                dst[n] = sse_fp_lane(e, code, unary ? src[n] : dst[n], src[n], control, flags, n);
                // Signed I32 conversion yields zero or a normal finite F32 under every RC.
                if (!to_int && op != 0x2a) sse_overflow_lane(e, dst[n], rare);
            }
        }
        if (!approximate) {
            e.e3(MIR_AND, e.r(e.t0), e.r(flags), e.i(special_arith ? 0x01 : 0x17));
            e.br(MIR_BNE, rare, e.r(e.t0), e.i(0));
            e.e3(MIR_URSH, e.r(e.t0), e.r(control), e.i(7));
            e.e3(MIR_XOR, e.r(e.t0), e.r(e.t0), e.i(-1));
            e.e3(MIR_AND, e.r(e.t0), e.r(e.t0), e.r(flags));
            e.br(MIR_BNE, rare, e.r(e.t0), e.i(0));
            e.e3(MIR_OR, e.r(control), e.r(control), e.r(flags));
            e.e2(MIR_MOV, e.m(MIR_T_U32, e.L->mxcsr, e.cpu), e.r(control));
        }
        if (compare) {
            e.stf(e.L->f_cf, lt); e.stf(e.L->f_zf, eq);
            e.stf_imm(e.L->f_pf, 1); e.stf_imm(e.L->f_of, 0);
            e.stf_imm(e.L->f_sf, 0); e.stf_imm(e.L->f_af, 0);
        } else if (to_int && scalar) e.set32(reg, dst[0]);
        else if (to_int) {
            mmx_enter(e);
            e.e3(MIR_LSH, e.r(e.t0), e.r(dst[1]), e.i(32));
            e.e3(MIR_OR, e.r(e.t0), e.r(e.t0), e.r(dst[0]));
            e.e2(MIR_I2DB, e.r(e.mmxr), e.r(e.t0)); mmx_store_bank(e, reg, e.mmxr);
        } else {
            if (op == 0x2a && !scalar && c.ea.is_reg) mmx_enter(e);
            sse_store_bank(e, reg, dst, count);
        }
        e.jmp(done); e.place(rare); emit_indexed_ci_bail(e, e.nb, e.k); e.place(done);
    }
