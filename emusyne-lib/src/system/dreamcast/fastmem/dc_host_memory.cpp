#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../dc_bus.h"
#include "dc_fastmem.h"

namespace DREAMCAST {

bool core::bring_up_hw_fastmem() {
    if (cpu.hw_fastmem) return true;
    if (cpu.fastmem_base) { cpu.hw_fastmem = true; cpu.drop_block_cache(); return true; }
    u8 *newram = nullptr;
    u8 *base = dc_fastmem::setup(&cpu, RAM, &newram);
    if (!base) return false;
    free(RAM); RAM = newram; cpu.ram_base = newram; cpu.fastmem_base = base; cpu.hw_fastmem = true;
    cpu.bake_state_fn = &dc_fastmem::bake_page_state;
    cpu.bake_protect_fn = &dc_fastmem::bake_protect;
    cpu.bake_flush_fn = &dc_fastmem::bake_take_flush;
    setup_mmap();
    cpu.drop_block_cache();
    return true;
}

static bool dc_wince_tlb_approved(const char *product_id) {
    static const char *const approved[] = {
        "MK-51035", // Half-Life
        "T40301N", // Armada
        "HDR-0055", // Hello Kitty - Lovely Fruit Park
        "T40209N", // StarLancer
        "SEGA-001", // Rune Jade, patched image carries a generic IP.BIN id
        "UNRELEASED", // Half-Life Spanish prototype, generic proto id
        "T-36806N", // Tomb Raider - The Last Revelation
        "HDR-0090", // Hello Kitty - Waku Waku Cookies
        "T1205N", // Resident Evil 2
        "T36810N", // Urban Chaos
        "T9504M", // Nightmare Creatures II
        "T41902N", // Railroad Tycoon II
        "T42101N", // Wild Metal
        "T-40502-N", // Hidden & Dangerous
        "T40214N", // The Next Tetris - On-Line Edition
        "T12509N", // Super Runabout - San Francisco Edition
        "T36812N", // Tomb Raider Chronicles
    };
    for (const char *p : approved) if (std::strcmp(p, product_id) == 0) return true;
    return false;
}

void core::mmu_relayout_now() {
    if (RAM && !cpu.mmu_win_base) {
        const char *ip = static_cast<const char *>(RAM) + 0x8040;
        u32 n = 0; for (; n < 10 && ip[n] > ' '; ++n) disc_product_id[n] = ip[n];
        disc_product_id[n] = 0;
        disc_wince_approved = dc_wince_tlb_approved(disc_product_id);
        fprintf(stderr, "[dc] IP.BIN product='%s' wince-approved=%d\n", disc_product_id, disc_wince_approved);
    }
    if (dc_fastmem::el1_active()) {
        u8 *win = nullptr, *ram = nullptr;
        if (!dc_fastmem::relayout_el1(&win, &ram) || ram != RAM) {
            cpu.mmu_premap = false;
            cpu.premap_clear();
            cpu.ci_win = false;
            cpu.mmu_hostmem = false;
            cpu.jit_mmu = false;
            cpu.jit_full_flush();
            printf("\n[DC] MMU-on: no EL1 stage-1 MMU backend; software MMU fallback\n");
            return;
        }
        cpu.hw_fastmem = false;
        cpu.mmu_win_base = win;
        cpu.mmu_hostmem = true;
        cpu.mmu_premap = want_premap;
        cpu.sq_flush_phys_enable = want_sq_burst;
        cpu.wince_tlb_hack = (wince_tlb_mode == 1)         ? 2u
                           : (wince_tlb_mode == 2 && disc_wince_approved) ? 2u : 0u;
        cpu.ci_win = cpu.ci_hostmem;
        cpu.mmu_map = &dc_fastmem::mmu_map_page; cpu.mmu_flush_cb = &dc_fastmem::mmu_flush;
        cpu.mmu_unmap_cb = &dc_fastmem::mmu_unmap_page;
        cpu.mmu_asid_cb = &dc_fastmem::mmu_set_asid;
        cpu.jit_mmu = cpu.jit_enable && want_hostmem;
        cpu.jit_full_flush();
        static bool relayout_kick_el1 = false;
        scheduler.only_add_abs(scheduler.current_time(), 0, this,
                               [](void *, u64, u64, u32) {}, &relayout_kick_el1);
        printf("\n[DC] MMU-on: EL1 stage-1 host-MMU window up (flat 4KB leaves)\n");
        return;
    }
    if (cpu.mmu_win_base) {
        cpu.mmu_premap = cpu.mmu_hostmem && want_premap;
        if (!cpu.mmu_premap) cpu.premap_clear();
        cpu.sq_flush_phys_enable = want_sq_burst;
        cpu.ci_win = cpu.ci_hostmem && cpu.mmu_hostmem;
        cpu.jit_mmu = cpu.jit_enable && want_hostmem && cpu.mmu_hostmem;
        dc_fastmem::set_ti_lazy(ti_lazy_mode == 1 || (ti_lazy_mode == 2 && disc_wince_approved));
        return;
    }
    if ((!cpu.jit_enable || !want_hostmem) && !cpu.ci_hostmem) { cpu.jit_mmu = false; return; }
    if (cpu.jit_async) cpu.async_jit.drain();
    gdrom.dma_complete_now();
    u8 *newram = nullptr, *win = nullptr;
    if (!dc_fastmem::setup_mmu(&cpu, RAM, &newram, &win)) { cpu.jit_mmu = false; return; }
    bool was_window = (cpu.fastmem_base != nullptr);
    if (!was_window) free(RAM);
    RAM = newram; cpu.ram_base = newram;
    setup_mmap();
    if (was_window) { dc_fastmem::teardown(cpu.fastmem_base); cpu.fastmem_base = nullptr; }
    cpu.hw_fastmem = false;
    cpu.mmu_win_base = win; cpu.mmu_hostmem = true;
    cpu.mmu_premap = want_premap;
    cpu.sq_flush_phys_enable = want_sq_burst;
    cpu.wince_tlb_hack = (wince_tlb_mode == 1)         ? 2u
                       : (wince_tlb_mode == 2 && disc_wince_approved) ? 2u : 0u;
    dc_fastmem::set_ti_lazy(ti_lazy_mode == 1 || (ti_lazy_mode == 2 && disc_wince_approved));
    cpu.ci_win = cpu.ci_hostmem;
    cpu.mmu_map = &dc_fastmem::mmu_map_page; cpu.mmu_flush_cb = &dc_fastmem::mmu_flush;
    cpu.mmu_unmap_cb = &dc_fastmem::mmu_unmap_page;
    cpu.mmu_asid_cb = &dc_fastmem::mmu_set_asid;
    cpu.bake_state_fn = nullptr;
    cpu.bake_protect_fn = nullptr;
    cpu.codeprot_protect_cb = &dc_fastmem::codeprot_protect;
    cpu.codeprot_write_cb = &dc_fastmem::codeprot_write;
    dc_fastmem::set_codeprot(cpu.codeprot_on);
    cpu.bake_flush_fn = &dc_fastmem::codeprot_take_flush;
    cpu.jit_mmu = cpu.jit_enable && want_hostmem;
    cpu.jit_full_flush();
    static bool relayout_kick_sch = false;
    scheduler.only_add_abs(scheduler.current_time(), 0, this,
                           [](void *, u64, u64, u32) {}, &relayout_kick_sch);
    printf("\n[DC] MMU-on relayout: contiguous RAM, flat 4KB host-MMU window pool up\n");
}

}
