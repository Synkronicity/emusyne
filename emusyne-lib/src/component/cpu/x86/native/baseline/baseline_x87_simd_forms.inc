    static bool baseline_x87_memory_write(u32 form) {
        using L = baseline_template_library;
        return form == L::X87_FST32 || form == L::X87_FSTP32 || form == L::X87_FST64 ||
               form == L::X87_FSTP64 || form == L::X87_FIST32 || form == L::X87_FISTP32 ||
               form == L::X87_FISTP64 || form == L::X87_FNSTCW || form == L::X87_FIST16 ||
               form == L::X87_FISTP16 || form == L::X87_FNSTSW;
    }

    static u32 baseline_x87_memory_width(u32 form) {
        using L = baseline_template_library;
        if (form == L::X87_FLDCW || form == L::X87_FNSTCW || form == L::X87_FNSTSW ||
            (form >= L::X87_IARITH16 && form < L::X87_IARITH16 + 6) ||
            form == L::X87_FICOM16 || form == L::X87_FICOMP16 || form == L::X87_FILD16 ||
            form == L::X87_FIST16 || form == L::X87_FISTP16)
            return 0;
        if (form == L::X87_FLD64 || form == L::X87_FST64 || form == L::X87_FSTP64 ||
            (form >= L::X87_ARITH64 && form < L::X87_ARITH64 + 6) ||
            form == L::X87_FCOM64 || form == L::X87_FCOMP64 || form == L::X87_FILD64 ||
            form == L::X87_FISTP64)
            return 2;
        return 1;
    }

    static u32 baseline_x87_memory_form(const cell_t &c) {
        using L = baseline_template_library;
        if (!c.has_modrm || c.ea.is_reg || c.has_lock) return L::X87_FORMS;
        const u8 rf = static_cast<u8>((c.modrm >> 3) & 7);
        if (c.opcode == 0xD9)
            return rf == 0 ? L::X87_FLD32 : rf == 2 ? L::X87_FST32
                 : rf == 3                           ? L::X87_FSTP32 : rf == 5                           ? L::X87_FLDCW
                 : rf == 7                           ? L::X87_FNSTCW : L::X87_FORMS;
        if (c.opcode == 0xDD)
            return rf == 0 ? L::X87_FLD64 : rf == 2 ? L::X87_FST64
                 : rf == 3                           ? L::X87_FSTP64 : rf == 7                           ? L::X87_FNSTSW : L::X87_FORMS;
        // add, mul, (compare, compare-pop), sub, subr, div, divr
        static constexpr u32 arith_op[8] = {0, 1, 8, 8, 2, 3, 4, 5};
        if ((c.opcode == 0xD8 || c.opcode == 0xDC) && arith_op[rf] < 6)
            return (c.opcode == 0xD8 ? L::X87_ARITH32 : L::X87_ARITH64) + arith_op[rf];
        if ((c.opcode == 0xD8 || c.opcode == 0xDC) && (rf == 2 || rf == 3))
            return (c.opcode == 0xD8 ? L::X87_FCOM32 : L::X87_FCOM64) + (rf - 2);
        if (c.opcode == 0xDB && rf == 0) return L::X87_FILD32;
        if (c.opcode == 0xDF && rf == 5) return L::X87_FILD64;
        if (c.opcode == 0xDB && rf == 2) return L::X87_FIST32;
        if (c.opcode == 0xDB && rf == 3) return L::X87_FISTP32;
        if (c.opcode == 0xDF && rf == 7) return L::X87_FISTP64;
        if ((c.opcode == 0xDA || c.opcode == 0xDE) && arith_op[rf] < 6)
            return (c.opcode == 0xDA ? L::X87_IARITH32 : L::X87_IARITH16) + arith_op[rf];
        if ((c.opcode == 0xDA || c.opcode == 0xDE) && (rf == 2 || rf == 3))
            return (c.opcode == 0xDA ? L::X87_FICOM32 : L::X87_FICOM16) + (rf - 2);
        if (c.opcode == 0xDF && rf == 0) return L::X87_FILD16;
        if (c.opcode == 0xDF && rf == 2) return L::X87_FIST16;
        if (c.opcode == 0xDF && rf == 3) return L::X87_FISTP16;
        return L::X87_FORMS;
    }

    struct baseline_simd_shape {
        u32 form{baseline_template_library::SIMD_FORMS};
        bool memory{}, write{};
        u32 width{};
        i64 dst{}, src{};
        u32 gpr{};
        u32 count{};
        u64 index_lo{}, index_hi{};
    };
    static baseline_simd_shape baseline_simd_form(const cell_t &c, bool cs32,
                                                  const x86_mir_layout &layout) {
        using L = baseline_template_library;
        baseline_simd_shape s;
        // 66 selects SSE2 encodings and F2 SSE2's scalar double ones (#UD on these models), F3
        // SSE's scalar single ones; LOCK is #UD.
        if (c.opcode != 0x0f || c.has_lock || c.osize32 != cs32 ||
            (c.rep && (c.rep != 0xf3 || !C::traits::isa_sse)))
            return {};
        const bool scalar = c.rep == 0xf3;
        const u8 op = c.opcode2;
        const u32 reg = (c.modrm >> 3) & 7, rm = c.modrm & 7;
        const auto mm = [&](u32 r) { return layout.fmmx + static_cast<i64>(r) * 8; };
        const auto xmm = [&](u32 r) { return layout.xmm + static_cast<i64>(r) * 16; };
        const auto form = [&](u32 f, i64 dst, i64 src, u32 width = 0, bool write = false) {
            s.form = f;
            s.dst = dst;
            s.src = src;
            s.memory = width != 0;
            s.width = width;
            s.write = write;
            return s;
        };
        static constexpr u8 mmx_ops[L::SIMD_MMX_BIN_OPS] = {
            0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6a, 0x6b, 0x74,
            0x75, 0x76, 0xd1, 0xd2, 0xd3, 0xd5, 0xd8, 0xd9, 0xdb, 0xdc, 0xdd, 0xdf, 0xe1,
            0xe2, 0xe5, 0xe8, 0xe9, 0xeb, 0xec, 0xed, 0xef, 0xf1, 0xf2, 0xf3, 0xf5, 0xf8,
            0xf9, 0xfa, 0xfc, 0xfd, 0xfe,
            0xda, 0xde, 0xe0, 0xe3, 0xe4, 0xea, 0xee, 0xf6}; // the last eight are Katmai's
        if (scalar) {
            if (!katmai_xmm_0f(op)) return {};
            const bool memory = !c.ea.is_reg;
            const u32 m = memory ? 1u : 0u;
            switch (op) {
                case 0x10: // MOVSS xmm, xmm/m32
                    return memory ? form(L::SIMD_SSE_MOVSS + 1, xmm(reg), 0, 4)
                                  : form(L::SIMD_SSE_MOVSS, xmm(reg), xmm(rm));
                case 0x11: // MOVSS xmm/m32, xmm
                    return memory ? form(L::SIMD_SSE_MOVSS + 2, 0, xmm(reg), 4, true)
                                  : form(L::SIMD_SSE_MOVSS, xmm(rm), xmm(reg));
                case 0x58: case 0x59: case 0x5c: case 0x5e: {
                    const u32 kind = op == 0x58 ? 0 : op == 0x59 ? 1 : op == 0x5c                             ? 2 : 3;
                    return form(L::SIMD_SSE_ARITH_SS + m * 4 + kind, xmm(reg),
                                memory ? 0 : xmm(rm), memory ? 4 : 0);
                }
                case 0x5d: case 0x5f:
                    return form(L::SIMD_SSE_MINMAX + 4 + m * 2 + (op == 0x5f), xmm(reg),
                                memory ? 0 : xmm(rm), memory ? 4 : 0);
                case 0xc2:
                    return form(L::SIMD_SSE_CMP + 16 + m * 8 + (c.immediate0 & 7u), xmm(reg),
                                memory ? 0 : xmm(rm), memory ? 4 : 0);
                case 0x51:
                    return form(L::SIMD_SSE_SQRT + 2 + m, xmm(reg), memory ? 0 : xmm(rm),
                                memory ? 4 : 0);
                case 0x52: case 0x53:
                    return form(L::SIMD_SSE_RCP + 4 + m * 2 + (op == 0x52), xmm(reg),
                                memory ? 0 : xmm(rm), memory ? 4 : 0);
                case 0x2c: case 0x2d: // CVTTSS2SI / CVTSS2SI r32, xmm/m32
                    s.gpr = reg;
                    return form(L::SIMD_CVTSS2SI + m * 2 + (op == 0x2c), 0,
                                memory ? 0 : xmm(rm), memory ? 4 : 0);
                case 0x2a: // CVTSI2SS xmm, r/m32
                    if (!memory) s.gpr = rm;
                    return form(L::SIMD_CVTSI2SS + m, xmm(reg), 0, memory ? 4 : 0);
                default: return {};
            }
        }
        // LDMXCSR / STMXCSR m32 (0F AE /2, /3) and SFENCE (0F AE F8).
        if (C::traits::isa_sse && op == 0xae && !c.ea.is_reg && (reg == 2 || reg == 3))
            return form(L::SIMD_MXCSR + (reg == 3), 0, 0, 4, reg == 3);
        if (C::traits::isa_sse && op == 0xae && c.modrm == 0xf8) return form(L::SIMD_SFENCE, 0, 0);
        if (C::traits::isa_mmx && original_mmx_0f(op)) {
            if (op == 0x77) return form(L::SIMD_EMMS, 0, 0);
            const bool memory = !c.ea.is_reg;
            switch (op) {
                case 0x6e: return memory ? form(L::SIMD_MMX_MOVE + 2, mm(reg), 0, 4)
                                         : (s.gpr = rm, form(L::SIMD_MMX_MOVE + 5, mm(reg), 0));
                case 0x6f: return memory ? form(L::SIMD_MMX_MOVE + 1, mm(reg), 0, 8)
                                         : form(L::SIMD_MMX_MOVE, mm(reg), mm(rm));
                case 0x7e: return memory ? form(L::SIMD_MMX_MOVE + 4, 0, mm(reg), 4, true)
                                         : (s.gpr = rm, form(L::SIMD_MMX_MOVE + 6, 0, mm(reg)));
                case 0x7f: return memory ? form(L::SIMD_MMX_MOVE + 3, 0, mm(reg), 8, true)
                                         : form(L::SIMD_MMX_MOVE, mm(rm), mm(reg));
                case 0x71: case 0x72: case 0x73: {
                    // [op - 0x71][reg field / 2]: psrl, psra, psll; PSRAQ does not exist.
                    static constexpr u32 kinds[3][4] = {{8, 0, 1, 2}, {8, 3, 4, 5},
                                                        {8, 6, 8, 7}};
                    const u32 kind = (reg & 1) ? 8u : kinds[op - 0x71][reg >> 1];
                    if (memory || kind == 8) return {};
                    s.count = std::min<u32>(c.immediate0 & 0xffu, 64u);
                    return form(L::SIMD_MMX_SHIFT_IMM + kind, mm(rm), 0);
                }
                default: break;
            }
        }
        const bool katmai_mmx = C::traits::isa_sse && katmai_mmx_0f(op);
        if (katmai_mmx && op == 0xe7) // MOVNTQ m64, mm: MOVQ's store (a register form is #UD)
            return c.ea.is_reg ? baseline_simd_shape{}
                               : form(L::SIMD_MMX_MOVE + 3, 0, mm(reg), 8, true);
        if (katmai_mmx && op == 0x70) { // PSHUFW mm, mm/m64, imm8
            u8 index[8];
            for (u32 word = 0; word < 4; ++word)
                for (u32 byte = 0; byte < 2; ++byte)
                    index[word * 2 + byte] =
                        static_cast<u8>(((c.immediate0 >> (word * 2)) & 3u) * 2 + byte);
            std::memcpy(&s.index_lo, index, 8);
            const bool memory = !c.ea.is_reg;
            return form(L::SIMD_PSHUFW + (memory ? 1 : 0), mm(reg), memory ? 0 : mm(rm),
                        memory ? 8 : 0);
        }
        if ((C::traits::isa_mmx && original_mmx_modrm_0f(op)) || katmai_mmx) {
            for (u32 n = 0; n < L::SIMD_MMX_BIN_OPS; ++n) {
                if (mmx_ops[n] != op || (n >= 44 && !katmai_mmx)) continue;
                const bool memory = !c.ea.is_reg;
                return form(L::SIMD_MMX_BIN + (memory ? L::SIMD_MMX_BIN_OPS : 0) + n,
                            mm(reg), memory ? 0 : mm(rm), memory ? 8 : 0);
            }
            return {};
        }
        if (!C::traits::isa_sse || !katmai_xmm_0f(op)) return {};
        const bool memory = !c.ea.is_reg;
        switch (op) {
            case 0x10: case 0x28: // MOVUPS / MOVAPS loads
                return memory ? form(L::SIMD_SSE_MOVE + (op == 0x28 ? 5 : 4), xmm(reg), 0, 16)
                              : form(L::SIMD_SSE_MOVE + 3, xmm(reg), xmm(rm));
            case 0x11: case 0x29: // MOVUPS / MOVAPS stores
                return memory ? form(L::SIMD_SSE_MOVE + (op == 0x29 ? 7 : 6), 0, xmm(reg), 16,
                                     true)
                              : form(L::SIMD_SSE_MOVE + 3, xmm(rm), xmm(reg));
            case 0x12: // MOVLPS xmm, m64 / MOVHLPS
                return memory ? form(L::SIMD_SSE_MOVE + 1, xmm(reg), 0, 8)
                              : form(L::SIMD_SSE_MOVE, xmm(reg), xmm(rm) + 8);
            case 0x16: // MOVHPS xmm, m64 / MOVLHPS
                return memory ? form(L::SIMD_SSE_MOVE + 1, xmm(reg) + 8, 0, 8)
                              : form(L::SIMD_SSE_MOVE, xmm(reg) + 8, xmm(rm));
            case 0x13: case 0x17: // MOVLPS / MOVHPS m64, xmm (a register form is #UD)
                if (!memory) return {};
                return form(L::SIMD_SSE_MOVE + 2, 0, xmm(reg) + (op == 0x17 ? 8 : 0), 8, true);
            case 0x2b: // MOVNTPS m128, xmm: MOVAPS's store (a register form is #UD)
                if (!memory) return {};
                return form(L::SIMD_SSE_MOVE + 7, 0, xmm(reg), 16, true);
            case 0x2e: case 0x2f: // UCOMISS / COMISS xmm, xmm/m32
                return form(L::SIMD_COMISS + (memory ? 2 : 0) + (op == 0x2e), xmm(reg),
                            memory ? 0 : xmm(rm), memory ? 4 : 0);
            case 0x50: // MOVMSKPS r32, xmm (a memory form is #UD)
                if (memory) return {};
                s.gpr = reg;
                return form(L::SIMD_SSE_MOVMSK, 0, xmm(rm));
            case 0x5d: case 0x5f: // MINPS / MAXPS
                return form(L::SIMD_SSE_MINMAX + (memory ? 2 : 0) + (op == 0x5f), xmm(reg),
                            memory ? 0 : xmm(rm), memory ? 16 : 0);
            case 0xc2: // CMPPS
                return form(L::SIMD_SSE_CMP + (memory ? 8 : 0) + (c.immediate0 & 7u),
                            xmm(reg), memory ? 0 : xmm(rm), memory ? 16 : 0);
            case 0x51: // SQRTPS
                return form(L::SIMD_SSE_SQRT + (memory ? 1 : 0), xmm(reg),
                            memory ? 0 : xmm(rm), memory ? 16 : 0);
            case 0x52: case 0x53: // RSQRTPS / RCPPS
                return form(L::SIMD_SSE_RCP + (memory ? 2 : 0) + (op == 0x52), xmm(reg),
                            memory ? 0 : xmm(rm), memory ? 16 : 0);
            case 0x58: case 0x59: case 0x5c: case 0x5e: {
                const u32 kind = op == 0x58 ? 0 : op == 0x59 ? 1 : op == 0x5c                             ? 2 : 3;
                return form(L::SIMD_SSE_ARITH + (memory ? L::SIMD_SSE_ARITH_OPS : 0) + kind,
                            xmm(reg), memory ? 0 : xmm(rm), memory ? 16 : 0);
            }
            case 0x54: case 0x55: case 0x56: case 0x57: case 0x14: case 0x15: case 0xc6: {
                const u32 kind = op == 0x14 ? 4 : op == 0x15 ? 5 : op == 0xc6                             ? 6 : op - 0x54u;
                if (op == 0xc6) {
                    // lanes 0-1 from dst, 2-3 from src, by the immediate.
                    u8 index[16];
                    for (u32 lane = 0; lane < 4; ++lane)
                        for (u32 byte = 0; byte < 4; ++byte)
                            index[lane * 4 + byte] = static_cast<u8>(
                                (lane < 2 ? 0 : 16) +
                                ((c.immediate0 >> (lane * 2)) & 3u) * 4 + byte);
                    std::memcpy(&s.index_lo, index, 8);
                    std::memcpy(&s.index_hi, index + 8, 8);
                }
                return form(L::SIMD_SSE_LANES + (memory ? L::SIMD_SSE_LANE_OPS : 0) + kind,
                            xmm(reg), memory ? 0 : xmm(rm), memory ? 16 : 0);
            }
            case 0x2a: // CVTPI2PS xmm, mm/m64
                return form(L::SIMD_CVTPI2PS + (memory ? 1 : 0), xmm(reg),
                            memory ? 0 : mm(rm), memory ? 8 : 0);
            case 0x2c: case 0x2d: // CVTTPS2PI / CVTPS2PI mm, xmm/m64
                return form(L::SIMD_CVTPS2PI + (memory ? 2 : 0) + (op == 0x2c ? 1 : 0),
                            mm(reg), memory ? 0 : xmm(rm), memory ? 8 : 0);
            default: return {};
        }
    }

    static u32 baseline_x87_register_kind(const cell_t &c) {
        using L = baseline_template_library;
        if (!c.has_modrm || !c.ea.is_reg || c.has_lock) return L::X87R_KINDS;
        const u8 rf = static_cast<u8>((c.modrm >> 3) & 7);
        // add, mul, sub, subr, div, divr; DC/DE reverse sub and div.
        static constexpr u32 arith_op[8] = {0, 1, 8, 8, 2, 3, 4, 5};
        static constexpr u32 reversed_op[8] = {0, 1, 8, 8, 3, 2, 5, 4};
        if (c.opcode == 0xD8 && arith_op[rf] < 6) return L::X87R_ARITH + arith_op[rf];
        if ((c.opcode == 0xDC || c.opcode == 0xDE) && reversed_op[rf] < 6)
            return L::X87R_ARITH + (c.opcode == 0xDC ? 6u : 12u) + reversed_op[rf];
        if (c.opcode == 0xD9 && rf == 1) return L::X87R_FXCH;
        if (c.opcode == 0xD9 && rf == 0) return L::X87R_FLDST;
        if (c.opcode == 0xDD && rf == 2) return L::X87R_FSTST;
        if (c.opcode == 0xDD && rf == 3) return L::X87R_FSTPST;
        if (c.opcode == 0xDF && c.modrm == 0xE0) return L::X87R_FNSTSW;
        if (c.opcode == 0xD9 && c.modrm == 0xE0) return L::X87R_FCHS;
        if (c.opcode == 0xD9 && c.modrm == 0xE1) return L::X87R_FABS;
        if (c.opcode == 0xD9 && c.modrm == 0xFA) return L::X87R_FSQRT;
        if (c.opcode == 0xDD && rf == 0) return L::X87R_FFREE;
        // FCOM/FCOMP ST(i): D8 /2, /3 and DC's aliases.
        if ((c.opcode == 0xD8 || c.opcode == 0xDC) && (rf == 2 || rf == 3))
            return L::X87R_FCOM + (rf - 2);
        if (c.opcode == 0xDE && c.modrm == 0xD9) return L::X87R_FCOM + 2; // FCOMPP
        if (c.opcode == 0xDD && (rf == 4 || rf == 5)) return L::X87R_FCOM + 3 + (rf - 4);
        if (c.opcode == 0xDA && c.modrm == 0xE9) return L::X87R_FCOM + 5; // FUCOMPP
        if (c.opcode == 0xD9 && c.modrm >= 0xE8 && c.modrm <= 0xEE) return L::X87R_FLDC;
        if (c.opcode == 0xD9 && c.modrm == 0xFC) return L::X87R_FRNDINT;
        if (c.opcode == 0xD9 && c.modrm == 0xE4) return L::X87R_FTST;
        if (c.opcode == 0xD9 && c.modrm == 0xE5) return L::X87R_FXAM;
        if (c.opcode == 0xD9 && c.modrm == 0xF7) return L::X87R_FINCSTP;
        if (c.opcode == 0xD9 && c.modrm == 0xF6) return L::X87R_FDECSTP;
        if (c.opcode == 0xD9 && c.modrm == 0xD0) return L::X87R_FNOP;
        if (c.opcode == 0xDB && c.modrm == 0xE2) return L::X87R_FNCLEX;
        if constexpr (C::traits::isa686) {
            // FCOMI/FUCOMI (DB F0+i, E8+i) and the popping DF forms; FCMOVcc (DA/DB C0-DF).
            if ((c.opcode == 0xDB || c.opcode == 0xDF) && c.modrm >= 0xE8 && c.modrm <= 0xF7)
                return L::X87R_FCOMI + (c.modrm < 0xF0 ? 1u : 0u) + (c.opcode == 0xDF ? 2u : 0u);
            if ((c.opcode == 0xDA || c.opcode == 0xDB) && c.modrm >= 0xC0 && c.modrm <= 0xDF)
                return L::X87R_FCMOV + ((c.modrm >> 3) & 3u) + (c.opcode == 0xDB ? 4u : 0u);
        }
        return L::X87R_KINDS;
    }

    static const native_ci::instruction_template *baseline_x87_compose(
            const native_ci::instruction_template &address,
            const native_ci::instruction_template &body, std::string &error) {
        struct entry {
            std::unique_ptr<native_ci::instruction_template> composed;
            std::string error;
        };
        static std::mutex lock;
        static std::map<std::pair<const native_ci::instruction_template *,
                                  const native_ci::instruction_template *>, entry> cache;
        std::lock_guard<std::mutex> guard(lock);
        auto &slot = cache[{&address, &body}];
        if (!slot.composed && slot.error.empty()) {
            auto composed = std::make_unique<native_ci::instruction_template>();
            if (composed->define_wrapped(address, body, slot.error))
                slot.composed = std::move(composed);
        }
        if (!slot.composed) error = slot.error;
        return slot.composed.get();
    }
