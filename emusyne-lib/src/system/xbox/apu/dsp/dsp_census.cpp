#include "../../xbox_bus.h"
#include "component/cpu/dsp56300/jit.h"
#include <algorithm>
#include <cstdio>
#include <string>
#include <utility>
#include <vector>

namespace XBOX {
extern u64 gp_mailbox_answers;
void report_voice_census();
void core::report_dsp_census() const {
    const f64 seconds = static_cast<f64>(master_cycles) / static_cast<f64>(timing_hz);
    if (seconds <= 0 || !(console_diagnostics || DSP56300::core::host_logging())) return;
    report_voice_census();
    if (gp_mailbox_answers)
        std::fprintf(stderr, "[dsp-census] GP held: %llu DirectSound mailbox commands answered for it\n",
                     static_cast<unsigned long long>(gp_mailbox_answers));
    for (const auto *dsp : {&apu.gp, &apu.ep}) {
        if (DSP56300::core::host_logging()) {
            const char *name = dsp == &apu.gp ? "GP" : "EP";
            const auto where = [&](u32 offset) {
                char t[32];
                if (offset >= 0xff00) std::snprintf(t, sizeof t, "host %04x", offset);
                else if (offset >= 0xf000) std::snprintf(t, sizeof t, "FIFO reg %03x", offset & 0xfff);
                else if (dsp == &apu.gp && ((offset >= 0x3000 && offset < 0x4000) || (offset >= 0x5000 && offset < 0x6000)))
                    std::snprintf(t, sizeof t, "MIXBUF %03x", ((offset < 0x4000 ? offset - 0x3000 : offset - 0x5000) / 4));
                else if (offset < 0x4000) std::snprintf(t, sizeof t, "X:%04x", offset / 4);
                else if (offset >= 0x6000 && offset < 0x8000) std::snprintf(t, sizeof t, "Y:%04x", (offset - 0x6000) / 4);
                else std::snprintf(t, sizeof t, "P:%04x", (offset - 0xa000) / 4);
                return std::string(t);
            };
            for (const auto &[offset, w] : dsp->host_words)
                std::fprintf(stderr, "[apu-host] %s %s: %llu reads, %llu writes, %llu changes, first %06x last %06x\n", name,
                             where(offset).c_str(), static_cast<unsigned long long>(w.reads), static_cast<unsigned long long>(w.writes),
                             static_cast<unsigned long long>(w.changes), w.first, w.last);
            u32 shown = 0;
            for (const auto &e : dsp->host_order) {
                if (++shown > 1200) break;
                if (e[0] == 0x7fff0000u) std::fprintf(stderr, "[apu-host] %s #%u (frame waits: %u)\n", name, e[2], e[1]);
                else if (e[0] == 0x7fff0001u) std::fprintf(stderr, "[apu-host] %s #%u (booted from scratch)\n", name, e[2]);
                else std::fprintf(stderr, "[apu-host] %s #%u %s %s %06x\n", name, e[2], e[0] >> 31 ? "write" : "read ",
                                  where(e[0] & 0x7fffffff).c_str(), e[1]);
            }
        }
        if (!dsp->ran_instructions) continue;
        u64 hash = 1469598103934665603ull;
        for (u32 word : dsp->program) {
            hash ^= word;
            hash *= 1099511628211ull;
        }
        const DSP56300::JIT::statistics none{}, &s = dsp->jit ? dsp->jit->stats : none;
        std::fprintf(stderr, "[dsp-census] %s: %llu instructions in %.1f guest s (%.2f M a second, %.2f ticks each, %.2f in compiled code), %llu runs, "
                            "%llu compiled (%.1f instructions each, %.0f a second), %llu misses, %llu regions (%llu invalidated, "
                            "%.1f ms compiling), program %016llx revision %llu\n",
                     dsp == &apu.gp ? "GP" : "EP", static_cast<unsigned long long>(dsp->ran_instructions), seconds,
                     static_cast<f64>(dsp->ran_instructions) / seconds / 1e6, static_cast<f64>(dsp->run_tsc) / static_cast<f64>(dsp->ran_instructions),
                     static_cast<f64>(dsp->code_tsc) / static_cast<f64>(dsp->ran_instructions),
                     static_cast<unsigned long long>(dsp->run_calls),
                     static_cast<unsigned long long>(s.entries_run), s.entries_run ? static_cast<f64>(dsp->ran_instructions) / static_cast<f64>(s.entries_run) : 0.0,
                     static_cast<f64>(s.entries_run) / seconds, static_cast<unsigned long long>(s.misses), static_cast<unsigned long long>(s.regions),
                     static_cast<unsigned long long>(s.invalidations), static_cast<f64>(s.compile_ns) / 1e6, static_cast<unsigned long long>(hash),
                     static_cast<unsigned long long>(dsp->program_revision));
        DSP56300::JIT::report_regions(*dsp, dsp == &apu.gp ? "GP" : "EP", 12);
        DSP56300::JIT::report_profile(*dsp, dsp == &apu.gp ? "GP" : "EP", 30);
        if (dsp->window)
            std::fprintf(stderr, "[dsp-census] %s window: %llu unchecked accesses faulted, %llu regions compiled without them\n",
                         dsp == &apu.gp ? "GP" : "EP", static_cast<unsigned long long>(s.window_faults), static_cast<unsigned long long>(s.window_fallbacks));
        if (s.stale)
            std::fprintf(stderr, "[dsp-census] %s background compiles the program changed under before they went in: %llu (set aside)\n",
                         dsp == &apu.gp ? "GP" : "EP", static_cast<unsigned long long>(s.stale));
        if (s.chained)
            std::fprintf(stderr, "[dsp-census] %s regions handed over through the dispatch tables: %llu (%.0f a second, %.1f a run)\n",
                         dsp == &apu.gp ? "GP" : "EP", static_cast<unsigned long long>(s.chained), static_cast<f64>(s.chained) / seconds,
                         s.entries_run ? static_cast<f64>(s.chained) / static_cast<f64>(s.entries_run) : 0.0);
        if (s.exit_whys[1] + s.exit_whys[2] + s.exit_whys[3] + s.exit_whys[4]) {
            std::fprintf(stderr, "[dsp-census] %s runs back in C by the last exit (a second):", dsp == &apu.gp ? "GP" : "EP");
            for (u32 k = 0; k < s.exit_whys.size(); ++k)
                std::fprintf(stderr, " %s %.0f", DSP56300::JIT::exit_why_names[k], static_cast<f64>(s.exit_whys[k]) / seconds);
            std::fprintf(stderr, " (chainable: empty slot %.0f, held %.0f)\n", static_cast<f64>(s.chain_stub) / seconds, static_cast<f64>(s.chain_held) / seconds);
        }
#if defined(XBOX_DIAG)
        {
            const auto &accesses = dsp->host_accesses;
            std::fprintf(stderr, "[dsp-census] %s CPU accesses through the APU's window (reads/writes): X %llu/%llu, MIXBUF %llu/%llu, "
                                "Y %llu/%llu, P %llu/%llu (%.0f a second)\n", dsp == &apu.gp ? "GP" : "EP",
                         static_cast<unsigned long long>(accesses[0]), static_cast<unsigned long long>(accesses[4]), static_cast<unsigned long long>(accesses[1]), static_cast<unsigned long long>(accesses[5]),
                         static_cast<unsigned long long>(accesses[2]), static_cast<unsigned long long>(accesses[6]), static_cast<unsigned long long>(accesses[3]), static_cast<unsigned long long>(accesses[7]),
                         static_cast<f64>(accesses[0] + accesses[1] + accesses[2] + accesses[3] + accesses[4] + accesses[5] + accesses[6] + accesses[7]) / seconds);
        }
        {
            std::string calls;
            for (u32 k = 0; k < s.helpers.size(); ++k) if (s.helpers[k]) {
                char t[64];
                std::snprintf(t, sizeof t, " %s %.0f/s", DSP56300::JIT::helper_names[k], static_cast<f64>(s.helpers[k]) / seconds);
                calls += t;
            }
            std::vector<std::pair<u32, u64>> words(s.data_words.begin(), s.data_words.end());
            std::sort(words.begin(), words.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            for (size_t n = 0; n < words.size() && n < 8; ++n) {
                char t[64];
                std::snprintf(t, sizeof t, " %c:%06x %.0f/s", words[n].first >> 24 ? 'Y' : 'X', words[n].first & 0xffffff,
                              static_cast<f64>(words[n].second) / seconds);
                calls += n ? t : std::string(", data words") + t;
            }
            if (!calls.empty()) std::fprintf(stderr, "[dsp-census] %s helper calls:%s\n", dsp == &apu.gp ? "GP" : "EP", calls.c_str());
            std::string codes;
            for (u32 k = 0; k < s.register_writes.size(); ++k) if (s.register_writes[k]) {
                char t[40];
                std::snprintf(t, sizeof t, " %u:%.0f/s", k, static_cast<f64>(s.register_writes[k]) / seconds);
                codes += t;
            }
            if (!codes.empty())
                std::fprintf(stderr, "[dsp-census] %s control register writes by code:%s\n", dsp == &apu.gp ? "GP" : "EP", codes.c_str());
            std::vector<std::pair<u64, u64>> srw(s.sr_writes.begin(), s.sr_writes.end());
            std::sort(srw.begin(), srw.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            for (size_t n = 0; n < srw.size() && n < 10; ++n)
                std::fprintf(stderr, "[dsp-census] %s SR write: word %06llx, SR bits 8-23 %04llx -> %04llx, %.0f/s\n",
                             dsp == &apu.gp ? "GP" : "EP", static_cast<unsigned long long>(srw[n].first >> 40),
                             static_cast<unsigned long long>((srw[n].first >> 20) & 0xffff), static_cast<unsigned long long>(srw[n].first & 0xffff),
                             static_cast<f64>(srw[n].second) / seconds);
            std::vector<std::pair<u64, u64>> mw(s.m_writes.begin(), s.m_writes.end());
            std::sort(mw.begin(), mw.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
            for (size_t n = 0; n < mw.size() && n < 12; ++n)
                std::fprintf(stderr, "[dsp-census] %s M write: word %06llx, M%llu = %06llx, %.0f/s\n", dsp == &apu.gp ? "GP" : "EP",
                             static_cast<unsigned long long>(mw[n].first >> 32), static_cast<unsigned long long>(((mw[n].first >> 24) & 0xff) - 32),
                             static_cast<unsigned long long>(mw[n].first & 0xffffff), static_cast<f64>(mw[n].second) / seconds);
        }
#endif
        std::string changes;
        u32 shown = 0;
        for (u32 s = 0; s < dsp->program_changes.size() && shown < 80; ++s) {
            const auto &change = dsp->program_changes[s];
            if (!change[0] && !change[1]) continue;
            char t[40];
            std::snprintf(t, sizeof t, " %u:%u/%u", s, change[0], change[1]);
            changes += t;
            ++shown;
        }
        if (!changes.empty())
            std::fprintf(stderr, "[dsp-census] %s program changes by guest second (s:words/regions set aside):%s\n",
                         dsp == &apu.gp ? "GP" : "EP", changes.c_str());
    }
}
}
