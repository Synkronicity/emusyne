#pragma once
// The PowerPC CI's fault map (as component/cpu/x86/ci/fault_map.h does it for x86's): every window
// access in a handler is an inline-asm load or store at a labelled site, and a record in its own
// section names the site's address and the host registers holding the CPU and the cell there. A
// host fault at a site is then a fault of a known guest instruction.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <bit>
#include <type_traits>

#include "helpers/int.h"

namespace PPC::ci::fault_map {

struct site {
    uintptr_t pc;
    uint32_t cpu_register;  // the instruction mov xzr, x<n>: n is the register
    uint32_t cell_register;
};
static_assert(sizeof(site) == 16);

struct identity {
    uintptr_t cpu{}, cell{};
};
// The CPU and cell at a site's host pc, from the faulting context's registers (AArch64 x0-x30; x86-64 rax-r15).
[[nodiscard]] bool lookup(uintptr_t pc, const u64 *gprs, identity &out) noexcept;
size_t site_count() noexcept;

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__ELF__))
#if defined(__APPLE__)
#define PPC_CI_SITE_SECTION ".pushsection __DATA,__ppc_ci_site,regular,no_dead_strip\n\t"
#else
#define PPC_CI_SITE_SECTION ".pushsection ppc_ci_site,\"awR\",%%progbits\n\t"
#endif
#define PPC_CI_SITE_RECORD                                                                                 \
    PPC_CI_SITE_SECTION ".p2align 3\n\t.quad Lppc_ci_access_%=\n\t"                                        \
    "mov xzr, %x[cpu]\n\tmov xzr, %x[cell]\n\t.popsection\n\t"

// A load of SIZE bytes from a window, as they lie (big-endian guest bytes), zero-extended.
template<u32 SIZE> [[gnu::always_inline]] inline u64 load(const void *cpu, const void *cell, const u8 *address) {
    u64 value;
#define PPC_CI_LOAD(insn, lane)                                                                            \
    asm volatile("Lppc_ci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" PPC_CI_SITE_RECORD  \
                 : [value] "=r"(value)                                                                     \
                 : [cpu] "r"(cpu), [cell] "r"(cell), [address] "r"(address)                                \
                 : "memory")
    if constexpr (SIZE == 1) { PPC_CI_LOAD("ldrb", "w"); }
    else if constexpr (SIZE == 2) { PPC_CI_LOAD("ldrh", "w"); }
    else if constexpr (SIZE == 4) { PPC_CI_LOAD("ldr", "w"); }
    else { static_assert(SIZE == 8); PPC_CI_LOAD("ldr", "x"); }
#undef PPC_CI_LOAD
    return value;
}

template<u32 SIZE> [[gnu::always_inline]] inline void store(const void *cpu, const void *cell, u8 *address, u64 value) {
#define PPC_CI_STORE(insn, lane)                                                                           \
    asm volatile("Lppc_ci_access_%=:\n\t" insn " %" lane "[value], [%x[address]]\n\t" PPC_CI_SITE_RECORD  \
                 :                                                                                         \
                 : [value] "r"(value), [cpu] "r"(cpu), [cell] "r"(cell), [address] "r"(address)            \
                 : "memory")
    if constexpr (SIZE == 1) { PPC_CI_STORE("strb", "w"); }
    else if constexpr (SIZE == 2) { PPC_CI_STORE("strh", "w"); }
    else if constexpr (SIZE == 4) { PPC_CI_STORE("str", "w"); }
    else { static_assert(SIZE == 8); PPC_CI_STORE("str", "x"); }
#undef PPC_CI_STORE
}
inline constexpr bool available = true;
#elif defined(__x86_64__) && defined(__clang__) && (defined(_WIN32) || defined(__ELF__))
// x86-64 (as component/cpu/x86/ci/fault_map_win64.h): each register named by a MOV from it to RAX (three bytes,
// REX.W 89 /r, its register in REX.R and ModRM.reg) and a padding byte; the records in a COFF or ELF section.
#if defined(_WIN32)
#define PPC_CI_SITE_SECTION ".pushsection .ppc_flt$m,\"dr\"\n\t"
#else
#define PPC_CI_SITE_SECTION ".pushsection ppc_ci_site,\"awR\",%%progbits\n\t"
#endif
#define PPC_CI_REGISTER(name) "movq %q[" name "], %%rax\n\t.byte 0\n\t"
#define PPC_CI_SITE_RECORD                                                                                 \
    PPC_CI_SITE_SECTION ".p2align 3\n\t.quad Lppc_ci_access_%=\n\t" PPC_CI_REGISTER("cpu") PPC_CI_REGISTER("cell") \
    ".popsection\n\t"

// A load of SIZE bytes from a window, as they lie (big-endian guest bytes), zero-extended.
template<u32 SIZE> [[gnu::always_inline]] inline u64 load(const void *cpu, const void *cell, const u8 *address) {
    u64 value;
#define PPC_CI_LOAD(insn, lane)                                                                            \
    asm volatile("Lppc_ci_access_%=:\n\t" insn " (%q[address]), %" lane "[value]\n\t" PPC_CI_SITE_RECORD   \
                 : [value] "=r"(value)                                                                     \
                 : [cpu] "r"(cpu), [cell] "r"(cell), [address] "r"(address)                                \
                 : "memory")
    if constexpr (SIZE == 1) { PPC_CI_LOAD("movzbl", "k"); }
    else if constexpr (SIZE == 2) { PPC_CI_LOAD("movzwl", "k"); }
    else if constexpr (SIZE == 4) { PPC_CI_LOAD("movl", "k"); }
    else { static_assert(SIZE == 8); PPC_CI_LOAD("movq", "q"); }
#undef PPC_CI_LOAD
    return value;
}

template<u32 SIZE> [[gnu::always_inline]] inline void store(const void *cpu, const void *cell, u8 *address, u64 value) {
#define PPC_CI_STORE(insn, lane)                                                                           \
    asm volatile("Lppc_ci_access_%=:\n\t" insn " %" lane "[value], (%q[address])\n\t" PPC_CI_SITE_RECORD   \
                 :                                                                                         \
                 : [value] "r"(value), [cpu] "r"(cpu), [cell] "r"(cell), [address] "r"(address)            \
                 : "memory")
    if constexpr (SIZE == 1) { PPC_CI_STORE("movb", "b"); }
    else if constexpr (SIZE == 2) { PPC_CI_STORE("movw", "w"); }
    else if constexpr (SIZE == 4) { PPC_CI_STORE("movl", "k"); }
    else { static_assert(SIZE == 8); PPC_CI_STORE("movq", "q"); }
#undef PPC_CI_STORE
}
#undef PPC_CI_SITE_RECORD
#undef PPC_CI_REGISTER
#undef PPC_CI_SITE_SECTION
inline constexpr bool available = true;
#else
// Without recorded sites a window fault cannot be traced to its instruction: no window accesses.
template<u32 SIZE> inline u64 load(const void *, const void *, const u8 *address) {
    u64 value = 0;
    std::memcpy(&value, address, SIZE);
    return value;
}
template<u32 SIZE> inline void store(const void *, const void *, u8 *address, u64 value) {
    std::memcpy(address, &value, SIZE);
}
inline constexpr bool available = false;
#endif

} // namespace PPC::ci::fault_map
