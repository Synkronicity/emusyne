#include "component/cpu/x86/native/mir/cold_exit_sharing.h"
#include "mir-gen.h"
#include <array>
#include <cstdint>
#include <cstdio>

int main() {
    unsigned checks = 0, failures = 0;
    for (unsigned opt = 0; opt != 4; ++opt) for (unsigned variant = 0; variant != 7; ++variant)
    for (bool sharing : {false, true}) {
        auto ctx = MIR_init();
        const auto module = MIR_new_module(ctx, "cold_exit_test");
        MIR_type_t result_type = MIR_T_I64;
        const auto function = MIR_new_func(ctx, "run", 1, &result_type, 3,
            MIR_T_P, "state", MIR_T_I64, "choice", MIR_T_I64, "seed");
        const auto cpu = MIR_reg(ctx, "state", function->u.func);
        const auto choice = MIR_reg(ctx, "choice", function->u.func);
        const auto seed = MIR_reg(ctx, "seed", function->u.func);
        const auto tmp = MIR_new_func_reg(ctx, function->u.func, MIR_T_I64, "tmp");
        const auto value = MIR_new_func_reg(ctx, function->u.func, MIR_T_I64, "value");
        const auto saved = MIR_new_func_reg(ctx, function->u.func, MIR_T_I64, "saved");
        const auto r = [&](MIR_reg_t reg) { return MIR_new_reg_op(ctx, reg); };
        const auto i = [&](int64_t imm) { return MIR_new_int_op(ctx, imm); };
        const auto m = [&](MIR_type_t type, int64_t offset) {
            return MIR_new_mem_op(ctx, type, offset, cpu, 0, 1);
        };
        const auto put = [&](MIR_insn_t insn) { MIR_append_insn(ctx, function, insn); };
        const auto emit = [&](MIR_insn_code_t code, std::initializer_list<MIR_op_t> operands) {
            std::vector<MIR_op_t> args(operands);
            auto insn = MIR_new_insn_arr(ctx, code, args.size(), args.data());
            put(insn); return insn;
        };
        const std::array<MIR_label_t,3> arms{MIR_new_label(ctx), MIR_new_label(ctx), MIR_new_label(ctx)};
        const auto leave = MIR_new_label(ctx);
        for (unsigned arm = 0; arm != arms.size(); ++arm)
            emit(MIR_BEQ, {MIR_new_label_op(ctx, arms[arm]), r(choice), i(arm)});
        emit(MIR_RET, {r(seed)}); // Ordinary hot path must not enter a shared cold tail.
        for (unsigned arm = 0; arm != arms.size(); ++arm) {
            put(arms[arm]);
            emit(MIR_ADD, {r(value), r(seed), i(10 * arm)});
            emit(MIR_MOV, {r(saved), r(value)}); // First of the 32-instruction suffix.
            for (unsigned n = 0; n != 14; ++n) {
                const int64_t delta = n + 1 + (arm == 2 && n == 13 ? 100 : 0) +
                    (variant == 5 && arm == 1 && n == 13 ? 200 : 0);
                emit(MIR_ADD, {r(value), r(value), i(delta)});
                auto destination = m(MIR_T_I64, 16 + 8 * n);
                if (arm == 1 && n == 7) {
                    if (variant == 1) destination.u.mem.code_marker = 1;
                    if (variant == 2) destination.u.mem.alias = 1;
                    if (variant == 6) destination.u.mem.nloc = 1;
                }
                emit(MIR_MOV, {destination, r(value)});
                if (arm == 1 && n == 7) {
                    if (variant == 3) emit(MIR_USE, {i(123456)}); // A semantic marker is a barrier.
                    if (variant == 4) put(MIR_new_label(ctx)); // Never merge across entry labels.
                }
            }
            emit(MIR_MOV, {r(tmp), i(1)});
            emit(MIR_MOV, {m(MIR_T_U8, 0), r(tmp)});
            emit(MIR_JMP, {MIR_new_label_op(ctx, leave)});
        }
        put(leave);
        emit(MIR_ADD, {r(tmp), r(value), r(saved)});
        emit(MIR_RET, {r(tmp)});
        if (sharing) {
            const auto folded = X86::native_ir::share_indexed_ci_exit_tails(
                ctx, function, leave, cpu, tmp, 0);
            ++checks;
            const bool expected = variant == 0;
            if (folded.groups != unsigned(expected) ||
                folded.incoming_exits != (expected ? 2u : 0u)) {
                std::printf("FAIL cold sharing opt=%u variant=%u groups=%zu incoming=%zu\n",
                    opt, variant, folded.groups, folded.incoming_exits);
                ++failures;
            }
            const auto again = X86::native_ir::share_indexed_ci_exit_tails(
                ctx, function, leave, cpu, tmp, 0);
            ++checks;
            if (again.groups) { std::puts("FAIL cold sharing is not idempotent"); ++failures; }
        }
        MIR_finish_func(ctx);
        MIR_finish_module(ctx);
        // The annotated negative fixtures test transformation boundaries only;
        // they intentionally carry synthetic backend-owned marker/alias IDs.
        if (variant == 0 || variant == 4 || variant == 5) {
            MIR_gen_init(ctx);
            MIR_gen_set_optimize_level(ctx, opt);
            MIR_load_module(ctx, module);
            MIR_link(ctx, MIR_set_gen_interface, nullptr);
            const auto fn = reinterpret_cast<uint64_t (*)(void *, uint64_t, uint64_t)>(
                function->addr);
            for (uint64_t branch = 0; branch != 4; ++branch)
            for (uint64_t input : {0ull, 17ull, 0x123456789abcdef0ull}) {
                std::array<uint64_t,32> actual{}, expected{};
                for (size_t n = 0; n < actual.size(); ++n)
                    actual[n] = expected[n] = 0xa5a5a5a5a5a5a500ull + n;
                uint64_t result = input;
                if (branch < 3) {
                    const auto initial = input + 10 * branch;
                    uint64_t accumulator = initial;
                    for (unsigned n = 0; n != 14; ++n) {
                        accumulator += n + 1 + (branch == 2 && n == 13 ? 100 : 0) +
                            (variant == 5 && branch == 1 && n == 13 ? 200 : 0);
                        expected[n + 2] = accumulator;
                    }
                    reinterpret_cast<uint8_t *>(expected.data())[0] = 1;
                    result = accumulator + initial;
                }
                ++checks;
                if (fn(actual.data(), branch, input) != result || actual != expected) {
                    std::printf("FAIL cold sharing execution opt=%u variant=%u shared=%u arm=%llu\n",
                        opt, variant, sharing, static_cast<unsigned long long>(branch));
                    ++failures;
                }
            }
            MIR_gen_finish(ctx);
        }
        MIR_finish(ctx);
    }
    std::printf("x86 cold exit sharing: %u checks, %u failed\n", checks, failures);
    return failures != 0;
}
