#pragma once
#include <algorithm>
#include <cstring>
#include "host_mmu.h"
#include "helpers/ram_write_log.h"

namespace X86::host_mmu {
enum ram_watch : u8 {
    watch_gpu = 1,
    watch_table = 2,
    watch_code = 4,
};

inline bool table_watched(u32 page) {
    const u16 *tables = page_table_refs();
    const u8 *fetch = fetch_a_pages();
    return (tables && tables[page]) || (fetch && fetch[page]);
}

// no driver points a GPU at paging structures
enum class ram_writer : u8 { bus_master, gpu };

template<class Board>
void device_write(Board &board, u32 physical, const void *data, u32 bytes,
                  ram_writer writer = ram_writer::bus_master) {
    const auto *in = static_cast<const u8 *>(data);
    const u32 first = physical, all = bytes;
    while (bytes) {
        const u32 run = std::min<u32>(bytes, 0x1000u - (physical & 0xfffu));
        u8 watchers = board.ram_watchers(physical, run);
        if (writer == ram_writer::gpu) watchers &= static_cast<u8>(~watch_gpu);
        if (!watchers) std::memcpy(board.ram_at(physical), in, run);
        else {
            if (watchers & watch_gpu) board.settle_ram(physical, run);
            if ((watchers & watch_table) && writer == ram_writer::bus_master) page_table_write_fault(physical);
            if (watchers & watch_table) prepare_internal_write(physical, true);
            if (watchers & watch_code) board.code_written(physical, run);
            std::memcpy(board.ram_at(physical), in, run);
            if (watchers & watch_table) prepare_internal_write(physical, false);
        }
        physical += run;
        in += run;
        bytes -= run;
    }
    // The RAM write log is told where the host's protection would not see this store: with the machine inside a VM
    // (HVF), a store made outside it (the GPU's pull job) reaches a page the log armed without the fault that marks it.
    if (all) jsm::g_ram_write_log.note_host_store(board.ram_at(first), all);
}
}
