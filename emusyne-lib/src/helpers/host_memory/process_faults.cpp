#include "process_faults.h"
#include "process_context.h"
#include <array>
#include <atomic>
#include <mutex>

#if defined(__x86_64__) || defined(_M_X64) || defined(__aarch64__) || defined(_M_ARM64)
namespace host_memory::process_faults {
namespace {
struct range {
    std::atomic<uint64_t> begin{}, end{};
    std::atomic<fault_handler> handler{};
    std::atomic<void *> opaque{};
};
std::array<range, 16> ranges;
std::mutex changes;
unsigned live{};
#if defined(_WIN32)
void *vectored{};
#else
struct sigaction previous_segv{}, previous_bus{};
#endif

// The range holding address, or null. A handler is published last and cleared first.
const range *find(uint64_t address) {
    for (const range &r : ranges) {
        const fault_handler handler = r.handler.load(std::memory_order_acquire);
        if (handler && address >= r.begin.load(std::memory_order_relaxed) &&
            address < r.end.load(std::memory_order_relaxed))
            return &r;
    }
    return nullptr;
}

#if defined(_WIN32)
LONG WINAPI on_exception(EXCEPTION_POINTERS *exception) {
    const EXCEPTION_RECORD &record = *exception->ExceptionRecord;
    if (record.ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    const uint64_t address = record.ExceptionInformation[1];
    const range *r = find(address);
    if (!r) return EXCEPTION_CONTINUE_SEARCH;
    host_fault_context context{};
    process_context::load(*exception->ContextRecord, context);
    const fault_result result = r->handler.load(std::memory_order_relaxed)(
        r->opaque.load(std::memory_order_relaxed), address, process_context::access(record), context);
    if (result == fault_result::resume) process_context::store(context, *exception->ContextRecord);
    return result == fault_result::not_ours ? EXCEPTION_CONTINUE_SEARCH : EXCEPTION_CONTINUE_EXECUTION;
}
#else
void pass_on(struct sigaction &previous, int signal, siginfo_t *info, void *os) {
    if (previous.sa_flags & SA_SIGINFO) {
        if (previous.sa_sigaction) {
            previous.sa_sigaction(signal, info, os);
            return;
        }
    } else if (previous.sa_handler == SIG_IGN) {
        return;
    } else if (previous.sa_handler && previous.sa_handler != SIG_DFL) {
        previous.sa_handler(signal);
        return;
    }
    ::signal(signal, SIG_DFL);
    ::raise(signal);
}

void on_signal(int signal, siginfo_t *info, void *os) {
    const uint64_t address = reinterpret_cast<uint64_t>(info->si_addr);
    if (const range *r = find(address)) {
        host_fault_context context{};
        process_context::load(os, context);
        const fault_result result = r->handler.load(std::memory_order_relaxed)(
            r->opaque.load(std::memory_order_relaxed), address, process_context::access(os), context);
        if (result == fault_result::resume) process_context::store(context, os);
        if (result != fault_result::not_ours) return;
    }
    pass_on(signal == SIGBUS ? previous_bus : previous_segv, signal, info, os);
}
#endif

bool install() {
#if defined(_WIN32)
    vectored = AddVectoredExceptionHandler(1, on_exception);
    return vectored != nullptr;
#else
    struct sigaction action{};
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    return sigaction(SIGSEGV, &action, &previous_segv) == 0 && sigaction(SIGBUS, &action, &previous_bus) == 0;
#endif
}

void uninstall() {
#if defined(_WIN32)
    if (vectored) RemoveVectoredExceptionHandler(vectored);
    vectored = nullptr;
#else
    sigaction(SIGSEGV, &previous_segv, nullptr);
    sigaction(SIGBUS, &previous_bus, nullptr);
#endif
}
} // namespace

bool add(void *address, size_t bytes, fault_handler handler, void *opaque) {
    const std::lock_guard held(changes);
    if (!address || !bytes || !handler) return false;
    const uint64_t begin = reinterpret_cast<uint64_t>(address), end = begin + bytes;
    for (const range &r : ranges)
        if (r.handler.load(std::memory_order_relaxed) && begin < r.end.load(std::memory_order_relaxed) &&
            r.begin.load(std::memory_order_relaxed) < end)
            return false;
    for (range &r : ranges) {
        if (r.handler.load(std::memory_order_relaxed)) continue;
        if (!live && !install()) return false;
        r.begin.store(begin, std::memory_order_relaxed);
        r.end.store(end, std::memory_order_relaxed);
        r.opaque.store(opaque, std::memory_order_relaxed);
        r.handler.store(handler, std::memory_order_release);
        live++;
        return true;
    }
    return false;
}

void remove(void *address) {
    const std::lock_guard held(changes);
    for (range &r : ranges)
        if (r.handler.load(std::memory_order_relaxed) &&
            r.begin.load(std::memory_order_relaxed) == reinterpret_cast<uint64_t>(address)) {
            r.handler.store(nullptr, std::memory_order_release);
            if (!--live) uninstall();
            return;
        }
}
} // namespace host_memory::process_faults
#else
namespace host_memory::process_faults {
void remove(void *) {}
}
#endif
