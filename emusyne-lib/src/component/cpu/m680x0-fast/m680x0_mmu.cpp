// Table walks read/write PHYSICAL memory: they bypass translation.
#include "m680x0.h"

namespace M68x {

namespace {

// Descriptor bits (root/pointer/page share the low-bit layout).
constexpr u32 DES_WP = 0x04; // write-protect (cumulative across levels)
constexpr u32 DES_USED = 0x08; // U
constexpr u32 DES_MODIFIED = 0x10; // M (page level only)
constexpr u32 DES_SUPER = 0x80; // S (page level only)

constexpr u32 ROOT_PTR_MASK = 0xFFFFFE00; // URP/SRP + root/pointer table addresses
constexpr u32 PTR_PAGE_MASK_4K = 0xFFFFFF00;
constexpr u32 PTR_PAGE_MASK_8K = 0xFFFFFF80;
constexpr u32 PAGE_INDIRECT_MASK = 0xFFFFFFFC;

constexpr u32 TTR_ENABLED = 1u << 15;
constexpr u32 TTR_SFIELD_ENABLED = 1u << 14; // "ignore FC2" (match both spaces)
constexpr u32 TTR_SFIELD_SUPER = 1u << 13; // when not ignoring: 1=super-only, 0=user-only
constexpr u32 TTR_WP = 1u << 2;

} // namespace

template<M68x_kinds cpukind>
u32 core<cpukind>::mmu_read_phys32(u32 addr, bool debug)
{
    u32 w = 0;
    const u32 hi = debug ? read16_debug(bus_ptr, addr & 0xFFFFFFFE, 5, 1, 1, &w)
                         : read16(bus_ptr, addr & 0xFFFFFFFE, 5, 1, 1, &w);
    const u32 lo = debug ? read16_debug(bus_ptr, (addr + 2) & 0xFFFFFFFE, 5, 1, 1, &w)
                         : read16(bus_ptr, (addr + 2) & 0xFFFFFFFE, 5, 1, 1, &w);
    // A bus error during a table search makes the walk fail with MMUSR.B.
    return (hi << 16) | (lo & 0xFFFF);
}

template<M68x_kinds cpukind>
void core<cpukind>::mmu_write_phys32(u32 addr, u32 val, bool debug)
{
    u32 w = 0;
    if (debug) {
        write16_debug(bus_ptr, addr & 0xFFFFFFFE, 5, 1, 1, static_cast<u16>(val >> 16), &w);
        write16_debug(bus_ptr, (addr + 2) & 0xFFFFFFFE, 5, 1, 1, static_cast<u16>(val), &w);
    } else {
        write16(bus_ptr, addr & 0xFFFFFFFE, 5, 1, 1, static_cast<u16>(val >> 16), &w);
        write16(bus_ptr, (addr + 2) & 0xFFFFFFFE, 5, 1, 1, static_cast<u16>(val), &w);
    }
}

template<M68x_kinds cpukind>
void core<cpukind>::mmu_tlb_flush_all(bool nonglobal_only)
{
    for (auto &e : mmu_tlb) {
        if (nonglobal_only && (e.status & MMU_SR_G)) continue;
        e.tag = MMU_TLB_INVALID;
    }
}

template<M68x_kinds cpukind>
void core<cpukind>::mmu_tlb_flush_page(u32 addr, bool super, bool nonglobal_only)
{
    const u32 tag = mmu_tlb_tag(addr, super);
    auto &e = mmu_tlb[mmu_tlb_index(addr)];
    if (e.tag != tag) return;
    if (nonglobal_only && (e.status & MMU_SR_G)) return;
    e.tag = MMU_TLB_INVALID;
}

template<M68x_kinds cpukind>
u32 core<cpukind>::mmu_ttr_match(u32 addr, bool super, bool data) const
{
    const u32 *pair = data ? mmu_dtt : mmu_itt;
    for (u32 i = 0; i < 2; i++) {
        const u32 ttr = pair[i];
        if (!(ttr & TTR_ENABLED)) continue;
        const u32 msb = ((addr ^ ttr) >> 24) & 0xFF;
        const u32 mask = (ttr >> 16) & 0xFF;
        if (msb & ~mask) continue;
        if (!(ttr & TTR_SFIELD_ENABLED)) {
            if (((ttr & TTR_SFIELD_SUPER) != 0) != super) continue;
        }
        return (ttr & TTR_WP) ? 2u : 1u;
    }
    return 0;
}

// R clear = nonresident.
template<M68x_kinds cpukind>
u32 core<cpukind>::mmu_table_walk(u32 addr, bool super, bool write, bool debug)
{
    const bool page8k = (mmu_tc & 0x4000) != 0;
    u32 wp = 0;

    u32 desc_addr = ((super ? mmu_srp : mmu_urp) & ROOT_PTR_MASK) | ((addr >> 23) & 0x1FC);
    u32 desc = mmu_read_phys32(desc_addr, debug);
    if (bus_fault_pending) { bus_fault_pending = false; goto walk_buserr; }
    if (!(desc & 2)) goto nonresident;
    wp |= desc;
    if (!(desc & DES_USED) && !debug) mmu_write_phys32(desc_addr, desc | DES_USED, debug);

    desc_addr = (desc & ROOT_PTR_MASK) | ((addr >> 16) & 0x1FC);
    desc = mmu_read_phys32(desc_addr, debug);
    if (bus_fault_pending) { bus_fault_pending = false; goto walk_buserr; }
    if (!(desc & 2)) goto nonresident;
    wp |= desc;
    if (!(desc & DES_USED) && !debug) mmu_write_phys32(desc_addr, desc | DES_USED, debug);

    // Page level: one indirect hop allowed.
    desc_addr = page8k ? ((desc & PTR_PAGE_MASK_8K) + ((addr >> 11) & 0x7C))
                       : ((desc & PTR_PAGE_MASK_4K) + ((addr >> 10) & 0xFC));
    desc = mmu_read_phys32(desc_addr, debug);
    if (bus_fault_pending) { bus_fault_pending = false; goto walk_buserr; }
    if ((desc & 3) == 2) {
        desc_addr = desc & PAGE_INDIRECT_MASK;
        desc = mmu_read_phys32(desc_addr, debug);
        if (bus_fault_pending) { bus_fault_pending = false; goto walk_buserr; }
        if ((desc & 3) == 2) goto nonresident; // double indirect = invalid
    }
    if (!(desc & 1)) goto nonresident;
    wp |= desc;

    // U/M updates: a write that will be denied (WP or supervisor-violation) still sets U
    // alone; an allowed write sets U+M together; reads set U.
    if (!debug) {
        if (write && !(wp & DES_WP) && !((desc & DES_SUPER) && !super)) {
            if ((desc & (DES_USED | DES_MODIFIED)) != (DES_USED | DES_MODIFIED))
                mmu_write_phys32(desc_addr, desc | DES_USED | DES_MODIFIED, debug);
            desc |= DES_MODIFIED;
        } else if (!(desc & DES_USED)) {
            mmu_write_phys32(desc_addr, desc | DES_USED, debug);
        }
    }
    desc |= wp & DES_WP;

    {
        const u32 pagemask = page8k ? 0x1FFF : 0xFFF;
        const u32 status = (desc & ~pagemask) |
                           (desc & (MMU_SR_G | MMU_SR_UX | MMU_SR_S | MMU_SR_CM | MMU_SR_M | MMU_SR_W)) |
                           MMU_SR_R;
        auto &e = mmu_tlb[mmu_tlb_index(addr)];
        e.tag = mmu_tlb_tag(addr, super);
        e.status = status;
        return status;
    }

nonresident:
    // 68040 creates an ATC entry even for a failed walk; R clear.
    {
        auto &e = mmu_tlb[mmu_tlb_index(addr)];
        e.tag = mmu_tlb_tag(addr, super);
        e.status = 0;
        return 0;
    }

walk_buserr:
    {
        auto &e = mmu_tlb[mmu_tlb_index(addr)];
        e.tag = mmu_tlb_tag(addr, super);
        e.status = 0;
        return MMU_SR_B;
    }
}

// fc supplies the super bit (fc&4) and prog/data split (fc&3)==2 = program.
template<M68x_kinds cpukind>
bool core<cpukind>::mmu_translate(u32 addr, u32 fc, bool write, bool debug, u32 &out_pa)
{
    const bool super = (fc & 4) != 0;
    const bool data = (fc & 3) != 2;

    const u32 ttr = mmu_ttr_match(addr, super, data);
    if (ttr) {
        if (ttr == 2 && write) return false;
        out_pa = addr;
        return true;
    }

    const u32 pagemask = (mmu_tc & 0x4000) ? 0x1FFF : 0xFFF;
    const u32 tag = mmu_tlb_tag(addr, super);
    auto &e = mmu_tlb[mmu_tlb_index(addr)];
    u32 status;
    if (e.tag == tag && !(write && !(e.status & MMU_SR_M) && (e.status & MMU_SR_R))) {
        // A first WRITE through a clean, M=0, resident entry must re-walk so the M bit lands
        // in the page descriptor in memory.
        status = e.status;
    } else {
        status = mmu_table_walk(addr, super, write, debug);
    }

    if (!(status & MMU_SR_R)) return false;
    if ((status & MMU_SR_S) && !super) return false;
    if ((status & MMU_SR_W) && write) return false;
    out_pa = (status & ~pagemask) | (addr & pagemask);
    return true;
}

// PTEST (An): TTR-first probe; MMUSR = T|R on a TTR hit, B instead when PTESTW hits a
// write-protected TTR, else the fresh walk's status.
template<M68x_kinds cpukind>
void core<cpukind>::mmu_op_ptest(u32 areg_val, bool write_test)
{
    const bool super = (regs.DFC & 4) != 0;
    const bool data = (regs.DFC & 3) != 2;
    mmu_tlb_flush_page(areg_val, super, false);
    const u32 ttr = mmu_ttr_match(areg_val, super, data);
    if (ttr) {
        mmu_sr = (ttr == 2 && write_test) ? MMU_SR_B : (MMU_SR_T | MMU_SR_R);
        return;
    }
    mmu_sr = mmu_table_walk(areg_val, super, write_test, false);
}

template<M68x_kinds cpukind>
void core<cpukind>::mmu_op_pflush(u32 opcode, u32 areg_val)
{
    const bool all = (opcode & 0x10) != 0;
    const bool nonglobal_only = (opcode & 0x08) == 0; // PFLUSHN/PFLUSHAN variants
    if (all) mmu_tlb_flush_all(nonglobal_only);
    else mmu_tlb_flush_page(areg_val, (regs.DFC & 4) != 0, nonglobal_only);
}

template u32 core<M68K_M68000>::mmu_read_phys32(u32, bool);
template u32 core<M68K_M68010>::mmu_read_phys32(u32, bool);
template u32 core<M68K_M68020>::mmu_read_phys32(u32, bool);
template u32 core<M68K_M68040>::mmu_read_phys32(u32, bool);
template void core<M68K_M68000>::mmu_write_phys32(u32, u32, bool);
template void core<M68K_M68010>::mmu_write_phys32(u32, u32, bool);
template void core<M68K_M68020>::mmu_write_phys32(u32, u32, bool);
template void core<M68K_M68040>::mmu_write_phys32(u32, u32, bool);
template void core<M68K_M68000>::mmu_tlb_flush_all(bool);
template void core<M68K_M68010>::mmu_tlb_flush_all(bool);
template void core<M68K_M68020>::mmu_tlb_flush_all(bool);
template void core<M68K_M68040>::mmu_tlb_flush_all(bool);
template void core<M68K_M68000>::mmu_tlb_flush_page(u32, bool, bool);
template void core<M68K_M68010>::mmu_tlb_flush_page(u32, bool, bool);
template void core<M68K_M68020>::mmu_tlb_flush_page(u32, bool, bool);
template void core<M68K_M68040>::mmu_tlb_flush_page(u32, bool, bool);
template u32 core<M68K_M68000>::mmu_ttr_match(u32, bool, bool) const;
template u32 core<M68K_M68010>::mmu_ttr_match(u32, bool, bool) const;
template u32 core<M68K_M68020>::mmu_ttr_match(u32, bool, bool) const;
template u32 core<M68K_M68040>::mmu_ttr_match(u32, bool, bool) const;
template u32 core<M68K_M68000>::mmu_table_walk(u32, bool, bool, bool);
template u32 core<M68K_M68010>::mmu_table_walk(u32, bool, bool, bool);
template u32 core<M68K_M68020>::mmu_table_walk(u32, bool, bool, bool);
template u32 core<M68K_M68040>::mmu_table_walk(u32, bool, bool, bool);
template bool core<M68K_M68000>::mmu_translate(u32, u32, bool, bool, u32 &);
template bool core<M68K_M68010>::mmu_translate(u32, u32, bool, bool, u32 &);
template bool core<M68K_M68020>::mmu_translate(u32, u32, bool, bool, u32 &);
template bool core<M68K_M68040>::mmu_translate(u32, u32, bool, bool, u32 &);
template void core<M68K_M68000>::mmu_op_ptest(u32, bool);
template void core<M68K_M68010>::mmu_op_ptest(u32, bool);
template void core<M68K_M68020>::mmu_op_ptest(u32, bool);
template void core<M68K_M68040>::mmu_op_ptest(u32, bool);
template void core<M68K_M68000>::mmu_op_pflush(u32, u32);
template void core<M68K_M68010>::mmu_op_pflush(u32, u32);
template void core<M68K_M68020>::mmu_op_pflush(u32, u32);
template void core<M68K_M68040>::mmu_op_pflush(u32, u32);

} // namespace M68x
