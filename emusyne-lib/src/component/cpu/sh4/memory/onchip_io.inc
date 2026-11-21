u64 core::ma_read(u32 addr, u8 sz, bool *success) {
    u32 full_addr = addr;
    u32 up_addr = addr | 0xE0000000;
    addr &= 0x1FFFFFFF;

    if ((up_addr >= 0xFFD80000) && (up_addr <= 0xFFD8002C)) {
        return tmu.read(full_addr, sz, success);
    }

    if ((up_addr >= 0xF4000000) && (up_addr <= 0xF4FFFFFF)) {
        return 0;
    }
    // ITLB/UTLB memory-mapped TLB arrays (manual 3.7). Reads return the entry; no associative op on read.
    if ((up_addr >= 0xF2000000) && (up_addr <= 0xF2FFFFFF)) { // ITLB address array: VPN[31:10] V[8] ASID[7:0]
        const auto &t = itlb[(up_addr >> 8) & 3];
        return (static_cast<u64>(t.vpn) << 10) | (static_cast<u64>(t.v) << 8) | (t.asid & 0xFF);
    }
    if ((up_addr >= 0xF3000000) && (up_addr <= 0xF3FFFFFF)) { // ITLB data array 1
        const auto &t = itlb[(up_addr >> 8) & 3];
        return (static_cast<u64>(t.ppn & 0x7FFFF) << 10) | (static_cast<u64>(t.v) << 8) | (static_cast<u64>((t.sz >> 1) & 1) << 7)
             | (static_cast<u64>(t.pr & 3) << 5) | (static_cast<u64>(t.sz & 1) << 4) | (static_cast<u64>(t.c) << 3) | (static_cast<u64>(t.d) << 2) | (static_cast<u64>(t.sh) << 1) | t.wt;
    }
    if ((up_addr >= 0xF6000000) && (up_addr <= 0xF6FFFFFF)) { // UTLB address array: VPN[31:10] D[9] V[8] ASID[7:0]
        const auto &t = utlb[(up_addr >> 8) & 0x3F];
        return (static_cast<u64>(t.vpn) << 10) | (static_cast<u64>(t.d) << 9) | (static_cast<u64>(t.v) << 8) | (t.asid & 0xFF);
    }
    if ((up_addr >= 0xF7000000) && (up_addr <= 0xF7FFFFFF)) { // UTLB data array 1
        const auto &t = utlb[(up_addr >> 8) & 0x3F];
        return (static_cast<u64>(t.ppn & 0x7FFFF) << 10) | (static_cast<u64>(t.v) << 8) | (static_cast<u64>((t.sz >> 1) & 1) << 7)
             | (static_cast<u64>(t.pr & 3) << 5) | (static_cast<u64>(t.sz & 1) << 4) | (static_cast<u64>(t.c) << 3) | (static_cast<u64>(t.d) << 2) | (static_cast<u64>(t.sh) << 1) | t.wt;
    }

    if ((up_addr >= 0xFFA0'0000) && (up_addr <= 0xFFA0'FFFF)) {
        return dmac.read(full_addr, sz, success);
    }

    switch (addr | 0xE0000000) {
        case 0xFF000000: { return regs.PTEH.u; }
        case 0xFF000004: { return regs.PTEL.u; }
        case 0xFF000008: { return regs.TTB; }
        case 0xFF00000C: { return regs.TEA; }
        case 0xFF000010: { return regs.MMUCR.u; }
        case 0xFF000014: { return regs.CCN_BASRA; }
        case 0xFF000018: { return regs.CCN_BASRB; }
        case 0xFF00001C: { return regs.CCR.u; }
        case 0xFF000020: { return regs.TRAPA; }
        case 0xFF000024: { return regs.EXPEVT; }
        case 0xFF000028: { return regs.INTEVT; }
        case 0xFF000034: { return regs.PTEA.u; }
        case 0xFF000038: { return regs.QACR[0]; }
        case 0xFF00003C: { return regs.QACR[1]; }
        case 0xFF000084: { return regs.PMCTR1_CTRL; }
        case 0xFF000088: { return regs.PMCTR2_CTRL; }
        case 0xFF100004: { return ((*tmu.master_cycles - regs.pmctr_base[0]) >> 32) & 0xFFFF; }
        case 0xFF100008: { return (*tmu.master_cycles - regs.pmctr_base[0]) & 0xFFFFFFFF; }
        case 0xFF10000C: { return ((*tmu.master_cycles - regs.pmctr_base[1]) >> 32) & 0xFFFF; }
        case 0xFF100010: { return (*tmu.master_cycles - regs.pmctr_base[1]) & 0xFFFFFFFF; }
        case 0xFF200000: { return regs.UBC_BARA; }
        case 0xFF200004: { return regs.UBC_BAMRA; }
        case 0xFF200008: { return regs.UBC_BBRA; }
        case 0xFF20000C: { return regs.UBC_BARB; }
        case 0xFF200010: { return regs.UBC_BAMRB; }
        case 0xFF200014: { return regs.UBC_BBRB; }
        case 0xFF200020: { return regs.UBC_BRCR; }
        case 0xFF800000: { return regs.BSCR; }
        case 0xFF800004: { return regs.BCR2; }
        case 0xFF800008: { return regs.WCR1; }
        case 0xFF80000C: { return regs.WCR2; }
        case 0xFF800010: { return regs.WCR3; }
        case 0xFF800014: { return regs.MCR; }
        case 0xFF800018: { return regs.PCR; }
        case 0xFF80001C: { return regs.RTCSR; }
        case 0xFF800024: { return regs.RTCOR; }
        case 0xFF800028: { return 0xa400; }
        case 0xFF80002C: { return regs.PCTRA; }
        case 0xFF800040: { return regs.PCTRB; }
        case 0xFF800044: { return regs.PDTRB; }
        case 0xFF800048: { return regs.GPIOIC; }
        case 0xFF940190: { return regs.SDMR; }
        case 0xFFC00004: { return regs.STBCR | 0x00000003; }
        case 0xFFC0000C: { return regs.CPG_WTCSR.u | 0x0000A500; }
        case 0xFFC80034: { return regs.RMONAR; }
        case 0xFFC80038: { return regs.RCR1.u | 0x00000000; }
        case 0xFFC80040: { return regs.RCR2.u | 0x00000000; }
        case 0xFFD00000: { return regs.ICR.u; }
        case 0xFFD00004: { return regs.IPRA.u; }
        case 0xFFD00008: { return regs.IPRB.u; }
        case 0xFFD0000C: { return regs.IPRC.u; }
        case 0xFFE80000: { return regs.SCIF_SCSMR2; }
        case 0xFFE80004: { return regs.SCIF_SCBRR2; }
        case 0xFFE80008: { return regs.SCIF_SCSCR2; }
        case 0xFFE8000C: { return regs.SCIF_SCFTDR2; }
        case 0xFFE80010: { if (sz == 2) return 0x60; return regs.SCIF_SCFSR2; }
        case 0xFFE80014: { return regs.SCIF_SCFRDR2; }
        case 0xFFE80018: { return regs.SCIF_SCFCR2; }
        case 0xFFE8001C: { return regs.SCIF_SCFDR2; }
        case 0xFFE80020: { return regs.SCIF_SCSPTR2; }
        case 0xFFE80024: { return regs.SCIF_SCLSR2; }        case 0xFF000030: // Undocumented CPU_VERSION
        return 0x040205c1;
        case 0xFF800030: {
            assert(sz == 2);
            // PDTRA from Bus Control
            // Note: I got it from Deecy...
            // Note: I have absolutely no idea what's going on here.
            //       This is directly taken from Flycast, kind already got it from Chankast.
            //       This is needed for the bios to work properly, without it, it will
            //       go to sleep mode with all interrupts disabled early on.
            // Note future: Apparently this is using GPIO pins, 2 of which are tied together?
            u32 tpctra = regs.PCTRA;
            u32 tpdtra = regs.PDTRA;

            u16 tfinal = 0;
            if ((tpctra & 0xf) == 0x8) {
                tfinal = 3;
            } else if ((tpctra & 0xf) == 0xB) {
                tfinal = 3;
            } else {
                tfinal = 0;
            }

            if (((tpctra & 0xf) == 0xB) && ((tpdtra & 0xf) == 2)) {
                tfinal = 0;
            } else if (((tpctra & 0xf) == 0xC) && ((tpdtra & 0xf) == 2)) {
                tfinal = 3;
            }

            // Cable in PDTRA bits[9:8]: VGA=0b00, RGB=0b10, composite=0b11
            u32 eff = cable_type;
            if (eff == 1 && !disc_supports_vga) eff = 3;
            u32 bits = (eff == 1) ? 0u : eff;
            tfinal |= (bits << 8);
            return tfinal;
        }
    }

    *success = false;
    return 0;
}

void core::set_QACR(u32 num, u32 val)
{
    regs.QACR[num] = val & 0x1C;
    if (sq_select) sq_select(mptr, static_cast<u8>(num), regs.QACR[num]);
}

void core::utlb_load_ldtlb()
{
    // LDTLB: PTEH + PTEL -> UTLB[MMUCR.URC]. LDTLB writes ONLY the UTLB; per the SH4 manual it
    // does NOT touch the ITLB mapping until MMUCR.TI / an explicit ITLB-array write / its own
    // LRU replacement.
    u32 i = regs.MMUCR.urc & 0x3F;
    utlb_entry ldtlb_old = utlb[i];
    utlb[i].vpn = regs.PTEH.vpn;
    utlb[i].asid = regs.PTEH.asid;
    utlb[i].ppn = regs.PTEL.ppn;
    utlb[i].sz = static_cast<u8>((regs.PTEL.sz_b << 1) | regs.PTEL.sz_a);
    utlb[i].pr = static_cast<u8>(regs.PTEL.pr);
    utlb[i].v = static_cast<u8>(regs.PTEL.v);
    utlb[i].sh = static_cast<u8>(regs.PTEL.sh);
    utlb[i].d = static_cast<u8>(regs.PTEL.d);
    utlb[i].c = static_cast<u8>(regs.PTEL.c);
#if DC_BRANCH_STATS
    bst_mmu(utlb[i].sz, static_cast<u8>(utlb[i].asid));
#endif
    utlb[i].wt = static_cast<u8>(regs.PTEL.wt);
    if (!regs.PTEL.v) {
        tlb_bump_epoch_noflush();
        if (ldtlb_old.v) win_unmap_entry(ldtlb_old);
        win_unmap((regs.PTEH.vpn << 10) & ~(mmu_max_pgbytes - 1), mmu_max_pgbytes);
    } else if (mmu_premap) {
        win_premap_entry(utlb[i]);
    }
}

bool core::wince_walk_pa(u32 va, u32 &pa_gran, u32 *ptel_out)
{
    if (!ram_base || !regs.MMUCR.at) return false;
    if (va & 0x8000'0000u) return false;
    auto rd32 = [&](u32 addr) -> u32 { return *reinterpret_cast<const u32 *>(ram_at(addr)); };
    u32 group = rd32(regs.TTB + ((va >> 25) << 2));
    u32 ptab = rd32(group + (((va >> 16) & 0x1FFu) << 2));
    if (!(ptab & 0x8000'0000u)) return false;
    u32 pte = rd32(ptab + 12u + ((va >> 10) & 0x3Cu));
    if (!pte) return false;
    u32 ptel = (pte - 1u) & 0x1FFFFDFFu;
    if (!((ptel >> 8) & 1)) return false; // V
    static const u32 offmask[4] = {0x3FFu, 0xFFFu, 0xFFFFu, 0xFFFFFu};
    u32 sz = (((ptel >> 7) & 1) << 1) | ((ptel >> 4) & 1);
    u32 om = offmask[sz & 3];
    u32 ppn = ((ptel >> 10) & 0x7FFFFu) & ~(om >> 10);
    pa_gran = ppn + ((va & om) >> 10);
    if (ptel_out) *ptel_out = ptel;
    return true;
}

const core::utlb_entry *core::wince_try_fill_utlb(u32 va, u32 kind)
{
#if DC_SH4_PROF
    sh4prof_scope sprof(&g_sh4p_refill); g_sh4p_refill_n++;
#endif
    if (!wince_tlb_hack || !ram_base || !regs.MMUCR.at) return nullptr;
    if (wince_tlb_hack != 1 && !(wince_tlb_hack & kind)) return nullptr;

    static const u32 offmask[4] = {0x3FFu, 0xFFFu, 0xFFFFu, 0xFFFFFu};
    auto rd32_ram = [&](u32 addr) -> u32 {
        return *reinterpret_cast<const u32 *>(ram_at(addr));
    };
    auto fill_from_ptel = [&](u32 raw_ptel, u32 assist) -> const utlb_entry * {
        u32 ptel = raw_ptel & 0x1FFFFDFFu;
        utlb_entry &e = utlb[regs.MMUCR.urc & 0x3F];
        e.ppn = (ptel >> 10) & 0x7FFFFu;
        e.wt = static_cast<u8>(ptel & 1);
        e.sh = static_cast<u8>((ptel >> 1) & 1);
        e.d = static_cast<u8>((ptel >> 2) & 1);
        e.c = static_cast<u8>((ptel >> 3) & 1);
        e.sz = static_cast<u8>((((ptel >> 7) & 1) << 1) | ((ptel >> 4) & 1));
        e.pr = static_cast<u8>((ptel >> 5) & 3);
        e.v = static_cast<u8>((ptel >> 8) & 1);
        if (!e.v) {
#if DC_DIAG || DC_HOSTMMU_DIAG
            dbg_wince_tlb_fail++;
#endif
            return nullptr;
        }

        const u32 om = offmask[e.sz & 3];
        e.vpn = (va & ~om) >> 10;
        e.ppn &= ~(om >> 10);
        e.asid = regs.PTEH.asid;

        regs.PTEH.vpn = e.vpn;
        regs.PTEL.u = ptel;
        regs.PTEA.u = assist & 0xFu;

#if DC_LOCKSTEP_DIAG
        if (tlb_diag) fprintf(tlb_diag, "F va=%08x slot=%02x vpn=%05x ppn=%05x sz=%u asid=%02x cyc=%llu\n",
                              va, regs.MMUCR.urc & 0x3F, e.vpn, e.ppn, e.sz, e.asid, (unsigned long long)*tmu.master_cycles);
#endif
#if DC_DIAG || DC_HOSTMMU_DIAG
        if (kind == wince_tlb_instr) dbg_wince_tlb_instr_fill++;
        else if (kind == wince_tlb_data) dbg_wince_tlb_data_fill++;
#endif
        *tmu.master_cycles += clk_charge(wince_tlb_refill_cycles);
#if DC_DIAG || DC_HOSTMMU_DIAG
        dbg_wince_tlb_cycles += wince_tlb_refill_cycles;
        dbg_wince_tlb_fill++;
#endif
#if DC_BRANCH_STATS
        bst_mmu(e.sz, static_cast<u8>(e.asid));
#endif
        return &e;
    };

    if ((va & 0x8000'0000u) == 0) {
        u32 group = rd32_ram(regs.TTB + ((va >> 25) << 2));
        u32 ptab = rd32_ram(group + (((va >> 16) & 0x1FFu) << 2));
        if (!(ptab & 0x8000'0000u)) {
#if DC_DIAG || DC_HOSTMMU_DIAG
            dbg_wince_tlb_fail++;
#endif
#if DC_LOCKSTEP_DIAG
            if (tlb_diag) fprintf(tlb_diag, "X va=%08x r=ptab cyc=%llu\n", va, (unsigned long long)*tmu.master_cycles);
#endif
            return nullptr; }

        if (rd32_ram(regs.R_[4] + 0x14u) == rd32_ram(ptab)) {
#if DC_DIAG || DC_HOSTMMU_DIAG
            dbg_wince_tlb_fail++;
#endif
#if DC_LOCKSTEP_DIAG
            if (tlb_diag) fprintf(tlb_diag, "X va=%08x r=r4chk cyc=%llu\n", va, (unsigned long long)*tmu.master_cycles);
#endif
            return nullptr;
        }
        u32 pte = rd32_ram(ptab + 12u + ((va >> 10) & 0x3Cu));
        if (!pte) {
#if DC_DIAG || DC_HOSTMMU_DIAG
            dbg_wince_tlb_fail++;
#endif
#if DC_LOCKSTEP_DIAG
            if (tlb_diag) fprintf(tlb_diag, "X va=%08x r=pte0 cyc=%llu\n", va, (unsigned long long)*tmu.master_cycles);
#endif
            return nullptr; }
        return fill_from_ptel(pte - 1u, 0);
    }

#if DC_DIAG || DC_HOSTMMU_DIAG
    dbg_wince_tlb_fail++;
#endif
#if DC_LOCKSTEP_DIAG
    if (tlb_diag) fprintf(tlb_diag, "X va=%08x r=hi cyc=%llu\n", va, (unsigned long long)*tmu.master_cycles);
#endif
    return nullptr;
}

void core::update_sq_remap(u32 vpn, u32 ppn)
{
    // Store-queue virtual region (0xE0000000-0xE3FFFFFF); VPN/PPN are address>>10.
    if ((vpn & (0xFC000000u >> 10)) == (0xE0000000u >> 10)) {
        sq_remap[(vpn >> 10) & 0x3F] = ppn << 10;
    }
}

void core::ma_write(u32 addr, u8 sz, u64 val, bool *success) {
    u32 full_addr = addr;
    u32 up_addr = addr | 0xF0000000;
    addr &= 0x1FFFFFFF;

    if ((up_addr >= 0xFFA0'0000) && (up_addr <= 0xFFA0'FFFF)) {
        dmac.write(full_addr, sz, val, success);
        return;
    }
    if ((up_addr >= 0xFFD80000) && (up_addr <= 0xFFD8002C)) {
        tmu.write(full_addr, sz, val, success);
        return;
    }

    if ((up_addr >= 0xF4000000) && (up_addr <= 0xF4FFFFFF)) {
        return;
    }
    if ((up_addr >= 0xF0000000) && (up_addr <= 0xF0FFFFFF)) {
        return;
    }
    if ((up_addr >= 0xF2000000) && (up_addr <= 0xF2FFFFFF)) {
        auto &t = itlb[(up_addr >> 8) & 3];
        t.vpn = static_cast<u32>(val >> 10); t.v = static_cast<u8>((val >> 8) & 1); t.asid = static_cast<u32>(val & 0xFF);
        return;
    }
    if ((up_addr >= 0xF3000000) && (up_addr <= 0xF3FFFFFF)) {
        auto &t = itlb[(up_addr >> 8) & 3];
        t.ppn = static_cast<u32>((val >> 10) & 0x7FFFF); t.v = static_cast<u8>((val >> 8) & 1);
        t.sz = static_cast<u8>((((val >> 7) & 1) << 1) | ((val >> 4) & 1)); t.pr = static_cast<u8>((val >> 5) & 3);
        t.c = static_cast<u8>((val >> 3) & 1); t.d = static_cast<u8>((val >> 2) & 1); t.sh = static_cast<u8>((val >> 1) & 1); t.wt = static_cast<u8>(val & 1);
        return;
    }
    if ((up_addr >= 0xF6000000) && (up_addr <= 0xF6FFFFFF)) { // UTLB address array: VPN[31:10] D[9] V[8] ASID[7:0]
        tlb_bump_epoch_noflush();
        u32 vpn = static_cast<u32>(val >> 10);
        if (up_addr & 0x80u) { // A=1: associative write -- find entries matching VPN+PTEH.ASID, write D/V only
            static const u32 om4[4] = {0x3FFu, 0xFFFu, 0xFFFFu, 0xFFFFFu};
            for (auto &e : utlb) if (e.v && (((vpn << 10) & ~om4[e.sz & 3]) == ((e.vpn << 10) & ~om4[e.sz & 3]))
                                          && (e.sh || e.asid == regs.PTEH.asid)) { win_unmap_entry(e); e.d = static_cast<u8>((val >> 9) & 1); e.v = static_cast<u8>((val >> 8) & 1); }
            for (auto &e : itlb) if (e.v && (((vpn << 10) & ~om4[e.sz & 3]) == ((e.vpn << 10) & ~om4[e.sz & 3]))) e.v = static_cast<u8>((val >> 8) & 1);
            win_unmap((vpn << 10) & ~(mmu_max_pgbytes - 1), mmu_max_pgbytes);
            return;
        }
        u32 i = (up_addr >> 8) & 0x3F; // A=0: indexed write; writes only this UTLB slot, does NOT touch the ITLB
        if (utlb[i].v) win_unmap_entry(utlb[i]);
        utlb_vpn[i] = val >> 10;
        utlb[i].vpn = vpn;
        utlb[i].asid = static_cast<u32>(val & 0xFF);
        utlb[i].d = static_cast<u8>((val >> 9) & 1);
        utlb[i].v = static_cast<u8>((val >> 8) & 1);
        win_unmap((vpn << 10) & ~(mmu_max_pgbytes - 1), mmu_max_pgbytes);
        return;
    }
    if ((up_addr >= 0xF7000000) && (up_addr <= 0xF7FFFFFF)) {
        tlb_bump_epoch_noflush();
        if ((up_addr & 0x00800000) == 0) { // data array 1: same field layout as PTEL
            u32 i = (addr >> 8) & 0x3F;
            if (utlb[i].v) win_unmap_entry(utlb[i]);
            utlb[i].ppn = static_cast<u32>((val >> 10) & 0x7FFFF);
            utlb[i].wt = static_cast<u8>(val & 1);
            utlb[i].sh = static_cast<u8>((val >> 1) & 1);
            utlb[i].d = static_cast<u8>((val >> 2) & 1);
            utlb[i].c = static_cast<u8>((val >> 3) & 1);
            utlb[i].sz = static_cast<u8>((((val >> 7) & 1) << 1) | ((val >> 4) & 1)); // sz_b:sz_a
            utlb[i].pr = static_cast<u8>((val >> 5) & 3);
            utlb[i].v = static_cast<u8>((val >> 8) & 1);
            update_sq_remap(utlb_vpn[i], (val >> 10) & 0x7FFFF);
#if DC_BRANCH_STATS
            bst_mmu(utlb[i].sz, static_cast<u8>(utlb[i].asid));
#endif
        }
        return;
    }

    switch (up_addr) {
        case 0xFF000038: { set_QACR(0, val); return; }
        case 0xFF00003C: { set_QACR(1, val); return; }
        case 0xFF000000: {
            if ((val & 0xFF) != (regs.PTEH.u & 0xFF)) {
#if DC_BRANCH_STATS
                bst.mmu_asid_switch++;
#endif
#if DC_PTCOUNT
                g_ptcfg.note(val & 0xFF, regs.TTB);
#endif
                if (mmu_hostmem && mmu_asid_cb) mmu_win_base = mmu_asid_cb(val & 0xFF);
            }
            regs.PTEH.u = val & 0xFFFFFCFF; return; }
        case 0xFF000004: { regs.PTEL.u = val & 0x1FFFFDFF; return; }
        case 0xFF000008: {
#if DC_PTCOUNT
            g_ptcfg.note(regs.PTEH.u & 0xFF, val);
#endif
            regs.TTB = val; return; }
        case 0xFF00000C: { regs.TEA = val; return; }
        case 0xFF000010: {
            if (val & 0x4u) { for (auto &e : utlb) e.v = 0; for (auto &e : itlb) e.v = 0; tlb_bump_epoch(); // MMUCR.TI: invalidate all UTLB+ITLB entries
#if DC_PTCOUNT
                if (ram_base && regs.MMUCR.at) {
                    auto rd = [&](u32 a) -> u32 { return *reinterpret_cast<const u32 *>(ram_at(a)); };
                    u64 h = 1469598103934665603ull;
                    for (u32 l1 = 0; l1 < 128; l1++) { u32 group = rd(regs.TTB + (l1 << 2)); if (!group) continue;
                        for (u32 l2 = 0; l2 < 512; l2++) { u32 ptab = rd(group + (l2 << 2)); if (!(ptab & 0x8000'0000u)) continue;
                            for (u32 l3 = 0; l3 < 16; l3++) { u32 pte = rd(ptab + 12u + (l3 << 2)); if (!pte) continue;
                                u32 ptel = (pte - 1u) & 0x1FFFFDFFu;
                                if (!((ptel >> 8) & 1)) continue; // V bit
                                g_ptcfg.note_sz((((ptel >> 7) & 1) << 1) | ((ptel >> 4) & 1)); // SZ: 0=1KB 1=4KB 2=64KB 3=1MB
                                h = (h ^ (((u64)l1 << 40) ^ ((u64)l2 << 24) ^ ((u64)l3 << 16) ^ pte)) * 1099511628211ull; } } }
                    g_ptcfg.note_content(h);
                }
#endif
            }
            // AT changes what a VA translates to, identity vs UTLB; SV drops the ASID match in
            // privileged mode; SQMD changes whether a user-mode SQ store may pass its check.
            if ((regs.MMUCR.u ^ val) & 0x301u) tlb_bump_epoch_noflush();
            regs.MMUCR.u = val & 0xFCFCFF01; // TI always reads back 0
            return; }
        case 0xFF000014: { regs.CCN_BASRA = val; return; }
        case 0xFF000018: { regs.CCN_BASRB = val; return; }
        case 0xFF00001C: {
#if SH4_SMC_FLUSH_ONLY
            if (val & 0x800u) ic_invalidate_blocks();
#endif
            regs.CCR.u = val & 0x000089AF; return; }
        case 0xFF000020: { regs.TRAPA = (val & 0x3FC); return; }
        case 0xFF000024: { regs.EXPEVT = (val & 0xFFF); return; }
        case 0xFF000028: { regs.INTEVT = (val & 0xFFFF); return; }
        case 0xFF000034: { regs.PTEA.u = val & 0x0000000F; return; }
        // PMCR_CLR = 0x2000 resets the zero point.
        case 0xFF000084: { if (val & 0x2000) regs.pmctr_base[0] = *tmu.master_cycles; regs.PMCTR1_CTRL = val; return; }
        case 0xFF000088: { if (val & 0x2000) regs.pmctr_base[1] = *tmu.master_cycles; regs.PMCTR2_CTRL = val; return; }
        case 0xFF200000: { regs.UBC_BARA = val; return; }
        case 0xFF200004: { regs.UBC_BAMRA = val; return; }
        case 0xFF200008: { regs.UBC_BBRA = val; return; }
        case 0xFF20000C: { regs.UBC_BARB = val; return; }
        case 0xFF200010: { regs.UBC_BAMRB = val; return; }
        case 0xFF200014: { regs.UBC_BBRB = val; return; }
        case 0xFF200020: { regs.UBC_BRCR = val; return; }
        case 0xFF800000: { regs.BSCR = val; return; }
        case 0xFF800004: { regs.BCR2 = val; return; }
        case 0xFF800008: { regs.WCR1 = val; return; }
        case 0xFF80000C: { regs.WCR2 = val; return; }
        case 0xFF800010: { regs.WCR3 = val; return; }
        case 0xFF800014: { regs.MCR = val; return; }
        case 0xFF800018: { regs.PCR = val; return; }
        case 0xFF80001C: { regs.RTCSR = val; return; }
        case 0xFF800024: { regs.RTCOR = val; return; }
        case 0xFF800028: { regs.RFCR = 0b1010010000000000 | (val & 0x1FF); return; }
        case 0xFF80002C: { regs.PCTRA = (val & 0xFFFF); return; }
        case 0xFF800030: { regs.PDTRA = val; return; }
        case 0xFF800040: { regs.PCTRB = val; return; }
        case 0xFF800044: { regs.PDTRB = val; return; }
        case 0xFF800048: { regs.GPIOIC = val; return; }
        case 0xFF940190: { regs.SDMR = val; return; }
        case 0xFFC00000: { set_FRQCR(val); return; }
        case 0xFFC00004: { regs.STBCR = (val) | 0x00000003; return; }
        case 0xFFC00008: { regs.CPG_WTCNT = val; return; }
        case 0xFFC0000C: { regs.CPG_WTCSR.u = (val & 0x0000007F) | 0x0000A500; return; }
        case 0xFFC00010: { regs.CPG_STBCR2 = val; return; }
        case 0xFFC80030: { regs.RDAYAR = val; return; }
        case 0xFFC80034: { regs.RMONAR = val; return; }
        case 0xFFC80038: { regs.RCR1.u = (val & 0x00000081) | 0x00000000; return; }
        case 0xFFC80040: { regs.RCR2.u = (val & 0x00000080) | 0x00000000; return; }
        case 0xFFD00000: { regs.ICR.u = val & 0x0000C380; IPR_update(); return; }
        case 0xFFD00004: { regs.IPRA.u = val & 0x0000FFFF; IPR_update(); return; }
        case 0xFFD00008: { regs.IPRB.u = val & 0x0000FFF0; IPR_update(); return; }
        case 0xFFD0000C: { regs.IPRC.u = val & 0x0000FFFF; IPR_update(); return; }
        case 0xFFE80000: { regs.SCIF_SCSMR2 = val; return; }
        case 0xFFE80004: { regs.SCIF_SCBRR2 = val; return; }
        case 0xFFE80008: { regs.SCIF_SCSCR2 = val; return; }
        case 0xFFE8000C: { regs.SCIF_SCFTDR2 = val; console_add(val, sz); return; }
        case 0xFFE80010: { regs.SCIF_SCFSR2 = val; return; }
        case 0xFFE80014: { regs.SCIF_SCFRDR2 = val; return; }
        case 0xFFE80018: { regs.SCIF_SCFCR2 = val; return; }
        case 0xFFE8001C: { regs.SCIF_SCFDR2 = val; return; }
        case 0xFFE80020: { regs.SCIF_SCSPTR2 = val; return; }
        case 0xFFE80024: { regs.SCIF_SCLSR2 = val; return; }
    }

    *success = false;
}
