#pragma once
#include "helpers/int.h"
#include "sh2.h"

namespace SH7604 {

struct CACHE {
    SH7604::core *cpu{};

    void *bus_ptr{};
    u64 (*bus_read)(void *, u32, u8, bool *){};
    void (*bus_write)(void *, u32, u8, u64, bool *){};

    union {
        struct {
            u8 CE : 1;
            u8 ID : 1;
            u8 OD : 1;
            u8 TW : 1;
            u8 CP : 1;
            u8 : 1;
            u8 Wn : 2;
        };
        u8 u{};
    } CCR{};

    u32 gen{};

    void reset();

    [[nodiscard]] u64 read(u32 addr, u8 sz, bool is_fetch, bool *success);
    void write(u32 addr, u8 sz, u64 val, bool *success);

    [[gnu::always_inline]] inline u64 read_fast(u32 addr, u8 sz, bool is_fetch, bool *success) {
        if (CCR.CE) {
            const u32 entry = entry_of(addr);
            const u32 want = tag_word_of(addr);
            const u32 *t = tag[entry];
            for (u32 w = 0; w < WAYS; w++) {
                if (t[w] == want) {
                    lru[entry] = (lru[entry] & LRU_AND[w]) | LRU_OR[w];
                    const u32 lw = line[entry][w][(addr >> 2) & 3];
                    const u32 bo = addr & 3;
                    if (sz == 4) return lw;
                    if (sz == 2) return (bo & 2) ? (lw & 0xFFFF) : (lw >> 16);
                    return (lw >> (24 - 8 * (bo & 3))) & 0xFF;
                }
            }
        }
        return read(addr, sz, is_fetch, success);
    }

    void drop_blocks();

    [[nodiscard]] bool resident(u32 addr) const { return CCR.CE && find_way(entry_of(addr), addr) < WAYS; }
    [[nodiscard]] u16 cached_op(u32 addr, bool &hit) const {
        const u32 entry = entry_of(addr), way = CCR.CE ? find_way(entry, addr) : WAYS;
        hit = way < WAYS;
        if (!hit) return 0;
        const u32 w = line[entry][way][(addr >> 2) & 3];
        return static_cast<u16>((addr & 2) ? (w & 0xFFFF) : (w >> 16));
    }

    [[nodiscard]] line_block *fetch_block(u32 addr);
    [[gnu::always_inline]] inline line_block *fetch_hit(u32 addr, u8 *&lru_p, u8 &lru_and, u8 &lru_or) {
        if (!CCR.CE) return nullptr;
        const u32 entry = entry_of(addr), want = tag_word_of(addr);
        const u32 *t = tag[entry];
        for (u32 w = 0; w < WAYS; w++) {
            if (t[w] != want) continue;
            line_block &b = blk[entry][w];
            if (!b.valid) return nullptr;
            lru[entry] = (lru[entry] & LRU_AND[w]) | LRU_OR[w];
            lru_p = &lru[entry];
            lru_and = LRU_AND[w];
            lru_or = LRU_OR[w];
            return &b;
        }
        return nullptr;
    }
    // A data-array line addressed as on-chip RAM, 0x8.../0xC..., way from address bits 10-11:
    // no tag, LRU or fill, the same bytes a fetch there reads.
    [[nodiscard]] line_block *data_array_block(u32 addr) {
        const u32 entry = entry_of(addr), way = (addr >> 10) & 3;
        if (!blk[entry][way].valid) compile_block(entry, way);
        return &blk[entry][way];
    }

    [[nodiscard]] u8 read_ccr() const;
    void write_ccr(u8 val);

    void purge_assoc(u32 addr);

    [[nodiscard]] u64 addr_array_read(u32 addr, u8 sz);
    void addr_array_write(u32 addr, u8 sz, u64 val);

    [[nodiscard]] u64 data_array_read(u32 addr, u8 sz);
    void data_array_write(u32 addr, u8 sz, u64 val);

private:
    static constexpr u32 WAYS = 4;
    static constexpr u32 ENTRIES = 64;
    static constexpr u32 LONGS = 4;

    static constexpr u8 LRU_AND[WAYS] = {0x07, 0x19, 0x2A, 0x34};
    static constexpr u8 LRU_OR[WAYS] = {0x00, 0x20, 0x14, 0x0B};

    alignas(16) u32 tag[ENTRIES][WAYS]{};
    alignas(16) u32 line[ENTRIES][WAYS][LONGS]{};
    line_block blk[ENTRIES][WAYS]{};
    u8 lru[ENTRIES]{};

    u8 lru_select[64]{};
    u8 replace_and{0x3F};
    u8 replace_or[2]{};

    static u32 entry_of(u32 addr) { return (addr >> 4) & 0x3F; }
    static u32 tag_addr_of(u32 addr) { return (addr >> 10) & 0x7FFFF; }
    static u32 tag_word_of(u32 addr) { return (addr & 0x1FFFFC00) | 0x4; }

    [[nodiscard]] u32 find_way(u32 entry, u32 addr) const {
        const u32 want = tag_word_of(addr);
        const u32 *t = tag[entry];
        for (u32 w = 0; w < WAYS; w++) {
            if (t[w] == want) return w;
        }
        return WAYS;
    }
    [[nodiscard]] u32 select_way(u32 entry, u32 addr, bool is_fetch);
    void update_lru(u32 entry, u32 way);
    void fill(u32 way, u32 entry, u32 addr, bool is_fetch);
    void compile_block(u32 entry, u32 way);
    void purge_all();
    void rebuild_masks();
};

}
