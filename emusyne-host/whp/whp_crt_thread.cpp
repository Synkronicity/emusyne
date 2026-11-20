#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "whp_runtime.h"
#include "helpers/console_diagnostics.h"
#include <cstdio>
namespace whp {
bool attach_crt_thread() {
    HMODULE crt = GetModuleHandleW(L"ucrtbase.dll");
    auto get_errno = reinterpret_cast<int *(*)()>(GetProcAddress(crt, "_errno"));
    auto allocation_size = reinterpret_cast<size_t (*)(void *)>(GetProcAddress(crt, "_msize"));
    if (!get_errno || !allocation_size) return false;
    int *error = get_errno();
    const DWORD saved_error = GetLastError();
    void *ptd{};
    DWORD ptd_index{};
    // The installed Windows UCRT _errno returns PTD+0x20.
    for (DWORD index = 1; index < 4080; ++index) {
        void *candidate = FlsGetValue(index);
        if (reinterpret_cast<uintptr_t>(candidate) + 0x20 == reinterpret_cast<uintptr_t>(error)) {
            ptd = candidate;
            ptd_index = index;
            break;
        }
    }
    SetLastError(saved_error);
    if (!ptd) return false;
    const size_t bytes = allocation_size(ptd);
    if (bytes < 0x24 || bytes > 65536 || !add_object(ptd, bytes)) return false;
    // x64 TEB.FlsData is the header used by RtlFlsGetValue.
    auto *root = *reinterpret_cast<uintptr_t **>(
        reinterpret_cast<uintptr_t>(NtCurrentTeb()) + 0x17c8);
    if (!root || !add_object(root, 0x50)) return false;
    for (unsigned bucket = 0; bucket < 8; ++bucket) {
        auto *slots = reinterpret_cast<uintptr_t *>(root[2 + bucket]);
        if (!slots) continue;
        const size_t slot_bytes = ((size_t{16} << bucket) + 1) * sizeof(uintptr_t);
        if (!add_object(slots, slot_bytes)) return false;
    }
    unsigned bit = 0;
    for (DWORD value = ptd_index + 16; value >>= 1;) ++bit;
    auto *slots = reinterpret_cast<uintptr_t *>(root[2 + bit - 4]);
    const size_t cell = ((ptd_index + 16) ^ (1u << bit)) + 1;
    if (!slots || slots[cell] != reinterpret_cast<uintptr_t>(ptd)) return false;
    if (console_diagnostics)
        std::fprintf(stderr, "[whp] registered owner CRT state: slot=%lu bytes=%zu\n",
                     static_cast<unsigned long>(ptd_index), bytes);
    return true;
}
}
