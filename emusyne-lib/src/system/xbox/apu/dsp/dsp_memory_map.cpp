#include "component/cpu/dsp56300/dsp56300.h"
#include "helpers/report_unmodelled.h"
#include <cstdlib>
#include <cstring>

namespace DSP56300 {
namespace {
// GP X:C00..FFF and X:1400..17FF are two views of the same ping-pong MIXBUF SRAM (2 banks, flipped
// every 32-sample VP frame). The retail GP programs depend on the alias: the boot sound adds its
// effect returns into X:C00/C20 and sends X:C00..C3F to the output FIFO without ever copying the
// voice mix there. Reads from X:1400..17FF are gated by the per-mixbin VP valid mask, while reads
// from X:C00..FFF are un-gated and expose the active bank directly; writes to either aperture target
// the active bank without setting valid-mask bits.
constexpr u32 mix_alias = 0xc00;
bool in_mix_alias(kind model, u32 address) { return model == kind::general && address >= mix_alias && address < mix_alias + 0x400; }
// The EP's Y bus decodes 13 address bits, so its memories repeat every 2000h words: Y:2000 is Y:0.
// RAM at Y:0-FF and the ROM at Y:800-FFF; what answers at Y:100-7FF and Y:1000-1FFF is not known.
constexpr u32 ep_y_decode = 0x1fff, ep_y_ram = 0x100, ep_y_rom = 0x800;
}

// The GP's memories are X:0-FFF, MIXBUF at X:1400-17FF and Y:0-7FF. Its Y bus decodes 12 address
// bits and its X bus, below the peripherals, 14: Y repeats every 1000h words and X every 4000h.
// At its other data addresses a read is zero and a write changes nothing.
void core::note_past_gp_memory(bool y_space, u32 address) {
    static std::atomic<bool> said[2];
    auto &once = said[y_space];
    if (!once.load(std::memory_order_relaxed) && !once.exchange(true))
        report_unmodelled("Xbox APU", y_space ? "GP Y data at Y:800-FFF (and its repeats), read as zero and written nowhere" :
                                             "GP X data outside its RAM and MIXBUF, read as zero and written nowhere", address);
}

bool core::host_logging() {
    static const bool on = [] {
        const char *v = std::getenv("EMUSYNE_APU_HOST_LOG");
        return v && *v && std::strcmp(v, "0") != 0;
    }();
    return on;
}

bool core::read_memory(u32 offset, u32 &value) const {
    if (in_mix_alias(model, offset / 4)) value = read_mixbuf(offset / 4 - mix_alias, false);
    else if (offset < (model == kind::general ? 0x4000u : 0x3000u)) value = x[offset / 4];
    else if (model == kind::general && offset >= 0x5000 && offset < 0x6000) value = read_mixbuf((offset - 0x5000) / 4, true);
    else if (offset >= 0x6000 && offset < (model == kind::general ? 0x8000u : 0x6400u)) value = y[(offset - 0x6000) / 4];
    else if (offset >= 0xa000 && offset < 0xe000) value = program[(offset - 0xa000) / 4];
    else return false;
    return true;
}

bool core::write_memory(u32 offset, u32 value) {
    value &= 0xffffff;
    if (in_mix_alias(model, offset / 4)) write_mixbuf(offset / 4 - mix_alias, value);
    else if (offset < (model == kind::general ? 0x4000u : 0x3000u)) x[offset / 4] = value;
    else if (model == kind::general && offset >= 0x5000 && offset < 0x6000) write_mixbuf((offset - 0x5000) / 4, value);
    else if (offset >= 0x6000 && offset < (model == kind::general ? 0x8000u : 0x6400u)) y[(offset - 0x6000) / 4] = value;
    else if (offset >= 0xa000 && offset < 0xe000) {
        auto &word = program[(offset - 0xa000) / 4];
        if (word != value) {
            word = value;
            ++program_revision;
            note_program_change(1, 0);
            const u32 at = (offset - 0xa000) / 4;
            if (jit_code[at]) {
                if (jit_deferring) jit_changed.set(at);
                else jit_program_changed(at);
            }
        }
    } else return false;
    return true;
}

thread_local const std::array<u32, 0x1000> *core::program_view{};
bool core::read_program(u32 address, u32 &value) const {
    if (address < program.size()) value = program_view ? (*program_view)[address] : program[address];
    else if (model == kind::encoder && encoder_rom && address <= 0x1d18) value = (*encoder_rom)[583 + address - 0x300];
    else return false;
    return true;
}

// The encoder's ROM above the program RAM is not writable.
bool core::write_program(u32 address, u32 value) {
    if (address >= program.size()) return false;
    auto &word = program[address];
    value &= 0xffffff;
    if (word != value) {
        word = value;
        ++program_revision;
        note_program_change(1, 0);
        if (jit_code[address]) jit_program_changed(address);
    }
    return true;
}

bool core::read_data(bool ys, u32 address, u32 &value) const {
    if (ys) {
        if (model == kind::encoder) {
            const u32 a = address & ep_y_decode;
            if (a < ep_y_ram) {
                value = y[a];
                return true;
            }
            if (a >= ep_y_rom && a < ep_y_rom + y_rom.size()) {
                value = y_rom[a - ep_y_rom];
                return true;
            }
            return false;
        }
        const u32 a = gp_data_address(true, address);
        if (a >= 0x800u) {
            note_past_gp_memory(true, address);
            value = 0;
            return true;
        }
        value = y[a];
        return true;
    }
    if (model == kind::general && address < 0xffff80u) {
        const u32 a = gp_data_address(false, address);
        if (a < mix_alias) {
            value = x[a];
            return true;
        }
        if (in_mix_alias(model, a)) {
            value = read_mixbuf(a - mix_alias, false);
            return true;
        }
        if (a >= 0x1400 && a < 0x1800) {
            value = read_mixbuf(a - 0x1400, true);
            return true;
        }
        note_past_gp_memory(false, address);
        value = 0;
        return true;
    }
    if (address < 0xc00u) {
        value = x[address];
        return true;
    }
    if (address >= 0xffffb0 && address <= 0xffffb2) {
        value = cpu.processor_control[address - 0xffffb0];
        return true;
    }
    if (address == 0xffffb3) {
        value = cpu.serial_status;
        return true;
    }
    if (model == kind::encoder && address == 0xffffca) {
        value = cpu.encoder_control_ca;
        return true;
    }
    if (address == 0xffffc5) {
        value = cpu.peripheral_status;
        return true;
    }
    if (address >= 0xffffd4 && address <= 0xffffd7) return read_dma(address, value);
    return false;
}

bool core::write_data(bool ys, u32 address, u32 value) {
    value &= 0xffffff;
    if (ys) {
        if (model == kind::encoder) {
            const u32 a = address & ep_y_decode;
            if (a < ep_y_ram) {
                y[a] = value;
                return true;
            }
            // A write to the ROM is a bus cycle that changes nothing.
            return a >= ep_y_rom && a < ep_y_rom + y_rom.size();
        }
        const u32 a = gp_data_address(true, address);
        if (a >= 0x800u) {
            note_past_gp_memory(true, address);
            return true;
        }
        y[a] = value;
        return true;
    }
    if (model == kind::general && address < 0xffff80u) {
        const u32 a = gp_data_address(false, address);
        if (a < mix_alias) {
            x[a] = value;
            return true;
        }
        if (in_mix_alias(model, a)) {
            write_mixbuf(a - mix_alias, value);
            return true;
        }
        if (a >= 0x1400 && a < 0x1800) {
            write_mixbuf(a - 0x1400, value);
            return true;
        }
        note_past_gp_memory(false, address);
        return true;
    }
    if (address < 0xc00u) {
        x[address] = value;
        return true;
    }
    if (address >= 0xffffb0 && address <= 0xffffb2) {
        cpu.processor_control[address - 0xffffb0] = value;
        return true;
    }
    if (model == kind::encoder && address == 0xffffca) {
        cpu.encoder_control_ca = value;
        return true;
    }
    // Start-frame: both programs write one here and resume when the
    // APU's next 32-sample frame latches status bit 1.
    if (address == 0xffffc4 && value == 1) {
        cpu.frame_wait = true;
        retire_dma(true);
        if (host_logging()) {
            if (!host_order.empty() && host_order.back()[0] == 0x7fff0000u) ++host_order.back()[1];
            else if (host_order.size() < 4096) host_order.push_back({0x7fff0000u, 1, static_cast<u32>(host_count)});
        }
        return true;
    }
    // DSP interrupt status, including DMA end-of-list.
    if (address == 0xffffc5) {
        cpu.peripheral_status &= ~value;
        return true;
    }
    if (address >= 0xffffd4 && address <= 0xffffd7) return write_dma(address, value);
    return false;
}
}
