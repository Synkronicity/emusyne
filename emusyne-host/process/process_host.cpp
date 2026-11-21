#include "process_host.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <linux/futex.h>
#include <mutex>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <thread>
#include <ucontext.h>
#include <unistd.h>

namespace process_host {
uint64_t guest_counter() {
    uint64_t value;
    asm volatile("isb; mrs %0, cntvct_el0" : "=r"(value) : : "memory");
    return value;
}

uint64_t guest_counter_frequency() {
    uint64_t hz;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    return hz;
}

uint64_t service_watchdog_ticks() {
    static const uint64_t ticks = std::max<uint64_t>(1, guest_counter_frequency() / 50'000);
    return ticks;
}

namespace {
// The libc keeps its own real-time signals below SIGRTMIN.
int service_signal{};

std::atomic<uint64_t> target{};
std::atomic<uint64_t> clock_until{};
std::atomic<uint32_t> clock_seq{};
std::atomic<uint32_t> halt_seq{};
std::atomic<long> cpu_tid{};
std::atomic<bool> signal_out{};
std::atomic<bool> wake_wanted{};
std::atomic<timer_handler> on_timer{}, on_wake{};
std::atomic<void *> handler_opaque{};
std::atomic<int> handlers_running{};
void *checkpoint{};
std::atomic<bool> checkpoint_write_protected{};

long futex_wait(std::atomic<uint32_t> &word, uint32_t seen, const timespec *relative) {
    return syscall(SYS_futex, reinterpret_cast<uint32_t *>(&word), FUTEX_WAIT_PRIVATE, seen, relative, nullptr, 0);
}

void futex_wake(std::atomic<uint32_t> &word) {
    syscall(SYS_futex, reinterpret_cast<uint32_t *>(&word), FUTEX_WAKE_PRIVATE, 1, nullptr, nullptr, 0);
}

timespec after_ticks(uint64_t ticks) {
    const uint64_t hz = guest_counter_frequency();
    return {static_cast<time_t>(ticks / hz), static_cast<long>((ticks % hz) * 1'000'000'000ull / hz)};
}

void interrupt_cpu() {
    const long tid = cpu_tid.load(std::memory_order_acquire);
    if (!tid || signal_out.exchange(true)) return;
    if (syscall(SYS_tgkill, getpid(), tid, service_signal) != 0) signal_out.store(false);
}

void schedule_target(uint64_t compare) {
    if (!compare) compare = 1;
    target.store(compare);
    clock_seq.fetch_add(1);
    const uint64_t until = clock_until.load();
    if (!until || compare < until) futex_wake(clock_seq);
}

// Timer slack 1 ns: Linux lets a normal thread's timed wait end up to 50 us late.
void clock_main() {
    prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
    setpriority(PRIO_PROCESS, 0, -10); // this thread
    pthread_setname_np(pthread_self(), "emusyne-clock");
    uint64_t looked_after{};
    for (;;) {
        const uint32_t seen = clock_seq.load();
        const uint64_t due = target.load();
        const uint64_t now = guest_counter();
        if (due && now >= due) {
            interrupt_cpu();
            const uint64_t look = due == looked_after ? guest_counter_frequency() / 1000 : service_watchdog_ticks();
            looked_after = due;
            clock_until.store(now + look);
            if (clock_seq.load() == seen) {
                const timespec wait = after_ticks(look);
                futex_wait(clock_seq, seen, &wait);
            }
            continue;
        }
        clock_until.store(due);
        if (clock_seq.load() != seen) continue;
        if (!due) {
            futex_wait(clock_seq, seen, nullptr);
            continue;
        }
        const timespec wait = after_ticks(due - now);
        futex_wait(clock_seq, seen, &wait);
    }
}

void on_service_signal(int, siginfo_t *, void *context) {
    // FPCR is the C default here; the signal's return restores the interrupted one.
    asm volatile("msr fpcr, xzr" ::: "memory");
    handlers_running.fetch_add(1);
    const int saved_errno = errno;
    const timer_registers registers{context};
    const uint64_t pc = static_cast<ucontext_t *>(context)->uc_mcontext.pc;
    for (;;) {
        void *const opaque = handler_opaque.load();
        if (wake_wanted.exchange(false))
            if (const timer_handler wake = on_wake.load(); wake && opaque)
                if (const uint64_t next = wake(opaque, pc, guest_counter(), registers)) schedule_target(next);
        if (uint64_t due = target.load(); due && guest_counter() >= due && target.compare_exchange_strong(due, 0)) {
            clock_seq.fetch_add(1);
            if (const timer_handler timer = on_timer.load(); timer && opaque)
                if (const uint64_t next = timer(opaque, pc, guest_counter(), registers)) schedule_target(next);
        }
        signal_out.store(false);
        const uint64_t due = target.load();
        if (!wake_wanted.load() && !(due && guest_counter() >= due)) break;
        if (signal_out.exchange(true)) break;
    }
    // A timed futex wait returns EINTR: a timed wait is never restarted.
    halt_seq.fetch_add(1);
    errno = saved_errno;
    handlers_running.fetch_sub(1);
}

// Alternate signal stack: Bionic gives every thread one.
struct alternate_stack {
    static constexpr size_t guard = 4096, size = 64 * 1024;
    uint8_t *base{};
    ~alternate_stack() {
        if (!base) return;
        stack_t current{};
        if (sigaltstack(nullptr, &current) == 0 && current.ss_sp == base + guard) {
            stack_t off{};
            off.ss_flags = SS_DISABLE;
            sigaltstack(&off, nullptr);
        }
        munmap(base, guard + size);
    }
};
void ensure_alternate_stack() {
    static thread_local alternate_stack own;
    stack_t current{};
    if (own.base || sigaltstack(nullptr, &current) != 0 || !(current.ss_flags & SS_DISABLE)) return;
    void *const mapped = mmap(nullptr, alternate_stack::guard + alternate_stack::size, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapped == MAP_FAILED) return;
    auto *const base = static_cast<uint8_t *>(mapped);
    stack_t stack{};
    stack.ss_sp = base + alternate_stack::guard;
    stack.ss_size = alternate_stack::size;
    if (mprotect(base, alternate_stack::guard, PROT_NONE) == 0 && sigaltstack(&stack, nullptr) == 0) own.base = base;
    else munmap(base, alternate_stack::guard + alternate_stack::size);
}

#if defined(__ANDROID__)
long core_khz[CPU_SETSIZE];
cpu_set_t cores_reported;

void report_cores(const cpu_set_t &cores) {
    if (CPU_EQUAL(&cores, &cores_reported)) return;
    cores_reported = cores;
    static const char start[] = "[process-host] the CPU's thread may use cores";
    char line[sizeof start + 64];
    size_t n = sizeof start - 1;
    std::memcpy(line, start, n);
    for (int cpu = 0; cpu < CPU_SETSIZE && n < sizeof line - 5; ++cpu) {
        if (!CPU_ISSET(cpu, &cores)) continue;
        line[n++] = ' ';
        if (cpu >= 100) line[n++] = static_cast<char>('0' + cpu / 100);
        if (cpu >= 10) line[n++] = static_cast<char>('0' + cpu / 10 % 10);
        line[n++] = static_cast<char>('0' + cpu % 10);
    }
    line[n++] = '\n';
    const int saved_errno = errno;
    while (write(STDERR_FILENO, line, n) < 0 && errno == EINTR) {}
    errno = saved_errno;
}

// An Android device's cores differ in top clock, and left alone the scheduler moves the thread
// among them all. A lone core is the one a device caps first.
void keep_to_fastest_cores() {
    cpu_set_t allowed, fastest;
    if (sched_getaffinity(0, sizeof allowed, &allowed) != 0) return;
    CPU_ZERO(&fastest);
    long best{};
    for (int cpu = 0; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET(cpu, &allowed) || !core_khz[cpu] || core_khz[cpu] < best) continue;
        if (core_khz[cpu] > best) {
            best = core_khz[cpu];
            CPU_ZERO(&fastest);
        }
        CPU_SET(cpu, &fastest);
    }
    if (CPU_COUNT(&fastest) >= 2 && !CPU_EQUAL(&fastest, &allowed) &&
        sched_setaffinity(0, sizeof fastest, &fastest) == 0) allowed = fastest;
    report_cores(allowed);
}

void first_keep_to_fastest_cores() {
    CPU_ZERO(&cores_reported);
    const int cores = std::min<long>(sysconf(_SC_NPROCESSORS_CONF), CPU_SETSIZE);
    std::fprintf(stderr, "[process-host] the cores' top clocks (MHz):");
    for (int cpu = 0; cpu < cores; ++cpu) {
        char path[64];
        std::snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", cpu);
        std::FILE *const file = std::fopen(path, "r");
        if (file) {
            if (std::fscanf(file, "%ld", &core_khz[cpu]) != 1) core_khz[cpu] = 0;
            std::fclose(file);
        }
        std::fprintf(stderr, " %ld", core_khz[cpu] / 1000);
    }
    std::fprintf(stderr, "\n");
    keep_to_fastest_cores();
}
#endif

void note_cpu_thread() {
    static thread_local long self{};
    if (!self) self = syscall(SYS_gettid);
    if (cpu_tid.load(std::memory_order_relaxed) == self) {
#if defined(__ANDROID__)
        // A move between cpusets, as the app goes to the background and returns, clears the
        // thread's mask on kernels before 6.2.
        static thread_local uint32_t arms{};
        if (!(++arms & 0xfff)) keep_to_fastest_cores();
#endif
        return;
    }
    prctl(PR_SET_TIMERSLACK, 1UL, 0, 0, 0);
#if defined(__ANDROID__)
    first_keep_to_fastest_cores();
#endif
    ensure_alternate_stack();
    signal_out.store(false);
    cpu_tid.store(self, std::memory_order_release);
}
} // namespace

bool set_timer_handlers(timer_handler timer, timer_handler wake, void *opaque) {
    static std::once_flag started;
    static bool ready{};
    std::call_once(started, [] {
        service_signal = SIGRTMIN + 4;
        struct sigaction action{};
        action.sa_sigaction = on_service_signal;
        // Restarted: a timed wait, a sleep or a poll returns EINTR all the same.
        action.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
        sigemptyset(&action.sa_mask);
        if (sigaction(service_signal, &action, nullptr) != 0) {
            std::perror("[process-host] sigaction (service timer)");
            return;
        }
        std::thread(clock_main).detach();
        ready = true;
    });
    if (!ready) return false;
    handler_opaque.store(nullptr);
    while (handlers_running.load()) asm volatile("yield");
    on_timer.store(timer);
    on_wake.store(wake);
    if (timer || wake) handler_opaque.store(opaque);
    else cpu_tid.store(0);
    return true;
}

void use_every_core() {
#if defined(__ANDROID__)
    cpu_set_t every;
    std::memset(&every, 0xff, sizeof every);
    sched_setaffinity(0, sizeof every, &every);
#endif
}

void schedule_service_timer(uint64_t compare) {
    note_cpu_thread();
    schedule_target(compare);
}

void unschedule_service_timer() {
    target.store(0);
    clock_seq.fetch_add(1);
}

void request_wake() {
    wake_wanted.store(true);
    interrupt_cpu();
}

void halt_until_event(uint64_t counter, const volatile bool *woken) {
    note_cpu_thread();
    for (;;) {
        const uint32_t seen = halt_seq.load();
        if (woken && *woken) return;
        const uint64_t now = guest_counter();
        if (now >= counter) return;
        const timespec wait = after_ticks(counter - now);
        futex_wait(halt_seq, seen, &wait);
    }
}

void wait_until(uint64_t counter) { halt_until_event(counter, nullptr); }

bool nap(uint64_t ticks) {
    halt_until_event(guest_counter() + ticks, nullptr);
    return true;
}

bool timer_registers::protect_checkpoint() const {
    if (!checkpoint) return false;
    if (checkpoint_write_protected.load()) return true;
    if (mprotect(checkpoint, 4096, PROT_READ) != 0) return false;
    checkpoint_write_protected.store(true);
    return true;
}

void set_checkpoint_page(void *page) {
    unprotect_checkpoint();
    checkpoint = page;
}

void unprotect_checkpoint() {
    if (!checkpoint_write_protected.load(std::memory_order_relaxed)) return;
    sigset_t block, previous;
    sigemptyset(&block);
    sigaddset(&block, service_signal);
    pthread_sigmask(SIG_BLOCK, &block, &previous);
    if (checkpoint_write_protected.exchange(false)) mprotect(checkpoint, 4096, PROT_READ | PROT_WRITE);
    pthread_sigmask(SIG_SETMASK, &previous, nullptr);
}
} // namespace process_host
