// Two vCPUs (A, the main thread's; B, a second thread's) and a host thread H with no vCPU.
// - B arms its own checkpoint page: from its guest code; from its kick handler, kicked by H, by
//   A from inside the VM, and by H while B sleeps (the handler runs before B re-enters). B's next
//   store faults to B's handler, which sees what the kicker wrote first; no store gets through
//   once the page is armed. A storm of kicks while B takes its faults loses nothing.
// - B sleeps in WFI with no timer until a wake (a kick does not end it): from H, from A; a wake
//   sent while B runs ends its next WFI at once; then a timed WFI sleeps its whole time. Short
//   timed WFIs end close to their deadlines.
// - A second guard page of B's (index 1): armed from guest code, its handler steps over the store
//   (the store does not land); armed by the kick handler in the same stop as the checkpoint, it
//   faults too (the stub widens its invalidation to all of EL1).
// - A's and B's counters agree, and B's thread keeps the QoS its caller set.
#include "el1_host.h"
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <pthread.h>
#include <unistd.h>

namespace {
alignas(4096) unsigned char page_b[4096];
alignas(4096) unsigned char page_g[4096];
constexpr unsigned abandoned = 99;
constexpr unsigned storm_kicks = 20000;
constexpr unsigned timed_sleeps = 40;

struct shared {
    std::atomic<unsigned> phase{}, failures{};
    std::atomic<unsigned> hits{}, strays{}, kicks{};
    std::atomic<bool> armed{}, storing{}, storm_done{};
    std::atomic<uint64_t> note{}, seen_note{}, fault_counter{};
    std::atomic<bool> asleep{}, wake_sent{}, woke_early{};
    std::atomic<uint64_t> wake_counter{}, woke_counter{};
    std::atomic<uint64_t> ping{}, pong{};
    std::atomic<unsigned> counter_backwards{};
    std::atomic<unsigned> guard_hits{};
    std::atomic<bool> arm_guard_too{};
};
shared s;
uint64_t frequency = 0;
double host_kick_us = -1, vcpu_kick_us = -1, host_wake_us = -1, vcpu_wake_us = -1;
double latched_us = -1, timed_ms = -1, vcpu_kick_call_us = -1;
double self_kick_us[20];
// Filled inside the VM, where nothing may allocate.
double overshoot_us[timed_sleeps];
unsigned overshoots = 0;
unsigned qos_before = 0, qos_after = 0;

void expect(bool ok, const char *what) {
    if (ok) return;
    s.failures.fetch_add(1);
    std::fprintf(stderr, "el1 vCPU wake: failed: %s\n", what);
}

// Spins, bounded by 20 seconds of the counter (the VM's creation included): a step the other
// side never reaches is a failure, not a hang. Inside the VM the counter is the guest's (reading
// it does not trap); on H, the host's.
template<typename Clock>
bool spin_until(Clock now, auto done) {
    const uint64_t give_up = now() + 20 * frequency;
    while (!done())
        if (now() > give_up) return false;
    return true;
}
uint64_t guest_now() { return el1::guest_counter(); }
uint64_t host_now() { return el1::host_thread_counter(); }

void wait_phase(unsigned phase, uint64_t (*now)()) {
    if (!spin_until(now, [&] { const unsigned p = s.phase.load(); return p == phase || p == abandoned; })) {
        std::fprintf(stderr, "el1 vCPU wake: waited for phase %u on vCPU %d; at %u, hits %u\n", phase,
                     static_cast<int>(el1::current_vcpu()), s.phase.load(), s.hits.load());
        expect(false, "a phase never came");
        s.phase.store(abandoned);
    }
}

bool on_b_checkpoint(void *, uint64_t address, el1::fault_context &) {
    if (address - reinterpret_cast<uint64_t>(page_b) >= 4096) return false;
    el1::unprotect_checkpoint();
    s.armed.store(false, std::memory_order_relaxed);
    s.seen_note.store(s.note.load(std::memory_order_relaxed), std::memory_order_relaxed);
    s.fault_counter.store(el1::guest_counter(), std::memory_order_relaxed);
    s.hits.fetch_add(1, std::memory_order_release);
    return true;
}

// B's second guard page: step over the store, as x86's exit checkpoint does; it stays armed.
bool on_b_guard(void *, uint64_t address, el1::fault_context &context) {
    if (address - reinterpret_cast<uint64_t>(page_g) >= 4096) return false;
    s.guard_hits.fetch_add(1, std::memory_order_relaxed);
    context.pc += 4;
    return true;
}

// A store to B's second guard page that must fault and be stepped over, then the page let go.
void guard_store_steps_over(const char *what) {
    auto *const word = reinterpret_cast<volatile uint64_t *>(page_g + 8);
    const uint64_t kept = *word;
    const unsigned before = s.guard_hits.load(std::memory_order_relaxed);
    *word = kept + 1;
    expect(s.guard_hits.load(std::memory_order_relaxed) == before + 1 && *word == kept, what);
    el1::unprotect_guard(1);
    *word = kept + 2;
    expect(s.guard_hits.load(std::memory_order_relaxed) == before + 1 && *word == kept + 2,
           "a guard page let go takes stores");
}

// On B's own thread, B stopped: arm B's page; its next store faults.
void on_kick(void *, uint64_t, const el1::timer_registers &registers) {
    if (el1::current_vcpu() != 1) return;
    s.kicks.fetch_add(1);
    if (registers.protect_checkpoint()) s.armed.store(true, std::memory_order_release);
    else expect(false, "a kick handler arms its own page");
    if (s.arm_guard_too.exchange(false))
        expect(registers.protect_guard(1), "a kick handler arms a second page in the same stop");
}

uint64_t on_timer(void *, uint64_t, uint64_t, const el1::timer_registers &) { return 0; }

// B stores to its page until it has taken `target` faults. A store made once the page was armed
// (`armed` seen first) must have faulted.
void store_until(unsigned target) {
    auto *const word = reinterpret_cast<volatile uint64_t *>(page_b + 64);
    s.storing.store(true);
    uint64_t n = 0;
    const bool reached = spin_until(guest_now, [&] {
        const bool armed = s.armed.load(std::memory_order_acquire);
        const unsigned before = s.hits.load(std::memory_order_acquire);
        *word = ++n;
        if (armed && s.hits.load(std::memory_order_acquire) == before) s.strays.fetch_add(1);
        return s.hits.load(std::memory_order_acquire) >= target;
    });
    s.storing.store(false);
    expect(reached, "B's checkpoint never faulted");
}

// B sleeps in WFI until woken; it must not wake before the wake was sent.
void sleep_until_woken() {
    s.asleep.store(true);
    asm volatile("wfi" ::: "memory");
    s.woke_counter.store(el1::guest_counter());
    if (!s.wake_sent.load()) s.woke_early.store(true);
    s.asleep.store(false);
}

// The ping-pong's values: a counter reading in the high bits, the round's parity in bit 0.
uint64_t stamp(unsigned round) { return (el1::guest_counter() << 1) | (round & 1); }
bool round_of(uint64_t value, unsigned round) { return value && (value & 1) == (round & 1); }

int vcpu_b(void *) {
    if (el1::current_vcpu() != 1) return 1;
    el1::unschedule_service_timer();
    // 1: B arms its own page from guest code.
    wait_phase(1, guest_now);
    expect(el1::protect_checkpoint(), "B arms its own page from guest code");
    s.armed.store(true, std::memory_order_release);
    store_until(1);
    // B's second guard page, armed from guest code; its last store, let go, leaves a warm entry.
    expect(el1::protect_guard(1), "B arms its second guard page from guest code");
    guard_store_steps_over("a guard page's handler steps over the store");
    s.phase.store(2);
    // 2: H kicks it, and its handler arms both pages. 3: A kicks it.
    store_until(2);
    guard_store_steps_over("the second page armed in the same stop faults");
    wait_phase(3, guest_now);
    store_until(3);
    // 4: H kicks it while it sleeps, then wakes it: the handler runs before B re-enters.
    wait_phase(4, guest_now);
    sleep_until_woken();
    store_until(4);
    // 5: the storm, B storing until H's last kick has faulted.
    wait_phase(5, guest_now);
    store_until(5);
    {
        auto *const word = reinterpret_cast<volatile uint64_t *>(page_b + 64);
        spin_until(guest_now, [&] { *word = 1; return s.storm_done.load(); });
    }
    // 6: A wakes B from inside the VM.
    wait_phase(6, guest_now);
    sleep_until_woken();
    // 7: a wake sent while B runs ends its next WFI at once...
    wait_phase(7, guest_now);
    {
        const uint64_t before = el1::guest_counter();
        asm volatile("wfi" ::: "memory");
        latched_us = (el1::guest_counter() - before) * 1e6 / frequency;
    }
    // ...and leaves nothing behind: a 3 ms timed WFI sleeps its whole time.
    {
        const uint64_t before = el1::guest_counter();
        el1::schedule_service_timer(before + frequency * 3 / 1000);
        asm volatile("wfi" ::: "memory");
        timed_ms = (el1::guest_counter() - before) * 1e3 / frequency;
        el1::unschedule_service_timer();
    }
    // Short timed WFIs: how late they end.
    for (unsigned n = 0; n < timed_sleeps; n++) {
        const uint64_t deadline = el1::guest_counter() + frequency * 50 / 1'000'000;
        el1::schedule_service_timer(deadline);
        asm volatile("wfi" ::: "memory");
        const uint64_t now = el1::guest_counter();
        el1::unschedule_service_timer();
        overshoot_us[overshoots++] = now >= deadline ? (now - deadline) * 1e6 / frequency : -1.0;
    }
    s.phase.store(8);
    // 8: counters, ping-pong: each side's reading is never before the other's last.
    for (unsigned n = 1; n <= 2000; n++) {
        uint64_t theirs = 0;
        if (!spin_until(guest_now, [&] { theirs = s.ping.load(); return round_of(theirs, n); })) break;
        const uint64_t mine = stamp(n);
        if ((mine >> 1) < (theirs >> 1)) s.counter_backwards.fetch_add(1);
        s.pong.store(mine);
    }
    return 0;
}

int vcpu_a(void *) {
    if (el1::current_vcpu() != 0) return 1;
    el1::unschedule_service_timer();
    s.phase.store(1);
    // 1 and 2 are B's and H's.
    wait_phase(3, guest_now);
    // 3: kick B from inside the VM. First A kicks itself (its handler ignores vCPU 0), which brings
    // the kick's own code into the VM, so the kick timed below is a warm one.
    for (unsigned n = 0; n < 20; n++) {
        const uint64_t before = el1::guest_counter();
        el1::kick(0);
        self_kick_us[n] = (el1::guest_counter() - before) * 1e6 / frequency;
    }
    expect(spin_until(guest_now, [] { return s.storing.load(); }), "B never stored (3)");
    s.note.store(303, std::memory_order_relaxed);
    const uint64_t sent = el1::guest_counter();
    expect(el1::kick(1), "a vCPU kicks another");
    vcpu_kick_call_us = (el1::guest_counter() - sent) * 1e6 / frequency;
    expect(spin_until(guest_now, [] { return s.hits.load() >= 3; }), "fault after a vCPU's kick");
    vcpu_kick_us = (s.fault_counter.load() - sent) * 1e6 / frequency;
    expect(s.seen_note.load() == 303, "handler saw the kicking vCPU's note");
    s.phase.store(4);
    // 4 and 5 are H's.
    wait_phase(6, guest_now);
    // 6: wake B from inside the VM, once it is surely asleep.
    expect(spin_until(guest_now, [] { return s.asleep.load(); }), "B never slept (6)");
    {
        const uint64_t until = el1::guest_counter() + frequency * 3 / 1000;
        spin_until(guest_now, [&] { return el1::guest_counter() > until; });
    }
    s.wake_sent.store(true);
    s.wake_counter.store(el1::guest_counter());
    el1::wake(1);
    expect(spin_until(guest_now, [] { return !s.asleep.load(); }), "a vCPU's wake");
    vcpu_wake_us = (s.woke_counter.load() - s.wake_counter.load()) * 1e6 / frequency;
    expect(!s.woke_early.load(), "B slept until the vCPU's wake");
    // 7: the latched wake.
    el1::wake(1);
    s.phase.store(7);
    wait_phase(8, guest_now);
    for (unsigned n = 1; n <= 2000; n++) {
        s.ping.store(stamp(n));
        uint64_t theirs = 0;
        if (!spin_until(guest_now, [&] { theirs = s.pong.load(); return round_of(theirs, n); })) {
            expect(false, "the ping-pong stalled");
            break;
        }
        if ((stamp(n) >> 1) < (theirs >> 1)) s.counter_backwards.fetch_add(1);
    }
    return 0;
}

// H: no vCPU.
void host_thread() {
    expect(el1::current_vcpu() == ~0u, "H has no vCPU");
    wait_phase(2, host_now);
    // 2: kick B while it stores.
    expect(spin_until(host_now, [] { return s.storing.load(); }), "B never stored (2)");
    s.note.store(202, std::memory_order_relaxed);
    s.arm_guard_too.store(true);
    const uint64_t sent = el1::host_thread_counter();
    expect(el1::kick(1), "a host thread kicks a vCPU");
    expect(spin_until(host_now, [] { return s.hits.load() >= 2; }), "fault after a host thread's kick");
    host_kick_us = (s.fault_counter.load() - sent) * 1e6 / frequency;
    expect(s.seen_note.load() == 202, "handler saw the host thread's note");
    s.phase.store(3);
    wait_phase(4, host_now);
    // 4: kick B while it sleeps; the kick does not wake it; a wake does, and B's next store faults.
    expect(spin_until(host_now, [] { return s.asleep.load(); }), "B never slept (4)");
    usleep(3000);
    s.note.store(404, std::memory_order_relaxed);
    expect(el1::kick(1), "kick a sleeping vCPU");
    usleep(3000);
    expect(s.asleep.load(), "a kick does not end a WFI sleep");
    s.wake_sent.store(true);
    s.wake_counter.store(el1::host_thread_counter());
    el1::wake(1);
    expect(spin_until(host_now, [] { return !s.asleep.load(); }), "a host thread's wake");
    host_wake_us = (s.woke_counter.load() - s.wake_counter.load()) * 1e6 / frequency;
    expect(!s.woke_early.load(), "B slept until H's wake");
    expect(spin_until(host_now, [] { return s.hits.load() >= 4; }), "fault after kicking a sleeping vCPU");
    expect(s.seen_note.load() == 404, "handler saw the note of a kick sent while B slept");
    // 5: the storm, then one more kick whose fault must come.
    s.phase.store(5);
    expect(spin_until(host_now, [] { return s.storing.load(); }), "B never stored (5)");
    for (unsigned n = 0; n < storm_kicks; n++) el1::kick(1);
    const unsigned before = s.hits.load();
    expect(el1::kick(1), "the storm's last kick");
    expect(spin_until(host_now, [&] { return s.hits.load() > before; }), "fault after the storm");
    s.storm_done.store(true);
    s.wake_sent.store(false);
    s.phase.store(6);
}
} // namespace

int main() {
    if (getpagesize() != 16384) {
        std::printf("el1 vCPU wake: needs Apple silicon; nothing to test\n");
        return 0;
    }
    frequency = el1::guest_counter_frequency();
    if (!el1::set_vcpu_count(2) || !el1::set_checkpoint_page(1, page_b, &on_b_checkpoint, nullptr) ||
        !el1::set_guard_page(1, 1, page_g, &on_b_guard, nullptr)) {
        std::fprintf(stderr, "el1 vCPU wake: set-up refused\n");
        return 1;
    }
    el1::set_timer_handler(&on_timer, nullptr);
    el1::set_kick_handler(&on_kick, nullptr);
    int b_rc = -1;
    std::thread b([&] {
        pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
        qos_before = qos_class_self();
        wait_phase(1, host_now);
        b_rc = el1::enter(vcpu_b, nullptr);
        qos_after = qos_class_self();
    });
    std::thread h(host_thread);
    const int a_rc = el1::enter(vcpu_a, nullptr);
    b.join();
    h.join();
    const bool closed = el1::shutdown();
    std::sort(overshoot_us, overshoot_us + overshoots);
    const double median = overshoots ? overshoot_us[overshoots / 2] : -1;
    const double worst = overshoots ? overshoot_us[overshoots - 1] : -1;
    expect(s.strays.load() == 0, "no store got through an armed page");
    expect(latched_us >= 0 && latched_us < 1000, "a latched wake ends the next WFI at once");
    expect(timed_ms >= 2.9, "a timed WFI after a latched wake sleeps its whole time");
    expect(overshoots == timed_sleeps && overshoot_us[0] >= 0, "timed WFIs never end early");
    expect(s.counter_backwards.load() == 0, "the vCPUs' counters agree");
    expect(qos_before == QOS_CLASS_USER_INTERACTIVE && qos_after == qos_before, "B's thread keeps its QoS");
    const unsigned failures = s.failures.load();
    std::printf("el1 vCPU wake: A=%d B=%d closed=%d hits=%u guard-hits=%u kicks-handled=%u strays=%u "
                "kick-to-fault host=%.1fus vcpu=%.1fus (its call %.1fus; self-kicks first %.1fus, last %.1fus) wake host=%.1fus vcpu=%.1fus latched=%.1fus "
                "timed=%.2fms 50us-sleeps late median=%.1fus worst=%.1fus counter-backwards=%u qos=%#x/%#x "
                "failures=%u\n",
                a_rc, b_rc, closed, s.hits.load(), s.guard_hits.load(), s.kicks.load(), s.strays.load(), host_kick_us, vcpu_kick_us, vcpu_kick_call_us, self_kick_us[0], self_kick_us[19],
                host_wake_us, vcpu_wake_us, latched_us, timed_ms, median, worst, s.counter_backwards.load(),
                qos_before, qos_after, failures);
    return a_rc || b_rc || !closed || failures ? 1 : 0;
}
