// EC 0x18 sysreg traps: Apple's self-synchronized counter alias returns the real CNTVCT;
// RAZ sends guest time backwards.
#if defined(__APPLE__) && defined(__aarch64__)

#include "el1_host.h"
#include "helpers/host_memory/services.h"
#include "el1_stage1.h"
#include "el1_mapping_audit.h"
#include "el1_code_memory.h"
#include "el1_heap_memory.h"
#include "el1_identity_memory.h"
#include <Hypervisor/Hypervisor.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/mach_time.h>
#include <mach/thread_policy.h>
#include <sys/event.h>
#include <cerrno>
#include <dispatch/dispatch.h>
#include <libproc.h>
#include <cstdio>
#include <cstring>
#include <array>
#include <map>
#include <unordered_map>
#include <vector>
#include <string>
#include <algorithm>
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <sys/mman.h>
#include <unistd.h>
#include <thread>
#include <atomic>
#include <bit>
#include <mutex>
#include <optional>
#include <pthread.h>
#include "el1_pc_profile.h"
#include "el1_physical.h"
#include "helpers/simplebuf.h"
#include "helpers/test_env.h"
#include <sys/syscall.h>

namespace el1 {

static constexpr uint64_t EL1_COMMPAGE = 0x0000000FFFFFC000ull;
static void *commpage_copy;
static linear_memory_backend linear_backend{};
static resident_memory_backend resident_backend{};
static resident_memory_stats resident_stats{};
struct resident_backing { uintptr_t host; size_t bytes; uint64_t ipa; }; // ipa: given as the VM is made
static std::vector<resident_backing> resident_backings;
struct resident_window { uint64_t address; size_t bytes; };
static std::vector<resident_window> resident_windows;
static uint64_t resident_backing_bytes{};
static uint64_t linear_backing_ipa{}; // the linear backend's 4 GB of guest-physical memory
static bool vm_ever_created{};
static constexpr size_t stage1_root_bytes = 16384, stage1_pool_bytes = 32u << 20, guest_stack_bytes = 8 << 20;
static void *stage1_root{}, *stage1_pool{};
struct identity_copy { void *address; size_t bytes; };
static std::vector<identity_copy> identity_copies;
static struct {
    bool marked{};
    size_t windows{}, backings{};
    uint64_t backing_bytes{};
    std::vector<identity_memory::span> identity;
} process_layout;
static int requested_tso{-1};
static timer_handler service_timer_handler{};
static void *service_timer_opaque{};
static std::atomic<uint64_t> timer_exits{}, timer_sleeps{};
// Ordinary timed sleeps wake up to ~1.5 ms late: host timer slack, whatever the QoS. A
// time-constraint policy wakes within microseconds; hold it only across the sleep itself, so a
// continuously busy emulation thread never meets the real-time fail-safe.
static void precise_wait_until(uint64_t deadline) {
    thread_time_constraint_policy_data_t realtime{};
    realtime.period = 0;
    realtime.computation = 24 * 200;
    realtime.constraint = 24 * 1000;
    realtime.preemptible = 1;
    const thread_act_t self = mach_thread_self();
    thread_policy_set(self, THREAD_TIME_CONSTRAINT_POLICY,
                      reinterpret_cast<thread_policy_t>(&realtime),
                      THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    mach_wait_until(deadline);
    thread_standard_policy_data_t standard{};
    thread_policy_set(self, THREAD_STANDARD_POLICY, reinterpret_cast<thread_policy_t>(&standard),
                      THREAD_STANDARD_POLICY_COUNT);
    mach_port_deallocate(mach_task_self(), self);
}

// Above one vCPU a WFI sleeps until its timer's deadline (0: none) or a wake. A wake that came
// while the vCPU ran ends this sleep at once; a ring left over from a wake already taken ends one
// sleep early.
struct vcpu_signals;
static void sleep_until_wake(vcpu_signals &s, uint64_t deadline);

// TLB invalidation must run in the guest. It borrows x9-x11 below the Darwin red zone, and leaves
// the flags alone. TPIDR_EL1 holds the vCPU's guard record: its first word the number of VPNs
// listed after it to invalidate (0: all of EL1); the second form broadcasts, for several vCPUs.
extern "C" void el1_checkpoint_tlbi();
extern "C" void el1_checkpoint_tlbi_is();
asm(".globl _el1_checkpoint_tlbi, _el1_checkpoint_tlbi_is\n"
    ".p2align 2\n"
    "_el1_checkpoint_tlbi:\n"
    "  sub  sp, sp, #160\n"
    "  stp  x9, x10, [sp]\n"
    "  str  x11, [sp, #16]\n"
    "  mrs  x9, TPIDR_EL1\n"
    "  ldr  x10, [x9], #8\n"
    "  dsb  ishst\n"
    "  cbz  x10, 1f\n"
    "3:\n"
    "  ldr  x11, [x9], #8\n"
    "  tlbi vae1, x11\n"
    "  sub  x10, x10, #1\n"
    "  cbnz x10, 3b\n"
    "  b    2f\n"
    "1:\n"
    "  tlbi vmalle1\n"
    "2:\n"
    "  dsb  ish\n"
    "  isb\n"
    "  ldr  x11, [sp, #16]\n"
    "  ldp  x9, x10, [sp]\n"
    "  add  sp, sp, #160\n"
    "  eret\n"
    "_el1_checkpoint_tlbi_is:\n"
    "  sub  sp, sp, #160\n"
    "  stp  x9, x10, [sp]\n"
    "  str  x11, [sp, #16]\n"
    "  mrs  x9, TPIDR_EL1\n"
    "  ldr  x10, [x9], #8\n"
    "  dsb  ishst\n"
    "  cbz  x10, 1f\n"
    "3:\n"
    "  ldr  x11, [x9], #8\n"
    "  tlbi vae1is, x11\n"
    "  sub  x10, x10, #1\n"
    "  cbnz x10, 3b\n"
    "  b    2f\n"
    "1:\n"
    "  tlbi vmalle1is\n"
    "2:\n"
    "  dsb  ish\n"
    "  isb\n"
    "  ldr  x11, [sp, #16]\n"
    "  ldp  x9, x10, [sp]\n"
    "  add  sp, sp, #160\n"
    "  eret\n"
    ".globl _el1_checkpoint_tlbi_end\n"
    "_el1_checkpoint_tlbi_end:\n");
extern "C" void el1_checkpoint_tlbi_end();
uint64_t timer_registers::get(unsigned n) const {
    uint64_t value{};
    if (n < 31)
        hv_vcpu_get_reg(*static_cast<hv_vcpu_t *>(vcpu), static_cast<hv_reg_t>(HV_REG_X0 + n), &value);
    return value;
}

void timer_registers::set(unsigned n, uint64_t value) const {
    if (n < 31)
        hv_vcpu_set_reg(*static_cast<hv_vcpu_t *>(vcpu), static_cast<hv_reg_t>(HV_REG_X0 + n), value);
}

void set_timer_handler(timer_handler handler, void *opaque) {
    service_timer_handler = handler;
    service_timer_opaque = opaque;
}

static bool running_guest_code();
uint64_t host_thread_counter();
uint64_t guest_counter() {
    // Code outside the VM (a host thread, as the 360's command processor; a vCPU's thread between its exits) reads the
    // VM's counter as the host converts it: the host's own cntvct_el0 has another offset.
    if (!running_guest_code()) return host_thread_counter();
    uint64_t value;
    asm volatile("isb\n mrs %0, cntvct_el0" : "=r"(value)::"memory");
    return value;
}

uint64_t guest_counter_frequency() {
    uint64_t value;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(value));
    return value;
}

// The VM's virtual counter is mach_absolute_time() minus the vCPU's offset. A thread outside the VM
// reads the host's own cntvct_el0, which goes on counting through the Mac's sleeps (mach_continuous_time).
static std::atomic<uint64_t> vcpu_vtimer_offset{};
uint64_t host_thread_counter() {
    return mach_absolute_time() - vcpu_vtimer_offset.load(std::memory_order_relaxed);
}

// EL1 only: the virtual timer's registers are not writable from the host process.
void schedule_service_timer(uint64_t compare) {
    asm volatile("msr cntv_cval_el0, %0\n msr cntv_ctl_el0, %1\n isb"
                 ::"r"(compare), "r"(uint64_t{1}) : "memory");
}

void unschedule_service_timer() {
    asm volatile("msr cntv_ctl_el0, %0\n isb" ::"r"(uint64_t{0}) : "memory");
}

bool set_tso_memory_model(bool enabled) {
    if (vm_ever_created) return false;
    requested_tso = enabled ? 1 : 0;
    return true;
}

static std::atomic<bool> vm_ready{};
static bool vm_live{};
// One VM; each thread that enters it runs on a vCPU of its own, made on that thread.
struct vcpu_record {
    hv_vcpu_t vcpu{};
    hv_vcpu_exit_t *exit_info{};
    pthread_t owner{};
    bool live{};
    void *stack{};
    uint64_t stack_top{};
    // The watchpoint slots' generation this vCPU armed (0: none yet), and whether it is stepping
    // past a hit (its watchpoints off until the step's exit).
    uint64_t watch_applied{};
    bool watch_stepping{};
};
static constexpr unsigned max_vcpus = 16;
static unsigned vcpu_count = 1;
static vcpu_record vcpu_records[max_vcpus];
static std::atomic<unsigned> vcpus_created{};
static thread_local vcpu_record *this_vcpu{};
static std::mutex vm_mutex;
// Above one vCPU: stage-1 edits and the run loop's shared state, one thread at a time. A spin
// lock, recursive by thread: guest code takes it inside the VM, and the run loop between exits,
// on the same threads. A pthread mutex there would mix the guest's forwarded kernel waits, left
// half done at an exit, with the run loop's own on the same mutex.
static struct {
    std::atomic<uintptr_t> owner{};
    unsigned depth{};
} runtime_lock;
// Threads outside the VM edit the tables too (the GPU's pull job, the DSP worker: allow_host_thread_edits).
static std::atomic<bool> host_thread_edits{};
struct runtime_guard {
    const bool held;
    runtime_guard() : held(vcpu_count > 1 || host_thread_edits.load(std::memory_order_relaxed)) {
        if (!held) return;
        const auto self = reinterpret_cast<uintptr_t>(pthread_self());
        if (runtime_lock.owner.load(std::memory_order_relaxed) == self) {
            runtime_lock.depth++;
            return;
        }
        for (uintptr_t free = 0;
             !runtime_lock.owner.compare_exchange_weak(free, self, std::memory_order_acquire,
                                                       std::memory_order_relaxed);
             free = 0)
            __builtin_arm_yield();
        runtime_lock.depth = 1;
    }
    ~runtime_guard() {
        if (held && --runtime_lock.depth == 0) runtime_lock.owner.store(0, std::memory_order_release);
    }
    runtime_guard(const runtime_guard &) = delete;
    runtime_guard &operator=(const runtime_guard &) = delete;
};
// A vCPU other than the first is destroyed on its own thread as the thread ends.
struct vcpu_lease {
    ~vcpu_lease() {
        vcpu_record *const self = this_vcpu;
        if (!self || self == &vcpu_records[0] || !self->live) return;
        hv_vcpu_destroy(self->vcpu);
        self->live = false;
    }
};
static thread_local vcpu_lease lease;

// A vCPU's guard pages. TPIDR_EL1 points at its record; the TLBI stub reads its first words, the
// VPNs to invalidate, listed as pages are armed in one stop (a count of 0: all of EL1, where one
// stop armed more than the list holds).
struct guard_state {
    uint64_t page{};
    checkpoint_handler handler{};
    void *opaque{};
    std::atomic<bool> armed{};
};
struct vcpu_guards {
    uint64_t tlbi_count{};
    uint64_t tlbi_vpns[4]{};
    guard_state pages[guard_pages];
};
static_assert(offsetof(vcpu_guards, tlbi_count) == 0 && offsetof(vcpu_guards, tlbi_vpns) == 8);
static vcpu_guards guards[max_vcpus];

// The calling vCPU's registered guard page, or none.
static guard_state *own_guard(unsigned index) {
    if (!this_vcpu || index >= guard_pages) return nullptr;
    guard_state &guard = guards[this_vcpu - vcpu_records].pages[index];
    return guard.page ? &guard : nullptr;
}
// What other threads signal to a vCPU (kept up above one vCPU only).
struct vcpu_signals {
    // A kick its handler has not yet taken; a kick held while the vCPU was in an asm stub.
    std::atomic<bool> kicked{}, rekick_queued{};
    // A wake not yet taken by a WFI; the queue's user event only rings it.
    std::atomic<bool> woken{};
    // A table edit made outside the VM, its invalidation still to run in the vCPU (request_flush), and that
    // invalidation's retry, queued while the vCPU stood in an asm stub.
    std::atomic<bool> flush{}, reflush_queued{};
    // In guest code, or about to enter it without looking at `flush` again (settle_resident_edits waits on those).
    // Set before `flush` is looked at, cleared as hv_vcpu_run returns: with request_flush's store, each sees the other.
    std::atomic<bool> in_guest{};
    // Its WFI sleeps here: the user event (a wake) or a critical timer (its deadline).
    int queue{-1};
    // Its timed sleeps may end late (set_lax_sleep): the whole wait on the timer, no spin before the deadline.
    std::atomic<bool> lax{};
    // How early its precise sleeps set their timer (host ticks; 0: not yet set, the most): its own thread's alone.
    uint64_t margin{};
};
static vcpu_signals signals[max_vcpus];

unsigned current_vcpu() {
    return this_vcpu ? static_cast<unsigned>(this_vcpu - vcpu_records) : ~0u;
}

void set_lax_sleep(bool lax) {
    if (const unsigned v = current_vcpu(); v < max_vcpus) signals[v].lax.store(lax, std::memory_order_relaxed);
}

// Guest code runs on the vCPU's own stack; its run loop, between exits, on the thread's.
static bool running_guest_code() {
    if (!this_vcpu || !this_vcpu->stack) return false;
    const auto frame = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
    const auto stack = reinterpret_cast<uintptr_t>(this_vcpu->stack);
    return frame - stack < guest_stack_bytes;
}

extern "C" void el1_resident_abort_entry();
extern "C" void (*el1_abort_handler)();
static bool prepare_guard_leaf(uint64_t page);
bool set_guard_page(unsigned vcpu, unsigned index, void *page, checkpoint_handler handler, void *opaque) {
    if (vcpu >= max_vcpus || index >= guard_pages || (reinterpret_cast<uintptr_t>(page) & 4095))
        return false;
    // Once the VM exists its abort entry is fixed; guard pages need the resident one.
    if (vm_ever_created && el1_abort_handler != &el1_resident_abort_entry) return false;
    const runtime_guard held;
    if (!prepare_guard_leaf(reinterpret_cast<uintptr_t>(page))) return false;
    guard_state &guard = guards[vcpu].pages[index];
    guard.page = reinterpret_cast<uintptr_t>(page);
    guard.handler = handler;
    guard.opaque = opaque;
    guard.armed = false;
    return true;
}

bool set_checkpoint_page(unsigned vcpu, void *page, checkpoint_handler handler, void *opaque) {
    return set_guard_page(vcpu, 0, page, handler, opaque);
}

bool set_checkpoint_page(void *page, checkpoint_handler handler, void *opaque) {
    return set_guard_page(0, 0, page, handler, opaque);
}

void wake(unsigned vcpu) {
    if (vcpu >= vcpus_created) return;
    vcpu_signals &s = signals[vcpu];
    if (!s.woken.exchange(true)) {
        struct kevent64_s ring{};
        EV_SET64(&ring, 0, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0, 0, 0);
        kevent64(s.queue, &ring, 1, nullptr, 0, 0, nullptr);
    }
}

// A kqueue whose user event rings for wakes (cleared as it is taken).
static int make_wake_queue() {
    const int queue = kqueue();
    if (queue < 0) return -1;
    struct kevent64_s bell{};
    EV_SET64(&bell, 0, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 0, 0, 0);
    if (kevent64(queue, &bell, 1, nullptr, 0, 0, nullptr) < 0) {
        close(queue);
        return -1;
    }
    return queue;
}

// Not the real-time policy precise_wait_until takes: that policy, once set, drops the thread's QoS
// for good, and the caller's QoS must stay. A critical kqueue timer still ends ~20-30 us late (a
// plain timed wait: half its length late), so the sleep ends a margin early and the vCPU spins the
// rest, a wake ending that too.
static uint64_t ticks_of_ns(uint64_t ns) {
    static const mach_timebase_info_data_t timebase = [] {
        mach_timebase_info_data_t t{};
        mach_timebase_info(&t);
        return t;
    }();
    return ns * timebase.denom / timebase.numer;
}
// The margin: 60 us at most, and each vCPU's own follows how late its timer has been ending (vcpu_signals::margin):
// the lateness of each timed wake and 8 us, held and let down a thirty-second a sleep, 12 us at least. A timer that
// ends 11 us late was given 60, and 49 us of every precise sleep were spun: on a 360, 1,200 such sleeps a second
// (the clock's thread a thousand of them), 0.06 of a host core; 14 us and 0.017 with the margin following.
// EL1_SPIN_MARGIN_US=n: n fixed (60: as before).
static const int64_t fixed_spin_margin_us = [] {
    const char *e = getenv("EL1_SPIN_MARGIN_US");
    return e ? static_cast<int64_t>(strtol(e, nullptr, 10)) : -1;
}();
static uint64_t spin_margin_most() { return ticks_of_ns(60'000); }
// What the precise sleeps did, for the VM's last line: those their timer ended, how late it was, how long they spun
// after, and the ones that came out over 5 us past their deadline.
static std::atomic<uint64_t> precise_timed{}, precise_late_ticks{}, precise_late_most{}, precise_spin_ticks{}, precise_missed{};
static std::atomic<uint64_t> precise_late_by_8us[12]{};

static void sleep_until_wake(vcpu_signals &s, uint64_t deadline) {
    struct kevent64_s event{};
    if (s.woken.exchange(false)) {
        kevent64(s.queue, nullptr, 0, &event, 1, KEVENT_FLAG_IMMEDIATE, nullptr);
        return;
    }
    if (deadline && deadline <= mach_absolute_time()) return;
    ++timer_sleeps;
    const bool lax = s.lax.load(std::memory_order_relaxed);
    if (!s.margin) s.margin = spin_margin_most();
    const uint64_t margin = lax ? 0 : fixed_spin_margin_us >= 0 ? ticks_of_ns(static_cast<uint64_t>(fixed_spin_margin_us) * 1000) : s.margin;
    const uint64_t wake_at = deadline ? deadline - margin : 0;
    bool timed = false;
    if (!deadline || wake_at > mach_absolute_time()) {
        struct kevent64_s timer{};
        if (deadline)
            EV_SET64(&timer, 1, EVFILT_TIMER, EV_ADD | EV_ONESHOT,
                     NOTE_MACHTIME | NOTE_ABSOLUTE | NOTE_CRITICAL, wake_at, 0, 0, 0);
        int got;
        do got = kevent64(s.queue, &timer, deadline ? 1 : 0, &event, 1, 0, nullptr);
        while (got < 0 && errno == EINTR);
        // A wake came first: its timer goes, or it would end a later sleep early.
        if (got == 1 && event.filter == EVFILT_USER) {
            if (deadline) {
                EV_SET64(&timer, 1, EVFILT_TIMER, EV_DELETE, 0, 0, 0, 0, 0);
                kevent64(s.queue, &timer, 1, &event, 1, KEVENT_FLAG_IMMEDIATE, nullptr);
            }
            s.woken.exchange(false);
            return;
        }
        timed = deadline != 0;
    }
    const uint64_t woke = mach_absolute_time();
    if (timed && !lax) {
        // Its timer ended this sleep: how late, for the next one's margin.
        const uint64_t late = woke > wake_at ? woke - wake_at : 0;
        const uint64_t want = late + ticks_of_ns(8'000);
        s.margin = std::clamp(std::max(want, s.margin - s.margin / 32), ticks_of_ns(12'000), spin_margin_most());
        precise_timed.fetch_add(1, std::memory_order_relaxed);
        precise_late_ticks.fetch_add(late, std::memory_order_relaxed);
        if (late > precise_late_most.load(std::memory_order_relaxed)) precise_late_most.store(late, std::memory_order_relaxed);
        precise_late_by_8us[std::min<uint64_t>(late / ticks_of_ns(8'000), 11)].fetch_add(1, std::memory_order_relaxed);
        if (woke > deadline + ticks_of_ns(5'000)) precise_missed.fetch_add(1, std::memory_order_relaxed);
        else if (woke < deadline) precise_spin_ticks.fetch_add(deadline - woke, std::memory_order_relaxed);
    }
    while (mach_absolute_time() < deadline && !s.woken.load(std::memory_order_relaxed)) __builtin_arm_yield();
    // A wake that ended the spin rang the queue too: take that ring now, not at the next sleep.
    if (s.woken.exchange(false)) kevent64(s.queue, nullptr, 0, &event, 1, KEVENT_FLAG_IMMEDIATE, nullptr);
}

// HVF needs nothing before a thread first enters (its vCPU is made as it enters).
bool prepare_vcpu_thread() { return true; }

bool set_vcpu_count(unsigned count) {
    if (vm_ever_created || !count || count > max_vcpus) return false;
    vcpu_count = count;
    stage1_tables::broadcast = count > 1;
    return true;
}

void poll_profile() {
    const vcpu_record &first = vcpu_records[0];
    if (first.live && pthread_equal(first.owner, pthread_self())) pc_profile::session.poll(first.vcpu);
}

// hv_vcpus_exit holds an unfair lock of the framework's, and macOS kills a process whose thread takes such a lock twice,
// with no message. A vCPU's guest code calls it too (kick), and may leave the VM in the middle: a request its own thread
// then makes in the run loop, or a handler's, goes by way of another thread.
static thread_local volatile bool asking_exit{};
// Requests on their way by another thread, each using its vCPU's handle: shutdown waits for them.
static std::atomic<unsigned> requests_queued{};
struct queued_request {
    ~queued_request() { requests_queued.fetch_sub(1, std::memory_order_release); }
};
static void kick_again(void *context);
static void flush_again(void *context);
// Requests re-sent by way of another thread (the relay's): the asker only marks the request and triggers a kqueue event, which
// allocates nothing. A vCPU's own thread re-sends a kick or a flush from its run loop (take_kick, take_flush), where the guest
// code it left may stand inside the allocator, whose heaps are each thread's own and unlocked: dispatch_after_f there made its
// timer source out of that heap in the middle of the guest side's malloc, and the heap gave the block out twice (a dispatch
// source's type, _dispatch_source_type_interval, over a free block's link; core threads' heaps corrupted in about one Skyrim
// run in three once chains went on in place and built blocks there, 2026-12-23). At most one of each kind is on its way for a
// vCPU at a time (rekick_queued, reflush_queued), so a bit each.
namespace relay {
std::atomic<uint32_t> kicks{}, flushes{};
int queue = -1;
// Never destroyed: a process that ends with the VM up (el1::leave aside) has it running still, and a running std::thread's
// destructor ends the process with abort.
std::thread &thread = *new std::thread;
std::atomic<bool> stopping{};
void run() {
    pthread_setname_np("el1 requests");
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0); // as the queue's threads that sent these before
    for (;;) {
        struct kevent64_s event{};
        kevent64(queue, nullptr, 0, &event, 1, 0, nullptr);
        if (stopping.load(std::memory_order_acquire)) return;
        usleep(5); // the asker's delay: its vCPU out of the asm stub or the runtime's lock it stood in
        for (uint32_t m = kicks.exchange(0, std::memory_order_acq_rel); m; m &= m - 1)
            kick_again(reinterpret_cast<void *>(static_cast<uintptr_t>(std::countr_zero(m))));
        for (uint32_t m = flushes.exchange(0, std::memory_order_acq_rel); m; m &= m - 1)
            flush_again(reinterpret_cast<void *>(static_cast<uintptr_t>(std::countr_zero(m))));
    }
}
void trigger() {
    struct kevent64_s event{};
    EV_SET64(&event, 1, EVFILT_USER, 0, NOTE_TRIGGER, 0, 0, 0, 0);
    kevent64(queue, &event, 1, nullptr, 0, 0, nullptr);
}
// With the VM: before its vCPUs run, ended after they all have.
void start() {
    if (thread.joinable()) return;
    queue = kqueue();
    struct kevent64_s event{};
    EV_SET64(&event, 1, EVFILT_USER, EV_ADD | EV_CLEAR, 0, 0, 0, 0, 0);
    kevent64(queue, &event, 1, nullptr, 0, 0, nullptr);
    stopping.store(false, std::memory_order_release);
    kicks.store(0), flushes.store(0);
    thread = std::thread(run);
}
void stop() {
    if (!thread.joinable()) return;
    stopping.store(true, std::memory_order_release);
    trigger();
    thread.join();
    close(queue);
    queue = -1;
}
} // namespace relay
static void request_again(unsigned index, dispatch_function_t again, int64_t) {
    requests_queued.fetch_add(1, std::memory_order_relaxed);
    (again == &kick_again ? relay::kicks : relay::flushes).fetch_or(1u << index, std::memory_order_acq_rel);
    relay::trigger();
}
static bool ask_exit(unsigned index, std::atomic<bool> &queued, dispatch_function_t again) {
    if (asking_exit) {
        if (!queued.exchange(true)) request_again(index, again, 0);
        return true;
    }
    hv_vcpu_t target = vcpu_records[index].vcpu;
    asking_exit = true;
    const bool asked = hv_vcpus_exit(&target, 1) == HV_SUCCESS;
    asking_exit = false;
    return asked;
}

static std::map<int64_t, uint64_t> svc_census;
static std::map<uint64_t, uint64_t> sysreg_sites;
// EL1_TRACE_SYSREG=2: each site's callers too, by the frame pointers (a key per chain: the return addresses' mix).
static std::map<uint64_t, std::array<uint64_t, 5>> sysreg_chains;
static std::atomic<uint64_t> demand_maps{}, linear_fills{}, linear_reflects{}, sysreg_traps{}, forced_exits{};
static std::atomic<uint64_t> adopted_pages{}, forgotten_bytes{};
// A guest left mid-run: why, set once.
static std::atomic<bool> guest_abandoned{};
static char abandon_reason[384];
// Every vCPU then leaves the VM at its next exit, those asleep woken, so the run that waits for the
// one left (a frame that needs its worker) ends with the reason rather than running on for ever: a
// 360 device worker's fault had left the emulation thread inside a frame that never ended, and the
// GUI's close waiting on it (2026-12-12).
static void note_abandoned(const char *reason) {
    static std::once_flag once;
    std::call_once(once, [&] {
        std::snprintf(abandon_reason, sizeof abandon_reason, "%s", reason);
        guest_abandoned.store(true, std::memory_order_release);
        const unsigned n = vcpus_created.load(std::memory_order_acquire);
        for (unsigned i = 0; i < n && i < max_vcpus; ++i) {
            if (!vcpu_records[i].live) continue;
            signals[i].kicked.store(true, std::memory_order_release);
            ask_exit(i, signals[i].rekick_queued, &kick_again);
            wake(i);
        }
    });
}
static std::atomic<uint64_t> payload_returns{}, host_service_calls{};
struct deferred_identity_span { uint64_t address, bytes; };
static std::vector<deferred_identity_span> deferred_identity_spans;
static uint64_t deferred_identity_fills{}, identity_copied_bytes{}, demand_races{};
// Kicks taken; kicks that found the vCPU inside an asm stub and were sent again.
static std::atomic<uint64_t> kicks_taken{}, kick_retries{};
static std::array<host_service_handler, static_cast<size_t>(host_service::count)> host_services{};
// The vCPU sampler (vcpu_sampling). A row: its kind (1 in the VM: PC, LR and frames; 2 asleep;
// 3 a system call, its number; 4 elsewhere outside the VM), then the addresses.
namespace {
// What it was doing, where (its PC, then the return addresses up its frames), and when (the VM's counter, the last word).
using vcpu_sample_row = std::array<uint64_t, 21>;
struct vcpu_sampler {
    std::atomic<bool> due{}, in_vm{};
    std::atomic<int64_t> outside{4};
    std::mutex lock;
    std::vector<vcpu_sample_row> rows;
};
vcpu_sampler vcpu_samplers[max_vcpus];
std::atomic<bool> vcpu_sampling_on{};
std::jthread vcpu_sampling_thread;

// EL1_HOST_SAMPLE=name,...: the process's threads of those names sampled too, each tick: halted, its PC and frame chain read,
// let go (row[0] 5 where it was running, 6 where it waited).
struct host_sampled {
    std::string name;
    thread_act_t thread{};
    uintptr_t stack_low{}, stack_high{};
    std::vector<vcpu_sample_row> rows;
};
std::vector<host_sampled> host_samples;

void find_host_threads() {
    const char *const names = getenv("EL1_HOST_SAMPLE");
    if (!names) return;
    thread_act_array_t list{};
    mach_msg_type_number_t count{};
    if (task_threads(mach_task_self(), &list, &count) != KERN_SUCCESS) return;
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        const pthread_t pt = pthread_from_mach_thread_np(list[i]);
        char name[64]{};
        if (pt) pthread_getname_np(pt, name, sizeof name);
        const std::string all = std::string(",") + names + ",";
        if (name[0] && all.find(std::string(",") + name + ",") != std::string::npos) {
            host_sampled h;
            h.name = name;
            h.thread = list[i];
            h.stack_high = reinterpret_cast<uintptr_t>(pthread_get_stackaddr_np(pt));
            h.stack_low = h.stack_high - pthread_get_stacksize_np(pt);
            h.rows.reserve(1 << 16);
            host_samples.push_back(std::move(h));
        } else mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(list), count * sizeof *list);
}

// No allocation or lock between the halt and the release: the thread may hold the allocator's.
void sample_host_thread(host_sampled &h) {
    thread_basic_info_data_t info{};
    mach_msg_type_number_t n = THREAD_BASIC_INFO_COUNT;
    if (thread_info(h.thread, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &n) != KERN_SUCCESS) return;
    vcpu_sample_row row{};
    row[0] = info.run_state == TH_STATE_RUNNING ? 5 : 6;
    if (thread_suspend(h.thread) != KERN_SUCCESS) return;
    arm_thread_state64_t state{};
    n = ARM_THREAD_STATE64_COUNT;
    if (thread_get_state(h.thread, ARM_THREAD_STATE64, reinterpret_cast<thread_state_t>(&state), &n) == KERN_SUCCESS) {
        row[1] = arm_thread_state64_get_pc(state);
        row[2] = arm_thread_state64_get_lr(state);
        uintptr_t fp = arm_thread_state64_get_fp(state);
        for (size_t k = 3; k + 1 < row.size() && fp >= h.stack_low && fp + 16 <= h.stack_high && !(fp & 15); ++k) {
            uint64_t frame[2];
            std::memcpy(frame, reinterpret_cast<const void *>(fp), sizeof frame);
            if (!frame[1]) break;
            row[k] = (frame[1] & 0x7fffffffffffull) - 4;
            if (frame[0] <= fp) break;
            fp = frame[0];
        }
    }
    row.back() = host_thread_counter();
    thread_resume(h.thread);
    h.rows.push_back(row);
}
} // namespace

void vcpu_sampling(bool on) {
    static const char *const spec = getenv("EL1_VCPU_SAMPLE");
    if (!spec) return;
    char dir[512]{};
    const double hz = strtod(spec, nullptr);
    if (const char *comma = strchr(spec, ',')) snprintf(dir, sizeof dir, "%s", comma + 1);
    if (hz <= 0 || hz > 20000 || !dir[0]) {
        std::fprintf(stderr, "[el1] EL1_VCPU_SAMPLE=hz,dir: %s\n", spec);
        return;
    }
    if (on) {
        if (vcpu_sampling_on.exchange(true)) return;
        for (auto &sm : vcpu_samplers) {
            const std::lock_guard held(sm.lock);
            sm.rows.clear();
            sm.rows.reserve(1 << 16);
        }
        host_samples.clear();
        find_host_threads();
        vcpu_sampling_thread = std::jthread([hz](std::stop_token stop) {
            pthread_setname_np("el1-vcpu-sampler");
            mach_timebase_info_data_t tb{};
            mach_timebase_info(&tb);
            const uint64_t period = static_cast<uint64_t>(1e9 / hz * tb.denom / tb.numer);
            uint64_t next = mach_absolute_time() + period;
            while (!stop.stop_requested()) {
                mach_wait_until(next);
                next += period;
                for (auto &h : host_samples) sample_host_thread(h);
                const unsigned n = vcpus_created.load(std::memory_order_acquire);
                for (unsigned i = 0; i < n && i < max_vcpus; ++i) {
                    if (!vcpu_records[i].live) continue;
                    vcpu_sampler &sm = vcpu_samplers[i];
                    if (sm.in_vm.load(std::memory_order_acquire)) {
                        sm.due.store(true, std::memory_order_release);
                        hv_vcpu_t v = vcpu_records[i].vcpu;
                        hv_vcpus_exit(&v, 1);
                    } else {
                        const int64_t what = sm.outside.load(std::memory_order_relaxed);
                        vcpu_sample_row row{};
                        row[0] = what == 1 ? 2 : what == 4 ? 4 : 3;
                        row[1] = row[0] == 3 ? static_cast<uint64_t>(what >> 8) : 0;
                        const std::lock_guard held(sm.lock);
                        row.back() = host_thread_counter();
                        sm.rows.push_back(row);
                    }
                }
            }
        });
        return;
    }
    if (!vcpu_sampling_on.exchange(false)) return;
    vcpu_sampling_thread = {};
    std::vector<uint64_t> addresses;
    for (unsigned i = 0; i < max_vcpus; ++i) {
        vcpu_sampler &sm = vcpu_samplers[i];
        const std::lock_guard held(sm.lock);
        if (sm.rows.empty()) continue;
        char path[600];
        snprintf(path, sizeof path, "%s/vcpu%u.csv", dir, i);
        FILE *f = fopen(path, "w");
        if (!f) { std::fprintf(stderr, "[el1] could not write %s\n", path); continue; }
        for (const auto &row : sm.rows) {
            fprintf(f, "%llu", static_cast<unsigned long long>(row[0]));
            for (size_t k = 1; k + 1 < row.size() && (k < 2 || row[k]); ++k) {
                fprintf(f, ",%llx", static_cast<unsigned long long>(row[k]));
                if (row[0] == 1) addresses.push_back(row[k]);
            }
            fputc('\n', f);
        }
        fclose(f);
        std::fprintf(stderr, "[el1] vCPU %u: %zu samples to %s\n", i, sm.rows.size(), path);
        // When each was, a line a row (a reader that keeps the slow pictures' alone: XBOX360_FLIP_TIMES).
        snprintf(path, sizeof path, "%s/vcpu%u.times", dir, i);
        if (FILE *times = fopen(path, "w")) {
            for (const auto &row : sm.rows) fprintf(times, "%llu\n", static_cast<unsigned long long>(row.back()));
            fclose(times);
        }
    }
    for (auto &h : host_samples) {
        char path[600];
        snprintf(path, sizeof path, "%s/host-%s.csv", dir, h.name.c_str());
        FILE *f = fopen(path, "w");
        snprintf(path, sizeof path, "%s/host-%s.times", dir, h.name.c_str());
        FILE *times = fopen(path, "w");
        for (const auto &row : h.rows) {
            if (f) fprintf(f, "%llu", static_cast<unsigned long long>(row[0]));
            for (size_t k = 1; k + 1 < row.size() && row[k]; ++k) {
                if (f) fprintf(f, ",%llx", static_cast<unsigned long long>(row[k]));
                addresses.push_back(row[k]);
            }
            if (f) fputc('\n', f);
            if (times) fprintf(times, "%llu\n", static_cast<unsigned long long>(row.back()));
        }
        if (f) fclose(f);
        if (times) fclose(times);
        std::fprintf(stderr, "[el1] thread %s: %zu samples\n", h.name.c_str(), h.rows.size());
        mach_port_deallocate(mach_task_self(), h.thread);
    }
    host_samples.clear();
    std::sort(addresses.begin(), addresses.end());
    addresses.erase(std::unique(addresses.begin(), addresses.end()), addresses.end());
    char path[600];
    snprintf(path, sizeof path, "%s/symbols.tsv", dir);
    if (FILE *f = fopen(path, "w")) {
        for (const uint64_t a : addresses) {
            Dl_info info{};
            if (a && dladdr(reinterpret_cast<void *>(a), &info) && info.dli_sname)
                fprintf(f, "%llx\t%llx\t%s\n", static_cast<unsigned long long>(a),
                        static_cast<unsigned long long>(a - reinterpret_cast<uint64_t>(info.dli_saddr)), info.dli_sname);
        }
        fclose(f);
    }
}

bool set_host_service(host_service service, host_service_handler handler) {
    const auto index = static_cast<size_t>(service);
    if (vm_ever_created || index >= host_services.size() || !handler.invoke ||
        !handler.request_bytes || handler.request_bytes > (1u << 20) || host_services[index].invoke) return false;
    host_services[index] = handler;
    return true;
}

int call_host_service(host_service service, void *request) {
    // A host thread outside the VM (the Xbox pull job's) is already on the host: it runs the handler itself, where
    // HVC would be an undefined instruction at EL0.
    if (!this_vcpu) {
        const auto index = static_cast<size_t>(service);
        if (index >= host_services.size() || !host_services[index].invoke) return -1;
        ++host_service_calls;
        return host_services[index].invoke(host_services[index].opaque, request);
    }
    register uint64_t operation asm("x0") = static_cast<uint64_t>(service);
    register void *payload asm("x1") = request;
    asm volatile("hvc #6" : "+r"(operation), "+r"(payload)::"cc", "memory");
    return static_cast<int>(operation);
}

static stage1_tables resident_tables;
static bool tables_ready{};
unsigned stage1_va_bits() {
    return 48;
}

const host_memory::capabilities &host_capabilities() {
    static const host_memory::capabilities capabilities{
        .resident = true, .isa = host_memory::instruction_set::aarch64,
        .remap = host_memory::remap_cost::page_table_edit,
        .ordering = host_memory::memory_ordering::tso_selectable,
        .host_page_bytes = static_cast<uint32_t>(getpagesize()), .granule_bytes = 4096,
        .address_bits = static_cast<uint8_t>(stage1_va_bits()), .vcpus = max_vcpus,
        .process_mapping = true, .in_place_service = true, .fault_direction = true};
    return capabilities;
}

static std::unordered_map<uint32_t, void *> linear_stage2_pages;

bool set_linear_memory_backend(const linear_memory_backend *backend) {
    if (vm_ever_created || resident_backend.fault) return false;
    linear_backend = backend ? *backend : linear_memory_backend{};
    return true;
}

bool set_resident_memory_backend(const resident_memory_backend *backend) {
    if (vm_ever_created || linear_backend.fault) return false;
    resident_backend = backend ? *backend : resident_memory_backend{};
    return true;
}

bool add_resident_memory_backing(void *host, size_t bytes) {
    const uintptr_t base = reinterpret_cast<uintptr_t>(host);
    const size_t granule = static_cast<size_t>(getpagesize());
    if (vm_ever_created || !host || !bytes || granule < 4096 ||
        (granule & (granule - 1)) || ((base | bytes) & (granule - 1)) ||
        base + bytes < base || bytes > (1ull << 32) - resident_backing_bytes)
        return false;
    for (const auto &span : resident_backings)
        if (base < span.host + span.bytes && span.host < base + bytes) return false;
    if (!identity_memory::add(host, bytes)) return false;
    resident_backings.push_back({base, bytes, 0});
    resident_backing_bytes += bytes;
    return true;
}

bool add_resident_memory_window(void *pointer, size_t bytes) {
    const auto address = reinterpret_cast<uintptr_t>(pointer);
    if (vm_ever_created || !bytes || ((address | bytes) & 4095) ||
        address >= (1ull << 48) || bytes > (1ull << 48) - address) return false;
    resident_windows.push_back({address, bytes});
    return true;
}

static void request_flush();

// TLB invalidation is an EL1 instruction: only a thread inside the VM edits a table and invalidates at once. Any
// other (the GPU's pull job, the DSP worker; a vCPU's own thread between its exits) edits it and has every vCPU
// invalidate all of EL1 before it next runs guest code (request_flush).
bool map_resident_memory(uint64_t address, const void *backing_page, size_t bytes,
                         bool writable) {
    const uintptr_t backing = reinterpret_cast<uintptr_t>(backing_page);
    if (!tables_ready || ((address | backing | bytes) & 4095) || !bytes) return false;
    const bool inside = running_guest_code();
    bool mapped = false;
    {
        const runtime_guard held;
        for (const auto &span : resident_backings) {
            if (backing < span.host || backing - span.host >= span.bytes ||
                bytes > span.bytes - (backing - span.host)) continue;
            if (!resident_tables.map(address, span.ipa + backing - span.host, bytes, writable, inside))
                return false;
            resident_stats.mappings += bytes / 4096;
            mapped = true;
            break;
        }
    }
    // The flush asked for with the runtime's lock let go (here and below): it asks each vCPU to exit (hv_vcpus_exit takes
    // the framework's lock), and a vCPU's thread between its exits may be waiting for the runtime's lock. A host thread
    // (the 360's command processor re-arming the RAM write log's pages) had held one waiting for the other.
    if (mapped && !inside) request_flush();
    return mapped;
}

bool map_resident_linear_page(uint32_t linear, const void *backing, bool writable) {
    return map_resident_memory(linear, backing, 4096, writable);
}

bool protect_resident_memory(uint64_t address, size_t bytes, bool readable, bool writable) {
    const bool inside = running_guest_code();
    {
        const runtime_guard held;
        if (!tables_ready || !resident_tables.protect(address, bytes, readable, writable, inside)) return false;
    }
    if (!inside) request_flush();
    return true;
}

bool unmap_resident_memory(uint64_t address, size_t bytes) {
    const bool inside = running_guest_code();
    {
        const runtime_guard held;
        if (!tables_ready || !resident_tables.unmap(address, bytes, inside)) return false;
    }
    if (!inside) request_flush();
    return true;
}

void allow_host_thread_edits() { host_thread_edits.store(true, std::memory_order_seq_cst); }

static bool in_exception_stub(uint64_t pc);
extern "C" void el1_in_place_entry();
extern "C" void el1_in_place_stubs_end();
static in_place_service in_place_handler{};
static void *in_place_opaque{};
void set_in_place_service(in_place_service service, void *opaque) {
    in_place_handler = service;
    in_place_opaque = opaque;
}

// Hardware watchpoints (el1_host.h). The slots as every vCPU arms them: a vCPU loads them into its
// debug registers before it next enters (apply_watchpoints) and, while one is armed, has its debug
// exceptions trapped out to the run loop (hv_vcpu_set_trap_debug_exceptions). A watchpoint's exit
// (EC 0x34, before the access) calls the handler, then the vCPU steps that one instruction with
// its watchpoints off (MDSCR_EL1.SS and PSTATE.SS); the step's exit (EC 0x32) arms them again.
struct watch_slot {
    uint64_t value{}, control{};
};
static constexpr unsigned max_watch_slots = 16;
static std::mutex watch_mutex;
static watch_slot watch_slots[max_watch_slots];
static std::atomic<uint64_t> watch_generation{1};
static watch_handler watch_callback{};
static void *watch_opaque{};
static std::atomic<uint64_t> watch_hits{};
static std::atomic<uint64_t> watch_vcpus{~0ull};
// MDSCR_EL1: SS (software step) bit 0, MDE (breakpoints and watchpoints) bit 15. PSTATE.SS: bit 21.
static constexpr uint64_t MDSCR_SS = 1, MDSCR_MDE = 1u << 15, PSTATE_SS = 1u << 21;

// Read as the VM is made, outside it (a Hypervisor call from guest code is not one the VM forwards).
static std::atomic<unsigned> watch_slot_count{};
static void read_watchpoint_count() {
    hv_vcpu_config_t config = hv_vcpu_config_create();
    uint64_t dfr0{};
    const bool ok = config && hv_vcpu_config_get_feature_reg(config, HV_FEATURE_REG_ID_AA64DFR0_EL1, &dfr0) == HV_SUCCESS;
    if (config) os_release(config);
    // ID_AA64DFR0_EL1.WRPs (bits 20-23): watchpoints less one.
    watch_slot_count.store(ok ? std::min(static_cast<unsigned>((dfr0 >> 20) & 0xF) + 1, max_watch_slots) : 0u,
                           std::memory_order_release);
}

static bool running_guest_code();
unsigned watchpoint_count() {
    // Asked outside the VM before it was made: read now (inside it, only what the VM's making read).
    if (!watch_slot_count.load(std::memory_order_acquire) && !running_guest_code()) read_watchpoint_count();
    return watch_slot_count.load(std::memory_order_acquire);
}

bool set_watchpoint(unsigned slot, uint64_t address, uint64_t bytes, bool read, bool write) {
    if (slot >= watchpoint_count() || !bytes || (!read && !write)) return false;
    // DBGWCRn_EL1: E (bit 0), PAC 0b11 (EL1 and EL0, bits 1-2), LSC (loads bit 3, stores bit 4), BAS
    // (the doubleword's bytes, bits 5-12), MASK (low address bits ignored, bits 24-28; BAS all ones).
    uint64_t value{}, bas{}, mask{};
    if ((address & 7) + bytes <= 8) {
        value = address & ~7ull;
        bas = ((1ull << bytes) - 1) << (address & 7);
    } else {
        if (bytes < 8 || (bytes & (bytes - 1)) || (address & (bytes - 1)) || bytes > (1ull << 31)) return false;
        value = address;
        bas = 0xFF;
        mask = static_cast<uint64_t>(__builtin_ctzll(bytes));
    }
    const uint64_t control = 1 | (3u << 1) | ((read ? 1u : 0u) << 3) | ((write ? 1u : 0u) << 4) | (bas << 5) | (mask << 24);
    {
        const std::lock_guard held(watch_mutex);
        watch_slots[slot] = {value, control};
    }
    watch_generation.fetch_add(1, std::memory_order_acq_rel);
    return true;
}

void clear_watchpoint(unsigned slot) {
    if (slot >= max_watch_slots) return;
    {
        const std::lock_guard held(watch_mutex);
        watch_slots[slot] = {};
    }
    watch_generation.fetch_add(1, std::memory_order_acq_rel);
}

void set_watch_handler(watch_handler handler, void *opaque) {
    watch_opaque = opaque;
    watch_callback = handler;
}

void set_watch_vcpus(uint64_t mask) {
    if (watch_vcpus.exchange(mask, std::memory_order_acq_rel) != mask) watch_generation.fetch_add(1, std::memory_order_acq_rel);
}

// The slots into this vCPU's debug registers (armed, or each off while it steps past a hit), and
// its debug exceptions trapped while any is armed. On the vCPU's own thread.
static bool apply_watchpoints(hv_vcpu_t vcpu, unsigned index, uint64_t &applied, bool armed) {
    watch_slot slots[max_watch_slots];
    uint64_t generation;
    {
        const std::lock_guard held(watch_mutex);
        std::copy(std::begin(watch_slots), std::end(watch_slots), slots);
        generation = watch_generation.load(std::memory_order_acquire);
    }
    // A vCPU left out (set_watch_vcpus) arms none.
    if (index >= 64 || !((watch_vcpus.load(std::memory_order_acquire) >> index) & 1))
        for (watch_slot &slot : slots) slot = {};
    bool any = false;
    const unsigned count = watchpoint_count();
    for (unsigned n = 0; n < count; ++n) {
        const auto wvr = static_cast<hv_sys_reg_t>(HV_SYS_REG_DBGWVR0_EL1 + 8 * n), wcr = static_cast<hv_sys_reg_t>(HV_SYS_REG_DBGWCR0_EL1 + 8 * n);
        if (hv_vcpu_set_sys_reg(vcpu, wvr, slots[n].value) != HV_SUCCESS) return false;
        if (hv_vcpu_set_sys_reg(vcpu, wcr, armed ? slots[n].control : slots[n].control & ~1ull) != HV_SUCCESS) return false;
        any |= (slots[n].control & 1) != 0;
    }
    uint64_t mdscr{};
    if (hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_MDSCR_EL1, &mdscr) != HV_SUCCESS) return false;
    mdscr = any ? mdscr | MDSCR_MDE : mdscr & ~MDSCR_MDE;
    if (hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MDSCR_EL1, mdscr) != HV_SUCCESS) return false;
    if (hv_vcpu_set_trap_debug_exceptions(vcpu, any) != HV_SUCCESS) return false;
    applied = generation;
    return true;
}

extern "C" void el1_in_place_service(const fault_context *context) {
    if (in_place_handler) in_place_handler(in_place_opaque, *context);
}

void timer_registers::timer_state(uint64_t &ctl, uint64_t &cval, uint64_t &counter, bool &masked) const {
    const hv_vcpu_t cpu = *static_cast<hv_vcpu_t *>(vcpu);
    uint64_t offset{};
    hv_vcpu_get_sys_reg(cpu, HV_SYS_REG_CNTV_CTL_EL0, &ctl);
    hv_vcpu_get_sys_reg(cpu, HV_SYS_REG_CNTV_CVAL_EL0, &cval);
    hv_vcpu_get_vtimer_offset(cpu, &offset);
    counter = mach_absolute_time() - offset;
    masked = false;
    hv_vcpu_get_vtimer_mask(cpu, &masked);
}

bool timer_registers::enter_in_place() const {
    if (!in_place_handler) return false;
    const hv_vcpu_t cpu = *static_cast<hv_vcpu_t *>(vcpu);
    uint64_t pc{}, pstate{};
    hv_vcpu_get_reg(cpu, HV_REG_PC, &pc);
    if (in_exception_stub(pc)) return false;
    hv_vcpu_get_reg(cpu, HV_REG_CPSR, &pstate);
    hv_vcpu_set_sys_reg(cpu, HV_SYS_REG_ELR_EL1, pc);
    hv_vcpu_set_sys_reg(cpu, HV_SYS_REG_SPSR_EL1, pstate);
    hv_vcpu_set_reg(cpu, HV_REG_PC, reinterpret_cast<uint64_t>(&el1_in_place_entry));
    return true;
}

static void redirect_to_checkpoint_tlbi(hv_vcpu_t cpu, uint64_t pc) {
    uint64_t pstate{};
    hv_vcpu_get_reg(cpu, HV_REG_CPSR, &pstate);
    hv_vcpu_set_sys_reg(cpu, HV_SYS_REG_ELR_EL1, pc);
    hv_vcpu_set_sys_reg(cpu, HV_SYS_REG_SPSR_EL1, pstate);
    hv_vcpu_set_reg(cpu, HV_REG_PC, vcpu_count > 1 ? reinterpret_cast<uint64_t>(&el1_checkpoint_tlbi_is)
                                                   : reinterpret_cast<uint64_t>(&el1_checkpoint_tlbi));
}

// From the timer or kick handler, the vCPU stopped: arm one of its own pages, then the vCPU runs
// the TLBI stub before the interrupted instruction. A further page armed in the same stop finds
// the stub already on its way and joins its list (four; past that, all of EL1).
bool timer_registers::protect_guard(unsigned index) const {
    guard_state *const guard = own_guard(index);
    if (!guard || !tables_ready) return false;
    // The vCPU stopped while its guest code held the runtime's lock (arming or disarming a page of
    // its own): this thread's guard would nest into the guest's unseen and race its depth. Refused:
    // the caller tries again shortly.
    if (vcpu_count > 1 && runtime_lock.owner.load(std::memory_order_acquire) == reinterpret_cast<uintptr_t>(pthread_self()))
        return false;
    const hv_vcpu_t cpu = *static_cast<hv_vcpu_t *>(vcpu);
    uint64_t pc{};
    hv_vcpu_get_reg(cpu, HV_REG_PC, &pc);
    const bool redirected = pc == reinterpret_cast<uint64_t>(&el1_checkpoint_tlbi) ||
                            pc == reinterpret_cast<uint64_t>(&el1_checkpoint_tlbi_is);
    if (!redirected && in_exception_stub(pc)) return false;
    const runtime_guard held;
    if (!guard->armed.load(std::memory_order_relaxed) &&
        !resident_tables.protect(guard->page, 4096, true, false, false))
        return false;
    guard->armed.store(true, std::memory_order_relaxed);
    vcpu_guards &own = guards[this_vcpu - vcpu_records];
    if (redirected) {
        if (own.tlbi_count && own.tlbi_count < 4) own.tlbi_vpns[own.tlbi_count++] = guard->page >> 12;
        else own.tlbi_count = 0;
    } else {
        own.tlbi_count = 1;
        own.tlbi_vpns[0] = guard->page >> 12;
        redirect_to_checkpoint_tlbi(cpu, pc);
    }
    return true;
}

bool timer_registers::protect_checkpoint() const { return protect_guard(0); }

// A page registered once the VM exists, above one vCPU, gets its own leaf at once (see enter()).
static bool prepare_guard_leaf(uint64_t page) {
    return !tables_ready || vcpu_count < 2 || resident_tables.prepare_leaf(page, running_guest_code());
}

// From guest code, one of the calling vCPU's own pages: the edit and its invalidation, done on
// return.
bool protect_guard(unsigned index) {
    if (!running_guest_code() || !tables_ready) return false;
    guard_state *const guard = own_guard(index);
    if (!guard) return false;
    const runtime_guard held;
    if (!guard->armed.load(std::memory_order_relaxed) &&
        !resident_tables.protect(guard->page, 4096, true, false, true))
        return false;
    guard->armed.store(true, std::memory_order_relaxed);
    return true;
}

bool protect_checkpoint() { return protect_guard(0); }

static kick_handler kick_hook{};
static void *kick_opaque{};
void set_kick_handler(kick_handler handler, void *opaque) {
    kick_hook = handler;
    kick_opaque = opaque;
}

// hv_vcpus_exit on a vCPU out of hv_vcpu_run is kept: its next run exits at once (measured), so
// a kick is never lost, however it falls against the run loop's check of the flag.
// EL1_LATE_LOG=ms (a debugging aid): each sleep that ended that late, each exit the host held that long, and (woke, from
// the guest) each entry that took that long to reach guest code.
static double late_ms(uint64_t ticks) {
    static const mach_timebase_info_data_t tb = [] { mach_timebase_info_data_t b{}; mach_timebase_info(&b); return b; }();
    return static_cast<double>(ticks) * tb.numer / tb.denom / 1e6;
}
static const uint64_t late_log_ticks = [] {
    const char *const asked = getenv("EL1_LATE_LOG");
    return asked ? static_cast<uint64_t>(strtod(asked, nullptr) / late_ms(1)) : 0;
}();
static std::array<std::atomic<uint64_t>, max_vcpus> run_started{};
void woke() {
    if (!late_log_ticks) return;
    const unsigned v = current_vcpu();
    uint64_t now;
    asm volatile("isb; mrs %0, cntvct_el0" : "=r"(now));
    const uint64_t from = v < max_vcpus ? run_started[v].load(std::memory_order_relaxed) : 0;
    if (from && now > from && now - from > late_log_ticks)
        fprintf(stderr, "[el1 late] vCPU %u at %.2f ms: its entry took %.2f ms to reach guest code\n", v, late_ms(now), late_ms(now - from));
}

bool kick(unsigned vcpu) {
    if (vcpu_count < 2 || vcpu >= vcpus_created) return false;
    signals[vcpu].kicked.store(true, std::memory_order_release);
    return ask_exit(vcpu, signals[vcpu].rekick_queued, &kick_again);
}

static void kick_again(void *context) {
    const queued_request request;
    const auto index = static_cast<unsigned>(reinterpret_cast<uintptr_t>(context));
    signals[index].rekick_queued.store(false);
    if (vm_live && signals[index].kicked.load()) {
        hv_vcpu_t target = vcpu_records[index].vcpu;
        hv_vcpus_exit(&target, 1);
    }
}

// A table edited outside the VM: every vCPU invalidates all of EL1 before it next runs guest code. hv_vcpus_exit
// stops one in the VM, and on one out of hv_vcpu_run it is kept (kick), so the run loop always sees the flag first.
static void request_flush() {
    const unsigned created = vcpus_created.load(std::memory_order_acquire);
    for (unsigned index = 0; index < created && index < max_vcpus; ++index) {
        signals[index].flush.store(true, std::memory_order_seq_cst);
        ask_exit(index, signals[index].reflush_queued, &flush_again);
    }
}

void settle_resident_edits() {
    const unsigned created = vcpus_created.load(std::memory_order_acquire);
    uint64_t start = 0;
    for (unsigned index = 0; index < created && index < max_vcpus; ++index) {
        if (this_vcpu == &vcpu_records[index]) continue; // its own: it is outside guest code, here
        vcpu_signals &s = signals[index];
        while (s.flush.load(std::memory_order_seq_cst) && s.in_guest.load(std::memory_order_seq_cst)) {
            if (!start) start = mach_absolute_time();
            else if (mach_absolute_time() - start > 2400000) { // ~100 ms at 24 MHz
                static std::atomic<bool> said{};
                if (!said.exchange(true))
                    std::fprintf(stderr, "[el1-host] a table edit outside the VM: vCPU %u had not taken its invalidation after 100 ms; "
                                         "not waited for further\n", index);
                break;
            }
            __builtin_arm_yield();
        }
    }
}

static void flush_again(void *context) {
    const queued_request request;
    const auto index = static_cast<unsigned>(reinterpret_cast<uintptr_t>(context));
    signals[index].reflush_queued.store(false);
    if (vm_live && signals[index].flush.load()) {
        hv_vcpu_t target = vcpu_records[index].vcpu;
        hv_vcpus_exit(&target, 1);
    }
}

// Before the vCPU runs guest code: the invalidation a table edit outside the VM asked for, through the checkpoint's
// TLBI stub with all of EL1, or widened to it where the vCPU is already on its way there. Not while the vCPU stands
// inside one of the runtime's asm stubs (ELR/SPSR live there): then it comes again shortly, as a kick does.
static void take_flush(hv_vcpu_t &cpu, unsigned index) {
    vcpu_signals &s = signals[index];
    uint64_t pc{};
    hv_vcpu_get_reg(cpu, HV_REG_PC, &pc);
    const bool redirected = pc == reinterpret_cast<uint64_t>(&el1_checkpoint_tlbi) ||
                            pc == reinterpret_cast<uint64_t>(&el1_checkpoint_tlbi_is);
    if (!redirected && in_exception_stub(pc)) {
        if (!s.reflush_queued.exchange(true)) request_again(index, &flush_again, 5 * NSEC_PER_USEC);
        return;
    }
    if (!s.flush.exchange(false, std::memory_order_acquire)) return;
    guards[index].tlbi_count = 0; // the whole TLB (none listed)
    if (!redirected) redirect_to_checkpoint_tlbi(cpu, pc);
}

// Before the vCPU runs guest code: a kick's handler, unless the vCPU stopped inside one of the
// runtime's asm stubs (ELR/SPSR live there, so its handler could not redirect it); then the kick
// waits and comes again shortly.
static void take_kick(hv_vcpu_t &cpu, unsigned index) {
    vcpu_signals &s = signals[index];
    uint64_t pc{};
    hv_vcpu_get_reg(cpu, HV_REG_PC, &pc);
    // Guest code stopped inside the runtime's lock (a guard page armed or disarmed from guest code)
    // holds it as this thread: the handler's own guard would nest into it unseen by the guest's,
    // whose depth it races. Likewise later.
    const bool in_runtime_lock =
        vcpu_count > 1 && runtime_lock.owner.load(std::memory_order_acquire) == reinterpret_cast<uintptr_t>(pthread_self());
    if (in_runtime_lock || in_exception_stub(pc)) {
        if (!s.rekick_queued.exchange(true)) {
            ++kick_retries;
            request_again(index, &kick_again, 5 * NSEC_PER_USEC);
        }
        return;
    }
    if (!s.kicked.exchange(false, std::memory_order_acquire)) return;
    ++kicks_taken;
    if (kick_hook) kick_hook(kick_opaque, pc, timer_registers{&cpu});
}

void unprotect_guard(unsigned index) {
    guard_state *const guard = own_guard(index);
    if (!guard || !guard->armed.load(std::memory_order_relaxed)) return;
    const runtime_guard held;
    if (!resident_tables.protect(guard->page, 4096, true, true, true)) __builtin_trap();
    guard->armed.store(false, std::memory_order_relaxed);
}

void unprotect_checkpoint() { unprotect_guard(0); }

resident_memory_stats get_resident_memory_stats() {
    auto stats = resident_stats;
    stats.table_bytes = resident_tables.used_bytes();
    return stats;
}

extern "C" bool el1_resident_data_abort(fault_context *context, uint64_t address,
                                       uint64_t syndrome) {
    __atomic_fetch_add(&resident_stats.faults, 1, __ATOMIC_RELAXED);
    const vcpu_guards *own;
    asm volatile("mrs %0, TPIDR_EL1" : "=r"(own));
    for (const guard_state &guard : own->pages)
        if (guard.handler && address - guard.page < 4096) {
            // What the kicking thread wrote first.
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            return guard.handler(guard.opaque, address, *context) && context->sp && !(context->sp & 15);
        }
    return resident_backend.fault &&
           resident_backend.fault(resident_backend.opaque, address, syndrome, *context) &&
           context->sp && !(context->sp & 15);
}

void flush_linear_memory() {
    const runtime_guard held;
    if (tables_ready && !resident_tables.unmap(0, 1ull << 32, true)) __builtin_trap();
}

void invalidate_linear_memory(uint32_t linear) {
    const runtime_guard held;
    if (tables_ready && !resident_tables.unmap(linear & ~4095u, 4096, true)) __builtin_trap();
}

static inline void commpage_refresh() {
    static const bool freeze = [] {
        const char *v = test_env("EL1_COMMPAGE_FREEZE");
        return v && strtoull(v, nullptr, 10) != 0;
    }();
    if (!freeze && commpage_copy) memcpy(commpage_copy, reinterpret_cast<const void *>(EL1_COMMPAGE), 4096);
}

// Each vCPU's translation, on before its first instruction: with it off an address is a guest-physical one, which is
// not where the process's memory is.
static struct { uint64_t ttbr0, tcr, mair; } translation;

#define EL1_CHECK(call)                                                                  \
    do {                                                                                 \
        hv_return_t rc_ = (call);                                                        \
        if (rc_ != HV_SUCCESS) {                                                         \
            fprintf(stderr, "[el1] FATAL %s:%d: %s = 0x%x\n", __FILE__, __LINE__, #call, \
                    (unsigned)rc_);                                                      \
            return -1;                                                                   \
        }                                                                                \
    } while (0)

extern "C" {
void el1_guest_entry();
void el1_guest_vectors();
void el1_resident_abort_entry();
void el1_host_abort_entry();
void (*el1_abort_handler)();
// syscall: x0-x7 + x16, svc #0x80, x0/x1/carry. The kernel preserves callee-saved registers.
struct el1_svc_frame { uint64_t x[8]; uint64_t x16; uint64_t r0, r1; uint64_t carry; };
void el1_do_svc(el1_svc_frame *);
}

asm(".globl _el1_guest_entry, _el1_guest_vectors, _el1_do_svc\n"
    ".p2align 2\n"
    "_el1_guest_entry:\n"
    // The vCPU's own: x0 the argument, x1 the payload, x2 its stack's top.
    "  mov  sp, x2\n"
    "  blr  x1\n"
    "  hvc  #1\n"
    "  b    .\n"
    ".p2align 11\n"
    "_el1_guest_vectors:\n"
    ".rept 4\n"
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  mrs  x22, FAR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".balign 0x80\n"
    ".endr\n"
    "  sub  sp, sp, #128\n" // Darwin's leaf red zone
    "  stp  x9, x17, [sp, #-16]!\n"
    "  mrs  x17, ESR_EL1\n" // EL1h sync
    "  lsr  x9, x17, #26\n"
    "  cmp  x9, #0x15\n" // SVC64
    "  b.eq 41f\n"
    "  cmp  x9, #0x25\n" // data abort from EL1
    "  b.eq 42f\n"
    "  ldp  x9, x17, [sp], #16\n"
    "  add  sp, sp, #128\n"
    "  b    40f\n"
    "41:\n"
    "  ldp  x9, x17, [sp], #16\n"
    "  add  sp, sp, #128\n"
    "  hvc  #4\n"
    "  eret\n"
    "42:\n"
    "  adrp x9, _el1_abort_handler@PAGE\n"
    "  ldr  x9, [x9, _el1_abort_handler@PAGEOFF]\n"
    "  br   x9\n"
    "40:\n"
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  mrs  x22, FAR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".balign 0x80\n"
    ".rept 11\n"
    "  mrs  x20, ESR_EL1\n"
    "  mrs  x21, ELR_EL1\n"
    "  mrs  x22, FAR_EL1\n"
    "  hvc  #0xF\n"
    "  b    .\n"
    ".balign 0x80\n"
    ".endr\n"
    ".globl _el1_host_abort_entry\n"
    "_el1_host_abort_entry:\n"
    "  ldp  x9, x17, [sp], #16\n"
    "  add  sp, sp, #128\n"
    "  hvc  #5\n"
    "  sub  sp, sp, #128\n"
    "  stp  x9, x17, [sp, #-16]!\n"
    "  mrs  x9, FAR_EL1\n"
    "  lsr  x9, x9, #12\n"
    "  dsb  ishst\n"
    "  tlbi vmalle1\n"
    "  dsb  ish\n"
    "  isb\n"
    "  ldp  x9, x17, [sp], #16\n"
    "  add  sp, sp, #128\n"
    "  eret\n"
    "_el1_do_svc:\n"
    "  stp  x29, x30, [sp, #-32]!\n"
    "  stp  x19, x20, [sp, #16]\n"
    "  mov  x19, x0\n"
    "  ldp  x0, x1, [x19]\n"
    "  ldp  x2, x3, [x19, #16]\n"
    "  ldp  x4, x5, [x19, #32]\n"
    "  ldp  x6, x7, [x19, #48]\n"
    "  ldr  x16, [x19, #64]\n"
    "  svc  #0x80\n"
    "  stp  x0, x1, [x19, #72]\n"
    "  cset x0, cs\n"
    "  str  x0, [x19, #88]\n"
    "  ldp  x19, x20, [sp, #16]\n"
    "  ldp  x29, x30, [sp], #32\n"
    "  ret\n"
    ".globl _el1_runtime_stubs_end\n"
    "_el1_runtime_stubs_end:\n");
extern "C" void el1_runtime_stubs_end();
extern "C" void el1_resident_abort_stubs_end();
static bool in_exception_stub(uint64_t pc) {
    const auto within = [pc](void (*begin)(), void (*end)()) {
        return pc >= reinterpret_cast<uint64_t>(begin) && pc < reinterpret_cast<uint64_t>(end);
    };
    return within(&el1_guest_entry, &el1_runtime_stubs_end) ||
           within(&el1_resident_abort_entry, &el1_resident_abort_stubs_end) ||
           within(&el1_checkpoint_tlbi, &el1_checkpoint_tlbi_end) ||
           within(&el1_in_place_entry, &el1_in_place_stubs_end);
}

// A direct hv_vm_map of a file-backed exec page panics SPTM.
static bool host_range_file_backed(uint64_t addr, uint64_t size) {
    const uint64_t end = addr + size;
    if (!size || end <= addr) return true;
    while (addr < end) {
        mach_vm_address_t a;
        mach_vm_size_t s = 0;
        uint32_t depth = 0;
        vm_region_submap_short_info_data_64_t info{};
        for (;;) {
            // A submap lookup returns its base, not necessarily our page.
            a = addr;
            mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
            if (mach_vm_region_recurse(mach_task_self(), &a, &s, &depth,
                                       reinterpret_cast<vm_region_recurse_info_t>(&info), &count) != KERN_SUCCESS)
                return true;
            if (info.is_submap) { ++depth; continue; }
            break;
        }
        if (a > addr || !s || a + s <= addr || info.external_pager) return true;
        addr = std::min<uint64_t>(end, a + s);
    }
    return false;
}

// Any of the range TPRO: memory the OS writes only while its thread allows it, read-only to any other code. The VM
// may not map it (the mapping audit refuses it), and could write it there unchecked.
static bool host_range_tpro(uint64_t addr, uint64_t size) {
    const uint64_t end = addr + size;
    if (!size || end <= addr) return false;
    while (addr < end) {
        mach_vm_address_t a;
        mach_vm_size_t s = 0;
        uint32_t depth = 0;
        vm_region_submap_short_info_data_64_t info{};
        for (;;) {
            a = addr;
            mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
            if (mach_vm_region_recurse(mach_task_self(), &a, &s, &depth,
                                       reinterpret_cast<vm_region_recurse_info_t>(&info), &count) != KERN_SUCCESS)
                return false;
            if (info.is_submap) { ++depth; continue; }
            break;
        }
        // A hole is the mapping's own failure to report, not a copy's.
        if (a > addr || !s || a + s <= addr) return false;
        if (info.flags & VM_REGION_FLAG_TPRO_ENABLED) return true;
        addr = std::min<uint64_t>(end, a + s);
    }
    return false;
}

// Host memory into the VM for the process address `address`: the memory there, or a copy of it. Each stretch at
// consecutive places is one mapping. A vCPU that still has the memory nowhere faults there and invalidates for itself
// (enter): none is made to exit for it here, where this thread's guest code may be inside hv_vcpus_exit, with its lock.
static hv_return_t map_for_process(void *host, uint64_t address, size_t bytes, hv_memory_flags_t flags,
                                   const char *purpose, bool *policy_rejected = nullptr) {
    const runtime_guard held;
    const uint64_t used = physical_memory::used_bytes();
    if (!physical_memory::place(address, bytes)) return HV_NO_RESOURCES;
    if (tables_ready && physical_memory::used_bytes() != used) resident_tables.placed(address, bytes);
    for (size_t done = 0; done < bytes;) {
        const size_t length = physical_memory::run(address + done, bytes - done);
        const hv_return_t rc = mapping_audit::map(static_cast<uint8_t *>(host) + done, address + done,
                                                  physical_memory::of(address + done), length, flags, purpose,
                                                  policy_rejected);
        if (rc != HV_SUCCESS) {
            if (done) mapping_audit::unmap_process_memory(address, done);
            return rc;
        }
        done += length;
    }
    return HV_SUCCESS;
}

// Memory the VM gets at its first touch, a page at a time. Its place it has from the start, so that its entries never
// change.
static bool defer(uint64_t address, uint64_t bytes, uint64_t &deferred) {
    if (!physical_memory::place(address, bytes)) return false;
    deferred_identity_spans.push_back({address, bytes});
    deferred += bytes;
    return true;
}

static bool map_process_region(uint64_t addr, uint64_t size, int prot, uint64_t *copied,
                               uint64_t *deferred = nullptr) {
    if (!identity_memory::contains(addr, size)) {
        std::fprintf(stderr, "[el1] refusing unregistered process memory %#llx + %#llx\n",
                     static_cast<unsigned long long>(addr), static_cast<unsigned long long>(size));
        return false;
    }
    const uint64_t end = addr + size;
    const uint64_t next = code_memory::boundary_after(addr, end);
    if (next < end)
        return map_process_region(addr, next - addr, prot, copied, deferred) &&
               map_process_region(next, end - next, prot, copied, deferred);
    // File-backed executable pages must never reach hv_vm_map: SPTM panics with
    // VIOLATION_ILLEGAL_MAPPING_TYPE instead of returning an error. macOS's own read-only pages come as copies too,
    // made at the VM's first touch: a copy is ordinary memory, whatever type a macOS gives the page (macOS 27.3 made a
    // shared-cache region TPRO, which the VM may not map, issue 123), and so does TPRO memory anywhere. Other writable
    // memory stays live: the host shares it.
    const bool executable_file = (prot & VM_PROT_EXECUTE) && host_range_file_backed(addr, size), tpro = host_range_tpro(addr, size);
    if (executable_file || tpro || (!(prot & VM_PROT_WRITE) && identity_memory::in_shared_cache(addr, size))) {
        if (deferred) return defer(addr, size, *deferred);
        void *copy = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (copy == MAP_FAILED) return false;
        memcpy(copy, reinterpret_cast<const void *>(addr), size);
        hv_memory_flags_t efl = HV_MEMORY_READ;
        if (prot & VM_PROT_EXECUTE) efl |= HV_MEMORY_EXEC;
        // TPRO memory may report itself writable; its copy is read-only (a write there is refused at the fault).
        if ((prot & VM_PROT_WRITE) && !tpro) efl |= HV_MEMORY_WRITE;
        const hv_return_t erc = map_for_process(copy, addr, size, efl, executable_file ? "process-exec-copy" : "process-system-copy");
        if (erc != HV_SUCCESS) munmap(copy, size);
        else {
            identity_copies.push_back({copy, size});
            if (copied) *copied += size;
        }
        return erc == HV_SUCCESS;
    }
    hv_memory_flags_t fl = HV_MEMORY_READ;
    if (prot & VM_PROT_WRITE) fl |= HV_MEMORY_WRITE;
    if (prot & VM_PROT_EXECUTE) fl |= HV_MEMORY_EXEC;
    if (code_memory::contains(addr, size)) fl |= HV_MEMORY_EXEC;
    bool policy_rejected{};
    hv_return_t rc = map_for_process(reinterpret_cast<void *>(addr), addr, size, fl,
        code_memory::contains(addr, size) ? "process-code-pool" : "process", &policy_rejected);
    // A read-only file may need an ordinary anonymous copy for HVF.
    if (rc != HV_SUCCESS && !policy_rejected && !(prot & VM_PROT_WRITE)) {
        if (deferred) return defer(addr, size, *deferred);
        void *copy = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (copy != MAP_FAILED) {
            memcpy(copy, reinterpret_cast<const void *>(addr), size);
            rc = map_for_process(copy, addr, size, fl, "process-copy");
            if (rc != HV_SUCCESS) munmap(copy, size);
            else {
                identity_copies.push_back({copy, size});
                if (copied) *copied += size;
            }
        }
    }
    return rc == HV_SUCCESS;
}

bool available() {
    // The entitlement decides at hv_vm_create time.
    return true;
}

void mark_process_layout() {
    if (vm_ever_created) return;
    process_layout.marked = true;
    process_layout.windows = resident_windows.size();
    process_layout.backings = resident_backings.size();
    process_layout.backing_bytes = resident_backing_bytes;
    process_layout.identity = identity_memory::snapshot();
}

bool restartable() { return process_layout.marked && !vm_live && !vm_ever_created; }
void note_progress() {}

void forget_memory(void *pointer, size_t bytes) {
    // Never re-entered from inside itself.
    static thread_local bool forgetting = false;
    if (forgetting || !pointer || !bytes || running_guest_code()) return;
    forgetting = true;
    const auto granule = static_cast<uint64_t>(getpagesize());
    const uint64_t address = reinterpret_cast<uint64_t>(pointer) & ~(granule - 1);
    const uint64_t end = (reinterpret_cast<uint64_t>(pointer) + bytes + granule - 1) & ~(granule - 1);
    if (identity_memory::forget(address, end - address) && vm_live)
        forgotten_bytes += mapping_audit::unmap_process_memory(address, end - address);
    forgetting = false;
}

const char *abandoned_reason() {
    return guest_abandoned.load(std::memory_order_acquire) ? abandon_reason : nullptr;
}

void abandon_guest(const char *reason) { note_abandoned(reason); }

[[noreturn]] void leave(int status) {
    // A pipe a harness reads; its lock may be the abandoned guest's, on another thread.
    if (!ftrylockfile(stdout)) {
        std::fflush(stdout);
        funlockfile(stdout);
    }
    _exit(status);
}

static void release_session() {
    if (!process_layout.marked) return;
    if (stage1_root) munmap(stage1_root, stage1_root_bytes);
    if (stage1_pool) munmap(stage1_pool, stage1_pool_bytes);
    for (vcpu_record &record : vcpu_records)
        if (record.stack) munmap(record.stack, guest_stack_bytes);
    if (commpage_copy) munmap(commpage_copy, 16384);
    stage1_root = stage1_pool = commpage_copy = nullptr;
    for (vcpu_record &record : vcpu_records) record = {};
    vcpus_created = 0;
    this_vcpu = nullptr;
    vcpu_count = 1;
    stage1_tables::broadcast = false;
    for (const auto &copy : identity_copies) munmap(copy.address, copy.bytes);
    identity_copies.clear();
    resident_tables = stage1_tables{};
    tables_ready = false;
    deferred_identity_spans.clear();
    linear_stage2_pages.clear();
    mapping_audit::reset();
    physical_memory::reset();
    linear_backing_ipa = 0;
    resident_windows.resize(std::min(resident_windows.size(), process_layout.windows));
    resident_backings.resize(std::min(resident_backings.size(), process_layout.backings));
    resident_backing_bytes = process_layout.backing_bytes;
    identity_memory::restore(process_layout.identity);
    host_services = {};
    linear_backend = {};
    resident_backend = {};
    service_timer_handler = nullptr;
    service_timer_opaque = nullptr;
    in_place_handler = nullptr;
    in_place_opaque = nullptr;
    for (vcpu_guards &own : guards) {
        own.tlbi_count = 0;
        for (guard_state &guard : own.pages) {
            guard.page = 0;
            guard.handler = nullptr;
            guard.opaque = nullptr;
            guard.armed = false;
        }
    }
    for (vcpu_signals &s : signals) {
        s.kicked = false;
        s.rekick_queued = false;
        s.woken = false;
    }
    kick_hook = nullptr;
    kick_opaque = nullptr;
    resident_stats = {};
    vm_ever_created = false;
}

bool shutdown() {
    if (!vm_live) {
        if (!vm_ever_created) release_session();
        return true;
    }
    vcpu_record &first = vcpu_records[0];
    if (!pthread_equal(first.owner, pthread_self())) {
        std::fprintf(stderr, "[el1] shutdown must run on the vCPU owner thread\n");
        return false;
    }
    for (unsigned n = 1; n < vcpus_created; n++)
        if (vcpu_records[n].live) {
            std::fprintf(stderr, "[el1] shutdown waits for every other vCPU's thread to end\n");
            return false;
        }
    for (const uint64_t from = mach_absolute_time(); requests_queued.load(std::memory_order_acquire);) {
        if (mach_absolute_time() - from > 24000000) { // a second at 24 MHz
            std::fprintf(stderr, "[el1] shutdown: a request to a vCPU, sent by way of another thread, has not ended\n");
            return false;
        }
        usleep(10);
    }
    if (first.live) {
        pc_profile::session.stop(first.vcpu);
        const auto rc = hv_vcpu_destroy(first.vcpu);
        if (rc != HV_SUCCESS) {
            std::fprintf(stderr, "[el1] vCPU destroy failed: %#x\n", rc);
            return false;
        }
        first.live = false;
        vm_ready = false;
    }
    const auto rc = hv_vm_destroy();
    if (rc != HV_SUCCESS) {
        std::fprintf(stderr, "[el1] VM destroy failed: %#x\n", rc);
        return false;
    }
    vm_live = false;
    relay::stop();
    release_session();
    identity_memory::audit("at the end");
    std::fprintf(stderr, "[el1] VM destroyed on owner; payloads=%llu host-services=%llu "
        "demand-maps=%llu (adopted %llu, forgotten %llu KiB) linear-fills=%llu linear-reflects=%llu sysreg-traps=%llu forced-exits=%llu "
        "deferred-identity-fills=%llu identity-copy-bytes=%llu; census:",
        static_cast<unsigned long long>(payload_returns), static_cast<unsigned long long>(host_service_calls),
        static_cast<unsigned long long>(demand_maps), static_cast<unsigned long long>(adopted_pages),
        static_cast<unsigned long long>(forgotten_bytes >> 10), static_cast<unsigned long long>(linear_fills),
        static_cast<unsigned long long>(linear_reflects), static_cast<unsigned long long>(sysreg_traps),
        static_cast<unsigned long long>(forced_exits), static_cast<unsigned long long>(deferred_identity_fills),
        static_cast<unsigned long long>(identity_copied_bytes));
    for (auto &[nr, count] : svc_census)
        std::fprintf(stderr, " %lld:%llu", static_cast<long long>(nr), static_cast<unsigned long long>(count));
    std::fputc('\n', stderr);
    if (demand_races)
        std::fprintf(stderr, "[el1] vCPU demand races: %llu\n", static_cast<unsigned long long>(demand_races));
    if (kicks_taken || kick_retries)
        std::fprintf(stderr, "[el1] kicks: taken=%llu held-in-a-stub=%llu\n",
                     static_cast<unsigned long long>(kicks_taken.load()),
                     static_cast<unsigned long long>(kick_retries.load()));
    if (timer_exits || timer_sleeps)
        std::fprintf(stderr, "[el1] service timer: exits=%llu sleeps=%llu\n",
                     static_cast<unsigned long long>(timer_exits), static_cast<unsigned long long>(timer_sleeps));
    if (const uint64_t n = precise_timed.load()) {
        const double us = 1e-3 * 1e9 / static_cast<double>(ticks_of_ns(1'000'000'000));
        std::fprintf(stderr, "[el1] precise sleeps their timer ended: %llu; the timer %.1f us late on average (the most %.0f), %.1f us spun after "
                             "it on average, %llu out over 5 us past their deadline; late by 8 us steps:",
                     static_cast<unsigned long long>(n), us * static_cast<double>(precise_late_ticks.load()) / static_cast<double>(n),
                     us * static_cast<double>(precise_late_most.load()), us * static_cast<double>(precise_spin_ticks.load()) / static_cast<double>(n),
                     static_cast<unsigned long long>(precise_missed.load()));
        for (const auto &b : precise_late_by_8us) std::fprintf(stderr, " %llu", static_cast<unsigned long long>(b.load()));
        std::fprintf(stderr, "\n");
    }
    std::vector<std::pair<uint64_t, uint64_t>> top(sysreg_sites.begin(), sysreg_sites.end());
    std::sort(top.begin(), top.end(), [](auto a, auto b) { return a.second > b.second; });
    for (size_t n = 0; n < top.size() && n < 8; ++n) {
        const auto chain = sysreg_chains.find(top[n].first);
        const std::array<uint64_t, 5> sites = chain != sysreg_chains.end() ? chain->second : std::array<uint64_t, 5>{top[n].first};
        for (size_t k = 0; k < sites.size() && sites[k]; ++k) {
            Dl_info si{};
            dladdr(reinterpret_cast<void *>(sites[k]), &si);
            std::fprintf(stderr, "[el1] %s %llu x %#llx (%s+%#llx in %s)\n", k ? "  called from" : "clock-site",
                static_cast<unsigned long long>(top[n].second), static_cast<unsigned long long>(sites[k]),
                si.dli_sname ? si.dli_sname : "?",
                static_cast<unsigned long long>(sites[k] - reinterpret_cast<uint64_t>(si.dli_saddr)),
                si.dli_fname && strrchr(si.dli_fname, '/') ? strrchr(si.dli_fname, '/') + 1 : "?");
        }
    }
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
    if (!mapping_audit::checkpoint("vm-destroyed")) return false;
#endif
    return true;
}

int enter(int (*fn)(void *), void *arg) {
    // Even formatting the report can set FPSR.
    struct fp_boundary {
        uint64_t fpcr{}, fpsr{};
        fp_boundary() { asm volatile("mrs %0, fpcr\n mrs %1, fpsr" : "=r"(fpcr), "=r"(fpsr)); }
        ~fp_boundary() { asm volatile("msr fpcr, %0\n msr fpsr, %1" ::"r"(fpcr), "r"(fpsr)); }
    } fp;
    if (vm_ever_created && !vm_ready) {
        std::fprintf(stderr, "[el1] failed or closed session cannot be restarted\n");
        return -1;
    }
    if (!this_vcpu && vm_ready && vcpus_created >= vcpu_count) {
        std::fprintf(stderr, "[el1] vCPU owner thread changed; refusing entry\n");
        return -1;
    }
    if (!vm_ready) {
        const std::lock_guard creating(vm_mutex);
        if (!vm_ready) {
        if (!identity_memory::capture_startup() || !heap_memory::initialize() ||
            !heap_memory::register_current_allocations() ||
            !identity_memory::capture_thread() || !identity_memory::capture_images_and_files() ||
            !identity_memory::capture_environment()) {
            std::fprintf(stderr, "[el1] cannot establish owned identity-memory inventory\n");
            return -1;
        }
        const unsigned va_bits = stage1_va_bits();
        if (!va_bits) { std::fprintf(stderr, "[el1] no supported stage-1 VA layout is available\n"); return -1; }
        if (!mapping_audit::begin() || !mapping_audit::inventory()) return -1;
        for (auto &span : resident_backings)
            if (!(span.ipa = physical_memory::take(span.bytes))) return -1;
        if (linear_backend.fault && !(linear_backing_ipa = physical_memory::take(1ull << 32))) return -1;
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
        for (const auto &span : resident_backings)
            if (!mapping_audit::record("registered-backing", span.host, span.ipa, span.bytes, 0)) return -1;
        for (const auto &window : resident_windows)
            if (!mapping_audit::record("reserved-window", window.address, 0, window.bytes, 0)) return -1;
#endif
        for (const auto &window : resident_windows) {
            if (window.address >= (1ull << va_bits) || window.bytes > (1ull << va_bits) - window.address) {
                std::fprintf(stderr, "[el1] window exceeds %u-bit stage-1 range; VM not created\n", va_bits);
                return -1;
            }
        }
        if (const char *preflight = test_env("EL1_PREFLIGHT_ONLY");
            preflight && !std::strcmp(preflight, "1")) {
            std::fprintf(stderr, "[el1-audit] preflight complete: no hv_vm_create or hv_vcpu_run executed\n");
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
            if (!mapping_audit::checkpoint("preflight-only-complete")) return -1;
#endif
            return 0;
        }
        if (!mapping_audit::inventory_safe_for_vm()) return -1;
#ifdef EL1_MAPPING_JOURNAL_DIAGNOSTICS
        if (!mapping_audit::record("VM-configuration-VA-bits-IPA-bits-granule", va_bits, physical_memory::address_bits,
                                   (linear_backend.fault || resident_backend.fault) ? 4096 : getpagesize(), 0))
            return -1;
        if (!mapping_audit::checkpoint("before-vm-create")) return -1;
#endif
        const bool memory_backend = linear_backend.fault || resident_backend.fault;
        bool any_guard = false;
        for (const vcpu_guards &own : guards)
            for (const guard_state &guard : own.pages) any_guard |= guard.handler != nullptr;
        el1_abort_handler = resident_backend.fault || any_guard ? &el1_resident_abort_entry
                                                                : &el1_host_abort_entry;
        // The process's own file mappings told as they go (helpers/simplebuf.cpp); the guest's
        // unmaps are seen as its system calls.
        simplebuf8::after_unmap = [](void *address, size_t bytes) { forget_memory(address, bytes); };
        hv_vm_config_t cfg = hv_vm_config_create();
        EL1_CHECK(hv_vm_config_set_ipa_size(cfg, physical_memory::address_bits));
        if (memory_backend)
            EL1_CHECK(hv_vm_config_set_ipa_granule(cfg, HV_IPA_GRANULE_4KB));
        vm_ever_created = true;
        EL1_CHECK(hv_vm_create(cfg));
        vm_live = true;
        relay::start();
        os_release(cfg);
        read_watchpoint_count();
        for (const auto &span : resident_backings)
            EL1_CHECK(mapping_audit::map(reinterpret_cast<void *>(span.host), mapping_audit::no_address, span.ipa,
                                span.bytes, HV_MEMORY_READ | HV_MEMORY_WRITE, "registered-backing"));
        uint64_t mapped = 0, deferred = 0, regions = 0;
        uint64_t &copied = identity_copied_bytes;
        {
            mach_vm_address_t addr = 0;
            mach_vm_size_t size = 0;
            uint32_t depth = 0;
            for (;;) {
                vm_region_submap_short_info_data_64_t info;
                mach_msg_type_number_t count = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
                mach_vm_address_t query = addr;
                if (mach_vm_region_recurse(mach_task_self(), &query, &size, &depth,
                                           reinterpret_cast<vm_region_recurse_info_t>(&info),
                                           &count) != KERN_SUCCESS)
                    break;
                if (info.is_submap) { depth++; continue; }
                addr = query;
                if (info.protection & VM_PROT_READ) {
                    const auto spans = identity_memory::intersections(addr, size);
                    for (const auto &span : spans) {
                    const uint64_t copied_before = copied, deferred_before = deferred;
                    const bool ok = map_process_region(span.address, span.bytes, info.protection,
                                                       &copied, &deferred);
                    if (span.bytes >= (256ull << 20))
                        fprintf(stderr,
                                "[el1] big region %#llx+%.2fGB prot=%c%c%c share=%u %s%s\n",
                                static_cast<unsigned long long>(span.address), span.bytes / 1073741824.0,
                                info.protection & VM_PROT_READ ? 'r' : '-',
                                info.protection & VM_PROT_WRITE ? 'w' : '-',
                                info.protection & VM_PROT_EXECUTE ? 'x' : '-',
                                info.share_mode,
                                !ok ? "REFUSED" : deferred != deferred_before ? "deferred-copy" : "mapped",
                                copied > copied_before ? " (as COPY)" : "");
                    if (!ok) return -1;
                    mapped += span.bytes - (deferred - deferred_before); regions++;
                    }
                }
                addr += size;
            }
        }
        { // commpage: kernel-injected, not enumerable. A one-shot copy FREEZES the kernel-
            void *cpc = mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE,
                             -1, 0);
            if (cpc != MAP_FAILED) {
                memcpy(cpc, reinterpret_cast<const void *>(EL1_COMMPAGE), 16384);
                EL1_CHECK(map_for_process(cpc, EL1_COMMPAGE, 16384, HV_MEMORY_READ, "commpage"));
                commpage_copy = cpc;
            }
        }
        uint64_t *l1 = static_cast<uint64_t *>(mmap(nullptr, stage1_root_bytes, PROT_READ | PROT_WRITE,
                                        MAP_ANON | MAP_PRIVATE, -1, 0));
        if (l1 == MAP_FAILED) { perror("[el1] l1"); return -1; }
        stage1_root = l1;
        constexpr size_t TABLE_POOL_BYTES = stage1_pool_bytes;
        // Its chunks are its own, no other memory's (stage1_tables::initialize).
        mach_vm_address_t pool_address = 0;
        void *table_pool = nullptr;
        if (mach_vm_map(mach_task_self(), &pool_address, TABLE_POOL_BYTES, physical_memory::chunk - 1, VM_FLAGS_ANYWHERE,
                        MEMORY_OBJECT_NULL, 0, false, VM_PROT_READ | VM_PROT_WRITE, VM_PROT_ALL,
                        VM_INHERIT_COPY) == KERN_SUCCESS)
            stage1_pool = table_pool = reinterpret_cast<void *>(pool_address);
        if (!table_pool || !resident_tables.initialize(l1, table_pool, TABLE_POOL_BYTES, va_bits)) {
            fprintf(stderr, "[el1] cannot initialize the resident stage-1 table pool\n");
            return -1;
        }
        if (memory_backend && !resident_tables.unmap(0, 1ull << 32, false)) return -1;
        for (const auto &window : resident_windows)
            if (!resident_tables.unmap(window.address, window.bytes, false)) return -1;
        EL1_CHECK(map_for_process(table_pool, reinterpret_cast<uint64_t>(table_pool), TABLE_POOL_BYTES,
                            HV_MEMORY_READ | HV_MEMORY_WRITE, "stage1-table-pool"));
        tables_ready = true;
        // Above one vCPU each guard page gets its own leaf now: arming it is then one entry's
        // permission, never a split while other vCPUs run.
        if (vcpu_count > 1)
            for (const vcpu_guards &own : guards)
                for (const guard_state &guard : own.pages)
                    if (guard.page && !resident_tables.prepare_leaf(guard.page, false)) return -1;
        fprintf(stderr, "[el1] 4K stage-1: %zu windows, %zu KiB tables used / 32 MiB reserved\n",
                resident_windows.size(), resident_tables.used_bytes() / 1024);
        EL1_CHECK(map_for_process(l1, (uint64_t)l1, 16384, HV_MEMORY_READ | HV_MEMORY_WRITE, "stage1-root"));
        translation.ttbr0 = resident_tables.root_physical();
        static_assert(physical_memory::address_bits == 36, "TCR_EL1.IPS below: 1 is 36 bits");
        translation.tcr = (64 - va_bits) | (1 << 8) | (1 << 10) | (3 << 12) | (25 << 16) | (1 << 23) |
                          (1ull << 32);
        translation.mair = 0xFF;
        fprintf(stderr, "[el1] process memory: %llu regions, %.2f GB mapped (%.2f GB copies), %.2f GB deferred; "
                        "%.2f of the VM's %llu GB used\n",
                static_cast<unsigned long long>(regions), mapped / 1073741824.0,
                copied / 1073741824.0, deferred / 1073741824.0, physical_memory::used_bytes() / 1073741824.0,
                static_cast<unsigned long long>(physical_memory::limit >> 30));
        vm_ready = true;
        }
    }
    if (!this_vcpu) {
        const std::lock_guard creating(vm_mutex);
        const unsigned index = vcpus_created;
        if (index >= vcpu_count) {
            std::fprintf(stderr, "[el1] vCPU owner thread changed; refusing entry\n");
            return -1;
        }
        vcpu_record &self = vcpu_records[index];
        // The VM's first thread was captured with the VM; a later one brings its own stack,
        // pthread record and TLS, which the runtime touches inside the VM.
        if (index) {
            const runtime_guard held;
            if (!identity_memory::capture_thread()) {
                std::fprintf(stderr, "[el1] cannot capture the entering thread's memory\n");
                return -1;
            }
        }
        void *stack_hint = nullptr;
        int stack_flags = MAP_ANON | MAP_PRIVATE;
        if (const char *v = test_env("EL1_STACK_ADDR"); v && index == 0) {
            stack_hint = reinterpret_cast<void *>(strtoull(v, nullptr, 16));
            stack_flags |= MAP_FIXED;
        }
        void *gstack =
            mmap(stack_hint, guest_stack_bytes, PROT_READ | PROT_WRITE, stack_flags, -1, 0);
        if (gstack == MAP_FAILED) { perror("[el1] stack"); return -1; }
        self.stack = gstack;
        if (!identity_memory::add(gstack, 8 << 20)) return -1;
        EL1_CHECK(map_for_process(gstack, (uint64_t)gstack, 8 << 20,
                            HV_MEMORY_READ | HV_MEMORY_WRITE, "resident-stack"));
        {
            const runtime_guard held;
            if (!resident_tables.prepare_process_memory(reinterpret_cast<uint64_t>(gstack), 8 << 20)) return -1;
        }
        self.stack_top = (reinterpret_cast<uint64_t>(gstack) + (8 << 20)) & ~15ull;
        if (index == 0) pc_profile::session.set_stack(reinterpret_cast<uint64_t>(gstack), 8 << 20);
        EL1_CHECK(hv_vcpu_create(&self.vcpu, &self.exit_info, nullptr));
        // Every vCPU reads the first one's counter.
        if (index == 0) {
            uint64_t offset{};
            EL1_CHECK(hv_vcpu_get_vtimer_offset(self.vcpu, &offset));
            vcpu_vtimer_offset.store(offset, std::memory_order_relaxed);
        } else {
            EL1_CHECK(hv_vcpu_set_vtimer_offset(self.vcpu, vcpu_vtimer_offset.load(std::memory_order_relaxed)));
        }
        EL1_CHECK(hv_vcpu_set_sys_reg(self.vcpu, HV_SYS_REG_TPIDR_EL1,
                                      reinterpret_cast<uint64_t>(&guards[index])));
        uint64_t sctlr{};
        EL1_CHECK(hv_vcpu_set_sys_reg(self.vcpu, HV_SYS_REG_MAIR_EL1, translation.mair));
        EL1_CHECK(hv_vcpu_set_sys_reg(self.vcpu, HV_SYS_REG_TCR_EL1, translation.tcr));
        EL1_CHECK(hv_vcpu_set_sys_reg(self.vcpu, HV_SYS_REG_TTBR0_EL1, translation.ttbr0));
        EL1_CHECK(hv_vcpu_set_sys_reg(self.vcpu, HV_SYS_REG_VBAR_EL1, reinterpret_cast<uint64_t>(&el1_guest_vectors)));
        EL1_CHECK(hv_vcpu_set_sys_reg(self.vcpu, HV_SYS_REG_CPACR_EL1, 3 << 20)); // FP and SIMD on
        EL1_CHECK(hv_vcpu_get_sys_reg(self.vcpu, HV_SYS_REG_SCTLR_EL1, &sctlr));
        EL1_CHECK(hv_vcpu_set_sys_reg(self.vcpu, HV_SYS_REG_SCTLR_EL1, sctlr | 1 | 1 << 2 | 1 << 12)); // the MMU and the caches
        if (signals[index].queue < 0 && (signals[index].queue = make_wake_queue()) < 0) return -1;
        self.owner = pthread_self();
        self.live = true;
        this_vcpu = &self;
        vcpus_created = index + 1;
        if (index) (void)&lease;
        if (requested_tso >= 0) {
            if (__builtin_available(macOS 15.0, *)) {
                const uint64_t requested = static_cast<uint64_t>(requested_tso) << 1;
                uint64_t actual{};
                EL1_CHECK(hv_vcpu_set_sys_reg(self.vcpu, HV_SYS_REG_ACTLR_EL1, requested));
                EL1_CHECK(hv_vcpu_get_sys_reg(self.vcpu, HV_SYS_REG_ACTLR_EL1, &actual));
                std::fprintf(stderr, "[el1] TSO requested=%d ACTLR_EL1=%#llx\n",
                             requested_tso, static_cast<unsigned long long>(actual));
                if ((actual & 2) != requested) return -1;
            } else {
                std::fprintf(stderr, "[el1] explicit TSO selection requires macOS 15\n");
                return -1;
            }
        }
        uint64_t tpidrro;
        asm volatile("mrs %0, TPIDRRO_EL0" : "=r"(tpidrro));
        EL1_CHECK(hv_vcpu_set_sys_reg(self.vcpu, HV_SYS_REG_TPIDRRO_EL0, tpidrro));
        EL1_CHECK(hv_vcpu_set_sys_reg(self.vcpu, HV_SYS_REG_TPIDR_EL0, tpidrro));
    }
    hv_vcpu_t &vcpu = this_vcpu->vcpu;
    hv_vcpu_exit_t *&exit_info = this_vcpu->exit_info;
    const bool first_vcpu = this_vcpu == &vcpu_records[0];
    const auto vcpu_index = static_cast<unsigned>(this_vcpu - vcpu_records);
    vcpu_signals &signal = signals[vcpu_index];
    const bool several = vcpu_count > 1;

    std::optional<pc_profile::frame_scope> profile_frame;
    if (first_vcpu) profile_frame.emplace(vcpu, payload_returns);
    static const uint64_t stress_us = [] {
        const char *v = test_env("EL1_EXIT_STRESS");
        return v ? strtoull(v, nullptr, 10) : 0ull;
    }();
    if (stress_us > 1000000) {
        std::fprintf(stderr, "[el1] exit-stress period must be at most one second\n");
        return -1;
    }
    std::jthread stress_pacer;
    if (stress_us) {
        stress_pacer = std::jthread([&](std::stop_token stop) {
            while (!stop.stop_requested()) {
                usleep(static_cast<useconds_t>(stress_us));
                if (!stop.stop_requested()) {
                    hv_vcpu_t v = vcpu;
                    hv_vcpus_exit(&v, 1);
                }
            }
        });
    }
    static const bool restore_simd = [] {
        const char *v = test_env("EL1_RESTORE_SIMD");
        return v && strtoull(v, nullptr, 10) != 0;
    }();
    EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0, reinterpret_cast<uint64_t>(arg)));
    EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X1, reinterpret_cast<uint64_t>(fn)));
    EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X2, this_vcpu->stack_top));
    EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_FPCR, fp.fpcr));
    EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_FPSR, fp.fpsr));
    EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, 0x3C5));
    EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, (uint64_t)&el1_guest_entry));
    if (!mapping_audit::before_run()) return -1;
    // The service timer's expiry must reach the handler; HVF leaves it masked after each exit.
    if (service_timer_handler) EL1_CHECK(hv_vcpu_set_vtimer_mask(vcpu, false));
    // From here a failure leaves the guest mid-run, with whatever it held.
    struct abandon_on_failure {
        bool returned{};
        ~abandon_on_failure() {
            if (!returned) note_abandoned("its run in the VM stopped at an exception EL1 cannot follow");
        }
    } running;
    // EL1_TEST_ABANDON_MS=n (a test's): vCPU 1 left as if it had faulted, n ms after its first run.
    static const uint64_t test_abandon_ms = [] {
        const char *v = getenv("EL1_TEST_ABANDON_MS");
        return v ? strtoull(v, nullptr, 10) : 0ull;
    }();
    static std::atomic<uint64_t> test_abandon_due{0};
    if (test_abandon_ms && vcpu_index == 1 && !test_abandon_due.load(std::memory_order_relaxed)) {
        mach_timebase_info_data_t tb{};
        mach_timebase_info(&tb);
        test_abandon_due.store(mach_absolute_time() + test_abandon_ms * 1000000ull * tb.denom / tb.numer, std::memory_order_relaxed);
    }
    uint64_t exit_at = 0, exit_x16 = 0, exit_x0 = 0, exit_x1 = 0;
    bool exit_slept = false;
    const uint64_t test_abandon_at = vcpu_index == 1 ? test_abandon_due.load(std::memory_order_relaxed) : 0;
    for (;;) {
        // Another vCPU was left mid-run (note_abandoned): this one leaves too, the guest with it.
        if (guest_abandoned.load(std::memory_order_acquire)) return -1;
        if (test_abandon_at && mach_absolute_time() >= test_abandon_at) {
            note_abandoned("a test's (EL1_TEST_ABANDON_MS): vCPU 1 left as if it had faulted");
            return -1;
        }
        if (first_vcpu) pc_profile::session.before_run(vcpu);
        if (!this_vcpu->watch_stepping && this_vcpu->watch_applied != watch_generation.load(std::memory_order_acquire))
            EL1_CHECK(apply_watchpoints(vcpu, vcpu_index, this_vcpu->watch_applied, true) ? HV_SUCCESS : HV_ERROR);
        if (several && signal.kicked.load(std::memory_order_relaxed)) take_kick(vcpu, vcpu_index);
        signal.in_guest.store(true, std::memory_order_seq_cst);
        if (signal.flush.load(std::memory_order_seq_cst)) take_flush(vcpu, vcpu_index);
        vcpu_sampler &sampler = vcpu_samplers[vcpu_index];
        const bool sampling_now = vcpu_sampling_on.load(std::memory_order_relaxed);
        if (sampling_now) sampler.in_vm.store(true, std::memory_order_release);
        if (late_log_ticks) {
            const uint64_t now = mach_absolute_time();
            run_started[vcpu_index].store(now, std::memory_order_relaxed);
            if (exit_at && now - exit_at > late_log_ticks && !exit_slept)
            {
                // What it asked for: a system call (hvc 4) by its number, a host service (hvc 6) by the function it names.
                char what[200];
                const unsigned ec = static_cast<unsigned>(exit_info->exception.syndrome >> 26), imm = static_cast<unsigned>(exit_info->exception.syndrome & 0xffff);
                if (ec == 0x16 && imm == 4) snprintf(what, sizeof what, "system call %lld", static_cast<long long>(exit_x16));
                else if (ec == 0x16 && imm == 6 && exit_x0 == static_cast<uint64_t>(host_service::host_call) && exit_x1) {
                    Dl_info di{};
                    dladdr(reinterpret_cast<const void *>(reinterpret_cast<const host_call_request *>(exit_x1)->fn), &di);
                    snprintf(what, sizeof what, "host call %s", di.dli_sname ? di.dli_sname : "?");
                } else snprintf(what, sizeof what, "reason %u, class %#x, %u, x0 %llu", exit_info->reason, ec, imm, static_cast<unsigned long long>(exit_x0));
                fprintf(stderr, "[el1 late] vCPU %u at %.2f ms: an exit took %.2f ms on the host (%s)\n", vcpu_index, late_ms(now), late_ms(now - exit_at), what);
            }
            exit_slept = false;
        }
        EL1_CHECK(hv_vcpu_run(vcpu));
        if (late_log_ticks) {
            exit_at = mach_absolute_time();
            if ((exit_info->exception.syndrome >> 26) == 0x16 || (exit_info->exception.syndrome >> 26) == 0x15) {
                hv_vcpu_get_reg(vcpu, HV_REG_X16, &exit_x16);
                hv_vcpu_get_reg(vcpu, HV_REG_X0, &exit_x0);
                hv_vcpu_get_reg(vcpu, HV_REG_X1, &exit_x1);
            } else exit_x16 = exit_x0 = exit_x1 = 0;
        }
        signal.in_guest.store(false, std::memory_order_release);
        if (sampling_now) {
            sampler.in_vm.store(false, std::memory_order_release);
            sampler.outside.store(4, std::memory_order_relaxed);
            if (exit_info->reason == HV_EXIT_REASON_CANCELED && sampler.due.exchange(false, std::memory_order_acq_rel)) {
                vcpu_sample_row row{};
                row[0] = 1;
                uint64_t fp{}, sp{};
                EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_PC, &row[1]));
                EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_LR, &row[2]));
                EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_FP, &fp));
                EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL1, &sp));
                const uint64_t top = this_vcpu->stack_top;
                for (size_t k = 3; k < row.size() && fp >= sp && fp + 16 <= top && !(fp & 15); ++k) {
                    uint64_t frame[2];
                    std::memcpy(frame, reinterpret_cast<const void *>(fp), sizeof frame);
                    if (!frame[1]) break;
                    row[k] = frame[1] - 4;
                    if (frame[0] <= fp) break;
                    fp = frame[0];
                }
                const std::lock_guard held(sampler.lock);
                row.back() = host_thread_counter();
                sampler.rows.push_back(row);
            }
        }
        const bool profile_interrupt = first_vcpu && pc_profile::session.after_run(vcpu, *exit_info);
        uint64_t g_fpcr, g_fpsr;
        EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_FPCR, &g_fpcr));
        EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_FPSR, &g_fpsr));
        EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_FPCR, g_fpcr));
        EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_FPSR, g_fpsr));
        if (restore_simd) {
            for (uint32_t r = 0; r < 32; r++) {
                hv_simd_fp_uchar16_t v;
                EL1_CHECK(hv_vcpu_get_simd_fp_reg(vcpu, (hv_simd_fp_reg_t)(HV_SIMD_FP_REG_Q0 + r), &v));
                EL1_CHECK(hv_vcpu_set_simd_fp_reg(vcpu, (hv_simd_fp_reg_t)(HV_SIMD_FP_REG_Q0 + r), v));
            }
        }
        if (profile_interrupt) continue;
        if (exit_info->reason == HV_EXIT_REASON_VTIMER_ACTIVATED && service_timer_handler) {
            ++timer_exits;
            uint64_t exit_pc{}, offset{};
            EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_PC, &exit_pc));
            EL1_CHECK(hv_vcpu_get_vtimer_offset(vcpu, &offset));
            const timer_registers registers{&vcpu};
            const uint64_t next = service_timer_handler(service_timer_opaque, exit_pc,
                                                        mach_absolute_time() - offset, registers);
            if (next) {
                EL1_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CNTV_CVAL_EL0, next));
                EL1_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CNTV_CTL_EL0, 1));
            } else {
                EL1_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_CNTV_CTL_EL0, 0));
            }
            EL1_CHECK(hv_vcpu_set_vtimer_mask(vcpu, false));
            continue;
        }
        if (exit_info->reason == HV_EXIT_REASON_CANCELED) {
            forced_exits++;
            continue;
        }
        const uint64_t syn = exit_info->exception.syndrome;
        const unsigned ec = static_cast<unsigned>(syn >> 26) & 0x3F;
        // A watchpoint (from EL1, taken to EL2: EC 0x34), before the access: the handler, then a step
        // past it with the watchpoints off; the step's exit (EC 0x32) arms them again.
        if (exit_info->reason == HV_EXIT_REASON_EXCEPTION && ec == 0x34) {
            ++watch_hits;
            uint64_t pc{}, mdscr{}, cpsr{};
            EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc));
            if (watch_callback)
                watch_callback(watch_opaque, vcpu_index, pc, exit_info->exception.virtual_address, (syn & (1u << 6)) != 0);
            EL1_CHECK(apply_watchpoints(vcpu, vcpu_index, this_vcpu->watch_applied, false) ? HV_SUCCESS : HV_ERROR);
            EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_MDSCR_EL1, &mdscr));
            EL1_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MDSCR_EL1, mdscr | MDSCR_SS));
            EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_CPSR, &cpsr));
            EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, cpsr | PSTATE_SS));
            this_vcpu->watch_stepping = true;
            continue;
        }
        if (exit_info->reason == HV_EXIT_REASON_EXCEPTION && ec == 0x32 && this_vcpu->watch_stepping) {
            uint64_t mdscr{};
            this_vcpu->watch_stepping = false;
            EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_MDSCR_EL1, &mdscr));
            EL1_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_MDSCR_EL1, mdscr & ~MDSCR_SS));
            EL1_CHECK(apply_watchpoints(vcpu, vcpu_index, this_vcpu->watch_applied, true) ? HV_SUCCESS : HV_ERROR);
            continue;
        }
        if (exit_info->reason == HV_EXIT_REASON_EXCEPTION && ec == 0x01 && (service_timer_handler || several)) {
            // WFI/WFE: guest virtual counter + offset = host absolute time.
            uint64_t ctl{}, compare{}, offset{};
            EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_CNTV_CTL_EL0, &ctl));
            EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_CNTV_CVAL_EL0, &compare));
            EL1_CHECK(hv_vcpu_get_vtimer_offset(vcpu, &offset));
            if (several) {
                vcpu_samplers[vcpu_index].outside.store(1, std::memory_order_relaxed);
                const uint64_t until = (ctl & 1) && !(ctl & 2) ? compare + offset : 0;
                sleep_until_wake(signal, until);
                exit_slept = true;
                if (late_log_ticks && until)
                    if (const uint64_t now = mach_absolute_time(); now > until && now - until > late_log_ticks)
                        fprintf(stderr, "[el1 late] vCPU %u at %.2f ms: its sleep ended %.2f ms late (asked %.2f ms before its end)\n", vcpu_index, late_ms(now), late_ms(now - until), until > exit_at ? late_ms(until - exit_at) : -late_ms(exit_at - until));
                vcpu_samplers[vcpu_index].outside.store(4, std::memory_order_relaxed);
            } else if ((ctl & 1) && !(ctl & 2)) {
                const uint64_t target = compare + offset;
                if (target > mach_absolute_time()) {
                    ++timer_sleeps;
                    precise_wait_until(target);
                }
            }
            uint64_t wfi_pc{};
            EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_PC, &wfi_pc));
            EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, wfi_pc + 4));
            continue;
        }
        if (exit_info->reason == HV_EXIT_REASON_EXCEPTION && (ec == 0x24 || ec == 0x20)) {
            const runtime_guard held;
            const uint64_t fva = exit_info->exception.virtual_address;
            // The VM has this page: another vCPU mapped it between this one's fault and here, or this one went by an
            // entry from before the page had its place, and invalidates it. Run it again.
            {
                const bool store = ec == 0x24 && (syn & (1u << 6));
                const hv_memory_flags_t needed = HV_MEMORY_READ | (store ? HV_MEMORY_WRITE : 0) |
                                                 (ec == 0x20 ? HV_MEMORY_EXEC : 0);
                const uint64_t granule = getpagesize();
                if (mapping_audit::bound(fva & ~(granule - 1), granule, needed)) {
                    demand_races++;
                    if (exit_info->exception.physical_address < physical_memory::chunk) signal.flush.store(true);
                    static thread_local uint64_t again_at{}, again{};
                    again = again_at == fva ? again + 1 : 0;
                    again_at = fva;
                    if (again < 100000) continue;
                    uint64_t at{}, entry{}, stuck_pc{};
                    hv_vcpu_get_reg(vcpu, HV_REG_PC, &stuck_pc);
                    const bool known = resident_tables.translate(fva, at, entry);
                    std::fprintf(stderr, "[el1] the VM has %#llx and faults at it again and again: pc=%#llx ESR=%#llx, the "
                                 "fault's place %#llx, its own %#llx, the tables' %#llx (%d, entry %#llx)\n",
                                 static_cast<unsigned long long>(fva), static_cast<unsigned long long>(stuck_pc),
                                 static_cast<unsigned long long>(syn),
                                 static_cast<unsigned long long>(exit_info->exception.physical_address),
                                 static_cast<unsigned long long>(physical_memory::of(fva)),
                                 static_cast<unsigned long long>(at), known, static_cast<unsigned long long>(entry));
                }
            }
            uint32_t dep = 0;
            // The short flavour: the full one counts the region's resident pages.
            vm_region_submap_short_info_data_64_t info{};
            bool leaf = false;
            uint64_t region_start = 0, region_bytes = 0;
            for (;;) {
                mach_vm_address_t q = fva;
                mach_vm_size_t sz = 0;
                mach_msg_type_number_t cnt = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
                if (mach_vm_region_recurse(mach_task_self(), &q, &sz, &dep,
                                          reinterpret_cast<vm_region_recurse_info_t>(&info), &cnt) != KERN_SUCCESS ||
                    q > fva || fva - q >= sz) break;
                // The shared-cache container is read-only even when the actual
                // library page is executable.
                if (info.is_submap) { ++dep; continue; }
                leaf = true;
                region_start = q;
                region_bytes = sz;
                break;
            }
            const size_t page_bytes = getpagesize();
            const uint64_t page = fva & ~static_cast<uint64_t>(page_bytes - 1);
            const bool write = ec == 0x24 && (syn & (1u << 6));
            const bool execute = ec == 0x20;
            if (leaf && (info.protection & VM_PROT_READ) &&
                (!write || ((info.protection & VM_PROT_WRITE) && !host_range_tpro(page, getpagesize()))) &&
                (!execute || (info.protection & VM_PROT_EXECUTE) || code_memory::contains(page, page_bytes)) &&
                (identity_memory::contains(page, page_bytes) ||
                 (identity_memory::adopt(page) && (adopted_pages++, true))) &&
                map_process_region(page, page_bytes, info.protection, &identity_copied_bytes)) {
                demand_maps++;
                if (!(info.protection & VM_PROT_WRITE)) {
                    for (const auto &span : deferred_identity_spans) {
                        if (page >= span.address && page - span.address < span.bytes &&
                            page_bytes <= span.bytes - (page - span.address)) {
                            deferred_identity_fills++;
                            break;
                        }
                    }
                }
                continue;
            }
            uint64_t apc = 0, alr = 0;
            hv_vcpu_get_reg(vcpu, HV_REG_PC, &apc);
            hv_vcpu_get_reg(vcpu, HV_REG_LR, &alr);
            // Said before any name is looked up: a process that dies while dladdr reads the symbol tables (another thread fell over
            // in libdispatch, three runs of 2026-12-23) had said nothing of the abort that began it.
            fprintf(stderr, "[el1] unmappable %s abort at %#llx, pc %#llx lr %#llx (names below)\n", ec == 0x20 ? "exec" : "data",
                    static_cast<unsigned long long>(fva), static_cast<unsigned long long>(apc), static_cast<unsigned long long>(alr));
            {
                // The callers' return addresses raw, before anything that looks names up: the names below have died in
                // dladdr or the identity audit (an intermittent write into a freed vector's old address, now a Metal cache
                // file's mapping, 2026-12-23, twice), leaving no caller. With the program's slide: atos -o BIN -s SLIDE ADDR.
                uint64_t rfp = 0;
                hv_vcpu_get_reg(vcpu, HV_REG_FP, &rfp);
                fprintf(stderr, "[el1]   raw callers (the program's slide %#llx):", static_cast<unsigned long long>(_dyld_get_image_vmaddr_slide(0)));
                for (int d = 0; d < 16 && rfp >= 0x1000 && !(rfp & 7); d++) {
                    const uint64_t next = reinterpret_cast<const uint64_t *>(rfp)[0];
                    fprintf(stderr, " %#llx", static_cast<unsigned long long>(reinterpret_cast<const uint64_t *>(rfp)[1]));
                    if (next <= rfp) break;
                    rfp = next;
                }
                fprintf(stderr, "\n");
                // And what the host has there, and how the VM came to have it, before any name is looked up too.
                char rfile[PROC_PIDPATHINFO_MAXSIZE]{};
                proc_regionfilename(getpid(), fva, rfile, sizeof rfile);
                fprintf(stderr, "[el1]   %s; ESR %#llx; the host's region %s %#llx + %#llx prot %x max %x ext %u, %s; the VM's own: %d\n",
                        write ? "a write" : execute ? "a fetch" : "a read", static_cast<unsigned long long>(syn), leaf ? "(leaf)" : "(none)",
                        static_cast<unsigned long long>(region_start), static_cast<unsigned long long>(region_bytes), info.protection,
                        info.max_protection, info.external_pager, rfile[0] ? rfile : "anonymous", identity_memory::contains(page, page_bytes) ? 1 : 0);
                // The allocator's view, and the host's regions round it (an allocator segment whose memory went, a file in its place?).
                fprintf(stderr, "[el1]   the allocator counts it its own: %d; the host's regions round it:\n", heap_memory::allocator_owns(fva) ? 1 : 0);
                for (mach_vm_address_t at = (fva & ~((64ull << 20) - 1)) - (64ull << 20), stop = at + (192ull << 20); at < stop;) {
                    mach_vm_address_t q = at;
                    mach_vm_size_t sz = 0;
                    uint32_t d = 0;
                    vm_region_submap_short_info_data_64_t ri{};
                    mach_msg_type_number_t cnt = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
                    if (mach_vm_region_recurse(mach_task_self(), &q, &sz, &d, reinterpret_cast<vm_region_recurse_info_t>(&ri), &cnt) != KERN_SUCCESS || q >= stop) break;
                    char f[PROC_PIDPATHINFO_MAXSIZE]{};
                    proc_regionfilename(getpid(), q, f, sizeof f);
                    fprintf(stderr, "[el1]     %#llx + %#llx prot %x tag %u %s%s\n", static_cast<unsigned long long>(q), static_cast<unsigned long long>(sz),
                            ri.protection, ri.user_tag, f[0] ? f : "anonymous", heap_memory::allocator_owns(q) ? " (the allocator's)" : "");
                    at = q + sz;
                }
            }
            Dl_info di{}, dl{};
            dladdr(reinterpret_cast<void *>(apc), &di);
            dladdr(reinterpret_cast<void *>(alr), &dl);
            fprintf(stderr,
                    "[el1] unmappable %s abort at %#llx\n"
                    "[el1]   pc=%#llx (%s+%#llx in %s) lr=%#llx (%s)\n",
                    ec == 0x20 ? "exec" : "data", static_cast<unsigned long long>(fva),
                    static_cast<unsigned long long>(apc), di.dli_sname ? di.dli_sname : "?",
                    static_cast<unsigned long long>(apc - reinterpret_cast<uint64_t>(di.dli_saddr)),
                    di.dli_fname && strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1
                                                               : "?",
                    static_cast<unsigned long long>(alr), dl.dli_sname ? dl.dli_sname : "?");
            {
                char file[PROC_PIDPATHINFO_MAXSIZE]{};
                proc_regionfilename(getpid(), fva, file, sizeof file);
                const size_t pb = getpagesize();
                const uint64_t pg = fva & ~static_cast<uint64_t>(pb - 1);
                mach_vm_address_t rq = fva;
                mach_vm_size_t rs = 0;
                uint32_t rd = 0;
                vm_region_submap_short_info_data_64_t ri{};
                mach_msg_type_number_t rc2 = VM_REGION_SUBMAP_SHORT_INFO_COUNT_64;
                mach_vm_region_recurse(mach_task_self(), &rq, &rs, &rd,
                                       reinterpret_cast<vm_region_recurse_info_t>(&ri), &rc2);
                fprintf(stderr,
                        "[el1]   region start=%#llx bytes=%#llx prot=%x max=%x ext=%u owned=%d file=%s\n",
                        static_cast<unsigned long long>(rq), static_cast<unsigned long long>(rs),
                        ri.protection, ri.max_protection, ri.external_pager,
                        identity_memory::contains(pg, pb) ? 1 : 0,
                        file[0] ? file : "<anonymous-or-unidentified>");
                if (identity_memory::contains(pg, pb)) identity_memory::describe(fva);
                identity_memory::audit("at the abort");
            }
            uint64_t fp = 0;
            hv_vcpu_get_reg(vcpu, HV_REG_FP, &fp);
            for (int d = 0; d < 12 && fp >= 0x1000 && !(fp & 7); d++) {
                const uint64_t nfp = (reinterpret_cast<const uint64_t *>(fp))[0];
                const uint64_t rlr = (reinterpret_cast<const uint64_t *>(fp))[1];
                Dl_info fi{};
                dladdr(reinterpret_cast<void *>(rlr), &fi);
                fprintf(stderr, "[el1]   bt#%d lr=%#llx (%s+%#llx in %s)\n", d,
                        static_cast<unsigned long long>(rlr), fi.dli_sname ? fi.dli_sname : "?",
                        static_cast<unsigned long long>(rlr - reinterpret_cast<uint64_t>(fi.dli_saddr)),
                        fi.dli_fname && strrchr(fi.dli_fname, '/')
                            ? strrchr(fi.dli_fname, '/') + 1 : "?");
                if (nfp <= fp) break;
                fp = nfp;
            }
            {
                char reason[sizeof abandon_reason];
                std::snprintf(reason, sizeof reason, "a %s at %#llx, host memory the VM does not have, in %s (%s)",
                              execute ? "jump" : write ? "write" : "read", static_cast<unsigned long long>(fva),
                              di.dli_sname ? di.dli_sname : "?",
                              di.dli_fname && strrchr(di.dli_fname, '/') ? strrchr(di.dli_fname, '/') + 1 : "?");
                note_abandoned(reason);
            }
            return -1;
        }
        if (exit_info->reason == HV_EXIT_REASON_EXCEPTION && ec == 0x18) {
            const runtime_guard held;
            const uint32_t iss = static_cast<uint32_t>(syn & 0x1FFFFFF);
            const bool read = (iss & 1) != 0;
            const uint32_t rt = (iss >> 5) & 0x1F;
            const uint32_t op0 = (iss >> 20) & 3, op2 = (iss >> 17) & 7,
                           op1 = (iss >> 14) & 7, crn = (iss >> 10) & 0xF,
                           crm = (iss >> 1) & 0xF;
            const uint32_t key =
                (op0 << 16) | (op1 << 12) | (crn << 8) | (crm << 4) | op2;
            // libsystem_pthread implements pthread_jit_write_protect_np by writing one of these
            // Apple permission registers and immediately reading it back. RAZ/WI makes that
            // mandatory readback fail and the library deliberately executes BRK #1.
            const bool jit_permission =
                op0 == 3 && crn == 15 &&
                ((op1 == 6 && crm == 1 && op2 == 5) ||
                 (op1 == 4 && crm == 2 && op2 == 7));
            static std::map<uint32_t, uint64_t> sysreg_shadow;
            if (!read && jit_permission) {
                uint64_t val = 0;
                if (rt != 31)
                    EL1_CHECK(hv_vcpu_get_reg(vcpu, (hv_reg_t)(HV_REG_X0 + rt), &val));
                sysreg_shadow[key] = val;
            } else if (read) {
                uint64_t val = 0;
                if (op0 == 3 && op1 == 4 && crn == 15 && crm == 10 && op2 == 6)
                    asm volatile("mrs %0, cntvct_el0" : "=r"(val)); // Apple time alias
                else if (jit_permission) {
                    const auto it = sysreg_shadow.find(key);
                    if (it != sysreg_shadow.end()) val = it->second;
                }
                else {
                    static std::map<uint32_t, uint64_t> seen;
                    if (seen[key]++ == 0) {
                        uint64_t spc = 0, slr = 0;
                        hv_vcpu_get_reg(vcpu, HV_REG_PC, &spc);
                        hv_vcpu_get_reg(vcpu, HV_REG_LR, &slr);
                        Dl_info pi{}, li{};
                        dladdr(reinterpret_cast<void *>(spc), &pi);
                        dladdr(reinterpret_cast<void *>(slr), &li);
                        fprintf(stderr, "[el1] RAZ sysreg read S%u_%u_C%u_C%u_%u (pc-era count grows silently)\n",
                                op0, op1, crn, crm, op2);
                        fprintf(stderr,
                                "[el1]   sysreg pc=%#llx (%s+%#llx in %s) "
                                "lr=%#llx (%s+%#llx)\n",
                                static_cast<unsigned long long>(spc),
                                pi.dli_sname ? pi.dli_sname : "?",
                                static_cast<unsigned long long>(spc - reinterpret_cast<uint64_t>(pi.dli_saddr)),
                                pi.dli_fname && strrchr(pi.dli_fname, '/')
                                    ? strrchr(pi.dli_fname, '/') + 1 : "?",
                                static_cast<unsigned long long>(slr),
                                li.dli_sname ? li.dli_sname : "?",
                                static_cast<unsigned long long>(slr - reinterpret_cast<uint64_t>(li.dli_saddr)));
                    }
                }
                if (rt != 31)
                    EL1_CHECK(hv_vcpu_set_reg(vcpu, (hv_reg_t)(HV_REG_X0 + rt), val));
            }
            uint64_t pc;
            EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_PC, &pc));
            EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_PC, pc + 4));
            sysreg_traps++;
            static const bool trace_sysreg = [] {
                const char *v = getenv("EL1_TRACE_SYSREG");
                return v && strtoull(v, nullptr, 10) != 0;
            }();
            if (trace_sysreg) {
                uint64_t tlr;
                EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_LR, &tlr));
                uint64_t key = tlr;
                static const bool deep = std::strtoull(getenv("EL1_TRACE_SYSREG"), nullptr, 10) >= 2;
                if (deep) {
                    // The VM's stacks are the process's own memory at the same addresses: the frame records (x29: the
                    // caller's x29, then its return address) read directly, each above the last within 8 MB.
                    std::array<uint64_t, 5> chain{tlr};
                    uint64_t fp{};
                    EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_FP, &fp));
                    const uint64_t first = fp;
                    for (size_t n = 1; n < chain.size() && fp && !(fp & 15) && fp - first < (8u << 20); ++n) {
                        chain[n] = reinterpret_cast<const uint64_t *>(fp)[1];
                        const uint64_t next = reinterpret_cast<const uint64_t *>(fp)[0];
                        if (next <= fp) break;
                        fp = next;
                    }
                    key = 0;
                    for (const uint64_t a : chain) key = (key ^ a) * 0x9E3779B97F4A7C15ull;
                    sysreg_chains.emplace(key, chain);
                }
                sysreg_sites[key]++;
            }
            commpage_refresh();
            continue;
        }
        if (exit_info->reason != HV_EXIT_REASON_EXCEPTION || ec != 0x16) {
            fprintf(stderr, "[el1] unexpected exit reason=%d EC=0x%02x\n",
                    static_cast<int>(exit_info->reason), ec);
            return -1;
        }
        const unsigned imm = static_cast<unsigned>(syn & 0xFFFF);
        if (imm == 6) {
            uint64_t operation{}, request{};
            EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X0, &operation));
            EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X1, &request));
            int result = -1;
            if (operation < host_services.size()) {
                const auto &handler = host_services[operation];
                if (handler.invoke && mapping_audit::shared_process_range(request, handler.request_bytes, true)) {
                    ++host_service_calls;
                    uint64_t host_fpcr, host_fpsr;
                    asm volatile("mrs %0, fpcr\n mrs %1, fpsr" : "=r"(host_fpcr), "=r"(host_fpsr));
                    result = handler.invoke(handler.opaque, reinterpret_cast<void *>(request));
                    asm volatile("msr fpcr, %0\n msr fpsr, %1" ::"r"(host_fpcr), "r"(host_fpsr));
                }
            }
            EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0, static_cast<uint64_t>(static_cast<int64_t>(result))));
            commpage_refresh();
            continue;
        }
        if (imm == 1) {
            uint64_t r;
            EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X0, &r));
            ++payload_returns;
            fp.fpcr = g_fpcr;
            fp.fpsr = g_fpsr;
            running.returned = true;
            return static_cast<int>(r);
        }
        if (imm == 4) {
            el1_svc_frame f{};
            for (int i = 0; i < 8; i++)
                EL1_CHECK(hv_vcpu_get_reg(vcpu, (hv_reg_t)(HV_REG_X0 + i), &f.x[i]));
            EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_X16, &f.x16));
            // EL1_SVC_CENSUS=seconds: the calls made since the last print, every so often.
            static const uint64_t census_ticks = [] {
                const char *v = getenv("EL1_SVC_CENSUS");
                if (!v) return uint64_t{};
                mach_timebase_info_data_t tb{};
                mach_timebase_info(&tb);
                return static_cast<uint64_t>(strtod(v, nullptr) * 1e9 * tb.denom / tb.numer);
            }();
            {
                const runtime_guard held;
                svc_census[static_cast<int64_t>(f.x16)]++;
                static uint64_t calls, census_at;
                static std::map<int64_t, uint64_t> census_last;
                if (census_ticks && !(++calls & 1023)) {
                    const uint64_t now = mach_absolute_time();
                    if (!census_at) census_at = now;
                    if (now - census_at >= census_ticks) {
                        std::fprintf(stderr, "[el1] svc census (%.1f s):",
                                     static_cast<double>(now - census_at) / census_ticks *
                                         strtod(getenv("EL1_SVC_CENSUS"), nullptr));
                        for (auto &[nr, count] : svc_census)
                            if (count != census_last[nr])
                                std::fprintf(stderr, " %lld:%llu", static_cast<long long>(nr),
                                             static_cast<unsigned long long>(count - census_last[nr]));
                        std::fputc('\n', stderr);
                        census_last = svc_census;
                        census_at = now;
                    }
                }
            }
            // EL1_TRACE_SVC=nr[/every]: a backtrace of the call (each every'th).
            static int64_t trace_svc = INT64_MIN;
            static uint64_t trace_every = 1;
            static const bool trace_parsed = [] {
                const char *v = getenv("EL1_TRACE_SVC");
                if (!v) return true;
                char *end = nullptr;
                trace_svc = strtoll(v, &end, 10);
                if (end && *end == '/') trace_every = std::max<uint64_t>(1, strtoull(end + 1, nullptr, 10));
                return true;
            }();
            (void)trace_parsed;
            static std::atomic<uint64_t> trace_seen{};
            if (static_cast<int64_t>(f.x16) == trace_svc && trace_seen++ % trace_every == 0) {
                uint64_t bfp = 0, blr = 0;
                hv_vcpu_get_reg(vcpu, HV_REG_FP, &bfp);
                hv_vcpu_get_reg(vcpu, HV_REG_LR, &blr);
                fprintf(stderr, "[el1] svc %lld backtrace:\n", static_cast<long long>(f.x16));
                Dl_info li{};
                dladdr(reinterpret_cast<void *>(blr), &li);
                fprintf(stderr, "[el1]   lr=%#llx (%s)\n", static_cast<unsigned long long>(blr),
                        li.dli_sname ? li.dli_sname : "?");
                for (int d = 0; d < 16 && bfp >= 0x1000 && !(bfp & 7); d++) {
                    const uint64_t nfp = (reinterpret_cast<const uint64_t *>(bfp))[0];
                    const uint64_t rlr = (reinterpret_cast<const uint64_t *>(bfp))[1];
                    Dl_info fi{};
                    dladdr(reinterpret_cast<void *>(rlr), &fi);
                    fprintf(stderr, "[el1]   bt#%d %#llx (%s+%#llx in %s)\n", d,
                            static_cast<unsigned long long>(rlr), fi.dli_sname ? fi.dli_sname : "?",
                            static_cast<unsigned long long>(rlr - reinterpret_cast<uint64_t>(fi.dli_saddr)),
                            fi.dli_fname && strrchr(fi.dli_fname, '/')
                                ? strrchr(fi.dli_fname, '/') + 1 : "?");
                    if (nfp <= bfp) break;
                    bfp = nfp;
                }
            }
            vcpu_samplers[vcpu_index].outside.store(2 | (static_cast<int64_t>(f.x16) << 8), std::memory_order_relaxed);
            el1_do_svc(&f);
            vcpu_samplers[vcpu_index].outside.store(4, std::memory_order_relaxed);
            // The guest's own unmaps, and mappings made over memory: what left the process leaves the VM.
            if (static_cast<int64_t>(f.x16) == SYS_munmap && !f.carry)
                forget_memory(reinterpret_cast<void *>(f.x[0]), f.x[1]);
            else if (static_cast<int64_t>(f.x16) == SYS_mmap && !f.carry && (f.x[3] & MAP_FIXED))
                forget_memory(reinterpret_cast<void *>(f.r0), f.x[1]);
            else if (static_cast<int64_t>(f.x16) == -12 /* _kernelrpc_mach_vm_deallocate_trap */ &&
                     static_cast<kern_return_t>(f.r0) == KERN_SUCCESS && f.x[0] == mach_task_self())
                forget_memory(reinterpret_cast<void *>(f.x[1]), f.x[2]);
            commpage_refresh();
            uint64_t spsr;
            EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, &spsr));
            spsr = f.carry ? (spsr | (1ull << 29)) : (spsr & ~(1ull << 29));
            EL1_CHECK(hv_vcpu_set_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, spsr));
            EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X0, f.r0));
            EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X1, f.r1));
            continue;
        }
        if (imm == 5) {
            const runtime_guard held;
            uint64_t aesr = 0, aelr = 0, afar = 0;
            EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ESR_EL1, &aesr));
            EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_ELR_EL1, &aelr));
            EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_FAR_EL1, &afar));
            const bool write = (aesr & (1u << 6)) != 0;
            if (!linear_backend.fault || !tables_ready || afar >= (1ull << 32)) {
                fprintf(stderr,
                        "[el1] unowned data-abort HVC: ESR=%#llx ELR=%#llx FAR=%#llx\n",
                        static_cast<unsigned long long>(aesr), static_cast<unsigned long long>(aelr),
                        static_cast<unsigned long long>(afar));
                return -1;
            }
            fault_context context{};
            context.pc = aelr;
            for (uint32_t r = 0; r < context.gpr.size(); r++)
                EL1_CHECK(hv_vcpu_get_reg(vcpu, (hv_reg_t)(HV_REG_X0 + r), &context.gpr[r]));
            EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SP_EL1, &context.sp));
            EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1, &context.pstate));
            EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_FPCR, &context.fpcr));
            EL1_CHECK(hv_vcpu_get_reg(vcpu, HV_REG_FPSR, &context.fpsr));
            for (uint32_t r = 0; r < context.simd_low.size(); r++) {
                hv_simd_fp_uchar16_t q;
                EL1_CHECK(hv_vcpu_get_simd_fp_reg(
                    vcpu, (hv_simd_fp_reg_t)(HV_SIMD_FP_REG_Q0 + r), &q));
                memcpy(&context.simd_low[r], &q, sizeof(uint64_t));
                memcpy(&context.simd_high[r], reinterpret_cast<const uint8_t *>(&q) + 8,
                       sizeof(uint64_t));
            }
            const uint32_t linear = static_cast<uint32_t>(afar);
            const linear_fault_result fill =
                linear_backend.fault(linear_backend.opaque, linear, write, context);
            if (fill.action == linear_fault_action::map_read) {
                if (write || !fill.host_page || (fill.physical_page & 0xFFFu) ||
                    (reinterpret_cast<uintptr_t>(fill.host_page) & 0xFFFu)) {
                    fprintf(stderr,
                            "[el1] invalid read-fill result linear=%08x phys=%08x host=%p write=%u\n",
                            linear, fill.physical_page, fill.host_page, write);
                    return -1;
                }
                // hv_vm_map's host-side alignment contract remains the macOS VM page size,
                // 16K on Apple silicon. Mapping one 4K page can reach SPTM and panic the host
                // instead of returning HV_BAD_ARGUMENT.
                const uint64_t host_granule = static_cast<uint64_t>(getpagesize());
                const uint32_t host_phys =
                    fill.physical_page & ~static_cast<uint32_t>(host_granule - 1);
                auto *const host_page = static_cast<uint8_t *>(fill.host_page) -
                                        (fill.physical_page - host_phys);
                const uint64_t host_ipa = linear_backing_ipa + host_phys;
                const uint64_t ipa = linear_backing_ipa + fill.physical_page;
                if (host_granule < 4096 || (host_granule & (host_granule - 1)) ||
                    (reinterpret_cast<uintptr_t>(host_page) & (host_granule - 1)) ||
                    (host_ipa & (host_granule - 1))) {
                    fprintf(stderr,
                            "[el1] host-page contract rejected phys=%08x host=%p "
                            "granule=%#llx\n",
                            fill.physical_page, host_page,
                            static_cast<unsigned long long>(host_granule));
                    return -1;
                }
                auto [it, inserted] = linear_stage2_pages.emplace(host_phys, host_page);
                if (inserted) {
                    EL1_CHECK(mapping_audit::map(host_page, mapping_audit::no_address, host_ipa, host_granule,
                                        HV_MEMORY_READ | HV_MEMORY_WRITE, "legacy-read-backing"));
                } else if (it->second != host_page) {
                    fprintf(stderr,
                            "[el1] physical backing changed without quiescent teardown: "
                            "phys=%08x old=%p new=%p\n",
                            host_phys, it->second, host_page);
                    return -1;
                }
                if (!resident_tables.map(linear & ~4095u, ipa, 4096, false, false)) return -1;
                std::atomic_thread_fence(std::memory_order_release);
                if (linear_backend.resume) linear_backend.resume(linear_backend.opaque);
                linear_fills++;
                continue;
            }
            if (fill.action == linear_fault_action::reflect &&
                linear_backend.reflect_entry) {
                uint64_t interrupted_pstate = 0;
                EL1_CHECK(hv_vcpu_get_sys_reg(vcpu, HV_SYS_REG_SPSR_EL1,
                                              &interrupted_pstate));
                EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_CPSR, interrupted_pstate));
                EL1_CHECK(hv_vcpu_set_reg(
                    vcpu, HV_REG_PC,
                    reinterpret_cast<uint64_t>(linear_backend.reflect_entry)));
                EL1_CHECK(hv_vcpu_set_reg(
                    vcpu, HV_REG_X0, reinterpret_cast<uint64_t>(linear_backend.opaque)));
                EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X1, linear));
                EL1_CHECK(hv_vcpu_set_reg(vcpu, HV_REG_X2, fill.fault_error));
                linear_reflects++;
                continue;
            }
            fprintf(stderr,
                    "[el1] resident memory backend rejected linear=%08x write=%u pc=%#llx\n",
                    linear, write, static_cast<unsigned long long>(aelr));
            return -1;
        }
        uint64_t esr = 0, elr = 0, far = 0;
        hv_vcpu_get_reg(vcpu, HV_REG_X20, &esr);
        hv_vcpu_get_reg(vcpu, HV_REG_X21, &elr);
        hv_vcpu_get_reg(vcpu, HV_REG_X22, &far);
        fprintf(stderr, "[el1] in-guest exception ESR_EL1=%016llx (EC=0x%02llx) ELR=%#llx FAR=%#llx\n",
                static_cast<unsigned long long>(esr), static_cast<unsigned long long>((esr >> 26) & 0x3F),
                static_cast<unsigned long long>(elr), static_cast<unsigned long long>(far));
        Dl_info ei{};
        dladdr(reinterpret_cast<void *>(elr), &ei);
        fprintf(stderr, "[el1]   exception pc=%s+%#llx in %s\n",
                ei.dli_sname ? ei.dli_sname : "?",
                static_cast<unsigned long long>(elr - reinterpret_cast<uint64_t>(ei.dli_saddr)),
                ei.dli_fname && strrchr(ei.dli_fname, '/')
                    ? strrchr(ei.dli_fname, '/') + 1 : "?");
        // What the frontend can tell its user: a fault no handler claimed, where, and in what.
        char reason[sizeof abandon_reason];
        std::snprintf(reason, sizeof reason, "an exception no handler claims (ESR_EL1 %#llx) at %#llx, in %s+%#llx (%s)",
                      static_cast<unsigned long long>(esr), static_cast<unsigned long long>(far),
                      ei.dli_sname ? ei.dli_sname : "?",
                      static_cast<unsigned long long>(elr - reinterpret_cast<uint64_t>(ei.dli_saddr)),
                      ei.dli_fname && strrchr(ei.dli_fname, '/') ? strrchr(ei.dli_fname, '/') + 1 : "?");
        note_abandoned(reason);
        return -1;
    }
}

} // namespace el1

#endif
