template<typename T>
[[gnu::always_inline]] static T ci_scalar_reg(const REGS &regs, u32 reg) {
    const u32 offset = sizeof(T) == 1 ? ((reg & 3) * 4 + (reg >> 2)) : reg * 4;
    T value;
    __builtin_memcpy(&value, reinterpret_cast<const u8 *>(&regs) + offset, sizeof(T));
    return value;
}

template<typename T>
[[gnu::always_inline]] static void ci_scalar_reg(REGS &regs, u32 reg, T value) {
    const u32 offset = sizeof(T) == 1 ? ((reg & 3) * 4 + (reg >> 2)) : reg * 4;
    __builtin_memcpy(reinterpret_cast<u8 *>(&regs) + offset, &value, sizeof(T));
}

static_assert(offsetof(REGS, EAX) == 0 && offsetof(REGS, ECX) == 4 &&
              offsetof(REGS, EDX) == 8 && offsetof(REGS, EBX) == 12 &&
              offsetof(REGS, ESP) == 16 && offsetof(REGS, EBP) == 20 &&
              offsetof(REGS, ESI) == 24 && offsetof(REGS, EDI) == 28);

template<u16 Code>
inline constexpr bool ci_scalar_byte = Code < 0x40 ? !(Code & 1) :
Code == 0x80 || Code == 0x82 || Code == 0x84 || Code == 0x86 ||
Code == 0xA8 || Code == 0xC0 || Code == 0xC6 || Code == 0xD0 ||
Code == 0xD2 || Code == 0xF6 || Code == 0xFE ||
Code == 0x88 || Code == 0x8A || Code == 0xA0 || Code == 0xA2 ||
    (Code >= 0x190 && Code <= 0x19F) || Code == 0x1B0 || Code == 0x1C0;
template<u16 Code, bool Osize32>
using ci_scalar_type = std::conditional_t<ci_scalar_byte<Code>, u8,
    std::conditional_t<Osize32, u32, u16>>;

template<variants V>
template<u16 Code, bool Osize32, u8 Subop, bool Memory, typename ReadRm, typename WriteRm>
void core<V>::execute_cached_operation(core *cpu, const decoded_cell &cell, FLAGS_t &flags,
                                       ReadRm &&read_rm, WriteRm &&write_rm) {
    constexpr bool byte = ci_scalar_byte<Code>;
    using T = ci_scalar_type<Code, Osize32>;
    using ST = std::make_signed_t<T>;
    constexpr u32 bits = sizeof(T) * 8;
    const u32 rm = cell.modrm & 7, reg = (cell.modrm >> 3) & 7;
    auto get = [&](u32 r) { return ci_scalar_reg<T>(cpu->regs, r); };
    auto put = [&](u32 r, T value) { ci_scalar_reg<T>(cpu->regs, r, value); };
    auto szp = [&]<typename U>(U value) {
        flags.SF = (value >> (sizeof(U) * 8 - 1)) != 0;
        flags.ZF = value == 0;
        flags.PF = static_cast<u8>(value);
    };
    auto alu = [&]<u32 Op>(T a, T b, u8 profile_mask = FP_ALL) {
        typename core<V>::template alu_result<T> result;
        [[clang::always_inline]] result = cpu->template calculate_alu<T>(Op, a, b);
        [[clang::always_inline]] cpu->commit_alu_flags(result, Op, profile_mask, flags);
        return result.value;
    };

    if constexpr (Code < 0x40 && (Code & 7) < 6) {
        constexpr u32 op = (Code >> 3) & 7, form = Code & 7;
        const u32 dest = form >= 4 ? 0 : form >= 2 ? reg : rm;
        const T rhs = form >= 4 ? static_cast<T>(cell.immediate0) :
                      form >= 2 ? static_cast<T>(read_rm()) : get(reg);
        const T lhs = form < 2 ? static_cast<T>(read_rm()) : get(dest);
        const T result = alu.template operator()<op>(lhs, rhs);
        if constexpr (op != ALU_cmp) {
            if constexpr (form < 2) write_rm(result);
            else put(dest, result);
        }
    } else if constexpr (Code == 0x27 || Code == 0x2F || Code == 0x37 || Code == 0x3F) {
        [[clang::always_inline]] ins_bcd_adjust_impl<Code, true>(cpu);
    } else if constexpr ((Code >= 0x40 && Code <= 0x4F) || Code == 0xFE || Code == 0xFF) {
        constexpr bool dec = Code < 0x50 ? (Code & 8) != 0 : Subop == 1;
        const u32 dest = Code < 0x50 ? Code & 7 : rm;
        const u8 carry = flags.CF;
        const T result = alu.template operator()<dec ? ALU_sub : ALU_add>(
            Code < 0x50 ? get(dest) : static_cast<T>(read_rm()), 1, 0);
        if constexpr (Code < 0x50) put(dest, result);
        else write_rm(result);
        flags.CF = carry;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]]
            cpu->flag_profile->write(FP_ALL & ~FP_CF, flag_producer::inc_dec);
#endif

    } else if constexpr (Code >= 0x80 && Code <= 0x83) {
        const T rhs = Code == 0x83 ? static_cast<T>(static_cast<i8>(cell.immediate0)) :
                                     static_cast<T>(cell.immediate0);
        const T result = alu.template operator()<Subop>(static_cast<T>(read_rm()), rhs);
        if constexpr (Subop != ALU_cmp) write_rm(result);
    } else if constexpr (Code == 0x84 || Code == 0x85 || Code == 0xA8 || Code == 0xA9) {
        if constexpr (Code < 0xA0) (void)alu.template operator()<ALU_and>(static_cast<T>(read_rm()), get(reg));
        else (void)alu.template operator()<ALU_and>(get(0), static_cast<T>(cell.immediate0));
    } else if constexpr (Code == 0x86 || Code == 0x87) {
        const T a = static_cast<T>(read_rm()), b = get(reg);
        write_rm(b);
        put(reg, a);
    } else if constexpr (Code >= 0x88 && Code <= 0x8B) {
        if constexpr ((Code & 3) < 2) write_rm(get(reg));
        else put(reg, static_cast<T>(read_rm()));
    } else if constexpr (Code >= 0xA0 && Code <= 0xA3) {
        if constexpr (Code < 0xA2) put(0, static_cast<T>(read_rm()));
        else write_rm(get(0));
    } else if constexpr (Code == 0x8D) {
        const auto &ea = cell.ea;
        u32 value = static_cast<u32>(ea.displacement);
        if (ea.base != 0xFF) value += ci_scalar_reg<u32>(cpu->regs, ea.base);
        if (ea.index != 0xFF) value += ci_scalar_reg<u32>(cpu->regs, ea.index) << ea.scale;
        if (!ea.address32) value &= 0xFFFF;
        put(reg, static_cast<T>(value));
    } else if constexpr (Code == 0x98) {
        if constexpr (Osize32) cpu->regs.EAX = static_cast<i16>(cpu->regs.AX);
        else cpu->regs.AX = static_cast<i8>(cpu->regs.AL);
    } else if constexpr (Code == 0x99) {
        if constexpr (Osize32) cpu->regs.EDX = static_cast<i32>(cpu->regs.EAX) < 0 ? ~0u : 0;
        else cpu->regs.DX = static_cast<i16>(cpu->regs.AX) < 0 ? 0xFFFF : 0;
    } else if constexpr (Code == 0x9E) {
        cpu->fset16((cpu->fget16() & 0xFF00) | cpu->regs.AH);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]]
            cpu->flag_profile->overwrite(FP_CF | FP_PF | FP_AF | FP_ZF | FP_SF);
#endif

    } else if constexpr (Code == 0x9F) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]]
            cpu->flag_profile->read(FP_CF | FP_PF | FP_AF | FP_ZF | FP_SF, flag_consumer::lahf);
#endif

        cpu->regs.AH = cpu->fget16();
    } else if constexpr (Code == 0xC6 || Code == 0xC7) {
        write_rm(static_cast<T>(cell.immediate0));
    } else if constexpr (Code == 0xC0 || Code == 0xC1 || (Code >= 0xD0 && Code <= 0xD3)) {
        const u32 count = (Code == 0xC0 || Code == 0xC1 ? cell.immediate0 :
                           Code < 0xD2 ? 1 : cpu->regs.CL) & 31;
        T value;
        // Count zero leaves both destination and flags intact.
        if constexpr (byte) {
            [[clang::always_inline]] value = cpu->shift8_flags(Subop, static_cast<T>(read_rm()), count, flags);
        } else if constexpr (Osize32) {
            [[clang::always_inline]] value = cpu->shift32_flags(Subop, static_cast<T>(read_rm()), count, flags);
        } else {
            [[clang::always_inline]] value = cpu->shift16_flags(Subop, static_cast<T>(read_rm()), count, flags);
        }
        if constexpr (Memory) {
            if (count) write_rm(value);
#if defined(PC_CI_ONE_WINDOW) && defined(__x86_64__)
            else write_rm(value, true);
#endif
        } else write_rm(value);
    } else if constexpr (Code == 0xD4) {
        const u8 divisor = cell.immediate0;
        const u8 a = cpu->regs.AL;
        cpu->regs.AH = a / divisor;
        cpu->regs.AL = a % divisor;
        szp(cpu->regs.AL);
        flags.CF = flags.OF = flags.AF = 0;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->write(FP_ALL, flag_producer::mul_div);
#endif

    } else if constexpr (Code == 0xD5) {
        [[clang::always_inline]] cpu->regs.AL = cpu->alu8(
            ALU_add, cpu->regs.AL, static_cast<u8>(cpu->regs.AH * static_cast<u8>(cell.immediate0)));
        cpu->regs.AH = 0;
        flags.OF = flags.CF;
    } else if constexpr (Code == 0xD6) {
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->read(FP_CF, flag_consumer::carry);
#endif

        cpu->regs.AL = flags.CF ? 0xFF : 0;
    } else if constexpr (Code == 0xF5 || Code == 0xF8 || Code == 0xF9) {
        if constexpr (Code == 0xF5) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->read(FP_CF, flag_consumer::carry);
#endif

            flags.CF = !flags.CF;
        } else flags.CF = Code == 0xF9;
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->overwrite(FP_CF);
#endif

    } else if constexpr (Code == 0xFC || Code == 0xFD) {
        flags.DF = Code == 0xFD;
    } else if constexpr (Code == 0xF6 || Code == 0xF7) {
        const T operand = static_cast<T>(read_rm());
        if constexpr (Subop <= 1) {
            (void)alu.template operator()<ALU_and>(operand, static_cast<T>(cell.immediate0));
        } else if constexpr (Subop == 2) write_rm(static_cast<T>(~operand));
        else if constexpr (Subop == 3) write_rm(alu.template operator()<ALU_sub>(0, operand));
        else {
            using Wide = std::conditional_t<Subop == 5, i64, u64>;
            const Wide a = Subop == 5 ? static_cast<Wide>(static_cast<ST>(get(0))) : get(0);
            const Wide b = Subop == 5 ? static_cast<Wide>(static_cast<ST>(operand)) : operand;
            const Wide product = a * b;
            const T lo = static_cast<T>(product);
            const T hi = static_cast<T>(static_cast<u64>(product) >> bits);
            if constexpr (byte) cpu->regs.AX = static_cast<u16>(product);
            else { put(0, lo); put(2, hi); }
            flags.CF = flags.OF = Subop == 5 ?
                product != static_cast<Wide>(static_cast<ST>(lo)) : hi != 0;
            if constexpr (!traits::isa686) {
                szp(hi);
                flags.AF = 1;
            }
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]]
                cpu->flag_profile->write(traits::isa686 ? FP_CF | FP_OF : FP_ALL, flag_producer::mul_div);
#endif

        }
    } else if constexpr (Code == 0x69 || Code == 0x6B || Code == 0x1AF) {
        const i64 a = static_cast<ST>(static_cast<T>(read_rm()));
        const i64 b = Code == 0x1AF ? static_cast<ST>(get(reg)) :
                      Code == 0x6B ? static_cast<i8>(cell.immediate0) :
                                     static_cast<ST>(cell.immediate0);
        const i64 product = a * b;
        const T result = static_cast<T>(product);
        put(reg, result);
        flags.CF = flags.OF = product != static_cast<i64>(static_cast<ST>(result));
        if constexpr (!traits::isa686) {
            szp(static_cast<T>(static_cast<u64>(product) >> bits));
            flags.AF = 1;
        }
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]]
            cpu->flag_profile->write(traits::isa686 ? FP_CF | FP_OF : FP_ALL, flag_producer::mul_div);
#endif

    } else if constexpr ((Code >= 0x140 && Code <= 0x14F) ||
                        (Code >= 0x190 && Code <= 0x19F)) {
        if constexpr (Code >= 0x190) {
#if defined(PC_CI_RUNTIME_PROFILES)
            if (cpu->flag_profile) [[unlikely]] {
                constexpr u32 c = (Code >> 1) & 7;
                constexpr u8 masks[]{FP_OF, FP_CF, FP_ZF, FP_CF | FP_ZF, FP_SF, FP_PF,
                                     FP_SF | FP_OF, FP_ZF | FP_SF | FP_OF};
                constexpr flag_consumer consumers[]{
                    flag_consumer::jcc_o, flag_consumer::jcc_b, flag_consumer::jcc_e,
                    flag_consumer::jcc_be, flag_consumer::jcc_s, flag_consumer::jcc_p,
                    flag_consumer::jcc_l, flag_consumer::jcc_le};
                cpu->flag_profile->read(masks[c], consumers[c]);
            }
#endif

            write_rm(static_cast<u8>(cc_taken(flags, Code & 15) ? 1 : 0));
        } else {
            // CMOV reads its memory source even when the condition is false.
            const T source = read_rm();
            if (cc_taken(flags, Code & 15)) put(reg, source);
        }
    } else if constexpr (Code == 0x1B6 || Code == 0x1B7 || Code == 0x1BE || Code == 0x1BF) {
        const u32 value = [&] {
            if constexpr (Memory) return static_cast<u32>(read_rm());
            else return (Code & 1) ? static_cast<u32>(ci_scalar_reg<u16>(cpu->regs, rm)) :
                                   static_cast<u32>(ci_scalar_reg<u8>(cpu->regs, rm));
        }();
        const u32 extended = Code < 0x1BE ? value : (Code & 1) ?
            static_cast<u32>(static_cast<i16>(value)) : static_cast<u32>(static_cast<i8>(value));
        put(reg, static_cast<T>(extended));
    } else if constexpr (Code == 0x1BC || Code == 0x1BD) {
        const u32 value = static_cast<T>(read_rm());
        flags.ZF = value == 0;
        if (value) put(reg, static_cast<T>(Code == 0x1BC ?
            __builtin_ctz(value) : 31 - __builtin_clz(value)));
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->write(FP_ZF, flag_producer::logic_test);
#endif

    } else if constexpr (Code >= 0x1C8 && Code <= 0x1CF) {
        if constexpr (Osize32)
            put(Code & 7, __builtin_bswap32(get(Code & 7)));
        else put(Code & 7, 0);
    } else if constexpr (Code == 0x1B0 || Code == 0x1B1) {
        const T dest = static_cast<T>(read_rm()), acc = get(0), source = get(reg);
        const bool equal = acc == dest;
        (void)alu.template operator()<ALU_sub>(acc, dest);
        write_rm(equal ? source : dest);
        if (!equal) put(0, dest);
    } else if constexpr (Code == 0x1C0 || Code == 0x1C1) {
        const T dest = static_cast<T>(read_rm()), source = get(reg);
        const T result = alu.template operator()<ALU_add>(dest, source);
        if constexpr (Memory) { write_rm(result); put(reg, dest); }
        else { put(reg, dest); write_rm(result); } // register aliases receive the sum last
    } else if constexpr (Code == 0x1A3 || Code == 0x1AB || Code == 0x1B3 ||
                        Code == 0x1BB || Code == 0x1BA) {
        constexpr u32 op = Code == 0x1BA ? Subop - 4 : Code == 0x1A3 ? 0 :
                           Code == 0x1AB                                          ? 1 : Code == 0x1B3                                          ? 2 : 3;
        const u32 bit = (Code == 0x1BA ? cell.immediate0 : get(reg)) & (bits - 1);
        T value = static_cast<T>(read_rm());
        flags.CF = (value >> bit) & 1;
        if constexpr (op == 1) value |= T{1} << bit;
        if constexpr (op == 2) value &= ~(T{1} << bit);
        if constexpr (op == 3) value ^= T{1} << bit;
        if constexpr (op != 0) write_rm(value);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->write(FP_CF, flag_producer::shift);
#endif

    } else if constexpr (Code == 0x1A4 || Code == 0x1A5 || Code == 0x1AC || Code == 0x1AD) {
        constexpr bool left = Code < 0x1AC;
        const u32 count = ((Code & 1) ? cpu->regs.CL : cell.immediate0) & 31;
        if (!count) {
#if defined(EMUSYNE_X64_PARA)
            if constexpr (traits::isa686 && Memory) {
#if defined(PC_CI_ONE_WINDOW)
                write_rm(static_cast<T>(read_rm()), true);
#else
                (void)read_rm();
#endif
            }
#endif
            return;
        }
        const T dest = static_cast<T>(read_rm()), source = get(reg);
        T value;
        if constexpr (Osize32) {
            if constexpr (left) {
                flags.CF = (dest >> (32 - count)) & 1;
                value = (dest << count) | (source >> (32 - count));
            } else {
                flags.CF = (dest >> (count - 1)) & 1;
                value = (dest >> count) | (source << (32 - count));
            }
        } else if (count > 16) {
            // Undefined range: P5 shifts src:src, P6 wraps the destination around the source.
            const u32 outer = traits::dshift16_p6_wrap ? dest : source;
            const u32 shift = count - 16;
            if constexpr (left) {
                const u32 cat = (static_cast<u32>(source) << 16) | outer;
                flags.CF = (cat >> (32 - shift)) & 1;
                value = static_cast<u16>((cat << shift) >> 16);
            } else {
                const u32 cat = (outer << 16) | source;
                flags.CF = (cat >> (shift - 1)) & 1;
                value = static_cast<u16>(cat >> shift);
            }
        } else if constexpr (left) {
            const u32 cat = (static_cast<u32>(dest) << 16) | source;
            flags.CF = (cat >> (32 - count)) & 1;
            value = static_cast<u16>((cat << count) >> 16);
        } else {
            const u32 cat = (static_cast<u32>(source) << 16) | dest;
            flags.CF = (cat >> (count - 1)) & 1;
            value = static_cast<u16>(cat >> count);
        }
        if (count == 1) flags.OF = ((value ^ dest) >> (bits - 1)) & 1;
        flags.AF = 1;
        write_rm(value);
        szp(value);
#if defined(PC_CI_RUNTIME_PROFILES)
        if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->write(FP_ALL, flag_producer::shift);
#endif

    } else {
        static_assert(Code == 0, "unimplemented direct scalar");
    }
}

template<variants V>
template<u16 Code, bool Osize32, u8 Subop>
void core<V>::execute_cached_scalar(core *cpu, const decoded_cell &cell) {
    using T = ci_scalar_type<Code, Osize32>;
    const u32 rm = cell.modrm & 7;
    [[clang::always_inline]] execute_cached_operation<Code, Osize32, Subop, false>(
        cpu, cell, cpu->regs.F,
        [&] { return ci_scalar_reg<T>(cpu->regs, rm); },
        [&](T value) { ci_scalar_reg<T>(cpu->regs, rm, value); });
}

template<variants V>
template<u16 Code, bool Osize32, u8 Subop>
X86_PRESERVE_NONE void core<V>::cached_scalar(core *cpu, decoded_cell *cell) {
    assert(!cpu->native_code_write_ci_resume_exit_after_retry);
#if defined(PC_CI_RUNTIME_PROFILES)
    if (cpu->flag_profile) [[unlikely]] cpu->flag_profile->begin_instruction();
#endif

#if defined(X86_SLOW_PROFILE)
    cpu->note_slow_ci(cell);
#endif
#if defined(PC_CI_RUNTIME_PROFILES)
    cpu->note_ctrans_ci_cell(static_cast<u8>(Code >= 0x100 ? 0x0F : Code));
#endif
#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    const u32 instruction_eip = cpu->ci_watch_active ? cpu->decoded_cell_eip(*cell) : 0;
#endif
    [[clang::always_inline]] execute_cached_scalar<Code, Osize32, Subop>(cpu, *cell);
#if defined(PC_CI_RUNTIME_PROFILES) || defined(PC_MEMORY_TIMING)
    cpu->note_ci_profile_retire(static_cast<u8>(Code >= 0x100 ? 0x0F : Code), Code >= 0x100 ? Code & 255 : 0);
#endif

#if defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG
    if (cpu->ci_watch_active) [[unlikely]]
        cpu->ci_value_watch(cell, instruction_eip);
#endif
    decoded_cell *next = cell + 1;
    [[clang::musttail]] return X86_CI_CELL_TARGET(cpu, next)(cpu, next);
}

template<variants V>
template<u16 Code, bool Osize32>
typename core<V>::cached_insfunc core<V>::resolve_scalar_group(u8 subop) {
#define CI_SCALAR_SUB(n) case n: return &core::template cached_scalar<Code, Osize32, n>
    if constexpr (Code == 0xFE || Code == 0xFF) {
        switch (subop) { CI_SCALAR_SUB(0); CI_SCALAR_SUB(1); default: return nullptr; }
    } else if constexpr (Code == 0xF6 || Code == 0xF7) {
        switch (subop) {
            CI_SCALAR_SUB(0); CI_SCALAR_SUB(1); CI_SCALAR_SUB(2);
            CI_SCALAR_SUB(3); CI_SCALAR_SUB(4); CI_SCALAR_SUB(5);
            default: return nullptr;
        }
    } else if constexpr (Code == 0x1BA) {
        switch (subop) {
            CI_SCALAR_SUB(4); CI_SCALAR_SUB(5); CI_SCALAR_SUB(6); CI_SCALAR_SUB(7);
            default: return nullptr;
        }
    } else {
        switch (subop) {
            CI_SCALAR_SUB(0); CI_SCALAR_SUB(1); CI_SCALAR_SUB(2); CI_SCALAR_SUB(3);
            CI_SCALAR_SUB(4); CI_SCALAR_SUB(5); CI_SCALAR_SUB(6); CI_SCALAR_SUB(7);
            default: return nullptr;
        }
    }
#undef CI_SCALAR_SUB
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_scalar_exec(const decoded_cell_build &cell) {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return nullptr;
    else {
        if (cell.has_lock) return nullptr;
#define CI_SCALAR(op) case op: return cell.osize32 ? \
        &core::template cached_scalar<op, true> : &core::template cached_scalar<op, false>
#define CI_SCALAR_REG(op) case op: if (!cell.ea.is_reg) return nullptr; \
        return cell.osize32 ? &core::template cached_scalar<op, true> : \
                             &core::template cached_scalar<op, false>
#define CI_SCALAR_GROUP(op) case op: if (!cell.ea.is_reg) return nullptr; \
        return cell.osize32 ? resolve_scalar_group<op, true>(cell.subop) : \
                             resolve_scalar_group<op, false>(cell.subop)
        switch (cell.opcode) {
            CI_SCALAR_REG(0x00);
            CI_SCALAR_REG(0x01);
            CI_SCALAR_REG(0x02);
            CI_SCALAR_REG(0x03);
            CI_SCALAR(0x04);
            CI_SCALAR(0x05);
            CI_SCALAR_REG(0x08);
            CI_SCALAR_REG(0x09);
            CI_SCALAR_REG(0x0A);
            CI_SCALAR_REG(0x0B);
            CI_SCALAR(0x0C);
            CI_SCALAR(0x0D);
            CI_SCALAR_REG(0x10);
            CI_SCALAR_REG(0x11);
            CI_SCALAR_REG(0x12);
            CI_SCALAR_REG(0x13);
            CI_SCALAR(0x14);
            CI_SCALAR(0x15);
            CI_SCALAR_REG(0x18);
            CI_SCALAR_REG(0x19);
            CI_SCALAR_REG(0x1A);
            CI_SCALAR_REG(0x1B);
            CI_SCALAR(0x1C);
            CI_SCALAR(0x1D);
            CI_SCALAR_REG(0x20);
            CI_SCALAR_REG(0x21);
            CI_SCALAR_REG(0x22);
            CI_SCALAR_REG(0x23);
            CI_SCALAR(0x24);
            CI_SCALAR(0x25);
            CI_SCALAR_REG(0x28);
            CI_SCALAR_REG(0x29);
            CI_SCALAR_REG(0x2A);
            CI_SCALAR_REG(0x2B);
            CI_SCALAR(0x2C);
            CI_SCALAR(0x2D);
            CI_SCALAR_REG(0x30);
            CI_SCALAR_REG(0x31);
            CI_SCALAR_REG(0x32);
            CI_SCALAR_REG(0x33);
            CI_SCALAR(0x34);
            CI_SCALAR(0x35);
            CI_SCALAR_REG(0x38);
            CI_SCALAR_REG(0x39);
            CI_SCALAR_REG(0x3A);
            CI_SCALAR_REG(0x3B);
            CI_SCALAR(0x3C);
            CI_SCALAR(0x3D);
            CI_SCALAR(0x27);
            CI_SCALAR(0x2F);
            CI_SCALAR(0x37);
            CI_SCALAR(0x3F);
            CI_SCALAR(0x40);
            CI_SCALAR(0x41);
            CI_SCALAR(0x42);
            CI_SCALAR(0x43);
            CI_SCALAR(0x44);
            CI_SCALAR(0x45);
            CI_SCALAR(0x46);
            CI_SCALAR(0x47);
            CI_SCALAR(0x48);
            CI_SCALAR(0x49);
            CI_SCALAR(0x4A);
            CI_SCALAR(0x4B);
            CI_SCALAR(0x4C);
            CI_SCALAR(0x4D);
            CI_SCALAR(0x4E);
            CI_SCALAR(0x4F);
            CI_SCALAR(0x98);
            CI_SCALAR(0x99);
            CI_SCALAR(0x9E);
            CI_SCALAR(0x9F);
            CI_SCALAR(0xA8);
            CI_SCALAR(0xA9);
            CI_SCALAR(0xD5);
            CI_SCALAR(0xD6);
            CI_SCALAR(0xF5);
            CI_SCALAR(0xF8);
            CI_SCALAR(0xF9);
            CI_SCALAR(0xFC);
            CI_SCALAR(0xFD);
            CI_SCALAR_REG(0x69);
            CI_SCALAR_REG(0x6B);
            CI_SCALAR_REG(0x84);
            CI_SCALAR_REG(0x85);
            CI_SCALAR_REG(0x86);
            CI_SCALAR_REG(0x87);
            CI_SCALAR_GROUP(0x80);
            CI_SCALAR_GROUP(0x81);
            CI_SCALAR_GROUP(0x82);
            CI_SCALAR_GROUP(0x83);
            CI_SCALAR_GROUP(0xC0);
            CI_SCALAR_GROUP(0xC1);
            CI_SCALAR_GROUP(0xD0);
            CI_SCALAR_GROUP(0xD1);
            CI_SCALAR_GROUP(0xD2);
            CI_SCALAR_GROUP(0xD3);
            CI_SCALAR_GROUP(0xF6);
            CI_SCALAR_GROUP(0xF7);
            CI_SCALAR_GROUP(0xFE);
            CI_SCALAR_GROUP(0xFF);
            case 0x8D:
                if (cell.ea.is_reg) return nullptr;
                if (cached_mov_leaf_observer)
                    cached_mov_leaf_observer->lea_memory_cells[cell.osize32][cell.ea.address32]
                        [cell.osize32 && cell.ea.address32]++;
                return cell.osize32 ? &core::template cached_scalar<0x8D, true> :
                                      &core::template cached_scalar<0x8D, false>;
            case 0xC6: case 0xC7:
                if (!cell.ea.is_reg || cell.subop != 0) return nullptr;
                if (cell.opcode == 0xC6)
                    return &core::template cached_scalar<0xC6, false>;
                return cell.osize32 ? &core::template cached_scalar<0xC7, true> :
                                      &core::template cached_scalar<0xC7, false>;
            case 0xD4:
                if (!static_cast<u8>(cell.immediate0)) return nullptr;
                return &core::template cached_scalar<0xD4, false>;
            case 0x0F: break;
            default: return nullptr;
        }
#undef CI_SCALAR_REG
#undef CI_SCALAR_GROUP
#undef CI_SCALAR
#define CI_SCALAR_0F(op) case op: return cell.osize32 ? \
        &core::template cached_scalar<0x100 + op, true> : \
        &core::template cached_scalar<0x100 + op, false>
        // BSWAP has no ModR/M.
        if (cell.opcode2 >= 0xC8 && cell.opcode2 <= 0xCF) {
            switch (cell.opcode2) {
                CI_SCALAR_0F(0xC8);
                CI_SCALAR_0F(0xC9);
                CI_SCALAR_0F(0xCA);
                CI_SCALAR_0F(0xCB);
                CI_SCALAR_0F(0xCC);
                CI_SCALAR_0F(0xCD);
                CI_SCALAR_0F(0xCE);
                CI_SCALAR_0F(0xCF);
            }
        }
        if (!cell.ea.is_reg) return nullptr;
        if constexpr (traits::isa686) {
            if (!cell.rep) switch (cell.opcode2) {
                CI_SCALAR_0F(0x40);
                CI_SCALAR_0F(0x41);
                CI_SCALAR_0F(0x42);
                CI_SCALAR_0F(0x43);
                CI_SCALAR_0F(0x44);
                CI_SCALAR_0F(0x45);
                CI_SCALAR_0F(0x46);
                CI_SCALAR_0F(0x47);
                CI_SCALAR_0F(0x48);
                CI_SCALAR_0F(0x49);
                CI_SCALAR_0F(0x4A);
                CI_SCALAR_0F(0x4B);
                CI_SCALAR_0F(0x4C);
                CI_SCALAR_0F(0x4D);
                CI_SCALAR_0F(0x4E);
                CI_SCALAR_0F(0x4F);
                default: break;
            }
        }
        switch (cell.opcode2) {
                CI_SCALAR_0F(0x90);
                CI_SCALAR_0F(0x91);
                CI_SCALAR_0F(0x92);
                CI_SCALAR_0F(0x93);
                CI_SCALAR_0F(0x94);
                CI_SCALAR_0F(0x95);
                CI_SCALAR_0F(0x96);
                CI_SCALAR_0F(0x97);
                CI_SCALAR_0F(0x98);
                CI_SCALAR_0F(0x99);
                CI_SCALAR_0F(0x9A);
                CI_SCALAR_0F(0x9B);
                CI_SCALAR_0F(0x9C);
                CI_SCALAR_0F(0x9D);
                CI_SCALAR_0F(0x9E);
                CI_SCALAR_0F(0x9F);
                CI_SCALAR_0F(0xA3);
                CI_SCALAR_0F(0xAB);
                CI_SCALAR_0F(0xB3);
                CI_SCALAR_0F(0xBB);
                CI_SCALAR_0F(0xA4);
                CI_SCALAR_0F(0xA5);
                CI_SCALAR_0F(0xAC);
                CI_SCALAR_0F(0xAD);
                CI_SCALAR_0F(0xAF);
                CI_SCALAR_0F(0xB0);
                CI_SCALAR_0F(0xB1);
                CI_SCALAR_0F(0xB6);
                CI_SCALAR_0F(0xB7);
                CI_SCALAR_0F(0xBE);
                CI_SCALAR_0F(0xBF);
                CI_SCALAR_0F(0xBC);
                CI_SCALAR_0F(0xBD);
                CI_SCALAR_0F(0xC0);
                CI_SCALAR_0F(0xC1);
            case 0xBA:
                return cell.osize32 ? resolve_scalar_group<0x1BA, true>(cell.subop) :
                                      resolve_scalar_group<0x1BA, false>(cell.subop);
            default: return nullptr;
        }
#undef CI_SCALAR_0F
    }
}

template<variants V>
typename core<V>::cached_insfunc core<V>::resolve_register_exec(decoded_cell_build &cell) {
    if constexpr (!(traits::timing_p5 || traits::timing_p6)) return nullptr;
    if (cell.has_lock) return nullptr;
    if (cell.opcode >= 0x88 && cell.opcode <= 0x8B && !cell.ea.is_reg) return nullptr;
    if (cell.opcode >= 0x88 && cell.opcode <= 0x8B) {
        const bool byte = !(cell.opcode & 1);
        const u8 rm_offset = mov_meta_gpr_offset(cell.modrm & 7, byte);
        const u8 operand_offset = mov_meta_gpr_offset((cell.modrm >> 3) & 7, byte);
        cell.immediate0 = static_cast<u32>(rm_offset) |
                          (static_cast<u32>(operand_offset) << 16);
    }
#define CI_REGISTER(op) case op: { cell.deferred_eip = true; \
        return cell.osize32 ? &core::template cached_register_transfer<op, true> : \
                             &core::template cached_register_transfer<op, false>; }
    switch (cell.opcode) {
        case 0x88: if (!cell.ea.is_reg) return nullptr;
            { cell.deferred_eip = true; return &core::template cached_register_transfer<0x88, false>; }
        case 0x89: if (!cell.ea.is_reg) return nullptr;
            { cell.deferred_eip = true;
              return cell.osize32 ? &core::template cached_register_transfer<0x89, true>
                                  : &core::template cached_register_transfer<0x89, false>; }
        case 0x8A: if (!cell.ea.is_reg) return nullptr;
            { cell.deferred_eip = true; return &core::template cached_register_transfer<0x8A, false>; }
        case 0x8B: if (!cell.ea.is_reg) return nullptr;
            { cell.deferred_eip = true;
              return cell.osize32 ? &core::template cached_register_transfer<0x8B, true>
                                  : &core::template cached_register_transfer<0x8B, false>; }
        CI_REGISTER(0x90); CI_REGISTER(0x91); CI_REGISTER(0x92); CI_REGISTER(0x93);
        CI_REGISTER(0x94); CI_REGISTER(0x95); CI_REGISTER(0x96); CI_REGISTER(0x97);
        CI_REGISTER(0xB0); CI_REGISTER(0xB1); CI_REGISTER(0xB2); CI_REGISTER(0xB3);
        CI_REGISTER(0xB4); CI_REGISTER(0xB5); CI_REGISTER(0xB6); CI_REGISTER(0xB7);
        CI_REGISTER(0xB8); CI_REGISTER(0xB9); CI_REGISTER(0xBA); CI_REGISTER(0xBB);
        CI_REGISTER(0xBC); CI_REGISTER(0xBD); CI_REGISTER(0xBE); CI_REGISTER(0xBF);
        default: return nullptr;
    }
#undef CI_REGISTER
}
