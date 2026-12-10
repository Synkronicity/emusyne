#pragma once

#if defined(_WIN32)
// SoftFloat defines FLOAT128; Windows uses that name as a type.
#pragma push_macro("FLOAT128")
#pragma push_macro("interface")
#undef FLOAT128
#include <windows.h>
#pragma pop_macro("interface")
#pragma pop_macro("FLOAT128")
#include <cstdio>
#include <cstring>
#include "console_log.h"
#include <cstdint>

namespace emusyne_crash {

inline void classify(FILE *f, uint64_t addr) {
    if (addr == 0) { fprintf(f, "NULL"); return; }
    MEMORY_BASIC_INFORMATION mbi;
    if (VirtualQuery((LPCVOID)addr, &mbi, sizeof mbi) == 0) { fprintf(f, "unqueryable"); return; }
    const char *state = (mbi.State == MEM_COMMIT) ? "COMMIT" : (mbi.State == MEM_RESERVE) ? "RESERVE" : "FREE";
    bool exec = (mbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
    char modpath[MAX_PATH] = {0};
    if (mbi.Type == MEM_IMAGE && GetModuleFileNameA((HMODULE)mbi.AllocationBase, modpath, MAX_PATH)) {
        const char *base = strrchr(modpath, '\\'); base = base ? base + 1 : modpath;
        fprintf(f, "%s+0x%llx (module)", base, (unsigned long long)(addr - (uint64_t)mbi.AllocationBase));
    } else {
        fprintf(f, "%s %s%s%s [base=%p]", state,
                (mbi.Type == MEM_PRIVATE ? "PRIVATE" : mbi.Type == MEM_MAPPED ? "MAPPED" : "IMAGE"),
                exec ? " EXEC" : "", (mbi.Type == MEM_PRIVATE && exec) ? " <-- JIT code" : "",
                mbi.AllocationBase);
    }
}

inline void write_crash(FILE *f, EXCEPTION_POINTERS *ep) {
    EXCEPTION_RECORD *er = ep->ExceptionRecord;
    CONTEXT *c = ep->ContextRecord;

    fprintf(f, "=== EMUSYNE CRASH ===\n");
    fprintf(f, "exception code : 0x%08lx\n", er->ExceptionCode);
    fprintf(f, "faulting RIP   : 0x%016llx  (", (unsigned long long)(uintptr_t)er->ExceptionAddress);
    classify(f, (uint64_t)(uintptr_t)er->ExceptionAddress); fprintf(f, ")\n");
    if (er->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && er->NumberParameters >= 2) {
        const char *op = er->ExceptionInformation[0] == 0 ? "READ" :
                         er->ExceptionInformation[0] == 1 ? "WRITE" :
                         er->ExceptionInformation[0] == 8                                                        ? "EXECUTE" : "?";
        uint64_t bad = (uint64_t)er->ExceptionInformation[1];
        fprintf(f, "access         : %s of 0x%016llx  (", op, (unsigned long long)bad);
        classify(f, bad); fprintf(f, ")\n");
    }

    {
        MEMORY_BASIC_INFORMATION mbi;
        uint64_t rip = (uint64_t)(uintptr_t)er->ExceptionAddress;
        bool readable = VirtualQuery((LPCVOID)rip, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT &&
                        (mbi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_WRITECOPY | PAGE_WRITECOPY));
        fprintf(f, "insn bytes @RIP: ");
        if (readable) { const u8 *p = reinterpret_cast<const u8 *>(rip);
            for (i32 i = 0; i < 32; i++) fprintf(f, "%02x ", p[i]); }
        else fprintf(f, "(RIP not readable -- likely jumped to a bad address / EXECUTE fault)");
        fprintf(f, "\n");
    }

    fprintf(f, "RSP            : 0x%016llx  (RSP & 15 = %llu%s)\n", (unsigned long long)c->Rsp,
            (unsigned long long)(c->Rsp & 15), (c->Rsp & 15) ? "  <-- NOT 16-aligned" : "  (16-aligned)");
    fprintf(f, "RBP=%016llx RAX=%016llx RBX=%016llx RCX=%016llx\n",
            (unsigned long long)c->Rbp, (unsigned long long)c->Rax, (unsigned long long)c->Rbx, (unsigned long long)c->Rcx);
    fprintf(f, "RDX=%016llx RSI=%016llx RDI=%016llx R8 =%016llx\n",
            (unsigned long long)c->Rdx, (unsigned long long)c->Rsi, (unsigned long long)c->Rdi, (unsigned long long)c->R8);
    fprintf(f, "R9 =%016llx R10=%016llx R11=%016llx R12=%016llx\n",
            (unsigned long long)c->R9, (unsigned long long)c->R10, (unsigned long long)c->R11, (unsigned long long)c->R12);
    fprintf(f, "R13=%016llx R14=%016llx R15=%016llx\n",
            (unsigned long long)c->R13, (unsigned long long)c->R14, (unsigned long long)c->R15);
    fprintf(f, "(SH4 JIT globals: gcpu=RBX gret=R12 gnext=R13)\n");

    HMODULE exe = GetModuleHandleA(NULL);
    fprintf(f, "exe base       : %p\n", static_cast<void *>(exe));

    fprintf(f, "--- stack scan (possible return addresses, RSP upward) ---\n");
    uint64_t sp = c->Rsp;
    i32 shown = 0;
    for (uint64_t a = sp; a < sp + 4096 && shown < 48; a += 8) {
        MEMORY_BASIC_INFORMATION smbi;
        if (!VirtualQuery((LPCVOID)a, &smbi, sizeof smbi) || smbi.State != MEM_COMMIT) break;
        uint64_t v = *reinterpret_cast<const uint64_t *>(a);
        if (v < 0x10000) continue;
        MEMORY_BASIC_INFORMATION vmbi;
        if (VirtualQuery((LPCVOID)v, &vmbi, sizeof vmbi) == 0 || vmbi.State != MEM_COMMIT) continue;
        bool exec = (vmbi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)) != 0;
        if (!exec) continue;
        fprintf(f, "  [rsp+0x%04llx] 0x%016llx  ", (unsigned long long)(a - sp), (unsigned long long)v);
        classify(f, v); fprintf(f, "\n");
        shown++;
    }
    fprintf(f, "=== END ===\n");
}

// A crash's report goes into the log as well as emusyne_crash.txt, and the log reaches its file before the process ends.
inline LONG WINAPI handler(EXCEPTION_POINTERS *ep) {
    if (FILE *f = fopen("emusyne_crash.txt", "w")) {
        write_crash(f, ep);
        fclose(f);
    }
    write_crash(stderr, ep);
    console_log::flush_before_end();
    return EXCEPTION_EXECUTE_HANDLER; // let the process terminate
}

} // namespace emusyne_crash

inline void emusyne_install_win_crash_handler() { SetUnhandledExceptionFilter(emusyne_crash::handler); }

#else
inline void emusyne_install_win_crash_handler() {}
#endif
