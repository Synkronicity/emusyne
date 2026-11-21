// Guest-visible PIIX4E power management through the production PC I/O bus.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"

#include <cstdio>
#include <memory>
#include <string_view>
#include <thread>

namespace {
constexpr u8 pm_device = 7, pm_function = 3;
constexpr u16 first_base = 0x580, second_base = 0x6c0;

struct fixture {
    PC::core &pc;
    bool bx6;
    unsigned checks{}, failures{};

    void check(bool condition, const char *description) {
        ++checks;
        if (!condition) {
            ++failures;
            std::fprintf(stderr, "EL1 BX6 power %s: %s\n", bx6 ? "BX6" : "compatible",
                         description);
        }
    }

    void select_pci(u8 device, u8 function, u8 register_index) {
        pc.io_write32(0xcf8, 0x80000000u | (u32{device} << 11) |
                                   (u32{function} << 8) | (register_index & 0xfcu));
    }

    void pci_write(u8 register_index, u8 value) {
        select_pci(pm_device, pm_function, register_index);
        pc.io_write8(static_cast<u16>(0xcfc + (register_index & 3)), value);
    }

    u8 pci_read(u8 register_index) {
        select_pci(pm_device, pm_function, register_index);
        return pc.io_read8(static_cast<u16>(0xcfc + (register_index & 3)));
    }

    void base(u16 requested) {
        pci_write(0x40, static_cast<u8>(requested | 0x3f));
        pci_write(0x41, static_cast<u8>(requested >> 8));
        pci_write(0x42, 0xff);
        pci_write(0x43, 0xff);
    }

    void enable(u16 requested) {
        base(requested);
        pci_write(0x80, 1); // PMIOSE, independent of the function's PCI IOSE bit.
    }

    void fresh() {
        pc.reset();
        check(!pc.guest_power_off, "reset clears the previous power-off request");
    }

    void check_timer() {
        constexpr u32 pm_hz = 3'579'545;
        check(pc.clock.dynamic_cpu && pc.clock.timing_hz() == PC::CLOCK::BOARD_HZ,
              "PM timer uses a fixed board clock with variable CPU frequency");
        const auto at_second = [&](u64 second) {
            pc.clock.master_cycles = second * PC::CLOCK::BOARD_HZ;
            pc.clock.cpu_cycles = pc.clock.cpu_target_at(pc.clock.master_cycles);
        };
        at_second(1);
        pc.clock.set_effective_cpu_hz(75'000'000);
        check(pc.io_read32(first_base + 8) == pm_hz,
              "one board second produces exactly 3,579,545 PM timer ticks at 75 MHz CPU");
        check((pc.io_read16(first_base) & 1) == 0,
              "timer status stays clear before the first bit-23 transition");
        pc.clock.set_effective_cpu_hz(450'000'000);
        check(pc.io_read32(first_base + 8) == pm_hz,
              "changing effective CPU rate leaves elapsed board time unchanged");
        at_second(3);
        check(pc.io_read32(first_base + 8) == (3u * pm_hz & 0x00ff'ffffu),
              "three board seconds expose the wrapped 24-bit timer count");
        check((pc.io_read16(first_base) & 1) != 0,
              "crossing timer bit 23 raises PM timer status");
        pc.io_write8(first_base, 1);
        check((pc.io_read16(first_base) & 1) == 0,
              "writing one clears timer status");
        check((pc.io_read16(first_base) & 1) == 0,
              "timer status stays clear until the next bit-23 transition");
        at_second(5);
        check((pc.io_read16(first_base) & 1) != 0,
              "the next timer half-wrap raises status again");
    }

    void run_bx6() {
        check(pci_read(0) == 0x86 && pci_read(1) == 0x80 &&
              pci_read(2) == 0x13 && pci_read(3) == 0x71,
              "PCI function 7:3 exposes PIIX4E power management identity");
        check(pci_read(0x40) == 1 && pci_read(0x41) == 0 &&
              pci_read(0x80) == 0, "PM window starts unassigned and disabled");

        base(first_base);
        check(pci_read(0x40) == 0x81 && pci_read(0x41) == 5 &&
              pci_read(0x42) == 0 && pci_read(0x43) == 0,
              "PMBASE is a 64-byte I/O BAR with reserved high bytes");
        pc.io_write8(first_base + 5, 0x20);
        check(!pc.guest_power_off && pc.io_read8(first_base + 5) == 0xff,
              "disabled PMIOSE leaves the candidate I/O window unclaimed");

        pci_write(0x80, 1);
        check(pci_read(0x80) & 1, "PMIOSE enables the PM I/O window");
        check((pci_read(4) & 1) == 0 && pc.io_read16(first_base + 4) == 0,
              "PMIOSE decodes while the PCI command IOSE bit is clear");
        check(pc.io_read16(first_base + 4) == 0,
              "enabled PM control starts with SUS_TYP and SUS_EN clear");
        check(pc.io_read16(first_base) == 0,
              "PM status starts clear when no source has fired");
        pc.io_write16(first_base + 2, 0xffff);
        check(pc.io_read16(first_base + 2) == 0x0521,
              "PM event enable accepts only fitted event bits");
        pc.io_write16(first_base + 0x20, 0xffff);
        check(pc.io_read16(first_base + 0x20) == 0x8d1f,
              "global enable masks unsupported bits");
        check(pc.io_read32(first_base + 0x34) == 0x7fffbfffu,
              "general-purpose output register has its BX6 reset value");
        pc.io_write8(first_base + 0x37, 0xff);
        check(pc.io_read8(first_base + 0x37) == 0x7f,
              "general-purpose output upper reserved bit remains clear");
        check((pc.io_read32(first_base + 8) & 0xff000000u) == 0,
              "PM timer exposes 24 bits and a zero upper byte");
        check(pc.io_read8(first_base + 0x30) == 0xff &&
              pc.io_read8(first_base + 0x31) == 0xff &&
              pc.io_read8(first_base + 0x32) == 0x1d,
              "GPI reads sample the BX6 board input levels, including GPI19 high");
        pc.io_write8(first_base + 0x32, 0);
        check(pc.io_read8(first_base + 0x32) == 0x1d,
              "writes cannot change general-purpose input pins");
        check_timer();
        pc.io_write8(first_base + 5, 0x04); // SUS_TYP 1, no enable.
        check(pc.io_read8(first_base + 5) == 0x04 && !pc.guest_power_off,
              "a suspend type alone does not shut the guest down");
        pc.io_write8(first_base + 5, 0x24); // SUS_TYP 1 + SUS_EN.
        check(!pc.guest_power_off && pc.io_read8(first_base + 5) == 0x04,
              "SUS_EN is a pulse and a non-soft-off type cannot power off");
        pc.io_write8(first_base + 5, 0x20); // Soft-off type 0 + SUS_EN.
        check(pc.guest_power_off && pc.io_read8(first_base + 5) == 0,
              "byte write to PMCNTRL high byte requests soft-off and reads SUS_EN as zero");

        fresh();
        enable(first_base);
        pc.io_write16(first_base + 4, 0x2000);
        check(pc.guest_power_off && (pc.io_read16(first_base + 4) & 0x2000) == 0,
              "word write requests soft-off without retaining SUS_EN");

        fresh();
        enable(first_base);
        pc.io_write32(first_base + 4, 0x00002000);
        check(pc.guest_power_off && (pc.io_read32(first_base + 4) & 0x2000) == 0,
              "dword write requests soft-off without retaining SUS_EN");

        fresh();
        enable(first_base);
        base(second_base);
        check(pci_read(0x40) == 0xc1 && pci_read(0x41) == 6,
              "PMBASE relocation preserves 64-byte alignment");
        pc.io_write8(first_base + 5, 0x20);
        check(!pc.guest_power_off && pc.io_read8(first_base + 5) == 0xff,
              "relocation removes the old PM I/O decode");
        pc.io_write8(second_base + 5, 0x20);
        check(pc.guest_power_off, "relocated PM window accepts soft-off");
        fresh();
        enable(second_base);
        pci_write(0x80, 0);
        pc.io_write8(second_base + 5, 0x20);
        check(!pc.guest_power_off && pc.io_read8(second_base + 5) == 0xff,
              "clearing PMIOSE closes a previously mapped window");

        fresh();
        enable(first_base);
        // Award's shutdown path programs auxiliary PM registers, then performs
        // IN AL,PMCNTRL+1 / AND AL,C3h / OR AL,20h / OUT PMCNTRL+1.
        pc.io_write8(first_base + 0x35, 0x7f);
        pc.io_write8(first_base + 0x21, 0x80);
        const u8 prior = pc.io_read8(first_base + 5);
        pc.io_write8(first_base + 5, static_cast<u8>((prior & 0xc3u) | 0x20u));
        check(pc.guest_power_off, "Award read-modify-write shutdown sequence requests soft-off");
    }

    void run_compatible() {
        check(pci_read(0) == 0xff, "compatible board has no PIIX4E PM function");
        enable(first_base);
        pc.io_write8(first_base + 5, 0x20);
        check(!pc.guest_power_off && pc.io_read8(first_base + 5) == 0xff,
              "compatible board does not decode the BX6 PM window");
    }
};

int payload(void *opaque) {
    auto &test = *static_cast<fixture *>(opaque);
    if (test.bx6) test.run_bx6(); else test.run_compatible();
    std::printf("EL1 BX6 power board=%s checks=%u failures=%u\n",
                test.bx6 ? "BX6" : "compatible", test.checks, test.failures);
    return test.failures ? 1 : 0;
}

int run(bool bx6) {
    system_config config{};
    config.pc_cpu = static_cast<i32>(PC::cpu_kind::pentium2);
    config.pc_board = bx6 ? 1 : 0;
    config.pc_bios = bx6 ? 2 : 1;
    config.pc_ram_mb = 16;
    config.pc_cpu_mhz = 450;
    if (bx6) config.pc_realtime_clock = {75, 450};
    config.pc_execution.native = false;
    auto pc = std::make_unique<PC::core>(config);
    pc->reset();
    pc->dynamic_clock_governor.enabled = false;
    pc->scheduler.run.func[1] = pc->scheduler.run.func[0];
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 3;
    fixture test{*pc, bx6};
    X86::host_mmu::flush();
    const int result = el1::enter(payload, &test);
    const bool clean = el1::shutdown();
    el1::remove_pc_memory();
    return clean ? result : 4;
}
} // namespace

int main(int argc, char **argv) {
    const bool compatible = argc == 2 && std::string_view(argv[1]) == "compatible";
    if (argc > 2 || (argc == 2 && !compatible)) {
        std::fprintf(stderr, "usage: el1-bx6-power-tests [compatible]\n");
        return 2;
    }
    if (!el1::prepare_pc_memory()) return 3;
    int result = 1;
    std::thread worker([&] { result = run(!compatible); });
    worker.join();
    return result;
}
