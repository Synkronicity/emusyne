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
enum class operation : unsigned { acquire, release, try_acquire, sleep, wake, wake_all };
struct request {
    operation op;
    PSRWLOCK lock{};
    PCONDITION_VARIABLE cv{};
    DWORD milliseconds{};
    ULONG flags{};
    BOOL result{};
    DWORD error{};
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
// Windows x64 TEB LastErrorValue.
DWORD WINAPI get_last_error() { return __readgsdword(0x68); }
void WINAPI set_last_error(DWORD error) { __writegsdword(0x68, error); }
}

namespace whp {
bool install_sync_service() {
    const auto &a = native();
    if (!a.acquire || !a.release || !a.try_acquire || !a.sleep || !a.wake || !a.wake_all ||
        !set_host_service(sync_service, {nullptr, sizeof(request), &invoke})) return false;
    return redirect_import("AcquireSRWLockExclusive", reinterpret_cast<void *>(&acquire)) &&
        redirect_import("ReleaseSRWLockExclusive", reinterpret_cast<void *>(&release)) &&
        redirect_import("TryAcquireSRWLockExclusive", reinterpret_cast<void *>(&try_acquire)) &&
        redirect_import("SleepConditionVariableSRW", reinterpret_cast<void *>(&sleep_cv)) &&
        redirect_import("WakeConditionVariable", reinterpret_cast<void *>(&wake)) &&
        redirect_import("WakeAllConditionVariable", reinterpret_cast<void *>(&wake_all)) &&
        redirect_import("InitializeSRWLock", reinterpret_cast<void *>(&initialize_lock)) &&
        redirect_import("GetLastError", reinterpret_cast<void *>(&get_last_error)) &&
        redirect_import("SetLastError", reinterpret_cast<void *>(&set_last_error));
}
}
