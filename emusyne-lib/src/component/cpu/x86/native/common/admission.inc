    static constexpr bool direct_mmx_0f(u8 op) {
        switch (op) {
            case 0x60: case 0x61: case 0x62: case 0x63:
            case 0x64: case 0x65: case 0x66: case 0x67:
            case 0x68: case 0x69: case 0x6A: case 0x6B: case 0x6E: case 0x6F:
            case 0x71: case 0x72: case 0x73: case 0x77: case 0x7E: case 0x7F:
            case 0x74: case 0x75: case 0x76:
            case 0xD5: case 0xD8: case 0xD9: case 0xDB: case 0xDC: case 0xDD:
            case 0xD1: case 0xD2: case 0xD3:
            case 0xDF: case 0xE5: case 0xE8: case 0xE9: case 0xEB: case 0xEC:
            case 0xE1: case 0xE2:
            case 0xED: case 0xEF: case 0xF5: case 0xF8: case 0xF9: case 0xFA:
            case 0xF1: case 0xF2: case 0xF3:
            case 0xFC: case 0xFD: case 0xFE:
                return true;
            default:
                return false;
        }
    }
    static_assert([] {
        for (u32 op = 0; op < 256; op++)
            if (original_mmx_0f(static_cast<u8>(op)) !=
                direct_mmx_0f(static_cast<u8>(op)))
                return false;
        return true;
    }(), "every original-MMX opcode must have a direct native lowering");
    static constexpr bool direct_katmai_mmx_0f(u8 op) {
        return katmai_mmx_0f(op);
    }

    static constexpr bool direct_sse_move_0f(u8 op) {
        return (op >= 0x10 && op <= 0x18) || op == 0x28 || op == 0x29 || op == 0x2b ||
               op == 0x50 || (op >= 0x54 && op <= 0x57) || op == 0xc6;
    }

    static constexpr bool direct_sse_fp_0f(u8 op) {
        return (op >= 0x2a && op <= 0x2f && op != 0x2b) ||
               (op >= 0x51 && op <= 0x53) || op == 0x58 || op == 0x59 ||
               (op >= 0x5c && op <= 0x5f) || op == 0xc2;
    }

    // Encoding-level #UD forms. FE /2-7 and FF /7 are #UD on 286+.
    static bool baseline_static_ud(const cell_t &c, u8 mode) {
        const u8 op = c.opcode;
        const u8 sub = static_cast<u8>((c.modrm >> 3) & 7);
        const bool reg = c.has_modrm && c.ea.is_reg;
        const bool protected_mode = (mode & 2) && !(mode & 4);
        if (c.has_lock) {
            bool lockable = false;
            if (op < 0x38 && (op & 7) < 2) lockable = true;
            else if (op >= 0x80 && op <= 0x83) lockable = sub != 7;
            else if (op == 0x86 || op == 0x87) lockable = true;
            else if (op == 0xF6 || op == 0xF7) lockable = sub == 2 || sub == 3;
            else if (op == 0xFE || op == 0xFF) lockable = sub < 2;
            else if (op == 0x0F) {
                const u8 o2 = c.opcode2;
                if (o2 == 0xAB || o2 == 0xB3 || o2 == 0xBB) lockable = true;
                else if (o2 == 0xBA) lockable = sub >= 5;
                else if (o2 == 0xB0 || o2 == 0xB1 || o2 == 0xC0 || o2 == 0xC1) lockable = true;
                else if (o2 == 0xC7) lockable = sub == 1;
            }
            if (!lockable || !c.has_modrm || reg) return true;
        }
        switch (op) {
            case 0x62: return reg; // BOUND needs a memory pair
            case 0x63: return !protected_mode; // ARPL: PM only
            case 0x8C: return sub >= 6;
            case 0x8D: return reg; // LEA
            case 0x8E: return sub >= 6 || sub == SEG_CS;
            case 0x8F: return sub != 0;
            case 0xC4: case 0xC5: return reg; // LES/LDS
            case 0xC6: case 0xC7: return sub != 0;
            case 0xFE: return sub >= 2; // group 4 defines INC/DEC only
            case 0xFF: return sub == 7 || ((sub == 3 || sub == 5) && reg);
            case 0x0F: break;
            default: return false;
        }
        const u8 o2 = c.opcode2;
        switch (o2) {
            case 0x00: return !protected_mode || sub >= 6; // grp6
            case 0x01: // grp7
                return sub == 5 || (reg && (sub <= 3 || sub == 7));
            case 0x02: case 0x03: return !protected_mode; // LAR/LSL
            case 0x06: case 0x08: case 0x09: case 0x31: return false;
            case 0x0B: return true; // UD2
            case 0x20: case 0x22: return sub == 1 || sub > 4; // no such CR
            case 0x21: case 0x23: return false;
            case 0xB2: case 0xB4: case 0xB5: return reg; // LSS/LFS/LGS
            case 0xBA: return sub < 4;
            case 0xC7: return sub != 1 || reg; // CMPXCHG8B m64 only
            default: break;
        }
        if ((o2 >= 0x80 && o2 <= 0xAF && o2 != 0xA6 && o2 != 0xA7 && o2 != 0xAA &&
             o2 != 0xAE) || (o2 >= 0xB0 && o2 <= 0xC1 && o2 != 0xB8 && o2 != 0xB9) || (o2 >= 0xC8 && o2 <= 0xCF))
            return false;
        if constexpr (C::traits::isa686) {
            if (o2 == 0x30 || o2 == 0x32 || o2 == 0x33 || o2 == 0x34 || o2 == 0x35 ||
                (o2 >= 0x40 && o2 <= 0x4F) || p6_hint_nop_0f(o2))
                return false;
            if (C::traits::isa_mmx && (o2 == 0x77 || original_mmx_modrm_0f(o2)))
                return false;
        }
        if constexpr (C::traits::isa_fxsr)
            if (o2 == 0xAE || (C::traits::isa_sse && katmai_simd_0f(o2))) return false;
        return o2 != 0xFF;
    }

    static u64 classify(const cell_t &c) {
        const u8 op = c.opcode;
        const u8 sub = static_cast<u8>((c.modrm >> 3) & 7);
        if constexpr (C::traits::isa686) {
            if (p6_x87_register(op, c.modrm))
                return XNF_P6SIMD;
        }
        if (c.has_lock) {
            bool lockable = false;
            if (op < 0x38 && (op & 7) < 2) lockable = true;
            else if (op == 0x80 || op == 0x81 || op == 0x82 || op == 0x83)
                lockable = sub != 7;
            else if (op == 0x86 || op == 0x87) lockable = true;
            else if (op == 0xF6 || op == 0xF7) lockable = sub == 2 || sub == 3;
            else if (op == 0xFE || op == 0xFF) lockable = sub < 2;
            else if (op == 0x0F) {
                const u8 o2 = c.opcode2;
                if (o2 == 0xAB || o2 == 0xB3 || o2 == 0xBB) lockable = true; // BTS/BTR/BTC
                else if (o2 == 0xBA) lockable = sub >= 5; // grp8 BTS/BTR/BTC
                else if (C::traits::isa486 && (o2 == 0xB0 || o2 == 0xB1 ||
                                               o2 == 0xC0 || o2 == 0xC1))
                    lockable = true; // CMPXCHG / XADD (486+)
                else if (C::traits::isa586 && o2 == 0xC7) lockable = (sub == 1); // CMPXCHG8B (586+)
            }
            if (!lockable || c.ea.is_reg) return 0;
        }
        switch (op) {
            case 0x06: case 0x0E: case 0x16: case 0x1E:
                return XNF_STACK; // PUSH ES/CS/SS/DS
            case 0x88: case 0x89: case 0x8A: case 0x8B: return XNF_MOV;
            case 0xC6: case 0xC7: return sub == 0 && XNF_MOV;
            // MOV r/m,Sreg: ES/CS/SS/DS/FS/GS = sub 0-5; 6/7 #UD on 386.
            case 0x8C: return (sub < 6) ? XNF_SEGRD : 0;
            // MOV Sreg,r/m: CS is forbidden and 6/7 are #UD.
            case 0x8E:
                return (sub < 6 && sub != SEG_CS) ? XNF_SEGLOAD : 0;
            case 0xB0: case 0xB1: case 0xB2: case 0xB3:
            case 0xB4: case 0xB5: case 0xB6: case 0xB7:
            case 0xB8: case 0xB9: case 0xBA: case 0xBB:
            case 0xBC: case 0xBD: case 0xBE: case 0xBF: return XNF_MOV;
            case 0xA0: case 0xA1: case 0xA2: case 0xA3:
                return XNF_MOV;
            case 0x8D: // LEA with a register operand is #UD
                return !c.ea.is_reg ? XNF_LEA : 0;
            case 0x84: case 0x85: return XNF_ALU;
            case 0xA8: case 0xA9: return XNF_ALU;
            case 0x80: case 0x81: case 0x82: case 0x83: return XNF_ALU;
            case 0xF6: case 0xF7:
                if (sub <= 1) return XNF_ALU; // TEST r/m, imm
                if (sub <= 3) return XNF_INCDEC; // NOT / NEG
                if (sub >= 4 && op == 0xF7 && c.osize32) return XNF_MULDIV; // MUL/IMUL/DIV/IDIV 32
                if ((sub == 4 || sub == 5) && (op == 0xF6 || !c.osize32))
                    return XNF_MULDIV; // byte/word MUL/IMUL
                if ((sub == 6 || sub == 7) && (op == 0xF6 || !c.osize32))
                    return XNF_MULDIV; // byte/word DIV sub6 / IDIV sub7
                return 0;
            case 0x40: case 0x41: case 0x42: case 0x43:
            case 0x44: case 0x45: case 0x46: case 0x47:
            case 0x48: case 0x49: case 0x4A: case 0x4B:
            case 0x4C: case 0x4D: case 0x4E: case 0x4F: return XNF_INCDEC;
            case 0xFE: return sub <= 1 && XNF_INCDEC;
            case 0xFF:
                if (sub <= 1) return XNF_INCDEC;
                if (sub == 6) return XNF_STACK;
                if (sub == 2 || sub == 4) return XNF_INDIR;
                return 0;
            case 0x50: case 0x51: case 0x52: case 0x53:
            case 0x54: case 0x55: case 0x56: case 0x57:
            case 0x58: case 0x59: case 0x5A: case 0x5B:
            case 0x5C: case 0x5D: case 0x5E: case 0x5F:
                return XNF_STACK; // operand width and SS.B are independent
            case 0x68: case 0x6A: return XNF_STACK; // PUSH imm16/imm32
            case 0x9C: return XNF_STACK; // PUSHF/PUSHFD
            case 0x9D: return XNF_STACK; // POPF/POPFD
            case 0xC9: return XNF_STACK;
            case 0x8F: return sub == 0 && c.osize32 && XNF_STACK;
            case 0xC0: case 0xC1: case 0xD0: case 0xD1: return XNF_SHIFT;
            case 0xD2: case 0xD3:
                // SAL /6 is the SHL alias.
                return XNF_SHIFT;
            case 0x70: case 0x71: case 0x72: case 0x73:
            case 0x74: case 0x75: case 0x76: case 0x77:
            case 0x78: case 0x79: case 0x7A: case 0x7B:
            case 0x7C: case 0x7D: case 0x7E: case 0x7F:
                return XNF_JCC;
            case 0xE9: case 0xEB: return XNF_JCC;
            case 0xE8: return XNF_CALLRET;
            case 0xC2: case 0xC3: return XNF_CALLRET;
            case 0xE0: case 0xE1: case 0xE2: case 0xE3:
                return XNF_LOOP;
            case 0x69: case 0x6B: return XNF_IMUL; // IMUL r,rm,imm (16/32)
            case 0x86: case 0x87: return XNF_XCHG;
            case 0x90: case 0x91: case 0x92: case 0x93:
            case 0x94: case 0x95: case 0x96: case 0x97: return XNF_XCHG;
            case 0x98: case 0x99: return XNF_CONV;
            case 0x27: case 0x2F: case 0x37: case 0x3F:
                return C::traits::isa286 ? XNF_MISC : 0; // 286+ BCD flag contract
            case 0xD4: case 0xD5: case 0xD6: case 0xD7: return XNF_MISC;
            case 0xA4: case 0xA5: case 0xA6: case 0xA7:
            case 0xAA: case 0xAB: case 0xAC: case 0xAD:
            case 0xAE: case 0xAF: return XNF_STRING;
            case 0x00: case 0x01: case 0x02: case 0x03: case 0x04: case 0x05:
            case 0x08: case 0x09: case 0x0A: case 0x0B: case 0x0C: case 0x0D:
            case 0x10: case 0x11: case 0x12: case 0x13: case 0x14: case 0x15:
            case 0x18: case 0x19: case 0x1A: case 0x1B: case 0x1C: case 0x1D:
            case 0x20: case 0x21: case 0x22: case 0x23: case 0x24: case 0x25:
            case 0x28: case 0x29: case 0x2A: case 0x2B: case 0x2C: case 0x2D:
            case 0x30: case 0x31: case 0x32: case 0x33: case 0x34: case 0x35:
            case 0x38: case 0x39: case 0x3A: case 0x3B: case 0x3C: case 0x3D:
                return (op & 7) >= 4 || XNF_ALU;
            case 0x0F:
                if constexpr (C::traits::isa_sse) {
                    if (direct_sse_move_0f(c.opcode2) || direct_sse_fp_0f(c.opcode2) ||
                        (c.opcode2 == 0xae && (sub <= 3 || c.modrm == 0xf8)))
                        return XNF_SSE;
                }
                if (c.opcode2 == 0xA0 || c.opcode2 == 0xA8)
                    return XNF_STACK; // PUSH FS/GS
                if constexpr (C::traits::isa686) {
                    if (c.opcode2 >= 0x40 && c.opcode2 <= 0x4F)
                        return (!c.rep) ? XNF_CMOV : XNF_P6SIMD;
                    if (p6_integer_0f(c.opcode2) ||
                        (C::traits::isa_fxsr && c.opcode2 == 0xAE))
                        return XNF_P6SIMD;
                }
                if constexpr (C::traits::isa_mmx) {
                    const u8 o = c.opcode2;
                    if (original_mmx_0f(o)) {
                        const bool shift_shape = o < 0x71 || o > 0x73 ||
                            (c.ea.is_reg &&
                             (sub == 2 || sub == 6 || (sub == 4 && o != 0x73)));
                        if (direct_mmx_0f(o) && !c.rep && c.osize32 && shift_shape)
                            return XNF_MMX;
                        return XNF_P6SIMD;
                    }
                }
                if constexpr (C::traits::isa_sse) {
                    const u8 o = c.opcode2;
                    if (direct_katmai_mmx_0f(o) && !c.rep && c.osize32)
                        return XNF_MMX;
                    if (katmai_simd_0f(o))
                        return XNF_P6SIMD;
                }
                if (c.opcode2 >= 0x80 && c.opcode2 <= 0x8F)
                    return XNF_JCC;
                if (c.opcode2 >= 0x90 && c.opcode2 <= 0x9F)
                    return XNF_SETCC;
                if (c.opcode2 == 0xB6 || c.opcode2 == 0xB7 ||
                    c.opcode2 == 0xBE || c.opcode2 == 0xBF)
                    return XNF_MOVX;
                if (c.opcode2 == 0xAF) return XNF_IMUL; // IMUL r,rm (16/32)
                if (c.opcode2 == 0x31) return XNF_RDTSC; // RDTSC
                if (c.opcode2 == 0x08 || c.opcode2 == 0x09) return XNF_INVD; // INVD/WBINVD
                if (c.opcode2 == 0xA2) return XNF_CPUID; // CPUID
                if (c.opcode2 == 0xC7) // CMPXCHG8B m64: grp9 /1, memory operand only
                    return (sub == 1 && !c.ea.is_reg) ? XNF_CX8 : 0;
                if (c.opcode2 == 0xBC || c.opcode2 == 0xBD)
                    return XNF_BITSCAN; // BSF/BSR (16/32)
                if (c.opcode2 >= 0xC8 && c.opcode2 <= 0xCF)
                    return XNF_BSWAP; // BSWAP r32; modeled o16 form zeroes the register
                if (c.opcode2 == 0xC0 || c.opcode2 == 0xC1)
                    return XNF_XADD; // XADD
                if (c.opcode2 == 0xB0 || c.opcode2 == 0xB1)
                    return XNF_CMPXCHG; // CMPXCHG (not CMPXCHG8B, which is 0F C7/1)
                if (c.opcode2 == 0xA4 || c.opcode2 == 0xA5 ||
                    c.opcode2 == 0xAC || c.opcode2 == 0xAD)
                    return XNF_DSHIFT; // SHLD/SHRD (osize16 + osize32)
                if (c.opcode2 == 0xA3 || c.opcode2 == 0xAB ||
                    c.opcode2 == 0xB3 || c.opcode2 == 0xBB)
                    return XNF_BT; // BT/BTS/BTR/BTC, including signed memory element offsets
                if (c.opcode2 == 0xBA)
                    return sub >= 4 ? XNF_BT : 0; // BT-group imm8, reg or mem (bounded bit)
                return 0;
            default:
                return 0;
        }
    }
