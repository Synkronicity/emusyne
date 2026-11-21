// The fitted GeForce3 through the production PC bus: legacy VGA routing across the BX6's AGP
// bridge, and a machine built from the catalogue loading its VBIOS into the card and its system
// BIOS into the board's flash part. No ROM or disk images.
#include "el1_host.h"
#include "pc_el1.h"
#include "helpers/buf.h"
#include "helpers/hardware_configuration.h"
#include "system/pc/pc_bus.h"
#include "system/pc/pc_catalog.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"

#include <cstdio>
#include <memory>
#include <string_view>
#include <thread>
#include <vector>

namespace {
// A 64 KiB option ROM: signature, a subsystem id at 54h for the standalone-card strap, and the
// PCI data structure a system BIOS matches against the function (vendor 10DE, device 0202).
std::vector<u8> test_vbios() {
    std::vector<u8> rom(64u << 10);
    for (size_t i = 0; i < rom.size(); ++i) rom[i] = static_cast<u8>(i * 7);
    rom[0] = 0x55; rom[1] = 0xaa;
    rom[0x18] = 0x00; rom[0x19] = 0x01;
    rom[0x54] = 0x43; rom[0x55] = 0x10; rom[0x56] = 0x34; rom[0x57] = 0x12;
    rom[0x100] = 'P'; rom[0x101] = 'C'; rom[0x102] = 'I'; rom[0x103] = 'R';
    rom[0x104] = 0xde; rom[0x105] = 0x10; rom[0x106] = 0x02; rom[0x107] = 0x02;
    return rom;
}

// The catalogue's BX6 with the GeForce3, on the cached interpreter.
bool geforce3_config(system_config &config) {
    const configuration_assignment choices[]{
        {.field_id = "cpu", .value = make_choice_value("pentium_2")},
        {.field_id = "cpu_mhz", .value = make_choice_value("300_mhz")},
        {.field_id = "board", .value = make_choice_value("bx6")},
        {.field_id = "bios", .value = make_choice_value("bx6")},
        {.field_id = "ram", .value = make_choice_value("64_mb")},
        {.field_id = "video", .value = make_choice_value("geforce3_ti500")},
    };
    machine_construction_request request;
    configuration_error error;
    if (!make_machine_construction_request(get_hardware_catalog(), {"pc"}, {"pc.lle"}, choices,
                                           request, error) ||
        !pc_system_config_from_request(request, config, error)) {
        std::fprintf(stderr, "EL1 GeForce3: %s\n", error.message.c_str());
        return false;
    }
    config.pc_execution.native = false;
    return true;
}

struct fixture {
    PC::core &pc;
    unsigned checks{}, failures{};

    void check(bool condition, const char *description) {
        ++checks;
        if (!condition) {
            ++failures;
            std::fprintf(stderr, "EL1 GeForce3: %s\n", description);
        }
    }

    void crtc(u8 index, u8 value) {
        pc.io_write8(0x3d4, index);
        pc.io_write8(0x3d5, value);
    }

    // BCTRL VGA_EN routes the legacy ranges to the card, NBXCFG MDAP keeps the MDA subset on
    // PCI, the card's own decode enables gate it, and the DISPI ports left with the ISA adapter.
    void run_bus() {
        auto &card = *pc.agp_card;
        check(card.vga == &pc.vga, "the fitted card takes the board VGA core");
        card.config_write(0x04, 0x0003, 0xffff);
        pc.bx6.agp[0x3e] = 0x80; // BCTRL reset value: VGA_EN clear
        pc.io_write8(0x3d4, 0x13);
        check(pc.io_read8(0x3d4) == 0xff, "legacy ports stay on PCI until the bridge sets VGA_EN");
        pc.bx6.agp[0x3e] = 0x88;
        crtc(0x13, 0x50);
        check(pc.vga.crtc[0x13] == 0x50 && pc.io_read8(0x3d5) == 0x50, "VGA_EN routes the CRTC ports to the card");
        crtc(0x1f, 0x57);
        crtc(0x38, 0x01);
        check(pc.io_read32(0x3d0) == 0x2b16d065u, "a dword read at 3D0h reaches the RMA signature");
        crtc(0x38, 0x00);
        crtc(0x28, 0x03);
        crtc(0x1d, 0x01);
        pc.mem_write8(0xa0004, 0xa5);
        check(card.vram[0x8004] == 0xa5 && pc.mem_read8(0xa0004) == 0xa5, "A0000 reaches the banked VRAM window");
        check(pc.io_read8(0x3b4) == 0x1d, "the monochrome CRTC index port reaches the card");
        pc.bx6.host[0x50] = 0x20; // NBXCFG MDAP
        check(pc.io_read8(0x3b4) == 0xff && pc.io_read8(0x3d4) == 0x1d, "MDAP keeps only the MDA ports on PCI");
        pc.bx6.host[0x50] = 0x00;
        card.config_write(0x04, 0x0000, 0xffff);
        check(pc.mem_read8(0xa0004) == 0xff && pc.io_read8(0x3d4) == 0xff, "the card's decode enables gate legacy cycles");
        check(pc.io_read16(0x1ce) == 0xffff, "no ISA adapter, so no DISPI index port");
    }
};

int payload(void *opaque) {
    auto &test = *static_cast<fixture *>(opaque);
    test.run_bus();
    std::printf("EL1 GeForce3 bus checks=%u failures=%u\n", test.checks, test.failures);
    return test.failures ? 1 : 0;
}

int run_bus() {
    system_config config;
    if (!geforce3_config(config)) return 2;
    auto pc = std::make_unique<PC::core>(config);
    pc->reset();
    if (!pc->agp_card || !pc->host_mmu_enabled || !el1::install_pc_memory()) return 3;
    fixture test{*pc};
    X86::host_mmu::flush();
    const int result = el1::enter(payload, &test);
    const bool clean = el1::shutdown();
    el1::remove_pc_memory();
    return clean ? result : 4;
}

// Host side only: construction fits the card, and load_BIOS hands the NVIDIA ROM to its ROM BAR
// instead of the ISA adapter.
int run_catalog() {
    system_config config;
    if (!geforce3_config(config)) return 2;
    auto pc = std::make_unique<PC::core>(config);
    fixture test{*pc};
    test.check(pc->agp_card && pc->agp_card->vga == &pc->vga, "the catalogue's BX6 with the GeForce3 fits the card");
    if (!pc->agp_card) return 1;
    const std::vector<u8> award(128u << 10, 0xff);
    const std::vector<u8> vbios = test_vbios();
    multi_file_set firmware;
    firmware.add_from_buf("BX6_EG.BIN", "", award.data(), award.size());
    firmware.add_from_buf("Leadtek.3Ti500.64.011105_AGP.bin", "", vbios.data(), vbios.size());
    pc->load_BIOS(firmware);
    const auto &rom = pc->agp_card->rom;
    test.check(rom.size() == vbios.size() && rom[0x100] == 'P' && rom[0x104] == 0xde,
               "load_BIOS hands the NVIDIA ROM to the card");
    test.check(pc->vga.rom_size == 0, "the replaced ISA adapter gets no ROM");
    test.check(pc->agp_card->config_read(0x2c) == 0x12341043, "the machine reset loads the subsystem id from it");

    // The BIOS part is the BX6's SST29EE010, and the PIIX4E passes it writes only once XBCS
    // allows them. Commands go through the top-of-4GB alias, which reaches no RAM.
    const auto software_id = [&] {
        pc->mem_write8(0xfffe5555, 0xaa);
        pc->mem_write8(0xfffe2aaa, 0x55);
        pc->mem_write8(0xfffe5555, 0x90);
    };
    software_id();
    test.check(pc->mem_read8(0xfffe0000) == 0xff, "XBCS write-protects the BIOS part");
    pc->bx6.isa[0x4e] |= 0x04;
    software_id();
    test.check(pc->mem_read8(0xfffe0000) == 0xbf && pc->mem_read8(0xfffe0001) == 0x07 &&
               pc->mem_read8(0xe0000) == 0xbf, "Software ID reads the SST29EE010 through both aliases");
    pc->mem_write8(0xfffe0000, 0xf0);
    test.check(pc->mem_read8(0xe0001) == 0xff, "F0 returns the part to its array");
    test.check(pc->opt_rom_size == 0 && pc->mem_read8(0xc8000) == 0xff, "the BX6 carries no SHFS adapter ROM");
    std::printf("EL1 GeForce3 catalogue checks=%u failures=%u\n", test.checks, test.failures);
    return test.failures ? 1 : 0;
}
} // namespace

int main(int argc, char **argv) {
    const bool catalog = argc == 2 && std::string_view(argv[1]) == "catalog";
    if (argc > 2 || (argc == 2 && !catalog)) {
        std::fprintf(stderr, "usage: el1-pc-geforce3-tests [catalog]\n");
        return 2;
    }
    if (!el1::prepare_pc_memory()) return 3;
    int result = 1;
    std::thread worker([&] { result = catalog ? run_catalog() : run_bus(); });
    worker.join();
    return result;
}
