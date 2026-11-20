#include "pc_geforce3.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <vector>

namespace PC {

u8 geforce3::vga_port_read(u16 port) {
    if (!vga) return 0xff;
    switch (port) {
        case 0x3b5: case 0x3d5: {
            const u8 index = vga->crtc_idx;
            if (index < 0x19) return vga->io_read(port);
            u8 value = 0;
            return gpu.prmcio.read_index(index, value) ? value : 0; // locked: reads empty
        }
        case 0x3ba: case 0x3da: {
            vga->io_read(port); // resets the attribute flip-flop as a real read does
            return input_status1 ? input_status1(board) : 0x09;
        }
        // A plain pixel mask: the Sierra hidden-DAC sequence is not this DAC's.
        case 0x3c6: vga->dac_arm = 0; return vga->dac_mask;
        // No ET4000 segment register, and RMA answers only 16/32-bit accesses.
        case 0x3cd: case 0x3d0: case 0x3d1: case 0x3d2: case 0x3d3: return 0xff;
        default: return vga->io_read(port);
    }
}

namespace {
// DDC buses in the extended CRTC file: the drive register's bit 5 is SCL and bit 4 SDA,
// and the sense register one index below reads the lines back on bits 2 and 3.
i32 ddc_sense_index(u8 drive) {
    return drive == 0x3f || drive == 0x37 || drive == 0x51 ? drive - 1 : -1;
}
}

void geforce3::vga_port_write(u16 port, u8 value) {
    if (!vga) return;
    switch (port) {
        case 0x3b5: case 0x3d5: {
            const u8 index = vga->crtc_idx;
            if (index < 0x19) { vga->io_write(port, value); return; }
            if (index == 0x3e || index == 0x36 || index == 0x50) return; // DDC sense is read-only
            if (!gpu.prmcio.write_index(index, value) || !gpu.prmcio.unlocked) return; // locked: dropped
            // The lines are open drain and no monitor answers, so they read back as driven.
            if (const i32 sense = ddc_sense_index(index); sense >= 0)
                gpu.prmcio.extended[sense] = static_cast<u8>(((value >> 3) & 4) | ((value >> 1) & 8));
            return;
        }
        case 0x3c6: vga->dac_arm = 0; vga->dac_mask = value; return;
        case 0x3cd: case 0x3d0: case 0x3d1: case 0x3d2: case 0x3d3: return;
        default: vga->io_write(port, value); return;
    }
}

// In the direct-colour modes A0000-AFFFF is a window onto VRAM in 32 KiB
// banks, both directions through CR1D. CR1C bit 7 points the window at RAMIN
// instead, where the VBIOS keeps its shadow. Standard VGA modes use the planar memory.
u8 geforce3::vga_mem_read(u32 address) {
    if (!vga) return 0xff;
    if (!extended_mode()) return vga->mem_read(address);
    if (address >= 0xb0000) return 0xff;
    const u32 offset = address & 0xffff;
    const u32 at = crtc_ext(0x1c) & 0x80 ? gpu.instance_address(offset)
                                         : (static_cast<u32>(crtc_ext(0x1d)) * 0x8000 + offset) & static_cast<u32>(vram.size() - 1);
    gpu.settle_memory(at, at + 1);
    return vram[at];
}

void geforce3::vga_mem_write(u32 address, u8 value) {
    if (!vga) return;
    if (!extended_mode()) { vga->mem_write(address, value); return; }
    if (address >= 0xb0000) return;
    const u32 offset = address & 0xffff;
    const u32 at = crtc_ext(0x1c) & 0x80 ? gpu.instance_address(offset)
                                         : (static_cast<u32>(crtc_ext(0x1d)) * 0x8000 + offset) & static_cast<u32>(vram.size() - 1);
    gpu.settle_memory(at, at + 1);
    vram[at] = value;
}

// BAR0 aliases of the VGA ports: PRMVIO (sequencer/graphics), PRMCIO (CRTC,
// attribute, status) and PRMDIO (DAC), each at the legacy port number within
// its block.
i32 geforce3::vga_alias_port(u32 offset) {
    const u32 block = offset & ~0xfffu, port = offset & 0xfff;
    const bool aliased = block == NVxx::regs::PRMVIO || block == NVxx::regs::PRMCIO ||
                         block == NVxx::regs::PRMDIO;
    return aliased && port >= 0x3b0 && port <= 0x3df ? static_cast<i32>(port) : -1;
}

// Real-mode access (RMA): CR38 bit 0 opens a 32-bit window at 3D0h and bits
// 3:1 pick a register of the RMA space: 0 SIG, 1 ADDR, 2 DATA, 3 DATA_PARTIAL.
// Address bit 31 selects VRAM, which aliases modulo the installed memory as
// through BAR1; otherwise the MMIO registers (BAR0).
// Word accesses reach the low half at 3D0h and the high half at 3D2h.
//
// Data moves through a 32-bit latch, and the high half is the trigger: a word
// read at 3D2h performs the register read and latches it, and a word write
// there commits the latch, low half included, as one 32-bit write. The low
// half alone only reads or fills the latch; dword accesses act at once. The
// Ti 500 VBIOS relies on this: it reads high then low, writes low then high,
// and saves and restores the latch by its low half around every access.
u32 geforce3::rma_data_read() {
    const u32 offset = rma_address & 0x7ffffffcu;
    if (rma_address & 0x80000000u) return vram_read(offset & static_cast<u32>(vram.size() - 1), 4);
    if (offset + 4 > bar0_bytes()) return 0xffffffffu;
    u32 value = 0;
    if (!mmio_read(offset, 4, value)) {
        note_unsupported(offset, 0, 4, false);
        value = 0;
    }
    return value;
}

void geforce3::rma_data_write(u32 value) {
    const u32 offset = rma_address & 0x7ffffffcu;
    if (rma_address & 0x80000000u) {
        vram_write(offset & static_cast<u32>(vram.size() - 1), 4, value);
        return;
    }
    if (offset + 4 <= bar0_bytes() && !mmio_write(offset, 4, value))
        note_unsupported(offset, value, 4, true);
}

bool geforce3::rma_read(u16 port, u8 width, u32 &value) {
    if (!rma_enabled() || !((port == 0x3d0 && (width == 2 || width == 4)) || (port == 0x3d2 && width == 2)))
        return false;
    u32 word = 0;
    switch ((crtc_ext(0x38) >> 1) & 7) {
        case 0: word = 0x2b16d065u; break; // read-only signature
        case 1: word = rma_address; break;
        case 2: case 3:
            if (port == 0x3d2 || width == 4) rma_data = rma_data_read();
            word = rma_data;
            break;
        default: break; // the auto-increment registers ended with NV3
    }
    value = port == 0x3d2 ? word >> 16 : width == 2 ? word & 0xffff : word;
    return true;
}

bool geforce3::rma_write(u16 port, u8 width, u32 value) {
    if (!rma_enabled() || !((port == 0x3d0 && (width == 2 || width == 4)) || (port == 0x3d2 && width == 2)))
        return false;
    const auto merge = [&](u32 old) {
        if (width == 4) return value;
        return port == 0x3d2 ? (old & 0x0000ffffu) | (value << 16) : (old & 0xffff0000u) | (value & 0xffff);
    };
    switch ((crtc_ext(0x38) >> 1) & 7) {
        case 1: rma_address = merge(rma_address); break;
        case 2: case 3:
            rma_data = merge(rma_data);
            if (port == 0x3d2 || width == 4) rma_data_write(rma_data);
            break;
        default: break; // SIG is read-only
    }
    return true;
}

geforce3::scanout geforce3::scanout_state() const {
    if (!vga) return {};
    const auto &c = vga->crtc;
    return NVxx::crtc_scanout([&](u8 index) { return index < 0x19 ? c[index] : crtc_ext(index); },
                              gpu.pcrtc.start, gpu.general_control);
}

bool geforce3::render_scanout(u8 *out, u32 stride_px, u32 max_w, u32 max_h,
                              u32 &width, u32 &height, u32 &bpp) const {
    if (!extended_mode() || !vga) return false;
    const scanout s = scanout_state();
    if (trace) std::fprintf(trace, "S start=%08x\n", s.start);
    const u32 bytes = s.bpp / 8;
    width = std::min(s.width, max_w);
    height = std::min(s.height, max_h);
    if (!width || !height || !s.pitch) return false;
    gpu.settle_memory(s.start, static_cast<u32>(std::min<u64>(static_cast<u64>(s.start) + static_cast<u64>(s.pitch) * height, 0xffffffffu)));
    if (s.bpp != 8 && gpu.host.renderer.present &&
        gpu.host.renderer.present(gpu.host.renderer.context, s.start, s.pitch, width, height, reinterpret_cast<u32 *>(out),
                             stride_px)) {
        scanout full = s;
        full.bpp = 32;
        draw_cursor(out, stride_px, width, height, full);
        bpp = 32;
        apply_colour_table(out, stride_px, width, height, bpp, s.dac8);
        return true;
    }
    for (u32 y = 0; y < height; ++y) {
        const u64 src = static_cast<u64>(s.start) + static_cast<u64>(y) * s.pitch;
        const u64 bytes_row = static_cast<u64>(width) * bytes;
        u8 *dst = out + static_cast<size_t>(y) * stride_px * bytes;
        if (src + bytes_row > vram.size()) { std::memset(dst, 0, static_cast<size_t>(bytes_row)); continue; }
        std::memcpy(dst, vram.data() + src, static_cast<size_t>(bytes_row));
    }
    draw_cursor(out, stride_px, width, height, s);
    bpp = s.bpp == 16 && !s.rgb565 ? 15 : s.bpp;
    if (s.bpp != 8) apply_colour_table(out, stride_px, width, height, bpp, s.dac8);
    return true;
}

// Direct colour passes through the DAC's colour table as well: the driver loads a linear ramp
// with the mode, and Direct3D's gamma control loads its ramp there.
void geforce3::apply_colour_table(u8 *out, u32 stride_px, u32 width, u32 height, u32 &bpp, bool dac8) const {
    std::array<std::array<u8, 256>, 3> table{};
    bool linear = true;
    for (u32 i = 0; i < 256; ++i)
        for (u32 c = 0; c < 3; ++c) {
            const u8 entry = vga->dac[i * 3 + c];
            table[c][i] = dac8 ? entry : static_cast<u8>(entry << 2 | entry >> 4);
            linear &= entry == (dac8 ? i : i >> 2);
        }
    if (linear) return;
    const u32 bytes = bpp == 32 ? 4 : 2;
    const auto five = [](u32 v) { return v << 3 | v >> 2; };
    std::vector<u8> frame(static_cast<size_t>(stride_px) * height * bytes);
    std::memcpy(frame.data(), out, frame.size());
    for (u32 y = 0; y < height; ++y)
        for (u32 x = 0; x < width; ++x) {
            const u8 *pixel = frame.data() + (static_cast<size_t>(y) * stride_px + x) * bytes;
            u32 r, g, b;
            if (bytes == 4) {
                r = pixel[2], g = pixel[1], b = pixel[0];
            } else {
                const u32 v = static_cast<u32>(pixel[0]) | static_cast<u32>(pixel[1]) << 8;
                if (bpp == 16) r = five(v >> 11 & 31), g = (v >> 5 & 63) << 2 | (v >> 5 & 63) >> 4, b = five(v & 31);
                else r = five(v >> 10 & 31), g = five(v >> 5 & 31), b = five(v & 31);
            }
            const u32 argb = 0xff000000u | static_cast<u32>(table[0][r]) << 16 | static_cast<u32>(table[1][g]) << 8 | table[2][b];
            std::memcpy(out + (static_cast<size_t>(y) * stride_px + x) * 4, &argb, 4);
        }
    bpp = 32;
}

// The NV10-style hardware cursor: CR31 bit 0 enables it, PCRTC's cursor address names its image
// in VRAM and its config its shape (bit 16: 64 pixels wide, bits 26:24: 2 for 32 lines, 4 for 64;
// bit 12: A8R8G8B8, else A1R5G5B5), and PRAMDAC's position places its top-left corner, signed
// halves. A1R5G5B5 pixels with alpha are opaque; without, a non-zero colour inverts the screen
// and zero leaves it: Windows' AND/XOR cursor masks.
void geforce3::draw_cursor(u8 *out, u32 stride_px, u32 width, u32 height, const scanout &s) const {
    if (!(crtc_ext(0x31) & 1)) return;
    const u32 config = gpu.pcrtc.cursor_config;
    const u32 w = config & (1u << 16) ? 64 : 32, h = ((config >> 24) & 7) == 4 ? 64 : 32;
    const bool argb = config & (1u << 12);
    const u32 texel = argb ? 4 : 2, address = gpu.pcrtc.cursor_address;
    if (static_cast<u64>(address) + static_cast<u64>(w) * h * texel > vram.size()) return;
    const s32 x0 = static_cast<s16>(gpu.cursor_position), y0 = static_cast<s16>(gpu.cursor_position >> 16);
    const u32 bytes = s.bpp / 8;
    u32 palette[256];
    if (bytes == 1) build_palette(palette);
    u32 cached_rgb = ~0u, cached_index = 0;
    const auto nearest = [&](u32 rgb) {
        if (rgb == cached_rgb) return cached_index;
        u32 best = 0, best_distance = ~0u;
        for (u32 i = 0; i < 256; ++i) {
            const s32 dr = static_cast<s32>(palette[i] & 0xff) - static_cast<s32>(rgb >> 16 & 0xff);
            const s32 dg = static_cast<s32>(palette[i] >> 8 & 0xff) - static_cast<s32>(rgb >> 8 & 0xff);
            const s32 db = static_cast<s32>(palette[i] >> 16 & 0xff) - static_cast<s32>(rgb & 0xff);
            const u32 distance = static_cast<u32>(dr * dr + dg * dg + db * db);
            if (distance < best_distance) best_distance = distance, best = i;
        }
        cached_rgb = rgb, cached_index = best;
        return best;
    };
    for (u32 cy = 0; cy < h; ++cy) {
        const s32 y = y0 + static_cast<s32>(cy);
        if (y < 0 || static_cast<u32>(y) >= height) continue;
        for (u32 cx = 0; cx < w; ++cx) {
            const s32 x = x0 + static_cast<s32>(cx);
            if (x < 0 || static_cast<u32>(x) >= width) continue;
            u32 pixel = 0;
            std::memcpy(&pixel, vram.data() + address + (cy * w + cx) * texel, texel);
            u32 rgb;
            bool invert = false;
            if (argb) {
                if (pixel >> 24 < 0x80) continue;
                rgb = pixel & 0xffffff;
            } else {
                const u32 r = pixel >> 10 & 31, g = pixel >> 5 & 31, b = pixel & 31;
                rgb = (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2);
                if (!(pixel & 0x8000)) {
                    if (!(pixel & 0x7fff)) continue;
                    invert = true;
                }
            }
            u8 *dst = out + (static_cast<size_t>(y) * stride_px + static_cast<u32>(x)) * bytes;
            u32 value = 0;
            std::memcpy(&value, dst, bytes);
            switch (bytes) {
                case 1: value = invert ? value ^ 0xff : nearest(rgb); break;
                case 2:
                    if (invert) value ^= s.rgb565 ? 0xffff : 0x7fff;
                    else if (s.rgb565) value = (rgb >> 19 & 31) << 11 | (rgb >> 10 & 63) << 5 | (rgb >> 3 & 31);
                    else value = (rgb >> 19 & 31) << 10 | (rgb >> 11 & 31) << 5 | (rgb >> 3 & 31);
                    break;
                default: value = invert ? value ^ 0xffffff : rgb; break;
            }
            std::memcpy(dst, &value, bytes);
        }
    }
}

// The palette is the VGA DAC, six bits per gun unless BPC_8BITS widens it.
void geforce3::build_palette(u32 *pal) const {
    if (!vga) return;
    if (!((gpu.general_control >> 20) & 1)) { vga->build_pal256(pal); return; }
    for (i32 i = 0; i < 256; ++i) {
        const u8 r = vga->dac[i * 3], g = vga->dac[i * 3 + 1], b = vga->dac[i * 3 + 2];
        pal[i] = 0xff000000u | (static_cast<u32>(b) << 16) | (static_cast<u32>(g) << 8) | r;
    }
}

}
