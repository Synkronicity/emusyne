#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <span>
#include <vector>

#include "system/pc/pc_geforce3.h"

namespace {

void require(bool condition, const char *message) {
    if (condition) return;
    std::fprintf(stderr, "PC GeForce 3 card failed: %s\n", message);
    std::exit(1);
}

// A 64 KiB option ROM image: signature, a recognizable body and a subsystem
// id at 54h for the standalone-card strap.
std::vector<u8> test_vbios() {
    std::vector<u8> rom(64u << 10);
    for (size_t i = 0; i < rom.size(); ++i) rom[i] = static_cast<u8>(i * 7);
    rom[0] = 0x55; rom[1] = 0xaa;
    rom[0x54] = 0x43; rom[0x55] = 0x10; rom[0x56] = 0x34; rom[0x57] = 0x12;
    return rom;
}

u32 mmio32(PC::geforce3 &card, u32 offset) {
    u32 value = 0;
    require(card.mmio_read(offset, 4, value), "modelled BAR0 register answers");
    return value;
}

void crtc_write(PC::geforce3 &card, u8 index, u8 value) {
    card.vga_port_write(0x3d4, index);
    card.vga_port_write(0x3d5, value);
}

u8 crtc_read(PC::geforce3 &card, u8 index) {
    card.vga_port_write(0x3d4, index);
    return card.vga_port_read(0x3d5);
}

// The card's legacy VGA side over a board VGA core.
void vga_side(std::span<const u8> rom) {
    auto vga = std::make_unique<PC::VGA>();
    PC::geforce3 card({}, rom);
    card.vga = vga.get();
    require(!card.vga_decodes(false), "legacy decode waits for the command register");
    card.config_write(0x04, 0x0003, 0xffff);
    require(card.vga_decodes(false) && card.vga_decodes(true), "I/O and memory decode enable the VGA side");
    require(mmio32(card, 0x101000) == PC::geforce3::ti500_straps, "PSTRAPS reads the board's strap resistors");

    // Standard indices stay with the board core; the extended file is locked
    // until 57h reaches 1Fh.
    crtc_write(card, 0x13, 0x50);
    require(vga->crtc[0x13] == 0x50 && crtc_read(card, 0x13) == 0x50, "standard CRTC indices use the board VGA core");
    crtc_write(card, 0x28, 0x03);
    require(card.crtc_ext(0x28) == 0 && crtc_read(card, 0x28) == 0, "locked extended CRTC drops writes, reads empty");
    crtc_write(card, 0x1f, 0x57);
    require(crtc_read(card, 0x1f) == 3, "57h unlocks the extended CRTC");

    // Beam timing and the pixel mask.
    card.input_status1 = [](void *) -> u8 { return 0x08; };
    vga->attr_flip = true;
    require(card.vga_port_read(0x3da) == 0x08 && !vga->attr_flip, "Input Status 1 comes from the board and resets 3C0");
    card.vga_port_write(0x3c6, 0xf0);
    for (int i = 0; i < 5; ++i)
        require(card.vga_port_read(0x3c6) == 0xf0, "3C6 stays a plain pixel mask with no hidden DAC register");

    // DDC with no monitor: the open-drain lines read back as driven.
    crtc_write(card, 0x3f, 0x31);
    require(crtc_read(card, 0x3e) == 0x0c, "a released DDC bus reads SCL and SDA high");
    crtc_write(card, 0x3f, 0x21);
    require(crtc_read(card, 0x3e) == 0x04, "SDA driven low reads low with nothing else on the bus");
    crtc_write(card, 0x3e, 0xff);
    require(crtc_read(card, 0x3e) == 0x04, "the sense register ignores writes");

    // Real-mode access through CR38 and 3D0h.
    u32 value = 0;
    require(!card.rma_read(0x3d0, 4, value), "RMA is closed while CR38 bit 0 is clear");
    crtc_write(card, 0x38, 0x01);
    require(card.rma_read(0x3d0, 4, value) && value == 0x2b16d065, "RMA register 0 is the signature");
    crtc_write(card, 0x38, 0x03);
    require(card.rma_write(0x3d0, 4, 0), "RMA register 1 takes the address");
    crtc_write(card, 0x38, 0x05);
    require(card.rma_read(0x3d0, 4, value) && value == 0x020200a3, "RMA DATA reads PMC_BOOT_0 through BAR0");
    crtc_write(card, 0x38, 0x03);
    card.rma_write(0x3d0, 2, 0x1000);
    card.rma_write(0x3d2, 2, 0x8000);
    require(card.rma_read(0x3d0, 4, value) && value == 0x80001000, "16-bit halves assemble a VRAM address");
    crtc_write(card, 0x38, 0x07);
    card.rma_write(0x3d0, 4, 0xdeadbeef);
    require(card.vram_read(0x1000, 4) == 0xdeadbeef, "a dword write through DATA_PARTIAL commits at once");
    card.rma_write(0x3d0, 2, 0x5555);
    require(card.vram_read(0x1000, 4) == 0xdeadbeef, "a low-half write only fills the latch");
    card.rma_write(0x3d2, 2, 0x6666);
    require(card.vram_read(0x1000, 4) == 0x66665555, "the high-half write commits the latch as one dword");
    crtc_write(card, 0x38, 0x05);
    require(card.rma_read(0x3d2, 2, value) && value == 0x6666, "a high-half read performs the access");
    card.vram_write(0x1000, 4, 0);
    require(card.rma_read(0x3d0, 2, value) && value == 0x5555, "the low half then reads the latch");
    crtc_write(card, 0x38, 0x03);
    card.rma_write(0x3d0, 4, 0x80000000u | (64u << 20) | 0x1000);
    crtc_write(card, 0x38, 0x05);
    card.vram_write(0x1000, 4, 0x13572468);
    require(card.rma_read(0x3d0, 4, value) && value == 0x13572468, "VRAM offsets alias modulo the installed memory");
    crtc_write(card, 0x38, 0x00);

    // Direct-colour modes bank A0000 onto VRAM through CR1D, or onto RAMIN
    // with CR1C bit 7.
    crtc_write(card, 0x28, 0x03);
    crtc_write(card, 0x1d, 0x02);
    card.vga_mem_write(0xa0010, 0x5a);
    require(card.vram[0x10010] == 0x5a && card.vga_mem_read(0xa0010) == 0x5a, "CR1D selects a 32 KiB bank");
    require(card.vga_mem_read(0xb8000) == 0xff, "B0000-BFFFF is closed in direct-colour modes");
    crtc_write(card, 0x1c, 0x80);
    card.vga_mem_write(0xa0000, 0x77);
    require(card.vram[card.gpu.instance_address(0)] == 0x77, "CR1C bit 7 aims the window at RAMIN");
    crtc_write(card, 0x1c, 0x00);

    // BAR0 aliases: PRMCIO carries the CRTC ports, PRMVGA the A0000 window.
    require(card.mmio_write(0x6013d4, 2, 0x5a1d) && card.crtc_ext(0x1d) == 0x5a, "a word at PRMCIO 3D4h is index then data");
    crtc_write(card, 0x1d, 0x02);
    require(card.mmio_read(0x0a0010, 1, value) && value == 0x5a, "PRMVGA reads the banked window");

    // 640x480 at 32 bpp: CR01/CR12/CR07 give the size, CR13 with CR19 bits
    // 7:5 the pitch in 8-byte units, CR0C/0D the start in 4-byte units.
    crtc_write(card, 0x01, 0x4f);
    crtc_write(card, 0x12, 0xdf);
    crtc_write(card, 0x07, 0x02);
    crtc_write(card, 0x09, 0x00);
    crtc_write(card, 0x13, 0x40);
    crtc_write(card, 0x19, 0x20);
    crtc_write(card, 0x0c, 0x00);
    crtc_write(card, 0x0d, 0x10);
    const auto mode = card.scanout_state();
    require(mode.width == 640 && mode.height == 480 && mode.bpp == 32 && mode.pitch == 2560 && mode.start == 0x40,
            "extended CRTC geometry");
    std::vector<u8> frame(1024u * 768u * 4u);
    u32 width = 0, height = 0, bpp = 0;
    card.vram_write(0x40, 4, 0x00ff8040);
    card.vram_write(0x40 + 2560, 4, 0x00112233);
    // Direct colour goes through the DAC's colour table; the driver loads a linear ramp with the
    // mode (six-bit here, the DAC's default width).
    const auto load_table = [&](auto entry) {
        card.mmio_write(0x6813c8, 1, 0);
        for (u32 i = 0; i < 256; ++i)
            for (u32 c = 0; c < 3; ++c) card.mmio_write(0x6813c9, 1, entry(i));
    };
    load_table([](u32 i) { return i >> 2; });
    require(card.render_scanout(frame.data(), 1024, 1024, 768, width, height, bpp) &&
            width == 640 && height == 480 && bpp == 32 &&
            frame[0] == 0x40 && frame[1] == 0x80 && frame[2] == 0xff &&
            frame[1024 * 4] == 0x33 && frame[1024 * 4 + 2] == 0x11, "scanout copies rows from the CRTC start at the pitch");
    // An 8-bit DAC (PRAMDAC GENERAL_CONTROL bit 20) with an inverted ramp, as a gamma control
    // would load one: each component looks up its channel.
    const u32 general = card.gpu.general_control;
    card.mmio_write(0x680600, 4, general | 1u << 20);
    load_table([](u32 i) { return 255 - i; });
    require(card.render_scanout(frame.data(), 1024, 1024, 768, width, height, bpp) && bpp == 32 &&
            frame[0] == 0xbf && frame[1] == 0x7f && frame[2] == 0x00 && frame[1024 * 4] == 0xcc,
            "direct colour through the DAC's colour table");
    card.mmio_write(0x680600, 4, general);
    load_table([](u32 i) { return i >> 2; });
    // The hardware cursor: a 32x32 A1R5G5B5 image at PCRTC's cursor address, its corner at
    // PRAMDAC's position. Alpha pixels are opaque, a colour without alpha inverts, zero shows through.
    card.vram_write(0x40 + 2 * 2560 + 6 * 4, 4, 0x00123456);
    card.vram_write(0x40 + 2 * 2560 + 7 * 4, 4, 0x00654321);
    card.vram_write(0x200000, 2, 0xfc00);
    card.vram_write(0x200002, 2, 0x7fff);
    require(card.mmio_write(0x60080c, 4, 0x200000) && card.mmio_write(0x600810, 4, 0x02000100) &&
            card.mmio_write(0x680300, 4, 2u << 16 | 5), "cursor address, config and position");
    crtc_write(card, 0x31, 0x01);
    require(card.render_scanout(frame.data(), 1024, 1024, 768, width, height, bpp), "scanout with the cursor");
    const auto pixel = [&](u32 x, u32 y) {
        u32 value;
        std::memcpy(&value, &frame[(y * 1024 + x) * 4], 4);
        return value;
    };
    require(pixel(5, 2) == 0x00ff0000 && pixel(6, 2) == (0x00123456 ^ 0xffffff) && pixel(7, 2) == 0x00654321,
            "cursor pixels: opaque, inverting, transparent");
    crtc_write(card, 0x31, 0x00);
    crtc_write(card, 0x28, 0x02);
    require(card.render_scanout(frame.data(), 1024, 1024, 768, width, height, bpp) && bpp == 15,
            "16-bit depth is 5-5-5 until the DAC selects 5-6-5");
    require(card.mmio_write(0x680600, 4, 1u << 12), "PRAMDAC general control accepts ALT_MODE_SEL");
    require(card.render_scanout(frame.data(), 1024, 1024, 768, width, height, bpp) && bpp == 16,
            "ALT_MODE_SEL selects 5-6-5");
    crtc_write(card, 0x28, 0x00);
    require(!card.render_scanout(frame.data(), 1024, 1024, 768, width, height, bpp),
            "standard VGA modes belong to the board renderers");
}

} // namespace

int main() {
    const auto rom = test_vbios();
    PC::geforce3 card({}, rom);

    // Identity: the Ti 500 straps select device 0202h; revision and PMC ID
    // both carry the A3 stepping.
    require(card.config_read(0x00) == 0x020210de, "vendor 10DE, device 0202 (GeForce3 Ti 500)");
    require(((PC::geforce3::ti500_straps >> 2) & 0xf) == 10, "straps select the VBIOS's Ti 500 RAM config");
    require(card.config_read(0x08) == 0x030000a3, "VGA class code with revision A3");
    require(card.config_read(0x2c) == 0x12341043, "standalone strap loads the subsystem id from ROM 54h");
    card.config_write(0x40, 0x0000abcd, 0x0000ffff);
    require(card.config_read(0x2c) == 0x1234abcd, "40h is the subsystem write alias");

    // BAR sizing probes read back the size masks.
    card.config_write(0x10, 0xffffffff, 0xffffffff);
    card.config_write(0x14, 0xffffffff, 0xffffffff);
    card.config_write(0x18, 0xffffffff, 0xffffffff);
    card.config_write(0x30, 0xfffffffe, 0xffffffff);
    require(card.config_read(0x10) == 0xff000000, "BAR0 is 16 MiB non-prefetchable memory");
    require(card.config_read(0x14) == 0xf8000008, "BAR1 is 128 MiB prefetchable per straps");
    require(card.config_read(0x18) == 0xfff80008, "BAR2 is 512 KiB prefetchable");
    require(card.config_read(0x30) == 0xffff0000, "ROM BAR sizes to the 64 KiB image, disabled");

    // AGP 2.0: 4x/2x/1x, sideband and fast writes unless strapped off.
    require(card.config_read(0x44) == 0x00200002, "AGP 2.0 capability at 44h");
    require(card.agp_status() == 0x1f000217, "default straps offer 4x, SBA and FW");
    PC::geforce3 limited({PC::geforce3::ti500_straps | 0xe00u, 64u << 20}, rom);
    require(limited.agp_status() == 0x1f000003, "straps 9-11 withdraw 4x, SBA and FW");
    card.config_write(0x4c, 0x1f000302, 0xffffffff);
    require(card.config_read(0x4c) == 0x1f000302, "master AGP command retains depth, SBA, enable and rate");

    // Decode only with memory space enabled.
    card.config_write(0x10, 0xe0000000, 0xffffffff);
    card.config_write(0x14, 0xd0000000, 0xffffffff);
    card.config_write(0x30, 0xc0000001, 0xffffffff);
    u32 offset = 0;
    require(!card.mmio_offset(0xe0000000, 4, offset), "BAR0 silent while memory decode is off");
    card.config_write(0x04, 0x0002, 0xffff);
    require(card.mmio_offset(0xe0000010, 4, offset) && offset == 0x10, "BAR0 decodes once enabled");

    // Engine registers come from the shared Kelvin core.
    require(mmio32(card, 0x000000) == 0x020200a3, "PMC_BOOT_0 is NV20 A3 with device bits 2");
    require(mmio32(card, 0x10020c) == 64u << 20, "PFB reports the installed 64 MiB");

    // PRAMIN reverses 64-byte chunks from the end of VRAM.
    require(card.mmio_write(0x700000, 4, 0x11223344) && card.mmio_write(0x700040, 4, 0x55667788),
            "PRAMIN accepts stores");
    const size_t top = card.vram.size();
    require(card.vram[top - 64] == 0x44 && card.vram[top - 61] == 0x11 &&
            card.vram[top - 128] == 0x88 && card.vram[top - 125] == 0x55,
            "PRAMIN offsets 0 and 40h land in the last and second-last VRAM chunks");

    // The ROM aperture and PROM show the EEPROM until the shadow is enabled;
    // then the aperture reads the copy at RAMIN 0 and PROM goes quiet.
    require(card.rom_offset(0xc0000000, 1, offset) && card.rom_read(offset) == 0x55,
            "ROM BAR reads the VBIOS signature");
    require(mmio32(card, 0x300054) == 0x12341043, "PROM mirrors the EEPROM image");
    card.config_write(0x50, 1, 0xff);
    require(card.rom_read(0) == 0x44 && card.rom_read(3) == 0x11, "shadowed ROM reads RAMIN offset 0");
    require(mmio32(card, 0x300000) == 0, "PROM is disconnected while shadowed");

    // PBUS mirrors PCI configuration in BAR0.
    require(mmio32(card, 0x001800) == card.config_read(0x00), "PBUS 1800h mirrors the PCI header");
    require(card.mmio_write(0x001840, 4, 0x56785678) && card.config_read(0x2c) == 0x56785678,
            "PBUS writes reach the subsystem alias");

    // BAR1 is larger than VRAM; its upper half aliases the installed memory.
    require(card.vram_offset(0xd0000100, 4, offset) && offset == 0x100, "BAR1 maps VRAM");
    card.vram_write(offset, 4, 0xcafef00d);
    require(card.vram_offset(0xd4000100, 4, offset) && offset == 0x100 &&
            card.vram_read(offset, 4) == 0xcafef00d, "BAR1 above 64 MiB aliases VRAM");

    vga_side(rom);

    std::puts("PC GeForce 3 card: all checks passed");
    return 0;
}
