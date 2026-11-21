// DYNAMIC::enter_dynamic / leave_dynamic with a CPU whose clock stands apart from board time, as a
// board's does after a run under dynamic timing ahead of it: the guest's TSC is continuous across
// each switch and keeps running under dynamic timing.
#include <cstdio>
#include "component/timing/dynamic_switch.h"

namespace {
u64 g_counter = 0;
u64 counter() { return g_counter; }

// The CPU's side of the handover (X86::core's): a TSC tick each CPU cycle, as the PC's.
struct fake_cpu {
    u64 cycles{}, tsc_offset{};
    bool dynamic_timing{}, dynamic_paced{};
    u64 dynamic_tsc_counter_start{}, dynamic_tsc_base{}, dynamic_tsc_per_tick{};
    [[nodiscard]] u64 cpu_clock() const { return cycles; }
    [[nodiscard]] u64 timestamp_cycles(u64 ticks) const { return ticks; }
    void set_dynamic_timing(bool dynamic, bool paced) { dynamic_timing = dynamic; dynamic_paced = paced; }
    void set_cpu_clock(u64 value) { cycles = value; }
    [[nodiscard]] u64 dynamic_timestamp_at(u64 c) const {
        return dynamic_tsc_base + static_cast<u64>(
            static_cast<unsigned __int128>(c - dynamic_tsc_counter_start) * dynamic_tsc_per_tick >> 32);
    }

    [[nodiscard]] u64 shown() const {
        return (dynamic_timing ? dynamic_timestamp_at(g_counter) : timestamp_cycles(cycles)) + tsc_offset;
    }
};
}

int main() {
    constexpr u64 hz = 1'000'000'000, tsc_hz = 500'000'000; // counter and board time in ns; 500 MHz
    DYNAMIC::service service;
    DYNAMIC::clock clock;
    const DYNAMIC::host_timer host{.counter = &counter, .counter_hz = hz};
    clock.configure(hz, hz, hz / 60, 60, 1);
    unsigned failures = 0;
    const auto check = [&](bool ok, const char *what) {
        if (!ok) { ++failures; std::printf("FAIL %s\n", what); }
    };
    fake_cpu cpu;
    // A fixed clock after dynamic timing ran the CPU ahead: board time 10 s (a 5e9 board TSC), the
    // CPU's clock 20e9 cycles, tsc_offset making up the difference.
    const u64 board = 10'000'000'000;
    cpu.cycles = 20'000'000'000;
    cpu.tsc_offset = 0 - u64{15'000'000'000};
    const u64 before = cpu.shown();
    DYNAMIC::enter_dynamic(service, clock, cpu, false, DYNAMIC::board_tsc(board, hz, tsc_hz));
    g_counter = 1'000'000;
    clock.anchor(g_counter, board);
    clock.tsc_parameters(g_counter, tsc_hz, service.tsc_carry, cpu.dynamic_tsc_counter_start,
                         cpu.dynamic_tsc_base, cpu.dynamic_tsc_per_tick);
    check(cpu.dynamic_timing && cpu.shown() == before, "the TSC is continuous entering dynamic timing");
    g_counter += 8'000'000; // 8 ms on, within the frame
    const u64 ran = cpu.shown() - before;
    check(ran >= 3'990'000 && ran <= 4'010'000, "the TSC runs at its rate after entering dynamic timing");
    // Dynamic timing to the fixed clock, the CPU's clock ahead again: the TSC carries on.
    const u64 at_leave = cpu.shown();
    DYNAMIC::leave_dynamic(service, host, cpu, 30'000'000'000);
    check(!cpu.dynamic_timing && cpu.shown() == at_leave, "the TSC is continuous leaving dynamic timing");
    std::printf("dynamic switch: TSC %llu -> %llu -> %llu, %u failures\n", (unsigned long long)before,
                (unsigned long long)(before + ran), (unsigned long long)at_leave, failures);
    return failures ? 1 : 0;
}
