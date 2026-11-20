// Event-dispatch diagnostics, exercised in EL1 without guest CPU execution.
#include "el1_host.h"
#include "pc_el1.h"
#include "helpers/scheduler.h"
#include <cstdio>
#include <thread>
#include <array>
#include "helpers/debug.h"

namespace {
unsigned failures{};
void require(bool condition, const char *message) {
    if (condition) return;
    ++failures;
    std::fprintf(stderr, "scheduler deadline test failed: %s\n", message);
}

// The same queue behavior must hold for run-block and event-only machines.
struct policy_probe {
    u64 clock{};
    scheduler_t scheduler{&clock};
    unsigned runs{}, normal{}, debug{}, calls{};
    bool live{};
    u64 cancelled{};
    std::array<u64, 8> seen{};
    std::array<u64, 8> budgets{};
    bool insert_during_run{};
};
void probe_event(void *ptr, u64 key, u64 clock, u32 jitter) {
    auto &p = *static_cast<policy_probe *>(ptr);
    require(p.scheduler.in_event, "callback is dispatched in event context");
    require(clock >= key && jitter == clock - key, "scheduled time and jitter preserved");
    p.seen[p.calls++] = key;
    if (key == 10) {
        require(!p.live, "own pending flag cleared before callback");
        p.scheduler.delete_if_exist(p.cancelled);
        // Re-arm the same flag, including an immediate event at this time.
        p.scheduler.only_add_abs(10, 11, &p, [](void *v, u64, u64, u32) {
            auto &q = *static_cast<policy_probe *>(v);
            require(!q.live, "re-armed pending flag cleared");
            q.seen[q.calls++] = 11;
        }, &p.live);
    }
}

void probe_normal(void *ptr, u64 key, u64 clock, u32 jitter) {
    ++static_cast<policy_probe *>(ptr)->normal;
    probe_event(ptr, key, clock, jitter);
}

void probe_debug(void *ptr, u64 key, u64 clock, u32 jitter) {
    ++static_cast<policy_probe *>(ptr)->debug;
    probe_event(ptr, key, clock, jitter);
}

void probe_run(void *ptr, u64 budget, u64 current, u32) {
    auto &p = *static_cast<policy_probe *>(ptr);
    require(!p.scheduler.in_event && current == p.clock, "CPU entry context and current time");
    if (p.runs < p.budgets.size()) p.budgets[p.runs] = budget;
    ++p.runs;
    if (p.insert_during_run) {
        p.insert_during_run = false;
        p.clock += 2;
        p.scheduler.only_add_abs(3, 3, &p, probe_event, nullptr);
        return;
    }
    p.clock += budget;
}

template<bool debug, scheduler_execution policy>
void check_policy() {
    policy_probe p;
    p.scheduler.max_block_size = 4;
    p.scheduler.run = {{probe_run, probe_run}, &p, 0};
    p.scheduler.only_add_abs(10, 10, &p, probe_normal, probe_debug, &p.live);
    p.cancelled = p.scheduler.only_add_abs(15, 15, &p, probe_normal, probe_debug, nullptr);
    p.scheduler.only_add_abs_w_tag(20, 20, &p, probe_normal, probe_debug, nullptr, 9);
    p.scheduler.only_add_abs(30, 30, &p, probe_normal, probe_debug, nullptr);
    p.scheduler.run_til_tag<debug, policy>(9);
    require(p.calls == 3 && p.seen[0] == 10 && p.seen[1] == 11 && p.seen[2] == 20,
            "tag exit preserves cancellation, immediate insertion and callback order");
    require(p.clock == 20 && p.scheduler.next_event_tc == 30 && !p.scheduler.in_event,
            "tag stops after its callback and leaves next event published");
    require((debug ? p.debug : p.normal) == 2 && (debug ? p.normal : p.debug) == 0,
            "compile-time debug selection reaches correct callback");
    constexpr unsigned expected_runs = policy == scheduler_execution::event_only ? 0 :
        policy == scheduler_execution::bus_cpu_split ? 2 : 6;
    require(p.runs == expected_runs, "execution policy controls run callback and chunk size");
    p.scheduler.run_for_cycles<debug, policy>(10);
    require(p.clock == 30 && p.calls == 4 && p.scheduler.next_event_tc == -1,
            "duration exit dispatches boundary event and handles empty queue");
    p.scheduler.run_for_cycles<debug, policy>(0);
    require(p.clock == 30, "empty queue returns without moving time");

    // Event callbacks can move time past later events; never rewind their clock.
    p.scheduler.only_add_abs(40, 0, &p, [](void *v, u64, u64, u32) {
        static_cast<policy_probe *>(v)->clock += 7;
    }, nullptr);
    p.scheduler.only_add_abs_w_tag(43, 43, &p, probe_normal, probe_debug, nullptr, 9);
    p.scheduler.run_til_tag<debug, policy>(9);
    require(p.clock == 47 && p.seen[p.calls-1] == 43, "overdue dispatch preserves monotonic time");

    if constexpr (policy != scheduler_execution::event_only) {
        // A newly inserted earlier deadline must be observed on the next entry.
        p.clock = 0; p.calls = p.runs = 0; p.insert_during_run = true;
        p.scheduler.only_add_abs_w_tag(8, 8, &p, probe_normal, probe_debug, nullptr, 9);
        p.scheduler.run_til_tag<debug, policy>(9);
        require(p.seen[0] == 3 && p.seen[1] == 8 && p.clock == 8,
                "CPU-time insertion shortens the next budget");
        require(p.budgets[1] == 1, "shortened deadline is one cycle away");
        // Preserve overrun credit for cycle-count stepping.
        p.scheduler.clear(); p.clock = 0; p.scheduler.cycles_left_to_run = 0;
        p.scheduler.run.func[0] = p.scheduler.run.func[1] = [](void *v, u64 budget, u64, u32) {
            static_cast<policy_probe *>(v)->clock += budget + 2;
        };
        p.scheduler.only_add_abs(100, 100, &p, probe_event, nullptr);
        p.scheduler.run_for_cycles<debug, policy>(1);
        require(p.clock == 3 && p.scheduler.cycles_left_to_run == -2, "CPU overshoot retained");
        p.scheduler.run_for_cycles<debug, policy>(2);
        require(p.clock == 3, "next duration pays back CPU overshoot");
    }
    // A debug stop raised by a callback must return before any CPU entry.
    p.scheduler.clear(); p.clock = 0; p.runs = 0;
    p.scheduler.only_add_abs(0, 0, nullptr, [](void *, u64, u64, u32) { dbg.do_break = 1; }, nullptr);
    p.scheduler.only_add_abs_w_tag(100, 100, &p, probe_event, nullptr, 9);
    p.scheduler.run_til_tag<debug, policy>(9);
    require(p.runs == 0 && !p.scheduler.in_event, "callback debug break exits cleanly");
    dbg.do_break = 0;
    p.scheduler.clear();
}

void check_policies() {
    check_policy<false, scheduler_execution::bounded>();
    check_policy<true, scheduler_execution::bounded>();
    check_policy<false, scheduler_execution::event_only>();
    check_policy<true, scheduler_execution::event_only>();
    check_policy<false, scheduler_execution::bus_cpu_split>();
    check_policy<true, scheduler_execution::bus_cpu_split>();
    std::puts("Scheduler execution: all three policies, normal/debug queue lifecycle checked");
}

#if defined(PC_SCHEDULER_DIAG) && PC_SCHEDULER_DIAG
struct dispatch_observation {
    unsigned calls{};
    u64 clock{};
    u32 jitter{};
};

void observe_dispatch(void *opaque, u64, u64 clock, u32 jitter) {
    auto &observation = *static_cast<dispatch_observation *>(opaque);
    ++observation.calls;
    observation.clock = clock;
    observation.jitter = jitter;
}

void check_deadline_diagnostic(bool requested, bool benchmark, u64 hz,
                               u64 late, bool expected_miss, unsigned run_kind) {
    u64 clock = 100 + late;
    scheduler_t scheduler(&clock);
    scheduler.deadline_diagnostic.configure(requested, benchmark, hz);
    dispatch_observation observation{};
    scheduler.only_add_abs_w_tag(100, 7, &observation, observe_dispatch, nullptr, 9);
    if (run_kind == 0) scheduler.run_til_tag<false>(9);
    else if (run_kind == 1) scheduler.run_til_tag<true>(9);
    else scheduler.run_for_cycles(1);
    require(observation.calls == 1 && observation.clock == 100 + late &&
            observation.jitter == static_cast<u32>(late),
            "deadline diagnostic preserves event execution, clock and callback jitter");
    require(scheduler.deadline_diagnostic.misses == (expected_miss ? 1u : 0u),
            "deadline diagnostic respects opt-in, benchmark exclusion and strict threshold");
    require(scheduler.deadline_diagnostic.max_late_cycles == (expected_miss ? late : 0),
            "deadline diagnostic retains 64-bit lateness before callback jitter narrowing");
}

void check_deadline_diagnostics() {
    for (unsigned run_kind = 0; run_kind < 3; ++run_kind) {
        check_deadline_diagnostic(false, false, 400'000'000, 999'999, false, run_kind);
        check_deadline_diagnostic(true, true, 400'000'000, 999'999, false, run_kind);
        check_deadline_diagnostic(true, false, 0, 999'999, false, run_kind);
        check_deadline_diagnostic(true, false, 400'000'000, 0, false, run_kind);
        // Exact and fractional cycle thresholds, plus the separated board clock.
        check_deadline_diagnostic(true, false, 330'000'000, 150'000, false, run_kind);
        check_deadline_diagnostic(true, false, 330'000'000, 150'001, true, run_kind);
        check_deadline_diagnostic(true, false, 400'000'000, 181'818, false, run_kind);
        check_deadline_diagnostic(true, false, 400'000'000, 181'819, true, run_kind);
        check_deadline_diagnostic(true, false, 1'000'000'000, 454'545, false, run_kind);
        check_deadline_diagnostic(true, false, 1'000'000'000, 454'546, true, run_kind);
        check_deadline_diagnostic(true, false, 400'000'000, 0x1'0000'0001ull, true, run_kind);
    }
    // Reporting is bounded, but all misses and the maximum continue to accumulate.
    u64 clock = 1'000'000;
    scheduler_t scheduler(&clock);
    scheduler.deadline_diagnostic.configure(true, false, 400'000'000);
    dispatch_observation observation{};
    for (u64 n = 0; n < 33; ++n)
        scheduler.only_add_abs(100 + static_cast<i64>(n), n, &observation,
                               observe_dispatch, nullptr);
    scheduler.run_for_cycles(1);
    require(observation.calls == 33 && scheduler.deadline_diagnostic.misses == 33 &&
            scheduler.deadline_diagnostic.max_late_cycles == 999'900,
            "warning rate limit preserves all event dispatches and miss accounting");
    std::puts("Scheduler deadline diagnostic: 33 threshold/mode cases and 33 queued misses passed");
}
#endif

int payload(void *) {
    unsigned long level{};
    asm volatile("mrs %0, CurrentEL" : "=r"(level));
    require(level == 4, "scheduler tests execute at EL1");
    check_policies();
#if defined(PC_SCHEDULER_DIAG) && PC_SCHEDULER_DIAG
    check_deadline_diagnostics();
#else
    // The diagnostic type, fields and hook do not exist in this build. Still
    // execute ordinary dispatch with a large miss to check unchanged behavior.
    u64 clock = 1'000'000;
    scheduler_t scheduler(&clock);
    unsigned calls{};
    const auto callback = [](void *opaque, u64, u64 actual, u32 jitter) {
        ++*static_cast<unsigned *>(opaque);
        require(actual == 1'000'000 && jitter == 999'900,
                "production event dispatch preserves clock and jitter");
    };
    scheduler.only_add_abs_w_tag(100, 0, &calls, callback, nullptr, 9);
    scheduler.run_til_tag<false>(9);
    require(calls == 1, "production event callback executes");
    std::puts("Scheduler deadline production: ordinary dispatch passed; diagnostic compiled out");
#endif
    return failures ? 1 : 0;
}
}

int main() {
    if (!el1::prepare_pc_memory()) return 2;
    int result = 1;
    std::thread worker([&] {
        result = el1::enter(payload, nullptr);
        if (!el1::shutdown()) result = 3;
    });
    worker.join();
    return result;
}
