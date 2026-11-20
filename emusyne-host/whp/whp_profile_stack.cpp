#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <algorithm>
#include "whp_profile_stack.h"
namespace whp {
profile_stack capture_profile_stack(const std::array<uint64_t, 17> &regs, unsigned limit) {
    profile_stack result;
    CONTEXT context{}; context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    uint64_t *const fields[]{&context.Rax, &context.Rcx, &context.Rdx, &context.Rbx,
        &context.Rsp, &context.Rbp, &context.Rsi, &context.Rdi, &context.R8, &context.R9,
        &context.R10, &context.R11, &context.R12, &context.R13, &context.R14, &context.R15, &context.Rip};
    for (unsigned n = 0; n < regs.size(); ++n) *fields[n] = regs[n];
    const auto stack_begin = context.Rsp;
    limit = std::min(limit, static_cast<unsigned>(result.pcs.size()));
    while (context.Rip && result.count < limit) {
        result.pcs[result.count++] = context.Rip;
        if ((context.Rsp & 7) || context.Rsp < stack_begin || context.Rsp - stack_begin > (1u << 20)) {
            result.stop = "invalid-stack"; return result;
        }
        MEMORY_BASIC_INFORMATION stack{};
        if (!VirtualQuery(reinterpret_cast<void *>(context.Rsp), &stack, sizeof(stack)) ||
           stack.State != MEM_COMMIT || (stack.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
           reinterpret_cast<uintptr_t>(stack.BaseAddress) + stack.RegionSize - context.Rsp < 8) {
            result.stop = "unreadable-stack"; return result;
        }
        void *module{};
        if (!RtlPcToFileHeader(reinterpret_cast<void *>(context.Rip), &module)) {
            result.stop = "generated-or-unknown-code"; return result;
        }
        DWORD64 image_base{};
        auto *entry = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr);
        if (!entry) { result.stop = "no-unwind-metadata"; return result; }
        const auto previous_sp = context.Rsp;
        void *handler_data{}; DWORD64 frame{};
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, entry,
                        &context, &handler_data, &frame, nullptr);
        if (context.Rsp <= previous_sp) { result.stop = "nonadvancing-stack"; return result; }
    }
    result.stop = context.Rip ? "depth-limit" : "root";
    return result;
}
}
