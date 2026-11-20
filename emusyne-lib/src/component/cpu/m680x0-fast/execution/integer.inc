    case UOP_ALU: {
        u32 a, b;
        switch (u.b) {
            case ASRC_QIMM: a = ins->ea[0].reg; b = get_dr(ins->ea[1].reg, ins->sz); break;
            case ASRC_MEM: a = state.op[0].val; b = get_dr(ins->ea[1].reg, ins->sz); break;
            case ASRC_RMW: a = get_dr(ins->ea[0].reg, ins->sz); b = state.op[0].val; break;
            default: a = get_r(&ins->ea[0], ins->sz); b = get_dr(ins->ea[1].reg, ins->sz); break;
        }
        switch (u.a) {
            case AOP_ADD: state.instruction.result = ADD(a, b, ins->sz, 0); break;
            case AOP_ADDX: state.instruction.result = ADD(a, b, ins->sz, 1); break;
            case AOP_SUB: state.instruction.result = SUB(a, b, ins->sz, 0, 1); break;
            case AOP_SUBX: state.instruction.result = SUB(a, b, ins->sz, 1, 1); break;
            case AOP_AND: state.instruction.result = AND(a, b, ins->sz); break;
            case AOP_OR: state.instruction.result = OR(a, b, ins->sz); break;
            case AOP_EOR: state.instruction.result = EOR(a, b, ins->sz); break;
            case AOP_CMP: CMP(a, b, ins->sz); break;
        }
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_MOVE_DR_DR: {
        const u32 src = (u.b == ASRC_MEM) ? state.op[0].val : get_r(&ins->ea[0], ins->sz);
        const u32 mask = ins->sz == 1 ? 0xFFu : ins->sz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
        const u32 msb = ins->sz == 1 ? 0x80u : ins->sz == 2 ? 0x8000u : 0x80000000u;
        state.instruction.result = src;
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = (src & mask) == 0;
        regs.SR.N = !!(src & msb);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_MOVEQ: {
        const u32 v = static_cast<u32>(static_cast<i32>(static_cast<i8>(ins->ea[0].reg & 0xFF)));
        regs.D[ins->ea[1].reg] = v;
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = v == 0;
        regs.SR.N = !!(v & 0x80000000u);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_TST_DR: {
        // 68020+ TST also allows An-direct, word/long only.
        const u32 mask = ins->sz == 1 ? 0xFFu : ins->sz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
        const u32 msb = ins->sz == 1 ? 0x80u : ins->sz == 2 ? 0x8000u : 0x80000000u;
        const u32 v = get_r(&ins->ea[0], ins->sz) & mask;
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = v == 0;
        regs.SR.N = !!(v & msb);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_SWAP: {
        u32 a = regs.D[ins->ea[0].reg];
        a = (a << 16) | (a >> 16);
        regs.D[ins->ea[0].reg] = a;
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = a == 0;
        regs.SR.N = !!(a & 0x80000000u);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_EXT: {
        const u32 src = get_dr(ins->ea[0].reg, ins->sz >> 1);
        u32 result = ins->sz == 2 ? static_cast<u32>(static_cast<i32>(static_cast<i8>(src & 0xFF)))
                                  : static_cast<u32>(static_cast<i32>(static_cast<i16>(src & 0xFFFF)));
        set_dr(ins->ea[0].reg, result, ins->sz);
        const u32 mask = ins->sz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
        const u32 msb = ins->sz == 2 ? 0x8000u : 0x80000000u;
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = (result & mask) == 0;
        regs.SR.N = !!(result & msb);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_CLR_DR:
        set_dr(ins->ea[0].reg, 0, ins->sz);
        regs.SR.C = regs.SR.V = regs.SR.N = 0;
        regs.SR.Z = 1;
        prefetch_stage_program_fetch();
        break;

    case UOP_NOT_DR: {
        const u32 mask = ins->sz == 1 ? 0xFFu : ins->sz == 2 ? 0xFFFFu : 0xFFFFFFFFu;
        const u32 msb = ins->sz == 1 ? 0x80u : ins->sz == 2 ? 0x8000u : 0x80000000u;
        const u32 result = (~get_dr(ins->ea[0].reg, ins->sz)) & mask;
        set_dr(ins->ea[0].reg, result, ins->sz);
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = result == 0;
        regs.SR.N = !!(result & msb);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_NEG_DR:
        state.instruction.result = SUB(get_dr(ins->ea[0].reg, ins->sz), 0, ins->sz, 0, 1);
        set_dr(ins->ea[0].reg, state.instruction.result, ins->sz);
        prefetch_stage_program_fetch();
        break;

    case UOP_NEGX_DR:
        state.instruction.result = SUB(get_dr(ins->ea[0].reg, ins->sz), 0, ins->sz, 1, 1);
        set_dr(ins->ea[0].reg, state.instruction.result, ins->sz);
        prefetch_stage_program_fetch();
        break;

    case UOP_SCC_DR: {
        const bool cond = cc_condition(ins);
        if constexpr (cpu_traits<cpukind>::table_timing) {
            if (cpukind == M68K_M68040 && ins->family >= M68x::FAM_FBCC) pending_cycle_charge += 7;
        }
        state.instruction.result = cond ? 0xFFu : 0u;
        waits = cond ? 2u : 0u;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_CMPM: {
        const u32 ay = state.op[1].val, ax = state.op[0].val;
        CMP(ay, ax, ins->sz);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_BITOP: {
        const u32 bit = ((u.b == ASRC_MEM) ? state.op[0].val : regs.D[ins->ea[0].reg]) & 31;
        const u32 dst = regs.D[ins->ea[1].reg];
        regs.SR.Z = ((dst >> bit) & 1u) == 0;
        u32 r = dst;
        switch (u.a) {
            case 1: r = dst ^ (1u << bit); break;
            case 2: r = dst & ~(1u << bit); break;
            case 3: r = dst | (1u << bit); break;
            default: break;
        }
        state.instruction.result = r;
        const bool imm = (u.b == ASRC_MEM);
        switch (u.a) {
            case 0: waits = imm ? 4u : 2u; break;
            case 1: waits = imm ? 4u : ((bit >= 16) ? 4u : 2u); break;
            case 2: waits = (bit >= 16) ? 6u : 4u; break;
            default: waits = imm ? 4u : ((bit >= 16) ? 4u : 2u); break;
        }
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_BITOP_DI: {
        const u32 bit = state.op[1].val & 31;
        const u32 dst = regs.D[ins->ea[0].reg];
        regs.SR.Z = ((dst >> bit) & 1u) == 0;
        u32 r = dst;
        switch (u.a) {
            case 1: r = dst ^ (1u << bit); break;
            case 2: r = dst & ~(1u << bit); break;
            case 3: r = dst | (1u << bit); break;
            default: break;
        }
        if (u.a != 0) regs.D[ins->ea[0].reg] = r;
        switch (u.a) {
            case 0: waits = 2u; break;
            case 2: waits = (bit >= 16) ? 6u : 4u; break;
            default: waits = (bit >= 16) ? 4u : 2u; break;
        }
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_FETCH_BIT:
        state.op[1].val = regs.IRC & 0xFFFF;
        prefetch_stage_program_fetch();
        break;

    case UOP_FETCH_BIT_HI:
        state.op[1].val = (regs.IRC & 0xFFFF) << 16;
        prefetch_stage_program_fetch();
        break;

    case UOP_FETCH_BIT_LO:
        state.op[1].val |= (regs.IRC & 0xFFFF);
        prefetch_stage_program_fetch();
        break;

    case UOP_ALUI_M: {
        const u32 imm = (u.b == ASRC_QIMM) ? ins->ea[0].reg : state.op[1].val;
        const u32 m = state.op[0].val;
        u32 r = 0;
        switch (u.a) {
            case AOP_ADD: r = ADD(imm, m, ins->sz, 0); break;
            case AOP_SUB: r = SUB(imm, m, ins->sz, 0, 1); break;
            case AOP_AND: r = AND(imm, m, ins->sz); break;
            case AOP_OR: r = OR(imm, m, ins->sz); break;
            case AOP_EOR: r = EOR(imm, m, ins->sz); break;
            case AOP_CMP: CMP(imm, m, ins->sz); break;
            default: break;
        }
        state.instruction.result = r;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_BITOP_M: {
        const u32 bit = ((u.b == ASRC_MEM) ? state.op[1].val : regs.D[ins->ea[0].reg]) & 7;
        const u32 v = state.op[0].val & 0xFF;
        regs.SR.Z = ((v >> bit) & 1u) == 0;
        u32 r = v;
        switch (u.a) {
            case 1: r = (v ^ (1u << bit)) & 0xFF; break;
            case 2: r = (v & ~(1u << bit)) & 0xFF; break;
            case 3: r = (v | (1u << bit)) & 0xFF; break;
            default: break;
        }
        state.instruction.result = r;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_MUL: {
        const u32 srcv = ((u.b == ASRC_MEM) ? state.op[0].val : regs.D[ins->ea[0].reg]) & 0xFFFF;
        const u32 dstv = regs.D[ins->ea[1].reg] & 0xFFFF;
        u32 result;
        u32 bc = 0;
        if (u.a) {
            result = static_cast<u32>(static_cast<i32>(static_cast<i16>(srcv)) * static_cast<i32>(static_cast<i16>(dstv)));
            u16 n = static_cast<u16>((srcv << 1) ^ srcv);
            while (n) { bc += n & 1; n >>= 1; }
        } else {
            result = srcv * dstv;
            u16 n = static_cast<u16>(srcv);
            while (n) { bc += n & 1; n >>= 1; }
        }
        regs.D[ins->ea[1].reg] = result;
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = result == 0;
        regs.SR.N = !!(result & 0x80000000u);
        waits = 34u + bc * 2u; // 68000 hardware count-dependent formula
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_NBCD: {
        const u32 source = ((u.b == ASRC_MEM) ? state.op[0].val : get_dr(ins->ea[0].reg, 1)) & 0xFF;
        u32 result = (0u - source - regs.SR.X) & 0xFFFFFFFF;
        u32 c = 0, v = 0, flag_byte_override = 0;
        const u32 adjustLo = !!(((0u ^ source ^ result) & 0x10));
        const u32 adjustHi = !!(result & 0x100);
        if constexpr (cpukind == M68K_M68000) {
            if (adjustLo) { u32 prev = result; result -= 0x06; c = !!((~prev & 0x80) & (result & 0x80)); v |= !!((prev & 0x80) & (~result & 0x80)); }
            if (adjustHi) { u32 prev = result; result -= 0x60; c = 1; v |= !!((prev & 0x80) & (~result & 0x80)); }
        } else {
            const u32 dst = source;
            u32 res = (0u - dst - regs.SR.X);
            if (res != 0) {
                const u32 v_pre = res;
                if (((res | dst) & 0x0f) == 0) res = (res & 0xf0) | 6;
                res = (res + 0x9a) & 0xFF;
                v = !!((v_pre & ~res) & 0x80);
                c = 1;
                result = res;
            } else {
                v = 0;
                c = 0;
                result = source;
                flag_byte_override = 0x8000;
                if (u.b == ASRC_MEM) rmw_skip_write = true;
            }
        }
        state.instruction.result = result;
        regs.SR.C = regs.SR.X = c;
        regs.SR.V = v;
        const u32 flag_byte = (flag_byte_override == 0x8000) ? 0u
                            : (flag_byte_override ? flag_byte_override : (result & 0xFF));
        if (flag_byte) regs.SR.Z = 0;
        regs.SR.N = !!(flag_byte & 0x80);
        if (u.b == ASRC_DR) { set_dr(ins->ea[0].reg, result, 1); waits = 2; }
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_DIVU: {
        const u32 divisor = ((u.b == ASRC_MEM) ? state.op[0].val : regs.D[ins->ea[0].reg]) & 0xFFFF;
        const u32 dividend = regs.D[ins->ea[1].reg];
        if (divisor == 0) {
            uop_pc = LEGACY_SEQ;
            // Zero-divide is the same group 2, format-2-on-020+ bucket as CHK.
            exc_policy::enter_zero_divide(*this);
            break;
        }
        u32 result = dividend / divisor, quotient = dividend % divisor, ticks = 6;
        state.instruction.result = (quotient << 16) | result;
        // Overflow: 68000's real silicon sets N and clears Z/C.
        if (result > 0xFFFF) {
            if constexpr (cpukind == M68K_M68000) { regs.SR.C = regs.SR.Z = 0; regs.SR.V = regs.SR.N = 1; }
            else { regs.SR.V = 1; regs.SR.C = 0; } // DIV always clears C
            state.instruction.result = dividend; waits = 6;
        } else {
            u32 dvd = dividend, dvs = divisor << 16, last_msb;
            for (u32 i = 0; i < 15; i++) {
                ticks += 4; last_msb = (dvd & 0x80000000) != 0; dvd <<= 1;
                if (!last_msb) { ticks += 2; if (dvd < dvs) ticks += 2; }
                if (last_msb || (dvd >= dvs)) dvd -= dvs;
            }
            ticks += 6; waits = ticks;
            regs.SR.C = 0;
            regs.SR.Z = result == 0; regs.SR.N = !!(result & 0x8000); regs.SR.V = 0;
        }
        waits--; break;
    }

    case UOP_DIVS: {
        const i32 divisor = static_cast<i32>(static_cast<i16>(((u.b == ASRC_MEM) ? state.op[0].val : regs.D[ins->ea[0].reg]) & 0xFFFF));
        const i32 dividend = static_cast<i32>(regs.D[ins->ea[1].reg]);
        if (divisor == 0) {
            uop_pc = LEGACY_SEQ; regs.SR.u &= 0xFFF0;
            exc_policy::enter_zero_divide(*this);
            break;
        }
        i32 result = dividend / divisor, quotient = dividend % divisor;
        // Overflow: real 68000 silicon sets N and clears Z/C on overflow.
        u32 ticks = 8;
        if (dividend < 0) ticks += 2;
        const u32 divi32 = static_cast<u32>(dividend < 0 ? -dividend : dividend);
        const u32 divo32 = static_cast<u32>(divisor < 0 ? -divisor : divisor) << 16;
        if ((divi32 >= divo32) && (divisor != -32768)) {
            waits = ticks + 3;
            if constexpr (cpukind == M68K_M68000) { regs.SR.C = regs.SR.Z = 0; regs.SR.V = regs.SR.N = 1; }
            else { regs.SR.V = 1; regs.SR.C = 0; } // DIV always clears C
            state.instruction.result = static_cast<u32>(dividend); break;
        }
        if (divisor < 0) ticks += 2;
        else if (dividend < 0) ticks += 4;
        const u32 r = static_cast<u32>(result < 0 ? -result : result) | 1u;
        const u32 zeroes_count = 16u - static_cast<u32>(__builtin_popcount(static_cast<u16>(r)));
        ticks += 108 + zeroes_count * 2;
        state.instruction.result = (static_cast<u32>(static_cast<u16>(quotient)) << 16) | (static_cast<u32>(result) & 0xFFFF);
        if ((result > 32767) || (result < -32768)) {
            waits = ticks - 1;
            if constexpr (cpukind == M68K_M68000) { regs.SR.C = regs.SR.Z = 0; regs.SR.V = regs.SR.N = 1; }
            else { regs.SR.V = 1; regs.SR.C = 0; } // DIV always clears C
            state.instruction.result = static_cast<u32>(dividend); break;
        }
        waits = ticks - 1;
        regs.SR.C = 0;
        regs.SR.Z = result == 0; regs.SR.N = !!(result & 0x8000); regs.SR.V = 0;
        break;
    }

    case UOP_DIV_WRITE:
        regs.D[ins->ea[1].reg] = state.instruction.result;
        prefetch_stage_program_fetch();
        break;

    case UOP_TO_CCR: {
        const u32 src = (u.b == ASRC_DR) ? regs.D[ins->ea[0].reg] : state.op[0].val;
        set_SR((get_SR() & 0xFFE0) | (src & 0x001F), 0);
        // 68000 really does rewind and re-fetch; 68010+ fixed it: no rewind, single dummy fetch.
        if constexpr (cpukind == M68K_M68000) {
            regs.PC -= 2; regs.IPC = regs.PC; waits = 3; pf_count = 2;
        } else {
            regs.IPC = regs.PC; waits = 3; pf_count = 1;
        }
        break;
    }

    case UOP_TO_SR: {
        const u32 src = (u.b == ASRC_DR) ? regs.D[ins->ea[0].reg] : state.op[0].val;
        if constexpr (cpukind == M68K_M68000) {
            regs.PC -= 2; regs.IPC = regs.PC; waits = 3; pf_count = 2;
        } else {
            regs.IPC = regs.PC; waits = 3; pf_count = 1;
        }
        // SR write mask: 020/040 add T0(0x4000)+M(0x1000) to the 000/010 set (0xA71F -> 0xF71F).
        set_SR(src & ((cpukind >= M68K_M68020) ? 0xF71Fu : 0xA71Fu), 1);
        break;
    }

    case UOP_CHK: {
        const u64 mask = (ins->sz == 4) ? 0xFFFFFFFFull : 0xFFFFull;
        const u64 sign = (ins->sz == 4) ? 0x80000000ull : 0x8000ull;
        const u64 carry = mask + 1;
        const u64 a = get_dr(ins->ea[1].reg, ins->sz) & mask;
        const u64 b = (((u.b == ASRC_DR) ? get_dr(ins->ea[0].reg, ins->sz) : state.op[0].val) & mask);
        const u64 r = b - a;
        // In-range N is architecturally UNDEFINED.
        [[maybe_unused]] const bool chk_orig_n = regs.SR.N;
        regs.SR.u &= 0xFFF0;
        if (!(r & mask)) regs.SR.Z = 1;
        if (r & sign) regs.SR.N = 1;
        if (r & carry) regs.SR.C = 1;
        if (((b & ~a & ~r) | (~b & a & r)) & sign) regs.SR.V = 1;
        const u32 m_t = !(regs.SR.N || regs.SR.V);
        regs.SR.u &= 0xFFF0;
        if (!(a & mask)) regs.SR.Z = 1;
        if (a & sign) regs.SR.N = 1;
        regs.SR.C = regs.SR.V = 0;
        // CHK is a group 2, format-2-on-020+ exception: 68000/010 push the plain short frame,
        // 68020+ push the 6-word format-2 frame, the extra 2 words holding the opcode's own address.
        const bool ext1_family = ins->ea[0].kind == M68x::AM_address_register_indirect_with_displacement ||
                                  ins->ea[0].kind == M68x::AM_address_register_indirect_with_index ||
                                  ins->ea[0].kind == M68x::AM_absolute_short_data ||
                                  ins->ea[0].kind == M68x::AM_program_counter_with_displacement ||
                                  ins->ea[0].kind == M68x::AM_program_counter_with_index;
        const bool chk_imm_l = (ins->ea[0].kind == M68x::AM_immediate || ins->ea[0].kind == M68x::AM_imm32)
                               && ins->sz == 4;
        if (!m_t) {
            if constexpr (cpukind >= M68K_M68020) {
                if (chk_imm_l || ext1_family) { chk_trap_pending_waits = 7; chk_refill_ext1 = ext1_family; uop_pc = SEQ_CHK_TRAP_REFILL[0]; break; }
            }
            uop_pc = LEGACY_SEQ; exc_policy::enter_chk_trap(*this, 7, ext1_family, last_decode_pc); break;
        }
        if (regs.SR.N) {
            if constexpr (cpukind >= M68K_M68020) {
                if (chk_imm_l || ext1_family) { chk_trap_pending_waits = 9; chk_refill_ext1 = ext1_family; uop_pc = SEQ_CHK_TRAP_REFILL[0]; break; }
            }
            uop_pc = LEGACY_SEQ; exc_policy::enter_chk_trap(*this, 9, ext1_family, last_decode_pc); break;
        }
        if constexpr (cpukind >= M68K_M68010) regs.SR.N = chk_orig_n;
        waits = 5u;
        break;
    }

    case UOP_MOVEP_EA: {
        const u32 an_idx = (u.a == 0) ? 1u : 0u;
        const u32 d16 = static_cast<u32>(static_cast<i32>(static_cast<i16>(regs.IRC & 0xFFFF)));
        state.op[1].addr = regs.A[ins->ea[an_idx].reg] + d16;
        state.op[0].addr = ins->sz * 8;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_MOVEP_WR: {
        state.op[0].addr -= 8;
        const u32 ea = state.op[1].addr;
        const u32 byte = (regs.D[ins->ea[0].reg] >> state.op[0].addr) & 0xFF;
        state.op[1].addr += 2;
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0;
        pins.D = static_cast<u16>(byte * 0x0101u);
        break;
    }

    case UOP_MOVEP_RD: {
        const u32 ea = state.op[1].addr;
        state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 0; pins.Addr = ea & cpu_traits<cpukind>::address_mask;
        pins.UDS = (ea & 1) ? 0 : 1; pins.LDS = (ea & 1) ? 1 : 0;
        break;
    }

    case UOP_TRAP:
        uop_pc = LEGACY_SEQ;
        exc_policy::enter_trap_instruction(*this);
        break;

    case UOP_TRAPV_PF0:
        pins.FC = regs.SR.V ? 6 : MAKE_FC(1);
        pins.LDS = pins.UDS = 1;
        pins.RW = 0;
        pins.Addr = regs.PC & cpu_traits<cpukind>::address_mask;
        state.bus_cycle.addr = regs.PC & cpu_traits<cpukind>::address_mask;
        break;

    case UOP_STOP:
        if constexpr (cpukind >= M68K_M68010) {
            // 010+: STOP completes its prefetch pipeline before halting.
            set_SR(regs.IR & 0xFFFF, 1);
            regs.IPC = regs.PC;
            waits = 1;
            if constexpr (cpu_traits<cpukind>::table_timing) { if (ins) pending_cycle_charge += ins->base_cycles + 1; }
            break;
        }
        // 68000: halt immediately, no refill.
        set_SR(regs.IRC & 0xFFFF, 1);
        halted = 1;
        uop_pc = SEQ_STOPPED;
        break;

    case UOP_TAS_DR: {
        const u32 v = regs.D[ins->ea[0].reg] & 0xFF;
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = (v == 0);
        regs.SR.N = !!(v & 0x80);
        regs.D[ins->ea[0].reg] = (regs.D[ins->ea[0].reg] & ~0xFFu) | (v | 0x80);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_TAS_M: {
        const u32 v = state.op[0].val & 0xFF;
        regs.SR.C = regs.SR.V = 0;
        regs.SR.Z = (v == 0);
        regs.SR.N = !!(v & 0x80);
        state.instruction.result = v | 0x80;
        waits = 1;
        break;
    }

    case UOP_RESET:
        pins.RESET = 1;
        waits = 127;
        // The externally-visible reset pulse is a fixed per-CPU duration; 68020/040 hold the pulse
        // asserted far longer.
        if constexpr (cpu_traits<cpukind>::table_timing) {
            pending_cycle_charge += (cpukind == M68K_M68010) ? 130 : 518;
        }
        break;

    case UOP_RESET_DONE:
        pins.RESET = 0;
        prefetch_stage_program_fetch();
        break;

    case UOP_MOVE_USP:
        if (u.a == 0) regs.ASP = regs.A[ins->ea[0].reg];
        else regs.A[ins->ea[0].reg] = regs.ASP;
        prefetch_stage_program_fetch();
        break;

    case UOP_LOGI_CCR: {
        const u32 imm = regs.IR & 0xFFFF;
        u32 v = get_SR() & 0x1F;
        switch (u.a) { case AOP_AND: v &= imm; break; case AOP_OR: v |= (imm & 0x1F); break; default: v ^= (imm & 0x1F); break; }
        set_SR((get_SR() & 0xFFE0) | (v & 0x1F), 0);
        // 68000 has a genuine hardware quirk here: it re-reads the word it just prefetched,
        // rewinding PC by one word, before the real dummy prefetch cycle. 68010+ fixed this:
        // no rewind, and only ONE dummy prefetch cycle follows, not two.
        if constexpr (cpukind == M68K_M68000) {
            regs.PC -= 2; regs.IPC = regs.PC; waits = 7; pf_count = 2;
        } else {
            regs.IPC = regs.PC; waits = 7; pf_count = 1;
        }
        break;
    }

    case UOP_LOGI_SR: {
        const u32 imm = regs.IR & 0xFFFF;
        u32 data;
        switch (u.a) { case AOP_AND: data = imm & get_SR(); break; case AOP_OR: data = imm | get_SR(); break; default: data = (imm & ((cpukind >= M68K_M68020) ? 0xF71Fu : 0xA71Fu)) ^ get_SR(); break; } // EOR mask: 020/040 add T0+M
        if constexpr (cpukind == M68K_M68000) {
            regs.PC -= 2; regs.IPC = regs.PC; waits = 7; pf_count = 2;
        } else {
            regs.IPC = regs.PC; waits = 7; pf_count = 1;
        }
        set_SR(data, 1);
        break;
    }

    case UOP_FROM_SR: {
        state.instruction.result = get_SR();
        if (u.b == ASRC_DR) { set_dr(ins->ea[0].reg, state.instruction.result, 2); waits = 2; }
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_SHIFT_M: {
        const u32 v = state.op[0].val;
        u32 r;
        switch (u.a) {
            case 0: r = ASL(v, 1, 2); break; case 1: r = ASR(v, 1, 2); break;
            case 2: r = LSL(v, 1, 2); break; case 3: r = LSR(v, 1, 2); break;
            case 4: r = ROL(v, 1, 2); break; case 5: r = ROR(v, 1, 2); break;
            case 6: r = ROXL(v, 1, 2); break; default: r = ROXR(v, 1, 2); break;
        }
        state.instruction.result = r;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_SCC_M: {
        const bool cond = cc_condition(ins);
        if constexpr (cpu_traits<cpukind>::table_timing) {
            if (cpukind == M68K_M68040 && ins->family >= M68x::FAM_FBCC) pending_cycle_charge += 7;
        }
        state.instruction.result = cond ? 0xFFu : 0u;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_ADDA_RA: {
        const u32 src = (u.b == ASRC_MEM) ? state.op[0].val : get_r(&ins->ea[0], ins->sz);
        const u32 a = ins->sz == 2 ? static_cast<u32>(static_cast<i32>(static_cast<i16>(src & 0xFFFF))) : src;
        regs.A[ins->ea[1].reg] += a;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_SUBA_RA: {
        const u32 src = (u.b == ASRC_MEM) ? state.op[0].val : get_r(&ins->ea[0], ins->sz);
        const u32 a = ins->sz == 2 ? static_cast<u32>(static_cast<i32>(static_cast<i16>(src & 0xFFFF))) : src;
        regs.A[ins->ea[1].reg] -= a;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_CMPA_RA: {
        const u32 src = (u.b == ASRC_MEM) ? state.op[0].val : get_r(&ins->ea[0], ins->sz);
        const u32 a = ins->sz == 2 ? static_cast<u32>(static_cast<i32>(static_cast<i16>(src & 0xFFFF))) : src;
        CMP(a, regs.A[ins->ea[1].reg], 4);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_LEA: {
        // LEA never dereferences the EA itself, but a memory-indirect-mode LEA still needs the
        // REAL final address.
        if (ea_ext1_need_bd_fetch) {
            ea_ext1_need_bd_fetch = false;
            ea_ext1_bd_return_pc = uop_pc - 1;
            uop_pc = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG : SEQ_EA_EXT1_BD_WORD;
            break;
        }
        if (ea_ext1_need_indirect) {
            ea_ext1_need_indirect = false;
            ea_ext1_indirect_return_pc = uop_pc - 1;
            const u32 bd_i = ea_ext1_bdsize >= 2 ? ea_ext1_bdsize - 1 : 0;
            const u32 outer_i = (ea_ext1_iis & 3) ? (ea_ext1_iis & 3) - 1 : 0;
            uop_pc = SEQ_EA_EXT1_IND[bd_i][outer_i];
            break;
        }
        const u32 addr = (ins->ea[0].kind == M68x::AM_address_register_indirect)
                           ? regs.A[ins->ea[0].reg] : state.op[0].addr;
        regs.A[ins->ea[1].reg] = addr;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_CALLM_AN_ADDR:
        state.op[0].addr = regs.A[ins->ea[0].reg];
        prefetch_stage_program_fetch();
        break;

    case UOP_BRANCH_SELFLOOP_DONE:
        regs.PC += 4;
        end_instruction<do_debug>();
        break;

    case UOP_PEA_PUSH: {
        if (ea_ext1_need_bd_fetch) {
            ea_ext1_need_bd_fetch = false;
            ea_ext1_bd_return_pc = uop_pc - 1;
            uop_pc = (ea_ext1_bdsize == 3) ? SEQ_EA_EXT1_BD_LONG : SEQ_EA_EXT1_BD_WORD;
            break;
        }
        if (ea_ext1_need_indirect) {
            ea_ext1_need_indirect = false;
            ea_ext1_indirect_return_pc = uop_pc - 1;
            const u32 bd_i = ea_ext1_bdsize >= 2 ? ea_ext1_bdsize - 1 : 0;
            const u32 outer_i = (ea_ext1_iis & 3) ? (ea_ext1_iis & 3) - 1 : 0;
            uop_pc = SEQ_EA_EXT1_IND[bd_i][outer_i];
            break;
        }
        const u32 addr = (ins->ea[0].kind == M68x::AM_address_register_indirect)
                           ? regs.A[ins->ea[0].reg] : state.op[0].addr;
        state.instruction.result = addr;
        regs.A[7] -= 4;
        const u32 sp = regs.A[7];
        if ((sp & 1) && cpu_policy::strict_data_alignment) { exc_policy::enter_address_error(*this, sp, 1, false); break; }
        state.op[1].addr = sp;
        state.bus_cycle.addr = sp & cpu_traits<cpukind>::address_mask;
        pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = sp & cpu_traits<cpukind>::address_mask;
        pins.UDS = pins.LDS = 1;
        pins.D = static_cast<u16>(addr >> 16);
        break;
    }

    case UOP_ADDQ_AR: {
        const u32 q = ins->ea[0].reg;
        if (u.a == 0) regs.A[ins->ea[1].reg] += q;
        else regs.A[ins->ea[1].reg] -= q;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_MOVEA: {
        const u32 src = (u.b == ASRC_MEM) ? state.op[0].val : get_r(&ins->ea[0], ins->sz);
        const u32 v = ins->sz == 2 ? static_cast<u32>(static_cast<i32>(static_cast<i16>(src & 0xFFFF))) : src;
        regs.A[ins->ea[1].reg] = v;
        prefetch_stage_program_fetch();
        break;
    }

#define M68X_SHIFT_UOP(NAME, FN, IS_ROTATE) \
    case NAME: { \
        const u32 cnt = (ins->ea[0].kind == M68x::AM_data_register_direct) \
                          ? (regs.D[ins->ea[0].reg] & 63) : ins->ea[0].reg; \
        state.instruction.result = FN(regs.D[ins->ea[1].reg], cnt, ins->sz); \
        waits = (ins->sz == 4 ? 4u : 2u) + cnt * 2u; \
        if constexpr (cpu_traits<cpukind>::table_timing) { \
            if (cnt != 0) \
                pending_cycle_charge += static_cast<i64>(cnt) << cpu_traits<cpukind>::cyc_shift; \
        } \
        prefetch_stage_program_fetch(); \
        break; \
    }
    M68X_SHIFT_UOP(UOP_ASL_DR, ASL, false)
    M68X_SHIFT_UOP(UOP_ASR_DR, ASR, false)
    M68X_SHIFT_UOP(UOP_LSL_DR, LSL, false)
    M68X_SHIFT_UOP(UOP_LSR_DR, LSR, false)
    M68X_SHIFT_UOP(UOP_ROL_DR, ROL, true)
    M68X_SHIFT_UOP(UOP_ROR_DR, ROR, true)
    M68X_SHIFT_UOP(UOP_ROXL_DR, ROXL, true)
    M68X_SHIFT_UOP(UOP_ROXR_DR, ROXR, true)
#undef M68X_SHIFT_UOP

    case UOP_EXG: {
        const u32 tmp = get_r(&ins->ea[0], 4);
        set_r(&ins->ea[0], get_r(&ins->ea[1], 4), 4);
        set_r(&ins->ea[1], tmp, 4);
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_BCDX_M: {
        const u32 src = state.op[1].val, dst = state.op[0].val;
        if (u.a == 0) {
            const u8 s = static_cast<u8>(src), d = static_cast<u8>(dst); const u32 x = regs.SR.X;
            u32 r;
            bool over;
            if constexpr (cpukind == M68K_M68000) {
                const u32 unadj = d + s + x;
                r = (d & 15) + (s & 15) + x;
                r += (d & 0xF0) + (s & 0xF0) + (((9 - r) >> 4) & 6);
                over = r > 0x9fu;
                if (over) r += 0x60;
                regs.SR.V = !!(~unadj & r & 0x80);
            } else {
                u32 res = static_cast<u32>(s & 0xf) + static_cast<u32>(d & 0xf) + x;
                const u32 corf = (res > 9) ? 6u : 0u;
                res += static_cast<u32>(s & 0xf0) + static_cast<u32>(d & 0xf0);
                u32 v = ~res;
                res += corf;
                over = res > 0x9fu;
                if (over) res -= 0xa0;
                v &= res;
                regs.SR.V = !!(v & 0x80);
                r = res & 0xFF;
            }
            regs.SR.Z = (r & 0xFF) ? 0 : regs.SR.Z;
            regs.SR.X = regs.SR.C = over;
            regs.SR.N = !!(r & 0x80);
            state.instruction.result = r;
        } else if (u.a == 1) {
            // SBCD's -(An),-(An) memory form: real 68000 hardware = per-digit subtractor with a
            // single +10 correction per nibble, no re-looping.
            const u8 rhs = static_cast<u8>(src), lhs = static_cast<u8>(dst); const i32 x = regs.SR.X;
            i32 r;
            bool carry;
            i32 lo, full_raw;
            if constexpr (cpukind == M68K_M68000) {
                lo = (lhs & 0xf) - (rhs & 0xf) - x;
                const i32 borrow1 = (lo < 0) ? 1 : 0;
                if (borrow1) lo += 10;
                i32 hi = (lhs >> 4) - (rhs >> 4) - borrow1;
                const i32 borrow2 = (hi < 0) ? 1 : 0;
                if (borrow2) hi += 10;
                const i32 combined = (hi << 4) + lo;
                r = combined & 0xFF;
                carry = (borrow2 != 0) || (combined < 0);
                full_raw = lhs - rhs - x;
            } else {
                lo = (lhs & 0xf) - (rhs & 0xf) - x;
                u32 rr = static_cast<u32>(lhs & 0xf) - static_cast<u32>(rhs & 0xf) - static_cast<u32>(x);
                const u32 corf = (rr > 0xf) ? 6u : 0u;
                rr += static_cast<u32>(lhs & 0xf0) - static_cast<u32>(rhs & 0xf0);
                if (rr > 0xff) { rr += 0xa0; carry = true; }
                else if (rr < corf) { carry = true; }
                else { carry = false; }
                r = static_cast<i32>((rr - corf) & 0xFF);
                full_raw = 0;
            }
            regs.SR.X = regs.SR.C = carry;
            regs.SR.Z = r ? 0 : regs.SR.Z;
            regs.SR.N = !!(r & 0x80);
            // V is "undefined" for BCD ops.
            if constexpr (cpukind == M68K_M68000) {
                regs.SR.V = !!(full_raw & ~r & 0x80);
            } else {
                const u32 v_pre = static_cast<u32>(lo) + static_cast<u32>(lhs & 0xf0) - static_cast<u32>(rhs & 0xf0);
                regs.SR.V = !!(v_pre & ~static_cast<u32>(r) & 0x80);
            }
            state.instruction.result = static_cast<u32>(r);
        } else if (u.a == 2) {
            state.instruction.result = ADD(src, dst, ins->sz, 1);
        } else {
            state.instruction.result = SUB(src, dst, ins->sz, 1, 1);
        }
        if (ins->sz == 4) {
            const u32 ea = state.op[0].addr + 2;
            state.bus_cycle.addr = ea & cpu_traits<cpukind>::address_mask;
            pins.FC = MAKE_FC(0); pins.RW = 1; pins.Addr = ea & cpu_traits<cpukind>::address_mask; pins.UDS = pins.LDS = 1;
            pins.D = static_cast<u16>(state.instruction.result & 0xFFFF);
        } else {
            prefetch_stage_program_fetch();
        }
        break;
    }

    case UOP_ABCD_DR: {
        const u8 source = static_cast<u8>(get_dr(ins->ea[0].reg, 1));
        const u8 dest = static_cast<u8>(get_dr(ins->ea[1].reg, 1));
        const u32 extend = regs.SR.X;
        u32 result;
        bool over;
        if constexpr (cpukind == M68K_M68000) {
            const u32 unadjusted_result = dest + source + extend;
            result = (dest & 15) + (source & 15) + extend;
            result += (dest & 0xF0) + (source & 0xF0) + (((9 - result) >> 4) & 6);
            over = result > 0x9fu;
            if (over) result += 0x60;
            regs.SR.V = !!(~unadjusted_result & result & 0x80);
        } else {
            u32 res = static_cast<u32>(source & 0xf) + static_cast<u32>(dest & 0xf) + extend;
            const u32 corf = (res > 9) ? 6u : 0u;
            res += static_cast<u32>(source & 0xf0) + static_cast<u32>(dest & 0xf0);
            u32 v = ~res;
            res += corf;
            over = res > 0x9fu;
            if (over) res -= 0xa0;
            v &= res;
            regs.SR.V = !!(v & 0x80);
            result = res & 0xFF;
        }
        regs.SR.Z = (result & 0xFF) ? 0 : regs.SR.Z;
        regs.SR.X = regs.SR.C = over;
        regs.SR.N = !!(result & 0x80);
        state.instruction.result = result;
        prefetch_stage_program_fetch();
        break;
    }

    case UOP_SBCD_DR: {
        const u8 rhs = static_cast<u8>(get_dr(ins->ea[0].reg, 1));
        const u8 lhs = static_cast<u8>(get_dr(ins->ea[1].reg, 1));
        const i32 extend = regs.SR.X;
        i32 result;
        bool carry;
        i32 lo, full_raw;
        if constexpr (cpukind == M68K_M68000) {
            // Real 68000 hardware uses a genuine PER-DIGIT decimal subtractor: each nibble
            // gets AT MOST ONE "+10" borrow correction, and the two corrected nibbles are then
            // COMBINED WITH A PLAIN ADD so that a still-negative low nibble, possible for
            // out-of-range/invalid BCD digit inputs, borrows into the high nibble:
            // lhs=0x10, rhs=0x0f, x=1 wants result 0xFA.
            lo = (lhs & 0xf) - (rhs & 0xf) - extend;
            const i32 borrow1 = (lo < 0) ? 1 : 0;
            if (borrow1) lo += 10;
            i32 hi = (lhs >> 4) - (rhs >> 4) - borrow1;
            const i32 borrow2 = (hi < 0) ? 1 : 0;
            if (borrow2) hi += 10;
            const i32 combined = (hi << 4) + lo;
            result = combined & 0xFF;
            carry = (borrow2 != 0) || (combined < 0);
            full_raw = lhs - rhs - extend;
        } else {
            lo = (lhs & 0xf) - (rhs & 0xf) - extend;
            u32 r = static_cast<u32>(lhs & 0xf) - static_cast<u32>(rhs & 0xf) - static_cast<u32>(extend);
            const u32 corf = (r > 0xf) ? 6u : 0u;
            r += static_cast<u32>(lhs & 0xf0) - static_cast<u32>(rhs & 0xf0);
            if (r > 0xff) { r += 0xa0; carry = true; }
            else if (r < corf) { carry = true; }
            else { carry = false; }
            result = static_cast<i32>((r - corf) & 0xFF);
            full_raw = 0;
        }
        regs.SR.X = regs.SR.C = carry;
        regs.SR.Z = result ? 0 : regs.SR.Z;
        regs.SR.N = !!(result & 0x80);
        // V is officially "undefined" for BCD ops.
        if constexpr (cpukind == M68K_M68000) {
            regs.SR.V = !!(full_raw & ~result & 0x80);
        } else {
            const u32 v_pre = static_cast<u32>(lo) + static_cast<u32>(lhs & 0xf0) - static_cast<u32>(rhs & 0xf0);
            regs.SR.V = !!(v_pre & ~static_cast<u32>(result) & 0x80);
        }
        state.instruction.result = static_cast<u32>(result);
        prefetch_stage_program_fetch();
        break;
    }
