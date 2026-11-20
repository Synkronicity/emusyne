SH4ins(FMOV) {
    if (cpu->regs.FPSCR.SZ == 0) {
        fpFRUn = fpFRUm;
    } else BADOPCODE;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_LOAD) {
    if (cpu->regs.FPSCR.SZ == 0) {
        fpFRUn = READ32(RM);
    } else BADOPCODE;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_STORE) {
    if (cpu->regs.FPSCR.SZ == 0) {
        WRITE32(RN, fpFRUm);
    } else BADOPCODE;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_RESTORE) {
    if (cpu->regs.FPSCR.SZ == 0) {
        fpFRUn = READ32(RM);
        RM += 4;
    } else {
        printf("\nWAIT WHAT2? %d %d", cpu->regs.FPSCR.SZ, cpu->regs.FPSCR.PR);
    }
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_SAVE) {
    if (cpu->regs.FPSCR.SZ == 0) {
        PUSH32(RN, fpFRUm);
    } else {
        printf("\nWAIT WAHT? %d %d", cpu->regs.FPSCR.SZ, cpu->regs.FPSCR.PR);
        BADOPCODE;
    }
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_INDEX_LOAD) {
    if (cpu->regs.FPSCR.SZ == 0) {
        fpFRUn = READ32(R(0) + RM);
    } else BADOPCODE;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_INDEX_STORE) {
    if (cpu->regs.FPSCR.SZ == 0) {
        WRITE32(R(0) + RN, fpFRUm);
    } else BADOPCODE;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_DR) {
    fpDR(ins->Rn) = fpDR(ins->Rm);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_DRXD) {
    fpXDU(ins->Rn) = fpDRU(ins->Rm);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_XDDR) {
    fpDRU(ins->Rn) = fpXDU(ins->Rm);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_XDXD) {
    fpXD(ins->Rn) = fpXD(ins->Rm);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_LOAD_DR) {
    FP64LOAD(RM, fpDRU(ins->Rn));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_LOAD_XD) {
    FP64LOAD(RM, fpXDU(ins->Rn));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_STORE_DR) {
    FP64SAVE(RN, fpDRU(ins->Rm));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_STORE_XD) {
    FP64SAVE(RN, fpXDU(ins->Rm));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_RESTORE_DR) {
    FP64LOAD(RM, fpDRU(ins->Rn));
    RM += 8;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_RESTORE_XD) {
    FP64LOAD(RM, fpXDU(ins->Rn));
    RM += 8;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_SAVE_DR) {
    PUSH64(RN, fpDRU(ins->Rm));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_SAVE_XD) {
    PUSH64(RN, fpXDU(ins->Rm));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_INDEX_LOAD_DR) {
    FP64LOAD(R(0) + RM, fpDRU(ins->Rn));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_INDEX_LOAD_XD) {
    FP64LOAD(R(0) + RM, fpXDU(ins->Rn));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_INDEX_STORE_DR) {
    FP64SAVE(R(0) + RN, fpDRU(ins->Rm));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMOV_INDEX_STORE_XD) {
    FP64SAVE(R(0) + RN, fpXDU(ins->Rm));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FLDI0) {
    fpFRn = 0.0f;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FLDI1) {
    fpFRUn = 0x3F800000;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FLDS) {
    cpu->regs.FPUL.u = cpu->regs.fb[0].U32[ins->Rm ^ 1];
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FSTS) {
    fpFRn = cpu->regs.FPUL.f;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FABS) {
    fpFRUn &= 0x7FFFFFFF;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FNEG) {
    fpFRUn ^= 0x80000000;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FADD) {
    fpFRn += fpFRm;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FSUB) {
    // TODO: more precision
    fpFRn -= fpFRm;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMUL) {
    fpFRn *= fpFRm;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMAC) {
    #pragma clang fp contract(off)
    fpFRn = static_cast<f32>(static_cast<f64>(fpFRn) + static_cast<f64>(fpFR(0)) * static_cast<f64>(fpFRm));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FDIV) {
    fpFRn /= fpFRm;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FSQRT) {
#if DC_DIAG
    cpu->dbg_fsqrt_count++;
#endif
    fpFRn = sh4_sqrtf(fpFRn);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FCMP_EQ) {
    cpu->regs.SR.T = !!(fpFRm == fpFRn);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FCMP_GT) {
    //TODO: better accuracy
    cpu->regs.SR.T = fpFRn > fpFRm;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FLOAT_single) {
    if (cpu->regs.FPSCR.PR == 0) {
        fpFRn = static_cast<f32>(static_cast<i32>(cpu->regs.FPUL.u));
    } else {
        BADOPCODE;
    }
    PCinc;
    DISPATCH_NEXT;
}


SH4ins(FTRC_single) {
    if (__builtin_expect(fpFRm != fpFRm, 0)) {
        // SH4: FTRC of NaN = 0x80000000, regardless of NaN sign.
        cpu->regs.FPUL.u = 0x80000000;
    } else {
        cpu->regs.FPUL.u = static_cast<u32>(static_cast<i32>((fpFRm < 2147483520.0f ? fpFRm : 2147483520.0f)));
        if (cpu->regs.FPUL.u == 0x80000000)
        {
            i32 bits = std::bit_cast<i32>(fpFRm);
            if (bits > 0)
                cpu->regs.FPUL.u--;
        }
    }
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FIPR) {
    #pragma clang fp contract(off)
    if (cpu->regs.FPSCR.PR == 0)
    {
        //clear_cause ();
        i64 n = (ins->Rn & 3) << 2;
        i64 m = (ins->Rm & 3) << 2;
        assert(ins->Rn < 4);
        assert(ins->Rm < 4);
        f32 idp = static_cast<f32>(static_cast<f64>(fpFR(n + 0)) * static_cast<f64>(fpFR(m + 0)));
        idp = static_cast<f32>(idp + static_cast<f64>(fpFR(n + 1)) * static_cast<f64>(fpFR(m + 1)));
        idp = static_cast<f32>(idp + static_cast<f64>(fpFR(n + 2)) * static_cast<f64>(fpFR(m + 2)));
        idp = static_cast<f32>(idp + static_cast<f64>(fpFR(n + 3)) * static_cast<f64>(fpFR(m + 3)));

        fpFR(n + 3) = idp;
    }
    // PR=1: FIPR has no double-precision form. Real SH7091 leaves both the FR and XF banks
    // untouched, a silent NOP, not an exception.
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FTRV) {
    #pragma clang fp contract(off)
    assert(ins->Rn < 4);
    u32 n = ins->Rn << 2;

    if (cpu->regs.FPSCR.PR == 0)
    {

        f32 v1 = fpXF(0) * fpFR(n + 0) +
             fpXF(4) * fpFR(n + 1) +
             fpXF(8) * fpFR(n + 2) +
             fpXF(12) * fpFR(n + 3);

        f32 v2 = fpXF(1) * fpFR(n + 0) +
             fpXF(5) * fpFR(n + 1) +
             fpXF(9) * fpFR(n + 2) +
             fpXF(13) * fpFR(n + 3);

        f32 v3 = fpXF(2) * fpFR(n + 0) +
             fpXF(6) * fpFR(n + 1) +
             fpXF(10) * fpFR(n + 2) +
             fpXF(14) * fpFR(n + 3);

        f32 v4 = fpXF(3) * fpFR(n + 0) +
             fpXF(7) * fpFR(n + 1) +
             fpXF(11) * fpFR(n + 2) +
             fpXF(15) * fpFR(n + 3);

        /*CHECK_FPU_32(v1);
        CHECK_FPU_32(v2);
        CHECK_FPU_32(v3);
        CHECK_FPU_32(v4);*/

        fpFR(n + 0) = v1;
        fpFR(n + 1) = v2;
        fpFR(n + 2) = v3;
        fpFR(n + 3) = v4;
    }
    // PR=1: FTRV has no double-precision form. Real SH7091 leaves both the FR and XF banks
    // untouched, a silent NOP, not an exception.
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FABSDR) {
    fpDRU(ins->Rn) &= 0x7FFFFFFFFFFFFFFF;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FNEGDR) {
    fpDRU(ins->Rn) ^= 0x8000000000000000;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FADDDR) {
    fpDR(ins->Rn) += fpDR(ins->Rm);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FSUBDR) {
    fpDR(ins->Rn) -= fpDR(ins->Rm);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FMULDR) {
    fpDR(ins->Rn) *= fpDR(ins->Rm);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FDIVDR) {
    fpDR(ins->Rn) /= fpDR(ins->Rm);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FSQRTDR) {
#if DC_DIAG
    cpu->dbg_fsqrtdr_count++;
#endif
    fpDR(ins->Rn) = sh4_sqrt(fpDR(ins->Rn));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FCMP_EQDR) {
    cpu->regs.SR.T = fpDRU(ins->Rn) == fpDRU(ins->Rm);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FCMP_GTDR) {
    cpu->regs.SR.T = fpDR(ins->Rn) > fpDR(ins->Rm);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FLOAT_double) {
    fpDR(ins->Rn) = static_cast<f64>(static_cast<i32>(cpu->regs.FPUL.u));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FTRC_double) {
    f64 d = fpDR(ins->Rm);
    if (__builtin_expect(d != d, 0)) cpu->regs.FPUL.u = 0x80000000;
    else if (d >= 2147483647.0) cpu->regs.FPUL.u = 0x7FFFFFFF;
    else if (d <= -2147483648.0) cpu->regs.FPUL.u = 0x80000000;
    else cpu->regs.FPUL.u = static_cast<u32>(static_cast<i32>(d));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FCNVDS) {
    if (cpu->regs.FPSCR.PR == 1) // PR=0 is undefined; hardware-observed no-op
        cpu->regs.FPUL.f = static_cast<f32>(fpDR(ins->Rm));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FCNVSD) {
    if (cpu->regs.FPSCR.PR == 1)
        fpDR(ins->Rn) = static_cast<f64>(cpu->regs.FPUL.f);
    else
        printf("\nInvalid FCNVSD when PR=0");
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSFPSCR) {
#if DC_DIAG || DC_PRPIN_STATS
    cpu->dbg_ldsfpscr_count++;
#endif
    cpu->regs.FPSCR_set(RM); //  & 0x003FFFFF);
    cpu->update_decode_slice();
    rPC = CUR_PC + 2;
}

SH4ins(STSFPSCR) {
    RN = cpu->regs.FPSCR_get();
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMFPSCR) {
#if DC_DIAG || DC_PRPIN_STATS
    cpu->dbg_ldsfpscr_count++;
#endif
    cpu->regs.FPSCR_set(READ32(RM));
    RM += 4;
    cpu->update_decode_slice();
    rPC = CUR_PC + 2;
}

SH4ins(STSMFPSCR) {
    RN -= 4;
    WRITE32(RN, cpu->regs.FPSCR_get());
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSFPUL) {
    cpu->regs.FPUL.u = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSFPUL) {
    RN = cpu->regs.FPUL.u;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMFPUL) {
    cpu->regs.FPUL.u = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSMFPUL) {
    RN -= 4;
    WRITE32(RN, cpu->regs.FPUL.u);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FRCHG) {
#if DC_DIAG
    cpu->dbg_frchg_count++;
#endif
    if (cpu->regs.FPSCR.PR == 0) {
        cpu->regs.FPSCR.FR ^= 1;
        cpu->regs.FPSCR_bankswitch();
    } else {
        assert(1 == 0);
    }
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FSCHG) {
#if DC_DIAG || DC_PRPIN_STATS
    cpu->dbg_fschg_count++;
#endif
    if (cpu->regs.FPSCR.PR == 0) {
        cpu->regs.FPSCR.SZ ^= 1;
        cpu->update_decode_slice();
    }
    else assert(1 == 0);

    rPC = CUR_PC + 2;
}

SH4ins(FSRRA) {
    // PR=1: FSRRA has no double-precision form. Real SH7091 leaves the FR bank untouched, a silent
    // NOP, not an exception.
    if (cpu->regs.FPSCR.PR == 0)
         fpFRn = static_cast<f32>(1 / sh4_sqrtf(fpFRn));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(FSCA) {
    // thanks to dRk|Raziel for this! using tables dumped from real DC
    if (cpu->regs.FPSCR.PR == 0)
    {
        u32 n = ins->Rn << 1;
        u32 pi_index = static_cast<u16>(cpu->regs.FPUL.u);

        fpFR(n | 0) = sin_table[pi_index];
        fpFR(n | 1) = sin_table[0x4000 + pi_index];
    }
    // PR=1: FSCA has no double-precision form. Real SH7091 leaves the FR bank untouched, a silent
    // NOP, not an exception.
    PCinc;
    DISPATCH_NEXT;
}
