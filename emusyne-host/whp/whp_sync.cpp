#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "../resident/host_service_ids.h"
#include <intrin.h>
#include <atomic>
#include <algorithm>
#include <vector>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include "whp_runtime.h"
#include "whp_imports.h"
namespace {
constexpr unsigned sync_service = host_memory::service_id::sync;
// Critical sections too (std::recursive_mutex's): Windows keeps their wait and debug state where the VM does not map.
// Sleeps and yields too (std::this_thread::sleep_for's, the machine's parks): system calls the VM cannot make.
enum class operation : unsigned { acquire, release, try_acquire, sleep, wake, wake_all, cs_enter, cs_leave, cs_try_enter,
                                  cs_initialize, cs_delete, pause, yield, wait_one };
struct request {
    operation op;
    PSRWLOCK lock{};
    PCONDITION_VARIABLE cv{};
    DWORD milliseconds{};
    ULONG flags{};
    BOOL result{};
    DWORD error{};
    LPCRITICAL_SECTION section{};
    HANDLE handle{};
};
template<class T> T resolve(const char *name) {
    return reinterpret_cast<T>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), name));
}

struct api {
    decltype(&AcquireSRWLockExclusive) acquire = resolve<decltype(acquire)>("AcquireSRWLockExclusive");
    decltype(&ReleaseSRWLockExclusive) release = resolve<decltype(release)>("ReleaseSRWLockExclusive");
    decltype(&TryAcquireSRWLockExclusive) try_acquire = resolve<decltype(try_acquire)>("TryAcquireSRWLockExclusive");
    decltype(&SleepConditionVariableSRW) sleep = resolve<decltype(sleep)>("SleepConditionVariableSRW");
    decltype(&WakeConditionVariable) wake = resolve<decltype(wake)>("WakeConditionVariable");
    decltype(&WakeAllConditionVariable) wake_all = resolve<decltype(wake_all)>("WakeAllConditionVariable");
    decltype(&EnterCriticalSection) cs_enter = resolve<decltype(cs_enter)>("EnterCriticalSection");
    decltype(&LeaveCriticalSection) cs_leave = resolve<decltype(cs_leave)>("LeaveCriticalSection");
    decltype(&TryEnterCriticalSection) cs_try_enter = resolve<decltype(cs_try_enter)>("TryEnterCriticalSection");
    decltype(&InitializeCriticalSection) cs_initialize = resolve<decltype(cs_initialize)>("InitializeCriticalSection");
    decltype(&DeleteCriticalSection) cs_delete = resolve<decltype(cs_delete)>("DeleteCriticalSection");
    decltype(&Sleep) pause = resolve<decltype(pause)>("Sleep");
    decltype(&SwitchToThread) yield = resolve<decltype(yield)>("SwitchToThread");
    decltype(&WaitForSingleObjectEx) wait_one = resolve<decltype(wait_one)>("WaitForSingleObjectEx");
};
api &native() { static api functions; return functions; }

// Host calls by operation (the report at exit).
std::atomic<uint64_t> calls_by_op[16]{};
// WHP_SYNC_STATS=1: the VM's own lock operations counted too (acquires and enters, each with its release or leave).
bool count_fast{};
std::atomic<uint64_t> fast_acquires{0}, fast_enters{0};
// Who takes them (WHP_SYNC_STATS, one acquire or enter in 64): the first return addresses into the exe found on the stack
// (std::mutex reaches here through libc++'s DLL), as a tuple, counted in the VM and outside it apart.
uintptr_t exe_low{}, exe_high{};
constexpr unsigned caller_depth = 4, caller_slots = 2048;
struct caller_slot {
    std::atomic<uint64_t> hash{0}, count{0};
    uintptr_t at[caller_depth]{};
};
caller_slot callers[3][caller_slots];
[[gnu::noinline]] void note_caller(unsigned in_vm) {
    static thread_local uint32_t tick;
    if ((++tick & 63) != 0) return;
    uintptr_t found[caller_depth]{};
    unsigned n = 0;
    const auto *sp = reinterpret_cast<const uintptr_t *>(__builtin_frame_address(0));
    for (unsigned i = 0; i != 96 && n != caller_depth; ++i)
        if (sp[i] >= exe_low && sp[i] < exe_high) found[n++] = sp[i];
    uint64_t h = 1469598103934665603ull;
    for (unsigned i = 0; i != caller_depth; ++i) h = (h ^ found[i]) * 1099511628211ull;
    if (!h) h = 1;
    for (unsigned i = 0; i != caller_slots; ++i) {
        caller_slot &slot = callers[in_vm][(h + i) & (caller_slots - 1)];
        uint64_t seen = slot.hash.load(std::memory_order_acquire);
        if (seen == h) { slot.count.fetch_add(1, std::memory_order_relaxed); return; }
        if (seen) continue;
        for (unsigned k = 0; k != caller_depth; ++k) slot.at[k] = found[k];
        if (slot.hash.compare_exchange_strong(seen, h, std::memory_order_acq_rel)) { slot.count.fetch_add(1, std::memory_order_relaxed); return; }
        if (seen == h) { slot.count.fetch_add(1, std::memory_order_relaxed); return; }
    }
}
void report_callers() {
    for (unsigned v = 0; v != 3; ++v) {
        std::vector<const caller_slot *> top;
        for (const caller_slot &slot : callers[v])
            if (slot.hash.load()) top.push_back(&slot);
        std::sort(top.begin(), top.end(), [](const caller_slot *a, const caller_slot *b) { return a->count.load() > b->count.load(); });
        static const char *const tables[3]{"lock callers outside the VM", "lock callers in the VM", "time service callers (the VM's)"};
        std::fprintf(stderr, "[whp-sync] %s (sampled 1 in 64; exe offsets):\n", tables[v]);
        for (size_t i = 0; i < top.size() && i < 24; ++i) {
            std::fprintf(stderr, "[whp-sync]   %llu", static_cast<unsigned long long>(top[i]->count.load()));
            for (unsigned k = 0; k != caller_depth; ++k)
                if (top[i]->at[k]) std::fprintf(stderr, " +%llx", static_cast<unsigned long long>(top[i]->at[k] - exe_low));
            std::fprintf(stderr, "\n");
        }
    }
}
void report_calls() {
    report_callers();
    whp::report_host_functions();
    static const char *const names[]{"acquire", "release", "try_acquire", "sleep", "wake", "wake_all", "cs_enter", "cs_leave",
                                     "cs_try_enter", "cs_initialize", "cs_delete", "pause", "yield", "wait_one"};
    std::fprintf(stderr, "[whp-sync] host calls:");
    for (unsigned i = 0; i != 14; ++i)
        if (const uint64_t n = calls_by_op[i].load()) std::fprintf(stderr, " %s %llu", names[i], static_cast<unsigned long long>(n));
    std::fprintf(stderr, "\n[whp-sync] in the VM: %llu SRW acquires, %llu critical section enters\n",
                 static_cast<unsigned long long>(fast_acquires.load()), static_cast<unsigned long long>(fast_enters.load()));
}

int invoke(void *, void *opaque) noexcept {
    auto &r = *static_cast<request *>(opaque);
    auto &a = native();
    calls_by_op[static_cast<unsigned>(r.op) & 15].fetch_add(1, std::memory_order_relaxed);
    switch (r.op) {
        case operation::acquire: a.acquire(r.lock); break;
        case operation::release: a.release(r.lock); break;
        case operation::try_acquire: r.result = a.try_acquire(r.lock); break;
        case operation::sleep:
            r.result = a.sleep(r.cv, r.lock, r.milliseconds, r.flags);
            r.error = r.result ? ERROR_SUCCESS : GetLastError();
            break;
        case operation::wake: a.wake(r.cv); break;
        case operation::wake_all: a.wake_all(r.cv); break;
        case operation::cs_enter: a.cs_enter(r.section); break;
        case operation::cs_leave: a.cs_leave(r.section); break;
        case operation::cs_try_enter: r.result = a.cs_try_enter(r.section); break;
        case operation::cs_initialize: a.cs_initialize(r.section); break;
        case operation::cs_delete: a.cs_delete(r.section); break;
        case operation::pause: a.pause(r.milliseconds); break;
        case operation::yield: r.result = a.yield(); break;
        case operation::wait_one:
            r.result = static_cast<BOOL>(a.wait_one(r.handle, r.milliseconds, r.flags != 0));
            r.error = GetLastError();
            break;
        default: return -1;
    }
    return 0;
}

void dispatch(request &r) {
    if (whp::resident()) {
        if (whp::call_host_service(sync_service, &r)) std::abort();
        // WHP run-loop APIs may change LastError after the host wait returns.
        if (r.op == operation::sleep && !r.result) __writegsdword(0x68, r.error);
    } else if (invoke(nullptr, &r)) std::abort();
}

// In the VM, an SRW lock's uncontended paths are Windows' own, on the lock's word (bit 0 the lock; any other bit a
// waiter's, kept by the host's calls): taken by setting bit 0 (lock bts, as AcquireSRWLockExclusive's fast path), so
// a lock held or waited on by a host thread is the same lock; given back by 1 -> 0 where no other bit is set. Anything
// else (a waiter to wake, a lock held a while) is the host's real call. WHP_SYNC_SLOW=1 (a test switch): every call
// the host's.
// (Set once at install, before the redirects: a static local's guard here would take a lock that comes back here.)
bool all_slow{};
bool fast_paths() { return !all_slow && whp::resident(); }
inline bool take_bit(PSRWLOCK lock) {
    return !_interlockedbittestandset64(reinterpret_cast<volatile long long *>(&lock->Ptr), 0);
}
void WINAPI acquire(PSRWLOCK lock) {
    if (count_fast) {
        const bool in_vm = whp::resident();
        if (in_vm) fast_acquires.fetch_add(1, std::memory_order_relaxed);
        note_caller(in_vm);
    }
    if (fast_paths())
        for (unsigned spin = 0; spin != 128; ++spin) {
            if (take_bit(lock)) return;
            _mm_pause();
        }
    request r{operation::acquire, lock};
    dispatch(r);
}
void WINAPI release(PSRWLOCK lock) {
    if (fast_paths() &&
        _InterlockedCompareExchangePointer(&lock->Ptr, nullptr, reinterpret_cast<void *>(uintptr_t{1})) ==
            reinterpret_cast<void *>(uintptr_t{1}))
        return;
    request r{operation::release, lock};
    dispatch(r);
}

BOOLEAN WINAPI try_acquire(PSRWLOCK lock) {
    if (fast_paths()) return take_bit(lock);
    request r{operation::try_acquire, lock}; dispatch(r); return r.result != FALSE;
}

BOOL WINAPI sleep_cv(PCONDITION_VARIABLE cv, PSRWLOCK lock, DWORD milliseconds, ULONG flags) {
    request r{operation::sleep, lock, cv, milliseconds, flags}; dispatch(r); return r.result;
}

void WINAPI wake(PCONDITION_VARIABLE cv) { request r{operation::wake, nullptr, cv}; dispatch(r); }
void WINAPI wake_all(PCONDITION_VARIABLE cv) { request r{operation::wake_all, nullptr, cv}; dispatch(r); }
void WINAPI initialize_lock(PSRWLOCK lock) { lock->Ptr = nullptr; }
// A critical section's uncontended paths in the VM, Windows 11's own (RtlEnterCriticalSection: lock btr on LockCount's
// bit 0, set while free; RtlLeaveCriticalSection: LockCount -2 -> -1 where no thread waits); the owner TEB's
// ClientId.UniqueThread (+0x48). Anything else, the host's real call. (Windows' optional record of the sections a
// thread holds, at TEB+0x1850, is left to its own calls.)
inline volatile long *lock_count(LPCRITICAL_SECTION s) { return reinterpret_cast<volatile long *>(&s->LockCount); }
inline HANDLE this_thread_id() { return reinterpret_cast<HANDLE>(__readgsqword(0x48)); }
inline bool enter_fast(LPCRITICAL_SECTION s) {
    const HANDLE me = this_thread_id();
    for (unsigned spin = 0; spin != 128; ++spin) {
        if (_interlockedbittestandreset(lock_count(s), 0)) {
            s->OwningThread = me;
            s->RecursionCount = 1;
            return true;
        }
        if (s->OwningThread == me) {
            ++s->RecursionCount;
            return true;
        }
        _mm_pause();
    }
    return false;
}
void WINAPI enter_section(LPCRITICAL_SECTION s) {
    if (count_fast) {
        const bool in_vm = whp::resident();
        if (in_vm) fast_enters.fetch_add(1, std::memory_order_relaxed);
        note_caller(in_vm);
    }
    if (fast_paths() && enter_fast(s)) return;
    request r{operation::cs_enter}; r.section = s; dispatch(r);
}
void WINAPI leave_section(LPCRITICAL_SECTION s) {
    if (fast_paths()) {
        if (s->RecursionCount > 1) {
            --s->RecursionCount;
            return;
        }
        if (*lock_count(s) == -2) {
            const HANDLE me = s->OwningThread;
            s->RecursionCount = 0;
            s->OwningThread = nullptr;
            if (_InterlockedCompareExchange(lock_count(s), -1, -2) == -2) return;
            // A waiter came: the host's call, as the owner again.
            s->OwningThread = me;
            s->RecursionCount = 1;
        }
    }
    request r{operation::cs_leave}; r.section = s; dispatch(r);
}
BOOL WINAPI try_enter_section(LPCRITICAL_SECTION s) {
    if (fast_paths()) {
        if (_interlockedbittestandreset(lock_count(s), 0)) {
            s->OwningThread = this_thread_id();
            s->RecursionCount = 1;
            return TRUE;
        }
        if (s->OwningThread == this_thread_id()) {
            ++s->RecursionCount;
            return TRUE;
        }
    }
    request r{operation::cs_try_enter};
    r.section = s;
    dispatch(r);
    return r.result;
}
void WINAPI initialize_section(LPCRITICAL_SECTION s) { request r{operation::cs_initialize}; r.section = s; dispatch(r); }
void WINAPI delete_section(LPCRITICAL_SECTION s) { request r{operation::cs_delete}; r.section = s; dispatch(r); }
void WINAPI pause_ms(DWORD milliseconds) { request r{operation::pause}; r.milliseconds = milliseconds; dispatch(r); }
BOOL WINAPI yield_thread() {
    request r{operation::yield};
    dispatch(r);
    return r.result;
}
DWORD WINAPI wait_one_ex(HANDLE handle, DWORD milliseconds, BOOL alertable) {
    request r{operation::wait_one};
    r.handle = handle;
    r.milliseconds = milliseconds;
    r.flags = alertable ? 1 : 0;
    dispatch(r);
    return static_cast<DWORD>(r.result);
}
DWORD WINAPI wait_one(HANDLE handle, DWORD milliseconds) { return wait_one_ex(handle, milliseconds, FALSE); }
// Windows x64 TEB LastErrorValue.
DWORD WINAPI get_last_error() { return __readgsdword(0x68); }
void WINAPI set_last_error(DWORD error) { __writegsdword(0x68, error); }
}

namespace whp {
void note_service_caller(unsigned table) {
    if (count_fast) note_caller(table);
}
bool install_sync_service() {
    const auto &a = native();
    if (!a.acquire || !a.release || !a.try_acquire || !a.sleep || !a.wake || !a.wake_all || !a.cs_enter || !a.cs_leave ||
        !a.cs_try_enter || !a.cs_initialize || !a.cs_delete || !a.pause || !a.yield || !a.wait_one ||
        !set_host_service(sync_service, {nullptr, sizeof(request), &invoke})) return false;
    if (std::getenv("WHP_SYNC_STATS")) {
        std::atexit(report_calls);
        count_fast = true;
        const auto *base = reinterpret_cast<const unsigned char *>(GetModuleHandleW(nullptr));
        const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + reinterpret_cast<const IMAGE_DOS_HEADER *>(base)->e_lfanew);
        exe_low = reinterpret_cast<uintptr_t>(base);
        exe_high = exe_low + nt->OptionalHeader.SizeOfImage;
    }
    all_slow = std::getenv("WHP_SYNC_SLOW") != nullptr;
    return redirect_import("AcquireSRWLockExclusive", reinterpret_cast<void *>(&acquire)) &&
        redirect_import("ReleaseSRWLockExclusive", reinterpret_cast<void *>(&release)) &&
        redirect_import("TryAcquireSRWLockExclusive", reinterpret_cast<void *>(&try_acquire)) &&
        redirect_import("SleepConditionVariableSRW", reinterpret_cast<void *>(&sleep_cv)) &&
        redirect_import("WakeConditionVariable", reinterpret_cast<void *>(&wake)) &&
        redirect_import("WakeAllConditionVariable", reinterpret_cast<void *>(&wake_all)) &&
        redirect_import("InitializeSRWLock", reinterpret_cast<void *>(&initialize_lock)) &&
        redirect_import("EnterCriticalSection", reinterpret_cast<void *>(&enter_section)) &&
        redirect_import("LeaveCriticalSection", reinterpret_cast<void *>(&leave_section)) &&
        redirect_import("TryEnterCriticalSection", reinterpret_cast<void *>(&try_enter_section)) &&
        redirect_import("InitializeCriticalSection", reinterpret_cast<void *>(&initialize_section)) &&
        redirect_import("DeleteCriticalSection", reinterpret_cast<void *>(&delete_section)) &&
        redirect_import("Sleep", reinterpret_cast<void *>(&pause_ms)) &&
        redirect_import("SwitchToThread", reinterpret_cast<void *>(&yield_thread)) &&
        redirect_import("WaitForSingleObject", reinterpret_cast<void *>(&wait_one)) &&
        redirect_import("WaitForSingleObjectEx", reinterpret_cast<void *>(&wait_one_ex)) &&
        redirect_import("GetLastError", reinterpret_cast<void *>(&get_last_error)) &&
        redirect_import("SetLastError", reinterpret_cast<void *>(&set_last_error));
}
}
