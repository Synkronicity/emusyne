#include <cstdio>

#include "system/pc/pc_clock.h"

namespace {

int fail(const char *message) {
    std::fprintf(stderr, "pc-dynamic-clock-smoke: %s\n", message);
    return 1;
}

} // namespace

int main() {
    PC::CLOCK clock;
    clock.set_cpu_hz(450'000'000);
    clock.set_video_timing(60.0, 480, 525);
    if (clock.timing_hz() != 450'000'000 || clock.cycles_per_frame != 7'500'000)
        return fail("fixed clock timing changed");
    // A device delay is real time: 1 ms is 450,000 board ticks at a fixed 450 MHz.
    if (clock.duration_ns(1'000'000) != 450'000 || clock.duration_ns(0) != 1)
        return fail("fixed-clock device delay is not real time");

    clock.enable_dynamic_cpu(100'000'000, 450'000'000, 100'000'000);
    if (!clock.dynamic_cpu || clock.cpu_hz != 100'000'000 ||
        clock.nominal_cpu_hz != 450'000'000 || clock.timing_hz() != PC::CLOCK::BOARD_HZ)
        return fail("separated domains were not configured");
    if (clock.cycles_per_frame != 16'666'667 ||
        clock.nominal_cpu_duration(4'500'000) != 10'000'000)
        return fail("board-time duration conversion is wrong");
    if (clock.duration_ns(1'000'000) != 1'000'000)
        return fail("dynamic-clock device delay is not real time");
    if (clock.master_duration_for_cpu(2'000) != 20'000)
        return fail("scheduler slice conversion is wrong at 100 MHz");

    clock.reset();
    clock.begin_cpu_slice(1'000'000'000);
    if (clock.cpu_slice.deadline != 100'000'000)
        return fail("100 MHz one-second deadline is wrong");
    clock.cpu_cycles = 50'000'000;
    if (clock.now() != 500'000'000)
        return fail("in-slice CPU-to-board observation is wrong");
    clock.end_cpu_slice(1'000'000'000);

    clock.set_effective_cpu_hz(400'000'000);
    if (clock.cpu_target_at(2'000'000'000) != 500'000'000)
        return fail("rate change was not continuous");
    if (clock.master_duration_for_cpu(2'000) != 5'000)
        return fail("scheduler slice conversion did not follow the effective rate");
    clock.cpu_cycles = 500'000'000;
    clock.advance_cpu(4'000'000);
    if (clock.cpu_cycles != 504'000'000 || clock.master_cycles != 2'010'000'000)
        return fail("cold callback did not advance both domains");

    clock.begin_cpu_slice(2'110'000'000);
    clock.shorten_cpu_slice(2'060'000'000);
    if (clock.cpu_slice.deadline != 524'000'000 || clock.cpu_slice.board_end != 2'060'000'000)
        return fail("new earlier device deadline did not shorten the CPU slice");
    clock.end_cpu_slice(clock.cpu_slice.board_end);

    // Preserve already-paid board time when a block overshoots an event and
    // the governor changes rate there. No device event should be rescheduled.
    PC::CLOCK overrun;
    overrun.set_cpu_hz(200'000'000);
    overrun.enable_dynamic_cpu(75'000'000, 500'000'000, 75'000'000);
    if (overrun.nominal_cpu_hz != 500'000'000 ||
        overrun.nominal_cpu_duration(500'000) != 1'000'000)
        return fail("CPU-progress waits must use the dynamic target, not the old fixed CPU rate");
    overrun.begin_cpu_slice(1'000'000);
    overrun.cpu_cycles = 75'010;
    overrun.end_cpu_slice(1'000'000);
    overrun.set_effective_cpu_hz(500'000'000);
    if (overrun.split.epoch_board != 1'000'134 || overrun.split.epoch_cpu != 75'010)
        return fail("rate change reinterpreted instruction overshoot");
    overrun.set_effective_cpu_hz(250'000'000);
    overrun.set_effective_cpu_hz(500'000'000);
    if (overrun.split.epoch_board != 1'000'134)
        return fail("successive rate changes discarded unconsumed overshoot");
    overrun.begin_cpu_slice(1'000'100);
    if (overrun.cpu_slice.deadline != 75'010)
        return fail("paid time must not require more CPU execution");
    overrun.end_cpu_slice(1'000'100);
    overrun.begin_cpu_slice(2'000'000);
    overrun.cpu_cycles += 100;
    if (overrun.now() != 1'000'334 || overrun.cpu_slice.deadline != 574'943)
        return fail("in-slice device observation lost the execution epoch");

    PC::DYNAMIC_CLOCK_CONTROL governor;
    constexpr double budget = 1.0 / 60.0;
    u64 hz = 100'000'000;
    // A stable 400 MHz host capacity should move the clock in bounded 25 MHz steps, while
    // retaining the 100 MHz cold floor.
    for (unsigned frame = 0; frame < 120; frame++)
        hz = governor.observe(hz, 100'000'000, 450'000'000, budget,
                              budget * static_cast<double>(hz) / 400'000'000.0);
    if (hz < 275'000'000 || hz > 375'000'000)
        return fail("governor did not converge toward sustained capacity");

    const u64 before_spike = hz;
    hz = governor.observe(hz, 100'000'000, 450'000'000, budget, budget * 1.75);
    if (hz != before_spike)
        return fail("one isolated severe frame collapsed the clock");
    hz = governor.observe(hz, 100'000'000, 450'000'000, budget, budget * 1.75);
    if (hz >= before_spike || hz < 100'000'000)
        return fail("sustained severe overload did not lower the clock safely");

    governor.reset();
    hz = 300'000'000;
    for (unsigned frame = 0; frame < 40; frame++)
        hz = governor.observe(hz, 100'000'000, 450'000'000, budget,
                              budget * static_cast<double>(hz) / 200'000'000.0);
    if (hz > 205'000'000 || hz < 175'000'000)
        return fail("ordinary sustained overload did not converge downward");

    std::puts("pc-dynamic-clock-smoke: ok");
    return 0;
}
