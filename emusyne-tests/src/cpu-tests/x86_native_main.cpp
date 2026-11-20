#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdio>
#include <cstdlib>
#include "component/cpu/x86/native/common/recovery_unwind.h"
// Process-test analogue of the WHP host unwind service. Production stops at its
// registered code pool; standalone MIR allocations are executable private pages.
static uint64_t native_test_unwind_return(uint64_t pc, const uint64_t *gprs) noexcept {
    CONTEXT context{};
    if (gprs) {
        uint64_t *const fields[] = {&context.Rax, &context.Rcx, &context.Rdx, &context.Rbx,
            &context.Rsp, &context.Rbp, &context.Rsi, &context.Rdi, &context.R8, &context.R9,
            &context.R10, &context.R11, &context.R12, &context.R13, &context.R14, &context.R15};
        for (unsigned n = 0; n < 16; ++n) *fields[n] = gprs[n];
        context.Rip = pc;
    } else RtlCaptureContext(&context);
    const uint64_t initial_sp = context.Rsp;
    for (unsigned depth = 0; depth < 64 && context.Rip; ++depth) {
        MEMORY_BASIC_INFORMATION code{};
        if (VirtualQuery(reinterpret_cast<void *>(context.Rip), &code, sizeof(code)) &&
            code.Type == MEM_PRIVATE && code.State == MEM_COMMIT &&
            (code.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)))
            return context.Rip;
        if ((context.Rsp & 7) || context.Rsp < initial_sp || context.Rsp - initial_sp > (1u << 20)) return 0;
        const uint64_t old_sp = context.Rsp;
        DWORD64 image_base{};
        if (auto *entry = RtlLookupFunctionEntry(context.Rip, &image_base, nullptr)) {
            void *handler{};
            DWORD64 frame{};
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, context.Rip, entry,
                            &context, &handler, &frame, nullptr);
        } else {
            MEMORY_BASIC_INFORMATION stack{};
            if (!VirtualQuery(reinterpret_cast<void *>(context.Rsp), &stack, sizeof(stack)) ||
                stack.State != MEM_COMMIT || (stack.Protect & (PAGE_NOACCESS | PAGE_GUARD)) ||
                context.Rsp + 8 > reinterpret_cast<uintptr_t>(stack.BaseAddress) + stack.RegionSize) return 0;
            context.Rip = *reinterpret_cast<const uint64_t *>(context.Rsp);
            context.Rsp += 8;
        }
        if (context.Rsp <= old_sp) return 0;
    }
    return 0;
}

static LONG WINAPI report_native_test_crash(EXCEPTION_POINTERS *exception) {
    const auto &r = *exception->ExceptionRecord;
    const auto &c = *exception->ContextRecord;
    std::fprintf(stderr, "native test exception=%08lx pc=%llx module-offset=%llx access=%llu address=%llx "
        "rax=%llx rcx=%llx rdx=%llx rbx=%llx rsp=%llx rbp=%llx rsi=%llx rdi=%llx\n",
        r.ExceptionCode, c.Rip, c.Rip - reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)),
        r.NumberParameters ? r.ExceptionInformation[0] : 0,
        r.NumberParameters > 1 ? r.ExceptionInformation[1] : 0,
        c.Rax, c.Rcx, c.Rdx, c.Rbx, c.Rsp, c.Rbp, c.Rsi, c.Rdi);
    return EXCEPTION_EXECUTE_HANDLER;
}
#elif defined(__linux__) && defined(__x86_64__)
#include <dlfcn.h>
#include <fcntl.h>
#include <signal.h>
#include <ucontext.h>
#include <unistd.h>
#include <cstdio>
#include <cstdlib>
#include "component/cpu/x86/native/common/recovery_unwind.h"
#include "sysv_unwind.h"
// Process-test analogue of the resident unwind service, as the Windows block above: stop at the
// first return address in private executable memory (standalone MIR/para allocations are
// anonymous executable mappings). May run inside the fault signal path: no allocation.
static bool native_test_private_exec(uint64_t pc, void *) noexcept {
    static char maps[1 << 18];
    const int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return false;
    size_t used = 0;
    for (ssize_t got; used < sizeof maps - 1 && (got = read(fd, maps + used, sizeof maps - 1 - used)) > 0;)
        used += static_cast<size_t>(got);
    close(fd);
    maps[used] = 0;
    for (const char *line = maps; *line;) {
        char *after{};
        const uint64_t lo = std::strtoull(line, &after, 16);
        const uint64_t hi = std::strtoull(after + 1, &after, 16);
        const char *perms = after + 1;
        const char *eol = line;
        while (*eol && *eol != '\n') ++eol;
        if (pc >= lo && pc < hi) {
            // "lo-hi perms offset dev inode [path]": anonymous means inode 0 and no named region.
            const char *field = perms;
            for (int n = 0; n < 4 && field < eol; ++n) { while (field < eol && *field != ' ') ++field; while (field < eol && *field == ' ') ++field; }
            const bool anonymous = field < eol && field[0] == '0' && (field + 1 == eol || field[1] == ' ');
            const char *path = field;
            while (path < eol && *path != ' ') ++path;
            while (path < eol && *path == ' ') ++path;
            return perms[2] == 'x' && anonymous && (path == eol || *path != '[');
        }
        line = *eol ? eol + 1 : eol;
    }
    return false;
}

static uint64_t native_test_unwind_return(uint64_t pc, const uint64_t *gprs) noexcept {
    return sysv_unwind::return_pc(pc, gprs, &native_test_private_exec, nullptr);
}

static void report_native_test_crash(int sig, siginfo_t *info, void *opaque) {
    const auto &g = static_cast<ucontext_t *>(opaque)->uc_mcontext.gregs;
    Dl_info where{};
    if (dladdr(reinterpret_cast<void *>(g[REG_RIP]), &where) && where.dli_sname)
        std::fprintf(stderr, "native test crash in %s+%#llx\n", where.dli_sname,
                     (unsigned long long)(g[REG_RIP] - reinterpret_cast<uintptr_t>(where.dli_saddr)));
    std::fprintf(stderr, "native test signal=%d pc=%llx address=%p "
        "rax=%llx rcx=%llx rdx=%llx rbx=%llx rsp=%llx rbp=%llx rsi=%llx rdi=%llx\n",
        sig, (unsigned long long)g[REG_RIP], info->si_addr, (unsigned long long)g[REG_RAX],
        (unsigned long long)g[REG_RCX], (unsigned long long)g[REG_RDX], (unsigned long long)g[REG_RBX],
        (unsigned long long)g[REG_RSP], (unsigned long long)g[REG_RBP], (unsigned long long)g[REG_RSI],
        (unsigned long long)g[REG_RDI]);
    std::_Exit(128 + sig);
}
#endif

#include "helpers/debug.h"

#include "x86_native_tests.h"

int main() {
#ifdef _WIN32
    _putenv_s("PC_CI_PARA_STATS","1"); // correctness contracts assert direct execution
    SetUnhandledExceptionFilter(report_native_test_crash);
    X86::native_recovery::unwind_return_pc = &native_test_unwind_return;
#elif defined(__linux__) && defined(__x86_64__)
    setenv("PC_CI_PARA_STATS", "1", 1); // correctness contracts assert direct execution
    // The last resort, as SetUnhandledExceptionFilter above: the host MMU's own handlers chain to it.
    struct sigaction crash{};
    crash.sa_sigaction = &report_native_test_crash;
    crash.sa_flags = SA_SIGINFO;
    for (int sig : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP}) sigaction(sig, &crash, nullptr);
    X86::native_recovery::unwind_return_pc = &native_test_unwind_return;
#endif
    dbg_init();
    dbg.do_debug = 1;
    return test_x86_native();
}
