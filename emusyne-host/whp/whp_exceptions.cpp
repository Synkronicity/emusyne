// C++ exceptions inside the VM. A throw (libunwind's SEH path) calls RaiseException, which Windows dispatches
// through the kernel (NtRaiseException, then KiUserExceptionDispatcher): resident code cannot make that call. Here
// RaiseException's import slot leads to the search RtlDispatchException makes, in the VM: each frame's language
// handler, from the raiser's caller outward. C++'s handler unwinds to its catch itself (RtlUnwindEx, then
// RtlRestoreContext, ntdll's own and the kernel's in neither). Outside the VM, Windows' RaiseException as before.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "whp_runtime.h"
#include "whp_imports.h"
#include <cstdlib>
#include <iterator>

#include <cstdio>
#include <cstring>

#ifndef STATUS_UNWIND
#define STATUS_UNWIND static_cast<DWORD>(0xC0000027L) // ntstatus.h's
#endif

namespace {
// The VM runs resident code on a stack of its own, not the thread's (the TEB's limits are not its): a walk goes no
// further than this above where it starts.
constexpr DWORD64 resident_stack_reach = 16ull << 20;
// WHP_EXCEPTION_TRACE=1: each raise in the VM and where its unwind lands.
const bool exception_trace = std::getenv("WHP_EXCEPTION_TRACE") != nullptr;
using raise_fn = void(WINAPI *)(DWORD, DWORD, DWORD, const ULONG_PTR *);
raise_fn native_raise() {
    static const auto fn = reinterpret_cast<raise_fn>(GetProcAddress(GetModuleHandleW(L"kernelbase.dll"), "RaiseException"));
    return fn;
}

// The modules resident code runs in, with their exception directories, noted on the host before the VM runs:
// ntdll's own lookup reads its dynamic function table list, whose nodes are in the process heap.
struct module_range {
    DWORD64 base{}, end{};
    const RUNTIME_FUNCTION *functions{};
    DWORD count{};
};
module_range modules[8]{};
unsigned module_count{};
void note_module(HMODULE module) {
    if (!module || module_count == std::size(modules)) return;
    const auto base = reinterpret_cast<DWORD64>(module);
    const auto *dos = reinterpret_cast<const IMAGE_DOS_HEADER *>(base);
    const auto *nt = reinterpret_cast<const IMAGE_NT_HEADERS64 *>(base + dos->e_lfanew);
    const auto &directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXCEPTION];
    modules[module_count++] = {base, base + nt->OptionalHeader.SizeOfImage,
                               reinterpret_cast<const RUNTIME_FUNCTION *>(base + directory.VirtualAddress),
                               static_cast<DWORD>(directory.Size / sizeof(RUNTIME_FUNCTION))};
}

using lookup_fn = PRUNTIME_FUNCTION(WINAPI *)(DWORD64, PDWORD64, PUNWIND_HISTORY_TABLE);
lookup_fn native_lookup{};
// RtlLookupFunctionEntry's, from the modules' own tables (sorted by start, a binary search).
PRUNTIME_FUNCTION resident_lookup(DWORD64 pc, PDWORD64 image_base) {
    for (unsigned m = 0; m < module_count; ++m) {
        const module_range &r = modules[m];
        if (pc < r.base || pc >= r.end) continue;
        *image_base = r.base;
        const DWORD rva = static_cast<DWORD>(pc - r.base);
        DWORD low = 0, high = r.count;
        while (low < high) {
            const DWORD mid = (low + high) / 2;
            const RUNTIME_FUNCTION &f = r.functions[mid];
            if (rva < f.BeginAddress) high = mid;
            else if (rva >= f.EndAddress) low = mid + 1;
            else return const_cast<PRUNTIME_FUNCTION>(&f);
        }
        return nullptr;
    }
    *image_base = 0;
    return nullptr;
}
PRUNTIME_FUNCTION WINAPI lookup_entry(DWORD64 pc, PDWORD64 image_base, PUNWIND_HISTORY_TABLE history) {
    return whp::resident() ? resident_lookup(pc, image_base) : native_lookup(pc, image_base, history);
}

// RtlRestoreContext's, in the VM: through the runtime's own resume (the registers, the flags and the FXSAVE area).
using restore_fn = VOID(WINAPI *)(PCONTEXT, PEXCEPTION_RECORD);
restore_fn native_restore{};
[[noreturn]] void resident_restore(const CONTEXT &c) {
    whp::fault_context f{};
    const DWORD64 regs[16] = {c.Rax, c.Rcx, c.Rdx, c.Rbx, c.Rsp, c.Rbp, c.Rsi, c.Rdi,
                              c.R8,  c.R9,  c.R10, c.R11, c.R12, c.R13, c.R14, c.R15};
    for (unsigned i = 0; i < 16; ++i) f.gpr[i] = regs[i];
    f.pc = c.Rip;
    f.flags = c.EFlags;
    std::memcpy(f.fxsave.data(), &c.FltSave, sizeof f.fxsave);
    f.resume_ts(false);
    whp::resume_fault_context(&f);
}
VOID WINAPI restore_context(PCONTEXT context, PEXCEPTION_RECORD record) {
    if (!whp::resident()) native_restore(context, record);
    else resident_restore(*context);
}

// RtlUnwindEx's second phase, in the VM: from this function's caller to the target frame, each frame's unwind
// handler called as it is left (the target's told so), then the target resumed at its landing pad with the value.
using unwind_fn = VOID(WINAPI *)(PVOID, PVOID, PEXCEPTION_RECORD, PVOID, PCONTEXT, PUNWIND_HISTORY_TABLE);
unwind_fn native_unwind{};
[[gnu::noinline]] void resident_unwind(PVOID target_frame, PVOID target_ip, PEXCEPTION_RECORD record, PVOID value,
                                       PCONTEXT context, PUNWIND_HISTORY_TABLE history) {
    EXCEPTION_RECORD local{};
    if (!record) {
        local.ExceptionCode = STATUS_UNWIND;
        local.ExceptionAddress = __builtin_return_address(0);
        record = &local;
    }
    record->ExceptionFlags |= EXCEPTION_UNWINDING;
    if (!target_frame) record->ExceptionFlags |= EXCEPTION_EXIT_UNWIND;
    RtlCaptureContext(context);
    const DWORD64 low = context->Rsp, high = low + resident_stack_reach;
    CONTEXT unwind = *context;
    for (unsigned depth = 0; depth < 4096; ++depth) {
        DWORD64 image_base = 0, establisher = 0;
        PRUNTIME_FUNCTION entry = resident_lookup(unwind.Rip, &image_base);
        if (!entry) {
            unwind.Rip = *reinterpret_cast<const DWORD64 *>(unwind.Rsp);
            unwind.Rsp += 8;
            *context = unwind;
            continue;
        }
        PVOID handler_data = nullptr;
        const PEXCEPTION_ROUTINE handler =
            RtlVirtualUnwind(UNW_FLAG_UHANDLER, image_base, unwind.Rip, entry, &unwind, &handler_data, &establisher, nullptr);
        if (establisher < low || establisher >= high || (establisher & 7)) std::abort();
        if (handler) {
            if (establisher == reinterpret_cast<DWORD64>(target_frame)) record->ExceptionFlags |= EXCEPTION_TARGET_UNWIND;
            DISPATCHER_CONTEXT dc{};
            dc.ControlPc = context->Rip;
            dc.ImageBase = image_base;
            dc.FunctionEntry = entry;
            dc.EstablisherFrame = establisher;
            dc.TargetIp = reinterpret_cast<DWORD64>(target_ip);
            dc.ContextRecord = context;
            dc.LanguageHandler = handler;
            dc.HandlerData = handler_data;
            dc.HistoryTable = history;
            context->Rax = reinterpret_cast<DWORD64>(value);
            const EXCEPTION_DISPOSITION disposition = handler(record, reinterpret_cast<PVOID>(establisher), context, &dc);
            record->ExceptionFlags &= ~(EXCEPTION_TARGET_UNWIND | EXCEPTION_COLLIDED_UNWIND);
            // Only Windows' own handler frames collide; resident code has none.
            if (disposition != ExceptionContinueSearch) std::abort();
        }
        if (establisher == reinterpret_cast<DWORD64>(target_frame)) break;
        *context = unwind;
    }
    context->Rip = reinterpret_cast<DWORD64>(target_ip);
    context->Rax = reinterpret_cast<DWORD64>(value);
    if (exception_trace)
        std::fprintf(stderr, "[whp-eh] unwound to frame %llx at %llx (rsp %llx, rbx %llx, rsi %llx, rdi %llx, r12 %llx)\n",
                     static_cast<unsigned long long>(reinterpret_cast<DWORD64>(target_frame)),
                     static_cast<unsigned long long>(context->Rip), static_cast<unsigned long long>(context->Rsp),
                     static_cast<unsigned long long>(context->Rbx), static_cast<unsigned long long>(context->Rsi),
                     static_cast<unsigned long long>(context->Rdi), static_cast<unsigned long long>(context->R12));
    resident_restore(*context);
}
VOID WINAPI unwind_ex(PVOID target_frame, PVOID target_ip, PEXCEPTION_RECORD record, PVOID value, PCONTEXT context,
                      PUNWIND_HISTORY_TABLE history) {
    if (!whp::resident()) native_unwind(target_frame, target_ip, record, value, context, history);
    else resident_unwind(target_frame, target_ip, record, value, context, history);
}

// The search, from the raiser's context. No objects with destructors here and no noexcept: an unwind passes through
// this frame on its way to the catch, and must find nothing to run in it.
[[gnu::noinline]] void dispatch(EXCEPTION_RECORD *record, CONTEXT *context) {
    const DWORD64 low = context->Rsp, high = low + resident_stack_reach;
    CONTEXT unwind = *context;
    for (unsigned depth = 0; depth < 4096; ++depth) {
        const DWORD64 pc = unwind.Rip;
        DWORD64 image_base = 0;
        PRUNTIME_FUNCTION entry = resident_lookup(pc, &image_base);
        if (!entry) {
            // A leaf: its return address is at the stack pointer.
            unwind.Rip = *reinterpret_cast<const DWORD64 *>(unwind.Rsp);
            unwind.Rsp += 8;
        } else {
            PVOID handler_data = nullptr;
            DWORD64 establisher = 0;
            const PEXCEPTION_ROUTINE handler =
                RtlVirtualUnwind(UNW_FLAG_EHANDLER, image_base, pc, entry, &unwind, &handler_data, &establisher, nullptr);
            if (handler) {
                DISPATCHER_CONTEXT dc{};
                dc.ControlPc = pc;
                dc.ImageBase = image_base;
                dc.FunctionEntry = entry;
                dc.EstablisherFrame = establisher;
                dc.ContextRecord = &unwind;
                dc.LanguageHandler = handler;
                dc.HandlerData = handler_data;
                const EXCEPTION_DISPOSITION disposition = handler(record, reinterpret_cast<PVOID>(establisher), context, &dc);
                if (disposition == ExceptionContinueExecution && !(record->ExceptionFlags & EXCEPTION_NONCONTINUABLE))
                    resident_restore(*context);
            }
        }
        if (!unwind.Rip || unwind.Rsp < low || unwind.Rsp >= high) return;
    }
}
} // namespace

// RaiseException's replacement: Windows' outside the VM; inside, the record and the raiser's context built as
// RtlRaiseException builds them (this function's own context, unwound one frame), then the search. A search that
// finds no handler returns, as an unhandled C++ throw's does (std::terminate follows).
extern "C" void WINAPI whp_raise_exception(DWORD code, DWORD flags, DWORD count, const ULONG_PTR *arguments) {
    if (!whp::resident()) {
        native_raise()(code, flags, count, arguments);
        return;
    }
    EXCEPTION_RECORD record{};
    record.ExceptionCode = code;
    record.ExceptionFlags = flags & EXCEPTION_NONCONTINUABLE;
    record.ExceptionAddress = __builtin_return_address(0);
    record.NumberParameters = arguments ? (count < EXCEPTION_MAXIMUM_PARAMETERS ? count : EXCEPTION_MAXIMUM_PARAMETERS) : 0;
    for (DWORD i = 0; i < record.NumberParameters; ++i) record.ExceptionInformation[i] = arguments[i];
    CONTEXT context{};
    RtlCaptureContext(&context);
    DWORD64 image_base = 0;
    if (PRUNTIME_FUNCTION self = resident_lookup(context.Rip, &image_base)) {
        PVOID data = nullptr;
        DWORD64 frame = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, self, &context, &data, &frame, nullptr);
    }
    if (exception_trace)
        std::fprintf(stderr, "[whp-eh] raise %lx from %llx (rsp %llx)\n", static_cast<unsigned long>(code),
                     static_cast<unsigned long long>(context.Rip), static_cast<unsigned long long>(context.Rsp));
    dispatch(&record, &context);
}

namespace whp {
bool install_exception_dispatch() {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    native_lookup = reinterpret_cast<lookup_fn>(GetProcAddress(ntdll, "RtlLookupFunctionEntry"));
    native_restore = reinterpret_cast<restore_fn>(GetProcAddress(ntdll, "RtlRestoreContext"));
    native_unwind = reinterpret_cast<unwind_fn>(GetProcAddress(ntdll, "RtlUnwindEx"));
    if (!native_raise() || !native_lookup || !native_restore || !native_unwind) return false;
    module_count = 0;
    for (const wchar_t *name : {L"ntdll.dll", L"kernelbase.dll", L"kernel32.dll", L"ucrtbase.dll"}) note_module(GetModuleHandleW(name));
    note_module(GetModuleHandleW(nullptr));
    return redirect_import("RaiseException", reinterpret_cast<void *>(&whp_raise_exception)) &&
           redirect_import("RtlLookupFunctionEntry", reinterpret_cast<void *>(&lookup_entry)) &&
           redirect_import("RtlUnwindEx", reinterpret_cast<void *>(&unwind_ex)) &&
           redirect_import("RtlRestoreContext", reinterpret_cast<void *>(&restore_context));
}
} // namespace whp
