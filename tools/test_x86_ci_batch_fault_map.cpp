#include "../emusyne-lib/src/component/cpu/x86/ci/fault_map.h"
#include "../emusyne-lib/src/component/cpu/x86/host_fault_access.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#if defined(__APPLE__) && defined(__aarch64__)
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace X86 { using u32 = std::uint32_t; }
#include "../emusyne-lib/src/component/cpu/x86/ci/fault_map.inc"

#if defined(__APPLE__) && defined(__aarch64__)
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#endif

static void expect(bool good, const char *message);
template<class T>
__attribute__((noinline)) static T batch_pair(void *cpu, const void *cell, T *target,
                                              std::uint32_t elapsed,
                                              std::uint32_t completed);

#if defined(__APPLE__) && defined(__aarch64__)
struct signal_fixture {
    X86::host_fault::rep_batch_snapshot snapshot{};
    std::uint32_t cx{}, si{}, di{};
    std::uint8_t *page{};
    std::size_t page_size{};
    std::uint32_t published_cx{}, published_si{}, published_di{};
    bool published_pending{};
    volatile sig_atomic_t faults{};
    volatile sig_atomic_t nonlocal{};
    sigjmp_buf landing{};
};
static signal_fixture signal_state;

static void batch_fault_handler(int signal, siginfo_t *, void *opaque) {
    if (signal != SIGSEGV && signal != SIGBUS) _exit(101);
    auto *const context = static_cast<ucontext_t *>(opaque);
    const auto &machine = context->uc_mcontext->__ss;
    std::uint64_t gprs[32]{};
    for (unsigned n = 0; n < 29; ++n) gprs[n] = machine.__x[n];
    gprs[29] = __darwin_arm_thread_state64_get_fp(machine);
    gprs[30] = __darwin_arm_thread_state64_get_lr(machine);
    gprs[31] = __darwin_arm_thread_state64_get_sp(machine);
    const auto pc = __darwin_arm_thread_state64_get_pc(machine);
    X86::ci_fault::identity found{};
    X86::host_fault::access access{};
    if (!X86::ci_fault::lookup(pc, gprs, found) ||
        !X86::host_fault::decode_ci_scalar(
            *reinterpret_cast<const std::uint32_t *>(pc), gprs, access) ||
        !access.store || access.size != 1 ||
        access.bytes[0] != static_cast<std::uint8_t>(signal_state.page[0] + 1) ||
        found.cpu != reinterpret_cast<std::uintptr_t>(&signal_state) ||
        found.cell != reinterpret_cast<std::uintptr_t>(&signal_state) ||
        !found.batch || found.cycles != 19 ||
        found.batch_iterations != (signal_state.nonlocal ? 3u : 2u) ||
        !signal_state.snapshot.publish(signal_state.cx, signal_state.si,
                                       signal_state.di, found.batch_iterations,
                                       access.size, true)) _exit(102);
    signal_state.published_cx = signal_state.cx;
    signal_state.published_si = signal_state.si;
    signal_state.published_di = signal_state.di;
    signal_state.published_pending = signal_state.snapshot.pending;
    signal_state.faults = signal_state.faults + 1;
    if (signal_state.nonlocal) siglongjmp(signal_state.landing, 1);
    // The production repair path restores the batch entry image before the
    // interrupted host store resumes; the C batch tail owns the whole advance.
    signal_state.snapshot.resume(signal_state.cx, signal_state.si, signal_state.di);
    if (mprotect(signal_state.page, signal_state.page_size,
                 PROT_READ | PROT_WRITE) != 0) _exit(103);
}

static void test_signal_batch_resume_and_abandon() {
    const long page_size = sysconf(_SC_PAGESIZE);
    expect(page_size > 0, "system page size available");
    if (page_size <= 0) return;
    auto *const page = static_cast<std::uint8_t *>(mmap(
        nullptr, static_cast<std::size_t>(page_size), PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANON, -1, 0));
    expect(page != MAP_FAILED, "test page allocated");
    if (page == MAP_FAILED) return;
    page[0] = 0x6a;
    signal_state.page = page;
    signal_state.page_size = static_cast<std::size_t>(page_size);
    signal_state.cx = 10;
    signal_state.si = 0x1000;
    signal_state.di = 0x2000;
    signal_state.faults = 0;
    signal_state.nonlocal = 0;
    struct sigaction action{}, old_segv{}, old_bus{};
    action.sa_sigaction = batch_fault_handler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    expect(sigaction(SIGSEGV, &action, &old_segv) == 0 &&
           sigaction(SIGBUS, &action, &old_bus) == 0,
           "signal handlers installed");
    expect(mprotect(page, signal_state.page_size, PROT_READ) == 0,
           "read-only batch target armed");
    (void)batch_pair<std::uint8_t>(&signal_state, &signal_state, page, 19, 2);
    expect(signal_state.faults == 1 && signal_state.published_pending &&
           signal_state.published_cx == 8 && signal_state.published_si == 0x1002 &&
           signal_state.published_di == 0x2002,
           "repaired fault first publishes completed prefix");
    expect(!signal_state.snapshot.pending && signal_state.cx == 10 &&
           signal_state.si == 0x1000 && signal_state.di == 0x2000 && page[0] == 0x6b,
           "repair restores entry image before host store executes exactly once");

    signal_state.nonlocal = 1;
    expect(mprotect(page, signal_state.page_size, PROT_READ) == 0,
           "nonlocal batch target armed");
    if (sigsetjmp(signal_state.landing, 1) == 0) {
        (void)batch_pair<std::uint8_t>(&signal_state, &signal_state, page, 19, 3);
        expect(false, "nonlocal batch fault must leave before the original store");
    } else {
        signal_state.snapshot.abandon();
        expect(signal_state.faults == 2 && !signal_state.snapshot.pending &&
               signal_state.cx == 7 && signal_state.si == 0x1003 &&
               signal_state.di == 0x2003 && page[0] == 0x6b,
               "nonlocal exit retains completed prefix and does not execute faulting store");
    }
    (void)mprotect(page, signal_state.page_size, PROT_READ | PROT_WRITE);
    (void)munmap(page, signal_state.page_size);
    (void)sigaction(SIGSEGV, &old_segv, nullptr);
    (void)sigaction(SIGBUS, &old_bus, nullptr);
}
#endif

static int failures;
static void expect(bool good, const char *message) {
    if (!good) {
        std::fprintf(stderr, "FAIL ci-batch-fault-map: %s\n", message);
        ++failures;
    }
}

template<class T>
__attribute__((noinline)) static T batch_pair(void *cpu, const void *cell, T *target,
                                               std::uint32_t elapsed,
                                               std::uint32_t completed) {
    const T value = X86::ci_fault::load<T, true, 0, true>(
        cpu, cell, target, elapsed, completed);
    const T next = static_cast<T>(value + 1);
    X86::ci_fault::store<T, true, 0, true>(
        cpu, cell, target, next, elapsed, completed);
    return next;
}

__attribute__((noinline)) static void legacy_sites(void *cpu, const void *cell,
                                                    std::uint8_t *target,
                                                    std::uint32_t elapsed) {
    const auto value = X86::ci_fault::load<std::uint8_t, true>(
        cpu, cell, target, elapsed);
    X86::ci_fault::store<std::uint8_t>(cpu, cell, target, value);
    (void)X86::ci_fault::load<std::uint8_t, false, 7>(cpu, cell, target);
}

__attribute__((noinline)) static void zero_batch_sites(void *cpu, const void *cell,
                                                        std::uint8_t *target) {
    const auto value = X86::ci_fault::load<std::uint8_t, true, 0, true>(
        cpu, cell, target, 0, 0);
    X86::ci_fault::store<std::uint8_t, true, 0, true>(
        cpu, cell, target, value, 0, 0);
}

#if defined(__APPLE__) && defined(__aarch64__)
// Force the legal XZR encoding; Clang is also allowed to put both constant-zero
// operands in one ordinary register, which zero_batch_sites tests separately.
__attribute__((noinline)) static void zr_batch_sites(void *cpu, const void *cell,
                                                      std::uint8_t *target) {
    std::uint32_t value;
#define ZR_BATCH_RECORD \
    ".pushsection __DATA,__ci_batch,regular,no_dead_strip\n\t" \
    ".p2align 3\n\t.quad Lci_access_%=\n\t" \
    "mov xzr, %x[cpu]\n\tmov xzr, %x[cell]\n\t" \
    "mov xzr, xzr\n\tmov xzr, xzr\n\t.popsection\n\t"
    asm volatile("Lci_access_%=:\n\tldrb %w[value], [%x[address]]\n\t"
                 ZR_BATCH_RECORD
                 : [value] "=r"(value)
                 : [cpu] "r"(cpu), [cell] "r"(cell), [address] "r"(target)
                 : "memory");
    asm volatile("Lci_access_%=:\n\tstrb %w[value], [%x[address]]\n\t"
                 ZR_BATCH_RECORD
                 : : [value] "r"(value), [cpu] "r"(cpu), [cell] "r"(cell),
                     [address] "r"(target) : "memory");
#undef ZR_BATCH_RECORD
}
#endif

int main() {
#if !defined(__APPLE__) || !defined(__aarch64__)
    std::puts("ci-batch-fault-map: skipped (requires Apple AArch64 inline sites)");
    return 0;
#else
    std::uint64_t values[] = {0x1122334455667788ull};
    void *const cpu = &values[0];
    const void *const cell = &values[0];
    auto *bytes = reinterpret_cast<std::uint8_t *>(values);
    (void)batch_pair<std::uint8_t>(cpu, cell, bytes, 19, 2);
    (void)batch_pair<std::uint16_t>(cpu, cell,
        reinterpret_cast<std::uint16_t *>(values), 23, 3);
    (void)batch_pair<std::uint32_t>(cpu, cell,
        reinterpret_cast<std::uint32_t *>(values), 29, 4);
    (void)batch_pair<std::uint64_t>(cpu, cell, values, 31, 5);
    legacy_sites(cpu, cell, bytes, 37);
    zero_batch_sites(cpu, cell, bytes);
    zr_batch_sites(cpu, cell, bytes);

    X86::ci_fault::initialize();
    unsigned long batch_bytes{};
    const auto *batch = reinterpret_cast<const X86::ci_fault::batch_site *>(
        getsectiondata(&_mh_execute_header, "__DATA", "__ci_batch", &batch_bytes));
    expect(batch != nullptr && batch_bytes == 12 * sizeof(*batch),
           "twelve batch records have the expected layout");
    std::array<unsigned, 4> loads{}, stores{};
    unsigned zero_sites = 0;
    if (batch && batch_bytes == 12 * sizeof(*batch)) {
        for (std::size_t i = 0; i < 12; ++i) {
            const auto &row = batch[i];
            const unsigned cpu_reg = (row.base.cpu_register >> 16) & 31;
            const unsigned cell_reg = (row.base.cell_register >> 16) & 31;
            const unsigned cycles_reg = (row.cycles_register >> 16) & 31;
            const unsigned index_reg = (row.index_register >> 16) & 31;
            expect(cpu_reg < 31 && cell_reg < 31,
                   "CPU and cell descriptors name live registers");
            std::uint64_t gprs[32]{};
            gprs[cpu_reg] = 0x1111;
            gprs[cell_reg] = 0x2222;
            if (cycles_reg != 31) gprs[cycles_reg] = 43;
            if (index_reg != 31) gprs[index_reg] = 5;
            if (cycles_reg == index_reg && cycles_reg != 31) {
                gprs[cycles_reg] = 0;
            }
            gprs[31] = 0x7777; // ZR descriptors must ignore captured SP
            X86::ci_fault::identity found{};
            expect(X86::ci_fault::lookup(row.base.pc, gprs, found) &&
                       found.cpu == gprs[cpu_reg] && found.cell == gprs[cell_reg] &&
                       found.dynamic_cycles &&
                       found.cycles == (cycles_reg == 31 ? 0u :
                                        static_cast<std::uint32_t>(gprs[cycles_reg])) &&
                       found.batch &&
                       found.batch_iterations == (index_reg == 31 ? 0u :
                                                  static_cast<std::uint32_t>(gprs[index_reg])) &&
                       found.fixed_cycles == 0,
                   "lookup reconstructs batch entry elapsed and completed index");
            if (cycles_reg == 31 && index_reg == 31) ++zero_sites;
            X86::host_fault::access access{};
            expect(X86::host_fault::decode_ci_scalar(
                       *reinterpret_cast<const std::uint32_t *>(row.base.pc), gprs, access),
                   "record points at an exact CI scalar instruction");
            if (access.size == 1 || access.size == 2 || access.size == 4 || access.size == 8) {
                const unsigned slot = access.size == 1 ? 0 : access.size == 2 ? 1 :
                                      access.size == 4                                        ? 2 : 3;
                ++(access.store ? stores[slot] : loads[slot]);
            }
        }
    }
    expect(zero_sites == 2, "constant-zero batch operands accept ZR in both sites");
    expect(loads[0] == 3 && stores[0] == 3,
           "byte width includes ordinary, equal-register, and ZR batch sites");
    for (unsigned n = 1; n < 4; ++n)
        expect(loads[n] == 1 && stores[n] == 1,
               "remaining widths each have one batch load and store site");

    unsigned long rep_bytes{};
    const auto *rep = reinterpret_cast<const X86::ci_fault::rep_site *>(
        getsectiondata(&_mh_execute_header, "__DATA", "__ci_rep", &rep_bytes));
    expect(rep && rep_bytes == 2 * sizeof(*rep), "legacy dynamic and fixed REP records remain intact");
    if (rep) {
        for (std::size_t i = 0; i < rep_bytes / sizeof(*rep); ++i) {
            std::uint64_t gprs[32]{};
            gprs[(rep[i].base.cpu_register >> 16) & 31] = 0x3333;
            gprs[(rep[i].base.cell_register >> 16) & 31] = 0x4444;
            if (rep[i].kind == 0) gprs[(rep[i].cycles_register >> 16) & 31] = 47;
            X86::ci_fault::identity found{};
            expect(X86::ci_fault::lookup(rep[i].base.pc, gprs, found) && !found.batch &&
                       found.batch_iterations == 0 && found.cpu == 0x3333 &&
                       found.cell == 0x4444 &&
                       (rep[i].kind == 0 ? found.dynamic_cycles && found.cycles == 47 :
                           !found.dynamic_cycles && found.fixed_cycles == 7),
                   "legacy REP record still decodes");
        }
    }
    unsigned long scalar_bytes{};
    const auto *scalar = reinterpret_cast<const X86::ci_fault::site *>(
        getsectiondata(&_mh_execute_header, "__DATA", "__ci_fault", &scalar_bytes));
    expect(scalar && scalar_bytes == sizeof(*scalar), "legacy scalar record remains intact");
    if (scalar) {
        std::uint64_t gprs[32]{};
        gprs[(scalar[0].cpu_register >> 16) & 31] = 0x5555;
        gprs[(scalar[0].cell_register >> 16) & 31] = 0x6666;
        X86::ci_fault::identity found{};
        expect(X86::ci_fault::lookup(scalar[0].pc, gprs, found) &&
                   found.cpu == 0x5555 && found.cell == 0x6666 &&
                   !found.dynamic_cycles && !found.batch &&
                   found.cycles == 0 && found.fixed_cycles == 0 &&
                   found.batch_iterations == 0,
               "legacy scalar record still decodes");
    }
    X86::ci_fault::identity missing{1, 2, 3, true, 4, true, 5};
    expect(!X86::ci_fault::lookup(0, nullptr, missing), "null register image rejected");
    expect(!X86::ci_fault::lookup(1, values, missing), "unknown PC rejected");
    test_signal_batch_resume_and_abandon();
    if (!failures) std::puts("ci-batch-fault-map: PASS");
    return failures ? 1 : 0;
#endif
}
