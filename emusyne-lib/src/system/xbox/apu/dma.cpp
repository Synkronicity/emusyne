#include "../xbox_bus.h"
#include <algorithm>
#include <cstring>
#include "helpers/report_unmodelled.h"

namespace XBOX {
namespace {
struct transfer { core &board; DSP56300::core &dsp; u64 ticks; };
bool transfer_memory(void *opaque, bool fifo, u32 offset, u8 *bytes, u32 length, bool write) {
    auto &t = *static_cast<transfer *>(opaque); auto &b = t.board;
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
        u32 page; std::memcpy(&page, b.ram_data() + physical_table, 4);
        const u32 address = b.ram_backing_address((page & 0xfffff000) | (offset & 4095));
        const u32 count = std::min(length, 4096 - (offset & 4095));
        if (address > core::ram_size - count) return false;
        if (write) b.apu_store(address, bytes, count);
        else { b.apu_settle(address, count, false); std::memcpy(bytes, b.ram_data() + address, count); }
        if (fifo && write) {
            core::apu_state_lock state(b);
            b.aci_tap(address, bytes, count);
        }
        length -= count; bytes += count; offset += count;
    }
    return true;
}
}

namespace {
void surround_node(void *opaque, u32 control, u32 base, u32 size, u32 count, u32 offset, const u32 *words, u32 n) {
    auto &tap = static_cast<core *>(opaque)->apu_host.surround;
    const u32 format = (control >> 10) & 7, buffer = (control >> 5) & 15;
    const bool channel = (control & 2) && !(control & 1) && buffer == 14 && format == 6 && size == 0x7ff && count == 32 &&
                       offset == 0 && n == 32;
    if (!channel || tap.nodes >= 6) { tap.nodes = 0; return; }
    for (u32 k = 0; k < 32; ++k) tap.words[tap.nodes][k] = static_cast<f32>(static_cast<i32>(words[k] << 8) >> 8) / 8388608.0f;
    tap.base[tap.nodes++] = base;
}

// The EP's encoder filters each channel before it codes it, as DirectSound's parameter block at X:BC0
// asks (DOLBY overlay 2 packs it for the filter stage): word 10 bit 0, the LFE through Y:800's four
// sections (an 8th-order elliptic lowpass at 120 Hz, A/52 8.2.1.3); word 9 bit 0, the other five
// through three sections at Y:814 + 15 (n - 7), n = word 8's bandwidth class, at most 9. DirectSound's
// Dolby Digital asks for the LFE's alone. A section is stored a1/2, a2, b0, b1/2, b2 (Q23):
// y = b0 x + b1 x1 + b2 x2 - a1 y1 - a2 y2.
void encoder_input_filters(core &board, std::array<f32, 32 * 6> &frames) {
    const auto &ep = board.apu.ep;
    if (!ep.has_y_rom() || ep.x[0xbc0] != 0x18) return;
    const auto run = [&](u32 channel, u32 rom, u32 sections) {
        std::array<f64, 32> v;
        for (u32 k = 0; k < 32; ++k) v[k] = frames[k * 6 + channel];
        for (u32 s = 0; s < sections; ++s) {
            const auto q = [&](u32 n) { return static_cast<f64>(static_cast<i32>(ep.y_rom[rom - 0x800 + s * 5 + n] << 8) >> 8) * (1.0 / 8388608.0); };
            const f64 a1 = 2 * q(0), a2 = q(1), b0 = q(2), b1 = 2 * q(3), b2 = q(4);
            auto &[x1, x2, y1, y2] = board.apu_host.surround.filter[channel][s];
            for (f64 &x : v) {
                const f64 y = b0 * x + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
                x2 = x1; x1 = x; y2 = y1; y1 = y; x = y;
            }
        }
        for (u32 k = 0; k < 32; ++k) frames[k * 6 + channel] = static_cast<f32>(v[k]);
    };
    if (ep.x[0xbca] & 1) run(5, 0x800, 4);
    if (ep.x[0xbc9] & 1) {
        const u32 n = std::min(ep.x[0xbc8] & 15, 9u);
        if (n < 7) report_unmodelled("Xbox APU", "Dolby Digital encoder bandwidth lowpass below class 7 (read below Y:814)", n);
        else for (u32 c = 0; c < 5; ++c) run(c, 0x814 + 15 * (n - 7), 3);
    }
}

// six rings, bases b to b+2800h, make a 5.1 frame set.
void surround_chain_end(void *opaque) {
    auto &board = *static_cast<core *>(opaque);
    auto &tap = board.apu_host.surround;
    const u32 nodes = tap.nodes; tap.nodes = 0;
    if (nodes != 6) return;
    const u32 first = *std::min_element(tap.base.begin(), tap.base.end());
    std::array<i32, 6> slot{-1, -1, -1, -1, -1, -1};
    for (u32 node = 0; node < 6; ++node) {
        const u32 step = tap.base[node] - first;
        if (step % 0x800 || step / 0x800 >= 6 || slot[step / 0x800] >= 0) return;
        slot[step / 0x800] = static_cast<i32>(node);
    }
    tap.age = 0;
    if (!board.audio_ring || board.audio_ring->channels != 6) return;
    std::array<f32, 32 * 6> frames;
    for (u32 k = 0; k < 32; ++k)
        for (u32 c = 0; c < 6; ++c) frames[k * 6 + c] = tap.words[slot[c]][k];
    encoder_input_filters(board, frames);
    board.audio_ring->push_frames(frames.data(), 32);
}
}

void core::attach_surround_tap() {
    apu_host.surround = {};
    if (audio_ring && audio_ring->channels == 6) apu.gp.observer = {this, surround_node, surround_chain_end};
    else apu.gp.observer = {};
}

bool core::service_apu_dma(DSP56300::core &dsp, u64 now) {
    if (!(apu_pci.command & 4)) return true;
    transfer context{*this, dsp, now};
    if (dsp.run_dma(&context, transfer_memory)) return true;
    dsp.cpu.stopped = DSP56300::core::fault::dma; dsp.cpu.fault_word = dsp.dma.next;
    return false;
}
}
