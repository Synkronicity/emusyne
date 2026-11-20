#include "dsp56300.h"

namespace XBOX::APU::DSP {
namespace {
i32 host_index(u32 offset) {
    switch (offset) {
        case 0xff00: return 0; case 0xff04: return 1;
        case 0xff10: return 2; case 0xff14: return 3;
        default: return -1;
    }
}
}

bool core::read_host_setup(u32 offset, u32 &value) const {
    if (offset == 0xff5c && model == kind::encoder) {
        if (!encoder_host_5c_written) return false;
        value = encoder_host_5c; return true;
    }
    const i32 index = host_index(offset);
    // Retail DirectSound starts the EP with `or [FF14],-1`, a read-modify-write whose result does
    // not depend on what it reads.
    if (index == 3 && !(host_setup_written & (1u << index))) { value = 0; return true; }
    if (index < 0 || !(host_setup_written & (1u << index))) return false;
    value = host_setup[index]; return true;
}

bool core::write_host_setup(u32 offset, u32 value) {
    if (offset == 0xff5c && model == kind::encoder) {
        if (reset_control == 3) return false;
        encoder_host_5c = value; encoder_host_5c_written = true; return true;
    }
    const i32 index = host_index(offset);
    if (index < 0 || reset_control == 3) return false;
    host_setup[index] = value; host_setup_written |= 1u << index; return true;
}

bool core::load_encoder_rom(std::span<const u8> blob) {
    if (model != kind::encoder || blob.size() != 29056) return false;
    auto image = std::make_shared<std::array<u32, 7264>>();
    for (u32 n = 0; n < image->size(); ++n) {
        (*image)[n] = static_cast<u32>(blob[n * 4]) | (static_cast<u32>(blob[n * 4 + 1]) << 8) | (static_cast<u32>(blob[n * 4 + 2]) << 16);
    }
    encoder_rom = image; restore_encoder_rom(); ++program_revision;
    if (jit) jit_program_changed(~0u);
    return true;
}

void core::restore_encoder_rom() {
    if (model != kind::encoder || !encoder_rom) return;
    for (u32 n = 0; n < encoder_rom->size(); ++n) {
        const u32 address = n < 200 ? n : n < 583 ? 0x180 + n - 200 : 0x300 + n - 583;
        if (address < program.size()) program[address] = (*encoder_rom)[n];
    }
}

void core::reset() {
    const auto image = encoder_rom;
    const auto compiled = jit;
    const auto watching = observer;
    const auto skipping = skip_ac3_encoder;
    const auto y_image = y_rom_image;
    const u64 revision = program_revision;
    u8 *const kept_window = window, *const kept_unmapped = window_unmapped;
    const bool tried = window_tried;
    *this = core{model}; encoder_rom = image; observer = watching; skip_ac3_encoder = skipping; restore_encoder_rom();
    y_rom_image = y_image; if (y_rom_image) y_rom = *y_rom_image;
    program_revision = image ? revision + 1 : 0;
    window = kept_window; window_unmapped = kept_unmapped; window_tried = tried;
    jit = compiled; if (jit) jit_program_changed(~0u);
}

bool core::write_reset(u32 value) {
    if (value > 3) return false;
    if (value != 3) { cpu = execution{}; dma = {}; budget_debt = 0; }
    else if (reset_control != 3) {
        // Release bootstraps P RAM from scratch page zero. The dashboard's DirectSound supplies an
        // EP program there and drives it.
        if (model == kind::encoder && encoder_rom && !scratch_table) {
            cpu = execution{}; cpu.booted = true; cpu.sr = 0x300; cpu.omr = 0; cpu.anchor_pending = true;
        } else cpu.bootstrap_pending = true;
    }
    reset_control = value; return true;
}

bool core::read_fifo(u32 offset, u32 &value) const {
    if ((offset & 3) || offset >= 0x60) return false;
    const auto &f = fifos[offset / 16];
    switch (offset & 15) {
        case 0: value = f.base; return true; case 4: value = f.end; return true;
        case 8: value = f.current; return true; default: return false;
    }
}

bool core::write_fifo(u32 offset, u32 value) {
    if ((offset & 3) || offset >= 0x60) return false;
    auto &f = fifos[offset / 16];
    switch (offset & 15) {
        case 0: f.base = value & 0xffff00; return true;
        case 4: f.end = value & 0xffff00; return true;
        case 8: f.current = value & 0xfffffc; return true; default: return false;
    }
}

bool core::bootstrap(void *context, bool (*read)(void *, u32, u8 *, u32)) {
    std::array<u32, 0x800> image{};
    if (!read || !read(context, 0, reinterpret_cast<u8 *>(image.data()), sizeof image)) {
        cpu.stopped = fault::bootstrap; return false;
    }
    for (u32 n = 0; n < image.size(); ++n) write_memory(0xa000 + n * 4, image[n]);
    cpu = execution{}; cpu.booted = true;
    if (host_logging() && host_order.size() < 4096) host_order.push_back({0x7fff0001u, 0, static_cast<u32>(host_count)});
    return true;
}
}
