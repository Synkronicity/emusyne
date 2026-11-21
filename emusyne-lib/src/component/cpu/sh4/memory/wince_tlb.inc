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
    sh4prof_scope sprof(&g_sh4p_refill);
    g_sh4p_refill_n++;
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
        branch_stats_tlb_load(e.sz, static_cast<u8>(e.asid));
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
