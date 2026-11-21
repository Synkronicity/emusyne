#pragma once
#include "helpers/int.h"
#include "helpers/dc_diag.h"
#include <array>

namespace SH4 { struct core; }

namespace dc_fastmem {

u8 *setup(SH4::core *sh4, void *cur_ram, u8 **ram_out);

void teardown(u8 *fastmem_base);

constexpr u64 EL1_FASTMEM_SIZE = 0x1'0000'0000ull;
constexpr u64 EL1_RAM_SIZE = 0x0100'0000ull;
constexpr std::array<u32, 4> EL1_RAM_MIRRORS = {0x0C00'0000u, 0x0D00'0000u, 0x0E00'0000u, 0x0F00'0000u};
constexpr std::array<u32, 7> EL1_REGION_BASES = {0x0000'0000u, 0x2000'0000u, 0x4000'0000u, 0x6000'0000u,
                                                   0x8000'0000u, 0xA000'0000u, 0xC000'0000u};
using el1_map_fn = bool (*)(void *opaque, u64 window_offset, u64 backing_offset, u64 bytes, bool writable);
void set_el1_window(void *base);
void set_el1_mapper(void *opaque, el1_map_fn mapper);
bool el1_active();
void *el1_ram_base();
bool handle_el1_fault(u64 address, u64 *gprs, u64 *pc, u64 *simd_low, u64 *simd_high);

using el1_mmu_asid_fn = void *(*)(void *opaque, u32 asid);
using el1_mmu_map_fn = bool (*)(void *opaque, u32 va, u32 pa, u8 pr, u32 pgbytes);
using el1_mmu_unmap_fn = void (*)(void *opaque, u32 va, u32 pgbytes);
using el1_mmu_flush_fn = void (*)(void *opaque);
void set_el1_mmu_backend(void *opaque, el1_mmu_asid_fn asid, el1_mmu_map_fn map,
                         el1_mmu_unmap_fn unmap, el1_mmu_flush_fn flush);
u8 *relayout_el1(u8 **win_out, u8 **ram_out);


u8 bake_page_state(u32 ram_off);
void bake_protect(u32 ram_off);
bool bake_take_flush();
void bake_reset();
void bake_set_enabled(bool enabled);

u8 *setup_mmu(SH4::core *sh4, void *cur_ram, u8 **ram_out, u8 **win_out);
void teardown_mmu();

void *mmu_set_asid(u32 asid);
// pr: SH4 PR, bit1=write
void mmu_map_page(u32 va, u32 pa, u8 pr, u32 pgbytes);
void mmu_unmap_page(u32 va, u32 pgbytes);
void mmu_flush();
void set_codeprot(bool enabled);
u8 codeprot_protect(u32 ram_off, u32 span);
bool codeprot_write(u32 ram_off);
bool codeprot_take_flush();
#if defined(_WIN32) && DC_HOSTMMU_DIAG
void hostmmu_forensic_dump(u32 guest_pc, u32 guest_tea, u32 expevt);
#endif
void set_ti_lazy(bool enabled);
struct hm_stats {
    u64 map_faults, mmio_faults, true_bails, chain_faults;
    u64 mmap_calls, unmap_calls, mapped_granules;
    u64 flushes, flush_ranges, flush_wholepool;
    u64 asid_switches, asid_evicts;
    u64 decode_fallbacks;
};
void hostmmu_stats(hm_stats &out);

}
