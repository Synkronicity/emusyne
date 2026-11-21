#include "jit.h"
#include "helpers/console_diagnostics.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "helpers/test_env.h"

namespace DSP56300 {
namespace {
using namespace JIT;
constexpr u32 sr_lf = 1u << 15, sr_fv = 1u << 16, omr_sen = 1u << 20, omr_xys = 1u << 16;

struct environment_settings { bool enabled{}, check{}, census{}, async{}; };
const environment_settings &environment() {
    static const environment_settings settings = [] {
        environment_settings s;
        const auto flag = [](const char *name) {
        const char *v = test_env(name);
        return v && *v && std::strcmp(v, "0") != 0;
    };
        const char *jit = test_env("EMUSYNE_DSP_JIT");
        s.enabled = !(jit && std::strcmp(jit, "0") == 0);
        s.check = flag("EMUSYNE_DSP_JIT_CHECK");
        s.census = flag("EMUSYNE_DSP_JIT_CENSUS");
        const char *async = test_env("EMUSYNE_DSP_JIT_ASYNC");
        s.async = !(async && std::strcmp(async, "0") == 0);
        return s;
    }();
    return settings;
}

mode current_mode(const core &dsp) {
    const auto &cpu = dsp.cpu;
    mode m;
    m.sr_high = cpu.sr & 0xffff00;
    m.omr_bits = cpu.omr & (omr_sen | omr_xys);
    m.la = (cpu.sr & sr_lf) ? cpu.la : 0;
    m.m = cpu.m;
    return m;
}

bool matches(const core &dsp, const entry &candidate) {
    const auto &cpu = dsp.cpu;
    if (candidate.rep_resume != (cpu.repeat_left != 0) || (candidate.rep_resume && candidate.rep_word != cpu.repeat_opcode)) return false;
    if (candidate.vector != cpu.vector_left) return false;
    if ((cpu.sr & 0xffff00) != candidate.key.sr_high || (cpu.omr & (omr_sen | omr_xys)) != candidate.key.omr_bits) return false;
    if ((cpu.sr & sr_lf) && cpu.la != candidate.key.la) return false;
    for (u32 k = 0; k < 8; k += 2)
        if ((static_cast<u64>(cpu.m[k]) | static_cast<u64>(cpu.m[k + 1]) << 32) != (static_cast<u64>(candidate.key.m[k]) | static_cast<u64>(candidate.key.m[k + 1]) << 32)) return false;
    if (candidate.stack.empty()) return true;
    if (cpu.omr & omr_sen) { if (cpu.sc < candidate.on_chip) return false; }
    else if ((cpu.sp & 15) < candidate.on_chip) return false;
    for (const auto &check : candidate.stack) {
        const auto &slot = cpu.stack[(cpu.sp - check.depth) & 15];
        if (check.check_ssh && slot.ssh != check.ssh) return false;
        if ((slot.ssl & check.ssl_mask) != check.ssl) return false;
    }
    return true;
}

void rebuild_code_words(core &dsp, state &jit) {
    dsp.jit_code.reset();
    for (const auto &r : jit.regions) if (r->valid) for (u32 w : r->words) if (w < 0x1000) dsp.jit_code.set(w);
}

bool table_entry(const entry &candidate) { return candidate.stack.empty() && !candidate.rep_resume && !candidate.vector && candidate.pc < 0x2000; }

bool same_request(const request &a, const request &b) {
    return a.pc == b.pc && a.key == b.key && a.loop_top == b.loop_top && a.rep_resume == b.rep_resume && a.rep_word == b.rep_word &&
           a.vector == b.vector;
}

void add_entries(state &jit, region &r) {
    for (const auto &e : r.entries) {
        jit.at[e->pc & 0x1fff].push_back(e.get());
        if (!table_entry(*e)) continue;
        auto &slot = jit.table_for(e->key).slots[e->pc];
        if (slot.code == jit.return_stub) slot = {r.code, static_cast<i64>(e->index)};
    }
}

void remove_entries(state &jit, region &r) {
    for (const auto &e : r.entries) {
        if (jit.last[e->pc & 0x1fff] == e.get()) jit.last[e->pc & 0x1fff] = nullptr;
        auto &list = jit.at[e->pc & 0x1fff];
        list.erase(std::remove(list.begin(), list.end(), e.get()), list.end());
        if (!table_entry(*e)) continue;
        auto &slot = jit.table_for(e->key).slots[e->pc];
        if (slot.code != r.code || slot.entry != static_cast<i64>(e->index)) continue;
        slot = {jit.return_stub, 0};
        for (entry *other : list)
            if (table_entry(*other) && other->key == e->key) {
                slot = {other->owner->code, static_cast<i64>(other->index)};
                break;
            }
    }
}

void load_shadow(core &shadow, const core &dsp) {
    shadow.cpu = dsp.cpu;
    shadow.x = dsp.x;
    shadow.y = dsp.y;
    shadow.y_rom = dsp.y_rom;
    shadow.program = dsp.program;
    shadow.mix = dsp.mix;
    shadow.dma = dsp.dma;
    shadow.program_revision = dsp.program_revision;
    shadow.reset_control = dsp.reset_control;
}

template<class T> bool differ(const char *name, const T &a, const T &b, std::string &report) {
    if (a == b) return false;
    char t[160];
    std::snprintf(t, sizeof t, "  %s: jit %llx interpreter %llx\n", name, (unsigned long long)a, (unsigned long long)b);
    report += t;
    return true;
}

template<size_t N> bool differ_array(const char *name, const std::array<u32, N> &a, const std::array<u32, N> &b, std::string &report) {
    bool any = false;
    u32 shown = 0;
    for (size_t i = 0; i < N; ++i) if (a[i] != b[i]) {
        any = true;
        if (shown++ < 8) {
            char t[160];
            std::snprintf(t, sizeof t, "  %s[%zx]: jit %06x interpreter %06x\n", name, i, a[i], b[i]);
            report += t;
        }
    }
    return any;
}

std::string compare(const core &jit_core, const core &shadow) {
    std::string report;
    const auto &a = jit_core.cpu, &b = shadow.cpu;
    differ("pc", a.pc, b.pc, report);
    differ("sr", a.sr, b.sr, report);
    differ("omr", a.omr, b.omr, report);
    differ("sp", a.sp, b.sp, report);
    differ("sc", a.sc, b.sc, report);
    differ("sz", a.sz, b.sz, report);
    differ("ep", a.ep, b.ep, report);
    differ("vba", a.vba, b.vba, report);
    differ("la", a.la, b.la, report);
    differ("lc", a.lc, b.lc, report);
    for (u32 i = 0; i < 16; ++i) {
        char n[24];
        std::snprintf(n, sizeof n, "stack[%u].ssh", i);
        differ(n, a.stack[i].ssh, b.stack[i].ssh, report);
        std::snprintf(n, sizeof n, "stack[%u].ssl", i);
        differ(n, a.stack[i].ssl, b.stack[i].ssl, report);
    }
    differ("repeat_left", a.repeat_left, b.repeat_left, report);
    differ("repeat_pc", a.repeat_pc, b.repeat_pc, report);
    differ("repeat_opcode", a.repeat_opcode, b.repeat_opcode, report);
    differ("saved_lc", a.saved_lc, b.saved_lc, report);
    differ("pending_exceptions", static_cast<u32>(a.pending_exceptions), static_cast<u32>(b.pending_exceptions), report);
    differ("vector_pc", a.vector_pc, b.vector_pc, report);
    differ("vector_left", a.vector_left, b.vector_left, report);
    differ("resume_pc", a.resume_pc, b.resume_pc, report);
    differ("illegal_pc", a.illegal_pc, b.illegal_pc, report);
    for (u32 i = 0; i < 4; ++i) {
        char n[24];
        std::snprintf(n, sizeof n, "exceptions_taken[%u]", i);
        differ(n, a.exceptions_taken[i], b.exceptions_taken[i], report);
    }
    static const char *const data_names[] = {"x0", "x1", "y0", "y1"};
    for (u32 i = 0; i < 4; ++i) differ(data_names[i], a.data[i], b.data[i], report);
    for (u32 i = 0; i < 8; ++i) {
        char n[8];
        std::snprintf(n, sizeof n, "r%u", i);
        differ(n, a.r[i], b.r[i], report);
        std::snprintf(n, sizeof n, "n%u", i);
        differ(n, a.n[i], b.n[i], report);
        std::snprintf(n, sizeof n, "m%u", i);
        differ(n, a.m[i], b.m[i], report);
    }
    differ("a", a.accumulator[0], b.accumulator[0], report);
    differ("b", a.accumulator[1], b.accumulator[1], report);
    differ("peripheral_status", a.peripheral_status, b.peripheral_status, report);
    for (u32 i = 0; i < 3; ++i) {
        char n[32];
        std::snprintf(n, sizeof n, "processor_control[%u]", i);
        differ(n, a.processor_control[i], b.processor_control[i], report);
    }
    differ("encoder_control_ca", a.encoder_control_ca, b.encoder_control_ca, report);
    differ("instructions", a.instructions, b.instructions, report);
    differ("frame_wait", static_cast<u32>(a.frame_wait), static_cast<u32>(b.frame_wait), report);
    differ("halted", static_cast<u32>(a.halted), static_cast<u32>(b.halted), report);
    differ("stopped", static_cast<u32>(a.stopped), static_cast<u32>(b.stopped), report);
    differ("fault_word", a.fault_word, b.fault_word, report);
    differ_array("x", jit_core.x, shadow.x, report);
    differ_array("y", jit_core.y, shadow.y, report);
    differ_array("p", jit_core.program, shadow.program, report);
    differ_array("mix", jit_core.mix, shadow.mix, report);
    const auto &da = jit_core.dma, &db = shadow.dma;
    differ("dma.next", da.next, db.next, report);
    differ("dma.start", da.start, db.start, report);
    differ("dma.control", da.control, db.control, report);
    differ("dma.configuration", da.configuration, db.configuration, report);
    differ("dma.pending", static_cast<u32>(da.pending), static_cast<u32>(db.pending), report);
    differ("dma.starts", static_cast<u32>(da.starts), static_cast<u32>(db.starts), report);
    differ("dma.in_flight", static_cast<u32>(da.in_flight), static_cast<u32>(db.in_flight), report);
    differ("dma.done_at", da.done_at, db.done_at, report);
    return report;
}

void listing(const core &dsp, u32 from, u32 count) {
    for (u32 pc = from, n = 0; n < count; ++n) {
        u32 word = 0;
        if (!dsp.read_program(pc, word)) break;
        instruction ins;
        core::fault why{};
        const bool ok = dsp.decode(pc, word, false, ins, why);
        std::fprintf(stderr, "    %04x %06x  %s\n", pc, word, ok ? disassemble(ins, pc).c_str() : "(undecodable)");
        pc += ok ? ins.words : 1;
    }
}
}

namespace JIT {
void configure(core &dsp, const char *name) {
    const auto &s = environment();
    if (!s.enabled) {
        dsp.jit.reset();
        std::fprintf(stderr, "[dsp-jit] %s: off (EMUSYNE_DSP_JIT=0), the interpreter runs the code\n", name);
        return;
    }
    auto jit = std::make_shared<state>();
    jit->enabled = true;
    jit->check = s.check;
    jit->census = s.census;
    jit->async = s.async;
    dsp.jit = jit;
    start_background(dsp, *jit);
    if (console_diagnostics)
        std::fprintf(stderr, "[dsp-jit] %s: on, code compiles %s%s\n", name,
            jit->async ? "on its own thread while the interpreter runs it" : "where it is first met",
            s.check ? ", every run checked against the interpreter" : "");
}
}

namespace JIT {
dispatch_table &state::table_for(const mode &key) {
    std::lock_guard held(tables_lock);
    for (auto &t : tables) if (t->key == key) return *t;
    auto t = std::make_unique<dispatch_table>();
    t->key = key;
    t->slots.fill({return_stub, 0});
    tables.push_back(std::move(t));
    return *tables.back();
}

void report_regions(const core &dsp, const char *name, u32 top) {
    if (!dsp.jit) return;
    std::vector<const region *> order;
    u64 total = 0;
    for (const auto &r : dsp.jit->regions) {
        order.push_back(r.get());
        total += r->ran;
    }
    if (!total) return;
    std::sort(order.begin(), order.end(), [](const region *a, const region *b) { return a->ran > b->ran; });
    for (u32 n = 0; n < top && n < order.size() && order[n]->ran; ++n) {
        const region &r = *order[n];
        std::fprintf(stderr, "[dsp-census] %s region %04x: %.1f%% of instructions, %llu runs (%.1f each), %u instructions "
                            "in %u blocks, %zu entries%s\n", name, r.pc, 100.0 * static_cast<f64>(r.ran) / static_cast<f64>(total),
                     static_cast<unsigned long long>(r.runs), r.runs ? static_cast<f64>(r.ran) / static_cast<f64>(r.runs) : 0.0, r.instructions, r.blocks,
                     r.entries.size(), r.valid ? "" : " (set aside)");
    }
}

void report_profile(const core &dsp, const char *name, u32 top) {
    if (!dsp.jit) return;
    struct row { const region *r; u32 block; u64 instructions; u32 bytes; };
    std::vector<row> rows;
    u64 total = 0;
    for (const auto &r : dsp.jit->regions) {
        const auto &p = r->profile;
        if (p.empty() || !r->machine) continue;
        std::vector<u32> starts;
        for (const auto &b : p) if (b.offset != ~0u) starts.push_back(b.offset);
        std::sort(starts.begin(), starts.end());
        for (u32 b = 0; b < p.size(); ++b) {
            const u64 n = p[b].passes * p[b].instructions;
            total += n;
            if (!n || p[b].offset == ~0u) continue;
            const auto next = std::upper_bound(starts.begin(), starts.end(), p[b].offset);
            const u32 end = next == starts.end() ? static_cast<u32>(r->machine_bytes) : *next;
            rows.push_back({r.get(), b, n, end - p[b].offset});
        }
    }
    if (!total) return;
    std::sort(rows.begin(), rows.end(), [](const row &a, const row &b) { return a.instructions > b.instructions; });
    for (u32 k = 0; k < top && k < rows.size(); ++k) {
        const row &w = rows[k];
        const auto &b = w.r->profile[w.block];
        std::fprintf(stderr, "[dsp-profile] %s %5.1f%% region %04x block %u at %04x: %u instructions, %llu passes, %u bytes "
                            "(%.1f a DSP instruction)\n", name, 100.0 * static_cast<f64>(w.instructions) / static_cast<f64>(total), w.r->pc, w.block, b.pc,
                     b.instructions, static_cast<unsigned long long>(b.passes), w.bytes, static_cast<f64>(w.bytes) / b.instructions);
    }
    const char *n = std::getenv("EMUSYNE_DSP_PROFILE_CODE");
    const u32 shown = n ? static_cast<u32>(std::strtoul(n, nullptr, 10)) : 6;
    for (u32 k = 0; k < shown && k < rows.size(); ++k) {
        const row &w = rows[k];
        const auto &b = w.r->profile[w.block];
        std::fprintf(stderr, "[dsp-profile] %s block %04x/%u (%04x):\n", name, w.r->pc, w.block, b.pc);
        listing(dsp, b.pc, b.instructions);
        std::fprintf(stderr, "[dsp-profile] %s code %04x/%u:", name, w.r->pc, w.block);
        const auto *code = reinterpret_cast<const u8 *>(w.r->machine + b.offset);
        for (u32 i = 0; i < w.bytes; ++i) std::fprintf(stderr, " %02x", code[i]);
        std::fprintf(stderr, "\n");
    }
}

void reset(core &dsp) {
    if (!dsp.jit) return;
    auto fresh = std::make_shared<state>();
    fresh->enabled = dsp.jit->enabled;
    fresh->check = dsp.jit->check;
    fresh->census = dsp.jit->census;
    fresh->async = dsp.jit->async;
    fresh->abort_on_mismatch = dsp.jit->abort_on_mismatch;
    dsp.jit = std::move(fresh);
    start_background(dsp, *dsp.jit);
}

void enable(core &dsp, bool check, bool abort_on_mismatch) {
    auto jit = std::make_shared<state>();
    jit->enabled = true;
    jit->check = check;
    jit->abort_on_mismatch = abort_on_mismatch;
    dsp.jit = jit;
}
}

template<bool check, bool census>
bool core::jit_run(u64 budget, u64 &executed, u32 &reason) {
    auto &jit_state = *jit;
    // A fast interrupt fetches its vector words with PC frozen.
    const u32 pc = cpu.vector_left ? cpu.vector_pc : cpu.pc;
    if (pc >= 0x2000) return false;
    entry *last = jit_state.last[pc];
    if (!last || !matches(*this, *last)) {
        last = nullptr;
        for (entry *candidate : jit_state.at[pc]) if (matches(*this, *candidate)) {
            last = candidate;
            break;
        }
        if (!last) {
            ++jit_state.stats.misses;
            return false;
        }
        jit_state.last[pc] = last;
    }
    {
        if constexpr (check) {
            if (!jit_state.shadow) {
                jit_state.shadow = std::make_unique<core>(model);
                jit_state.shadow->encoder_rom = encoder_rom;
            }
            load_shadow(*jit_state.shadow, *this);
        }
        jit_exit = 0;
        const u64 began = census ? census_ticks() : 0;
        executed = jit_state.drive(this, std::min<u64>(budget, static_cast<u64>(1) << 40), last->owner->code, last->index);
        if constexpr (census) {
            code_tsc += census_ticks() - began;
            ++jit_state.stats.exit_whys[std::min<u32>(jit_why, 7)];
            if (jit_why == static_cast<u8>(exit_why::chainable)) {
                const auto &slot = jit_state.table_for(current_mode(*this)).slots[cpu.pc & 0x1fff];
                ++(slot.code == jit_state.return_stub ? jit_state.stats.chain_stub : jit_state.stats.chain_held);
            }
            jit_why = 0;
        }
        reason = jit_exit;
        ++jit_state.stats.entries_run;
        ++jit_state.stats.exits[std::min<u32>(reason, 2)];
        ++last->owner->runs;
        last->owner->ran += executed;
        retire_dma();
        if (reason != static_cast<u32>(exit::stopped) && cpu.pending_exceptions && !cpu.repeat_left && !cpu.vector_left && !cpu.halted)
            take_exception();
        if constexpr (check) {
            auto &shadow = *jit_state.shadow;
            const core::execution before = shadow.cpu;
            bool replay = true;
            std::array<u32, 16> trail{};
            u32 trail_n = 0;
            u64 replayed = 0;
            for (; replayed < executed && replay; ++replayed) {
                trail[trail_n++ % 16] = shadow.cpu.pc;
                replay = shadow.execute_one();
            }
            if (replay && reason == static_cast<u32>(exit::stopped)) replay = !shadow.execute_one();
            std::string report;
            if (!replay) {
                char t[200];
                std::snprintf(t, sizeof t, "  the interpreter stopped after %llu of %llu: fault %u at %04x word %06x\n",
                    static_cast<unsigned long long>(replayed ? replayed - 1 : 0), static_cast<unsigned long long>(executed), static_cast<u32>(shadow.cpu.stopped),
                    shadow.cpu.pc, shadow.cpu.fault_word);
                report = t;
            }
            report += compare(*this, shadow);
            if (!report.empty()) {
                std::fprintf(stderr, "[dsp-jit] MISMATCH %s region %04x entry %u (pc %04x) ran %llu, exit %u, budget %llu\n%s",
                    model == kind::general ? "GP" : "EP", last->owner->pc, last->index, pc, static_cast<unsigned long long>(executed), reason,
                    static_cast<unsigned long long>(budget), report.c_str());
                std::fprintf(stderr, "  entry state: pc %04x sr %06x omr %06x sp %x lc %x la %x a %014llx b %014llx x %06x:%06x y %06x:%06x\n",
                    before.pc, before.sr, before.omr, before.sp, before.lc, before.la, static_cast<unsigned long long>(before.accumulator[0]),
                    static_cast<unsigned long long>(before.accumulator[1]), before.data[1], before.data[0], before.data[3], before.data[2]);
                std::fprintf(stderr, "  the interpreter's last PCs:");
                for (u32 k = trail_n > 16 ? trail_n - 16 : 0; k < trail_n; ++k) std::fprintf(stderr, " %04x", trail[k % 16]);
                std::fprintf(stderr, "\n  code from the entry:\n");
                listing(*this, pc, 24);
                if (jit_state.abort_on_mismatch) std::abort();
                ++jit_state.mismatches;
                cpu = shadow.cpu;
                x = shadow.x;
                y = shadow.y;
                program = shadow.program;
                mix = shadow.mix;
                dma = shadow.dma;
                program_revision = shadow.program_revision;
            }
        }
        return true;
    }
}

template bool core::jit_run<false, false>(u64, u64 &, u32 &);
template bool core::jit_run<false, true>(u64, u64 &, u32 &);
template bool core::jit_run<true, false>(u64, u64 &, u32 &);
template bool core::jit_run<true, true>(u64, u64 &, u32 &);
bool core::jit_compile_now(u32 pc) {
    auto &jit_state = *jit;
    const u32 vector = cpu.vector_left;
    if (vector) pc = cpu.vector_pc;
    if (pc >= 0x2000) return false;
    const mode key = current_mode(*this);
    const bool resume = cpu.repeat_left != 0;
    const u32 word = resume ? cpu.repeat_opcode : 0;
    for (const auto &q : jit_state.failed[pc & 0x1fff])
        if (q.key == key && q.rep_resume == resume && q.rep_word == word && q.vector == vector) return false;
    const request q{pc, key, (cpu.sr & sr_lf) ? cpu.stack[cpu.sp & 15].ssh : 0, resume, word, vector};
    if (jit_state.async) {
        jit_frame_start();
        if (jit_state.pending.empty()) {
            jit_state.queue.push_back(q);
            jit_frame_start();
        }
        return !jit_state.pending.empty();
    }
    jit_state.queue.push_back(q);
    jit_frame_start();
    return false;
}

void core::jit_frame_start() {
    auto &jit_state = *jit;
    flush_if_full(*this, jit_state);
    bool changed = false;
    if (jit_state.checked_revision != program_revision) {
        jit_state.checked_revision = program_revision;
        for (auto &r : jit_state.regions) if (!r->valid && !r->retired && hash_words(*this, r->words) == r->hash) {
            r->valid = true;
            add_entries(jit_state, *r);
            changed = true;
            ++jit_state.stats.revived;
        }
    }
    const auto install = [&](std::unique_ptr<region> r) {
        ++jit_state.stats.regions;
        add_window_code(*r);
        add_entries(jit_state, *r);
        jit_state.regions.push_back(std::move(r));
        changed = true;
    };
    if (jit_state.async) {
        for (auto &result : take_finished(jit_state)) {
            jit_state.pending.erase(std::remove_if(jit_state.pending.begin(), jit_state.pending.end(),
                                           [&](const request &p) { return same_request(p, result.wanted); }), jit_state.pending.end());
            jit_state.stats.compile_ns += result.ns;
            jit_state.stats.background_ns += result.ns;
            if (!result.compiled) {
                if (result.revision == program_revision) {
                    ++jit_state.stats.failed;
                    jit_state.failed[result.wanted.pc & 0x1fff].push_back(result.wanted);
                }
                continue;
            }
            if (result.fell_back) ++jit_state.stats.window_fallbacks;
            if (hash_words(*this, result.compiled->words) != result.compiled->hash) {
                ++jit_state.stats.stale;
                ++jit_state.stats.regions;
                add_window_code(*result.compiled);
                result.compiled->valid = false;
                jit_state.regions.push_back(std::move(result.compiled));
                jit_state.checked_revision = ~0ull;
                continue;
            }
            install(std::move(result.compiled));
        }
    }
    for (const auto &q : jit_state.queue) {
        bool covered = false;
        for (entry *e : jit_state.at[q.pc & 0x1fff])
            if (e->key == q.key && e->stack.empty() && e->rep_resume == q.rep_resume && e->rep_word == q.rep_word && e->vector == q.vector)
                covered = true;
        if (covered) continue;
        if (jit_state.async) {
            jit_state.pending.push_back(q);
            submit(*this, jit_state, q);
            continue;
        }
        prepare_context(*this, jit_state);
        const auto start = std::chrono::steady_clock::now();
        bool fell_back = false;
        auto r = JIT::compile(*this, jit_state, q, {jit_state.ctx, &jit_state.names}, window_ready(*this), fell_back);
        jit_state.stats.compile_ns += static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
        if (fell_back) ++jit_state.stats.window_fallbacks;
        if (!r) {
            ++jit_state.stats.failed;
            jit_state.failed[q.pc & 0x1fff].push_back(q);
            continue;
        }
        install(std::move(r));
    }
    jit_state.queue.clear();
    if (changed) rebuild_code_words(*this, jit_state);
}

void core::jit_program_words_changed() {
    auto &jit_state = *jit;
    jit_state.checked_revision = ~0ull;
    bool any = false;
    for (auto &r : jit_state.regions) {
        if (!r->valid || std::none_of(r->words.begin(), r->words.end(), [&](u32 w) { return w < 0x1000 && jit_changed.test(w); })) continue;
        r->valid = false;
        remove_entries(jit_state, *r);
        any = true;
        ++jit_state.stats.invalidations;
    }
    jit_changed.reset();
    if (any) rebuild_code_words(*this, jit_state);
    jit_state.program_changed = true;
}

void core::jit_mark_checked(u32 pc) {
    auto &jit_state = *jit;
    jit_state.checked_sites[pc & 0x1fff].store(true, std::memory_order_relaxed);
    bool any = false;
    for (auto &r : jit_state.regions) {
        if (r->retired || std::find(r->words.begin(), r->words.end(), pc) == r->words.end()) continue;
        if (r->valid) {
            r->valid = false;
            remove_entries(jit_state, *r);
            any = true;
        }
        r->retired = true;
        ++jit_state.stats.invalidations;
    }
    if (any) rebuild_code_words(*this, jit_state);
}

void core::jit_program_changed(u32 address) {
    auto &jit_state = *jit;
    jit_state.checked_revision = ~0ull;
    bool any = false;
    u32 set_aside = 0;
    for (auto &r : jit_state.regions) {
        if (!r->valid) continue;
        if (address < 0x1000 && std::find(r->words.begin(), r->words.end(), address) == r->words.end()) continue;
        r->valid = false;
        remove_entries(jit_state, *r);
        any = true;
        ++jit_state.stats.invalidations;
        ++set_aside;
    }
    if (set_aside) note_program_change(0, set_aside);
    if (address >= 0x1000) {
        jit_state.queue.clear();
        for (auto &list : jit_state.failed) list.clear();
    }
    if (any) rebuild_code_words(*this, jit_state);
    jit_state.program_changed = true;
}
}

namespace DSP56300::JIT {
#if defined(XBOX_DIAG)
const char *const helper_names[15]{"read_peripheral", "write_peripheral", "push", "read_register", "write_register", "loop_step", "pull", "rti", "read_data", "write_data", "read_program", "write_program", "reset_peripherals", "end_loop", "spin"};
#endif
namespace {
#if defined(XBOX_DIAG)
void count_helper(core *dsp, u32 helper) { ++dsp->jit->stats.helpers[helper]; }
#else
void count_helper(core *, u32) {}
#endif
}

extern "C" {
u64 dsp56300_jit_read_peripheral(core *dsp, u64 address, u64 instructions) {
    count_helper(dsp, 0);
    dsp->cpu.instructions = instructions;
    dsp->retire_dma();
    u32 value;
    if (!dsp->read_data(false, static_cast<u32>(address), value)) return helper_failed;
    return value;
}

u64 dsp56300_jit_write_peripheral(core *dsp, u64 address, u64 value, u64 instructions, u64 word) {
    count_helper(dsp, 1);
    dsp->cpu.instructions = instructions;
    dsp->retire_dma();
    const u64 starts = dsp->dma.starts;
    if (!dsp->write_data(false, static_cast<u32>(address), static_cast<u32>(value))) {
        dsp->cpu.stopped = core::fault::data_address;
        dsp->cpu.fault_word = static_cast<u32>(word) & 0xffffff;
        return helper_stopped;
    }
    return dsp->dma.starts != starts || dsp->cpu.frame_wait ? helper_exit_after : helper_ok;
}

u64 dsp56300_jit_push(core *dsp, u64 ssh, u64 ssl, u64 word) {
    count_helper(dsp, 2);
    core::fault why = core::fault::none;
    if (!dsp->push_entry(static_cast<u32>(ssh), static_cast<u32>(ssl), why)) {
        dsp->cpu.stopped = why;
        dsp->cpu.fault_word = static_cast<u32>(word) & 0xffffff;
        return helper_stopped;
    }
    return dsp->cpu.pending_exceptions ? helper_exit_after : helper_ok;
}

u64 dsp56300_jit_read_register(core *dsp, u64 code, u64 word) {
    count_helper(dsp, 3);
    core::fault why = core::fault::none;
    u32 value = 0;
    if (!dsp->jit_read_register(static_cast<u32>(code), value, why)) {
        dsp->cpu.stopped = why;
        dsp->cpu.fault_word = static_cast<u32>(word) & 0xffffff;
        return helper_stopped << 32;
    }
    return (static_cast<u64>(dsp->cpu.pending_exceptions ? helper_exit_after : helper_ok) << 32) | (value & 0xffffff);
}

u64 dsp56300_jit_write_register(core *dsp, u64 code, u64 value, u64 word) {
    count_helper(dsp, 4);
#if defined(XBOX_DIAG)
    ++dsp->jit->stats.register_writes[code & 63];
    const u32 sr_before = dsp->cpu.sr;
#endif
    core::fault why = core::fault::none;
    const bool written = dsp->jit_write_register(static_cast<u32>(code), static_cast<u32>(value), why);
#if defined(XBOX_DIAG)
    if (code == 57) ++dsp->jit->stats.sr_writes[(static_cast<u64>(word & 0xffffff) << 40) | (static_cast<u64>((sr_before >> 8) & 0xffff) << 20) | ((dsp->cpu.sr >> 8) & 0xffff)];
    if (code >= 32 && code < 40) ++dsp->jit->stats.m_writes[(static_cast<u64>(word & 0xffffff) << 32) | (static_cast<u64>(code) << 24) | (value & 0xffffff)];
#endif
    if (!written) {
        dsp->cpu.stopped = why;
        dsp->cpu.fault_word = static_cast<u32>(word) & 0xffffff;
        return helper_stopped;
    }
    return dsp->cpu.pending_exceptions ? helper_exit_after : helper_ok;
}

u64 dsp56300_jit_loop_step(core *dsp, u64 fall_through, u64 word) {
    count_helper(dsp, 5);
    auto &cpu = dsp->cpu;
    u32 next = static_cast<u32>(fall_through) & 0xffffff;
    if ((cpu.sr & sr_lf) && !cpu.repeat_left && next == ((cpu.la + 1) & 0xffffff)) {
        const u32 lc_mask = (cpu.sr & (1u << 13)) ? 0xffff : 0xffffff; // SC: 16-bit LC
        if (cpu.sr & sr_fv) {
            cpu.lc = (cpu.lc - 1) & lc_mask;
            next = cpu.stack[cpu.sp & 15].ssh;
        } else if ((cpu.lc & lc_mask) == 1) {
            core::fault why = core::fault::none;
            if (!dsp->end_loop(why)) {
                cpu.stopped = why;
                cpu.fault_word = static_cast<u32>(word) & 0xffffff;
                return helper_stopped << 32;
            }
        } else {
            cpu.lc = (cpu.lc - 1) & lc_mask;
            next = cpu.stack[cpu.sp & 15].ssh;
        }
    }
    return next & 0xffffff;
}

u64 dsp56300_jit_return_step(core *dsp, u64 next, u64 word) {
    note_call_at_loop_end();
    return dsp56300_jit_loop_step(dsp, next, word);
}

u64 dsp56300_jit_pull(core *dsp, u64 word) {
    count_helper(dsp, 6);
    core::fault why = core::fault::none;
    u32 ssh = 0, ssl = 0;
    if (!dsp->pull_entry(ssh, ssl, why)) {
        dsp->cpu.stopped = why;
        dsp->cpu.fault_word = static_cast<u32>(word) & 0xffffff;
        return helper_stopped << 32;
    }
    return (static_cast<u64>(dsp->cpu.pending_exceptions ? helper_exit_after : helper_ok) << 32) | (ssh & 0xffffff);
}

u64 dsp56300_jit_rti(core *dsp, u64 word) {
    count_helper(dsp, 7);
    core::fault why = core::fault::none;
    u32 next = 0;
    if (!dsp->return_from_interrupt(next, why)) {
        dsp->cpu.stopped = why;
        dsp->cpu.fault_word = static_cast<u32>(word) & 0xffffff;
        return helper_stopped << 32;
    }
    return (static_cast<u64>(dsp->cpu.pending_exceptions ? helper_exit_after : helper_ok) << 32) | next;
}

u64 dsp56300_jit_read_data(core *dsp, u64 y, u64 address, u64 instructions, u64 word) {
    count_helper(dsp, 8);
#if defined(XBOX_DIAG)
    ++dsp->jit->stats.data_words[static_cast<u32>(address & 0xffffff) | (y ? 1u << 24 : 0u)];
#endif
    dsp->cpu.instructions = instructions;
    dsp->retire_dma();
    u32 value = 0;
    if (!dsp->read_data(y != 0, static_cast<u32>(address) & 0xffffff, value)) {
        dsp->cpu.stopped = core::fault::data_address;
        dsp->cpu.fault_word = static_cast<u32>(word) & 0xffffff;
        return helper_stopped << 32;
    }
    return value & 0xffffff;
}

u64 dsp56300_jit_write_data(core *dsp, u64 y, u64 address, u64 value, u64 instructions, u64 word) {
    count_helper(dsp, 9);
#if defined(XBOX_DIAG)
    ++dsp->jit->stats.data_words[static_cast<u32>(address & 0xffffff) | (y ? 1u << 24 : 0u)];
#endif
    dsp->cpu.instructions = instructions;
    dsp->retire_dma();
    const u64 starts = dsp->dma.starts;
    if (!dsp->write_data(y != 0, static_cast<u32>(address) & 0xffffff, static_cast<u32>(value))) {
        dsp->cpu.stopped = core::fault::data_address;
        dsp->cpu.fault_word = static_cast<u32>(word) & 0xffffff;
        return helper_stopped;
    }
    return dsp->dma.starts != starts || dsp->cpu.frame_wait ? helper_exit_after : helper_ok;
}

u64 dsp56300_jit_read_program(core *dsp, u64 address, u64 word) {
    count_helper(dsp, 10);
    u32 value = 0;
    if (!dsp->read_program(static_cast<u32>(address), value)) {
        dsp->cpu.stopped = core::fault::program_address;
        dsp->cpu.fault_word = static_cast<u32>(word) & 0xffffff;
        return helper_stopped << 32;
    }
    return value & 0xffffff;
}

u64 dsp56300_jit_write_program(core *dsp, u64 address, u64 value, u64 word) {
    count_helper(dsp, 11);
    auto &jit_state = *dsp->jit;
    jit_state.program_changed = false;
    if (!dsp->write_program(static_cast<u32>(address), static_cast<u32>(value))) {
        dsp->cpu.stopped = core::fault::program_address;
        dsp->cpu.fault_word = static_cast<u32>(word) & 0xffffff;
        return helper_stopped;
    }
    return jit_state.program_changed ? helper_exit_after : helper_ok;
}

__attribute__((noinline)) void dsp56300_jit_driver_frame() { asm volatile("" ::: "memory"); }

u64 dsp56300_jit_reset_peripherals(core *dsp, u64 instructions) {
    count_helper(dsp, 12);
    dsp->cpu.instructions = instructions;
    dsp->retire_dma();
    dsp->dma = core::dma_state{};
    return 0;
}

// The hardware loop's end: its count run out, ENDDO, BRK.
u64 dsp56300_jit_end_loop(core *dsp, u64 word) {
    count_helper(dsp, 13);
    core::fault why = core::fault::none;
    if (!dsp->end_loop(why)) {
        dsp->cpu.stopped = why;
        dsp->cpu.fault_word = static_cast<u32>(word) & 0xffffff;
        return helper_stopped;
    }
    return dsp->cpu.pending_exceptions ? helper_exit_after : helper_ok;
}

u64 dsp56300_jit_spin(core *dsp, u64 instructions, i64 left, u64 period) {
    count_helper(dsp, 14);
    const auto &dma = dsp->dma;
    if (left <= 0) return 0;
    u64 passes = static_cast<u64>(left) / period;
    if (dma.in_flight && !(dma.control & 8)) {
        if (instructions >= dma.done_at) return 0;
        passes = std::min(passes, (dma.done_at - instructions) / period);
    } else if (!dma.in_flight && dma.done_at + period > instructions) return 0;
    return passes * period;
}
}
}
