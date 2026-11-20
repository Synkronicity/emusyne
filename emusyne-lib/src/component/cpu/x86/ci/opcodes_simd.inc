template<typename T>
static constexpr T mmx_sat_signed(i64 value) {
    constexpr i64 lo = std::numeric_limits<T>::min();
    constexpr i64 hi = std::numeric_limits<T>::max();
    return static_cast<T>(std::clamp(value, lo, hi));
}

static bool cc_taken(const FLAGS_t &f, u8 cc);
template<typename T> static constexpr T mmx_lane(u64 value, u32 lane);
template<typename T> static constexpr u64 mmx_put(u64 value, u32 lane, T part);

static constexpr bool sse_nan(u32 v) {
    return (v & 0x7F800000u) == 0x7F800000u && (v & 0x007FFFFFu) != 0;
}

static constexpr bool sse_snan(u32 v) {
    return sse_nan(v) && !(v & 0x00400000u);
}

static constexpr bool sse_denormal(u32 v) {
    return (v & 0x7F800000u) == 0 && (v & 0x007FFFFFu) != 0;
}

template<variants V>
template<i32 FixedOpcode2, i32 FixedSubop, typename core<V>::rm_form Form, i32 FixedOsize,
         bool AssumeHostMmu>
[[gnu::always_inline]] bool core<V>::ins_0fsse_impl(core *cpu) {
    simd_access<false, AssumeHostMmu> access{cpu};
    return sse_body<FixedOpcode2, Form>(cpu, access);
}

template<variants V> template<i32 FixedOpcode2, typename core<V>::rm_form Form, typename Access>
[[gnu::always_inline]] bool core<V>::sse_body(core *cpu, Access &access) {
    const u8 op = FixedOpcode2 >= 0 ? static_cast<u8>(FixedOpcode2) : access.opcode2();
    const bool known = op == 0xAE || (traits::isa_sse && katmai_simd_0f(op));
    if (!known) return false;
    const bool p66 = access.osize32() != cpu->segd[SEG_CS].db;
    if (p66 || access.rep() == 0xF2) access.fault(6); // 66/F2 forms belong to SSE2 or later.
    access.template prepare_modrm<Form>();
    const auto rm_is_reg = [&] {
        if constexpr (Form == rm_form::reg) return true;
        if constexpr (Form == rm_form::memory) return false;
        return access.is_reg();
    };
    const u32 reg = (access.modrm() >> 3) & 7;
    const u32 rm = access.modrm() & 7;
    const bool scalar = access.rep() == 0xF3;
    const auto linear = [&]() -> u32 { return cpu->segd[access.segment()].base + access.offset(); };
    const auto require_sse = [&] {
        if (cpu->regs.CR0 & 0x4) access.fault(6); // CR0.EM disables the SSE decoder.
        if (!(cpu->regs.CR4 & (1u << 9))) access.fault(6); // OSFXSR is the operating-system contract.
        if (cpu->regs.CR0 & 0x8) access.fault(7); // lazy task switch -> #NM.
    };
    const auto read_vec = [&](u32 bytes) {
        xmm_register value{};
        if (rm_is_reg()) return cpu->xmm[rm];
        if (bytes == 16 && op != 0x10 && (linear() & 15)) access.fault(13);
        // One architectural operand must fit the segment before any lane is read: the required
        // segment fault before #PF.
        if (bytes > 4) access.probe(access.segment(), access.offset(), bytes, false, true);
        for (u32 n = 0; n < bytes; n += 4)
            value.lane[n / 4] = access.template read<u32>(access.segment(), access.succ(access.offset(), n));
        return value;
    };
    const auto write_vec = [&](const xmm_register &value, u32 bytes) {
        if (rm_is_reg()) {
            cpu->xmm[rm] = value;
            return;
        }
        access.probe(access.segment(), access.offset(), bytes, true);
        for (u32 n = 0; n < bytes; n += 4)
            access.template write<u32>(access.segment(), access.succ(access.offset(), n), value.lane[n / 4]);
    };
    const auto begin_fp = [&] {
        static constexpr int8 rounding[4] = {
            float_round_nearest_even, float_round_down, float_round_up, float_round_to_zero,
        };
        float_rounding_mode = rounding[(cpu->mxcsr >> 13) & 3];
        float_exception_flags = 0;
    };
    const auto finish_fp = [&](xmm_register *result, u32 lanes = 4) {
        u32 flags = static_cast<u8>(float_exception_flags) & 0x3F;
        if (result && op != 0x5d && op != 0x5f && (cpu->mxcsr & 0x8800) == 0x8800) { // FTZ: Katmai supports flush-to-zero, not DAZ.
            for (u32 lane = 0; lane < lanes; lane++) {
                const u32 v = result->lane[lane];
                if ((v & 0x7F800000u) == 0 && (v & 0x007FFFFFu)) {
                    result->lane[lane] = v & 0x80000000u;
                    flags |= X87::SW_UE | X87::SW_PE;
                }
            }
        }
        // An unmasked pre-computation exception stops before rounding/range exceptions.
        if (flags & ~((cpu->mxcsr >> 7) & 0x3f) & 7) flags &= 7;
        cpu->mxcsr |= flags;
        const u32 unmasked = flags & ~((cpu->mxcsr >> 7) & 0x3F);
        if (unmasked) {
            if (cpu->regs.CR4 & (1u << 10)) access.fault(19); // #XM when the OS requested it.
            access.fault(6); // otherwise the PIII reports #UD.
        }
    };
    const auto compute_binary_fp = [&](u8 operation, u32 a, u32 b) -> u32 {
        // SSE propagates the first NaN source; MIN/MAX have separate source rules.
        if (operation != 0x5d && operation != 0x5f && (sse_nan(a) || sse_nan(b))) {
            if (sse_snan(a) || sse_snan(b)) float_raise(float_flag_invalid);
            return (sse_nan(a) ? a : b) | 0x00400000u;
        }
        if (sse_denormal(a) || sse_denormal(b)) float_raise(float_flag_denormal);
        switch (operation) {
            case 0x58: return float32_add(a, b);
            case 0x59: return float32_mul(a, b);
            case 0x5C: return float32_sub(a, b);
            case 0x5E: return float32_div(a, b);
            case 0x5D: // MINPS/MINSS return the second operand for NaN and equal zeros.
                if (sse_nan(a) || sse_nan(b)) float_raise(float_flag_invalid);
                if (sse_nan(a) || sse_nan(b) || float32_eq(a, b)) return b;
                return float32_lt(a, b) ? a : b;
            case 0x5F: // MAXPS/MAXSS has the same second-operand tie rule.
                if (sse_nan(a) || sse_nan(b)) float_raise(float_flag_invalid);
                if (sse_nan(a) || sse_nan(b) || float32_eq(a, b)) return b;
                return float32_lt(a, b) ? b : a;
            default: return 0;
        }
    };
    const auto binary_fp = [&](u8 operation, u32 a, u32 b) -> u32 {
        const u32 previous_flags = static_cast<u8>(float_exception_flags);
        float_exception_flags = 0;
        const u32 result = compute_binary_fp(operation, a, b);
        u32 flags = static_cast<u8>(float_exception_flags);
        // Unmasked under/overflow is judged before exponent-range reduction: an exact tiny result
        // still traps, and an exact huge result does not spuriously set P.
        if ((cpu->mxcsr & 0x0c00) != 0x0c00 && operation != 0x5d && operation != 0x5f &&
           !sse_nan(a) && !sse_nan(b) && (a & 0x7fffffff) != 0x7f800000 &&
           (b & 0x7fffffff) != 0x7f800000 && !(flags & (float_flag_invalid | float_flag_divbyzero))) {
            float_exception_flags = 0;
            const u64 da = float32_to_float64(a), db = float32_to_float64(b);
            const u64 wide = operation == 0x58 ? float64_add(da, db) : operation == 0x59 ? float64_mul(da, db) :
                operation == 0x5c                                                      ? float64_sub(da, db) : float64_div(da, db);
            u32 exponent = (wide >> 52) & 0x7ff;
            if (exponent) {
                const u32 rc = (cpu->mxcsr >> 13) & 3;
                const u64 remainder = wide & 0x1fffffff;
                const bool inexact = remainder || (float_exception_flags & float_flag_inexact);
                const bool increment = rc == 0 ? (remainder > 0x10000000 ||
                    (remainder == 0x10000000 && ((wide >> 29) & 1))) :
                    rc == 1                  ? inexact && (wide >> 63) : rc == 2                  ? inexact && !(wide >> 63) : false;
                const u64 significand = ((wide & 0xfffffffffffffull) | (u64{1} << 52)) >> 29;
                if (significand + increment == (u64{1} << 24)) ++exponent;
                const bool underflow = exponent < 897 && !(cpu->mxcsr & 0x0800);
                const bool overflow = exponent > 1150 && !(cpu->mxcsr & 0x0400);
                if (underflow || overflow) flags = (flags & 7) | (underflow ? 16 : 8) | (inexact ? 32 : 0);
            }
        }
        float_exception_flags = static_cast<int8>(previous_flags | flags);
        return result;
    };
    const auto approximate_reciprocal = [&](u32 source, bool square_root) -> u32 {
#if defined(EMUSYNE_X64_PARA)
        if (X87::core::host_simd_semantics(cpu->fpu.mode)) {
            // These instructions ignore RC and raise no FP flags.
            u32 result;
            if (square_root) asm volatile("movd %1, %%xmm8\n\trsqrtss %%xmm8, %%xmm8\n\tmovd %%xmm8, %0"
                : "=r"(result) : "r"(source) : "xmm8");
            else asm volatile("movd %1, %%xmm8\n\trcpss %%xmm8, %%xmm8\n\tmovd %%xmm8, %0"
                : "=r"(result) : "r"(source) : "xmm8");
            return result;
        }
#endif
        const u32 sign = source & 0x80000000u;
        const u32 exponent = source & 0x7F800000u;
        const u32 fraction = source & 0x007FFFFFu;
        if (exponent == 0) return sign | 0x7F800000u; // zero and denormals are signed zero inputs
        if (exponent == 0x7F800000u) {
            if (fraction) return source | 0x00400000u; // quiet either NaN class, without #I
            if (square_root && sign) return 0xFFC00000u;
            return square_root ? 0u : sign; // +inf rsqrt or signed reciprocal zero
        }
        if (square_root && sign) return 0xFFC00000u; // indefinite quiet NaN, without #I

        const int8 saved_rounding = float_rounding_mode;
        float_rounding_mode = float_round_nearest_even; // approximation is independent of MXCSR.RC
        float_exception_flags = 0;
        const u32 result = square_root
            ? float32_div(0x3F800000u, float32_sqrt(source))
            : float32_div(0x3F800000u, source);
        float_exception_flags = 0; // RCP/RSQRT signal no SIMD FP exceptions
        float_rounding_mode = saved_rounding;
        if ((result & 0x7F800000u) == 0 && (result & 0x007FFFFFu))
            return result & 0x80000000u; // tiny approximate results flush to zero
        return result;
    };

    if (op == 0x18) { // PREFETCHNTA/T0/T1/T2: architecturally only a hint, never fault memory.
        if (scalar || rm_is_reg() || reg > 3) access.fault(6);
        access.charge(1);
        return true;
    }

    // Katmai packed-integer additions. They share MMX/x87 state but require no OSFXSR.
    const bool sse_mmx = katmai_mmx_0f(op);
    if (sse_mmx) {
        if (scalar) access.fault(6);
        if (cpu->regs.CR0 & 0x04) access.fault(6);
        if (cpu->regs.CR0 & 0x08) access.fault(7);
        access.x87_wait();
        if (op == 0xC4) { // PINSRW mm,r/m16,imm8
            const u16 source = access.template read_rm<u16, Form>();
            const u32 lane = access.immediate8() & 3;
            cpu->mmx_set(reg, mmx_put(cpu->mmx_get(reg), lane, source));
            access.charge(rm_is_reg() ? 1 : 2);
            return true;
        }
        if (op == 0xC5) { // PEXTRW r32,mm,imm8; source must be a register.
            if (!rm_is_reg()) access.fault(6);
            const u32 lane = access.immediate8() & 3;
            access.template set_gpr<u32>(reg, mmx_lane<u16>(cpu->mmx_get(rm), lane));
            access.charge(1);
            return true;
        }
        if (op == 0xD7) { // PMOVMSKB r32,mm
            if (!rm_is_reg()) access.fault(6);
            const u64 a = cpu->mmx_get(rm);
            u32 result = 0;
            for (u32 i = 0; i < 8; i++) result |= ((a >> (i * 8 + 7)) & 1) << i;
            access.template set_gpr<u32>(reg, result);
            access.charge(1);
            return true;
        }
        if (op == 0xE7) { // MOVNTQ m64,mm
            if (rm_is_reg()) access.fault(6);
            // MOVNTQ has ordinary #AC semantics, not MOVNTPS's #GP alignment requirement.
            const u64 value = cpu->fpu.mmx_peek(reg);
            access.probe(access.segment(), access.offset(), 8, true);
            access.write64(access.segment(), access.offset(), value);
            cpu->begin_mmx();
            access.charge(2);
            return true;
        }
        if (op == 0xF7) { // MASKMOVQ mm,mm: selected bytes to DS:(E)DI.
            if (!rm_is_reg()) access.fault(6);
            const u64 data = cpu->fpu.mmx_peek(reg), mask = cpu->fpu.mmx_peek(rm);
            const u32 seg = access.segment_override() >= 0 ? access.segment_override() : SEG_DS;
            const u32 off = access.asize32() ? cpu->regs.EDI : cpu->regs.DI;
#if defined(EMUSYNE_X64_PARA)
            // This Windows host checks the whole operand, even with a zero mask, and faults before
            // committing any byte. Masked-off fault behavior is implementation-defined. Native
            // MASKMOVQ enters MMX even when the operand faults. This Ryzen resets TOP and marks the
            // bank nonempty before #PF.
            cpu->begin_mmx();
            access.probe(seg, off, 8, true, true);
#else
            for (u32 i = 0; i < 8; i++)
                if (mask & (0x80ull << (i * 8))) access.probe(seg, access.succ(off, i), 1, true, true);
#endif
            for (u32 i = 0; i < 8; i++)
                if (mask & (0x80ull << (i * 8))) access.template write<u8>(seg, access.succ(off, i), data >> (i * 8));
            cpu->begin_mmx();
            access.charge(2);
            return true;
        }
        const auto read_mmx = [&]() -> u64 {
            return rm_is_reg() ? cpu->mmx_get(rm)
                               : access.read64(access.segment(), access.offset());
        };
        const u64 b = read_mmx(), a = cpu->mmx_get(reg);
        u64 result = 0;
        if (op == 0x70) { // PSHUFW
            const u32 order = access.immediate8();
            for (u32 i = 0; i < 4; i++) result = mmx_put(result, i, mmx_lane<u16>(b, (order >> (i * 2)) & 3));
        } else if (op == 0xDA || op == 0xDE) {
            for (u32 i = 0; i < 8; i++) result = mmx_put(result, i, op == 0xDA ? std::min(mmx_lane<u8>(a, i), mmx_lane<u8>(b, i)) : std::max(mmx_lane<u8>(a, i), mmx_lane<u8>(b, i)));
        } else if (op == 0xE0) {
            for (u32 i = 0; i < 8; i++) result = mmx_put(result, i, static_cast<u8>((static_cast<u32>(mmx_lane<u8>(a, i)) + mmx_lane<u8>(b, i) + 1) >> 1));
        } else if (op == 0xE3) {
            for (u32 i = 0; i < 4; i++) result = mmx_put(result, i, static_cast<u16>((static_cast<u32>(mmx_lane<u16>(a, i)) + mmx_lane<u16>(b, i) + 1) >> 1));
        } else if (op == 0xE4) {
            for (u32 i = 0; i < 4; i++) result = mmx_put(result, i, static_cast<u16>((static_cast<u32>(mmx_lane<u16>(a, i)) * mmx_lane<u16>(b, i)) >> 16));
        } else if (op == 0xEA || op == 0xEE) {
            for (u32 i = 0; i < 4; i++) { const i16 av = mmx_lane<u16>(a, i), bv = mmx_lane<u16>(b, i); result = mmx_put(result, i, static_cast<u16>(op == 0xEA ? std::min(av, bv) : std::max(av, bv))); }
        } else if (op == 0xF6) {
            u32 sum = 0; for (u32 i = 0; i < 8; i++) sum += std::abs(static_cast<i32>(mmx_lane<u8>(a, i)) - static_cast<i32>(mmx_lane<u8>(b, i))); result = static_cast<u16>(sum);
        }
        cpu->mmx_set(reg, result);
        access.charge(rm_is_reg() ? 1 : 2);
        return true;
    }

    if (op == 0xAE) { // FX state, MXCSR, and SFENCE group.
        const u32 sub = (access.modrm() >> 3) & 7;
        if (scalar) access.fault(6);
        if (!traits::isa_sse && sub > 1) access.fault(6);
        if (sub == 7) {
            if (!rm_is_reg() || access.modrm() != 0xF8) access.fault(6);
            // SFENCE has no XMM/x87 state operand and is explicitly exempt from the
            // CR0.EM/TS and CR4.OSFXSR execution gates.
            std::atomic_thread_fence(std::memory_order_seq_cst);
            access.charge(1);
            return true;
        }
        if (rm_is_reg() || (sub > 3)) access.fault(6);
        if ((sub <= 1) && (linear() & 0x0F)) access.fault(13);
        if (sub <= 1) {
            // Unlike ordinary SSE/MMX arithmetic, FXSAVE/FXRSTOR use the x87-style lazy-state
            // gate: either EM or TS raises #NM.
            if (cpu->regs.CR0 & 0x0C) access.fault(7);
        }
        if (sub == 2 || sub == 3) require_sse();
        if (sub == 2) { // LDMXCSR
            const u32 value = access.template read<u32>(access.segment(), access.offset());
            if (value & ~0x0000FFBFu) access.fault(13);
            cpu->mxcsr = value;
            cpu->mxcsr_drop_host_status();
#if defined(EMUSYNE_X64_PARA)
            if (!host_fp_errors) cpu->native_mask_refresh();
#endif
            access.charge(3);
            return true;
        }
        if (sub == 3) {
            cpu->mxcsr_take_host_status();
            access.template write<u32>(access.segment(), access.offset(), cpu->mxcsr);
            access.charge(3);
            return true;
        }
        if (sub == 0) { // FXSAVE m512
            u8 image[512]{};
            const auto put16 = [&](u32 o, u16 v) { image[o]=v; image[o+1]=v>>8; };
            const auto put32 = [&](u32 o, u32 v) { for (u32 n=0;n<4;n++) image[o+n]=v>>(n*8); };
            const auto put64 = [&](u32 o, u64 v) { for (u32 n=0;n<8;n++) image[o+n]=v>>(n*8); };
            put16(0, cpu->fpu.cw); put16(2, cpu->fpu.status());
            u8 ftw = 0; for (u32 p = 0; p < 8; p++) if (cpu->fpu.tag[p] != X87::TAG_empty) ftw |= 1u << p;
            image[4] = ftw; put16(6, cpu->fpu.opcode); put32(8, cpu->fpu.ins_off); put16(12, cpu->fpu.ins_sel);
            put32(16, cpu->fpu.data_off); put16(20, cpu->fpu.data_sel);
            const bool save_sse_state = traits::isa_sse && (cpu->regs.CR4 & (1u << 9));
            if (save_sse_state) { cpu->mxcsr_take_host_status(); put32(24, cpu->mxcsr); put32(28, 0x0000FFBFu); }
            for (u32 i = 0; i < 8; i++) { const floatx80 value = cpu->fpu.raw(i); put64(32 + i * 16, value.low); put16(40 + i * 16, value.high); }
            if (save_sse_state) for (u32 i = 0; i < 8; i++) for (u32 n = 0; n < 4; n++) put32(160 + i * 16 + n * 4, cpu->xmm[i].lane[n]);
            // The architectural operand is a 512-byte FXSAVE area. Bytes 464:511 belong to software,
            // and Intel guarantees that FXSAVE does not write them.
            access.probe(access.segment(), access.offset(), 512, true);
            for (u32 n = 0; n < 464; n++) access.template write<u8>(access.segment(), access.succ(access.offset(), n), image[n]);
            access.charge(20);
            return true;
        }
        u8 image[512]; for (u32 n = 0; n < 512; n++) image[n] = access.template read<u8>(access.segment(), access.succ(access.offset(), n));
        const auto get16 = [&](u32 o) -> u16 { return image[o] | (static_cast<u16>(image[o + 1]) << 8); };
        const auto get32 = [&](u32 o) -> u32 { return get16(o) | (static_cast<u32>(get16(o + 2)) << 16); };
        const auto get64 = [&](u32 o) -> u64 { return get32(o) | (static_cast<u64>(get32(o + 4)) << 32); };
        const bool restore_sse_state = traits::isa_sse && (cpu->regs.CR4 & (1u << 9));
        const u32 new_mxcsr = restore_sse_state ? get32(24) : cpu->mxcsr;
        if (restore_sse_state && (new_mxcsr & ~0x0000FFBFu)) access.fault(13);
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        const u64 old_control_class = cpu->native_x87_control_admission_class(cpu->native_state_mask);
#endif
        cpu->fpu.set_cw(get16(0)); cpu->fpu.set_status(get16(2)); cpu->fpu.opcode = get16(6);
        cpu->fpu.ins_off = get32(8); cpu->fpu.ins_sel = get16(12); cpu->fpu.data_off = get32(16); cpu->fpu.data_sel = get16(20);
        if (cpu->fpu.mode == 2) cpu->fpu.ensure_host_control();
        const u8 ftw = image[4];
        for (u32 i = 0; i < 8; i++) {
            floatx80 value{}; value.low = get64(32 + i * 16); value.high = get16(40 + i * 16);
            const u32 physical = (cpu->fpu.top + i) & 7;
            u8 tag = X87::TAG_empty;
            if (ftw & (1u << physical)) {
                const u32 exponent = value.high & 0x7FFFu;
                tag = exponent == 0                               ? (value.low == 0 ? X87::TAG_zero : X87::TAG_special)
                    : (exponent == 0x7FFFu || !(value.low >> 63)) ? X87::TAG_special
                                                               : X87::TAG_valid;
            }
            cpu->fpu.set_raw_x80(i, value, tag);
        }
        if (restore_sse_state) {
            cpu->mxcsr = new_mxcsr;
            cpu->mxcsr_drop_host_status();
            for (u32 i = 0; i < 8; i++) for (u32 n = 0; n < 4; n++) cpu->xmm[i].lane[n] = get32(160 + i * 16 + n * 4);
        }
        cpu->native_mask_refresh();
#if defined(PC_CI_NATIVE_HOST_DISPATCH_HOT_SLOW)
        if (old_control_class != cpu->native_x87_control_admission_class(cpu->native_state_mask)) {
            access.prepare();
            cpu->virtual_end() = true;
        }
#endif
        access.charge(20);
        return true;
    }

    require_sse();
    if (op == 0x10 || op == 0x28) { // MOVUPS/MOVSS/MOVAPS loads
        if (op == 0x28 && scalar) access.fault(6);
        if (op == 0x28 && !rm_is_reg() && (linear() & 15)) access.fault(13);
        if (scalar) {
            const xmm_register source = read_vec(4);
            if (rm_is_reg()) cpu->xmm[reg].lane[0] = source.lane[0];
            else { cpu->xmm[reg] = {}; cpu->xmm[reg].lane[0] = source.lane[0]; }
        } else cpu->xmm[reg] = read_vec(16);
        access.charge(rm_is_reg() ? 1 : 2); return true;
    }
    if (op == 0x11 || op == 0x29) { // MOVUPS/MOVSS/MOVAPS stores
        if (op == 0x29 && scalar) access.fault(6);
        if (op == 0x29 && !rm_is_reg() && (linear() & 15)) access.fault(13);
        xmm_register source = cpu->xmm[reg];
        if (scalar && rm_is_reg()) cpu->xmm[rm].lane[0] = source.lane[0];
        else write_vec(source, scalar ? 4 : 16);
        access.charge(rm_is_reg() ? 1 : 2); return true;
    }
    if (op == 0x12 || op == 0x16) { // MOVLPS/MOVHLPS and MOVHPS/MOVLHPS
        if (scalar) access.fault(6);
        if (rm_is_reg()) {
            if (op == 0x12) { cpu->xmm[reg].lane[0] = cpu->xmm[rm].lane[2]; cpu->xmm[reg].lane[1] = cpu->xmm[rm].lane[3]; }
            else { cpu->xmm[reg].lane[2] = cpu->xmm[rm].lane[0]; cpu->xmm[reg].lane[3] = cpu->xmm[rm].lane[1]; }
        } else { const xmm_register source = read_vec(8); const u32 base = op == 0x12 ? 0 : 2; cpu->xmm[reg].lane[base] = source.lane[0]; cpu->xmm[reg].lane[base + 1] = source.lane[1]; }
        access.charge(rm_is_reg() ? 1 : 2); return true;
    }
    if (op == 0x13 || op == 0x17) { // MOVLPS/MOVHPS stores
        if (scalar || rm_is_reg()) access.fault(6); xmm_register source{}; const u32 base = op == 0x13 ? 0 : 2; source.lane[0] = cpu->xmm[reg].lane[base]; source.lane[1] = cpu->xmm[reg].lane[base + 1]; write_vec(source, 8); access.charge(2); return true;
    }
    if (op == 0x14 || op == 0x15) { // UNPCKLPS/HPS
        if (scalar) access.fault(6); const xmm_register a = cpu->xmm[reg], b = read_vec(16); xmm_register result{}; const u32 base = op == 0x14 ? 0 : 2; result.lane[0] = a.lane[base]; result.lane[1] = b.lane[base]; result.lane[2] = a.lane[base + 1]; result.lane[3] = b.lane[base + 1]; cpu->xmm[reg] = result; access.charge(rm_is_reg() ? 1 : 2); return true;
    }
    // The converts that read or write an MMX register enter MMX state, and wait (CVTPI2PS from
    // memory does neither).
    if (!scalar && ((op == 0x2A && rm_is_reg()) || op == 0x2C || op == 0x2D)) access.x87_wait();
    if (op == 0x2A) { // CVTPI2PS / CVTSI2SS
        begin_fp();
        xmm_register result = cpu->xmm[reg];
        if (scalar) { const i32 v = static_cast<i32>(access.template read_rm<u32, Form>()); result.lane[0] = int32_to_float32(v); }
        else { const u64 v = rm_is_reg() ? cpu->mmx_get(rm) : access.read64(access.segment(), access.offset()); result.lane[0] = int32_to_float32(static_cast<i32>(v)); result.lane[1] = int32_to_float32(static_cast<i32>(v >> 32)); }
        finish_fp(&result, scalar ? 1 : 2); cpu->xmm[reg] = result; access.charge(4); return true;
    }
    if (op == 0x2B) { // MOVNTPS
        if (scalar || rm_is_reg()) access.fault(6); if (linear() & 15) access.fault(13); write_vec(cpu->xmm[reg], 16); access.charge(2); return true;
    }
    if (op == 0x2C || op == 0x2D) { // CVTTPS2PI/CVTPS2PI and scalar-to-GPR forms
        begin_fp();
        const xmm_register source = read_vec(scalar ? 4 : 8);
        const auto convert = [&](u32 bits) -> u32 {
            // SSE returns integer indefinite for every invalid input. The binary32 neighbors below
            // +/-2^31 are already exact integers, so these bounds apply to all four rounding modes.
            if ((bits & 0x7fffffff) > 0x4f000000 || bits == 0x4f000000) {
                float_raise(float_flag_invalid);
                return 0x80000000u;
            }
            return static_cast<u32>(op == 0x2C
                ? float32_to_int32_round_to_zero(bits) : float32_to_int32(bits));
        };
        const u32 lo = convert(source.lane[0]);
        if (scalar) {
            finish_fp(nullptr);
            access.template set_gpr<u32>(reg, lo);
        } else {
            const u32 hi = convert(source.lane[1]);
            finish_fp(nullptr);
            cpu->mmx_set(reg, lo | (static_cast<u64>(hi) << 32));
        }
        access.charge(4);
        return true;
    }
    if (op == 0x2E || op == 0x2F) { // UCOMISS / COMISS
        if (scalar) access.fault(6); const u32 a = cpu->xmm[reg].lane[0], b = read_vec(4).lane[0]; begin_fp(); if (sse_denormal(a) || sse_denormal(b)) float_raise(float_flag_denormal); bool unordered = sse_nan(a) || sse_nan(b); if (unordered && ((op == 0x2F) || sse_snan(a) || sse_snan(b))) float_raise(float_flag_invalid); bool equal = false, less = false; if (!unordered) { equal = float32_eq(a, b); less = float32_lt(a, b); } finish_fp(nullptr); cpu->regs.F.CF = unordered || less; cpu->regs.F.PF = unordered ? 0 : 1; cpu->regs.F.ZF = unordered || equal; cpu->regs.F.OF = cpu->regs.F.SF = cpu->regs.F.AF = 0; access.charge(3); return true;
    }
    if (op == 0x50) { // MOVMSKPS
        if (scalar || !rm_is_reg()) access.fault(6); u32 result = 0; for (u32 i = 0; i < 4; i++) result |= (cpu->xmm[rm].lane[i] >> 31) << i; access.template set_gpr<u32>(reg, result); access.charge(1); return true;
    }
    if (op >= 0x54 && op <= 0x57) { // ANDPS/ANDNPS/ORPS/XORPS
        if (scalar) access.fault(6); const xmm_register b = read_vec(16); for (u32 i = 0; i < 4; i++) cpu->xmm[reg].lane[i] = op == 0x54 ? cpu->xmm[reg].lane[i] & b.lane[i] : op == 0x55 ? (~cpu->xmm[reg].lane[i]) & b.lane[i] : op == 0x56                                                                                                ? cpu->xmm[reg].lane[i] | b.lane[i] : cpu->xmm[reg].lane[i] ^ b.lane[i]; access.charge(rm_is_reg() ? 1 : 2); return true;
    }
    if (op >= 0x51 && op <= 0x53) { // SQRTPS, RSQRTPS, RCPPS (+ scalar forms)
        const xmm_register source = read_vec(scalar ? 4 : 16); xmm_register result = cpu->xmm[reg]; const u32 count = scalar ? 1 : 4;
        if (op == 0x51) { begin_fp(); for (u32 i = 0; i < count; i++) { if (sse_denormal(source.lane[i])) float_raise(float_flag_denormal); result.lane[i] = float32_sqrt(source.lane[i]); if (!sse_nan(source.lane[i]) && sse_nan(result.lane[i])) result.lane[i] = 0xffc00000u; } finish_fp(&result, count); }
        else for (u32 i = 0; i < count; i++) result.lane[i] = approximate_reciprocal(source.lane[i], op == 0x52);
        cpu->xmm[reg] = result; access.charge(op == 0x51 ? 18 : 4); return true;
    }
    if (op == 0x58 || op == 0x59 || (op >= 0x5C && op <= 0x5F)) {
        const xmm_register source = read_vec(scalar ? 4 : 16);
        xmm_register result = cpu->xmm[reg];
        begin_fp();
        const u32 count = scalar ? 1 : 4;
        for (u32 i = 0; i < count; i++) {
            const u32 a = result.lane[i], b = source.lane[i];
            result.lane[i] = binary_fp(op, a, b);
            if (op != 0x5d && op != 0x5f && !sse_nan(a) && !sse_nan(b) && sse_nan(result.lane[i]))
                result.lane[i] = 0xffc00000u;
        }
        finish_fp(&result, count);
        cpu->xmm[reg] = result;
        access.charge(op == 0x5e ? 17 : op == 0x59 ? 4 : 3);
        return true;
    }
    if (op == 0xC2) { // CMPPS/CMPSS
        const u32 predicate = access.immediate8() & 7; const xmm_register source = read_vec(scalar ? 4 : 16); xmm_register result = cpu->xmm[reg]; begin_fp(); const u32 count = scalar ? 1 : 4; for (u32 i = 0; i < count; i++) { const u32 a = result.lane[i], b = source.lane[i]; if (sse_denormal(a) || sse_denormal(b)) float_raise(float_flag_denormal); const bool unordered = sse_nan(a) || sse_nan(b); if (unordered && ((predicate & 3) == 1 || (predicate & 3) == 2 || sse_snan(a) || sse_snan(b))) float_raise(float_flag_invalid); const bool eq = !unordered && float32_eq(a, b), lt = !unordered && float32_lt(a, b), le = eq || lt; const bool truth = predicate == 0 ? eq : predicate == 1 ? lt : predicate == 2                                    ? le : predicate == 3                                    ? unordered : predicate == 4                                    ? !eq : predicate == 5                                    ? !lt : predicate == 6                                    ? !le : !unordered; result.lane[i] = truth ? 0xFFFFFFFFu : 0; } finish_fp(&result, count); cpu->xmm[reg] = result; access.charge(3); return true;
    }
    if (op == 0xC6) { // SHUFPS
        if (scalar) access.fault(6); const u32 order = access.immediate8(); const xmm_register a = cpu->xmm[reg], b = read_vec(16); xmm_register result{}; result.lane[0] = a.lane[order & 3]; result.lane[1] = a.lane[(order >> 2) & 3]; result.lane[2] = b.lane[(order >> 4) & 3]; result.lane[3] = b.lane[(order >> 6) & 3]; cpu->xmm[reg] = result; access.charge(2); return true;
    }
    return false;
}

template<typename T>
static constexpr T mmx_sat_unsigned(i64 value) {
    constexpr i64 hi = std::numeric_limits<T>::max();
    return static_cast<T>(std::clamp<i64>(value, 0, hi));
}

template<typename T>
static constexpr T mmx_lane(u64 value, u32 lane) {
    return static_cast<T>(value >> (lane * sizeof(T) * 8));
}

template<typename T>
static constexpr u64 mmx_put(u64 value, u32 lane, T part) {
    constexpr u32 bits = sizeof(T) * 8;
    const u32 shift = lane * bits;
    const u64 mask = (bits == 64 ? ~0ull : ((1ull << bits) - 1)) << shift;
    return (value & ~mask) | ((static_cast<u64>(part) << shift) & mask);
}

// RDMSR: EDX:EAX = MSR[ECX]. WRMSR: MSR[ECX] = EDX:EAX. Unknown or read-only indices raise #GP.
template<variants V>
void core<V>::msr_instruction(bool write) {
    const u32 index = regs.ECX;
    if (!write) {
        u64 value;
        switch (index) {
            // IA32_PLATFORM_ID. Family-6 Windows probes this read-only MSR while CONFIGMG
            // initializes; #GP here aborts Windows boot. Platform ID zero is a valid PII/PIII
            // package value.
            case 0x17: value = 0; break;
            case 0x1b:
                if (!apic_present) fault(13);
                value = apic_base.value; break;
            case 0x2a: value = p6_poweron.read(); break; // P6 RESET clock-ratio straps
            // Pentium II shares 8B with the fourth backside-L2 data chunk.
            // Later P6 variants retain the zero BIOS signature behavior.
            case 0x8B:
                if constexpr (V == v80686_p2) {
                    if (!p6_l2.read(index, value)) fault(13);
                } else value = 0;
                break;
            case 0x88: case 0x89: case 0x8A:
            case 0x116: case 0x118: case 0x119: case 0x11B: case 0x11E:
                if constexpr (V == v80686_p2) {
                    if (!p6_l2.read(index, value)) fault(13);
                } else fault(13);
                break;
            case 0x10: value = ci_timestamp() + tsc_offset; break;
            case 0x174: value = msr_sysenter_cs; break;
            case 0x175: value = msr_sysenter_esp; break;
            case 0x176: value = msr_sysenter_eip; break;
            case 0x277:
                if constexpr (traits::isa_pat) value = pat.value;
                else fault(13);
                break;
            default:
                if (!mtrr.read(index, value)) fault(13);
                break;
        }
        regs.EAX = static_cast<u32>(value);
        regs.EDX = static_cast<u32>(value >> 32);
    } else {
        const u64 value = regs.EAX | (static_cast<u64>(regs.EDX) << 32);
        switch (index) {
            case 0x10: tsc_offset = value - ci_timestamp(); break;
            // IA32_BIOS_UPDT_TRIG is write-only; like real silicon given a non-matching payload,
            // accept and ignore it without raising #GP.
            case 0x79: break;
            case 0x1b: {
                const u32 previous = apic_base.value;
                if (!apic_present || !apic_base.write(value)) fault(13);
                if (apic_base_changed) apic_base_changed(bus_ptr, previous);
                virtual_end() = true; // WRMSR is serializing; CPUID sees the new enable.
                break;
            }
            case 0x2a:
                if (!p6_poweron.write(value)) fault(13);
                virtual_end() = true; // WRMSR is serializing.
                break;
            case 0x8B:
                if constexpr (V == v80686_p2) {
                    if (!p6_l2.write(index, value)) fault(13);
                    virtual_end() = true;
                } else if (value != 0) fault(13);
                break;
            case 0x88: case 0x89: case 0x8A:
            case 0x116: case 0x118: case 0x119: case 0x11A: case 0x11E:
                if constexpr (V == v80686_p2) {
                    if (!p6_l2.write(index, value)) fault(13);
                    virtual_end() = true;
                } else fault(13);
                break;
            case 0x174: msr_sysenter_cs = static_cast<u32>(value); break;
            case 0x175: msr_sysenter_esp = static_cast<u32>(value); break;
            case 0x176: msr_sysenter_eip = static_cast<u32>(value); break;
            default:
                if (index == 0x277) {
                    if constexpr (traits::isa_pat) {
                        if (!pat.write(value)) fault(13);
                    } else fault(13);
                } else if (!mtrr.write(index, value)) fault(13);
                // Software must follow Intel's PAT cache/TLB update protocol.
                flush_tlb(true);
                invalidate_stack_cache();
#if defined(PC_MEMORY_TIMING)
                if (memory_observer && memory_observer->active)
                    for (auto &model : memory_observer->models) model.flush_translations();
#endif
                if (block_boundary) block_boundary(bus_ptr);
                virtual_end() = true;
                break;
        }
    }
}

// RDPMC: above CPL0 in protected mode it needs CR4.PCE.
template<variants V>
void core<V>::rdpmc_instruction() {
    if ((regs.CR0 & 1) && cpl() != 0 && !(regs.CR4 & (1u << 8))) fault(13);
    if (regs.ECX > 1) fault(13);
    const u64 value = regs.ECX == 0 ? ci_timestamp() : 0;
    regs.EAX = static_cast<u32>(value);
    regs.EDX = static_cast<u32>(value >> 32);
}

// SYSENTER (to CPL0) and SYSEXIT (to CPL3) through the SYSENTER MSRs, with flat CS/SS.
template<variants V>
void core<V>::sysenter_instruction(bool exit) {
    if (!(regs.CR0 & 1) || !(msr_sysenter_cs & 0xFFFCu)) fault(13);
    const auto flat_segment = [&](u32 segment, u16 selector, u8 privilege, bool write) {
        if (segment == SEG_CS) regs.CS = selector;
        else regs.SS = selector;
        auto &cache = segd[segment];
        cache.base = 0; cache.limit = 0xFFFFFFFFu; cache.db = true;
        cache.wr = true; cache.ed = false; cache.flat = true;
        cache.flat_write = write; cache.valid = true; cache.pl = privilege;
    };
    if (!exit) {
        flat_segment(SEG_CS, static_cast<u16>(msr_sysenter_cs & 0xFFFCu), 0, false);
        flat_segment(SEG_SS, static_cast<u16>((msr_sysenter_cs + 8) & 0xFFFCu), 0, true);
        regs.EIP = msr_sysenter_eip;
        regs.ESP = msr_sysenter_esp;
        regs.F.VM = regs.F.RF = regs.F.IF = false;
    } else {
        if (cpl() != 0) fault(13);
        flat_segment(SEG_CS,
                     static_cast<u16>(((msr_sysenter_cs + 16) & 0xFFFCu) | 3),
                     3, false);
        flat_segment(SEG_SS,
                     static_cast<u16>(((msr_sysenter_cs + 24) & 0xFFFCu) | 3),
                     3, true);
        regs.EIP = regs.EDX;
        regs.ESP = regs.ECX;
        regs.F.VM = regs.F.RF = false;
    }
    native_mask_refresh();
    virtual_end() = true;
}

template<variants V>
template<i32 FixedOpcode2, i32 FixedSubop, typename core<V>::rm_form Form, i32 FixedOsize,
         bool AssumeHostMmu>
[[gnu::always_inline]] bool core<V>::ins_0f686_impl(core *cpu) {
    const u8 op = FixedOpcode2 >= 0 ? static_cast<u8>(FixedOpcode2) : cpu->d.opcode2;
    if (op == 0x0B) cpu->fault(6); // UD2 is an intentional, architecturally stable #UD encoding.
    if (p6_hint_nop_0f(op)) { // NOP Ev: the operand is decoded, never read, and cannot fault
        cpu->template prepare_modrm<Form>();
        cpu->d.cyc += 1;
        return true;
    }
    if (op == 0x33) { // RDPMC
        cpu->rdpmc_instruction();
        cpu->d.cyc += 6;
        return true;
    }
    if (op == 0x30 || op == 0x32) { // WRMSR / RDMSR
        if ((cpu->regs.CR0 & 1) && cpu->cpl() != 0) cpu->fault(13);
        cpu->msr_instruction(op == 0x30);
        cpu->d.cyc += 8;
        return true;
    }
    if (op == 0x34 || op == 0x35) { // SYSENTER / SYSEXIT
        cpu->sysenter_instruction(op == 0x35);
        cpu->d.cyc += 6;
        return true;
    }
    if (op >= 0x40 && op <= 0x4F) { // CMOVcc Gv,Ev: the source is read even when false.
        if (cpu->d.rep) cpu->fault(6);
        cpu->template prepare_modrm<Form>();
        const u32 reg = (cpu->d.modrm >> 3) & 7;
        const bool osize32 = FixedOsize >= 0 ? FixedOsize != 0 : cpu->d.osize32;
        if (osize32) {
            const u32 value = cpu->template read_rm_form<u32, Form, false, AssumeHostMmu>();
            if (cc_taken(cpu->regs.F, op & 0x0F)) *cpu->reg32[reg] = value;
        } else {
            const u16 value = cpu->template read_rm_form<u16, Form, false, AssumeHostMmu>();
            if (cc_taken(cpu->regs.F, op & 0x0F)) *cpu->reg16[reg] = value;
        }
        cpu->d.cyc += (Form == rm_form::memory || (Form == rm_form::dynamic && !cpu->d.ea_is_reg)) ? 2 : 1;
        return true;
    }
    simd_access<false, AssumeHostMmu> access{cpu};
    return mmx_body<FixedOpcode2, Form>(cpu, access);
}

template<variants V> template<i32 FixedOpcode2, typename core<V>::rm_form Form, typename Access>
[[gnu::always_inline]] bool core<V>::mmx_body(core *cpu, Access &access) {
    const u8 op = FixedOpcode2 >= 0 ? static_cast<u8>(FixedOpcode2) : access.opcode2();
    if (!traits::isa_mmx) return false;
    if (op == 0x77) { // EMMS
        if (access.rep() || access.osize32() != cpu->segd[SEG_CS].db) access.fault(6);
        if (cpu->regs.CR0 & 0x04) access.fault(6);
        if (cpu->regs.CR0 & 0x08) access.fault(7);
        access.x87_wait(); // EMMS, as every MMX instruction, waits
        cpu->fpu.emms();
        access.charge(1);
        return true;
    }

    const bool mmx_opcode = original_mmx_modrm_0f(op);
    if (!mmx_opcode) return false;
    // 66 is reserved on original MMX and becomes a mandatory-prefix opcode-map selector for SSE2.
    if (access.rep() || access.osize32() != cpu->segd[SEG_CS].db) access.fault(6);
    if (cpu->regs.CR0 & 0x04) access.fault(6);
    if (cpu->regs.CR0 & 0x08) access.fault(7);
    access.x87_wait();
    access.template prepare_modrm<Form>();
    const u32 dst = (access.modrm() >> 3) & 7;
    const auto rm_is_reg = [&] {
        if constexpr (Form == rm_form::reg) return true;
        if constexpr (Form == rm_form::memory) return false;
        return access.is_reg();
    };
    const auto read_qword = [&]() -> u64 {
        if (rm_is_reg()) return cpu->mmx_get(access.modrm() & 7);
#if defined(EMUSYNE_X64_PARA)
        if (X87::core::host_simd_semantics(cpu->fpu.mode) && op >= 0x60 && op <= 0x62)
            return access.template read<u32>(access.segment(), access.offset());
#endif
        return access.read64(access.segment(), access.offset());
    };
    const auto write_qword_rm = [&](u64 value) {
        if (rm_is_reg()) cpu->mmx_set(access.modrm() & 7, value);
        else access.write64(access.segment(), access.offset(), value);
    };
    if (op == 0x6E) { // MOVD mm,r/m32
        const u32 value = access.template read_rm<u32, Form>();
        cpu->mmx_set(dst, value);
        access.charge(rm_is_reg() ? 1 : 2);
        return true;
    }
    if (op == 0x6F) { cpu->mmx_set(dst, read_qword()); access.charge(rm_is_reg() ? 1 : 2); return true; }
    if (op == 0x7E) { // MOVD r/m32,mm
        const u32 value = static_cast<u32>(cpu->fpu.mmx_peek(dst));
        if (!rm_is_reg()) access.probe(access.segment(), access.offset(), 4, true);
        access.template write_rm<u32, Form>(value);
        cpu->begin_mmx();
        access.charge(rm_is_reg() ? 1 : 2);
        return true;
    }
    if (op == 0x7F) { const u64 value = cpu->fpu.mmx_peek(dst); if (!rm_is_reg()) access.probe(access.segment(), access.offset(), 8, true); write_qword_rm(value); cpu->begin_mmx(); access.charge(rm_is_reg() ? 1 : 2); return true; }
    if (op >= 0x71 && op <= 0x73) { // immediate packed shifts; ModR/M must name an MM register
        if (!rm_is_reg()) access.fault(6);
        const u32 sub = (access.modrm() >> 3) & 7;
        const u32 count = access.immediate8();
        u64 a = cpu->mmx_get(access.modrm() & 7), r = 0;
        if (op == 0x71) {
            if (sub != 2 && sub != 4 && sub != 6) access.fault(6);
            for (u32 i = 0; i < 4; i++) {
                const u16 v = mmx_lane<u16>(a, i);
                const u16 q = sub == 2 ? (count > 15 ? 0 : v >> count)
                            : sub == 4         ? static_cast<u16>(count > 15 ? (static_cast<i16>(v) < 0 ? -1 : 0)
                                                                    : static_cast<i16>(v) >> count)
                                       : (count > 15 ? 0 : static_cast<u16>(v << count));
                r = mmx_put(r, i, q);
            }
        } else if (op == 0x72) {
            if (sub != 2 && sub != 4 && sub != 6) access.fault(6);
            for (u32 i = 0; i < 2; i++) {
                const u32 v = mmx_lane<u32>(a, i);
                const u32 q = sub == 2 ? (count > 31 ? 0 : v >> count)
                            : sub == 4         ? static_cast<u32>(count > 31 ? (static_cast<i32>(v) < 0 ? -1 : 0)
                                                                    : static_cast<i32>(v) >> count)
                                       : (count > 31 ? 0 : v << count);
                r = mmx_put(r, i, q);
            }
        } else {
            if (sub != 2 && sub != 6) access.fault(6);
            r = count > 63 ? 0 : sub == 2 ? a >> count : a << count;
        }
        cpu->mmx_set(access.modrm() & 7, r);
        access.charge(1);
        return true;
    }

    const u64 b = read_qword();
    const u64 a = cpu->mmx_get(dst);
    u64 r = 0;
    switch (op) {
        case 0x60: case 0x68: { // PUNPCKL/HBW
            const u32 base = op == 0x68 ? 4 : 0;
            for (u32 i = 0; i < 4; i++) {
                r = mmx_put(r, i * 2, mmx_lane<u8>(a, base + i));
                r = mmx_put(r, i * 2 + 1, mmx_lane<u8>(b, base + i));
            }
            break;
        }
        case 0x61: case 0x69: { // PUNPCKL/HWD
            const u32 base = op == 0x69 ? 2 : 0;
            for (u32 i = 0; i < 2; i++) {
                r = mmx_put(r, i * 2, mmx_lane<u16>(a, base + i));
                r = mmx_put(r, i * 2 + 1, mmx_lane<u16>(b, base + i));
            }
            break;
        }
        case 0x62: case 0x6A: { // PUNPCKL/HDQ
            const u32 base = op == 0x6A ? 1 : 0;
            r = mmx_put(r, 0, mmx_lane<u32>(a, base));
            r = mmx_put(r, 1, mmx_lane<u32>(b, base));
            break;
        }
        case 0x63: // PACKSSWB
            for (u32 i = 0; i < 4; i++) r = mmx_put(r, i, mmx_sat_signed<i8>(static_cast<i16>(mmx_lane<u16>(a, i))));
            for (u32 i = 0; i < 4; i++) r = mmx_put(r, i + 4, mmx_sat_signed<i8>(static_cast<i16>(mmx_lane<u16>(b, i))));
            break;
        case 0x67: // PACKUSWB
            for (u32 i = 0; i < 4; i++) r = mmx_put(r, i, mmx_sat_unsigned<u8>(static_cast<i16>(mmx_lane<u16>(a, i))));
            for (u32 i = 0; i < 4; i++) r = mmx_put(r, i + 4, mmx_sat_unsigned<u8>(static_cast<i16>(mmx_lane<u16>(b, i))));
            break;
        case 0x6B: // PACKSSDW
            for (u32 i = 0; i < 2; i++) r = mmx_put(r, i, mmx_sat_signed<i16>(static_cast<i32>(mmx_lane<u32>(a, i))));
            for (u32 i = 0; i < 2; i++) r = mmx_put(r, i + 2, mmx_sat_signed<i16>(static_cast<i32>(mmx_lane<u32>(b, i))));
            break;
        case 0x64: case 0x74: // PCMPGTB / PCMPEQB
            for (u32 i = 0; i < 8; i++) r = mmx_put(r, i, static_cast<u8>((op == 0x64 ? static_cast<i8>(mmx_lane<u8>(a, i)) > static_cast<i8>(mmx_lane<u8>(b, i)) : mmx_lane<u8>(a, i) == mmx_lane<u8>(b, i)) ? 0xFF : 0));
            break;
        case 0x65: case 0x75: // PCMPGTW / PCMPEQW
            for (u32 i = 0; i < 4; i++) r = mmx_put(r, i, static_cast<u16>((op == 0x65 ? static_cast<i16>(mmx_lane<u16>(a, i)) > static_cast<i16>(mmx_lane<u16>(b, i)) : mmx_lane<u16>(a, i) == mmx_lane<u16>(b, i)) ? 0xFFFF : 0));
            break;
        case 0x66: case 0x76: // PCMPGTD / PCMPEQD
            for (u32 i = 0; i < 2; i++) r = mmx_put(r, i, static_cast<u32>((op == 0x66 ? static_cast<i32>(mmx_lane<u32>(a, i)) > static_cast<i32>(mmx_lane<u32>(b, i)) : mmx_lane<u32>(a, i) == mmx_lane<u32>(b, i)) ? 0xFFFFFFFFu : 0));
            break;
        case 0xD1: case 0xE1: case 0xF1: { // PSRLW/PSRAW/PSLLW
            const u32 count = b > 255 ? 256 : static_cast<u32>(b);
            for (u32 i = 0; i < 4; i++) { const u16 v = mmx_lane<u16>(a, i); const u16 q = op == 0xD1 ? (count > 15 ? 0 : v >> count) : op == 0xE1 ? static_cast<u16>(count > 15 ? (static_cast<i16>(v) < 0 ? -1 : 0) : static_cast<i16>(v) >> count) : (count > 15 ? 0 : static_cast<u16>(v << count)); r = mmx_put(r, i, q); }
            break;
        }
        case 0xD2: case 0xE2: case 0xF2: { // PSRLD/PSRAD/PSLLD
            const u32 count = b > 255 ? 256 : static_cast<u32>(b);
            for (u32 i = 0; i < 2; i++) { const u32 v = mmx_lane<u32>(a, i); const u32 q = op == 0xD2 ? (count > 31 ? 0 : v >> count) : op == 0xE2 ? static_cast<u32>(count > 31 ? (static_cast<i32>(v) < 0 ? -1 : 0) : static_cast<i32>(v) >> count) : (count > 31 ? 0 : v << count); r = mmx_put(r, i, q); }
            break;
        }
        case 0xD3: case 0xF3: { const u32 count = b > 255 ? 256 : static_cast<u32>(b); r = count > 63 ? 0 : op == 0xD3 ? a >> count : a << count; break; }
        case 0xD5: for (u32 i = 0; i < 4; i++) r = mmx_put(r, i, static_cast<u16>(static_cast<i16>(mmx_lane<u16>(a, i)) * static_cast<i16>(mmx_lane<u16>(b, i)))); break;
        case 0xE5: for (u32 i = 0; i < 4; i++) r = mmx_put(r, i, static_cast<u16>((static_cast<i32>(static_cast<i16>(mmx_lane<u16>(a, i))) * static_cast<i32>(static_cast<i16>(mmx_lane<u16>(b, i)))) >> 16)); break;
        case 0xF5: for (u32 i = 0; i < 2; i++) { const u32 p0 = static_cast<u32>(static_cast<i32>(static_cast<i16>(mmx_lane<u16>(a, i * 2))) * static_cast<i32>(static_cast<i16>(mmx_lane<u16>(b, i * 2)))); const u32 p1 = static_cast<u32>(static_cast<i32>(static_cast<i16>(mmx_lane<u16>(a, i * 2 + 1))) * static_cast<i32>(static_cast<i16>(mmx_lane<u16>(b, i * 2 + 1)))); r = mmx_put(r, i, p0 + p1); } break;
        case 0xDB: r = a & b; break; case 0xDF: r = (~a) & b; break; case 0xEB: r = a | b; break; case 0xEF: r = a ^ b; break;
#define X86_MMX_LANES(bits, count, expression) do { for (u32 i=0;i<count;i++){ using U=u##bits; using S=i##bits; const U av=mmx_lane<U>(a,i), bv=mmx_lane<U>(b,i); r=mmx_put(r,i,static_cast<U>(expression)); } } while (false)
        case 0xD8: X86_MMX_LANES(8, 8, av > bv ? av - bv : 0); break;
        case 0xD9: X86_MMX_LANES(16, 4, av > bv ? av - bv : 0); break;
        case 0xDC: X86_MMX_LANES(8, 8, std::min<u32>(255u, static_cast<u32>(av) + bv)); break;
        case 0xDD: X86_MMX_LANES(16, 4, std::min<u32>(65535u, static_cast<u32>(av) + bv)); break;
        case 0xE8: X86_MMX_LANES(8, 8, mmx_sat_signed<S>(static_cast<S>(av) - static_cast<S>(bv))); break;
        case 0xE9: X86_MMX_LANES(16, 4, mmx_sat_signed<S>(static_cast<S>(av) - static_cast<S>(bv))); break;
        case 0xEC: X86_MMX_LANES(8, 8, mmx_sat_signed<S>(static_cast<S>(av) + static_cast<S>(bv))); break;
        case 0xED: X86_MMX_LANES(16, 4, mmx_sat_signed<S>(static_cast<S>(av) + static_cast<S>(bv))); break;
        case 0xF8: X86_MMX_LANES(8, 8, av - bv); break; case 0xF9: X86_MMX_LANES(16, 4, av - bv); break; case 0xFA: X86_MMX_LANES(32, 2, av - bv); break;
        case 0xFC: X86_MMX_LANES(8, 8, av + bv); break; case 0xFD: X86_MMX_LANES(16, 4, av + bv); break; case 0xFE: X86_MMX_LANES(32, 2, av + bv); break;
#undef X86_MMX_LANES
        default: return false;
    }
    cpu->mmx_set(dst, r);
    access.charge((op == 0xD5 || op == 0xE5 || op == 0xF5) ? 3 : rm_is_reg() ? 1 : 2);
    return true;
}

template<variants V>
void core<V>::native_simd_exact(decoded_cell &cell, u32 prefix, u32 guest_eip, u64 operand,
                                u64 operand_high, u32 bytes) {
    prepare_direct_ci_exception(cell);
    regs.EIP = guest_eip;
    start_regs.EIP = guest_eip;
    d.start_IP = guest_eip;
    native_settle_prefix = prefix;
    const bool virtual_end_before = virtual_end();
    const bool host_mmu = cached_chain_host_mmu;
    if (cell.prefix_cycles & (decoded_cell_checked_memory | decoded_cell_checked_write))
        cached_chain_host_mmu = false;
    simd_service_access access{this, &cell};
    if (bytes && !cell.ea.is_reg) {
        __builtin_memcpy(access.replay, &operand, 8);
        __builtin_memcpy(access.replay + 8, &operand_high, 8);
        access.replay_bytes = bytes;
        access.replay_offset = access.offset();
    }
    bool handled;
    if (traits::isa_mmx && original_mmx_0f(cell.opcode2)) {
        handled = cell.ea.is_reg || cell.opcode2 == 0x77
            ? mmx_body<-1, rm_form::reg>(this, access)
            : mmx_body<-1, rm_form::memory>(this, access);
    } else {
        handled = cell.ea.is_reg
            ? sse_body<-1, rm_form::reg>(this, access)
            : sse_body<-1, rm_form::memory>(this, access);
    }
    if (!handled) fault(6);
    cached_chain_host_mmu = host_mmu;
    executing_cell = nullptr;
    if (virtual_end() && !virtual_end_before) native_checked_write_self_invalidated = true;
}
