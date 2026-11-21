static bool decode_access(fault_context *uc, bool &is_write, u8 &sz, u64 &sval, u32 &ilen, u32 &lreg, u8 &lkind) {
    const u8 *p0 = reinterpret_cast<const u8 *>(get_pc(uc)), *ip = p0;
    bool osz = false;
    u8 rex = 0;
    for (;;) {
        if (*ip == 0x66) {
            osz = true;
            ip++;
            continue;
        }
        if ((*ip & 0xF0) == 0x40) {
            rex = *ip;
            ip++;
            continue;
        }
        break;
    }
    u8 op = *ip++, op2 = 0;
    bool two = false;
    if (op == 0x0F) {
        two = true;
        op2 = *ip++;
    }
    const bool w = (rex & 8) != 0;
    lkind = 0;
    u8 g1 = 0;
    if (!two && op < 0x40 && (op & 7) < 4) {
        // ADD/OR/ADC/SBB/AND/SUB/XOR/CMP between r/m and a register: memory destination (00-01, 08-09, ...)
        // writes except CMP, register destination (02-03, ...) only reads
        sz = (op & 1) ? (w ? 8 : (osz ? 2 : 4)) : 1;
        is_write = !(op & 2) && (op >> 3) != 7;
        lkind = 100;
    } else if (!two) {
        switch (op) {
            case 0x8A: is_write = false; sz = 1; lkind = 2; break;
            case 0x8B: is_write = false; sz = w ? 8 : (osz ? 2 : 4); lkind = w ? 0 : (osz ? 3 : 1); break;
            case 0x88: is_write = true; sz = 1; break;
            case 0x89: is_write = true; sz = w ? 8 : (osz ? 2 : 4); break;
            case 0xC6: is_write = true; sz = 1; break;
            case 0xC7: is_write = true; sz = w ? 8 : (osz ? 2 : 4); break;
            case 0x80: g1 = 0x80; sz = 1; break; // grp1 r/m8, imm8
            case 0x81: g1 = 0x81; sz = w ? 8 : (osz ? 2 : 4); break; // grp1 r/m, imm16/32
            case 0x83: g1 = 0x83; sz = w ? 8 : (osz ? 2 : 4); break; // grp1 r/m, imm8 (sign-ext)
            case 0x84: is_write = false; sz = 1; lkind = 100; break; // test r/m8, r8   (flags only)
            case 0x85: is_write = false; sz = w ? 8 : (osz ? 2 : 4); lkind = 100; break; // test r/m, r
            case 0xF6: g1 = 0xF6; sz = 1; break; // grp3 r/m8  (/0,/1 test imm)
            case 0xF7: g1 = 0xF7; sz = w ? 8 : (osz ? 2 : 4); break; // grp3 r/m   (/0,/1 test imm)
            default: return false;
        }
    } else {
        switch (op2) {
            case 0xB6: is_write = false; sz = 1; lkind = 4; break; // movzx r, r/m8
            case 0xB7: is_write = false; sz = 2; lkind = 4; break; // movzx r, r/m16
            case 0xBE: is_write = false; sz = 1; lkind = w ? 6 : 5; break; // movsx r, r/m8
            case 0xBF: is_write = false; sz = 2; lkind = w ? 8 : 7; break; // movsx r, r/m16
            case 0xAF: is_write = false; sz = w ? 8 : (osz ? 2 : 4); lkind = 100; break; // imul r, r/m
            default: return false;
        }
    }
    u8 modrm = *ip++;
    const u8 mod = modrm >> 6, reg = (modrm >> 3) & 7, rm = modrm & 7;
    if (mod == 3) return false;
    if ((op == 0x8A || op == 0x88) && !rex && reg >= 4) return false;
    if (g1) {
        // modrm.reg is the sub-op. grp1: /7 CMP is read, /0../6 (ADD/OR/ADC/SBB/AND/SUB/XOR) are RMW.
        // grp3: /2 NOT and /3 NEG are RMW, /0../1 TEST and /4../7 MUL/DIV are reads.
        is_write = (g1 == 0xF6 || g1 == 0xF7) ? (reg == 2 || reg == 3) : (reg != 7);
        lkind = 100;
    }
    if (rm == 4) {
        u8 sib = *ip++;
        if (mod == 0 && (sib & 7) == 5) ip += 4;
    } else if (mod == 0 && rm == 5) ip += 4;
    if (mod == 1) ip += 1;
    else if (mod == 2) ip += 4;
    const u32 dreg = reg | ((rex & 4) ? 8u : 0u);
    if (op == 0xC6) {
        sval = *ip;
        ip += 1;
    } else if (op == 0xC7) {
        i32 imm;
        memcpy(&imm, ip, 4);
        ip += 4;
        sval = static_cast<u64>(static_cast<i64>(imm));
    } else if (g1 == 0x80) ip += 1; // grp1 imm8
    else if (g1 == 0x81) ip += (osz ? 2 : 4); // grp1 imm16/32
    else if (g1 == 0x83) ip += 1; // grp1 imm8 (sign-ext)
    else if ((g1 == 0xF6) && (reg == 0 || reg == 1)) ip += 1; // grp3 test imm8
    else if ((g1 == 0xF7) && (reg == 0 || reg == 1)) ip += (osz ? 2 : 4); // grp3 test imm16/32
    else if (is_write && !g1) {
        u64 v = get_reg(uc, dreg);
        sval = sz == 1 ? (v & 0xFF) : sz == 2 ? (v & 0xFFFF) : sz == 4                         ? (v & 0xFFFF'FFFFull) : v;
    }
    lreg = dreg;
    ilen = static_cast<u32>(ip - p0);
    return true;
}

static void complete_load(fault_context *uc, u32 lreg, u8 lkind, u64 val) {
    switch (lkind) {
        case 1: set_reg(uc, lreg, val & 0xFFFF'FFFFull); break;
        case 2: set_reg(uc, lreg, (get_reg(uc, lreg) & ~0xFFull) | (val & 0xFF)); break;
        case 3: set_reg(uc, lreg, (get_reg(uc, lreg) & ~0xFFFFull) | (val & 0xFFFF)); break;
        case 5: set_reg(uc, lreg, static_cast<u32>(static_cast<i32>(static_cast<i8>(val)))); break; // movsx8 -> r32 (zero-ext to 64)
        case 6: set_reg(uc, lreg, static_cast<u64>(static_cast<i64>(static_cast<i8>(val)))); break; // movsx8 -> r64
        case 7: set_reg(uc, lreg, static_cast<u32>(static_cast<i32>(static_cast<i16>(val)))); break; // movsx16 -> r32
        case 8: set_reg(uc, lreg, static_cast<u64>(static_cast<i64>(static_cast<i16>(val)))); break; // movsx16 -> r64
        default: set_reg(uc, lreg, val); break;
    }
}
