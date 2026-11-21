SH4ins(CLRMAC) {
    cpu->regs.MACH = cpu->regs.MACL = 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CLRS) {
    cpu->regs.SR.S = 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(CLRT) {
    cpu->regs.SR.T = 0;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCSR) {
#if DC_DIAG
    cpu->dbg_ldcsr_count++;
#endif
    cpu->sr_write(RM & 0x700083F3);
    PCinc;
    cpu->irq_recheck();
    DISPATCH_NEXT;
}

SH4ins(LDCMSR) {
#if DC_DIAG
    cpu->dbg_ldcsr_count++;
#endif
    u32 r = READ32(RM) & 0x700083F3;
    RM += 4;
    cpu->sr_write(r);
   PCinc;
    cpu->irq_recheck();
    DISPATCH_NEXT;
}

SH4ins(LDCGBR) {
    cpu->regs.GBR = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMGBR) {
    cpu->regs.GBR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCVBR) {
    cpu->regs.VBR = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMVBR) {
    cpu->regs.VBR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCSSR) {
    cpu->regs.SSR = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMSSR) {
    cpu->regs.SSR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCSPC) {
    cpu->regs.SPC = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMSPC) {
    cpu->regs.SPC = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCDBR) {
    cpu->regs.DBR = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMDBR) {
    cpu->regs.DBR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCRn_BANK) {
    cpu->regs.R_[ins->Rn] = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDCMRn_BANK) {
    cpu->regs.R_[ins->Rn] = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMACH) {
    rMACH = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMMACH) {
    rMACH = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

// 0x4X36 = lds.l @Rm+,SGR: an undocumented but real SH4 instruction, lds register selector 3.
// SGR is normally written only by exceptions, but selector 3 lets lds.l load it: reads a
// longword through Rm, writes it to SGR, and post-increments Rm by 4.
SH4ins(LDSMSGR) {
    cpu->regs.SGR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMACL) {
    rMACL = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMMACL) {
    cpu->regs.MACL = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSPR) {
    cpu->regs.PR = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDSMPR) {
    cpu->regs.PR = READ32(RM);
    RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(LDTLB) {
#if DC_DIAG
    cpu->dbg_ldtlb_count++;
#endif
    cpu->utlb_load_ldtlb();
    cpu->update_sq_remap(cpu->regs.PTEH.vpn, cpu->regs.PTEL.ppn);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVCAL) {
    WRITE32(RN, R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(NOP) {
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(OCBI) {
    // We don't emulate operand cache except on-chip RAM mode. Writes will have already just happened as they were done
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(OCBP) {
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(OCBWB) {
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(PREF) {
    u32 addr = RN;
    if ((addr & 0xEC000000) == 0xE0000000) {
        u32 sq = (addr >> 5) & 1;
        bool mp = cpu->mmio_probe;
        cpu->mmio_probe = false;
#if DC_DIAG
#if DC_DIAG
        cpu->dbg_sq_flushes++;
#endif
#endif
        if (cpu->regs.MMUCR.at) {
            // MMU on: the SQ external address is translated once. One UTLB associative access: URC advances.
            cpu->regs.MMUCR.urc++;
            if (cpu->regs.MMUCR.urb == cpu->regs.MMUCR.urc) cpu->regs.MMUCR.urc = 0;
            u32 naddr = cpu->sq_remap[(addr >> 20) & 0x3F] | (addr & 0x000FFFE0);
#if SH4_BAKE_AUDIT
            if (static_cast<u32>((naddr & 0x1FFF'FFFF) - 0x0C00'0000) < 0x0200'0000) g_bake_audit.on_store(naddr & 0x00FF'FFFF);
#endif
            if (!cpu->sq_flush_phys_enable || !cpu->sq_flush_phys || !cpu->sq_flush_phys(cpu->mptr, naddr, cpu->SQ[sq]))
                for (u32 i = 0; i < 8; i++)
                    cpu->mem_write<4, do_debug, cached>(naddr + (i << 2), *reinterpret_cast<u32 *>(&cpu->SQ[sq][i << 2]));
        } else {
            u32 naddr = (addr & 0x03FFFFE0) | ((cpu->regs.QACR[sq] & 0x1C) << 24);
#if SH4_BAKE_AUDIT
            if (static_cast<u32>((naddr & 0x1FFF'FFFF) - 0x0C00'0000) < 0x0200'0000) g_bake_audit.on_store(naddr & 0x00FF'FFFF);
#endif
            if (cpu->sq_flush[sq])
                cpu->sq_flush[sq](cpu->mptr, naddr, cpu->SQ[sq]);
            else
                for (u32 i = 0; i < 8; i++)
                    WRITE32(naddr + (i << 2), *reinterpret_cast<u32 *>(&cpu->SQ[sq][i << 2]));
        }
        cpu->mmio_probe = mp;
    }
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(RTE) {
#if DC_DIAG
    cpu->dbg_rte_count++;
#endif
    u32 val = cpu->regs.SPC;
    DELAY_SLOT;
    cpu->sr_write(cpu->regs.SSR);
    rPC = val;
    BST_RTE();
    cpu->irq_recheck();
    DISPATCH_LINK;
}

SH4ins(SETS) {
    cpu->regs.SR.S = 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SETT) {
    cpu->regs.SR.T = 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SLEEP) {
#if SH4_REFINE_STATS
    g_refine.sleep_ci++;
#endif
    rPC = CUR_PC + 2;
}

SH4ins(STCSR) {
    RN = cpu->regs.SR_get();
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMSR) {
    PUSH32(RN, cpu->regs.SR_get());
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCGBR) {
    RN = cpu->regs.GBR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMGBR) {
    PUSH32(RN, cpu->regs.GBR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCVBR) {
    RN = cpu->regs.VBR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMVBR) {
    PUSH32(RN, cpu->regs.VBR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCSGR) {
    RN = cpu->regs.SGR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMSGR) {
    PUSH32(RN, cpu->regs.SGR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCSSR) {
    RN = cpu->regs.SSR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMSSR) {
    PUSH32(RN, cpu->regs.SSR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCSPC) {
    RN = cpu->regs.SPC;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMSPC) {
    PUSH32(RN, cpu->regs.SPC);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCDBR) {
    RN = cpu->regs.DBR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMDBR) {
    PUSH32(RN, cpu->regs.DBR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCRm_BANK) {
    RN = cpu->regs.R_[ins->Rm];
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STCMRm_BANK) {
    PUSH32(RN, cpu->regs.R_[ins->Rm]);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSMACH) {
    RN = cpu->regs.MACH;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSMMACH) {
    PUSH32(RN, cpu->regs.MACH);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSMACL) {
    RN = rMACL;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSMMACL) {
    PUSH32(RN, cpu->regs.MACL);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSPR) {
    RN = cpu->regs.PR;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(STSMPR) {
    PUSH32(RN, cpu->regs.PR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(TRAPA) {
    rPC = CUR_PC + 2;
}
