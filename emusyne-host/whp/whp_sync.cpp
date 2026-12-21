#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "../resident/host_service_ids.h"
#include <intrin.h>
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

int invoke(void *, void *opaque) noexcept {
    auto &r = *static_cast<request *>(opaque);
    auto &a = native();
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

void WINAPI acquire(PSRWLOCK lock) { request r{operation::acquire, lock}; dispatch(r); }
void WINAPI release(PSRWLOCK lock) { request r{operation::release, lock}; dispatch(r); }

BOOLEAN WINAPI try_acquire(PSRWLOCK lock) {
    request r{operation::try_acquire, lock}; dispatch(r); return r.result != FALSE;
}

BOOL WINAPI sleep_cv(PCONDITION_VARIABLE cv, PSRWLOCK lock, DWORD milliseconds, ULONG flags) {
    request r{operation::sleep, lock, cv, milliseconds, flags}; dispatch(r); return r.result;
}

void WINAPI wake(PCONDITION_VARIABLE cv) { request r{operation::wake, nullptr, cv}; dispatch(r); }
void WINAPI wake_all(PCONDITION_VARIABLE cv) { request r{operation::wake_all, nullptr, cv}; dispatch(r); }
void WINAPI initialize_lock(PSRWLOCK lock) { lock->Ptr = nullptr; }
void WINAPI enter_section(LPCRITICAL_SECTION s) { request r{operation::cs_enter}; r.section = s; dispatch(r); }
void WINAPI leave_section(LPCRITICAL_SECTION s) { request r{operation::cs_leave}; r.section = s; dispatch(r); }
BOOL WINAPI try_enter_section(LPCRITICAL_SECTION s) {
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
bool install_sync_service() {
    const auto &a = native();
    if (!a.acquire || !a.release || !a.try_acquire || !a.sleep || !a.wake || !a.wake_all || !a.cs_enter || !a.cs_leave ||
        !a.cs_try_enter || !a.cs_initialize || !a.cs_delete || !a.pause || !a.yield || !a.wait_one ||
        !set_host_service(sync_service, {nullptr, sizeof(request), &invoke})) return false;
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
