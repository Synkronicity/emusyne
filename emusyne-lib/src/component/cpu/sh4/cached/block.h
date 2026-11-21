#pragma once
#include <cstddef>
#include <new>
#include <vector>
#include "../interpreter/decode.h"

#ifndef SH4_SMC_FLUSH_ONLY
#define SH4_SMC_FLUSH_ONLY 1
#endif
#ifndef SH4_HARDLINK_AUDIT
#define SH4_HARDLINK_AUDIT 0
#endif
#ifndef SH4_FPX_AUDIT
#define SH4_FPX_AUDIT 0
#endif

namespace SH4 {

struct sh4_block_t {
    u32 start_off{};
    u32 byte_span{};
    u32 ver[3]{};
    u32 hash{};
    u16 n{};
    u16 tcyc{};
    u8 slice{};
    u8 sens{};
    u8 valid{};
    u8 has_fpu{};
    std::vector<ins_t> ins;
    sh4_block_t *link_next{}, *link_alt{};
    u32 link_epoch{};
    u8 link_asid{};
    void *native{};
    void *native_fi{};
    u32 jit_va{};
    u32 native_va{};
    u32 verified_gen{};
    u16 jit_hot{};
    u8 jit_state{};
    u8 on_susp{};
    u8 no_fastmem{};
    u8 code_prot{};
#if DC_FLATCHK
    u8 flat_unsafe{};
#endif
#if DC_PRPIN_STATS
    u8 dbg_seen_sz{};
#endif
    u8 devirt{};
    u8 bake_rq{};
    u8 fd_unguarded{};
    u32 devirt_stub_off{};
    void *async_native{};
    void *async_native_fi{};
    u32 async_pc{};
    u32 async_byte_span{};
    u32 async_hash{};
    u32 async_devirt_stub{};
    u8 async_slice{};
    u8 async_devirt{};
    u8 async_fd_unguarded{};
    u8 async_blk_nofast{};
    u8 async_state{};
    void *edge_block[2]{};
    u32 edge_va[2]{};
    std::vector<void **> in_edges;
    u32 lit_page_ofm{};
    u8 edge_kind{};
    u32 async_edge_va[2]{};
    u8 async_edge_kind{};
    u32 native_gen{};
    u32 prof_va[2]{};
    u8 prof_cnt[2]{};
    u8 bake_want{};
    u8 bake_requeues{};
    u8 async_baked_mask{};
    u8 async_bake_want{};
    u8 has_bakes{};
    u8 rgn_n{};
    u8 no_region{};
    u32 rgn_seg[SH4_RGN_MAX - 1]{};
    u32 rgn_hash{};
    u8 async_rgn_n{};
    u32 async_rgn_seg[SH4_RGN_MAX - 1]{};
    u32 async_rgn_hash{};
#if SH4_HARDLINK_AUDIT
    u8 hl_kind{}; // 0 dynamic/none, 1 uncond static (BRA/BSR), 2 cond static (BT/BF/BTS/BFS)
    u32 hl_va[2]{};
#endif
#if SH4_FPX_AUDIT
    u16 fpx_in{}, fpx_out{};
    u8 fpx_scanned{};
#endif
};

// Below 2GB, absolute references encode as 8-byte [disp32]-absolute loads instead of a 10-byte
// movabs. macOS reserves the low 4GB.
void *sh4_low_chunk_alloc(size_t bytes);
void sh4_low_chunk_free(void *chunk);

struct sh4_block_arena {
    static constexpr size_t CHUNK = 2048;
    struct chunk_t { sh4_block_t *mem; u8 low; };
    std::vector<chunk_t> chunks;
    size_t n{};
    sh4_block_t *emplace_back() {
        size_t chunk_index = n / CHUNK, index_in_chunk = n % CHUNK;
        if (chunk_index == chunks.size()) {
            void *memory = sh4_low_chunk_alloc(sizeof(sh4_block_t) * CHUNK);
            if (memory) chunks.push_back({static_cast<sh4_block_t *>(memory), 1});
            else chunks.push_back({static_cast<sh4_block_t *>(::operator new(sizeof(sh4_block_t) * CHUNK)), 0});
        }
        n++;
        return new (chunks[chunk_index].mem + index_in_chunk) sh4_block_t();
    }

    void clear() {
        for (size_t i = 0; i < n; i++) chunks[i / CHUNK].mem[i % CHUNK].~sh4_block_t();
        n = 0;
    }

    ~sh4_block_arena() {
        clear();
        for (auto &c : chunks) {
            if (c.low) sh4_low_chunk_free(c.mem);
            else ::operator delete(c.mem);
        }
    }
};

struct sh4_block_store {
    static constexpr u32 RAM_SIZE = 0x100'0000;
    static constexpr u32 PAGE = 0x1000;
    static constexpr u32 NPAGES = RAM_SIZE / PAGE;
    static constexpr u32 PAGE_SLOTS = PAGE / 2;
    sh4_block_t **l2[NPAGES]{};
    u32 page_ver[NPAGES]{};
    sh4_block_arena pool;
    std::vector<sh4_block_t *> freelist;

    sh4_block_t *get(u32 off) {
        u32 page = off >> 12;
        sh4_block_t **slots = l2[page];
        if (!slots) {
            slots = new sh4_block_t *[PAGE_SLOTS] {};
            l2[page] = slots;
        }
        u32 slot = (off & 0xFFF) >> 1;
        sh4_block_t *block = slots[slot];
        if (!block) {
            if (!freelist.empty()) {
                block = freelist.back();
                freelist.pop_back();
            } else block = pool.emplace_back();
            block->valid = 0;
            block->start_off = off;
            block->async_state = 0;
            block->no_fastmem = 0;
            block->code_prot = 0;
#if DC_FLATCHK
            block->flat_unsafe = 0;
#endif
            block->in_edges.clear();
            block->bake_want = 0;
            block->bake_requeues = 0;
            block->has_bakes = 0;
            block->rgn_n = 0;
            block->no_region = 0;
            block->prof_cnt[0] = block->prof_cnt[1] = 0;
            slots[slot] = block;
        }
        return block;
    }

    sh4_block_t *peek(u32 off) const {
        sh4_block_t *const *slots = l2[(off & 0xFF'FFFFu) >> 12];
        return slots ? slots[(off & 0xFFFu) >> 1] : nullptr;
    }
#if SH4_SMC_FLUSH_ONLY
    void mark_dirty(u32) {}
    void mark_dirty_range(u32, u32) {}
#else
    void mark_dirty(u32 off) { page_ver[(off & 0xFF'FFFF) >> 12]++; }
    void mark_dirty_range(u32 off, u32 len) {
        off &= 0xFF'FFFF;
        u32 first_page = off >> 12, last_page = (len > 1 ? off + len - 1 : off) >> 12;
        if (last_page >= NPAGES) last_page = NPAGES - 1;
        for (u32 p = first_page; p <= last_page; p++) page_ver[p]++;
    }
#endif
    u32 span_pages(const sh4_block_t *block) const {
        u32 first_page = block->start_off >> 12;
        u32 last_page = (block->start_off + (block->byte_span ? block->byte_span - 1 : 0)) >> 12;
        if (last_page >= NPAGES) last_page = NPAGES - 1;
        u32 pages = last_page - first_page + 1;
        return pages > 3 ? 3 : pages;
    }

    bool stale(const sh4_block_t *block) const {
        u32 first_page = block->start_off >> 12, pages = span_pages(block);
        for (u32 i = 0; i < pages; i++) if (page_ver[first_page + i] != block->ver[i]) return true;
        return false;
    }

    void snapshot(sh4_block_t *block) {
        u32 first_page = block->start_off >> 12, pages = span_pages(block);
        for (u32 i = 0; i < pages; i++) block->ver[i] = page_ver[first_page + i];
    }

    void reset() {
        for (u32 i = 0; i < NPAGES; i++) {
            delete[] l2[i];
            l2[i] = nullptr;
            page_ver[i] = 0;
        }
        pool.clear();
        freelist.clear();
    }
};


} // namespace SH4
