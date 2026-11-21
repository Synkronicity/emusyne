static bool decode_access(fault_context *context, bool &is_write, u8 &sz, u64 &store_value, u32 &insn_length, u32 &load_reg, u8 &load_kind) {
    const u8 *insn_start = reinterpret_cast<const u8 *>(get_pc(context)), *ip = insn_start;
    bool operand_size_override = false;
    u8 rex = 0;
    for (;;) {
        if (*ip == 0x66) {
            operand_size_override = true;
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
    bool two_byte = false;
    if (op == 0x0F) {
        two_byte = true;
        op2 = *ip++;
    }
    const bool rex_w = (rex & 8) != 0;
    load_kind = 0;
    u8 group_op = 0;
    if (!two_byte && op < 0x40 && (op & 7) < 4) {
        // ADD/OR/ADC/SBB/AND/SUB/XOR/CMP between r/m and a register: memory destination (00-01, 08-09, ...)
        // writes except CMP, register destination (02-03, ...) only reads
        sz = (op & 1) ? (rex_w ? 8 : (operand_size_override ? 2 : 4)) : 1;
        is_write = !(op & 2) && (op >> 3) != 7;
        load_kind = 100;
    } else if (!two_byte) {
        switch (op) {
            case 0x8A: is_write = false; sz = 1; load_kind = 2; break;
            case 0x8B: is_write = false; sz = rex_w ? 8 : (operand_size_override ? 2 : 4); load_kind = rex_w ? 0 : (operand_size_override ? 3 : 1); break;
            case 0x88: is_write = true; sz = 1; break;
            case 0x89: is_write = true; sz = rex_w ? 8 : (operand_size_override ? 2 : 4); break;
            case 0xC6: is_write = true; sz = 1; break;
            case 0xC7: is_write = true; sz = rex_w ? 8 : (operand_size_override ? 2 : 4); break;
            case 0x80: group_op = 0x80; sz = 1; break; // grp1 r/m8, imm8
            case 0x81: group_op = 0x81; sz = rex_w ? 8 : (operand_size_override ? 2 : 4); break; // grp1 r/m, imm16/32
            case 0x83: group_op = 0x83; sz = rex_w ? 8 : (operand_size_override ? 2 : 4); break; // grp1 r/m, imm8 (sign-ext)
            case 0x84: is_write = false; sz = 1; load_kind = 100; break; // test r/m8, r8   (flags only)
            case 0x85: is_write = false; sz = rex_w ? 8 : (operand_size_override ? 2 : 4); load_kind = 100; break; // test r/m, r
            case 0xF6: group_op = 0xF6; sz = 1; break; // grp3 r/m8  (/0,/1 test imm)
            case 0xF7: group_op = 0xF7; sz = rex_w ? 8 : (operand_size_override ? 2 : 4); break; // grp3 r/m   (/0,/1 test imm)
            default: return false;
        }
    } else {
        switch (op2) {
            case 0xB6: is_write = false; sz = 1; load_kind = 4; break; // movzx r, r/m8
            case 0xB7: is_write = false; sz = 2; load_kind = 4; break; // movzx r, r/m16
            case 0xBE: is_write = false; sz = 1; load_kind = rex_w ? 6 : 5; break; // movsx r, r/m8
            case 0xBF: is_write = false; sz = 2; load_kind = rex_w ? 8 : 7; break; // movsx r, r/m16
            case 0xAF: is_write = false; sz = rex_w ? 8 : (operand_size_override ? 2 : 4); load_kind = 100; break; // imul r, r/m
            default: return false;
        }
    }
    u8 modrm = *ip++;
    const u8 mod = modrm >> 6, reg = (modrm >> 3) & 7, rm = modrm & 7;
    if (mod == 3) return false;
    if ((op == 0x8A || op == 0x88) && !rex && reg >= 4) return false;
    if (group_op) {
        // modrm.reg is the sub-op. grp1: /7 CMP is read, /0../6 (ADD/OR/ADC/SBB/AND/SUB/XOR) are RMW.
        // grp3: /2 NOT and /3 NEG are RMW, /0../1 TEST and /4../7 MUL/DIV are reads.
        is_write = (group_op == 0xF6 || group_op == 0xF7) ? (reg == 2 || reg == 3) : (reg != 7);
        load_kind = 100;
    }
    if (rm == 4) {
        u8 sib = *ip++;
        if (mod == 0 && (sib & 7) == 5) ip += 4;
    } else if (mod == 0 && rm == 5) ip += 4;
    if (mod == 1) ip += 1;
    else if (mod == 2) ip += 4;
    const u32 reg_operand = reg | ((rex & 4) ? 8u : 0u);
    if (op == 0xC6) {
        store_value = *ip;
        ip += 1;
    } else if (op == 0xC7) {
        i32 imm;
        memcpy(&imm, ip, 4);
        ip += 4;
        store_value = static_cast<u64>(static_cast<i64>(imm));
    } else if (group_op == 0x80) ip += 1; // grp1 imm8
    else if (group_op == 0x81) ip += (operand_size_override ? 2 : 4); // grp1 imm16/32
    else if (group_op == 0x83) ip += 1; // grp1 imm8 (sign-ext)
    else if ((group_op == 0xF6) && (reg == 0 || reg == 1)) ip += 1; // grp3 test imm8
    else if ((group_op == 0xF7) && (reg == 0 || reg == 1)) ip += (operand_size_override ? 2 : 4); // grp3 test imm16/32
    else if (is_write && !group_op) {
        u64 value = get_reg(context, reg_operand);
        store_value = sz == 1 ? (value & 0xFF) : sz == 2 ? (value & 0xFFFF) : sz == 4                                    ? (value & 0xFFFF'FFFFull) : value;
    }
    load_reg = reg_operand;
    insn_length = static_cast<u32>(ip - insn_start);
    return true;
}

static void complete_load(fault_context *context, u32 load_reg, u8 load_kind, u64 val) {
    switch (load_kind) {
        case 1: set_reg(context, load_reg, val & 0xFFFF'FFFFull); break;
        case 2: set_reg(context, load_reg, (get_reg(context, load_reg) & ~0xFFull) | (val & 0xFF)); break;
        case 3: set_reg(context, load_reg, (get_reg(context, load_reg) & ~0xFFFFull) | (val & 0xFFFF)); break;
        case 5: set_reg(context, load_reg, static_cast<u32>(static_cast<i32>(static_cast<i8>(val)))); break; // movsx8 -> r32 (zero-ext to 64)
        case 6: set_reg(context, load_reg, static_cast<u64>(static_cast<i64>(static_cast<i8>(val)))); break; // movsx8 -> r64
        case 7: set_reg(context, load_reg, static_cast<u32>(static_cast<i32>(static_cast<i16>(val)))); break; // movsx16 -> r32
        case 8: set_reg(context, load_reg, static_cast<u64>(static_cast<i64>(static_cast<i16>(val)))); break; // movsx16 -> r64
        default: set_reg(context, load_reg, val); break;
    }
}
