#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "../dc_bus.h"
#include "dc_fastmem.h"

namespace DREAMCAST {

bool HOST_MEMORY::bring_up_fastmem() {
    if (bus->cpu.hw_fastmem) return true;
    if (bus->cpu.fastmem_base) {
        bus->cpu.hw_fastmem = true;
        bus->cpu.drop_block_cache();
        return true;
    }
    u8 *newram = nullptr;
    u8 *base = dc_fastmem::setup(&bus->cpu, bus->RAM, &newram);
    if (!base) return false;
    free(bus->RAM);
    bus->RAM = newram;
    bus->cpu.ram_base = newram;
    bus->cpu.fastmem_base = base;
    bus->cpu.hw_fastmem = true;
    bus->cpu.bake_state_fn = &dc_fastmem::bake_page_state;
    bus->cpu.bake_protect_fn = &dc_fastmem::bake_protect;
    bus->cpu.bake_flush_fn = &dc_fastmem::bake_take_flush;
    bus->setup_mmap();
    bus->cpu.drop_block_cache();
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

void HOST_MEMORY::relayout_mmu() {
    if (bus->RAM && !bus->cpu.mmu_win_base) {
        const char *product_field = static_cast<const char *>(bus->RAM) + 0x8040;
        u32 length = 0;
        for (; length < 10 && product_field[length] > ' '; ++length) disc_product_id[length] = product_field[length];
        disc_product_id[length] = 0;
        disc_wince_approved = dc_wince_tlb_approved(disc_product_id);
        fprintf(stderr, "[dc] IP.BIN product='%s' wince-approved=%d\n", disc_product_id, disc_wince_approved);
    }
    if (dc_fastmem::el1_active()) {
        u8 *win = nullptr, *ram = nullptr;
        if (!dc_fastmem::relayout_el1(&win, &ram) || ram != bus->RAM) {
            bus->cpu.mmu_premap = false;
            bus->cpu.premap_clear();
            bus->cpu.ci_win = false;
            bus->cpu.mmu_hostmem = false;
            bus->cpu.jit_mmu = false;
            bus->cpu.jit_full_flush();
            printf("\n[DC] MMU-on: no EL1 stage-1 MMU backend; software MMU fallback\n");
            return;
        }
        bus->cpu.hw_fastmem = false;
        bus->cpu.mmu_win_base = win;
        bus->cpu.mmu_hostmem = true;
        bus->cpu.mmu_premap = want_premap;
        bus->cpu.sq_flush_phys_enable = want_sq_burst;
        bus->cpu.wince_tlb_hack = (wince_tlb_mode == 1) ? 2u : (wince_tlb_mode == 2 && disc_wince_approved) ? 2u : 0u;
        bus->cpu.ci_win = bus->cpu.ci_hostmem;
        bus->cpu.mmu_map = &dc_fastmem::mmu_map_page;
        bus->cpu.mmu_flush_cb = &dc_fastmem::mmu_flush;
        bus->cpu.mmu_unmap_cb = &dc_fastmem::mmu_unmap_page;
        bus->cpu.mmu_asid_cb = &dc_fastmem::mmu_set_asid;
        bus->cpu.jit_mmu = bus->cpu.jit_enable && want_hostmem;
        bus->cpu.jit_full_flush();
        static bool relayout_kick_el1 = false;
        bus->scheduler.only_add_abs(bus->scheduler.current_time(), 0, bus,
                               [](void *, u64, u64, u32) {}, &relayout_kick_el1);
        printf("\n[DC] MMU-on: EL1 stage-1 host-MMU window up (flat 4KB leaves)\n");
        return;
    }
    if (bus->cpu.mmu_win_base) {
        bus->cpu.mmu_premap = bus->cpu.mmu_hostmem && want_premap;
        if (!bus->cpu.mmu_premap) bus->cpu.premap_clear();
        bus->cpu.sq_flush_phys_enable = want_sq_burst;
        bus->cpu.ci_win = bus->cpu.ci_hostmem && bus->cpu.mmu_hostmem;
        bus->cpu.jit_mmu = bus->cpu.jit_enable && want_hostmem && bus->cpu.mmu_hostmem;
        dc_fastmem::set_ti_lazy(ti_lazy_mode == 1 || (ti_lazy_mode == 2 && disc_wince_approved));
        return;
    }
    if ((!bus->cpu.jit_enable || !want_hostmem) && !bus->cpu.ci_hostmem) {
        bus->cpu.jit_mmu = false;
        return;
    }
    if (bus->cpu.jit_async) bus->cpu.async_jit.drain();
    bus->gdrom.dma_complete_now();
    u8 *newram = nullptr, *win = nullptr;
    if (!dc_fastmem::setup_mmu(&bus->cpu, bus->RAM, &newram, &win)) {
        bus->cpu.jit_mmu = false;
        return;
    }
    bool was_window = (bus->cpu.fastmem_base != nullptr);
    if (!was_window) free(bus->RAM);
    bus->RAM = newram;
    bus->cpu.ram_base = newram;
    bus->setup_mmap();
    if (was_window) {
        dc_fastmem::teardown(bus->cpu.fastmem_base);
        bus->cpu.fastmem_base = nullptr;
    }
    bus->cpu.hw_fastmem = false;
    bus->cpu.mmu_win_base = win;
    bus->cpu.mmu_hostmem = true;
    bus->cpu.mmu_premap = want_premap;
    bus->cpu.sq_flush_phys_enable = want_sq_burst;
    bus->cpu.wince_tlb_hack = (wince_tlb_mode == 1) ? 2u : (wince_tlb_mode == 2 && disc_wince_approved) ? 2u : 0u;
    dc_fastmem::set_ti_lazy(ti_lazy_mode == 1 || (ti_lazy_mode == 2 && disc_wince_approved));
    bus->cpu.ci_win = bus->cpu.ci_hostmem;
    bus->cpu.mmu_map = &dc_fastmem::mmu_map_page;
    bus->cpu.mmu_flush_cb = &dc_fastmem::mmu_flush;
    bus->cpu.mmu_unmap_cb = &dc_fastmem::mmu_unmap_page;
    bus->cpu.mmu_asid_cb = &dc_fastmem::mmu_set_asid;
    bus->cpu.bake_state_fn = nullptr;
    bus->cpu.bake_protect_fn = nullptr;
    bus->cpu.codeprot_protect_cb = &dc_fastmem::codeprot_protect;
    bus->cpu.codeprot_write_cb = &dc_fastmem::codeprot_write;
    dc_fastmem::set_codeprot(bus->cpu.codeprot_on);
    bus->cpu.bake_flush_fn = &dc_fastmem::codeprot_take_flush;
    bus->cpu.jit_mmu = bus->cpu.jit_enable && want_hostmem;
    bus->cpu.jit_full_flush();
    static bool relayout_kick_sch = false;
    bus->scheduler.only_add_abs(bus->scheduler.current_time(), 0, bus,
                           [](void *, u64, u64, u32) {}, &relayout_kick_sch);
    printf("\n[DC] MMU-on relayout: contiguous RAM, flat 4KB host-MMU window pool up\n");
}

}
