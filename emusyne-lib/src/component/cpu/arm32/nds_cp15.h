#pragma once

#include "helpers/int.h"

struct serialized_state;

namespace ARM32 {

static constexpr u32 NDS_ITCM_SIZE = 0x8000;
static constexpr u32 NDS_DTCM_SIZE = 0x4000;
static constexpr u32 NDS_ITCM_MASK = NDS_ITCM_SIZE - 1;
static constexpr u32 NDS_DTCM_MASK = NDS_DTCM_SIZE - 1;

struct NDS_CP15 {
    explicit NDS_CP15(u32 *EBR_in, bool *halt_in) : EBR{EBR_in}, halt{halt_in} {}
    u32 read(u32 num, u32 opcode, u32 Cn, u32 Cm, u32 CP);
    bool write(u32 num, u32 opcode, u32 Cn, u32 Cm, u32 CP, u32 val);
    void reset();
    void direct_boot();
    void serialize(serialized_state &state);
    void deserialize(serialized_state &state);
    static u32 ptr_read(void *ptr, u32 num, u32 opcode, u32 Cn, u32 Cm, u32 CP);
    static bool ptr_write(void *ptr, u32 num, u32 opcode, u32 Cn, u32 Cm, u32 CP, u32 val);

    bool *halt{};
    u32 *EBR{};
    struct {
        union {
            struct {
                // Bits 0...7
                u32 mmu_pu_enable : 1;
                u32 alignment_fault_check : 1;
                u32 data_unified_cache: 1;
                u32 write_buffer : 1;
                u32 exception_handling : 1;
                u32 address_faults26 : 1;
                u32 abort_model : 1;
                u32 endian : 1;

                // Bits 8...15
                u32 system_protection : 1;  // 8
                u32 rom_protection : 1;     // 9
                u32 _imp1 : 1;              // 10
                u32 branch_prediction : 1;  // 11
                u32 instruction_cache : 1;  // 12
                u32 exception_vectors : 1;  // 13
                u32 cache_replacement: 1;   // 14
                u32 pre_armv5_mode : 1;     // 15

                // Bits 16-23
                u32 dtcm_enable : 1;            // 16
                u32 dtcm_load_mode : 1;         // 17
                u32 itcm_enable : 1;            // 18
                u32 itcm_load_mode : 1;         // 19
                u32 _res : 2;                // 20,21
                u32 unaligned_access : 1;    // 22
                u32 extended_page_table : 1; // 23


                // Bits 24-31
                u32 _res2: 1;               // 24
                u32 cpsr_e_on_exceptions: 1;// 25
                u32 _res3: 1;               // 26
                u32 fiq_behavior: 1;        // 27
                u32 tex_remap : 1;          // 28
                u32 force_ap : 1;           // 29
                u32 _res4: 2;               // 30{}, 31
            };
            u32 u{};
        }control{};
        u32 pu_data_cacheable{};
        u32 pu_instruction_cacheable{};
        u32 pu_data_cached_write{};
        u32 pu_data_rw{};
        u32 pu_code_rw{};
        u32 pu_region[8]{};
        u32 dtcm_setting{};
        u32 itcm_setting{};
        u32 trace_process_id{};
    } regs{};

    u32 rng_seed{};
    struct {
        u8 data[NDS_DTCM_SIZE]{};
        u32 size{}, base_addr{}, end_addr{}, mask{};
    } dtcm{};

    struct {
        u8 data[NDS_ITCM_SIZE]{};
        u32 size{}, base_addr{}, end_addr{}, mask{};
    } itcm{};

    // ARM946E-S caches: 32-byte lines, 4-way set-associative, round-robin.
    // I-cache 8KB -> 64 sets; D-cache 4KB -> 32 sets.
    struct { u32 tag[64][4]{}; u8 rr[64]{}; } icache{};
    struct { u32 tag[32][4]{}; u8 rr[32]{}; } dcache{};
    u8 icache_cacheable_map[256]{};
    u8 dcache_cacheable_map[256]{};

    [[nodiscard]] bool icode_cacheable(u32 addr) const {
        return regs.control.instruction_cache && icache_cacheable_map[addr >> 24];
    }
    bool icache_probe(u32 addr) {
        u32 set = (addr >> 5) & 63;
        u32 tag = (addr >> 11) | 0x8000'0000u;
        u32 *t = icache.tag[set];
        if (t[0] == tag || t[1] == tag || t[2] == tag || t[3] == tag) return true;
        u32 v = icache.rr[set]; t[v] = tag; icache.rr[set] = (v + 1) & 3;
        return false;
    }

    [[nodiscard]] bool dcode_cacheable(u32 addr) const {
        return regs.control.data_unified_cache && dcache_cacheable_map[addr >> 24];
    }
    bool dcache_probe(u32 addr) {
        u32 set = (addr >> 5) & 31;
        u32 tag = (addr >> 10) | 0x8000'0000u;
        u32 *t = dcache.tag[set];
        if (t[0] == tag || t[1] == tag || t[2] == tag || t[3] == tag) return true;
        u32 v = dcache.rr[set]; t[v] = tag; dcache.rr[set] = (v + 1) & 3;
        return false;
    }
    u32 dcache_load_extra(u32 addr) {
        if (dcode_cacheable(addr)) {
            if (dcache_probe(addr)) return 0;
            return ((addr >> 24) & 0xF) == 0x2 ? 45 : 21;
        }
        return ((addr >> 24) & 0xF) == 0x2 ? 19 : 7;
    }
    u32 dcache_store_extra(u32 addr) {
        if (dcode_cacheable(addr)) return 1;
        return ((addr >> 24) & 0xF) == 0x2 ? 19 : 7;
    }

    void icache_invalidate_all();
    void dcache_invalidate_all();
    void recompute_cacheability();
private:
    void update_itcm();
    void update_dtcm();
};

}
