// The UCRT owns its callback arrays and locks.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "../resident/host_service_ids.h"
#include <corecrt_startup.h>
#include <cstring>
#include "whp_runtime.h"
#include "whp_imports.h"
namespace {
constexpr unsigned lifetime_service = host_memory::service_id::crt_lifetime;
using register_fn = decltype(&_crt_atexit);
register_fn native_register() {
    static const auto fn = reinterpret_cast<register_fn>(GetProcAddress(
        GetModuleHandleW(L"ucrtbase.dll"), "_crt_atexit"));
    return fn;
}

struct request { _PVFV callback; int result; };
int invoke(void *, void *opaque) noexcept {
    auto &r = *static_cast<request *>(opaque);
    r.result = native_register()(r.callback);
    return 0;
}

int __cdecl register_callback(_PVFV callback) {
    if (!whp::resident()) return native_register()(callback);
    request r{callback, -1};
    return whp::call_host_service(lifetime_service, &r) ? -1 : r.result;
}
}

namespace whp {
bool install_lifetime_service() {
    if (!native_register() || !set_host_service(lifetime_service,
        {nullptr, sizeof(request), &invoke})) return false;
    // MinGW's crt2 defines atexit as an alias through this import. Defining
    // __imp__crt_atexit in the executable crashes LLD's alias resolution.
    return redirect_import("_crt_atexit", reinterpret_cast<void *>(&register_callback));
}
}
