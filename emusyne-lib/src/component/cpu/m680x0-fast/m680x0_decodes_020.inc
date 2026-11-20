for (u32 d = 0; d < 8; d++) {
    op1 = mk_ea(AM_data_register_direct, d);
    bind_opcode("0100 1001 1100 0...", 4, FAM_EXTB_L, &disasm_EXTB_L, d, &op1, NULL, 0, OM_r);
}

// 68020+ CAS2: opcode is FIXED, no mode/reg bits; addressing is register-indirect via Rn1/Rn2
// fields packed into the 32-bit extension word.
bind_opcode("0000 1100 1111 1100", 2, FAM_CAS2, &disasm_CAS2, 0, NULL, NULL, 0, OM_none);
bind_opcode("0000 1110 1111 1100", 4, FAM_CAS2, &disasm_CAS2, 0, NULL, NULL, 0, OM_none);

// 68020+ LINK.L An,#imm32. Opcode 0100 1000 0000 1rrr (0x4808-0x480F): push (32-bit) then
// A7 += 32-bit displacement, same A7-is-both-source-and-SP quirk as word LINK on 68010+.
for (u32 a = 0; a < 8; a++) {
    op1 = mk_ea(AM_address_register_direct, a);
    bind_opcode("0100 1000 0000 1...", 4, FAM_LINKL, &disasm_LINKL, a, &op1, NULL, 0, OM_r);
}

// 68020+ CMPI accepts PC-relative compare operands.
for (u32 r = 2; r <= 3; r++) {
    op1 = mk_ea(7, r);
    bind_opcode("0000 1100 00.. ....", 1, FAM_CMPI, &disasm_CMPI, (7 << 3) | r, &op1, NULL, 0, OM_ea);
    bind_opcode("0000 1100 01.. ....", 2, FAM_CMPI, &disasm_CMPI, (7 << 3) | r, &op1, NULL, 0, OM_ea);
    bind_opcode("0000 1100 10.. ....", 4, FAM_CMPI, &disasm_CMPI, (7 << 3) | r, &op1, NULL, 0, OM_ea);
}

// 68020+ TST gains An-direct, word/long only, and PC-relative operands, all 3 sizes.
for (u32 a = 0; a < 8; a++) {
    op1 = mk_ea(AM_address_register_direct, a);
    bind_opcode("0100 1010 01.. ....", 2, FAM_TST, &disasm_TST, (1 << 3) | a, &op1, NULL, 0, OM_ea);
    bind_opcode("0100 1010 10.. ....", 4, FAM_TST, &disasm_TST, (1 << 3) | a, &op1, NULL, 0, OM_ea);
}
for (u32 r = 2; r <= 3; r++) {
    op1 = mk_ea(7, r);
    bind_opcode("0100 1010 00.. ....", 1, FAM_TST, &disasm_TST, (7 << 3) | r, &op1, NULL, 0, OM_ea);
    bind_opcode("0100 1010 01.. ....", 2, FAM_TST, &disasm_TST, (7 << 3) | r, &op1, NULL, 0, OM_ea);
    bind_opcode("0100 1010 10.. ....", 4, FAM_TST, &disasm_TST, (7 << 3) | r, &op1, NULL, 0, OM_ea);
}
{
    // 68020+ TST #imm: mode 7, reg 4
    op1 = mk_ea(7, 4);
    bind_opcode("0100 1010 00.. ....", 1, FAM_TST, &disasm_TST, (7 << 3) | 4, &op1, NULL, 0, OM_ea);
    bind_opcode("0100 1010 01.. ....", 2, FAM_TST, &disasm_TST, (7 << 3) | 4, &op1, NULL, 0, OM_ea);
    bind_opcode("0100 1010 10.. ....", 4, FAM_TST, &disasm_TST, (7 << 3) | 4, &op1, NULL, 0, OM_ea);
}

// 68020+ CHK.L: the long form at 0100 ddd1 00mmmrrr, with the same source EA restrictions.
for (u32 d = 0; d < 8; d++) {
    for (u32 m = 0; m < 8; m++) {
        for (u32 r = 0; r < 8; r++) {
            if ((m == 1) || ((m == 7) && (r >= 5))) continue;
            op1 = mk_ea(m, r);
            op2 = mk_ea(AM_data_register_direct, d);
            bind_opcode("0100 ...1 00.. ....", 4, FAM_CHK, &disasm_CHK, (d << 9) | (m << 3) | r, &op1, &op2, 0, OM_ea_r);
        }
    }
}

// CMP2/CHK2, opcode 0000 0ss0 11 mmmrrr (ss=00/01/10 byte/word/long). Extension word
// selects Dn/An and distinguishes CMP2 vs CHK2; EA is memory or PC-relative bounds pair.
{
    static const u32 chk2cmp2_sizes[3] = {1, 2, 4};
    static const char *chk2cmp2_size_bits[3] = {
        "0000 0000 11.. ....",
        "0000 0010 11.. ....",
        "0000 0100 11.. ....",
    };
    for (u32 szi = 0; szi < 3; szi++) {
        for (u32 m = 2; m < 8; m++) {
            for (u32 r = 0; r < 8; r++) {
                if (!(m == 2 || m == 5 || m == 6 || (m == 7 && r < 4))) continue;
                op1 = mk_ea(m, r);
                bind_opcode(chk2cmp2_size_bits[szi], chk2cmp2_sizes[szi], FAM_CHK2CMP2,
                            &disasm_CHK2CMP2, (m << 3) | r, &op1, NULL, 0, OM_ea);
            }
        }
    }
}

// MUL.L / DIV.L: every source addressing mode except An-direct, mode 1.
{
    for (u32 m = 0; m < 8; m++) {
        for (u32 r = 0; r < 8; r++) {
            if (m == 1) continue;
            if (m == 7 && r > 4) continue;
            op1 = mk_ea(m, r);
            const u32 op_or = (m << 3) | r;
            bind_opcode("0100 1100 00.. ....", 4, FAM_MUL_L, &disasm_MUL_L, op_or, &op1, NULL, 0, OM_ea);
            bind_opcode("0100 1100 01.. ....", 4, FAM_DIV_L, &disasm_DIV_L, op_or, &op1, NULL, 0, OM_ea);
        }
    }
}

// CAS.b/CAS.w/CAS.l, opcode 0000 1ss 011 mmmrrr: ss 01=byte, 10=word, 11=long, NOT the
// "same as MOVE" bit layout.
for (u32 m = 2; m <= 7; m++) {
    for (u32 r = 0; r < 8; r++) {
        if (m == 7 && r > 1) continue;
        op1 = mk_ea(m, r);
        const u32 op_or = (m << 3) | r;
        bind_opcode("0000 1010 11.. ....", 1, FAM_CAS, &disasm_CAS, op_or, &op1, NULL, 0, OM_ea);
        bind_opcode("0000 1100 11.. ....", 2, FAM_CAS, &disasm_CAS, op_or, &op1, NULL, 0, OM_ea);
        bind_opcode("0000 1110 11.. ....", 4, FAM_CAS, &disasm_CAS, op_or, &op1, NULL, 0, OM_ea);
    }
}

// TRAPcc: operand otherwise unused by the CPU, just data for the trap handler to inspect.
// TRAPT/TRAPF are just cc=0/1 in the same opcode shape.
for (u32 cc = 0; cc < 16; cc++) {
    op1 = mk_ea(AM_immediate, cc);
    bind_opcode("0101 .... 1111 1010", 0, FAM_TRAPCC, &disasm_TRAPCC, cc << 8, &op1, NULL, 0, OM_qimm);
    bind_opcode("0101 .... 1111 1011", 2, FAM_TRAPCC, &disasm_TRAPCC, cc << 8, &op1, NULL, 1, OM_qimm);
    bind_opcode("0101 .... 1111 1100", 4, FAM_TRAPCC, &disasm_TRAPCC, cc << 8, &op1, NULL, 2, OM_qimm);
}

// Bitfield ops, opcode = 1110 1yyy 11 mmmrrr: yyy 0=BFTST, 1=BFEXTU, 2=BFCHG, 3=BFEXTS,
// 4=BFCLR, 5=BFFFO, 6=BFSET, 7=BFINS.
for (u32 d = 0; d < 8; d++) {
    op1 = mk_ea(AM_data_register_direct, d);
    bind_opcode("1110 1000 1100 0...", 4, FAM_BITFIELD, &disasm_BITFIELD, d, &op1, NULL, 0, OM_r);
    bind_opcode("1110 1001 1100 0...", 4, FAM_BITFIELD, &disasm_BITFIELD, d, &op1, NULL, 1, OM_r);
    bind_opcode("1110 1010 1100 0...", 4, FAM_BITFIELD, &disasm_BITFIELD, d, &op1, NULL, 2, OM_r);
    bind_opcode("1110 1011 1100 0...", 4, FAM_BITFIELD, &disasm_BITFIELD, d, &op1, NULL, 3, OM_r);
    bind_opcode("1110 1100 1100 0...", 4, FAM_BITFIELD, &disasm_BITFIELD, d, &op1, NULL, 4, OM_r);
    bind_opcode("1110 1101 1100 0...", 4, FAM_BITFIELD, &disasm_BITFIELD, d, &op1, NULL, 5, OM_r);
    bind_opcode("1110 1110 1100 0...", 4, FAM_BITFIELD, &disasm_BITFIELD, d, &op1, NULL, 6, OM_r);
    bind_opcode("1110 1111 1100 0...", 4, FAM_BITFIELD, &disasm_BITFIELD, d, &op1, NULL, 7, OM_r);
}

// Bitfield ops, memory EA: BFTST/BFEXTU/BFEXTS/BFFFO, read-only, allow PC-relative;
// BFCHG/BFCLR/BFSET/BFINS, read-modify-write, are restricted to the "alterable" set.
{
    static const u32 bitfield_variant_bits[8] = {
        0b1000, 0b1001, 0b1010, 0b1011, 0b1100, 0b1101, 0b1110, 0b1111,
    };
    for (u32 variant = 0; variant < 8; variant++) {
        const bool read_only = (variant == 0 || variant == 1 || variant == 3 || variant == 5);
        char opbits[20] = "1110 yyyy 11.. ....";
        for (u32 bi = 0; bi < 4; bi++)
            opbits[5 + bi] = ((bitfield_variant_bits[variant] >> (3 - bi)) & 1) ? '1' : '0';
        for (u32 m = 2; m < 8; m++) {
            for (u32 r = 0; r < 8; r++) {
                if (m == 3 || m == 4) continue; // no (An)+/-(An) for bitfields
                if (m == 7 && r > (read_only ? 3u : 1u)) continue; // r<=1: abs.w/abs.l; r 2/3: PC-rel (read-only only)
                op1 = mk_ea(m, r);
                bind_opcode(opbits, 4, FAM_BITFIELD, &disasm_BITFIELD, (m << 3) | r, &op1, NULL, variant, OM_ea);
            }
        }
    }
}

// PACK/UNPK, opcode 1000 yyy1 fx00 0xxx (yyy=Dy/Ay dest, xxx=Dx/Ax source, f=0 PACK/1 UNPK,
// x=0 Dn,Dn / x=1 -(An),-(An)); trailing 16-bit adjustment word consumed at runtime (not a
// decode-time ea). ea[0]=source, ea[1]=dest (matches FAM_ABCD's convention). Corpus-verified
// (quadra memory): 68020+ only -- m68000/m68010 corpora have zero PACK/UNPK tests, m68020/
// m68040 have full 256-opcode coverage. No condition codes affected. sz encodes the
// DESTINATION write width for the register form's generic set_dr() tail (PACK writes a
// byte into Dy, UNPK writes a word) -- unused by the memory form's fully custom uops.
for (u32 x = 0; x < 8; x++) {
    for (u32 y = 0; y < 8; y++) {
        op1 = mk_ea(AM_data_register_direct, x);
        op2 = mk_ea(AM_data_register_direct, y);
        bind_opcode("1000 ...1 0100 0...", 1, FAM_PACK, &disasm_PACK, (y << 9) | x, &op1, &op2, 0, OM_r_r);
        bind_opcode("1000 ...1 1000 0...", 2, FAM_UNPK, &disasm_UNPK, (y << 9) | x, &op1, &op2, 0, OM_r_r);

        op1 = mk_ea(AM_address_register_indirect_with_predecrement, x);
        op2 = mk_ea(AM_address_register_indirect_with_predecrement, y);
        bind_opcode("1000 ...1 0100 1...", 1, FAM_PACK, &disasm_PACK, (y << 9) | x, &op1, &op2, 0, OM_ea_ea);
        bind_opcode("1000 ...1 1000 1...", 2, FAM_UNPK, &disasm_UNPK, (y << 9) | x, &op1, &op2, 0, OM_ea_ea);
    }
}

// RTM/CALLM, opcode 0000 0110 11......: both 68020-ONLY; 68040 traps these as illegal.
if constexpr (cpukind == M68K_M68020) {
    for (u32 da = 0; da < 2; da++) {
        for (u32 r = 0; r < 8; r++) {
            op1 = mk_ea(da ? AM_address_register_direct : AM_data_register_direct, r);
            bind_opcode("0000 0110 1100 ....", 4, FAM_RTM, &disasm_RTM, (da << 3) | r, &op1, NULL, 0, OM_r);
        }
    }

    static const M68x::address_modes callm_modes[] = {
        M68x::AM_address_register_indirect,
        M68x::AM_address_register_indirect_with_displacement,
        M68x::AM_address_register_indirect_with_index,
        M68x::AM_absolute_short_data,
        M68x::AM_absolute_long_data,
        M68x::AM_program_counter_with_displacement,
        M68x::AM_program_counter_with_index,
    };
    for (auto k0 : callm_modes) {
        for (u32 r = 0; r < 8; r++) {
            if ((k0 == M68x::AM_absolute_short_data || k0 == M68x::AM_absolute_long_data
                 || k0 == M68x::AM_program_counter_with_displacement
                 || k0 == M68x::AM_program_counter_with_index) && r != 0) continue;
            op1 = mk_ea(k0, r);
            const u32 mmm = (k0 == M68x::AM_address_register_indirect)         ? 2
                          : (k0 == M68x::AM_address_register_indirect_with_displacement) ? 5
                          : (k0 == M68x::AM_address_register_indirect_with_index)        ? 6 : 7;
            const u32 rrr = (k0 == M68x::AM_absolute_short_data) ? 0 : (k0 == M68x::AM_absolute_long_data) ? 1
                          : (k0 == M68x::AM_program_counter_with_displacement)                                       ? 2
                          : (k0 == M68x::AM_program_counter_with_index)                                              ? 3 : r;
            bind_opcode("0000 0110 11.. ....", 4, FAM_CALLM, &disasm_CALLM, (mmm << 3) | rrr, &op1, NULL, 0, OM_ea);
        }
    }
}

// 68040 FPU, fpgen_rm_reg class only (see m680x0_uop.h's UOP_FPGEN_EXT note + m680x0_fpu.cpp).
// Opcode 1111 0010 00 mmmrrr (0xF200-0xF23F) -- matches Musashi's m68040_fpu_op0 case
// ((REG_IR>>6)&3)==0, further dispatched by the extension word (fetched at runtime, not
// decode time) into fpgen_rm_reg (general ALU incl. FMOVECR) vs fmove_reg_mem/fmove_fpcr/
// fmovem (NOT implemented -- v1 scope is fpgen_rm_reg only, by far the largest SST failure
// bucket; see the handoff doc). ea[0] is the SAME "mmmrrr" field real hardware uses for the
// EA -- but whether it's actually consulted (memory source) or ignored entirely (register
// source, R/M=0 in the ext word) is a RUNTIME decision (UOP_FPGEN_DISPATCH), not a decode-
// time one, since one opcode value serves both roles depending on the ext word. AM_
// address_register_direct (mode 1) is excluded: Musashi's READ_EA_* has no case for it
// (falls to fatalerror -- real 68040 traps it as illegal too), so no corpus data exists for
// it either. mode7/reg 5-7 similarly excluded (undefined encodings, Musashi fatalerrors).
if constexpr (cpukind == M68K_M68040) {
    static const u32 fpgen_modes[] = {
        M68x::AM_data_register_direct,
        M68x::AM_address_register_direct,
        M68x::AM_address_register_indirect,
        M68x::AM_address_register_indirect_with_postincrement,
        M68x::AM_address_register_indirect_with_predecrement,
        M68x::AM_address_register_indirect_with_displacement,
        M68x::AM_address_register_indirect_with_index,
        7,
    };
    for (u32 m : fpgen_modes) {
        const u32 rmax = (m == 7) ? 5 : 8;
        for (u32 r = 0; r < rmax; r++) {
            op1 = mk_ea(m, r);
            bind_opcode("1111 0010 00.. ....", 4, FAM_FPGEN, &disasm_FPGEN, (m << 3) | r, &op1, NULL, 0, OM_ea);
        }
    }
}

if constexpr (cpukind == M68K_M68040) {
    // MOVE16 (f600-f627): form 0=(Ay)+,(xxx).L  1=(xxx).L,(Ay)+  2=(Ay),(xxx).L
    // 3=(xxx).L,(Ay)  4=(Ax)+,(Ay)+, Ay in the ext word's top nibble.
    for (u32 form = 0; form < 5; form++) {
        for (u32 r = 0; r < 8; r++) {
            op1 = mk_ea(M68x::AM_address_register_indirect, r);
            bind_opcode("1111 0110 0000 0...", 4, FAM_MOVE16, &disasm_MOVE16, (form << 3) | r, &op1, NULL, form, OM_ea);
        }
    }
    // CINV/CPUSH (f4xx): bits 7-6 = cache, bit 5 = CINV(0)/CPUSH(1), bits 4-3 = scope:
    // 01 line / 10 page / 11 all, 00 is reserved; bits 2-0 = An. Supervisor-only.
    for (u32 cc = 0; cc < 4; cc++) {
        for (u32 op53 = 1; op53 < 8; op53++) {
            if ((op53 & 3) == 0) continue; // scope 00
            for (u32 r = 0; r < 8; r++)
                bind_opcode("1111 0100 0000 0000", 4, FAM_CACHE040, &disasm_CACHE040,
                            (cc << 6) | (op53 << 3) | r, NULL, NULL, 0, OM_none);
        }
    }

    for (u32 r = 0; r < 8; r++) {
        bind_opcode("1111 0011 0001 1...", 4, FAM_FLINE, &disasm_FSAVE, r, NULL, NULL, 0, OM_none); // (An)+
        bind_opcode("1111 0011 0010 0...", 4, FAM_FLINE, &disasm_FSAVE, r, NULL, NULL, 0, OM_none); // -(An)
        bind_opcode("1111 0011 0101 0...", 4, FAM_FLINE, &disasm_FRESTORE, r, NULL, NULL, 0, OM_none); // (An)
        bind_opcode("1111 0011 0101 1...", 4, FAM_FLINE, &disasm_FRESTORE, r, NULL, NULL, 0, OM_none); // (An)+
        bind_opcode("1111 0101 0100 1...", 4, FAM_FLINE, &disasm_PTEST040, r, NULL, NULL, 0, OM_none); // ptestw
        bind_opcode("1111 0101 0110 1...", 4, FAM_FLINE, &disasm_PTEST040, r, NULL, NULL, 0, OM_none); // ptestr
    }
    for (u32 op = 0; op < 0x20; op++) // pflushn/pflush (An), pflushan, pflusha
        bind_opcode("1111 0101 000. ....", 4, FAM_FLINE, &disasm_PFLUSH040, op, NULL, NULL, 0, OM_none);

    // FPU conditionals (F240-F2FF): the 040 executes these in silicon.

    // FBcc.W (bits 7-6 = 10) / FBcc.L (11): predicate = opcode's low 6 bits, but only
    // 0x00-0x1F are defined; bit 5 is reserved.
    for (u32 c = 0; c < 32; c++) {
        op1 = mk_ea(M68x::AM_immediate, c);
        op2 = mk_ea(M68x::AM_immediate, 0x00);
        bind_opcode("1111 0010 10.. ....", 4, FAM_FBCC, &disasm_FBCC, c, &op1, &op2, 0, OM_qimm_qimm);
        op2 = mk_ea(M68x::AM_immediate, 0xFF);
        bind_opcode("1111 0010 11.. ....", 4, FAM_FBCC, &disasm_FBCC, c, &op1, &op2, 0, OM_qimm_qimm);
    }

    // FScc <ea>: byte set on the FPSR predicate, ext word; WRITE-ONLY, like CLR on 010+.
    // Dn + the data-alterable memory modes real silicon takes; mode 1 is FDBcc's encoding
    // and 7/2-4 FTRAPcc's.
    for (u32 m = 0; m < 8; m++) {
        for (u32 r = 0; r < 8; r++) {
            if (m == 1) continue;
            if (m == 7 && r >= 2) continue;
            op1 = mk_ea(m, r);
            op2 = mk_ea(m, r);
            bind_opcode("1111 0010 01.. ....", 1, FAM_FSCC, &disasm_FSCC, (m << 3) | r, &op1, &op2, 0, OM_ea);
        }
    }

    // FDBcc Dn,disp (F248-F24F): ext word = predicate, second ext word = displacement.
    for (u32 r = 0; r < 8; r++) {
        op1 = mk_ea(M68x::AM_immediate, 0);
        op2 = mk_ea(M68x::AM_data_register_direct, r);
        bind_opcode("1111 0010 0100 1...", 2, FAM_FDBCC, &disasm_FDBCC, r, &op1, &op2, 0, OM_qimm_r);
    }

    // FTRAPcc (F27A/F27B/F27C): ext word = predicate, then word/long/no operand.
    op1 = mk_ea(M68x::AM_immediate, 0);
    bind_opcode("1111 0010 0111 1010", 2, FAM_FTRAPCC, &disasm_FTRAPCC, 0, &op1, NULL, 0, OM_qimm);
    bind_opcode("1111 0010 0111 1011", 4, FAM_FTRAPCC, &disasm_FTRAPCC, 0, &op1, NULL, 1, OM_qimm);
    bind_opcode("1111 0010 0111 1100", 0, FAM_FTRAPCC, &disasm_FTRAPCC, 0, &op1, NULL, 2, OM_qimm);
}
