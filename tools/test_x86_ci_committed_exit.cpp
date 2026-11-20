#include "../emusyne-lib/src/component/cpu/x86/ci/fault_map.h"
#include "../emusyne-lib/src/component/cpu/x86/host_fault_access.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#if defined(__APPLE__) && defined(__aarch64__)
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#include <setjmp.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace X86 { using u32 = std::uint32_t; }
#include "../emusyne-lib/src/component/cpu/x86/ci/fault_map.inc"

static int failures;
static void expect(bool condition, const char *message) {
    if (!condition) {
        std::fprintf(stderr, "FAIL ci-committed-exit: %s\n", message);
        ++failures;
    }
}

#if defined(__APPLE__) && defined(__aarch64__)
struct fixture {
    std::uint8_t *page{};
    std::size_t page_size{};
    volatile sig_atomic_t faults{};
    std::uint32_t retired{};
    std::uint32_t reads{};
    std::uint32_t expected_cycles{};
    std::uint32_t expected_index{};
    bool expected_batch{};
    std::uint8_t expected_size{};
    std::uint64_t expected_value{};
};
static fixture active;

template<typename T, bool Dynamic, std::uint32_t Fixed, bool Batch>
__attribute__((noinline)) static bool commit_once(fixture *f, T *destination, T value,
                                                    std::uint32_t cycles = 0,
                                                    std::uint32_t completed = 0) {
    if (X86::ci_fault::store_with_exit<T, Dynamic, Fixed, Batch>(
            f, f, destination, value, cycles, completed)) [[unlikely]] {
        ++f->retired;
        return true;
    }
    ++f->retired;
    return false;
}

template<typename T>
__attribute__((noinline)) static bool rmw_once(fixture *f, T *destination,
                                                std::uint32_t cycles) {
    ++f->reads;
    const T old_value = X86::ci_fault::load<T, true>(f, f, destination, cycles);
    const T next_value = static_cast<T>(old_value + 1);
    if (X86::ci_fault::store_with_exit<T, true>(
            f, f, destination, next_value, cycles)) [[unlikely]] {
        ++f->retired;
        return true;
    }
    ++f->retired;
    return false;
}

static void committed_fault_handler(int signal, siginfo_t *, void *opaque) {
    if (signal != SIGSEGV && signal != SIGBUS) _exit(111);
    auto *const context = static_cast<ucontext_t *>(opaque);
    auto &machine = context->uc_mcontext->__ss;
    std::uint64_t gprs[32]{};
    for (unsigned n = 0; n < 29; ++n) gprs[n] = machine.__x[n];
    gprs[29] = __darwin_arm_thread_state64_get_fp(machine);
    gprs[30] = __darwin_arm_thread_state64_get_lr(machine);
    gprs[31] = __darwin_arm_thread_state64_get_sp(machine);
    const auto pc = __darwin_arm_thread_state64_get_pc(machine);
    X86::ci_fault::identity identity{};
    X86::host_fault::access access{};
    if (!X86::ci_fault::lookup(pc, gprs, identity) ||
        !X86::host_fault::decode_ci_scalar(
            *reinterpret_cast<const std::uint32_t *>(pc), gprs, access) ||
        !access.store || access.size != active.expected_size || access.address !=
            reinterpret_cast<std::uintptr_t>(active.page) ||
        identity.cpu != reinterpret_cast<std::uintptr_t>(&active) ||
        identity.cell != reinterpret_cast<std::uintptr_t>(&active) ||
        identity.cycles != active.expected_cycles ||
        identity.batch != active.expected_batch ||
        identity.batch_iterations != active.expected_index ||
        !identity.committed_exit_pc || identity.committed_exit_pc == pc + 4)
        _exit(112);
    for (std::uint8_t n = 0; n < access.size; ++n)
        if (access.bytes[n] != static_cast<std::uint8_t>(active.expected_value >> (8 * n)))
            _exit(115);
    // Standalone substitute for the handler's writable backing alias: commit
    // the captured byte, re-protect the original page, then skip its host STR.
    if (mprotect(active.page, active.page_size, PROT_READ | PROT_WRITE) != 0)
        _exit(113);
    for (std::uint8_t n = 0; n < access.size; ++n)
        active.page[n] = access.bytes[n];
    if (mprotect(active.page, active.page_size, PROT_READ) != 0) _exit(114);
    active.faults = active.faults + 1;
    // Match host_mmu/faults.inc's macOS ucontext redirection.
    context->uc_mcontext->__ss.__pc = identity.committed_exit_pc;
}

int main() {
    const long page_size = sysconf(_SC_PAGESIZE);
    expect(page_size > 0, "page size available");
    if (page_size <= 0) return 1;
    auto *const page = static_cast<std::uint8_t *>(mmap(
        nullptr, static_cast<std::size_t>(page_size), PROT_READ | PROT_WRITE,
        MAP_PRIVATE | MAP_ANON, -1, 0));
    expect(page != MAP_FAILED, "test page allocated");
    if (page == MAP_FAILED) return 1;
    active.page = page;
    active.page_size = static_cast<std::size_t>(page_size);
    X86::ci_fault::initialize();

    // Instantiate all scalar widths and all metadata flavors. Each record is
    // linked beside the exact store, even when its cold edge is never taken.
    std::uint64_t ordinary[1]{};
    (void)commit_once<std::uint16_t, true, 0, false>(&active,
        reinterpret_cast<std::uint16_t *>(ordinary), 0x1122, 17);
    (void)commit_once<std::uint32_t, true, 0, false>(&active,
        reinterpret_cast<std::uint32_t *>(ordinary), 0x11223344, 17);
    (void)commit_once<std::uint64_t, true, 0, false>(&active,
        ordinary, 0x1122334455667788ull, 17);
    (void)commit_once<std::uint8_t, false, 7, false>(&active, page, 0x22);
    (void)commit_once<std::uint8_t, false, 0, false>(&active, page, 0x23);
    unsigned long section_bytes{};
    const auto *records = reinterpret_cast<const X86::ci_fault::committed_site *>(
        getsectiondata(&_mh_execute_header, "__DATA", "__ci_commit", &section_bytes));
    expect(records && section_bytes == 8 * sizeof(*records),
           "all committed-store metadata records have the expected layout");
    if (records) {
        for (std::size_t n = 0; n < section_bytes / sizeof(*records); ++n) {
            const auto &row = records[n];
            expect(row.exit_pc != 0,
                   "each host store has a linked committed continuation");
            std::uint64_t registers[32]{};
            registers[(row.base.cpu_register >> 16) & 31] =
                reinterpret_cast<std::uintptr_t>(&active);
            registers[(row.base.cell_register >> 16) & 31] =
                reinterpret_cast<std::uintptr_t>(&active);
            const unsigned cycle_reg = (row.cycles_register >> 16) & 31;
            const unsigned index_reg = (row.index_register >> 16) & 31;
            if (row.cycles_register && cycle_reg != 31) registers[cycle_reg] = 29;
            if (row.index_register && index_reg != 31) registers[index_reg] = 5;
            X86::ci_fault::identity found{};
            X86::host_fault::access access{};
            expect(X86::ci_fault::lookup(row.base.pc, registers, found) &&
                       found.cpu == registers[(row.base.cpu_register >> 16) & 31] &&
                       found.cell == registers[(row.base.cell_register >> 16) & 31] &&
                       found.dynamic_cycles == (row.cycles_register != 0) &&
                       found.fixed_cycles == row.fixed_cycles &&
                       found.batch == (row.index_register != 0) &&
                       found.committed_exit_pc == row.exit_pc,
                   "committed site lookup preserves all metadata kinds");
            expect(X86::host_fault::decode_ci_scalar(
                       *reinterpret_cast<const std::uint32_t *>(row.base.pc),
                       registers, access) && access.store,
                   "committed record points at a scalar host store");
        }
    }
    std::uint64_t gprs[32]{};
    X86::ci_fault::identity missing{};
    expect(!X86::ci_fault::lookup(1, gprs, missing), "unregistered PC rejected");

    struct sigaction action{}, old_segv{}, old_bus{};
    action.sa_sigaction = committed_fault_handler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    expect(sigaction(SIGSEGV, &action, &old_segv) == 0 &&
           sigaction(SIGBUS, &action, &old_bus) == 0,
           "signal handlers installed");

    page[0] = 0x33;
    active.expected_value = 0x74;
    active.expected_size = 1;
    active.expected_cycles = 19;
    active.expected_index = 3;
    active.expected_batch = true;
    active.retired = 0;
    active.faults = 0;
    expect(mprotect(page, active.page_size, PROT_READ) == 0,
           "batch target protected");
    const bool batch_exit = commit_once<std::uint8_t, true, 0, true>(
        &active, page, active.expected_value, 19, 3);
    expect(batch_exit && active.faults == 1 && active.retired == 1 && page[0] == 0x74,
           "batch handler commit redirects to exactly one retirement");

    expect(mprotect(page, active.page_size, PROT_READ | PROT_WRITE) == 0,
           "scalar target reset writable");
    page[0] = 0x44;
    active.expected_value = 0x75;
    active.expected_size = 1;
    active.expected_cycles = 23;
    active.expected_index = 0;
    active.expected_batch = false;
    active.retired = 0;
    active.faults = 0;
    expect(mprotect(page, active.page_size, PROT_READ) == 0,
           "scalar target protected");
    const bool scalar_exit = commit_once<std::uint8_t, true, 0, false>(
        &active, page, active.expected_value, 23);
    expect(scalar_exit && active.faults == 1 && active.retired == 1 && page[0] == 0x75,
           "scalar handler commit redirects to exactly one retirement");

    const auto scalar_width_fault = [&]<typename T>(T value) {
        expect(mprotect(page, active.page_size, PROT_READ | PROT_WRITE) == 0,
               "wide scalar target reset writable");
        std::memset(page, 0x5a, sizeof(T));
        active.expected_value = value;
        active.expected_size = sizeof(T);
        active.expected_cycles = 23;
        active.expected_index = 0;
        active.expected_batch = false;
        active.retired = 0;
        active.faults = 0;
        expect(mprotect(page, active.page_size, PROT_READ) == 0,
               "wide scalar target protected");
        const bool exited = commit_once<T, true, 0, false>(
            &active, reinterpret_cast<T *>(page), value, 23);
        T observed{};
        std::memcpy(&observed, page, sizeof(T));
        expect(exited && active.faults == 1 && active.retired == 1 && observed == value,
               "wide captured store commits once then takes its fault-only edge");
    };
    scalar_width_fault(std::uint16_t{0x1256});
    scalar_width_fault(std::uint32_t{0x12345678});
    scalar_width_fault(std::uint64_t{0x123456789abcdef0ull});

    expect(mprotect(page, active.page_size, PROT_READ | PROT_WRITE) == 0,
           "RMW target reset writable");
    const std::uint32_t rmw_initial = 0x124578ab;
    std::memcpy(page, &rmw_initial, sizeof(rmw_initial));
    active.expected_value = rmw_initial + 1;
    active.expected_size = 4;
    active.expected_cycles = 37;
    active.expected_index = 0;
    active.expected_batch = false;
    active.retired = 0;
    active.reads = 0;
    active.faults = 0;
    expect(mprotect(page, active.page_size, PROT_READ) == 0,
           "RMW target protected for committed fault");
    const bool rmw_exit = rmw_once<std::uint32_t>(
        &active, reinterpret_cast<std::uint32_t *>(page), 37);
    std::uint32_t rmw_observed{};
    std::memcpy(&rmw_observed, page, sizeof(rmw_observed));
    expect(rmw_exit && active.faults == 1 && active.reads == 1 &&
           active.retired == 1 && rmw_observed == rmw_initial + 1,
           "faulted RMW reads once, commits captured result once, then retires once");

    expect(mprotect(page, active.page_size, PROT_READ | PROT_WRITE) == 0,
           "normal RMW target writable");
    const std::uint32_t normal_initial = 0x33445566;
    std::memcpy(page, &normal_initial, sizeof(normal_initial));
    active.retired = 0;
    active.reads = 0;
    active.faults = 0;
    const bool normal_rmw_exit = rmw_once<std::uint32_t>(
        &active, reinterpret_cast<std::uint32_t *>(page), 37);
    std::memcpy(&rmw_observed, page, sizeof(rmw_observed));
    expect(!normal_rmw_exit && active.faults == 0 && active.reads == 1 &&
           active.retired == 1 && rmw_observed == normal_initial + 1,
           "normal RMW reads and writes once without cold continuation");

    expect(mprotect(page, active.page_size, PROT_READ | PROT_WRITE) == 0,
           "normal target writable");
    active.retired = 0;
    active.faults = 0;
    const bool normal_exit = commit_once<std::uint8_t, true, 0, true>(
        &active, page, 0x76, 19, 3);
    expect(!normal_exit && active.faults == 0 && active.retired == 1 && page[0] == 0x76,
           "ordinary host store falls through without taking cold continuation");
    (void)sigaction(SIGSEGV, &old_segv, nullptr);
    (void)sigaction(SIGBUS, &old_bus, nullptr);
    (void)munmap(page, active.page_size);
    if (!failures) std::puts("ci-committed-exit: PASS");
    return failures ? 1 : 0;
}
#else
int main() {
    std::puts("ci-committed-exit: skipped (requires Apple AArch64 inline sites)");
    return 0;
}
#endif
