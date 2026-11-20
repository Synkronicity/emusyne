#pragma once
#include <cstddef>
#include <cstdint>
#include <type_traits>
#include "helpers/int.h"
#include "../x86_backend_policy.h"

#if (defined(__aarch64__) && (defined(__APPLE__) || defined(__ELF__))) || \
    (defined(__x86_64__) && defined(__clang__) && (defined(_WIN32) || defined(__ELF__)))
#define X86_CI_RAW_SITES 1
#else
#define X86_CI_RAW_SITES 0
#endif

namespace X86::ci_fault {

struct site {
    uintptr_t pc;
    uint32_t cpu_register;
    uint32_t cell_register;
};
struct rep_site {
    site base;
    uint32_t cycles_register;
    uint32_t kind;
};
struct batch_site {
    site base;
    uint32_t cycles_register;
    uint32_t index_register;
};
struct committed_site {
    site base;
    uint32_t cycles_register;
    uint32_t fixed_cycles;
    uint32_t index_register;
    uint32_t reserved;
    uintptr_t exit_pc;
};
struct identity {
    uintptr_t cpu{}, cell{};
    uint32_t cycles{};
    bool dynamic_cycles{};
    uint32_t fixed_cycles{};
    bool batch{};
    uint32_t batch_iterations{};
    uintptr_t committed_exit_pc{};
};
void initialize();
[[nodiscard]] bool lookup(uintptr_t pc, const uint64_t *gprs, identity &out) noexcept;
#if defined(__x86_64__)
[[nodiscard]] bool write_intent(uintptr_t pc) noexcept;
#endif

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__ELF__))
inline constexpr bool raw_sites_available = true;
#if defined(__APPLE__)
#define X86_CI_SITE_SECTION ".pushsection __DATA,__ci_fault,regular,no_dead_strip\n\t"
#define X86_CI_REP_SECTION ".pushsection __DATA,__ci_rep,regular,no_dead_strip\n\t"
#define X86_CI_BATCH_SECTION ".pushsection __DATA,__ci_batch,regular,no_dead_strip\n\t"
#define X86_CI_COMMITTED_SECTION ".pushsection __DATA,__ci_commit,regular,no_dead_strip\n\t"
#else
#define X86_CI_SITE_SECTION ".pushsection x86_ci_fault,\"awR\",%%progbits\n\t"
#define X86_CI_REP_SECTION ".pushsection x86_ci_rep,\"awR\",%%progbits\n\t"
#define X86_CI_BATCH_SECTION ".pushsection x86_ci_batch,\"awR\",%%progbits\n\t"
#define X86_CI_COMMITTED_SECTION ".pushsection x86_ci_commit,\"awR\",%%progbits\n\t"
#endif
#define X86_CI_SITE_RECORD \
    X86_CI_SITE_SECTION ".p2align 3\n\t.quad Lci_access_%=\n\t" \
    "mov xzr, %x[cpu]\n\tmov xzr, %x[cell]\n\t.popsection\n\t"
#define X86_CI_REP_RECORD \
    X86_CI_REP_SECTION ".p2align 3\n\t.quad Lci_access_%=\n\t" \
    "mov xzr, %x[cpu]\n\tmov xzr, %x[cell]\n\tmov xzr, %x[cycles]\n\t.long 0\n\t.popsection\n\t"
#define X86_CI_FIXED_RECORD \
    X86_CI_REP_SECTION ".p2align 3\n\t.quad Lci_access_%=\n\t" \
    "mov xzr, %x[cpu]\n\tmov xzr, %x[cell]\n\t.long %c[fixed]\n\t.long 1\n\t.popsection\n\t"
#define X86_CI_BATCH_RECORD \
    X86_CI_BATCH_SECTION ".p2align 3\n\t.quad Lci_access_%=\n\t" \
    "mov xzr, %x[cpu]\n\tmov xzr, %x[cell]\n\t" \
    "mov xzr, %x[cycles]\n\tmov xzr, %x[completed]\n\t.popsection\n\t"
#define X86_CI_COMMITTED_PREFIX \
    X86_CI_COMMITTED_SECTION ".p2align 3\n\t.quad Lci_access_%=\n\t" \
    "mov xzr, %x[cpu]\n\tmov xzr, %x[cell]\n\t"
#define X86_CI_COMMITTED_SUFFIX \
    ".long 0\n\t.quad %l[committed]\n\t.popsection\n\t"

template<typename T, bool DynamicCycles = false, uint32_t FixedCycles = 0,
         bool Batch = false, typename CPU>
[[gnu::always_inline]] T load(CPU *cpu, const void *cell, const void *address,
                             uint32_t elapsed = 0, uint32_t completed = 0) {
#if defined(PC_MEMORY_TIMING)
    const auto timing = cpu->begin_memory_timing_raw(address, sizeof(T), false);
#endif
    static_assert(!DynamicCycles || !FixedCycles);
    static_assert(!Batch || DynamicCycles);
    using word = std::conditional_t<sizeof(T) == 8, uint64_t, uint32_t>;
    word value;
#define X86_CI_LOAD(insn, lane) \
    if constexpr(Batch) { \
        const uint64_t cycles = elapsed, batch_index = completed; \
        asm volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                     X86_CI_BATCH_RECORD \
                     : [value] "=r" (value) \
                     : [cpu] "r" (cpu), [cell] "r" (cell), [address] "r" (address), \
                       [cycles] "r" (cycles), [completed] "r" (batch_index) : "memory"); \
    } else if constexpr(DynamicCycles) { \
        const uint64_t cycles = elapsed; \
        asm volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                     X86_CI_REP_RECORD \
                     : [value] "=r" (value) \
                     : [cpu] "r" (cpu), [cell] "r" (cell), [address] "r" (address), \
                       [cycles] "r" (cycles) : "memory"); \
    } else if constexpr(FixedCycles) { \
        asm volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                     X86_CI_FIXED_RECORD \
                     : [value] "=r" (value) \
                     : [cpu] "r" (cpu), [cell] "r" (cell), [address] "r" (address), \
                       [fixed] "i" (FixedCycles) : "memory"); \
    } else \
    asm volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                 X86_CI_SITE_RECORD \
                 : [value] "=r" (value) \
                 : [cpu] "r" (cpu), [cell] "r" (cell), [address] "r" (address) : "memory")
    if constexpr (sizeof(T) == 1) { X86_CI_LOAD("ldrb", "w"); }
    else if constexpr (sizeof(T) == 2) { X86_CI_LOAD("ldrh", "w"); }
    else if constexpr (sizeof(T) == 4) { X86_CI_LOAD("ldr", "w"); }
    else { static_assert(sizeof(T) == 8); X86_CI_LOAD("ldr", "x"); }
#undef X86_CI_LOAD
#if defined(PC_MEMORY_TIMING)
    cpu->end_memory_timing(timing);
#endif
    return static_cast<T>(value);
}

template<typename T, bool DynamicCycles = false, uint32_t FixedCycles = 0,
         bool Batch = false, typename CPU>
[[gnu::always_inline]] void store(CPU *cpu, const void *cell, void *address, T input,
                                 uint32_t elapsed = 0, uint32_t completed = 0) {
#if defined(PC_MEMORY_TIMING)
    const auto timing = cpu->begin_memory_timing_raw(address, sizeof(T), true);
#endif
    static_assert(!DynamicCycles || !FixedCycles);
    static_assert(!Batch || DynamicCycles);
    using word = std::conditional_t<sizeof(T) == 8, uint64_t, uint32_t>;
    const word value = input;
#define X86_CI_STORE(insn, lane) \
    if constexpr(Batch) { \
        const uint64_t cycles = elapsed, batch_index = completed; \
        asm volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                     X86_CI_BATCH_RECORD \
                     :: [value] "r" (value), [cpu] "r" (cpu), [cell] "r" (cell), \
                        [address] "r" (address), [cycles] "r" (cycles), \
                        [completed] "r" (batch_index) : "memory"); \
    } else if constexpr(DynamicCycles) { \
        const uint64_t cycles = elapsed; \
        asm volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                     X86_CI_REP_RECORD \
                     :: [value] "r" (value), [cpu] "r" (cpu), [cell] "r" (cell), \
                        [address] "r" (address), [cycles] "r" (cycles) : "memory"); \
    } else if constexpr(FixedCycles) { \
        asm volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                     X86_CI_FIXED_RECORD \
                     :: [value] "r" (value), [cpu] "r" (cpu), [cell] "r" (cell), \
                        [address] "r" (address), [fixed] "i" (FixedCycles) : "memory"); \
    } else \
    asm volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                 X86_CI_SITE_RECORD \
                 :: [value] "r" (value), [cpu] "r" (cpu), [cell] "r" (cell), \
                    [address] "r" (address) : "memory")
    if constexpr (sizeof(T) == 1) { X86_CI_STORE("strb", "w"); }
    else if constexpr (sizeof(T) == 2) { X86_CI_STORE("strh", "w"); }
    else if constexpr (sizeof(T) == 4) { X86_CI_STORE("str", "w"); }
    else { static_assert(sizeof(T) == 8); X86_CI_STORE("str", "x"); }
#undef X86_CI_STORE
#if defined(PC_MEMORY_TIMING)
    cpu->end_memory_timing(timing);
#endif
}

template<typename T, bool DynamicCycles = false, uint32_t FixedCycles = 0,
         bool Batch = false, typename CPU>
[[gnu::always_inline]] bool store_with_exit(CPU *cpu, const void *cell, void *address,
                                            T input, uint32_t elapsed = 0,
                                            uint32_t completed = 0) {
#if defined(PC_MEMORY_TIMING)
    const auto timing = cpu->begin_memory_timing_raw(address, sizeof(T), true);
#endif
    static_assert(!DynamicCycles || !FixedCycles);
    static_assert(!Batch || DynamicCycles);
    using word = std::conditional_t<sizeof(T) == 8, uint64_t, uint32_t>;
    const word value = input;
#define X86_CI_STORE_EXIT(insn, lane) \
    if constexpr(Batch) { \
        const uint64_t cycles = elapsed, batch_index = completed; \
        asm goto volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                          X86_CI_COMMITTED_PREFIX \
                          "mov xzr, %x[cycles]\n\t.long 0\n\t" \
                          "mov xzr, %x[completed]\n\t" X86_CI_COMMITTED_SUFFIX \
                          :: [value] "r" (value), [cpu] "r" (cpu), [cell] "r" (cell), \
                             [address] "r" (address), [cycles] "r" (cycles), \
                             [completed] "r" (batch_index) : "memory" : committed); \
    } else if constexpr(DynamicCycles) { \
        const uint64_t cycles = elapsed; \
        asm goto volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                          X86_CI_COMMITTED_PREFIX \
                          "mov xzr, %x[cycles]\n\t.long 0\n\t.long 0\n\t" \
                          X86_CI_COMMITTED_SUFFIX \
                          :: [value] "r" (value), [cpu] "r" (cpu), [cell] "r" (cell), \
                             [address] "r" (address), [cycles] "r" (cycles) \
                             : "memory" : committed); \
    } else if constexpr(FixedCycles) { \
        asm goto volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                          X86_CI_COMMITTED_PREFIX \
                          ".long 0\n\t.long %c[fixed]\n\t.long 0\n\t" \
                          X86_CI_COMMITTED_SUFFIX \
                          :: [value] "r" (value), [cpu] "r" (cpu), [cell] "r" (cell), \
                             [address] "r" (address), [fixed] "i" (FixedCycles) \
                             : "memory" : committed); \
    } else { \
        asm goto volatile("Lci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" \
                          X86_CI_COMMITTED_PREFIX \
                          ".long 0\n\t.long 0\n\t.long 0\n\t" \
                          X86_CI_COMMITTED_SUFFIX \
                          :: [value] "r" (value), [cpu] "r" (cpu), [cell] "r" (cell), \
                             [address] "r" (address) : "memory" : committed); \
    }
    if constexpr (sizeof(T) == 1) { X86_CI_STORE_EXIT("strb", "w"); }
    else if constexpr (sizeof(T) == 2) { X86_CI_STORE_EXIT("strh", "w"); }
    else if constexpr (sizeof(T) == 4) { X86_CI_STORE_EXIT("str", "w"); }
    else { static_assert(sizeof(T) == 8); X86_CI_STORE_EXIT("str", "x"); }
#undef X86_CI_STORE_EXIT
#if defined(PC_MEMORY_TIMING)
    cpu->end_memory_timing(timing);
#endif
    return false;
committed:
#if defined(PC_MEMORY_TIMING)
    cpu->end_memory_timing(timing);
#endif
    return true;
}
#undef X86_CI_SITE_RECORD
#undef X86_CI_SITE_SECTION
#undef X86_CI_REP_RECORD
#undef X86_CI_FIXED_RECORD
#undef X86_CI_BATCH_RECORD
#undef X86_CI_COMMITTED_PREFIX
#undef X86_CI_COMMITTED_SUFFIX
#undef X86_CI_REP_SECTION
#undef X86_CI_BATCH_SECTION
#undef X86_CI_COMMITTED_SECTION
#elif defined(__x86_64__) && defined(__clang__) && (defined(_WIN32) || defined(__ELF__))
#include "fault_map_win64.h"
#else
inline constexpr bool raw_sites_available = false;
#endif
#if X86_CI_RAW_SITES
template<typename T, bool DynamicCycles = false, uint32_t FixedCycles = 0, typename CPU>
[[gnu::always_inline]] T load_for_write(CPU *cpu, const void *cell, const void *address,
                                        bool write = true) {
#if defined(PC_CI_ONE_WINDOW) && defined(__x86_64__)
    static_assert(!DynamicCycles);
    const T value = write ? load_intent<T, FixedCycles>(cpu, cell, address)
                          : load<T, false, FixedCycles>(cpu, cell, address);
#else
    const T value = load<T, DynamicCycles, FixedCycles>(cpu, cell, address);
#endif
#if defined(PC_CI_ONE_WINDOW)
    if (write) store<T, DynamicCycles, FixedCycles>(cpu, cell, const_cast<void *>(address), value);
#else
#endif
    return value;
}

template<typename T, typename CPU>
[[gnu::always_inline]] T load_rmw(CPU *cpu, const void *cell, const void *address, bool write = true) {
#if defined(PC_CI_ONE_WINDOW) && defined(__x86_64__)
    return write ? load_intent<T>(cpu, cell, address) : load<T>(cpu, cell, address);
#else
    return load_for_write<T>(cpu, cell, address, write);
#endif
}
#endif
} // namespace X86::ci_fault
