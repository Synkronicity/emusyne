// HLT must wait for devices, not churn through suggested scheduler slices.
#include <cstdlib>
#include "el1_host.h"
#include "pc_el1.h"
#include "helpers/machine_instance.h"
#include "system/pc/pc_bus.h"
#include <cstdio>
#include <array>
#include <cstring>
#include <string>
#include <thread>

namespace {
struct context {
    PC::core *pc{};
    scheduler_callback run{};
    bool debug{};
    unsigned entries{}, events{}, failures{};
};

void require(context &c, bool condition, const char *message) {
    if (condition) return;
    ++c.failures;
    std::fprintf(stderr, "HLT test: %s\n", message);
}

void counted_run(void *ptr, u64 cycles, u64 clock, u32 jitter) {
    auto &c = *static_cast<context *>(ptr);
    ++c.entries;
    c.run(c.pc, cycles, clock, jitter);
}

void event(void *ptr, u64 expected, u64 clock, u32 jitter) {
    auto &c = *static_cast<context *>(ptr);
    ++c.events;
    require(c, clock == expected && !jitter, "idle event dispatched at its exact deadline");
}

void wait_for_event(context &c, u64 deadline) {
    auto &pc = *c.pc;
    const auto before = c.entries;
    pc.scheduler.only_add_abs_w_tag(deadline, deadline, &c, event, nullptr, 9);
    if (c.debug) pc.scheduler.run_til_tag<true>(9);
    else pc.scheduler.run_til_tag<false>(9);
    require(c, c.entries == before + 1, "one CPU entry spans the entire idle interval");
    require(c, pc.cpu.halted(), "non-waking event leaves HLT active");
    const u64 ticks = pc.clock.dynamic_cpu ? pc.clock.cpu_cycles : pc.clock.master_cycles;
    require(c, pc.cpu.visit([&](auto &cpu) { return cpu.cpu_clock() == 1234 + ticks; }),
            "idle advances TSC and preserves its independent epoch");
}

void check_device_clocks(context &c) {
    auto &pc = *c.pc;
    // A governed clock only (a range of rates): a fixed one has the same split domains at one rate.
    if (!pc.clock.dynamic_cpu || pc.clock.dynamic_min_hz == pc.clock.dynamic_max_hz) return;
    struct observation {
        u64 master{}, frame{}, samples{}, pit_phase{};
        u32 pit_count{};
        u8 seconds{}, raster{}, pic{};
        bool operator==(const observation &) const = default;
    };
    std::array<observation,60> reference{};
    for (unsigned trial = 0; trial < 2; ++trial) {
        pc.reset();
        pc.clock.dynamic_min_hz = 75'000'000;
        pc.scheduler.clear();
        pc.vga.gc[6] |= 1;
        pc.vga.attr[0x10] |= 0x40;
        pc.clock.set_video_timing(60.0, 480, 525);
        pc.schedule_events();
        pc.cmos.ram[0] = 0;
        pc.cpu.visit([](auto &cpu) {
            cpu.halted = true; cpu.regs.F.IF = false;
            cpu.pin_INTR = cpu.pin_NMI = false;
        });
        pc.io_write8(0x43, 0x34); // PIT channel 0, rate generator, reload 1193
        pc.io_write8(0x40, 0xa9); pc.io_write8(0x40, 0x04);
        require(c, pc.ev_sample_live == bool(PC_AUDIO_PER_SAMPLE),
                "ordinary PCM/silence only has per-sample events when explicitly configured");
        for (unsigned frame = 0; frame < 60; ++frame) {
            const u64 mhz = trial ? std::array<u64,6>{75,150,275,500,125,400}[frame/10] : 75;
            pc.clock.set_effective_cpu_hz(mhz * 1'000'000);
            const u64 tsc_before = pc.cpu.visit([](auto &cpu) {
                return cpu.timestamp_cycles(cpu.cpu_clock());
            });
            pc.cpu.visit([&](auto &cpu) { cpu.set_timestamp_rate(mhz); });
            require(c, pc.cpu.visit([&](auto &cpu) {
                return cpu.timestamp_cycles(cpu.cpu_clock()) == tsc_before;
            }), "rate changes preserve timestamp continuity");
            if (c.debug) pc.scheduler.run_til_tag<true, scheduler_execution::bus_cpu_split>(1);
            else pc.scheduler.run_til_tag<false, scheduler_execution::bus_cpu_split>(1);
            pc.pit_catchup(1);
            observation actual{pc.clock.master_cycles, pc.clock.master_frame, pc.io.sample_no,
                pc.io.pit_phase[0], pc.pit.ch[0].count, pc.cmos.ram[0],
                pc.io_read8(0x3da), pc.pic[0].irr};
            if (!trial) reference[frame] = actual;
            else require(c, actual == reference[frame],
                         "RTC, PIT/PIC, vblank and audio are invariant across CPU rate changes");
            const u64 tsc = pc.cpu.visit([](auto &cpu) {
                return cpu.timestamp_cycles(cpu.cpu_clock());
            });
            const u64 target_tsc = pc.clock.master_cycles / 2; // target 500 MHz / 1 GHz board
            require(c, tsc <= target_tsc + 50 && tsc + 50 >= target_tsc,
                    "HLT timestamp tracks target MHz, not effective CPU MHz");
        }
        std::printf("device interval: master=%llu frames=%llu samples=%llu rtc=%u fps=%.3f\n",
            (unsigned long long)pc.clock.master_cycles, (unsigned long long)pc.clock.master_frame,
            (unsigned long long)pc.io.sample_no, pc.cmos.ram[0], pc.clock.fps);
        require(c, pc.cmos.ram[0] == 1 && pc.io.sample_no == 44100,
                "one second produces one RTC tick and 44,100 audio samples");
    }
    pc.reset();
    require(c, pc.cpu.visit([](auto &cpu) {
        return cpu.timestamp_cycles(cpu.cpu_clock()) == 0;
    }), "reset clears timestamp epoch after changing CPU rate");
    std::puts("Dynamic devices: fixed 75 MHz vs 75/150/275/500/125/400 MHz, 60 frames each");
}

int payload(void *ptr) {
    auto &c = *static_cast<context *>(ptr);
    auto &pc = *c.pc;
    wait_for_event(c, 500'000);
    // A masked INTR must not turn HLT into repeated interrupt polling.
    pc.cpu.set_intr(true);
    wait_for_event(c, 900'000);
    pc.cpu.set_intr(false);

    // Queue-head changes before CPU entry must select the new earliest event.
    pc.scheduler.only_add_abs_w_tag(2'000'000, 2'000'000, &c, event, nullptr, 9);
    wait_for_event(c, 1'000'000);
    require(c, c.events == 3 && pc.clock.master_cycles == 1'000'000,
            "idle does not cross the next event to reach a later one");
    pc.scheduler.clear();

    // No device deadline: retain the caller's finite fallback slice.
    const u64 master_before = pc.clock.master_cycles;
    const u64 fallback = pc.clock.master_duration_for_cpu(2000);
    c.run(&pc, fallback, master_before, 0);
    require(c, pc.clock.master_cycles == master_before + fallback,
            "empty event queue uses the fallback deadline");

    // An already-due event must not advance time backwards or idle beyond it.
    pc.scheduler.only_add_abs(pc.clock.master_cycles, pc.clock.master_cycles, &c, event, nullptr);
    const u64 due = pc.clock.master_cycles;
    c.run(&pc, fallback, due, 0);
    require(c, pc.clock.master_cycles == due, "due event returns without advancing the CPU");
    pc.scheduler.clear();

    // NMI must wake an IF=0 halted CPU before it can fast-forward. A real-mode
    // vector enters HLT at 0x1200; inspect the interrupt frame to prove delivery.
    pc.cpu.visit([](auto &cpu) { cpu.pin_NMI = true; });
    pc.scheduler.only_add_abs_w_tag(due + 500'000, due + 500'000, &c, event, nullptr, 9);
    c.run(&pc, fallback, due, 0);
    if (!c.debug)
        require(c, pc.clock.master_cycles < due + 500'000,
                "interrupt delivery returns at its consumed time, before the later event");
    require(c, pc.cpu.regs().ESP == 0x7ffa &&
            (pc.cpu.regs().EIP == 0x1200 || pc.cpu.regs().EIP == 0x1201),
            "NMI enters its handler before sleeping");
    u16 saved_ip{};
    std::memcpy(&saved_ip, pc.ram_at(0x7ffa), sizeof(saved_ip));
    require(c, saved_ip == 0x1001, "NMI frame preserves the instruction after HLT");
    if (c.debug) pc.scheduler.run_til_tag<true>(9);
    else pc.scheduler.run_til_tag<false>(9);
    require(c, pc.cpu.halted() && pc.cpu.regs().EIP == 0x1201,
            "handler executes HLT and returns to event-based waiting");
    const u64 ticks = pc.clock.dynamic_cpu ? pc.clock.cpu_cycles : pc.clock.master_cycles;
    require(c, pc.cpu.visit([&](auto &cpu) { return cpu.cpu_clock() == 1234 + ticks; }),
            "wakeup and subsequent idle preserve CPU/TSC accounting");

    // A device event raises a real PIC request. Its current-time CPU boundary
    // must deliver the interrupt before the later idle deadline.
    pc.pic[0].write(0, 0x13); // single PIC, ICW4 follows
    pc.pic[0].write(1, 0x20);
    pc.pic[0].write(1, 1);
    pc.cpu.regs().F.IF = true;
    const u64 irq_time = pc.clock.master_cycles + 100'000;
    const auto raise_irq = [](void *ptr, u64 expected, u64 clock, u32 jitter) {
        auto &c = *static_cast<context *>(ptr);
        event(ptr, expected, clock, jitter);
        c.pc->pic[0].raise(0, true);
        c.pc->pic[0].raise(0, false);
        c.pc->update_intr();
    };
    pc.scheduler.only_add_abs(irq_time, irq_time, &c, raise_irq, nullptr);
    pc.scheduler.only_add_abs_w_tag(irq_time + 100'000, irq_time + 100'000,
                                    &c, event, nullptr, 9);
    if (c.debug) pc.scheduler.run_til_tag<true>(9);
    else pc.scheduler.run_til_tag<false>(9);
    require(c, pc.cpu.halted() && pc.cpu.regs().EIP == 0x1301 && pc.pic[0].isr == 1,
            "scheduled PIC interrupt wakes HLT and runs its handler");
    std::memcpy(&saved_ip, pc.ram_at(0x7ff4), sizeof(saved_ip));
    require(c, saved_ip == 0x1201, "PIC wake saves the prior HLT resume address");
    // Cached execution must use the actual event deadline too. A suggested
    // scheduler chunk is not a reason to leave the CI/native chain.
    pc.scheduler.clear();
    pc.cpu.visit([](auto &cpu) {
        cpu.halted = false; cpu.pin_INTR = cpu.pin_NMI = false;
        cpu.regs.F.IF = false; cpu.regs.EIP = 0x1400;
    });
    const unsigned before_busy = c.entries;
    const u64 busy_end = pc.clock.master_cycles + 500'000;
    pc.scheduler.only_add_abs_w_tag(busy_end, busy_end, &c, event, nullptr, 9);
    if (c.debug) pc.scheduler.run_til_tag<true>(9);
    else pc.scheduler.run_til_tag<false>(9);
    std::printf("busy interval: entries=%u master=%llu cpu=%llu\n", c.entries - before_busy,
                (unsigned long long)pc.clock.master_cycles,
                (unsigned long long)pc.clock.cpu_cycles);
    require(c, c.entries == before_busy + 1, "active cached chain runs to the real event, without slice polling");
    check_device_clocks(c);
    return c.failures ? 1 : 0;
}

int run(bool native, bool dynamic, bool debug) {
    system_config config{};
    config.pc_cpu = i32(PC::cpu_kind::pentium3);
    config.pc_bios = 1; config.pc_ram_mb = 16; config.pc_cpu_mhz = 500;
    config.pc_execution.native = native;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    config.pc_execution.shared_cfg = true;
    std::unique_ptr<machine_instance> machine;
    PC::core *pc{};
    if (dynamic) {
        // Exercise the same cold runtime-policy path as the GUI manual trial.
        auto &catalog = get_hardware_catalog();
        const auto *mode = catalog.find_core_mode({"pc.lle"});
        configuration_error error;
        std::vector<configuration_assignment> assignments;
        for (auto [field, value] : {std::pair{"cpu", "pentium_3"}, {"cpu_mhz", "500_mhz"},
                                   {"ram", "16_mb"}, {"bios", "bochs"}}) {
            configuration_assignment assignment;
            if (!make_configuration_assignment(*mode, {field}, value, assignment, error)) return 4;
            assignments.push_back(assignment);
        }
        machine_construction_request request;
        if (!make_machine_construction_request(catalog, catalog.find_core_family_for_mode(mode->id)->id,
                mode->id, assignments, request, error)) return 5;
        for (const machine_runtime_config invalid : {machine_runtime_config{0, 500}, {501, 500}, {150, 1001}})
            if (construct_machine(request, error, invalid)) return 6;
        machine = construct_machine(request, error, {150, 500});
        if (!machine) return 7;
        pc = static_cast<PC::core *>(machine->system.get());
        if (pc->cpu_type != PC::cpu_kind::pentium3 || pc->clock.cpu_hz != 150'000'000 ||
            pc->clock.dynamic_max_hz != 500'000'000 || !pc->dynamic_clock_governor.enabled) return 8;
        pc->cpu.visit([&](auto &cpu) { cpu.configure_execution(config.pc_execution); });
    } else pc = new PC::core(config);
    pc->reset();
    pc->scheduler.clear();
    pc->clock.reset();
    pc->dynamic_clock_governor.enabled = false;
    const u32 vector = 0x1200;
    std::memcpy(pc->ram_at(8), &vector, sizeof(vector));
    const u32 irq_vector = 0x1300;
    std::memcpy(pc->ram_at(0x20 * 4), &irq_vector, sizeof(irq_vector));
    *pc->ram_at(0x1001) = *pc->ram_at(0x1200) = *pc->ram_at(0x1300) = 0xf4;
    *pc->ram_at(0x1400) = 0xeb; *pc->ram_at(0x1401) = 0xfe; // JMP $
    pc->cpu.visit([](auto &cpu) {
        cpu.regs = X86::REGS{};
        cpu.regs.F.unpack(2);
        cpu.regs.EIP = 0x1001; cpu.regs.ESP = 0x8000;
        cpu.regs.IDTR.base = 0; cpu.regs.IDTR.limit = 0x3ff;
        for (auto &seg : cpu.segd) {
            seg.base = 0; seg.limit = 0xffff; seg.db = false;
            seg.wr = seg.valid = true; seg.flat = seg.flat_write = false; seg.pl = 0;
        }
        cpu.halted = true; cpu.pin_INTR = cpu.pin_NMI = cpu.interrupt_inhibit = false;
        cpu.cycles = 1234;
        cpu.native_mask_refresh();
    });
    context c{pc, pc->scheduler.run.func[debug], debug};
    pc->scheduler.run.ptr = &c;
    pc->scheduler.run.func[0] = pc->scheduler.run.func[1] = counted_run;
    if (!pc->host_mmu_enabled || !el1::install_pc_memory()) return 2;
    int result = el1::enter(payload, &c);
    if (!el1::shutdown()) result = 3;
    el1::remove_pc_memory();
    if (machine) machine.reset();
    else delete pc;
    std::printf("EL1 HLT native=%u dynamic=%u debug=%u entries=%u events=%u %s\n",
                native, dynamic, debug, c.entries, c.events, result ? "FAIL" : "PASS");
    return result;
}
}

int main(int argc, char **argv) {
    if (argc != 4) return 2;
    if (!el1::prepare_pc_memory()) return 3;
    int result = 1;
    std::thread worker([&] {
        result = run(std::string(argv[1]) == "native", std::string(argv[2]) == "dynamic",
                     std::string(argv[3]) == "debug");
    });
    worker.join();
    return result;
}
