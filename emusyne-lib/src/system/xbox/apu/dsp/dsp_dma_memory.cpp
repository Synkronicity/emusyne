#include "../../xbox_bus.h"
#include <algorithm>
#include <cstring>

namespace XBOX {
namespace {
struct transfer { core &board; DSP56300::core &dsp; u64 ticks; };
bool transfer_memory(void *opaque, bool fifo, u32 offset, u8 *bytes, u32 length, bool write) {
    auto &t = *static_cast<transfer *>(opaque);
    auto &b = t.board;
    if (b.apu_host.dsps.enabled) return b.dsp_worker_transfer(t.dsp, fifo, offset, bytes, length, write, t.ticks);
    const u32 table = fifo ? t.dsp.fifo_table : t.dsp.scratch_table;
    const u32 max = fifo ? t.dsp.fifo_max_sge : t.dsp.scratch_max_sge;
    if (!table || !(b.apu_pci.command & 4)) return false;
    if (write) {
        core::apu_state_lock state(b);
        b.advance_aci(t.ticks);
        if (b.apu_stopped()) return false;
    }
    while (length) {
        const u32 index = offset >> 12;
        if (index > max) return false;
        const u64 entry = static_cast<u64>(table) + static_cast<u64>(index) * 8;
        if (entry > 0xffffffffu || (entry & 3)) return false;
        const u32 physical_table = b.ram_backing_address(static_cast<u32>(entry));
        if (physical_table > core::ram_size - 4) return false;
        b.apu_settle(physical_table, 4, false);
        u32 page;
        std::memcpy(&page, b.ram_data() + physical_table, 4);
        const u32 address = b.ram_backing_address((page & 0xfffff000) | (offset & 4095));
        const u32 count = std::min(length, 4096 - (offset & 4095));
        if (address > core::ram_size - count) return false;
        if (write) b.apu_store(address, bytes, count);
        else {
            b.apu_settle(address, count, false);
            std::memcpy(bytes, b.ram_data() + address, count);
        }
        if (fifo && write) {
            core::apu_state_lock state(b);
            b.aci_tap(address, bytes, count);
        }
        length -= count;
        bytes += count;
        offset += count;
    }
    return true;
}
}

bool core::service_apu_dma(DSP56300::core &dsp, u64 now) {
    if (!(apu_pci.command & 4)) return true;
    transfer context{*this, dsp, now};
    if (dsp.run_dma(&context, transfer_memory)) return true;
    dsp.cpu.stopped = DSP56300::core::fault::dma;
    dsp.cpu.fault_word = dsp.dma.next;
    return false;
}
}
