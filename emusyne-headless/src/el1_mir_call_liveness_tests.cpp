// Native MIR calls at EL1, checked against the interpreter and independent effects.
#include "el1_host.h"
#include "el1_code_memory.h"
#include "pc_el1.h"
#include "mir.h"
#include "mir-gen.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {
struct Config { unsigned kind, width, shape; };
struct Case {
    Config cfg;
    MIR_item_t native, interpreted;
};
struct Run { std::vector<Case> cases; MIR_context_t interpreter; unsigned checks{}, failures{}; };

std::string source(Config c, unsigned index) {
    std::ostringstream s;
    s << "m" << index << ": module\nobs_p: proto i64, p:ptr\n"
      << "observer: func i64, p:ptr\nlocal i64:sum, i64:i, i64:p, i64:value\n";
    if (c.kind == 2) s << "mov p, i64:(ptr)\n";
    else s << "mov p, ptr\n";
    s << "mov sum, 0\nmov i, 0\nloop: mov value, i64:(p)\n"
      << "add sum, sum, value\nadd p, p, 8\nadd i, i, 1\n"
      << "blt loop, i, " << c.width << "\nret sum\nendfunc\n"
      << "test: func i64, p:packet, i64:seed, i64:condition\n"
      << "local i64:localp, i64:arg, i64:value, i64:observed, i64:sum, i64:iteration, i64:base\n";
    if (c.kind != 4) s << "alloca localp, " << c.width * 8 << "\n";
    s << "mov sum, 0\nmov iteration, 0\nagain: add base, seed, iteration\n";
    for (unsigned i = 0; i < c.width; ++i) {
        s << "add value, base, " << i << "\nmov i64:" << i*8 << "(packet), value\n";
        if (c.kind != 4)
            s << "add value, base, " << 500+i << "\nmov i64:" << i*8 << "(localp), value\n";
    }
    if (c.kind == 1) s << "mov arg, localp\n";
    else if (c.kind == 2)
        s << "mov i64:" << c.width*8 << "(packet), localp\nadd arg, packet, " << c.width*8 << "\n";
    else if (c.kind == 3)
        s << "mov arg, packet\nbf external, condition\nmov arg, localp\nexternal:\n";
    else s << "mov arg, packet\n";
    s << "mov observed, 0\n";
    if (c.shape == 1) s << "bf skip, condition\n";
    s << "call obs_p, observer, observed, arg\nskip: add sum, sum, observed\n";
    for (unsigned i = 0; i < c.width; ++i) {
        s << "add value, base, " << 1000+i << "\nmov i64:" << i*8 << "(packet), value\n";
        if (c.kind != 4)
            s << "mov i64:" << i*8 << "(localp), value\n";
    }
    if (c.shape == 2)
        s << "add iteration, iteration, 1\nblt again, iteration, 3\n";
    s << "mov i64:" << c.width*8 << "(packet), 0\nret sum\nendfunc\nendmodule\n";
    return s.str();
}

MIR_item_t load(MIR_context_t ctx, const std::string &text) {
    MIR_scan_string(ctx, text.c_str());
    auto module = DLIST_TAIL(MIR_module_t, *MIR_get_module_list(ctx));
    MIR_load_module(ctx, module);
    return DLIST_TAIL(MIR_item_t, module->items);
}

int payload(void *opaque) {
    auto &run = *static_cast<Run *>(opaque);
    unsigned long level{};
    asm volatile("mrs %0, CurrentEL" : "=r"(level));
    if (level != 4) return 1;
    for (const auto &test : run.cases) {
        const auto c = test.cfg;
        for (uint64_t seed : {0ull, 1ull, 127ull, 65535ull, 0x123456789ull})
            for (unsigned condition = 0; condition < 2; ++condition) {
                std::array<uint64_t, 132> actual{}, expected{};
                actual.fill(0xdeadbeef); expected = actual;
                uint64_t result = 0;
                const unsigned loops = c.shape == 2 ? 3 : 1;
                for (unsigned n = 0; n < loops; ++n) {
                    if (c.shape != 1 || condition) {
                        const auto local = c.kind == 1 || c.kind == 2 || (c.kind == 3 && condition);
                        for (unsigned i = 0; i < c.width; ++i)
                            result += seed + n + i + (local ? 500 : 0);
                    }
                    for (unsigned i = 0; i < c.width; ++i) expected[i] = seed + n + 1000 + i;
                }
                expected[c.width] = 0;
                const auto observed = reinterpret_cast<uint64_t (*)(uint64_t *, uint64_t, uint64_t)>(test.native->addr)
                    (actual.data(), seed, condition);
                // Interpretation happens here too; all executable MIR thunks use the EL1 allocator.
                std::array<uint64_t, 132> oracle;
                oracle.fill(0xdeadbeef);
                MIR_val_t args[3]{}, answer{};
                args[0].u = reinterpret_cast<uintptr_t>(oracle.data());
                args[1].u = seed; args[2].u = condition;
                MIR_interp_arr(run.interpreter, test.interpreted, &answer, 3, args);
                ++run.checks;
                if (actual != expected || oracle != expected || observed != result || answer.u != result) {
                    ++run.failures;
                    if (run.failures < 9)
                        std::fprintf(stderr, "call liveness mismatch kind=%u width=%u shape=%u seed=%llu cond=%u native=%llu interp=%llu expected=%llu\n",
                            c.kind, c.width, c.shape, seed, condition, observed, answer.u, result);
                }
            }
    }
    return run.failures ? 1 : 0;
}

bool unexpected_fault(void *, uint64_t, uint64_t, el1::fault_context &) { return false; }
}

int main() {
    if (!el1::prepare_pc_memory()) return 2;
    const el1::resident_memory_backend backend{nullptr, unexpected_fault};
    if (!el1::set_resident_memory_backend(&backend)) return 2;
    int result = 0;
    std::thread worker([&] {
        for (unsigned opt = 0; opt < 4 && !result; ++opt) {
            auto ctx = MIR_init2(nullptr, el1::code_memory::allocator());
            Run run{{}, MIR_init2(nullptr, el1::code_memory::allocator())};
            // Deliberately shrink and grow location sets within one generator context.
            for (unsigned width : {130, 1, 65})
                for (unsigned kind = 0; kind < 5; ++kind)
                    for (unsigned shape = 0; shape < 3; ++shape) {
                        Config c{kind, width, shape};
                        auto text = source(c, static_cast<unsigned>(run.cases.size()));
                        run.cases.push_back({c, load(ctx, text), load(run.interpreter, text)});
                    }
            MIR_link(run.interpreter, MIR_set_interp_interface, nullptr);
            MIR_gen_init(ctx);
            MIR_gen_set_optimize_level(ctx, opt);
            MIR_link(ctx, MIR_set_gen_interface, nullptr);
            result = el1::enter(payload, &run);
            std::printf("EL1 MIR call liveness: opt=%u checks=%u failures=%u result=%d\n",
                        opt, run.checks, run.failures, result);
            MIR_gen_finish(ctx); MIR_finish(ctx); MIR_finish(run.interpreter);
        }
        if (!el1::shutdown()) result = 3;
    });
    worker.join();
    return result;
}
