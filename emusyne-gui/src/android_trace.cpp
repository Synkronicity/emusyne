// Android's diagnostics in the app's log (app_trace.h): steps, beats, a stopped thread's stack, a fatal signal's.
#if defined(__ANDROID__)
#include "app_trace.h"
#include "helpers/waiting_in.h"

#include <atomic>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <thread>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>
#include <unwind.h>

namespace {
// Reports go straight to the log file: stderr reaches it through a pipe and a thread that die with the
// process.
int log_fd = -1;
struct sigaction crash_old[32];

// SIGRTMIN + 4 is the process host's service signal.
int stack_signal() { return SIGRTMIN + 6; }

std::atomic<uint64_t> ui_turns{0};
std::atomic<bool> ui_wait{false}, in_front{true}, ui_known{false};
std::atomic<pthread_t> ui_thread{};

std::atomic<bool> emu_running{false}, emu_inside{false};
std::atomic<uint64_t> emu_works{0}, emu_work_began_ms{0};
std::atomic<pthread_t> emu_thread{};

std::atomic<bool> stack_written{false};
std::atomic<bool> traced{false};

std::mutex mark_lock;
char last_mark[200] = "the app started";

uint64_t now_ms() {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<uint64_t>(t.tv_sec) * 1000u + static_cast<uint64_t>(t.tv_nsec) / 1000000u;
}

void put(const char *text) {
    if (log_fd >= 0) (void)!write(log_fd, text, std::strlen(text));
}

void put_frame(uintptr_t pc) {
    char line[320];
    Dl_info info{};
    if (pc && dladdr(reinterpret_cast<void *>(pc), &info) && info.dli_fname) {
        const char *slash = std::strrchr(info.dli_fname, '/');
        std::snprintf(line, sizeof line, "  %s+0x%zx %s\n", slash ? slash + 1 : info.dli_fname,
                      static_cast<size_t>(pc - reinterpret_cast<uintptr_t>(info.dli_fbase)),
                      info.dli_sname ? info.dli_sname : "");
    } else {
        std::snprintf(line, sizeof line, "  0x%zx\n", static_cast<size_t>(pc));
    }
    put(line);
}

_Unwind_Reason_Code unwind_frame(_Unwind_Context *context, void *count) {
    put_frame(_Unwind_GetIP(context));
    return ++*static_cast<int *>(count) < 40 ? _URC_NO_REASON : _URC_END_OF_STACK;
}

// A word read through a pipe: an address that is not readable fails the write (EFAULT) instead of faulting.
int probe[2] = {-1, -1};

bool read_word(uintptr_t at, uintptr_t &value) {
    if (probe[1] < 0 || write(probe[1], reinterpret_cast<const void *>(at), sizeof value) != sizeof value) return false;
    return read(probe[0], &value, sizeof value) == sizeof value;
}

// The frame records (x29 the record, [x29] the caller's, [x29 + 8] the return address): they go on through
// code without unwind tables (a driver built without them) where _Unwind_Backtrace stops.
void put_frame_chain(const ucontext_t *uc) {
    put("  frame records:\n");
    uintptr_t fp = static_cast<uintptr_t>(uc->uc_mcontext.regs[29]);
    for (int n = 0; n < 48 && fp && !(fp & 7); n++) {
        uintptr_t caller = 0, lr = 0;
        if (!read_word(fp, caller) || !read_word(fp + 8, lr)) break;
        // Above the address (48 bits, or 39 on some kernels): a pointer's tag or authentication code.
        uintptr_t pc = lr & ((uintptr_t{1} << 48) - 1);
        Dl_info info{};
        if (!dladdr(reinterpret_cast<void *>(pc), &info)) {
            const uintptr_t narrow = lr & ((uintptr_t{1} << 39) - 1);
            if (dladdr(reinterpret_cast<void *>(narrow), &info)) pc = narrow;
        }
        put_frame(pc);
        if (caller <= fp) break;
        fp = caller;
    }
}

void put_stack(const ucontext_t *uc) {
    if (jsm::waiting_in) {
        put("  waiting in: ");
        put(jsm::waiting_in);
        put("\n");
    }
    put("  pc, lr:\n");
    put_frame(static_cast<uintptr_t>(uc->uc_mcontext.pc));
    put_frame(static_cast<uintptr_t>(uc->uc_mcontext.regs[30]));
    put("  stack:\n");
    int count = 0;
    _Unwind_Backtrace(unwind_frame, &count);
    put_frame_chain(uc);
}

void on_fatal_signal(int signal, siginfo_t *info, void *context) {
    char line[200];
    std::snprintf(line, sizeof line, "\n%8.3f [crash] signal %d (code %d) at %p in thread %d\n", app_trace::seconds(),
                  signal, info->si_code, info->si_addr, static_cast<int>(gettid()));
    put(line);
    put_stack(static_cast<const ucontext_t *>(context));
    sigaction(signal, &crash_old[signal], nullptr);
    // A fault returns to its instruction, which faults again under the old handler (the system's report);
    // a signal sent (abort, kill) is sent again.
    if (info->si_code <= 0) raise(signal);
}

void on_stack_request(int, siginfo_t *, void *context) {
    put_stack(static_cast<const ucontext_t *>(context));
    stack_written.store(true, std::memory_order_release);
}

void say_stack(pthread_t thread, const char *who, double stopped_s) {
    char line[400];
    {
        std::lock_guard guard(mark_lock);
        std::snprintf(line, sizeof line, "%8.3f [watchdog] %s has not moved for %.1f s (last step: %s); its stack:\n",
                      app_trace::seconds(), who, stopped_s, last_mark);
    }
    put(line);
    stack_written.store(false, std::memory_order_release);
    if (pthread_kill(thread, stack_signal()) != 0) {
        put("  (the thread is gone)\n");
        return;
    }
    for (int waited = 0; waited < 100 && !stack_written.load(std::memory_order_acquire); waited++) usleep(5000);
    if (!stack_written.load(std::memory_order_acquire)) put("  (no answer in 0.5 s: the thread takes no signals now)\n");
}

void watch() {
    pthread_setname_np(pthread_self(), "emusyne-watch");
    uint64_t ui_seen = ui_turns.load(), ui_since = now_ms(), ui_said = 0;
    uint64_t emu_said_for = ~0ull, emu_said_at = 0;
    uint64_t beat_ui = ui_seen, beat_emu = emu_works.load(), next_beat = now_ms() + 5000;
    for (;;) {
        usleep(250000);
        const uint64_t now = now_ms();

        const uint64_t ui = ui_turns.load(std::memory_order_relaxed);
        if (ui != ui_seen || ui_wait.load() || !in_front.load() || !ui_known.load()) {
            ui_seen = ui;
            ui_since = now;
            ui_said = 0;
        } else if (now - ui_since >= 3000 && (!ui_said || now - ui_said >= 10000)) {
            say_stack(ui_thread.load(), "the UI loop", static_cast<double>(now - ui_since) / 1000.0);
            ui_said = now;
        }

        if (emu_running.load() && emu_inside.load()) {
            const uint64_t work = emu_works.load(), began = emu_work_began_ms.load();
            if (began <= now && now - began >= 3000 && (emu_said_for != work || now - emu_said_at >= 10000)) {
                say_stack(emu_thread.load(), "the emulation thread's frame", static_cast<double>(now - began) / 1000.0);
                emu_said_for = work;
                emu_said_at = now;
            }
        }

        if (now >= next_beat) {
            const uint64_t emu = emu_works.load();
            std::lock_guard guard(mark_lock);
            std::fprintf(stderr, "[beat] UI %llu turns (+%llu)%s%s; emulation %s, %llu frames (+%llu); last step: %s\n",
                         static_cast<unsigned long long>(ui), static_cast<unsigned long long>(ui - beat_ui),
                         in_front.load() ? "" : ", in the background", ui_wait.load() ? ", waiting on a system picker" : "",
                         emu_running.load() ? (emu_inside.load() ? "running" : "between frames") : "not running",
                         static_cast<unsigned long long>(emu), static_cast<unsigned long long>(emu - beat_emu), last_mark);
            beat_ui = ui;
            beat_emu = emu;
            next_beat = now + 5000;
        }
    }
}
}

namespace app_trace {
void start(int fd) {
    if (log_fd >= 0 || fd < 0) return;
    log_fd = fd;
    if (pipe2(probe, O_CLOEXEC | O_NONBLOCK) != 0) probe[0] = probe[1] = -1;
    struct sigaction action{};
    action.sa_sigaction = on_fatal_signal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (int signal : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGTRAP}) sigaction(signal, &action, &crash_old[signal]);
    struct sigaction request{};
    request.sa_sigaction = on_stack_request;
    request.sa_flags = SA_SIGINFO | SA_RESTART | SA_ONSTACK;
    sigemptyset(&request.sa_mask);
    sigaction(stack_signal(), &request, nullptr);
}

bool tracing() { return traced.load(std::memory_order_relaxed); }

void begin_tracing() {
    if (log_fd < 0 || traced.exchange(true)) return;
    // The watcher takes no signals: one sent to the process goes to a thread that handles it.
    sigset_t all, before;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &before);
    std::thread(watch).detach();
    pthread_sigmask(SIG_SETMASK, &before, nullptr);
}

void mark(const char *format, ...) {
    if (!tracing()) return;
    char text[200];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    std::lock_guard guard(mark_lock);
    std::snprintf(last_mark, sizeof last_mark, "%s", text);
    std::fprintf(stderr, "[trace] %s\n", text);
}

void ui_beat() {
    if (!tracing()) return;
    if (!ui_known.load(std::memory_order_relaxed)) {
        ui_thread.store(pthread_self());
        ui_known.store(true);
    }
    ui_turns.fetch_add(1, std::memory_order_relaxed);
}

void ui_waiting(bool waiting) { ui_wait.store(waiting); }

void foreground(bool front) { in_front.store(front); }

void emu_thread_begin() {
    emu_thread.store(pthread_self());
    emu_works.store(0);
    emu_running.store(true);
    mark("the emulation thread is up");
}

void emu_work(bool inside) {
    if (!tracing()) return;
    const uint64_t now = now_ms();
    if (inside) {
        emu_work_began_ms.store(now, std::memory_order_relaxed);
        emu_inside.store(true, std::memory_order_release);
        return;
    }
    emu_inside.store(false, std::memory_order_release);
    const uint64_t took = now - emu_work_began_ms.load(std::memory_order_relaxed);
    const uint64_t done = emu_works.fetch_add(1, std::memory_order_relaxed) + 1;
    if (done == 1) mark("the first emulated frame is done (%llu ms)", static_cast<unsigned long long>(took));
    else if (took >= 1000) mark("emulated frame %llu took %.1f s", static_cast<unsigned long long>(done), took / 1000.0);
}

void emu_thread_end() {
    emu_running.store(false);
    emu_inside.store(false);
    mark("the emulation thread has ended");
}
}
#endif
