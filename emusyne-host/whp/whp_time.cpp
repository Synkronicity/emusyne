#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "../resident/host_service_ids.h"
#include <cstdlib>
#include <chrono>
#include "whp_runtime.h"
#include "whp_imports.h"
namespace {
constexpr unsigned time_service = host_memory::service_id::time;
using counter_fn = BOOL(WINAPI *)(LARGE_INTEGER *);
using info_fn = void(WINAPI *)(SYSTEM_INFO *);
counter_fn native_counter() {
    static const auto fn = reinterpret_cast<counter_fn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "QueryPerformanceCounter"));
    return fn;
}

counter_fn native_frequency() {
    static const auto fn = reinterpret_cast<counter_fn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "QueryPerformanceFrequency"));
    return fn;
}

info_fn native_info() {
    static const auto fn = reinterpret_cast<info_fn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetSystemInfo"));
    return fn;
}

using filetime_fn = void(WINAPI *)(LPFILETIME);
filetime_fn native_system_time() {
    static const auto fn = reinterpret_cast<filetime_fn>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "GetSystemTimePreciseAsFileTime"));
    return fn;
}

LARGE_INTEGER frequency{};
SYSTEM_INFO system_info{};
struct request { LARGE_INTEGER value{}; BOOL result{}; bool system_time{}; };
int invoke(void *, void *opaque) noexcept {
    auto &r = *static_cast<request *>(opaque);
    if (r.system_time) {
        FILETIME time;
        native_system_time()(&time);
        r.value.LowPart = time.dwLowDateTime;
        r.value.HighPart = time.dwHighDateTime;
        r.result = TRUE;
    } else r.result = native_counter()(&r.value);
    return 0;
}

BOOL WINAPI counter(LARGE_INTEGER *value) {
    if (!whp::resident()) return native_counter()(value);
    whp::note_service_caller(2);
    request r;
    if (whp::call_host_service(time_service, &r)) return FALSE;
    *value = r.value;
    return r.result;
}

void WINAPI system_time(LPFILETIME time) {
    if (!whp::resident()) { native_system_time()(time); return; }
    whp::note_service_caller(2);
    request r;
    r.system_time = true;
    if (whp::call_host_service(time_service, &r)) std::abort();
    time->dwLowDateTime = r.value.LowPart;
    time->dwHighDateTime = r.value.HighPart;
}

BOOL WINAPI get_frequency(LARGE_INTEGER *value) {
    if (!whp::resident()) return native_frequency()(value);
    *value = frequency;
    return TRUE;
}

void WINAPI get_info(SYSTEM_INFO *value) {
    if (!whp::resident()) { native_info()(value); return; }
    *value = system_info;
}
}

namespace whp {
bool install_time_service() {
    if (!native_counter() || !native_frequency() || !native_info() ||
        !native_frequency()(&frequency) || !native_system_time()) return false;
    native_info()(&system_info);
    return set_host_service(time_service, {nullptr, sizeof(request), &invoke}) &&
        redirect_import("GetSystemTimePreciseAsFileTime", reinterpret_cast<void *>(&system_time)) &&
        redirect_import("GetSystemTimeAsFileTime", reinterpret_cast<void *>(&system_time));
}
}

extern "C" {
decltype(&QueryPerformanceCounter) __imp_QueryPerformanceCounter = &counter;
decltype(&QueryPerformanceFrequency) __imp_QueryPerformanceFrequency = &get_frequency;
decltype(&GetSystemInfo) __imp_GetSystemInfo = &get_info;
}

// libc++ caches GetSystemTimePreciseAsFileTime before main, bypassing the import slot.
std::chrono::system_clock::time_point real_system_clock_now() noexcept
    asm("__real__ZNSt3__16chrono12system_clock3nowEv");
std::chrono::system_clock::time_point resident_system_clock_now() noexcept
    asm("__wrap__ZNSt3__16chrono12system_clock3nowEv");
std::chrono::system_clock::time_point resident_system_clock_now() noexcept {
    if (!whp::resident()) return real_system_clock_now();
    FILETIME time;
    system_time(&time);
    const uint64_t ticks = (uint64_t{time.dwHighDateTime} << 32) | time.dwLowDateTime;
    const auto unix_ticks = static_cast<int64_t>(ticks - UINT64_C(116444736000000000));
    using tick_duration = std::chrono::duration<int64_t, std::ratio<1, 10000000>>;
    return std::chrono::system_clock::time_point(
        std::chrono::duration_cast<std::chrono::system_clock::duration>(tick_duration(unix_ticks)));
}

// std::this_thread::sleep_for (libc++'s, one function in its library).
void resident_sleep_for(const std::chrono::nanoseconds &) asm("__wrap__ZNSt3__111this_thread9sleep_forERKNS_6chrono8durationIxNS_5ratioILx1ELx1000000000EEEEE");
void resident_sleep_for(const std::chrono::nanoseconds &duration) {
    uint64_t ns = duration.count() > 0 ? static_cast<uint64_t>(duration.count()) : 0;
    if (!ns) return;
    whp::run_on_host(+[](void *of) {
        whp::host_sleep(*static_cast<uint64_t *>(of));
        return 0;
    }, &ns);
}
