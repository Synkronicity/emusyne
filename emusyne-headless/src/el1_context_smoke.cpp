// Real EL1 data-abort/retry regression. No guest disk or emulator performance run.
#include "el1_host.h"
#include "el1_mapping_profile.h"
#include "el1_code_memory.h"
#include "el1_heap_memory.h"
#include "el1_identity_memory.h"
#include "mimalloc.h"
#include "mir-code-alloc.h"
#undef MAP_FAILED
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <csetjmp>
#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>
#include <mach/vm_statistics.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <malloc/malloc.h>
#include <thread>
#include <atomic>

namespace {
constexpr uint32_t linear_base = 0x02000000;
constexpr uint64_t first_value = 0x123456789abcdef0ull;
constexpr uint64_t second_value = 0xfedcba9876543210ull;
thread_local volatile uint64_t tls_probe[4096];
struct state {
    unsigned char *backing{};
    // The exception changes this counter during a bare volatile memory access,
    // not a C++ call. Force each assertion to observe the new value rather than
    // letting the optimizer reuse its pre-fault value.
    volatile unsigned faults{};
    volatile unsigned failures{};
    volatile uint64_t checks{};
    bool resident{}, nested_svc{};
    volatile uint64_t *high_identity{};
    volatile bool verify_context{true};
    uint64_t context_fail_mask{}, result_fail_mask{}, seen_fpcr{}, seen_fpsr{};
    size_t first_offset{4096}, second_offset{12288};
    uint64_t expected_pid{};
    uint64_t base{linear_base};
    bool deferred{}, test_escape{};
    el1::fault_context pending{};
    uint64_t pending_address{}, pending_syndrome{};
    std::jmp_buf escape;
};
struct alignas(16) result {
    uint64_t value{}, padding{};
    uint64_t vector[32][2]{};
    uint64_t x20{}, nzcv{};
    uint64_t redzone_top{}, redzone_bottom{}, fpcr{}, fpsr{};
};
static_assert(offsetof(result, vector) == 16 && offsetof(result, x20) == 528);
static_assert(offsetof(result, nzcv) == 536);
static_assert(offsetof(result, redzone_top) == 544 && offsetof(result, fpcr) == 560);

uint64_t pattern(unsigned reg) { return 0x0101010101010101ull * reg; }

void check_context(state &s, bool write, const el1::fault_context &context) {
    if (!s.verify_context) return;
    unsigned field = 0;
    auto check = [&](bool ok) {
        s.checks = s.checks + 1; s.failures = s.failures + !ok;
        if (!ok) s.context_fail_mask |= 1ull << (field < 63 ? field : 63);
        field++;
    };
    s.seen_fpcr = context.fpcr;
    s.seen_fpsr = context.fpsr;
    check(!write);
    check(context.pc != 0 && context.sp != 0);
    check(context.gpr[20] == 0x4455);
    check((context.pstate & 0xf0000000) == 0x60000000);
    check(context.fpcr == 0x400000 && context.fpsr == 0x10);
    check(*reinterpret_cast<const uint64_t *>(context.sp - 8) == 0x4455);
    check(*reinterpret_cast<const uint64_t *>(context.sp - 128) == 0x4455);
    for (unsigned r = 0; r < 32; r++) {
        check(context.simd_low[r] == pattern(r));
        check(context.simd_high[r] == pattern(r));
    }
}

el1::linear_fault_result fault(void *opaque, uint32_t linear, bool write,
                              const el1::fault_context &context) {
    auto &s = *static_cast<state *>(opaque);
    s.faults = s.faults + 1;
    check_context(s, write, context);
    if (write || (linear != linear_base && linear != linear_base + 4096)) return {};
    // Different 4K subpages in ONE containing host page. No 4K hv_vm_map calls.
    const uint32_t physical = linear == linear_base ? 4096 : 12288;
    return {el1::linear_fault_action::map_read, s.backing + physical, physical, 0};
}

#define SETV(n) "movi v" #n ".16b, #" #n "\n"
#define ALLV(M) M(0) M(1) M(2) M(3) M(4) M(5) M(6) M(7) \
    M(8) M(9) M(10) M(11) M(12) M(13) M(14) M(15) \
    M(16) M(17) M(18) M(19) M(20) M(21) M(22) M(23) \
    M(24) M(25) M(26) M(27) M(28) M(29) M(30) M(31)

__attribute__((noinline)) void load(uint64_t linear, result &out) {
    asm volatile(
        ALLV(SETV)
        "mrs x10, fpcr\n"
        "mrs x11, fpsr\n"
        "mov x9, #0x400000\n"
        "msr fpcr, x9\n"
        "mov x9, #0x10\n"
        "msr fpsr, x9\n"
        "mov x20, #0x4455\n"
        "stur x20, [sp, #-8]\n"
        "stur x20, [sp, #-128]\n"
        "cmp x20, x20\n"
        "ldr x9, [%[address]]\n" // first use faults; the exact load must retry
        "str x9, [%[out]]\n"
        "stp q0, q1, [%[out], #16]\n"
        "stp q2, q3, [%[out], #48]\n"
        "stp q4, q5, [%[out], #80]\n"
        "stp q6, q7, [%[out], #112]\n"
        "stp q8, q9, [%[out], #144]\n"
        "stp q10, q11, [%[out], #176]\n"
        "stp q12, q13, [%[out], #208]\n"
        "stp q14, q15, [%[out], #240]\n"
        "stp q16, q17, [%[out], #272]\n"
        "stp q18, q19, [%[out], #304]\n"
        "stp q20, q21, [%[out], #336]\n"
        "stp q22, q23, [%[out], #368]\n"
        "stp q24, q25, [%[out], #400]\n"
        "stp q26, q27, [%[out], #432]\n"
        "stp q28, q29, [%[out], #464]\n"
        "stp q30, q31, [%[out], #496]\n"
        "str x20, [%[out], #528]\n"
        "mrs x9, nzcv\n"
        "str x9, [%[out], #536]\n"
        "ldur x9, [sp, #-8]\n"
        "str x9, [%[out], #544]\n"
        "ldur x9, [sp, #-128]\n"
        "str x9, [%[out], #552]\n"
        "mrs x9, fpcr\n"
        "str x9, [%[out], #560]\n"
        "mrs x9, fpsr\n"
        "str x9, [%[out], #568]\n"
        "msr fpcr, x10\n"
        "msr fpsr, x11\n"
        : : [address] "r"(uint64_t(linear)), [out] "r"(&out)
        : "x9", "x10", "x11", "x20", "cc", "memory", "v0", "v1", "v2", "v3", "v4", "v5",
          "v6", "v7", "v8", "v9", "v10", "v11", "v12", "v13", "v14", "v15",
          "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23", "v24",
          "v25", "v26", "v27", "v28", "v29", "v30", "v31");
}
#undef SETV
#undef ALLV

bool resident_fault(void *opaque, uint64_t linear, uint64_t syndrome,
                    el1::fault_context &context) {
    auto &s = *static_cast<state *>(opaque);
    s.faults = s.faults + 1;
    const bool write = syndrome & (1u << 6);
    check_context(s, write, context);
    // Exercise a nested synchronous exception: SVC overwrites ELR/SPSR. The
    // outer bridge must restore them before retrying the original instruction.
    if (s.nested_svc) {
        uint64_t pid;
        // An unused getpid() call can be optimized out. Emit the actual Darwin
        // trap and check its result so this really overwrites ELR/SPSR in EL1.
        asm volatile("mov x16, #20\n svc #0x80\n mov %0, x0\n"
                     : "=r"(pid) :: "x0", "x1", "x16", "cc", "memory");
        s.checks = s.checks + 1;
        s.failures = s.failures + (pid != s.expected_pid);
    }
    // Deliberately destroy caller-saved SIMD and the high halves of callee-saved
    // SIMD, plus FP controls/status. A C ABI save alone cannot restore these.
    asm volatile("movi v0.16b, #165\n movi v8.16b, #165\n movi v15.16b, #165\n"
                 "movi v31.16b, #165\n msr fpcr, xzr\n msr fpsr, xzr\n"
                 ::: "v0", "v8", "v15", "v31", "memory");
    if (linear == s.base + 8192) {
        // A stand-in for an immutable per-PC cold continuation: the known LDR
        // is replaced by its supplied result, then execution resumes after it.
        const auto insn = *reinterpret_cast<const uint32_t *>(context.pc);
        if (write || (insn & 0xfffffc1fu) != 0xf9400009u) return false;
        context.gpr[9] = 0xabcdef;
        context.pc += 4;
        return true;
    }
    if (linear < s.base || linear >= s.base + 8192) return false;
    const uint64_t page = linear & ~4095ull;
    const size_t physical = page == s.base ? s.first_offset : s.second_offset;
    return el1::map_resident_memory(page, s.backing + physical, 4096, write);
}

[[noreturn]] void deferred_continuation(state *s) {
    auto saved = s->pending;
    const uint64_t address = s->pending_address, syndrome = s->pending_syndrome;
    if (s->test_escape && address == s->base + 12288) std::longjmp(s->escape, 1);
    if (!resident_fault(s, address, syndrome, saved)) std::abort();
    el1::el1_resume_fault_context(&saved);
}

bool deferred_fault(void *opaque, uint64_t address, uint64_t syndrome,
                    el1::fault_context &context) {
    auto &s = *static_cast<state *>(opaque);
    s.pending = context;
    s.pending_address = address;
    s.pending_syndrome = syndrome;
    context.pc = reinterpret_cast<uint64_t>(&deferred_continuation);
    context.gpr[0] = reinterpret_cast<uint64_t>(&s);
    context.sp -= 128;
    return true;
}

void check_result(state &s, const result &actual, uint64_t expected) {
    unsigned field = 0;
    auto check = [&](bool ok) {
        s.checks = s.checks + 1; s.failures = s.failures + !ok;
        if (!ok) s.result_fail_mask |= 1ull << (field < 63 ? field : 63);
        field++;
    };
    check(actual.value == expected);
    check(actual.x20 == 0x4455);
    check(actual.nzcv == 0x60000000);
    check(actual.redzone_top == 0x4455);
    check(actual.redzone_bottom == 0x4455);
    check(actual.fpcr == 0x400000);
    check(actual.fpsr == 0x10);
    for (unsigned r = 0; r < 32; r++) {
        check(actual.vector[r][0] == pattern(r));
        check(actual.vector[r][1] == pattern(r));
    }
}

int payload(void *opaque) {
    auto &s = *static_cast<state *>(opaque);
    if (s.high_identity) {
        s.checks = s.checks + 2;
        s.failures = s.failures + (*s.high_identity != first_value);
        *s.high_identity = second_value;
        s.failures = s.failures + (*s.high_identity != second_value);
    }
    uint64_t profile_start{};
    if (s.resident) {
        el1::mapping_profile::data = {};
        el1::mapping_profile::active = true;
        profile_start = el1::mapping_profile::ticks();
    }
    for (unsigned n = 0; n < 10000; n++) {
        result actual{};
        load(s.base + (n % 2) * 4096, actual);
        check_result(s, actual, n % 2 ? second_value : first_value);
    }
    if (s.resident) {
        if (s.test_escape) {
            if (!setjmp(s.escape)) {
                result unused{};
                load(s.base + 12288, unused);
                s.failures = s.failures + 1;
            } else {
                s.checks = s.checks + 1;
                // A subsequent real repair proves no abandoned exception frame
                // or stale continuation slot remains after the nonlocal exit.
                el1::unmap_resident_memory(s.base, 4096);
                result retry{};
                load(s.base, retry);
                check_result(s, retry, first_value);
            }
        }
        result actual{};
        load(s.base + 8192, actual);
        check_result(s, actual, 0xabcdef);
        s.verify_context = false;
        auto check = [&](bool ok) {
            s.checks = s.checks + 1; s.failures = s.failures + !ok;
        };
        auto *const first = reinterpret_cast<volatile uint64_t *>(s.base);
        auto *const second = reinterpret_cast<volatile uint64_t *>(s.base + 4096);
        const unsigned initial_faults = s.faults;
        *first = 0x112233;
        check(s.faults == initial_faults + 1); // RO->RW permission fault and exact retry
        *first = 0x445566;
        check(s.faults == initial_faults + 1); // now writable, no extra exception
        *second = 0x778899;
        check(s.faults == initial_faults + 2); // neighbor remained independently read-only
        check(*first == 0x445566 && *second == 0x778899);
        check(el1::map_resident_memory(s.base, s.backing + s.second_offset, 4096, false));
        check(*first == 0x778899); // break-before-make changed the cached physical binding
        check(el1::map_resident_memory(s.base, s.backing + s.first_offset, 4096, false));
        check(*first == 0x445566);
        // Repeated invalidate/refill must remain bounded and never allocate.
        const auto tables_before = el1::get_resident_memory_stats().table_bytes;
        for (unsigned n = 0; n < 4096; n++) {
            check(el1::unmap_resident_memory(s.base, 4096));
            check(*first == 0x445566);
        }
        check(s.faults == initial_faults + 4098);
        check(el1::get_resident_memory_stats().table_bytes == tables_before);
        if (s.base == linear_base) el1::flush_linear_memory();
        else check(el1::unmap_resident_memory(s.base, 8192));
        check(*first == 0x445566 && *second == 0x778899);
        check(s.faults == initial_faults + 4100);
        // Contiguous VAs may use noncontiguous physical subpages. The second
        // page faults during an actual straddling load, then that load retries.
        const uint32_t low = 0x12345678, high = 0xabcdef01;
        std::memcpy(s.backing + s.first_offset + 4092, &low, sizeof low);
        std::memcpy(s.backing + s.second_offset, &high, sizeof high);
        check(el1::unmap_resident_memory(s.base + 4096, 4096));
        const uint64_t straddle = *reinterpret_cast<volatile uint64_t *>(s.base + 4092);
        check(straddle == 0xabcdef0112345678ull);
        check(s.faults == initial_faults + 4101);
        // Protection changes preserve the physical binding even through NONE.
        check(el1::protect_resident_memory(s.base, 4096, false, false));
        check(el1::protect_resident_memory(s.base, 4096, true, false));
        check(*first == 0x445566);
        check(s.faults == initial_faults + 4101);
        // NONE must actually fault, and subsequent permission changes must not
        // leave a stale writable TLB entry behind.
        check(el1::protect_resident_memory(s.base, 4096, false, false));
        check(*first == 0x445566);
        check(s.faults == initial_faults + 4102);
        check(el1::protect_resident_memory(s.base, 4096, true, true));
        *first = 0x998877;
        check(s.faults == initial_faults + 4102);
        check(el1::protect_resident_memory(s.base, 4096, true, false));
        *first = 0x112233;
        check(s.faults == initial_faults + 4103);
        check(*first == 0x112233);
        check(el1::get_resident_memory_stats().table_bytes == tables_before);
        // Repeated mappings do no maintenance. A permission-only downgrade
        // invalidates once; a short revocation preserves unrelated translations.
        const auto before_noop = el1::mapping_profile::data;
        check(el1::map_resident_memory(s.base, s.backing + s.first_offset, 4096, true));
        check(el1::mapping_profile::data.tlbi_page == before_noop.tlbi_page);
        check(el1::mapping_profile::data.tlbi_all == before_noop.tlbi_all);
        check(el1::protect_resident_memory(s.base, 4096, true, false));
        check(el1::mapping_profile::data.tlbi_page == before_noop.tlbi_page + 1);
        check(el1::unmap_resident_memory(s.base, 8192));
        check(el1::mapping_profile::data.tlbi_page == before_noop.tlbi_page + 3);
        check(el1::mapping_profile::data.tlbi_all == before_noop.tlbi_all);
        check(*first == 0x112233 && *second == high);
        check(s.faults == initial_faults + 4105);
        el1::mapping_profile::active = false;
        const uint64_t elapsed = el1::mapping_profile::ticks() - profile_start;
        const auto &timing = el1::mapping_profile::data;
        // Exercise the actual resident counter reads and reject underflow or
        // missing reads: non-overlapping map/protect/unmap time fits the payload.
        check(timing.map.ticks && timing.protect.ticks && timing.unmap.ticks &&
              timing.map.ticks + timing.protect.ticks + timing.unmap.ticks <= elapsed);
    }
    return s.failures ? 1 : 0;
}
}

namespace {
struct code_probe { uint32_t *code; unsigned checks{}, failures{}; };
int code_probe_payload(void *opaque) {
    auto &s = *static_cast<code_probe *>(opaque);
    auto fn = reinterpret_cast<uint64_t (*)()>(s.code);
    auto *allocator = el1::code_memory::allocator();
    for (uint32_t n = 1; n <= 4096; n++) {
        s.code[0] = 0xd2800000u | (n << 5); // movz x0, #n
        s.code[1] = 0xd65f03c0u; // ret
        if (allocator->mem_protect(s.code, 8, PROT_READ_EXEC, nullptr)) return 1;
        asm volatile("isb" ::: "memory");
        ++s.checks;
        s.failures += fn() != n;
    }
    return s.failures ? 1 : 0;
}

bool code_probe_unexpected_fault(void *, uint64_t, uint64_t, el1::fault_context &) {
    return false;
}

int run_code_probe() {
    if (!el1::code_memory::initialize()) return 1;
    const el1::resident_memory_backend backend{nullptr, &code_probe_unexpected_fault};
    if (!el1::set_resident_memory_backend(&backend)) return 1;
    auto *allocator = el1::code_memory::allocator();
    void *code = allocator->mem_map(16384, nullptr);
    if (!code || code == MAP_FAILED) return 1;
    code_probe s{static_cast<uint32_t *>(code)};
    int rc = el1::enter(&code_probe_payload, &s);
    if (!rc && s.checks == 4096) {
        // Reuse the same backing after the first native execution has returned.
        if (allocator->mem_unmap(code, 16384, nullptr)) return 1;
        void *reused = allocator->mem_map(16384, nullptr);
        if (reused != code) return 1;
        rc = el1::enter(&code_probe_payload, &s);
    }
    std::printf("EL1 ordinary-code probe: va-bits=%u checks=%u failures=%u result=%d backing=%p\n",
        el1::stage1_va_bits(), s.checks, s.failures, rc, code);
    return rc || s.checks != 8192 || s.failures ? 1 : 0;
}

struct async_code_probe {
    uint32_t *code{};
    std::atomic<uint32_t> published{}, consumed{};
    std::atomic<bool> cancel{};
    unsigned checks{}, failures{};
};
int async_code_payload(void *opaque) {
    auto &s = *static_cast<async_code_probe *>(opaque);
    auto fn = reinterpret_cast<uint64_t (*)()>(s.code);
    for (uint32_t n = 1; n <= 8192; ++n) {
        while (s.published.load(std::memory_order_acquire) != n) {
            if (s.cancel.load(std::memory_order_relaxed)) return 1;
            asm volatile("yield");
        }
        // Match native/common/runtime.inl's worker adoption: producer clears the
        // range's icache, release/acquire publishes it, consumer synchronizes
        // its own pipeline. No HVC or host callback is used for adoption.
        asm volatile("isb" ::: "memory");
        ++s.checks;
        s.failures += fn() != n;
        // Only now may the host reuse this entry's code bytes. This tests
        // publication, not an unsupported write over executing instructions.
        s.consumed.store(n, std::memory_order_release);
    }
    return s.failures ? 1 : 0;
}

int run_async_code_probe() {
    if (!el1::code_memory::initialize()) return 1;
    const el1::resident_memory_backend backend{nullptr, &code_probe_unexpected_fault};
    if (!el1::set_resident_memory_backend(&backend)) return 1;
    auto *allocator = el1::code_memory::allocator();
    void *code = allocator->mem_map(16384, nullptr);
    if (!code || code == MAP_FAILED) return 1;
    async_code_probe s;
    s.code = static_cast<uint32_t *>(code);
    std::thread compiler([&] {
        for (uint32_t n = 1; n <= 8192; ++n) {
            while (s.consumed.load(std::memory_order_acquire) != n - 1) {
                if (s.cancel.load(std::memory_order_relaxed)) return;
                std::this_thread::yield();
            }
            if (s.cancel.load(std::memory_order_relaxed)) return;
            s.code[0] = 0xd2800000u | (n << 5);
            s.code[1] = 0xd65f03c0u;
            if (allocator->mem_protect(code, 8, PROT_READ_EXEC, nullptr)) {
                s.cancel.store(true, std::memory_order_release);
                return;
            }
            s.published.store(n, std::memory_order_release);
        }
    });
    const int rc = el1::enter(&async_code_payload, &s);
    s.cancel.store(true, std::memory_order_release);
    compiler.join();
    std::printf("EL1 concurrent host-code publication: checks=%u failures=%u result=%d backing=%p\n",
                s.checks, s.failures, rc, code);
    return rc || s.checks != 8192 || s.failures ? 1 : 0;
}

struct heap_probe {
    static constexpr size_t count = 64, allocation = 32u << 20;
    void *pointers[count]{};
    unsigned checks{}, failures{}, owned{};
};

struct service_request { uint64_t input{}, output{}; };
struct service_probe { unsigned calls{}, checks{}, failures{}; void *excluded{}; FILE *stream{}; };
int service_reply(void *opaque, void *payload) noexcept {
    auto &s = *static_cast<service_probe *>(opaque);
    auto &r = *static_cast<service_request *>(payload);
    ++s.calls;
    r.output = r.input ^ first_value;
    // Host presentation code can use/change FP state without corrupting the
    // suspended resident core or leaking the host callback's FP environment.
    uint64_t fpcr = 0x800000, fpsr = 0x08;
    asm volatile("msr fpcr, %0\n msr fpsr, %1" :: "r"(fpcr), "r"(fpsr));
    return 37;
}

int service_probe_payload(void *opaque) {
    auto &s = *static_cast<service_probe *>(opaque);
    auto check = [&](bool ok) {
        ++s.checks;
        if (!ok) { ++s.failures; std::fprintf(stderr, "EL1 service check %u failed\n", s.checks); }
    };
    tls_probe[0] = first_value;
    tls_probe[4095] = second_value;
    check(tls_probe[0] == first_value && tls_probe[4095] == second_value);
    // libc's typed malloc path must reach the same bounded allocator, and
    // first-use stdio buffering must work without broad anonymous mappings.
    void *typed = malloc_type_malloc(128, 1);
    check(typed && mi_is_in_heap_region(typed));
    // A pointer outside every arena (libmalloc's free asks our zone about any it is given) reads
    // the allocator's segment map: answered inside the VM, not an unmappable abort.
    check(!mi_is_in_heap_region(s.excluded));
    malloc_type_free(typed, 1);
    check(std::fprintf(s.stream, "resident stdio\n") == 15);
    uint64_t before_fpcr, before_fpsr;
    asm volatile("mrs %0, fpcr\n mrs %1, fpsr" : "=r"(before_fpcr), "=r"(before_fpsr));
    for (unsigned n = 0; n < 128; ++n) {
        service_request request{n, 0}; // resident stack, shared with host
        check(el1::call_host_service(el1::host_service::glide_lfb, &request) == 37);
        check(request.output == (n ^ first_value));
        uint64_t fpcr, fpsr;
        asm volatile("mrs %0, fpcr\n mrs %1, fpsr" : "=r"(fpcr), "=r"(fpsr));
        check(fpcr == before_fpcr && fpsr == before_fpsr);
    }
    const unsigned calls = s.calls;
    check(el1::call_host_service(el1::host_service::count, &s) == -1);
    check(el1::call_host_service(el1::host_service::glide_lfb, nullptr) == -1);
    check(el1::call_host_service(el1::host_service::glide_lfb, s.excluded) == -1);
    check(s.calls == calls); // invalid operations/pointers never call host code
    return s.failures ? 1 : 0;
}

int run_service_probe() {
    // A real startup allocation precedes the explicit arena. Its segment's
    // metadata page must be retained even though mimalloc looks up (p - 1).
    void *startup = mi_malloc(64);
    if (!startup) return 1;
    // A segment straight from the OS (a frontend's can be) gives the allocator a segment-map part:
    // OS metadata no ownership query identifies, which the VM must still be able to read. Only
    // before the EL1 heap exists (the worker variant starts it first, with OS growth off).
    void *os_segment = nullptr;
    if (!mi_option_get(mi_option_disallow_os_alloc)) {
        mi_option_set(mi_option_disallow_arena_alloc, 1);
        os_segment = mi_malloc(48u << 20);
        mi_option_set(mi_option_disallow_arena_alloc, 0);
        if (!os_segment) return 1;
    }
    const auto startup_segment = reinterpret_cast<uintptr_t>(startup) & ~((32ull << 20) - 1);
    if (!mi_is_in_heap_region(reinterpret_cast<void *>(startup_segment + 1))) return 1;
    if (!el1::identity_memory::capture_startup() || !el1::heap_memory::initialize() ||
        !el1::heap_memory::register_current_allocations()) return 1;
    service_probe s{};
    auto check = [&](bool ok, const char *what) {
        ++s.checks;
        if (!ok) { ++s.failures; std::fprintf(stderr, "EL1 service host check failed: %s\n", what); }
    };
    s.stream = std::tmpfile();
    if (!s.stream) return 1;
    check(el1::identity_memory::contains(startup_segment, 16384), "startup segment metadata ownership");
    // The segment map, which no ownership query identifies, is registered whatever the layout.
    unsigned parts = 0, registered = 0;
    struct part_count { unsigned *parts, *registered; } counts{&parts, &registered};
    mi_segment_map_visit_parts([](const void *part, size_t bytes, void *arg) {
        auto &c = *static_cast<part_count *>(arg);
        ++*c.parts;
        *c.registered += el1::identity_memory::contains(reinterpret_cast<uintptr_t>(part), bytes);
    }, &counts);
    check(parts >= (os_segment ? 1u : 0u) && registered == parts, "allocator segment map ownership");
    // Ordinary readable anonymous host memory created after ownership capture
    // is NOT an EL1 input. This models a new host-only renderer allocation.
    // Deliberately use the same tag as both old mimalloc and IOACCELERATOR:
    // tag equality must not confer allocator ownership or VM eligibility.
    s.excluded = mmap(nullptr, 16384, PROT_READ | PROT_WRITE,
                      MAP_ANON | MAP_PRIVATE, VM_MAKE_TAG(VM_MEMORY_IOACCELERATOR), 0);
    if (s.excluded == MAP_FAILED || el1::identity_memory::contains(reinterpret_cast<uintptr_t>(s.excluded), 16384)) return 1;
    if (!el1::set_host_service(el1::host_service::glide_lfb, {&s, sizeof(service_request), &service_reply})) return 1;
    if (el1::set_host_service(el1::host_service::glide_lfb, {&s, sizeof(service_request), &service_reply})) return 1;
    const el1::resident_memory_backend backend{nullptr, &code_probe_unexpected_fault};
    if (!el1::set_resident_memory_backend(&backend)) return 1;
    uint64_t before_fpcr, before_fpsr;
    asm volatile("mrs %0, fpcr\n mrs %1, fpsr" : "=r"(before_fpcr), "=r"(before_fpsr));
    const int rc = el1::enter(&service_probe_payload, &s);
    uint64_t after_fpcr, after_fpsr;
    asm volatile("mrs %0, fpcr\n mrs %1, fpsr" : "=r"(after_fpcr), "=r"(after_fpsr));
    check(after_fpcr == before_fpcr && after_fpsr == before_fpsr, "entry FP environment roundtrip");
    if (after_fpcr != before_fpcr || after_fpsr != before_fpsr)
        std::fprintf(stderr, "FP before=%llx/%llx after=%llx/%llx\n",
            (unsigned long long)before_fpcr, (unsigned long long)before_fpsr,
            (unsigned long long)after_fpcr, (unsigned long long)after_fpsr);
    check(!el1::identity_memory::contains(reinterpret_cast<uintptr_t>(s.excluded), 16384), "renderer-only mapping excluded");
    const int fp_write = el1::enter([](void *) -> int {
        uint64_t fpcr = 0x400000, fpsr = 0x10;
        asm volatile("msr fpcr, %0\n msr fpsr, %1" :: "r"(fpcr), "r"(fpsr));
        return 0;
    }, nullptr);
    asm volatile("mrs %0, fpcr\n mrs %1, fpsr" : "=r"(after_fpcr), "=r"(after_fpsr));
    check(fp_write == 0, "FP write payload result");
    check(after_fpcr == 0x400000 && after_fpsr == 0x10, "FP write reflected to host");
    const int fp_reenter = el1::enter([](void *) -> int {
        uint64_t fpcr, fpsr;
        asm volatile("mrs %0, fpcr\n mrs %1, fpsr" : "=r"(fpcr), "=r"(fpsr));
        return fpcr != 0x400000 || fpsr != 0x10;
    }, nullptr);
    check(fp_reenter == 0, "FP write preserved on re-entry");
    asm volatile("msr fpcr, %0\n msr fpsr, %1" :: "r"(before_fpcr), "r"(before_fpsr));
    std::rewind(s.stream);
    char line[32]{};
    check(std::fgets(line, sizeof line, s.stream) && !std::strcmp(line, "resident stdio\n"), "resident stdio host readback");
    std::fclose(s.stream);
    std::printf("EL1 host-service probe: checks=%u failures=%u calls=%u result=%d\n", s.checks, s.failures, s.calls, rc);
    mi_free(startup);
    return rc || s.checks != 400 || s.failures || s.calls != 128 ? 1 : 0;
}

int heap_probe_payload(void *opaque) {
    auto &s = *static_cast<heap_probe *>(opaque);
    for (size_t n = 0; n < s.count; ++n) {
        auto *p = static_cast<uint64_t *>(mi_malloc(s.allocation));
        s.pointers[n] = p;
        ++s.checks;
        if (!p) { ++s.failures; continue; }
        ++s.checks;
        s.failures += reinterpret_cast<uintptr_t>(p) + s.allocation > (1ull << 40);
        s.owned += el1::heap_memory::contains(reinterpret_cast<uintptr_t>(p), s.allocation);
        // Exercise real writes at both ends of each new segment, as in the
        // Win98 frame-789 allocator fault, without touching two GiB of pages.
        p[0] = first_value ^ n;
        p[s.allocation / sizeof(*p) - 1] = second_value ^ n;
    }
    // Exceeds the owned arena and the existing startup arenas. Must return
    // failure rather than mapping an uncontrolled high-VA segment.
    void *overflow = mi_malloc(8ull << 30);
    ++s.checks;
    s.failures += overflow != nullptr;
    if (overflow) mi_free(overflow);
    return s.failures ? 1 : 0;
}

int run_heap_probe(bool host_only) {
    if (!el1::heap_memory::initialize()) return 1;
    const el1::resident_memory_backend backend{nullptr, &code_probe_unexpected_fault};
    if (!host_only && !el1::set_resident_memory_backend(&backend)) return 1;
    heap_probe s{};
    int rc = 0;
    for (unsigned pass = 0; pass < 2; ++pass) {
        rc |= host_only ? heap_probe_payload(&s) : el1::enter(&heap_probe_payload, &s);
        for (size_t n = 0; n < s.count; ++n) {
            auto *p = static_cast<uint64_t *>(s.pointers[n]);
            if (!p) continue;
            s.checks += 2;
            s.failures += p[0] != (first_value ^ n);
            s.failures += p[s.allocation / sizeof(*p) - 1] != (second_value ^ n);
            mi_free(p);
        }
        mi_collect(true); // reclaim objects; stable arena backing must survive
    }
    std::printf("EL1 heap probe: host-only=%u checks=%u failures=%u owned=%u result=%d\n",
                host_only, s.checks, s.failures, s.owned, rc);
    return rc || s.failures || s.checks != 514 || !s.owned ? 1 : 0;
}
}

int run_tests(int argc, char **argv) {
    if (argc == 2 && !std::strcmp(argv[1], "--ordinary-code")) return run_code_probe();
    if (argc == 2 && !std::strcmp(argv[1], "--async-code")) return run_async_code_probe();
    if (argc == 2 && !std::strcmp(argv[1], "--heap-host")) return run_heap_probe(true);
    if (argc == 2 && !std::strcmp(argv[1], "--heap")) return run_heap_probe(false);
    if (argc == 2 && !std::strcmp(argv[1], "--host-service")) return run_service_probe();
    if (argc == 2 && !std::strcmp(argv[1], "--host-service-worker")) {
        if (!el1::identity_memory::capture_startup() || !el1::heap_memory::initialize()) return 1;
        int rc = 1;
        std::thread worker([&] {
            rc = run_service_probe();
            if (!el1::shutdown() || !el1::shutdown()) rc = 1;
            if (el1::enter([](void *) { return 0; }, nullptr) != -1) rc = 1;
        });
        worker.join();
        return rc;
    }
    const size_t host_page = static_cast<size_t>(getpagesize());
    if (host_page < 16384 || (host_page & (host_page - 1))) {
        std::fprintf(stderr, "This regression requires the Apple-silicon host-page contract\n");
        return 1;
    }
    state s{};
    s.expected_pid = static_cast<uint64_t>(getpid());
    size_t backing_bytes = host_page;
    bool shared_backing = false;
    if (argc == 2 && !std::strcmp(argv[1], "--resident")) s.resident = true;
    else if (argc == 2 && !std::strcmp(argv[1], "--resident-nested-svc"))
        s.resident = s.nested_svc = true;
    else if (argc == 2 && !std::strcmp(argv[1], "--resident-scattered")) {
        // Adjacent 4 KiB virtual pages backed by nonadjacent host pages;
        // virtual address formation stays contiguous, with no guest-page stride.
        s.resident = true;
        backing_bytes = host_page * 4;
        s.first_offset = host_page;
        s.second_offset = host_page * 3;
    }
    else if (argc == 2 && !std::strcmp(argv[1], "--resident-high")) {
        s.resident = true;
        void *window = mmap(nullptr, 4u << 20, PROT_NONE, MAP_ANON | MAP_PRIVATE, -1, 0);
        if (window == MAP_FAILED || !el1::add_resident_memory_window(window, 4u << 20)) return 1;
        // Place the pair across a 2MB table boundary in a normal high-VA mmap,
        // exercising the addresses used by modern CI and aperture windows.
        const auto start = reinterpret_cast<uint64_t>(window);
        s.base = ((start + (2u << 20)) & ~((2ull << 20) - 1)) - 4096;
        if (s.base < (1ull << 32)) return 1;
    }
    else if (argc == 2 && !std::strcmp(argv[1], "--resident-high-identity")) {
        s.resident = true;
        // Reproduce the disk-image host address that exposed the missing L0 bank.
        // VM_FLAGS_FIXED fails on an occupied range; it never replaces a mapping.
        mach_vm_address_t address = 0x8802000000ull;
        if (mach_vm_allocate(mach_task_self(), &address, host_page, VM_FLAGS_FIXED) != KERN_SUCCESS)
            return 1;
        if (!el1::identity_memory::add(reinterpret_cast<void *>(address), host_page)) return 1;
        s.high_identity = reinterpret_cast<volatile uint64_t *>(address);
        *s.high_identity = first_value;
    }
    else if (argc == 2 && !std::strcmp(argv[1], "--resident-high48")) {
        s.resident = true;
        // No host mapping is needed: these are EL1-only aliases of registered
        // backing. Straddle an L0 boundary beyond both 39-bit VA and 40-bit IPA.
        s.base = (1ull << 41) - 4096;
        if (!el1::add_resident_memory_window(reinterpret_cast<void *>(s.base), 16384)) return 1;
    }
    else if (argc == 2 && !std::strcmp(argv[1], "--resident-shared"))
        s.resident = shared_backing = true;
    else if (argc == 2 && !std::strcmp(argv[1], "--resident-deferred"))
        s.resident = s.deferred = true;
    else if (argc == 2 && !std::strcmp(argv[1], "--resident-deferred-escape"))
        s.resident = s.deferred = s.test_escape = true;
    else if (argc != 1) return 2;
    int fd = -1;
    if (shared_backing) {
        char name[64];
        std::snprintf(name, sizeof name, "/emusyne-el1-smoke.%d", getpid());
        fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
        if (fd >= 0) shm_unlink(name);
        else {
            char path[] = "/tmp/emusyne-el1-smoke.XXXXXX";
            fd = mkstemp(path);
            if (fd >= 0) unlink(path);
        }
        if (fd < 0 || ftruncate(fd, static_cast<off_t>(backing_bytes))) return 1;
    }
    s.backing = static_cast<unsigned char *>(mmap(nullptr, backing_bytes,
        PROT_READ | PROT_WRITE, shared_backing ? MAP_SHARED : MAP_ANON | MAP_PRIVATE, fd, 0));
    if (fd >= 0) close(fd);
    if (s.backing == MAP_FAILED) return 1;
    std::memcpy(s.backing + s.first_offset, &first_value, sizeof first_value);
    std::memcpy(s.backing + s.second_offset, &second_value, sizeof second_value);
    if (s.resident) {
        const el1::resident_memory_backend backend{
            .opaque = &s, .fault = s.deferred ? &deferred_fault : &resident_fault};
        if (!el1::set_resident_memory_backend(&backend) ||
            !el1::add_resident_memory_backing(s.backing, backing_bytes)) return 1;
    } else {
        const el1::linear_memory_backend backend{.opaque = &s, .fault = &fault};
        if (!el1::set_linear_memory_backend(&backend)) return 1;
    }
    const int rc = el1::enter(&payload, &s);
    if (s.high_identity && *s.high_identity != second_value) return 1;
    // Backing remains alive until process exit: the resident stage-2 mapping owns it.
    const auto stats = el1::get_resident_memory_stats();
    std::printf("EL1 context: %llu checks, %u failures, %u faults, payload=%d; "
                "resident-faults=%llu resident-maps=%llu tables=%llu bytes base=%llx\n",
        static_cast<unsigned long long>(s.checks), s.failures, s.faults, rc,
        static_cast<unsigned long long>(stats.faults),
        static_cast<unsigned long long>(stats.mappings),
        static_cast<unsigned long long>(stats.table_bytes),
        static_cast<unsigned long long>(s.base));
    if (s.failures)
        std::printf("context-fail-mask=%llx result-fail-mask=%llx fpcr=%llx fpsr=%llx\n",
            static_cast<unsigned long long>(s.context_fail_mask),
            static_cast<unsigned long long>(s.result_fail_mask),
            static_cast<unsigned long long>(s.seen_fpcr),
            static_cast<unsigned long long>(s.seen_fpsr));
    return rc || s.failures || s.faults != (s.resident ? 4108u + s.test_escape : 2u) ||
           stats.faults != (s.resident ? s.faults + s.test_escape : 0u);
}

int main(int argc, char **argv) {
    const int rc = run_tests(argc, argv);
    return el1::shutdown() ? rc : 1;
}
