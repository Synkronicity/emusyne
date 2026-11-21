#pragma once
#include "helpers/int.h"
#include "component/timing/dynamic_clock.h"
#include "component/timing/dynamic_host.h"
#include <algorithm>

namespace DYNAMIC {
struct service {
    static constexpr i64 unbounded_deadline = i64{1} << 62;
    static constexpr u64 max_gap_ns = 100'000'000;
    static constexpr u64 service_after_ns = 50'000, service_limit_ns = 2'000'000;
    static constexpr u64 service_check_ns = 50'000;

    u64 event_board{};
    u64 pace_check_board{};
    u64 slice_counter{}, slice_board{};
    u64 slice_cpu_start{};
    u64 tsc_carry{};
    u64 suspend_counter{};
    u64 idle_cycles{};
    bool paced{};
    bool pacing_wait{};
    DYNAMIC::pacer pacer;
    void (*holding)(void *opaque, u64 until_board){};
    void *holding_opaque{};
    bool in_service{};
    u64 service_limit{}, service_until{}, service_runs{}, hold_spins{};
    u64 slices{}, interrupts{}, forced{}, retries{}, idles{}, due_now{}, rearms{}, corrections{}, uncounted{},
        checkpoints{}, slips{}, event_slices{};

    [[nodiscard]] u64 timer_target(const clock &c) const {
        return c.counter_at(pace_check_board ? std::min(event_board, pace_check_board) : event_board);
    }

    void arm(const host_timer &host, const clock &c) const { host.arm(timer_target(c)); }
    [[nodiscard]] bool paused(const host_timer &host, u64 counter) const {
        return static_cast<unsigned __int128>(counter - suspend_counter) * 1'000'000'000u >
               static_cast<unsigned __int128>(max_gap_ns) * host.counter_hz;
    }

    void interrupt_taken(u64 cycles, u64 nominal_hz) {
        if (!paced) return;
        in_service = true;
        service_limit = cycles + nominal_hz / (1'000'000'000 / service_limit_ns);
    }

    bool pace(const host_timer &host, const clock &c, u64 master, u64 cycles, u64 nominal_hz, bool handling,
              bool deliverable, u64 wait_loop_cycles, u64 &waits, u64 &rewound) {
        const u64 now = host.counter();
        const u64 now_board = std::max(master, c.board_at(now));
        pacer.begin(c, now_board, cycles);
        rewound = pacer.forgive(c, now_board, cycles, wait_loop_cycles);
        if (rewound) {
            cycles -= rewound;
            service_limit -= std::min(service_limit, rewound);
            service_until -= std::min(service_until, rewound);
        }
        if (in_service && (!handling || cycles >= service_limit)) {
            in_service = false;
            service_until = cycles + nominal_hz / (1'000'000'000 / service_after_ns);
        }
        const auto run = [&](bool serving) {
            const u64 check = serving ? c.board_hz / (1'000'000'000 / service_check_ns) : c.board_frame / 8;
            pace_check_board = std::max(master, c.board_at(host.counter())) + std::max<u64>(1, check);
            arm(host, c);
            return false;
        };
        const u64 resume = pacer.resume_board(c, now_board, cycles);
        if (in_service || deliverable || cycles < service_until) {
            service_runs++;
            return run(resume != 0);
        }
        if (!resume) return run(false);
        const u64 until_board = std::min(resume, event_board);
        const u64 until = c.counter_at(until_board);
        if (holding) holding(holding_opaque, until_board);
        pacing_wait = true;
        if (until <= now + host.spin_limit()) {
            hold_spins++;
            host.spin_until(until);
        } else host.wait_until(until);
        pacing_wait = false;
        const u64 waited = host.counter() - now;
        pacer.holds++;
        pacer.hold_ticks += waited;
        waits += waited;
        if (until_board >= event_board) {
            pacer.event_holds++;
            return true;
        }
        return run(false);
    }
};
}
