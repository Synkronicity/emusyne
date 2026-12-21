#include "ppc_ci_fault.h"

#include <algorithm>
#include <vector>

#if defined(__APPLE__) && defined(__aarch64__)
#include <mach-o/getsect.h>
#include <mach-o/ldsyms.h>
#elif defined(__ELF__) && (defined(__aarch64__) || defined(__x86_64__))
extern "C" const PPC::ci::fault_map::site __start_ppc_ci_site[] __attribute__((weak));
extern "C" const PPC::ci::fault_map::site __stop_ppc_ci_site[] __attribute__((weak));
#elif defined(_WIN32) && defined(__x86_64__) && defined(__clang__)
// The section's bounds: the linker orders .ppc_flt$a, $m (the records), $z.
__attribute__((section(".ppc_flt$a"), used, aligned(8))) const PPC::ci::fault_map::site ppc_site_begin{};
__attribute__((section(".ppc_flt$z"), used, aligned(8))) const PPC::ci::fault_map::site ppc_site_end{};
#endif

namespace PPC::ci::fault_map {
namespace {

#if defined(__x86_64__)
// 48/4C 89 C0..F8 00: MOV source GPR -> RAX, then one padding byte (REX.R and ModRM.reg the register).
bool valid_register(uint32_t code) { return (code & 0xffc7fffbu) == 0x00c08948u; }
u32 register_index(uint32_t code) { return ((code >> 19) & 7) | ((code & 4) << 1); }
#else
// mov xzr, x<n> is orr xzr, xzr, x<n>: 0xaa0003ff with n in bits 16-20.
bool valid_register(uint32_t code) { return (code & ~0x1f0000u) == 0xaa0003ffu && ((code >> 16) & 31) < 31; }
u32 register_index(uint32_t code) { return (code >> 16) & 31; }
#endif

const std::vector<site> &table() {
    static const std::vector<site> sorted = [] {
        std::vector<site> result;
        const site *source = nullptr;
        size_t bytes = 0;
#if defined(__APPLE__) && defined(__aarch64__)
        unsigned long section_bytes = 0;
        source = reinterpret_cast<const site *>(
            getsectiondata(&_mh_execute_header, "__DATA", "__ppc_ci_site", &section_bytes));
        bytes = section_bytes;
#elif defined(__ELF__) && (defined(__aarch64__) || defined(__x86_64__))
        source = __start_ppc_ci_site;
        if (source) bytes = reinterpret_cast<uintptr_t>(__stop_ppc_ci_site) - reinterpret_cast<uintptr_t>(source);
#elif defined(_WIN32) && defined(__x86_64__) && defined(__clang__)
        source = reinterpret_cast<const site *>(reinterpret_cast<uintptr_t>(&ppc_site_begin) + sizeof(site));
        bytes = reinterpret_cast<uintptr_t>(&ppc_site_end) - reinterpret_cast<uintptr_t>(source);
#endif
        if (source)
            for (size_t n = 0; n < bytes / sizeof(site); ++n)
                if (valid_register(source[n].cpu_register) && valid_register(source[n].cell_register))
                    result.push_back(source[n]);
        std::sort(result.begin(), result.end(), [](const site &a, const site &b) { return a.pc < b.pc; });
        return result;
    }();
    return sorted;
}

} // namespace

bool lookup(uintptr_t pc, const u64 *gprs, identity &out) noexcept {
    const auto &sites = table();
    const auto found = std::lower_bound(sites.begin(), sites.end(), pc,
                                         [](const site &s, uintptr_t value) { return s.pc < value; });
    if (found == sites.end() || found->pc != pc || !gprs) return false;
    out.cpu = static_cast<uintptr_t>(gprs[register_index(found->cpu_register)]);
    out.cell = static_cast<uintptr_t>(gprs[register_index(found->cell_register)]);
    return true;
}

size_t site_count() noexcept { return table().size(); }

} // namespace PPC::ci::fault_map
