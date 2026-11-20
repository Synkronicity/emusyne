inline constexpr bool raw_sites_available = true;
#if defined(_WIN32)
#define X86_CI_SITE_SECTION ".pushsection .ci_flt$m,\"dr\"\n\t"
#define X86_CI_REP_SECTION ".pushsection .ci_rep$m,\"dr\"\n\t"
#define X86_CI_INTENT_SECTION ".pushsection .ci_int$m,\"dr\"\n\t"
#elif defined(__ELF__)
#define X86_CI_SITE_SECTION ".pushsection x86_ci_fault,\"awR\",%%progbits\n\t"
#define X86_CI_REP_SECTION ".pushsection x86_ci_rep,\"awR\",%%progbits\n\t"
#define X86_CI_INTENT_SECTION ".pushsection x86_ci_intent,\"awR\",%%progbits\n\t"
#else
#error "x86-64 CI fault records need COFF or ELF sections"
#endif
// MOV r64 -> RAX is exactly three bytes
#define X86_CI_REGISTER(name) "movq %q[" name "], %%rax\n\t.byte 0\n\t"
#define X86_CI_SITE_RECORD \
    X86_CI_SITE_SECTION ".p2align 3\n\t.quad Lci_access_%=\n\t" \
    X86_CI_REGISTER("cpu") X86_CI_REGISTER("cell") ".popsection\n\t"
#define X86_CI_REP_RECORD \
    X86_CI_REP_SECTION ".p2align 3\n\t.quad Lci_access_%=\n\t" \
    X86_CI_REGISTER("cpu") X86_CI_REGISTER("cell") X86_CI_REGISTER("cycles") \
    ".long 0\n\t.popsection\n\t"
#define X86_CI_FIXED_RECORD \
    X86_CI_REP_SECTION ".p2align 3\n\t.quad Lci_access_%=\n\t" \
    X86_CI_REGISTER("cpu") X86_CI_REGISTER("cell") \
    ".long %c[fixed]\n\t.long 1\n\t.popsection\n\t"

template<typename T, bool DynamicCycles = false, uint32_t FixedCycles = 0>
[[gnu::always_inline]] T load(const void *cpu, const void *cell, const void *address,
                            uint32_t elapsed = 0) {
    static_assert(!DynamicCycles || !FixedCycles);
    using word = std::conditional_t<sizeof(T) == 8, uint64_t, uint32_t>;
    word value;
#define X86_CI_LOAD(insn, lane) \
    if constexpr(DynamicCycles) { \
        const uint64_t cycles = elapsed; \
        asm volatile("Lci_access_%=:\n\t" insn " (%q[address]), %" lane "[value]\n\t" \
                     X86_CI_REP_RECORD \
                     : [value] "=r" (value) \
                     : [cpu] "r" (cpu), [cell] "r" (cell), [address] "r" (address), \
                       [cycles] "r" (cycles) : "memory"); \
    } else if constexpr(FixedCycles) { \
        asm volatile("Lci_access_%=:\n\t" insn " (%q[address]), %" lane "[value]\n\t" \
                     X86_CI_FIXED_RECORD \
                     : [value] "=r" (value) \
                     : [cpu] "r" (cpu), [cell] "r" (cell), [address] "r" (address), \
                       [fixed] "i" (FixedCycles) : "memory"); \
    } else \
    asm volatile("Lci_access_%=:\n\t" insn " (%q[address]), %" lane "[value]\n\t" \
                 X86_CI_SITE_RECORD \
                 : [value] "=r" (value) \
                 : [cpu] "r" (cpu), [cell] "r" (cell), [address] "r" (address) : "memory")
    if constexpr (sizeof(T) == 1) { X86_CI_LOAD("movzbl", "k"); }
    else if constexpr (sizeof(T) == 2) { X86_CI_LOAD("movzwl", "k"); }
    else if constexpr (sizeof(T) == 4) { X86_CI_LOAD("movl", "k"); }
    else { static_assert(sizeof(T) == 8); X86_CI_LOAD("movq", "q"); }
#undef X86_CI_LOAD
    return static_cast<T>(value);
}

// A fault here is the write's, as x86 has no page it may write and not read.
template<typename T, uint32_t FixedCycles = 0>
[[gnu::always_inline]] T load_intent(const void *cpu, const void *cell, const void *address) {
    using word = std::conditional_t<sizeof(T) == 8, uint64_t, uint32_t>;
    word value;
#define X86_CI_INTENT_RECORD \
    X86_CI_INTENT_SECTION ".p2align 3\n\t.quad Lci_access_%=\n\t.popsection\n\t"
#define X86_CI_LOAD_INTENT(insn, lane) \
    if constexpr(FixedCycles) { \
        asm volatile("Lci_access_%=:\n\t" insn " (%q[address]), %" lane "[value]\n\t" \
                     X86_CI_FIXED_RECORD X86_CI_INTENT_RECORD \
                     : [value] "=r" (value) \
                     : [cpu] "r" (cpu), [cell] "r" (cell), [address] "r" (address), \
                       [fixed] "i" (FixedCycles) : "memory"); \
    } else \
    asm volatile("Lci_access_%=:\n\t" insn " (%q[address]), %" lane "[value]\n\t" \
                 X86_CI_SITE_RECORD X86_CI_INTENT_RECORD \
                 : [value] "=r" (value) \
                 : [cpu] "r" (cpu), [cell] "r" (cell), [address] "r" (address) : "memory")
    if constexpr (sizeof(T) == 1) { X86_CI_LOAD_INTENT("movzbl", "k"); }
    else if constexpr (sizeof(T) == 2) { X86_CI_LOAD_INTENT("movzwl", "k"); }
    else if constexpr (sizeof(T) == 4) { X86_CI_LOAD_INTENT("movl", "k"); }
    else { static_assert(sizeof(T) == 8); X86_CI_LOAD_INTENT("movq", "q"); }
#undef X86_CI_LOAD_INTENT
#undef X86_CI_INTENT_RECORD
    return static_cast<T>(value);
}

template<typename T, bool DynamicCycles = false, uint32_t FixedCycles = 0>
[[gnu::always_inline]] void store(const void *cpu, const void *cell, void *address, T input,
                                uint32_t elapsed = 0) {
    static_assert(!DynamicCycles || !FixedCycles);
    using word = std::conditional_t<sizeof(T) == 8, uint64_t, uint32_t>;
    const word value = input;
#define X86_CI_STORE(insn, lane) \
    if constexpr(DynamicCycles) { \
        const uint64_t cycles = elapsed; \
        asm volatile("Lci_access_%=:\n\t" insn " %" lane "[value], (%q[address])\n\t" \
                     X86_CI_REP_RECORD \
                     :: [value] "r" (value), [cpu] "r" (cpu), [cell] "r" (cell), \
                        [address] "r" (address), [cycles] "r" (cycles) : "memory"); \
    } else if constexpr(FixedCycles) { \
        asm volatile("Lci_access_%=:\n\t" insn " %" lane "[value], (%q[address])\n\t" \
                     X86_CI_FIXED_RECORD \
                     :: [value] "r" (value), [cpu] "r" (cpu), [cell] "r" (cell), \
                        [address] "r" (address), [fixed] "i" (FixedCycles) : "memory"); \
    } else \
    asm volatile("Lci_access_%=:\n\t" insn " %" lane "[value], (%q[address])\n\t" \
                 X86_CI_SITE_RECORD \
                 :: [value] "r" (value), [cpu] "r" (cpu), [cell] "r" (cell), \
                    [address] "r" (address) : "memory")
    if constexpr (sizeof(T) == 1) { X86_CI_STORE("movb", "b"); }
    else if constexpr (sizeof(T) == 2) { X86_CI_STORE("movw", "w"); }
    else if constexpr (sizeof(T) == 4) { X86_CI_STORE("movl", "k"); }
    else { static_assert(sizeof(T) == 8); X86_CI_STORE("movq", "q"); }
#undef X86_CI_STORE
}
#undef X86_CI_SITE_RECORD
#undef X86_CI_SITE_SECTION
#undef X86_CI_REP_RECORD
#undef X86_CI_FIXED_RECORD
#undef X86_CI_REP_SECTION
#undef X86_CI_REGISTER
