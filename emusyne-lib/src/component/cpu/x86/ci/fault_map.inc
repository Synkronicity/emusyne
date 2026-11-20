#if defined(__APPLE__) && defined(__aarch64__)
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#elif defined(__ELF__)
extern "C" const X86::ci_fault::site __start_x86_ci_fault[] __attribute__((weak));
extern "C" const X86::ci_fault::site __stop_x86_ci_fault[] __attribute__((weak));
extern "C" const X86::ci_fault::rep_site __start_x86_ci_rep[] __attribute__((weak));
extern "C" const X86::ci_fault::rep_site __stop_x86_ci_rep[] __attribute__((weak));
extern "C" const X86::ci_fault::batch_site __start_x86_ci_batch[] __attribute__((weak));
extern "C" const X86::ci_fault::batch_site __stop_x86_ci_batch[] __attribute__((weak));
extern "C" const X86::ci_fault::committed_site __start_x86_ci_commit[] __attribute__((weak));
extern "C" const X86::ci_fault::committed_site __stop_x86_ci_commit[] __attribute__((weak));
#if defined(__x86_64__)
extern "C" const uintptr_t __start_x86_ci_intent[] __attribute__((weak));
extern "C" const uintptr_t __stop_x86_ci_intent[] __attribute__((weak));
#endif
#endif

namespace X86::ci_fault {
namespace {
#if defined(_WIN32) && defined(__x86_64__) && defined(__clang__)
// COFF merges and sorts these suffixes.
__attribute__((section(".ci_flt$a"), used, aligned(8))) const site site_begin{};
__attribute__((section(".ci_flt$z"), used, aligned(8))) const site site_end{};
__attribute__((section(".ci_rep$a"), used, aligned(8))) const rep_site rep_begin{};
__attribute__((section(".ci_rep$z"), used, aligned(8))) const rep_site rep_end{};
__attribute__((section(".ci_int$a"), used, aligned(8))) const uintptr_t intent_begin{};
__attribute__((section(".ci_int$z"), used, aligned(8))) const uintptr_t intent_end{};
#endif
bool valid_register(uint32_t code) {
#if defined(__x86_64__)
    // 48/4C 89 C0..F8 00: MOV source GPR -> RAX, then one padding byte.
    return (code & 0xffc7fffbu) == 0x00c08948u;
#else
    return (code & ~0x1f0000u) == 0xaa0003ffu && ((code >> 16) & 31) < 31;
#endif
}

u32 register_index(uint32_t code) {
#if defined(__x86_64__)
    return ((code >> 19) & 7) | ((code & 4) << 1);
#else
    return (code >> 16) & 31;
#endif
}

struct recovery_site {
    site base;
    uint32_t cycles_register{};
    uint32_t fixed_cycles{};
    uint32_t index_register{};
    uintptr_t committed_exit_pc{};
};
const recovery_site *table{};
size_t table_size{};
#if defined(__x86_64__)
const uintptr_t *intent_table{};
size_t intent_size{};
#endif
}

void initialize() {
    static const auto storage = [] {
        std::vector<recovery_site> result;
        const site *source = nullptr;
        size_t bytes = 0;
#if defined(__APPLE__) && defined(__aarch64__)
        unsigned long section_bytes = 0;
        source = reinterpret_cast<const site *>(getsectiondata(
            &_mh_execute_header, "__DATA", "__ci_fault", &section_bytes));
        bytes = section_bytes;
#elif defined(__ELF__)
        source = __start_x86_ci_fault;
        if (source) bytes = reinterpret_cast<uintptr_t>(__stop_x86_ci_fault) -
                            reinterpret_cast<uintptr_t>(source);
#elif defined(_WIN32) && defined(__x86_64__) && defined(__clang__)
        source = reinterpret_cast<const site *>(reinterpret_cast<uintptr_t>(&site_begin) + sizeof(site));
        bytes = reinterpret_cast<uintptr_t>(&site_end) - reinterpret_cast<uintptr_t>(source);
#endif
        if (source) {
            if (bytes % sizeof(site)) std::abort();
            for (size_t n = 0; n < bytes / sizeof(site); ++n) result.push_back({source[n]});
        }
        const rep_site *rep_source = nullptr;
        size_t rep_bytes = 0;
#if defined(__APPLE__) && defined(__aarch64__)
        unsigned long rep_section_bytes = 0;
        rep_source = reinterpret_cast<const rep_site *>(getsectiondata(
            &_mh_execute_header, "__DATA", "__ci_rep", &rep_section_bytes));
        rep_bytes = rep_section_bytes;
#elif defined(__ELF__)
        rep_source = __start_x86_ci_rep;
        if (rep_source) rep_bytes = reinterpret_cast<uintptr_t>(__stop_x86_ci_rep) -
                                    reinterpret_cast<uintptr_t>(rep_source);
#elif defined(_WIN32) && defined(__x86_64__) && defined(__clang__)
        rep_source = reinterpret_cast<const rep_site *>(reinterpret_cast<uintptr_t>(&rep_begin) + sizeof(rep_site));
        rep_bytes = reinterpret_cast<uintptr_t>(&rep_end) - reinterpret_cast<uintptr_t>(rep_source);
#endif
        if (rep_source) {
            if (rep_bytes % sizeof(rep_site)) std::abort();
            for (size_t n = 0; n < rep_bytes / sizeof(rep_site); ++n) {
                const auto &row = rep_source[n];
                if (row.kind > 1 || (!row.kind &&
#if defined(__aarch64__)
                    (row.cycles_register & ~0x1f0000u) != 0xaa0003ffu
#else
                    !valid_register(row.cycles_register)
#endif
                    ))
                    std::abort();
                result.push_back({row.base, row.kind ? 0u : row.cycles_register,
                                 row.kind ? row.cycles_register : 0u});
            }
        }
        const batch_site *batch_source = nullptr;
        size_t batch_bytes = 0;
#if defined(__APPLE__) && defined(__aarch64__)
        unsigned long batch_section_bytes = 0;
        batch_source = reinterpret_cast<const batch_site *>(getsectiondata(
            &_mh_execute_header, "__DATA", "__ci_batch", &batch_section_bytes));
        batch_bytes = batch_section_bytes;
#elif defined(__ELF__)
        batch_source = __start_x86_ci_batch;
        if (batch_source) batch_bytes = reinterpret_cast<uintptr_t>(__stop_x86_ci_batch) -
                                        reinterpret_cast<uintptr_t>(batch_source);
#endif
        if (batch_source) {
            if (batch_bytes % sizeof(batch_site)) std::abort();
            for (size_t n = 0; n < batch_bytes / sizeof(batch_site); ++n) {
                const auto &row = batch_source[n];
                result.push_back({row.base, row.cycles_register, 0u, row.index_register});
            }
        }
        const committed_site *committed_source = nullptr;
        size_t committed_bytes = 0;
#if defined(__APPLE__) && defined(__aarch64__)
        unsigned long committed_section_bytes = 0;
        committed_source = reinterpret_cast<const committed_site *>(getsectiondata(
            &_mh_execute_header, "__DATA", "__ci_commit", &committed_section_bytes));
        committed_bytes = committed_section_bytes;
#elif defined(__ELF__)
        committed_source = __start_x86_ci_commit;
        if (committed_source)
            committed_bytes = reinterpret_cast<uintptr_t>(__stop_x86_ci_commit) -
                              reinterpret_cast<uintptr_t>(committed_source);
#endif
        if (committed_source) {
            if (committed_bytes % sizeof(committed_site)) std::abort();
            for (size_t n = 0; n < committed_bytes / sizeof(committed_site); ++n) {
                const auto &row = committed_source[n];
                if (!row.exit_pc || row.reserved ||
                    (row.cycles_register && row.fixed_cycles) ||
                    (row.index_register && !row.cycles_register)) std::abort();
                result.push_back({row.base, row.cycles_register, row.fixed_cycles,
                                  row.index_register, row.exit_pc});
            }
        }
        {
            std::sort(result.begin(), result.end(), [](const auto &a, const auto &b) {
                return a.base.pc < b.base.pc;
            });
            for (size_t n = 0; n < result.size(); ++n) {
                const auto &row = result[n].base;
                if (!row.pc || !valid_register(row.cpu_register) || !valid_register(row.cell_register)) std::abort();
#if defined(__aarch64__)
                const auto encoded = [](uint32_t code) { return (code & ~0x1f0000u) == 0xaa0003ffu; };
                if ((result[n].cycles_register && !encoded(result[n].cycles_register)) ||
                    (result[n].index_register && !encoded(result[n].index_register))) std::abort();
#endif
                if (n && row.pc == result[n - 1].base.pc &&
                    (row.cpu_register != result[n - 1].base.cpu_register ||
                     row.cell_register != result[n - 1].base.cell_register ||
                     result[n].cycles_register != result[n - 1].cycles_register ||
                     result[n].fixed_cycles != result[n - 1].fixed_cycles ||
                     result[n].index_register != result[n - 1].index_register ||
                     result[n].committed_exit_pc != result[n - 1].committed_exit_pc)) std::abort();
            }
        }
        return result;
    }();
    static const bool published = [&] {
        table = storage.data();
        table_size = storage.size();
        return true;
    }();
#if defined(__x86_64__)
    static const auto intents = [] {
        std::vector<uintptr_t> result;
#if defined(__ELF__)
        const uintptr_t *first = __start_x86_ci_intent, *last = __stop_x86_ci_intent;
#elif defined(_WIN32)
        const uintptr_t *first = &intent_begin + 1, *last = &intent_end;
#endif
        for (const uintptr_t *at = first; first && at < last; ++at)
            if (*at) result.push_back(*at);
        std::sort(result.begin(), result.end());
        return result;
    }();
    static const bool intents_published = [] {
        intent_table = intents.data();
        intent_size = intents.size();
        return true;
    }();
#endif
}

bool lookup(uintptr_t pc, const uint64_t *gprs, identity &out) noexcept {
    if (!gprs) return false;
    size_t lo = 0, hi = table_size;
    while (lo < hi) {
        const size_t middle = lo + (hi - lo) / 2;
        if (table[middle].base.pc < pc) lo = middle + 1;
        else hi = middle;
    }
    if (lo == table_size || table[lo].base.pc != pc) return false;
    out.cpu = gprs[register_index(table[lo].base.cpu_register)];
    out.cell = gprs[register_index(table[lo].base.cell_register)];
    out.dynamic_cycles = table[lo].cycles_register != 0;
    const uint32_t reg = register_index(table[lo].cycles_register);
    out.cycles = out.dynamic_cycles && reg != 31 ? static_cast<uint32_t>(gprs[reg]) : 0;
    out.fixed_cycles = table[lo].fixed_cycles;
    out.batch = table[lo].index_register != 0;
    const uint32_t index_reg = (table[lo].index_register >> 16) & 31;
    out.batch_iterations = out.batch && index_reg != 31
        ? static_cast<uint32_t>(gprs[index_reg]) : 0;
    out.committed_exit_pc = table[lo].committed_exit_pc;
    return true;
}
#if defined(__x86_64__)
bool write_intent(uintptr_t pc) noexcept {
    size_t lo = 0, hi = intent_size;
    while (lo < hi) {
        const size_t middle = lo + (hi - lo) / 2;
        if (intent_table[middle] < pc) lo = middle + 1;
        else hi = middle;
    }
    return lo != intent_size && intent_table[lo] == pc;
}
#endif
} // namespace X86::ci_fault
