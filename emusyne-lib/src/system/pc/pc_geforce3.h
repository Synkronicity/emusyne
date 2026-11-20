#pragma once

#include <cstdio>
#include <span>
#include <vector>

#include "helpers/int.h"
#include "component/gpu/nvxx/nvxx.h"
#include "pc_vga.h"

namespace PC {

// AGP GeForce 3 (NV20) card: the Kelvin core shared with the Xbox NV2A.
struct geforce3 {
    // Strap resistors sampled at reset, envytools PSTRAPS, NV4-NV40 set 0. The default matches
    // the Leadtek GeForce3 Ti 500 64 MiB board, VBIOS 3.20.00.19.00, PCIR device 0202,
    // subsystem 107D:2863: standalone card with ROM, AGP with 4x/SBA/FW, 128 MiB BAR1, 16 MiB
    // BAR0. RAM config (bits 5:2) is 10: the ROM's init scripts give that entry alone the Ti
    // 500's 240 MHz core clock and its faster memory timings.
    static constexpr u32 ti500_straps = 0x000161ab;
    struct profile {
        u32 straps{ti500_straps};
        u32 vram_bytes{64u << 20};
    };
    geforce3(const profile &card, std::span<const u8> vbios);
    ~geforce3();
    geforce3(const geforce3 &) = delete;
    geforce3 &operator=(const geforce3 &) = delete;
    void load_vbios(std::span<const u8> vbios);

    const u32 straps;
    std::vector<u8> vram;
    std::vector<u8> rom;
    NVxx::core gpu;

    // PCI type-0 header and NV configuration registers.
    struct pci_state {
        u16 command{};
        u8 cache_line{}, latency{}, interrupt_line{};
        u32 bar0{}, bar1{}, bar2{}, rom_bar{};
        u32 subsystem{};
        u32 agp_command{};
        u8 rom_shadow{}, vga_enable{1}, power_state{};
    } pci;

    void reset();
    [[nodiscard]] u16 device_id() const { return static_cast<u16>(0x0200 | ((straps >> 12) & 3)); }
    [[nodiscard]] u32 bar0_bytes() const { return straps & (1u << 18) ? 128u << 20 : 16u << 20; }
    [[nodiscard]] u32 bar1_bytes() const { return (64u << 20) << ((straps >> 16) & 3); }
    static constexpr u32 bar2_bytes = 512u << 10;
    [[nodiscard]] u32 agp_status() const;
    u32 config_read(u8 reg) const;
    void config_write(u8 reg, u32 value, u32 mask);

    bool mmio_offset(u32 address, u32 width, u32 &offset) const;
    bool vram_offset(u32 address, u32 width, u32 &offset) const;
    bool rom_offset(u32 address, u32 width, u32 &offset) const;

    // BAR0: engine registers, PRAMIN, PROM and the PBUS configuration mirror.
    bool mmio_read(u32 offset, u8 width, u32 &value) { return (this->*mmio_read_handler)(offset, width, value); }
    bool mmio_write(u32 offset, u8 width, u32 value) { return (this->*mmio_write_handler)(offset, width, value); }
    u32 vram_read(u32 offset, u8 width) const;
    void vram_write(u32 offset, u8 width, u32 value) { (this->*vram_write_handler)(offset, width, value); }
    u8 rom_read(u32 offset) const;
    [[nodiscard]] bool irq() const { return gpu.irq(); }
    // Legacy VGA side. The card adds the NV extended CRTC file, 19h and up, unlocked by 57h in
    // 1Fh; real-mode register access through CR38 and ports 3D0-3D3; the BAR0 aliases of the VGA
    // ports and memory; and the direct-colour modes CR28 selects.
    VGA *vga{};
    void *board{};
    u8 (*input_status1)(void *board){};
    u32 (*scanline)(void *board){};
    // PTIMER counts the card's own clock: the driver times its delays by polling it.
    u64 (*clock_ns)(void *board){};
    const u8 *(*system_memory)(void *board, u32 physical, u32 size){};
    bool (*system_write)(void *board, u32 physical, const void *data, u32 size){};
    // The card's interrupt: PMC_INTR under its enable; the board routes INTA.
    void (*irq_changed)(void *board){};
    void (*wake)(void *board, u64 ns){};
    static constexpr u64 renderer_poll_ns = 50'000;
    void poll();
    // A frame's vertical blank: PCRTC latches it, interrupting if the driver enabled it.
    void vblank();
    void set_trace(std::FILE *file);
    // Legacy cycles reach the VGA side with the card's I/O or memory decode
    // enabled and the NV VGA-decode bit (config 54h) set.
    [[nodiscard]] bool vga_decodes(bool memory) const {
        return vga && (pci.command & (memory ? 2 : 1)) && (pci.vga_enable & 1);
    }
    u8 vga_port_read(u16 port);
    void vga_port_write(u16 port, u8 value);
    u8 vga_mem_read(u32 address);
    void vga_mem_write(u32 address, u8 value);
    [[nodiscard]] u8 crtc_ext(u8 index) const { return gpu.prmcio.extended[index]; }
    [[nodiscard]] bool rma_enabled() const { return crtc_ext(0x38) & 1; }
    bool rma_read(u16 port, u8 width, u32 &value);
    bool rma_write(u16 port, u8 width, u32 value);
    using scanout = NVxx::scanout_geometry;
    [[nodiscard]] bool extended_mode() const { return (crtc_ext(0x28) & 3) != 0; }
    [[nodiscard]] scanout scanout_state() const;
    bool render_scanout(u8 *out, u32 stride_px, u32 max_w, u32 max_h,
                        u32 &width, u32 &height, u32 &bpp) const;
    void build_palette(u32 *pal) const;

    struct unsupported_access { u32 offset{}, value{}; u8 width{}; bool write{}; };
    std::vector<unsupported_access> unsupported;
    void note_unsupported(u32 offset, u32 value, u8 width, bool write);

private:
    void draw_cursor(u8 *out, u32 stride_px, u32 width, u32 height, const scanout &s) const;
    void apply_colour_table(u8 *out, u32 stride_px, u32 width, u32 height, u32 &bpp, bool dac8) const;
    void bind_port();
    void advance_timer();
    bool bar0_read(u32 offset, u8 width, u32 &value);
    bool bar0_write(u32 offset, u8 width, u32 value);
    bool own_window_write(u32 address, const void *data, u32 size);
    struct trace_record {
        char direction{};
        u8 width{};
        bool answered{};
        u32 offset{}, value{};
        u64 repeats{};
        bool operator==(const trace_record &o) const {
            return direction == o.direction && width == o.width && answered == o.answered &&
                   offset == o.offset && value == o.value;
        }
    };
    std::FILE *trace{};
    trace_record trace_last{};
    // set_trace swaps in the traced handlers.
    template<bool traced> bool mmio_read_as(u32 offset, u8 width, u32 &value);
    template<bool traced> bool mmio_write_as(u32 offset, u8 width, u32 value);
    template<bool traced> void vram_write_as(u32 offset, u8 width, u32 value);
    bool (geforce3::*mmio_read_handler)(u32, u8, u32 &){&geforce3::mmio_read_as<false>};
    bool (geforce3::*mmio_write_handler)(u32, u8, u32){&geforce3::mmio_write_as<false>};
    void (geforce3::*vram_write_handler)(u32, u8, u32){&geforce3::vram_write_as<false>};
    void trace_access(char direction, u32 offset, u8 width, u32 value, bool answered);
    void trace_flush();
    static i32 vga_alias_port(u32 offset);
    u32 rma_data_read();
    void rma_data_write(u32 value);
    u32 rma_address{}, rma_data{};
};

}
