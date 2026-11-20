#pragma once
#include "memory_timing.h"
#include <chrono>
#include <cstring>

namespace X86::memory_timing {

struct page_table_pressure {
    u64 cr3{}, paging{}, unsupported{}, directory_present{}, directory_accessed{};
    u64 table_references{}, present_pages{}, accessed_pages{}, dirty_pages{};
    u64 user_pages{}, writable_pages{}, large_pages{}, unreadable_tables{};
    u64 scanned_bytes{}, directory_ns{}, tables_ns{};
    template<class F> void visit(F f) const {
#define X(n) f(#n, n)
        X(cr3); X(paging); X(unsupported); X(directory_present); X(directory_accessed);
        X(table_references); X(present_pages); X(accessed_pages); X(dirty_pages);
        X(user_pages); X(writable_pages); X(large_pages); X(unreadable_tables);
        X(scanned_bytes); X(directory_ns); X(tables_ns);
#undef X
    }
};

template<class Reader>
page_table_pressure scan_page_tables(u32 cr0, u32 cr3, u32 cr4, Reader &&ram) {
    page_table_pressure s;
    s.cr3 = cr3; s.paging = (cr0 >> 31) != 0;
    if (!s.paging) return s;
    if (cr4 & 0x20) { s.unsupported = 1; return s; } // PAE
    using clock = std::chrono::steady_clock;
    const auto begin = clock::now();
    const std::uint8_t *root = ram(cr3 & 0xfffff000u, 4096);
    if (!root) { s.unreadable_tables = 1; return s; }
    std::array<u32, 1024> directories{};
    auto little32 = [](const std::uint8_t *p) {
        return u32(p[0]) | (u32(p[1]) << 8) | (u32(p[2]) << 16) | (u32(p[3]) << 24);
    };
    for (u32 i = 0; i < 1024; ++i) directories[i] = little32(root + 4 * i);
    s.scanned_bytes = 4096;
    for (const u32 pde : directories) if (pde & 1) {
        ++s.directory_present;
        s.directory_accessed += (pde & 0x20) != 0;
        if (pde & 0x80) ++s.large_pages;
        else ++s.table_references;
    }
    const auto directory_end = clock::now();
    for (const u32 pde : directories) {
        if (!(pde & 1) || (pde & 0x80)) continue;
        const std::uint8_t *table = ram(pde & 0xfffff000u, 4096);
        if (!table) { ++s.unreadable_tables; continue; }
        s.scanned_bytes += 4096;
        // Distinct PDE aliases represent distinct guest VAs, even when they share one physical table.
        for (u32 i = 0; i < 1024; ++i) {
            const u32 pte = little32(table + 4 * i);
            const bool present = pte & 1;
            s.present_pages += present;
            s.accessed_pages += present && (pte & 0x20);
            s.dirty_pages += present && (pte & 0x40);
            s.user_pages += present && ((pte & pde & 4) != 0);
            s.writable_pages += present && ((pte & pde & 2) != 0);
        }
    }
    const auto end = clock::now();
    s.directory_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(directory_end - begin).count();
    s.tables_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(end - directory_end).count();
    s.unsupported = s.large_pages != 0;
    return s;
}

struct projection_pressure {
    u64 available{}, context_key{}, listed_pages{}, live_pages{}, read_pages{}, write_pages{};
    u64 read_maps{}, write_maps{}, new_live_map_events{}, inspect_ns{};
    template<class F> void visit(F f) const {
#define X(n) f(#n, n)
        X(available); X(context_key); X(listed_pages); X(live_pages); X(read_pages); X(write_pages);
        X(read_maps); X(write_maps); X(new_live_map_events); X(inspect_ns);
#undef X
    }
};
} // namespace X86::memory_timing
