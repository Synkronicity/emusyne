// DYNAMIC::service::pace keeps a paced CPU's clock on board time at the nominal rate. A lead the CPU
// made working before a wait comes off its clock as far as the waited cycles go (pacer::forgive).
// And a CPU ahead of its budget is served an interrupt, not the rest of the slice.
#include <cstdio>
#include "component/timing/dynamic_service.h"

namespace {
u64 g_counter = 0;
u64 counter() { return g_counter; }
void arm(u64) {}
void disarm() {}
void wait_until(u64 until) { if (until > g_counter) g_counter = until; }
}

int main() {
    constexpr u64 hz = 1'000'000'000, nominal = 500'000'000; // counter and board time in ns; 500 MHz
    unsigned failures = 0;
    const auto check = [&](bool ok, const char *what) {
        if (!ok) { ++failures; std::printf("FAIL %s\n", what); }
    };
    DYNAMIC::clock clock;
    clock.configure(hz, hz, hz / 60, 60, 1);
    // Holds always sleep (wait_until moves the counter on); none spin on this counter.
    const DYNAMIC::host_timer host{.counter = &counter, .counter_hz = hz, .arm = &arm, .disarm = &disarm,
                                   .wait_until = &wait_until, .hold_spin_ticks = 1};
    DYNAMIC::service service;
    service.paced = true;
    service.pacer.nominal_hz = nominal;
    g_counter = 1'000'000;
    clock.anchor(g_counter, 0);
    clock.slice_begins(g_counter);
    const u64 start_board = clock.board_at(g_counter);
    u64 cycles = 10'000'000, waits = 0, rewound = 0;
    const u64 start_cycles = cycles;
    service.event_board = ~u64{0} >> 1;
    service.pace(host, clock, start_board, cycles, nominal, false, false, 0, waits, rewound);

    // One look, 1 ms of board time on (a 500k budget): the CPU worked 300k cycles at host speed (a
    // lead) and then spun 600k in a wait loop until what it waited for came. The lead its work made
    // and the spin's excess (400k in all) are waited down: the clock ends on the budget, unheld.
    g_counter += 1'000'000;
    cycles += 300'000 + 600'000;
    const u64 held_before = service.pacer.holds;
    service.pace(host, clock, clock.board_at(g_counter), cycles, nominal, false, false, 600'000, waits, rewound);
    check(rewound == 400'000, "a lead the waited cycles cover comes off the clock");
    cycles -= rewound;
    check(cycles - start_cycles == 500'000, "the clock ends the wait on its budget");
    check(service.pacer.holds == held_before, "a CPU its wait brought back is not held");

    // A lead larger than the wait: the wait pays down what it can, and the rest is held.
    g_counter += 1'000'000;
    cycles += 900'000 + 100'000; // worked 900k (a 400k lead), waited 100k
    service.pace(host, clock, clock.board_at(g_counter), cycles, nominal, false, false, 100'000, waits, rewound);
    check(rewound == 100'000, "only waited cycles come off the clock");
    cycles -= rewound;
    check(service.pacer.holds == held_before + 1, "the rest of the lead is held");
    check(cycles - start_cycles == 1'400'000 && clock.board_at(g_counter) - start_board >= 2'800'000,
          "the hold lasts until board time reaches the clock");

    // A minute of looks eight times a frame: each works its budget and some more, then spins in a
    // wait loop at host speed. The clock follows board time at the nominal rate.
    const u64 minute_cycles = cycles, minute_board = clock.board_at(g_counter);
    for (u32 look = 0; look < 60 * 60 * 8; ++look) {
        const u64 step = clock.board_frame / 8;
        const u64 budget = step * nominal / hz;
        g_counter += step;
        const u64 lead = (look % 7) * 1'000, spun = 50'000 + (look % 5) * 20'000;
        cycles += budget + lead + spun;
        clock.advance(g_counter);
        service.pace(host, clock, clock.board_at(g_counter), cycles, nominal, false, false, spun, waits, rewound);
        cycles -= rewound;
    }
    const u64 board_ran = clock.board_at(g_counter) - minute_board, ran = cycles - minute_cycles;
    const double mhz = ran * 1e3 / double(board_ran);
    check(mhz > 499.0 && mhz < 501.0, "a paced CPU that waits runs at the nominal rate");

    // An interrupt's service window is CPU time: it moves with the clock.
    service.interrupt_taken(cycles, nominal);
    const u64 limit = service.service_limit;
    g_counter += 100'000;
    cycles += 50'000 + 30'000;
    service.pace(host, clock, clock.board_at(g_counter), cycles, nominal, true, false, 30'000, waits, rewound);
    check(rewound > 29'990 && rewound <= 30'000 && service.service_limit == limit - rewound,
          "the service window moves with the clock");

    // A millisecond timer (the Xbox kernel's clock) against a CPU 4.5 times the nominal rate: each tick
    // is deliverable at a look, its handler takes 30 us of nominal CPU time, and a run lasts to the
    // pace check or the next tick. The handler is served ahead of the budget; the CPU is not: over two
    // seconds its clock follows board time at the nominal rate.
    double tick_mhz = 0;
    {
        DYNAMIC::clock tc;
        tc.configure(hz, hz, hz / 60, 60, 1);
        DYNAMIC::service ts;
        ts.paced = true;
        ts.pacer.nominal_hz = nominal;
        tc.anchor(g_counter, 0);
        tc.slice_begins(g_counter);
        constexpr u64 tick = 1'000'000, handler = 30'000 * nominal / hz;
        u64 tcycles = 0, next_tick = tick, handler_left = 0, twaits = 0, trewound = 0;
        bool pending = false;
        const u64 board0 = tc.board_at(g_counter), cycles0 = tcycles;
        while (tc.board_at(g_counter) < board0 + 2 * hz) {
            const u64 board = tc.board_at(g_counter);
            while (board >= next_tick) {
                pending = true;
                next_tick += tick;
            }
            ts.event_board = next_tick;
            const bool held = ts.pace(host, tc, board, tcycles, nominal, handler_left != 0, pending, 0, twaits, trewound);
            tcycles -= trewound;
            tc.advance(g_counter);
            if (held) continue;
            if (pending) {
                pending = false;
                handler_left = handler;
                ts.interrupt_taken(tcycles, nominal);
            }
            const u64 at = tc.board_at(g_counter);
            const u64 until = std::max(at + 1, std::min(ts.pace_check_board, ts.event_board));
            const u64 ran = (until - at) * nominal / hz * 9 / 2;
            tcycles += ran;
            handler_left -= std::min(handler_left, ran);
            g_counter = tc.counter_at(until);
            tc.advance(g_counter);
        }
        tick_mhz = (tcycles - cycles0) * 1e3 / double(tc.board_at(g_counter) - board0);
        check(tick_mhz > nominal / 1e6 * 0.95 && tick_mhz < nominal / 1e6 * 1.05,
              "a CPU serving a millisecond timer runs at the nominal rate");
    }

    std::printf("dynamic pacer: %.2f MHz over a minute of waits, %.2f MHz serving a millisecond timer (nominal %.0f), "
                "%u failures\n", mhz, tick_mhz, nominal / 1e6, failures);
    return failures ? 1 : 0;
}
