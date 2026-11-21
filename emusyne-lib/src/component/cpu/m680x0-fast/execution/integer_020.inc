    case UOP_TRAPCC_PF0:
        pins.FC = cc_condition(ins) ? 6 : MAKE_FC(1);
        pins.LDS = pins.UDS = 1;
        pins.RW = 0;
        pins.Addr = regs.PC & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = regs.PC & cpu_traits<cpukind>::address_mask;
        break;

    case UOP_TRAPCC_PF3:
        if constexpr (cpu_traits<cpukind>::table_timing) {
            if (cpukind == M68K_M68040 && ins->family >= M68x::FAM_FBCC) pending_cycle_charge += 7;
        }
        prefetch_complete_shift_from_pins();
        if (cc_condition(ins)) {
            // TRAPcc shares TRAPV's vector
            exc_policy::enter_trapcc(*this);
            break;
        }
        end_instruction<do_debug>();
        break;

    case UOP_CHK2CMP2_FETCH_EXT:
        moves_ext = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    case UOP_CHK2CMP2_RD_LOWER: {
        if (ea_ext1_need_bd_fetch) {
            ea_ext1_need_bd_fetch = false;
            ea_ext1_bd_return_pc = uop_pc - 1;
            if (ea_ext1_shift_pending) {
                ea_ext1_shift_pending = false;
                ea_ext1_preshift_target = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG_DEFERRED : SEQ_EA_EXT1_BD_WORD_DEFERRED;
                uop_pc = SEQ_EA_EXT1_PRESHIFT;
            } else {
                uop_pc = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG : SEQ_EA_EXT1_BD_WORD;
            }
            break;
        }
        if (ea_ext1_need_indirect) {
            ea_ext1_need_indirect = false;
            ea_ext1_indirect_return_pc = uop_pc - 1;
            const u32 bd_i = ea_ext1_bdsize >= 2 ? ea_ext1_bdsize - 1 : 0;
            const u32 outer_i = (ea_ext1_iis & 3) ? (ea_ext1_iis & 3) - 1 : 0;
            if (ea_ext1_shift_pending && (bd_i != 0 || outer_i != 0)) {
                ea_ext1_shift_pending = false;
                ea_ext1_preshift_target = SEQ_EA_EXT1_IND_DEFERRED[bd_i][outer_i];
                uop_pc = SEQ_EA_EXT1_PRESHIFT;
                break;
            }
            uop_pc = SEQ_EA_EXT1_IND[bd_i][outer_i];
            break;
        }
        const u32 sz = u.a;
        if (ins->ea[0].kind == AM_address_register_indirect)
            state.op[0].addr = regs.A[ins->ea[0].reg];
        const u32 ea = state.op[0].addr;
        if ((ea & 1) && sz != 1 && cpu_policy::strict_data_alignment) { exc_policy::enter_address_error(*this, ea, 0, u.b != 0, 0, 2 * fault_imm_words(), 0); break; }
        // 020/040 misaligned bounds: a word/long bound at an odd address splits at the bus
        // like any other data read. PC-relative bounds keep PROGRAM FC on every piece.
        if constexpr (cpukind >= M68K_M68020) {
            if ((sz == 2 || sz == 4) && (ea & 1)) {
                misalign_step = (sz == 4) ? 3 : 2; misalign_ea = ea; misalign_acc = 0; misalign_prog = u.b ? 1 : 0;
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(u.b ? 1 : 0); pins.RW = 0; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1;
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(u.b ? 1 : 0);
        pins.RW = 0;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; }
        else { pins.UDS = pins.LDS = 1; }
        break;
    }

    case UOP_CHK2CMP2_RD_UPPER: {
        const u32 sz = u.a;
        state.op[1].val = state.op[0].val;
        const u32 ea = state.op[0].addr + sz;
        state.op[0].addr = ea;
        if ((ea & 1) && sz != 1 && cpu_policy::strict_data_alignment) { exc_policy::enter_address_error(*this, ea, 0, u.b != 0, 0, 2 * fault_imm_words(), 0); break; }
        if constexpr (cpukind >= M68K_M68020) {
            if ((sz == 2 || sz == 4) && (ea & 1)) {
                misalign_step = (sz == 4) ? 3 : 2; misalign_ea = ea; misalign_acc = 0; misalign_prog = u.b ? 1 : 0;
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(u.b ? 1 : 0); pins.RW = 0; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1;
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(u.b ? 1 : 0);
        pins.RW = 0;
        pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; }
        else { pins.UDS = pins.LDS = 1; }
        break;
    }

    case UOP_CHK2CMP2_DONE: {
        const u32 sz = u.a;
        const u32 mask = (sz == 1) ? 0xFFu : (sz == 2) ? 0xFFFFu : 0xFFFFFFFFu;
        const u32 sign = (sz == 1) ? 0x80u : (sz == 2) ? 0x8000u : 0x80000000u;
        auto sxf = [sz](u32 v) -> i32 {
            return sz == 1 ? static_cast<i32>(static_cast<i8>(v))
                 : sz == 2  ? static_cast<i32>(static_cast<i16>(v))
                           : static_cast<i32>(v);
        };
        // An An source keeps its full 32 bits, a Dn source is masked to size.
        const u32 reg = (moves_ext >> 12) & 15;
        const bool is_areg = (reg & 8) != 0;
        const u32 raw = is_areg ? regs.A[reg & 7] : regs.D[reg & 7];
        bool outside;
        if (sz == 4) {
            i64 compare = static_cast<i64>(static_cast<u32>(raw));
            i64 lower = static_cast<i64>(static_cast<u32>(state.op[1].val));
            i64 upper = static_cast<i64>(static_cast<u32>(state.op[0].val));
            if (state.op[1].val & 0x80000000u) {
                lower = static_cast<i64>(static_cast<i32>(state.op[1].val));
                upper = static_cast<i64>(static_cast<i32>(state.op[0].val));
                compare = static_cast<i64>(static_cast<i32>(raw));
            }
            outside = !(compare >= lower && compare <= upper);
            regs.SR.Z = (upper == compare) || (lower == compare);
        } else {
            i32 compare = is_areg ? static_cast<i32>(raw) : static_cast<i32>(raw & mask);
            i32 lower = static_cast<i32>(state.op[1].val & mask);
            i32 upper = static_cast<i32>(state.op[0].val & mask);
            if ((state.op[1].val & mask & sign) != 0) {
                lower = sxf(state.op[1].val & mask);
                upper = sxf(state.op[0].val & mask);
                if (!is_areg) compare = sxf(raw & mask);
            }
            outside = !(compare >= lower && compare <= upper);
            regs.SR.Z = (upper == compare) || (lower == compare);
        }
        regs.SR.C = outside;

        if (outside && (moves_ext & 0x0800)) {
            uop_pc = SEQ_CHK2CMP2_TRAP_REFILL;
            break;
        }

        prefetch_stage_program_fetch();
        break;
    }

    case UOP_MUL_L_EXT:
        moves_ext = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    case UOP_MUL_L: {
        const u32 src = (u.b == ASRC_MEM) ? state.op[0].val : get_dr(ins->ea[0].reg, 4);
        // REG_D[(word2>>12) & 7] is BOTH the multiplicand operand AND the low-32-bit/only-result
        // destination; REG_D[word2 & 7] receives ONLY the high 32 bits, and ONLY for the
        // 64-bit-result form: it is never read as an input.
        const u32 dl_reg = (moves_ext >> 12) & 7;
        const u32 dh_reg = moves_ext & 7;
        const bool is_signed = (moves_ext & 0x800) != 0;
        const bool is_64 = (moves_ext & 0x400) != 0;
        const u32 dst = regs.D[dl_reg];
        u64 result;
        if (is_signed) {
            const i64 r = static_cast<i64>(static_cast<i32>(src)) * static_cast<i64>(static_cast<i32>(dst));
            result = static_cast<u64>(r);
        } else {
            result = static_cast<u64>(src) * static_cast<u64>(dst);
        }
        if (is_64) regs.D[dh_reg] = static_cast<u32>(result >> 32);
        regs.D[dl_reg] = static_cast<u32>(result & 0xFFFFFFFFu);
        regs.SR.C = 0;
        // Overflow (32-bit result form only): result doesn't fit in 32 bits.
        regs.SR.V = (!is_64) && (is_signed
            ? (static_cast<i64>(static_cast<i32>(result & 0xFFFFFFFFu)) != static_cast<i64>(result))
            : ((result >> 32) != 0));
        regs.SR.Z = is_64 ? (result == 0) : ((result & 0xFFFFFFFFu) == 0);
        regs.SR.N = is_64 ? !!(result & 0x8000000000000000ull) : !!(result & 0x80000000u);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_DIV_L_EXT:
        moves_ext = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    case UOP_DIV_L: {
        const u32 src = (u.b == ASRC_MEM) ? state.op[0].val : get_dr(ins->ea[0].reg, 4);
        // REG_D[word2 & 7] gets the REMAINDER and REG_D[(word2 >> 12) & 7] gets the QUOTIENT;
        // for the 64-bit-dividend case, word2&7 holds the dividend's HIGH 32 bits, (word2>>12)&7
        // the LOW 32 bits.
        const u32 dq_reg = (moves_ext >> 12) & 7;
        const u32 dr_reg = moves_ext & 7;
        const bool is_signed = (moves_ext & 0x800) != 0;
        const bool is_64_dividend = (moves_ext & 0x400) != 0;
        if (src == 0) {
            uop_pc = LEGACY_SEQ;
            // DIV.L is 68020+-only, always the format-2 frame.
            exc_policy::enter_divl_zero_divide(*this);
            break;
        }
        const u64 dividend = is_64_dividend
            ? ((static_cast<u64>(regs.D[dr_reg]) << 32) | regs.D[dq_reg])
            : static_cast<u64>(regs.D[dq_reg]);
        bool overflow = false;
        u32 quot, rem;
        if (is_signed) {
            const i64 sd = is_64_dividend ? static_cast<i64>(dividend) : static_cast<i64>(static_cast<i32>(dividend));
            const i64 sv = static_cast<i64>(static_cast<i32>(src));
            const i64 q = sv == -1 ? static_cast<i64>(0ull - static_cast<u64>(sd)) : sd / sv;
            const i64 r = sv == -1 ? 0 : sd % sv;
            overflow = (q > 0x7FFFFFFFLL) || (q < -0x80000000LL);
            quot = static_cast<u32>(q);
            rem = static_cast<u32>(r);
        } else {
            const u64 q = dividend / static_cast<u32>(src);
            const u64 r = dividend % static_cast<u32>(src);
            overflow = q > 0xFFFFFFFFull;
            quot = static_cast<u32>(q);
            rem = static_cast<u32>(r);
        }
        if (!overflow) {
            // The real-ISA single-register form, e.g. DIVS.L D3,D7 with no separate remainder
            // register: quotient must be the one left standing, not remainder.
            regs.D[dr_reg] = rem;
            regs.D[dq_reg] = quot;
            regs.SR.C = 0;
            regs.SR.V = 0;
            regs.SR.Z = quot == 0;
            regs.SR.N = !!(quot & 0x80000000u);
        } else {
            regs.SR.V = 1;
        }
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_EXTB_L: {
        const u32 src = get_dr(ins->ea[0].reg, 1);
        const u32 result = static_cast<u32>(static_cast<i32>(static_cast<i8>(src & 0xFF)));
        set_dr(ins->ea[0].reg, result, 4);
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = result == 0;
        regs.SR.N = !!(result & 0x80000000u);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_BITFIELD_FETCH_EXT:
        moves_ext = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    // offset/width decode, literal-vs-register-indirect via ext-word bits 11/5; 0=BFTST,1=BFEXTU,
    // 2=BFCHG,3=BFEXTS,4=BFCLR,5=BFFFO,6=BFSET,7=BFINS, matching the real yyy field.
    case UOP_BITFIELD_DN: {
        const u32 word2 = moves_ext;
        u32 offset = (word2 >> 6) & 31;
        u32 width = word2;
        if (word2 & 0x800) offset = regs.D[offset & 7];
        if (word2 & 0x20) width = regs.D[width & 7];
        offset &= 31;
        width = ((width - 1) & 31) + 1;
        auto rol32 = [](u32 v, u32 n) -> u32 { n &= 31; return n ? ((v << n) | (v >> (32 - n))) : v; };
        auto ror32 = [](u32 v, u32 n) -> u32 { n &= 31; return n ? ((v >> n) | (v << (32 - n))) : v; };
        u32 &data = regs.D[ins->ea[0].reg];
        switch (ins->variant) {
            case 0: case 2: case 4: case 6: { // BFTST/BFCHG/BFCLR/BFSET
                const u32 mask = ror32(0xFFFFFFFFu << (32 - width), offset);
                regs.SR.N = !!((data << offset) & 0x80000000u);
                regs.SR.Z = (data & mask) == 0;
                regs.SR.C = regs.SR.V = 0;
                if (ins->variant == 2) data ^= mask;
                else if (ins->variant == 4) data &= ~mask;
                else if (ins->variant == 6) data |= mask;
                break;
            }
            case 1: case 3: case 5: { // BFEXTU/BFEXTS/BFFFO
                u32 v = rol32(data, offset);
                regs.SR.N = !!(v & 0x80000000u);
                if (ins->variant == 3) {
                    const i32 sv = static_cast<i32>(v) >> (32 - width);
                    regs.SR.Z = sv == 0;
                    regs.SR.C = regs.SR.V = 0;
                    regs.D[(word2 >> 12) & 7] = static_cast<u32>(sv);
                } else {
                    v >>= (32 - width);
                    regs.SR.Z = v == 0;
                    regs.SR.C = regs.SR.V = 0;
                    if (ins->variant == 5) {
                        u32 result_offset = offset;
                        for (u32 bit = 1u << (width - 1); bit && !(v & bit); bit >>= 1) result_offset++;
                        regs.D[(word2 >> 12) & 7] = result_offset;
                    } else {
                        regs.D[(word2 >> 12) & 7] = v;
                    }
                }
                break;
            }
            default: { // BFINS
                const u32 mask = ror32(0xFFFFFFFFu << (32 - width), offset);
                u32 insert = regs.D[(word2 >> 12) & 7] << (32 - width);
                regs.SR.N = !!(insert & 0x80000000u);
                regs.SR.Z = insert == 0;
                regs.SR.C = regs.SR.V = 0;
                insert = ror32(insert, offset);
                data = (data & ~mask) | insert;
                break;
            }
        }
        prefetch_stage_program_fetch();
        break;
    }

    // full-vs-brief format for An-index/PC-index is a RUNTIME extension-word property.
    case UOP_BITFIELD_MEM_PATCH: {
        if (ea_ext1_need_bd_fetch) {
            ea_ext1_need_bd_fetch = false;
            ea_ext1_bd_return_pc = uop_pc - 1;
            if (ea_ext1_shift_pending) {
                ea_ext1_shift_pending = false;
                ea_ext1_preshift_target = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG_DEFERRED : SEQ_EA_EXT1_BD_WORD_DEFERRED;
                uop_pc = SEQ_EA_EXT1_PRESHIFT;
            } else {
                uop_pc = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG : SEQ_EA_EXT1_BD_WORD;
            }
            break;
        }
        if (ea_ext1_need_indirect) {
            ea_ext1_need_indirect = false;
            ea_ext1_indirect_return_pc = uop_pc - 1;
            const u32 bd_i = ea_ext1_bdsize >= 2 ? ea_ext1_bdsize - 1 : 0;
            const u32 outer_i = (ea_ext1_iis & 3) ? (ea_ext1_iis & 3) - 1 : 0;
            if (ea_ext1_shift_pending && (bd_i != 0 || outer_i != 0)) {
                ea_ext1_shift_pending = false;
                ea_ext1_preshift_target = SEQ_EA_EXT1_IND_DEFERRED[bd_i][outer_i];
                uop_pc = SEQ_EA_EXT1_PRESHIFT;
                break;
            }
            uop_pc = SEQ_EA_EXT1_IND[bd_i][outer_i];
            break;
        }
        if (ins->ea[0].kind == AM_address_register_indirect)
            state.op[0].addr = regs.A[ins->ea[0].reg];
        bf_program_read = (ins->ea[0].kind == AM_program_counter_with_displacement) ||
                          (ins->ea[0].kind == AM_program_counter_with_index);
        const u32 word2 = moves_ext;
        i32 offset = static_cast<i32>((word2 >> 6) & 31);
        u32 width = word2;
        if (word2 & 0x800) offset = static_cast<i32>(regs.D[static_cast<u32>(offset) & 7]);
        if (word2 & 0x20) width = regs.D[width & 7];
        bf_orig_offset = offset;
        width = ((width - 1) & 31) + 1;
        bf_width = width;
        u32 ea = state.op[0].addr + static_cast<u32>(offset / 8);
        offset %= 8;
        if (offset < 0) { offset += 8; ea--; }
        bf_ea = ea;
        bf_offset = static_cast<u32>(offset);
        state.op[0].addr = bf_ea;
        switch (ins->variant) {
            case 0: case 1: case 3: case 5: // BFTST/BFEXTU/BFEXTS/BFFFO
                uop_pc = SEQ_BITFIELD_READLONG;
                break;
            default: { // BFCHG(2)/BFCLR(4)/BFSET(6)/BFINS(7). MAME's memory RMW ALWAYS reads a full
                const u32 bcount = ((bf_offset + bf_width) > 32) ? 5 : 4;
                uop_pc = SEQ_BITFIELD_RD[bcount - 1];
                break;
            }
        }
        break;
    }

    case UOP_BITFIELD_RD_SETUP: {
        const u32 sz = u.a;
        const u32 ea = bf_ea + u.b;
        state.op[0].addr = ea;
        if constexpr (cpukind >= M68K_M68020) {
            if ((ea & 1) && (sz == 4 || sz == 2)) {
                misalign_ea = ea; misalign_acc = 0; misalign_prog = bf_program_read ? 1 : 0; misalign_fc = 0xFF;
                state.bus_cycle.addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.FC = MAKE_FC(bf_program_read ? 1 : 0); pins.RW = 0; pins.Addr = (ea & ~1u) & cpu_traits<cpukind>::address_mask;
                pins.UDS = 0; pins.LDS = 1;
                misalign_step = (sz == 4) ? 3 : 2; misalign_is_long = (sz == 4);
                break;
            }
        }
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        // PC-relative operands are read via the PROGRAM function code on real HW.
        pins.FC = MAKE_FC(bf_program_read ? 1 : 0); pins.RW = 0; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) { pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0; }
        else { pins.UDS = pins.LDS = 1; }
        break;
    }

    case UOP_BITFIELD_WR_SETUP: {
        const u32 sz = u.a;
        const u32 ea = bf_ea + u.b;
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        if (sz == 1) {
            pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0;
            const u8 byte = (u.c == 0) ? static_cast<u8>((bf_result_lo >> 24) & 0xFF)
                          : (u.c == 1)           ? static_cast<u8>((bf_result_lo >> 8) & 0xFF)
                          : bf_result_hi;
            pins.D = static_cast<u16>(byte * 0x0101u);
        } else {
            pins.UDS = pins.LDS = 1;
            pins.D = static_cast<u16>(u.c ? (bf_result_lo & 0xFFFF) : (bf_result_lo >> 16));
        }
        break;
    }

    case UOP_BITFIELD_RL_MAYBE_BYTE:
        bf_raw_lo = state.op[0].val;
        if ((bf_offset + bf_width) > 32) {
        } else {
            bf_raw_hi = 0;
            uop_pc = SEQ_BITFIELD_RL_COMPUTE;
        }
        break;

    case UOP_BITFIELD_RL_STASH_BYTE:
        bf_raw_hi = static_cast<u8>(state.op[0].val & 0xFF);
        break;

    case UOP_BITFIELD_RL_COMPUTE: {
        const u32 offset = bf_offset;
        const u32 width = bf_width;
        auto lshift_safe = [](u32 v, u32 s) -> u32 { return s < 32 ? (v << s) : 0; };
        if (ins->variant == 0) { // BFTST
            const u32 mask_base = lshift_safe(0xFFFFFFFFu, 32 - width);
            const u32 mask_long = mask_base >> offset;
            const u32 data_long = bf_raw_lo;
            const u32 nflag = ((data_long & (0x80000000u >> offset)) << offset) >> 24;
            u32 zflag = data_long & mask_long;
            if ((width + offset) > 32) {
                const u32 mask_byte = mask_base & 0xFF;
                zflag |= (static_cast<u32>(bf_raw_hi) & mask_byte);
            }
            regs.SR.N = (nflag & 0x80) != 0;
            regs.SR.Z = zflag == 0;
            regs.SR.C = regs.SR.V = 0;
        } else { // BFEXTU(1)/BFEXTS(3)/BFFFO(5): shared shift-compute, then per-op finish
            u32 data = lshift_safe(bf_raw_lo, offset);
            if ((offset + width) > 32) data |= (static_cast<u32>(bf_raw_hi) << offset) >> 8;
            regs.SR.N = (data & 0x80000000u) != 0;
            regs.SR.C = regs.SR.V = 0;
            const u32 dreg = (moves_ext >> 12) & 7;
            if (ins->variant == 3) { // BFEXTS: sign-extended
                const i32 sv = static_cast<i32>(data) >> (32 - width);
                regs.SR.Z = sv == 0;
                regs.D[dreg] = static_cast<u32>(sv);
            } else {
                data >>= (32 - width);
                regs.SR.Z = data == 0;
                if (ins->variant == 5) { // BFFFO: bit-scan from the ORIGINAL offset
                    i32 result_offset = bf_orig_offset;
                    for (u32 bit = 1u << (width - 1); bit && !(data & bit); bit >>= 1) result_offset++;
                    regs.D[dreg] = static_cast<u32>(result_offset);
                } else { // BFEXTU
                    regs.D[dreg] = data;
                }
            }
        }
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_BITFIELD_ASSEMBLE1:
        bf_raw_lo = (state.op[0].val & 0xFFu) << 24;
        bf_raw_hi = 0;
        uop_pc = SEQ_BITFIELD_RW_COMPUTE;
        break;

    case UOP_BITFIELD_ASSEMBLE2:
        bf_raw_lo = (state.op[0].val & 0xFFFFu) << 16;
        bf_raw_hi = 0;
        uop_pc = SEQ_BITFIELD_RW_COMPUTE;
        break;

    case UOP_BITFIELD_ASSEMBLE3_STASH:
        bf_raw_lo = (state.op[0].val & 0xFFFFu) << 16;
        break;

    case UOP_BITFIELD_ASSEMBLE3_FINAL:
        bf_raw_lo |= (state.op[0].val & 0xFFu) << 8;
        bf_raw_hi = 0;
        uop_pc = SEQ_BITFIELD_RW_COMPUTE;
        break;

    case UOP_BITFIELD_ASSEMBLE4:
        bf_raw_lo = state.op[0].val;
        bf_raw_hi = 0;
        uop_pc = SEQ_BITFIELD_RW_COMPUTE;
        break;

    case UOP_BITFIELD_ASSEMBLE5_STASH:
        bf_raw_lo = state.op[0].val;
        break;

    case UOP_BITFIELD_ASSEMBLE5_FINAL:
        bf_raw_hi = static_cast<u8>(state.op[0].val & 0xFF);
        uop_pc = SEQ_BITFIELD_RW_COMPUTE;
        break;

    case UOP_BITFIELD_RW_COMPUTE: {
        const u32 offset = bf_offset;
        const u32 width = bf_width;
        auto lshift_safe = [](u32 v, u32 s) -> u32 { return s < 32 ? (v << s) : 0; };
        const u32 field = lshift_safe(bf_raw_lo, offset) | (static_cast<u32>(bf_raw_hi) >> (8 - offset));
        const u32 mask_base = lshift_safe(0xFFFFFFFFu, 32 - width);
        u32 new_field;
        u32 nflag_src, zflag_src;
        switch (ins->variant) {
            case 2: // BFCHG
                nflag_src = zflag_src = field & mask_base;
                new_field = field ^ mask_base;
                break;
            case 4: // BFCLR
                nflag_src = zflag_src = field & mask_base;
                new_field = field & ~mask_base;
                break;
            case 6: // BFSET
                nflag_src = field;
                zflag_src = field & mask_base;
                new_field = field | mask_base;
                break;
            default: { // BFINS (7)
                const u32 insert = lshift_safe(regs.D[(moves_ext >> 12) & 7], 32 - width);
                nflag_src = zflag_src = insert;
                new_field = (field & ~mask_base) | insert;
                break;
            }
        }
        regs.SR.N = (nflag_src & 0x80000000u) != 0;
        regs.SR.Z = zflag_src == 0;
        regs.SR.C = regs.SR.V = 0;
        const u32 lomask = lshift_safe(0xFFFFFFFFu, 32 - offset);
        const u32 himask = (0xFFu >> offset) & 0xFFu;
        bf_result_lo = (bf_raw_lo & lomask) | (new_field >> offset);
        bf_result_hi = static_cast<u8>((bf_raw_hi & himask) | ((new_field << (8 - offset)) & 0xFF));
        const u32 bcount = ((offset + width) > 32) ? 5 : 4;
        uop_pc = SEQ_BITFIELD_WR[bcount - 1];
        break;
    }
