#pragma once

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "helpers/int.h"

namespace PC {

// VBE/DISPI: the SVGA register extension every VBE-aware guest knows how to probe and drive.
// The port numbers, register meanings and the LFB's physical address are fixed by what guest
// software expects to find there.
struct DISPI {
    static constexpr u16 PORT_INDEX = 0x01CE, PORT_DATA = 0x01CF;
    static constexpr u32 LFB_BASE = 0xE0000000u;
    static constexpr u32 LFB_SIZE = 4u * 1024 * 1024;

    enum reg_index : u16 {
        REG_ID, REG_XRES, REG_YRES, REG_BPP, REG_ENABLE, REG_BANK,
        REG_VIRT_WIDTH, REG_VIRT_HEIGHT, REG_X_OFFSET, REG_Y_OFFSET,
    };
    enum enable_bit : u16 { EN_ENABLED = 0x01, EN_GETCAPS = 0x02, EN_LFB = 0x40, EN_NOCLEARMEM = 0x80 };
    // BANK carries which window the value applies to in its top bits, read, write, or both, and
    // the bank index below them. The index counts 32K granules: the VGA BIOS's own 4F05 turns a
    // caller's 64K window number into two of them.
    static constexpr u16 BANK_RD = 0x4000, BANK_WR = 0x8000, BANK_INDEX_MASK = 0x3FFF;
    static constexpr u32 BANK_GRANULE = 32u * 1024;
    [[nodiscard]] u32 bank_offset() const {
        return static_cast<u32>(bank & BANK_INDEX_MASK) * BANK_GRANULE;
    }

    u16 index{};
    u16 id{};
    u16 xres{}, yres{}, bpp{8}; // pending mode (takes effect when ENABLE is set)
    u16 enable{};
    u16 bank{};
    u16 virt_w{}, virt_h{}, off_x{}, off_y{};
    static constexpr u16 MAX_XRES = 1280, MAX_YRES = 1024, MAX_BPP = 32;
    std::vector<u8> lfb;
    u8 *shared_lfb{};
    bool shared_lfb_present{};

    [[nodiscard]] bool lfb_empty() const {
        return shared_lfb ? !shared_lfb_present : lfb.empty();
    }

    [[nodiscard]] size_t lfb_size() const { return lfb_empty() ? 0 : LFB_SIZE; }
    [[nodiscard]] u8 *lfb_ptr(u32 off) {
        if (off >= LFB_SIZE || lfb_empty()) return nullptr;
        return shared_lfb
            ? shared_lfb + off
            : lfb.data() + off;
    }

    [[nodiscard]] const u8 *lfb_ptr(u32 off) const {
        return const_cast<DISPI *>(this)->lfb_ptr(off);
    }

    void attach_shared_lfb(u8 *backing) {
        if (shared_lfb == backing) return;
        const bool present = !lfb.empty();
        if (backing && present) {
            memcpy(backing, lfb.data(), LFB_SIZE);
        }
        shared_lfb = backing;
        shared_lfb_present = backing && present;
        if (backing) {
            lfb.clear();
            lfb.shrink_to_fit();
        }
    }

    void detach_shared_lfb() {
        if (!shared_lfb) return;
        if (shared_lfb_present) {
            lfb.resize(LFB_SIZE);
            memcpy(lfb.data(), shared_lfb, LFB_SIZE);
        } else {
            lfb.clear();
        }
        shared_lfb = nullptr;
        shared_lfb_present = false;
    }

    void clear_lfb() {
        ensure_lfb();
        if (!shared_lfb) {
            std::fill(lfb.begin(), lfb.end(), 0);
            return;
        }
        memset(shared_lfb, 0, LFB_SIZE);
    }

    void copy_lfb_out(u8 *dest, u32 off, size_t size) const {
        if (off >= lfb_size()) return;
        size = std::min<size_t>(size, lfb_size() - off);
        if (size) memcpy(dest, lfb_ptr(off), size);
    }

    // A machine reset takes the extended display state with it, exactly as the real chip's does.
    void reset() {
        index = id = 0;
        xres = yres = 0;
        bpp = 8;
        enable = 0;
        bank = 0;
        virt_w = virt_h = off_x = off_y = 0;
    }

    [[nodiscard]] bool on() const { return (enable & EN_ENABLED) != 0; }
    [[nodiscard]] u32 bypp() const { switch (bpp) { case 15: case 16: return 2; case 24: return 3; case 32: return 4; default: return 1; } }
    [[nodiscard]] u32 pitch() const { return virt_w * bypp(); }

    u16 read() const {
        const bool caps = (enable & EN_GETCAPS) != 0;
        switch (index) {
            case REG_ID: return id;
            case REG_XRES: return caps ? MAX_XRES : xres;
            case REG_YRES: return caps ? MAX_YRES : yres;
            case REG_BPP: return caps ? MAX_BPP : bpp;
            case REG_ENABLE: return enable;
            case REG_BANK: return bank;
            case REG_VIRT_WIDTH: return virt_w;
            case REG_VIRT_HEIGHT: return virt_h;
            case REG_X_OFFSET: return off_x;
            case REG_Y_OFFSET: return off_y;
            default: return 0xFF;
        }
    }

    void write(u16 val) {
        switch (index) {
            case REG_ID: id = val; return;
            // The guest is expected to disable before reconfiguring xres/yres/bpp -- writes while
            // already enabled are ignored rather than taken mid-flight, matching the disable/set/
            // enable sequence every VBE-aware caller (our VGABIOS included) actually issues.
            case REG_XRES: if (!on()) xres = val; return;
            case REG_YRES: if (!on()) yres = val; return;
            case REG_BPP: if (!on()) bpp = static_cast<u16>(val ? val : 8); return;
            case REG_BANK: bank = val; return;
            case REG_ENABLE:
                if ((val & EN_ENABLED) && !on()) {
                    virt_w = xres; virt_h = yres; off_x = 0; off_y = 0; bank = 0;
                    ensure_lfb();
                    if (!(val & EN_NOCLEARMEM)) clear_lfb();
                }
                enable = val;
                return;
            case REG_VIRT_WIDTH: virt_w = val; return;
            case REG_VIRT_HEIGHT: virt_h = val; return;
            case REG_X_OFFSET: off_x = val; return;
            case REG_Y_OFFSET: off_y = val; return;
            default: return;
        }
    }

    void ensure_lfb() {
        if (shared_lfb) shared_lfb_present = true;
        else if (lfb.empty()) lfb.assign(LFB_SIZE, 0);
    }

    [[nodiscard]] u8 lfb_read(u32 off) const {
        const u8 *p = lfb_ptr(off);
        return p ? *p : 0xFF;
    }

    [[nodiscard]] u16 lfb_read16(u32 off) const {
        if (off > lfb_size() || lfb_size() - off < 2) return 0xFFFF;
        return static_cast<u16>(lfb_read(off) | (lfb_read(off + 1) << 8));
    }

    [[nodiscard]] u32 lfb_read32(u32 off) const {
        if (off > lfb_size() || lfb_size() - off < 4) return 0xFFFF'FFFFu;
        return lfb_read(off) | (lfb_read(off + 1) << 8) | (lfb_read(off + 2) << 16) |
               (static_cast<u32>(lfb_read(off + 3)) << 24);
    }

    void lfb_write(u32 off, u8 val) { if (u8 *p = lfb_ptr(off)) *p = val; }
    void lfb_write16(u32 off, u16 val) {
        if (off > lfb_size() || lfb_size() - off < 2) return;
        lfb_write(off, static_cast<u8>(val));
        lfb_write(off + 1, static_cast<u8>(val >> 8));
    }

    void lfb_write32(u32 off, u32 val) {
        if (off > lfb_size() || lfb_size() - off < 4) return;
        lfb_write(off, static_cast<u8>(val));
        lfb_write(off + 1, static_cast<u8>(val >> 8));
        lfb_write(off + 2, static_cast<u8>(val >> 16));
        lfb_write(off + 3, static_cast<u8>(val >> 24));
    }
};

// Alphanumeric-mode glyphs from plane 2, where the VGA BIOS loads its font.
struct VGA {
    DISPI dispi{};
    static constexpr u32 PLANE_SIZE = 0x40000;
    u8 plane[4][PLANE_SIZE]{};
    u8 misc{};
    u8 seq_idx{}, seq[8]{};
    u8 crtc_idx{}, crtc[0x40]{};
    u8 gc_idx{}, gc[16]{};
    u8 attr_idx{}, attr[0x20]{};
    bool attr_flip{};
    // Tseng ET4000. Windows' in-box SVGA driver, framebuf.drv, has no generic VBE path at all: it
    // drives only chipsets it recognizes, and falls back to 640x480 MONOCHROME otherwise.
    // ET4000: 3CDh segment select, one extended CRTC index, one extended attribute index.
    // 3CDh: bits 3:0 select the WRITE segment, bits 7:4 the READ segment, 64K each. The register
    // only drives the window while CRTC 36h bit 4 and GC 6 bit 3 are both clear; those select
    // the linear aperture instead.
    u8 seg_select{};
    u32 win_read{}, win_write{};
    // ET4000 extended CRTC file (30h-37h). Index 33h holds only 4 bits on real silicon.
    static constexpr u8 ET4000_CRTC_FIRST = 0x30, ET4000_CRTC_LAST = 0x37;
    [[nodiscard]] static bool et4000_crtc(u8 idx) { return idx >= ET4000_CRTC_FIRST && idx <= ET4000_CRTC_LAST; }
    [[nodiscard]] static u8 et4000_crtc_mask(u8 idx) { return idx == 0x33 ? 0x0F : 0xFF; }
    void recompute_segment_window() {
        if (!(crtc[0x36] & 0x10) && !(gc[6] & 0x08)) {
            win_write = static_cast<u32>(seg_select & 0x0F) * 0x10000;
            win_read = static_cast<u32>((seg_select >> 4) & 0x0F) * 0x10000;
        } else {
            win_read = win_write = 0;
        }
    }

    [[nodiscard]] u32 window_read_off() const { return seg_select ? win_read : dispi.bank_offset(); }
    [[nodiscard]] u32 window_write_off() const { return seg_select ? win_write : dispi.bank_offset(); }
    u8 dac_state{}, dac_idx{}, dac_sub{};
    // Hi-colour RAMDAC. On an ET4000 the mode number does not carry the pixel depth: the driver
    // sets the same mode and then reaches the DAC's hidden command register by four consecutive
    // reads of the pixel-mask port 3C6h; the register is accessed by the fifth. Bits 7:5 pick
    // the pixel format.
    u8 dac_mask{0xFF};
    u8 dac_hidden{};
    u8 dac_arm{};
    u8 dac[768]{};
    u8 latch[4]{}; // per-plane read latches (loaded on any VRAM read; write modes 1/0 use them)
    u8 rom[0x8000]{};
    u32 rom_size{};

    void reset() {
        memset(plane, 0, sizeof(plane));
        seq_idx = crtc_idx = gc_idx = attr_idx = 0;
        seg_select = 0;
        win_read = win_write = 0;
        attr_flip = false;
        seq[2] = 0x0F;
        dispi.reset();
    }

    // The ET4000 segment register is how the driver sizes video memory before it sets a mode: it
    // drops a marker, moves the segment, and expects NOT to find the marker again. The segment
    // register applies to BOTH planar modes and the packed-pixel aperture.
    [[nodiscard]] bool segmented_window() const { return dispi.on(); }
    [[nodiscard]] u32 plane_read_base() const { return win_read % PLANE_SIZE; }
    [[nodiscard]] u32 plane_write_base() const { return win_write % PLANE_SIZE; }
    void apply_hidden_dac() {
        u16 depth = 8;
        switch (dac_hidden & 0xE0) {
            case 0xA0: case 0x80: depth = 15; break; // 5-5-5
            case 0xC0: depth = 16; break; // 5-6-5
            case 0xE0: depth = 24; break; // packed 8-8-8
            default: depth = 8; break;
        }
        if (dispi.on()) dispi.bpp = depth;
    }

    [[nodiscard]] bool chain_odd_even() const { return (gc[6] & 2) != 0; }
    [[nodiscard]] bool chain4() const { return (seq[4] & 8) != 0; }
    [[nodiscard]] bool graphics_mode() const { return (gc[6] & 1) != 0; }
    // 256-colour (mode 13h and its unchained Mode-X variants). What separates it from a 16-colour
    // planar mode is the attribute controller's 8-bit colour bit -- NOT the sequencer's odd/even
    // disable, which mode 12h sets as well, and not chain4, which Mode-X turns off.
    [[nodiscard]] bool gfx256() const { return graphics_mode() && (attr[0x10] & 0x40) != 0; }
    // 4-plane, 16-colour graphics (modes 0Dh/0Eh/10h/12h): graphics with odd/even chaining still on
    // in the sequencer, so a byte covers 8 pixels and each plane supplies one bit of the index.
    // This is the mode Windows falls back to, and what an SVGA-less 640x480 desktop runs in.
    [[nodiscard]] bool gfx16() const { return graphics_mode() && !gfx256(); }
    // Sequencer Clocking Mode bit 0 selects 8-dot text cells; clear selects 9-dot.
    [[nodiscard]] u32 text_cell_width() const { return (seq[1] & 1) ? 8u : 9u; }
    [[nodiscard]] u32 text_columns() const { return static_cast<u32>(crtc[1]) + 1; }
    [[nodiscard]] u32 text_font_height() const { return (crtc[9] & 0x1fu) + 1u; }
    [[nodiscard]] u32 text_pixel_width() const { return text_columns() * text_cell_width(); }
    [[nodiscard]] u32 text_pixel_height() const {
        const u32 last_scanline = crtc[0x12] | ((crtc[7] & 0x02u) << 7) |
                                  ((crtc[7] & 0x40u) << 3);
        return last_scanline + 1;
    }

    void bounded_text_dimensions(u32 max_width, u32 max_height, u32 &width, u32 &height) const {
        const u32 cell_width = text_cell_width();
        width = std::min(text_columns(), max_width / cell_width) * cell_width;
        height = std::min(text_pixel_height(), max_height);
    }

    void mode_dims(u32 &w, u32 &h) const {
        w = (static_cast<u32>(crtc[1]) + 1) * 8; // horizontal display end, chars
        u32 vde = crtc[0x12] | ((crtc[7] & 0x02) << 7) | ((crtc[7] & 0x40) << 3); // + overflow bits 8/9
        h = vde + 1;
        if (crtc[9] & 0x80) h /= 2; // doubled scanlines (200-line modes)
        if (w < 8 || w > 720) w = 640;
        if (h < 8 || h > 600) h = 480;
    }

    [[nodiscard]] u8 text_byte(u32 addr) const {
        u32 window = (gc[6] >> 2) & 3;
        u32 base = window == 2 ? 0x10000 : window == 3 ? 0x18000 : 0x00000;
        u32 off = addr - 0xA0000;
        if (window == 3 || window == 2) {
            if (off < base || off >= base + (window == 3 ? 0x8000 : 0x10000)) return 0;
            off -= base;
        }
        if (chain_odd_even()) return plane[off & 1][off >> 1];
        return plane[gc[4] & 3][off & 0xFFFF];
    }

    // A0000-BFFFF; text mode maps B8000-BFFFF to even/odd planes 0/1
    u8 mem_read(u32 addr) {
        // While a VBE mode is up the A0000 aperture is a 64K window onto the framebuffer, moved by
        // the DISPI bank register, not planar VGA memory.
        if (segmented_window()) {
            const u32 off = window_read_off() + (addr - 0xA0000);
            const u8 v = dispi.lfb_read(off);
            return v;
        }
        u32 window = (gc[6] >> 2) & 3;
        u32 base = window == 1 ? 0x00000 : window == 2 ? 0x10000 : window == 3                              ? 0x18000 : 0x00000;
        u32 off = addr - 0xA0000;
        if (window == 3 || window == 2) {
            if (off < base || off >= base + (window == 3 ? 0x8000 : 0x10000)) return 0xFF;
            off -= base;
        }
        u32 o;
        u8 plane_sel;
        if (chain4()) { // address bits 1:0 pick the plane
            const u32 lin = plane_read_base() + (off & 0xFFFF);
            plane_sel = static_cast<u8>(lin & 3);
            o = (lin >> 2) % PLANE_SIZE;
        } else if (chain_odd_even()) { // A0 replaces Read Map Select bit 0
            plane_sel = static_cast<u8>((gc[4] & 2) | (off & 1));
            o = (plane_read_base() + (off >> 1)) % PLANE_SIZE;
        } else {
            plane_sel = gc[4] & 3;
            o = (plane_read_base() + (off & 0xFFFF)) % PLANE_SIZE;
        }
        // every VRAM read loads the 4 latches (this is what latch-copy blits rely on)
        for (u8 p = 0; p < 4; p++) latch[p] = plane[p][o];
        if (gc[5] & 0x08) { // read mode 1: colour compare -> bit set where all enabled planes match
            u8 ref = gc[2], dc = gc[7], r = 0;
            for (u8 b = 0; b < 8; b++) {
                bool m = true;
                for (u8 p = 0; p < 4; p++)
                    if (dc & (1 << p)) { if (((latch[p] >> b) & 1) != ((ref >> p) & 1)) { m = false; break; } }
                if (m) r |= 1 << b;
            }
            return r;
        }
        return latch[plane_sel];
    }

    void mem_write(u32 addr, u8 val) {
        if (segmented_window()) {
            const u32 off = window_write_off() + (addr - 0xA0000);
            dispi.lfb_write(off, val);
            return;
        }
        u32 window = (gc[6] >> 2) & 3;
        u32 base = window == 2 ? 0x10000 : window == 3 ? 0x18000 : 0x00000;
        u32 off = addr - 0xA0000;
        if (window == 3 || window == 2) {
            if (off < base || off >= base + (window == 3 ? 0x8000 : 0x10000)) return;
            off -= base;
        }
        u8 mask = seq[2] & 0x0F;
        u32 o;
        if (chain4()) { // address bits 1:0 pick the plane; the map mask still gates it
            const u32 lin = plane_write_base() + (off & 0xFFFF);
            mask &= static_cast<u8>(1u << (lin & 3));
            o = (lin >> 2) % PLANE_SIZE;
        } else if (chain_odd_even()) {
            u8 p = off & 1;
            if (mask & (1 << p)) plane[p][(plane_write_base() + (off >> 1)) % PLANE_SIZE] = val;
            return;
        } else {
            o = (plane_write_base() + (off & 0xFFFF)) % PLANE_SIZE;
        }
        u8 wmode = gc[5] & 3;
        u8 bitmask = gc[8];
        u8 func = (gc[3] >> 3) & 3; // 0=copy 1=AND 2=OR 3=XOR (vs latch)
        u8 rot = gc[3] & 7;
        if (wmode == 1) { // latch -> plane (fast copy)
            for (u8 p = 0; p < 4; p++) if (mask & (1 << p)) plane[p][o] = latch[p];
            return;
        }
        for (u8 p = 0; p < 4; p++) {
            if (!(mask & (1 << p))) continue;
            u8 src;
            if (wmode == 0) {
                u8 d = static_cast<u8>((val >> rot) | (val << (8 - rot)));
                src = (gc[1] & (1 << p)) ? ((gc[0] >> p) & 1 ? 0xFF : 0x00) : d;
            } else if (wmode == 2) {
                src = (val >> p) & 1 ? 0xFF : 0x00;
            } else { // wmode 3: data ANDs the bit mask, set/reset supplies colour
                src = (gc[0] >> p) & 1 ? 0xFF : 0x00;
            }
            u8 bm = (wmode == 3) ? (bitmask & static_cast<u8>((val >> rot) | (val << (8 - rot)))) : bitmask;
            u8 alu = func == 1 ? (src & latch[p]) : func == 2 ? (src | latch[p]) : func == 3                                   ? (src ^ latch[p]) : src;
            plane[p][o] = (alu & bm) | (latch[p] & ~bm);
        }
    }

    void io_write(u16 port, u8 val) {
        switch (port) {
            case 0x3C0:
                if (!attr_flip) attr_idx = val & 0x1F;
                else attr[attr_idx] = val;
                attr_flip = !attr_flip;
                break;
            case 0x3C2: misc = val; break;
            // Only the indices a real VGA implements take writes (SEQ 0-4, GC 0-8, CRTC 0-18h).
            // Extended indices belong to specific SVGA chipsets, and every era driver detects its
            // chipset by writing one and seeing if it sticks.
            case 0x3C4: seq_idx = val; break;
            case 0x3C5: if (seq_idx <= 4) seq[seq_idx] = val; break;
            case 0x3C6:
                if (dac_arm >= 4) { dac_hidden = val; dac_arm = 0; apply_hidden_dac(); }
                else { dac_mask = val; dac_arm = 0; }
                break;
            case 0x3C7: dac_idx = val; dac_sub = 0; dac_state = 0; dac_arm = 0; break;
            case 0x3C8: dac_idx = val; dac_sub = 0; dac_state = 3; dac_arm = 0; break;
            case 0x3C9:
                dac_arm = 0;
                dac[(dac_idx * 3 + dac_sub) % 768] = val;
                if (++dac_sub == 3) { dac_sub = 0; dac_idx++; }
                break;
            case 0x3CE: gc_idx = val; break;
            case 0x3CF:
                if (gc_idx <= 8) gc[gc_idx] = val;
                if (gc_idx == 6) recompute_segment_window(); // GC6 bit 3 gates the segment window
                break;
            case 0x3B4:
            case 0x3D4: crtc_idx = val; break;
            case 0x3B5:
            case 0x3D5:
                if (crtc_idx <= 0x18) crtc[crtc_idx] = val;
                else if (et4000_crtc(crtc_idx)) {
                    crtc[crtc_idx] = val & et4000_crtc_mask(crtc_idx);
                    if (crtc_idx == 0x36) recompute_segment_window();
                }
                break;
            case 0x3CD: // ET4000 segment select
                seg_select = val;
                if (val) dispi.ensure_lfb(); // the driver sizes memory through this window
                recompute_segment_window();
                break;
            default: break;
        }
    }

    u8 io_read(u16 port) {
        switch (port) {
            case 0x3C0: return attr_idx;
            case 0x3C1: return attr[attr_idx];
            case 0x3C2: return 0x10; // input status 0: monitor present
            case 0x3C4: return seq_idx;
            case 0x3C5: return seq_idx <= 4 ? seq[seq_idx] : 0;
            case 0x3C6:
                if (dac_arm >= 4) { dac_arm = 0; return dac_hidden; }
                dac_arm++;
                return dac_mask;
            case 0x3C7: dac_arm = 0; return dac_state;
            case 0x3C9: {
                dac_arm = 0;
                u8 v = dac[(dac_idx * 3 + dac_sub) % 768];
                if (++dac_sub == 3) { dac_sub = 0; dac_idx++; }
                return v;
            }
            case 0x3CC: return misc;
            case 0x3CE: return gc_idx;
            case 0x3CF: return gc_idx <= 8 ? gc[gc_idx] : 0;
            case 0x3B4:
            case 0x3D4: return crtc_idx;
            case 0x3B5:
            case 0x3D5: return (crtc_idx <= 0x18 || et4000_crtc(crtc_idx)) ? crtc[crtc_idx] : 0;
            case 0x3CD: return seg_select;
            case 0x3BA:
            case 0x3DA: attr_flip = false; return 0x09; // vretrace + display-enable
            default: return 0xFF;
        }
    }

    // The display controller scans video memory directly: char = plane 0, attr = plane 1 at the
    // CRTC start address, independent of the gc[6] CPU memory-map window.
    void render_text(u8 *out, u32 stride, u32 width, u32 height, bool cursor_blink_on) const {
        const u32 cell_width = text_cell_width();
        const u32 font_height = text_font_height();
        const u32 columns = std::min(text_columns(), width / cell_width);
        const u32 row_pitch = static_cast<u32>(crtc[0x13]) * 2u;
        const bool line_graphics = (attr[0x10] & 0x04) != 0;
        u32 base = ((crtc[0x0C] << 8) | crtc[0x0D]) & 0xFFFF;
        const u32 cursor = ((crtc[0x0E] << 8) | crtc[0x0F]) & 0xFFFF;
        const u32 cursor_start = crtc[0x0A] & 0x1F;
        const u32 cursor_end = std::min<u32>(crtc[0x0B] & 0x1F, font_height - 1);
        // VGA: no cursor when the end line precedes the start line (the EGA splits it instead).
        const bool cursor_enabled = (crtc[0x0A] & 0x20) == 0 && cursor_start <= cursor_end;
        for (u32 row = 0; row * font_height < height; row++) {
            for (u32 col = 0; col < columns; col++) {
                u32 cell = (base + row * row_pitch + col) & 0xFFFF;
                u8 ch = plane[0][cell];
                u8 at = plane[1][cell];
                const u8 *glyph = &plane[2][ch * 32];
                u8 fg = at & 0x0F, bg = (at >> 4) & 7;
                for (u32 y = 0; y < font_height && row * font_height + y < height; y++) {
                    u8 bits = glyph[y];
                    u8 *line = out + (row * font_height + y) * stride + col * cell_width;
                    for (u32 x = 0; x < 8; x++) line[x] = (bits & (0x80 >> x)) ? fg : bg;
                    if (cell_width == 9)
                        line[8] = (line_graphics && ch >= 0xC0 && ch <= 0xDF)
                                      ? line[7] : bg;
                    const bool cursor_scanline = y >= cursor_start && y <= cursor_end;
                    if (cursor_blink_on && cursor_enabled && cell == cursor && cursor_scanline)
                        for (u32 x = 0; x < cell_width; x++) line[x] = fg;
                }
            }
        }
    }

    // DAC: 6-bit RGB
    void build_pal256(u32 *pal) const {
        for (i32 i = 0; i < 256; i++) {
            u8 r = dac[i * 3] & 0x3F, g = dac[i * 3 + 1] & 0x3F, b = dac[i * 3 + 2] & 0x3F;
            pal[i] = 0xFF000000u | ((b << 2 | b >> 4) << 16) | ((g << 2 | g >> 4) << 8) | (r << 2 | r >> 4);
        }
    }

    // 16-colour planar: one bit per plane per pixel, MSB first, mapped through the attribute
    // controller's palette to a DAC index.
    void render_gfx16(u8 *out, u32 stride, u32 w, u32 h) const {
        const u32 start = ((crtc[0x0C] << 8) | crtc[0x0D]) & 0xFFFF;
        const u32 pitch = crtc[0x13] ? crtc[0x13] * 2u : (w / 8);
        const u8 csel = attr[0x14];
        const bool p54 = (attr[0x10] & 0x80) != 0; // palette bits 5-4 come from the colour select
        for (u32 y = 0; y < h; y++) {
            for (u32 x = 0; x < w; x++) {
                const u32 off = (start + y * pitch + (x >> 3)) & 0xFFFF;
                const u8 bit = static_cast<u8>(7 - (x & 7));
                u8 idx = 0;
                for (u32 pl = 0; pl < 4; pl++)
                    idx |= static_cast<u8>(((plane[pl][off] >> bit) & 1) << pl);
                u8 pal = attr[idx] & 0x3F;
                if (p54) pal = static_cast<u8>((pal & 0x0F) | ((csel & 0x03) << 4));
                out[y * stride + x] = static_cast<u8>(pal | ((csel & 0x0C) << 4));
            }
        }
    }

    bool render_dispi_direct(u8 *out, u32 stride_px, u32 max_w, u32 max_h, u32 &out_w, u32 &out_h) const {
        if (!dispi.on() || dispi.lfb_empty()) return false;
        const u32 bytes = dispi.bypp();
        if (bytes < 2) return false;
        const u32 w = dispi.xres < max_w ? dispi.xres : max_w;
        const u32 h = dispi.yres < max_h ? dispi.yres : max_h;
        if (!w || !h) return false;
        const u32 src_pitch = dispi.pitch();
        const u32 dst_pitch = stride_px * bytes;
        const u32 base = dispi.off_y * src_pitch + dispi.off_x * bytes;
        for (u32 y = 0; y < h; y++) {
            const u64 src = static_cast<u64>(base) + static_cast<u64>(y) * src_pitch;
            if (src + static_cast<u64>(w) * bytes > dispi.lfb_size()) break;
            dispi.copy_lfb_out(out + static_cast<size_t>(y) * dst_pitch,
                               static_cast<u32>(src), static_cast<size_t>(w) * bytes);
        }
        out_w = w;
        out_h = h;
        return true;
    }

    bool render_dispi(u8 *out, u32 stride, u32 max_w, u32 max_h, u32 &out_w, u32 &out_h) const {
        if (!dispi.on() || dispi.bpp != 8 || dispi.lfb_empty()) return false;
        const u32 w = dispi.xres < max_w ? dispi.xres : max_w;
        const u32 h = dispi.yres < max_h ? dispi.yres : max_h;
        if (!w || !h) return false;
        const u32 pitch = dispi.pitch();
        const u32 base = dispi.off_y * pitch + dispi.off_x * dispi.bypp();
        for (u32 y = 0; y < h; y++) {
            const u64 src = static_cast<u64>(base) + static_cast<u64>(y) * pitch;
            if (src + w > dispi.lfb_size()) break;
            dispi.copy_lfb_out(out + static_cast<size_t>(y) * stride,
                               static_cast<u32>(src), w);
        }
        out_w = w;
        out_h = h;
        return true;
    }

    // mode 13h: 320x200x256 chained linear at A0000.
    void render_gfx13(u8 *out, u32 stride) const {
        bool ch4 = chain4();
        // the display controller scans from the CRTC start address; Mode-X double buffering
        // flips this between page 0 and page 1
        u32 start = ((crtc[0x0C] << 8) | crtc[0x0D]) & 0xFFFF;
        u32 pitch = crtc[0x13] ? crtc[0x13] * 2u : 80u; // offset register -> bytes per scanline
        for (u32 y = 0; y < 400; y++) {
            u32 sy = y / 2;
            for (u32 x = 0; x < 720; x++) {
                if (x < 40 || x >= 40 + 640) { out[y * stride + x] = 0; continue; }
                u32 sx = (x - 40) / 2;
                u8 px;
                if (ch4) {
                    u32 lin = sy * 320 + sx; // chain4: linear px n at plane[n&3][n>>2]
                    px = plane[lin & 3][(start + (lin >> 2)) & 0xFFFF];
                } else {
                    // unchained/Mode-X: px(x,y) at plane[x&3][start + y*pitch + x/4]
                    px = plane[sx & 3][(start + sy * pitch + (sx >> 2)) & 0xFFFF];
                }
                out[y * stride + x] = px;
            }
        }
    }
};

} // namespace PC
