#pragma once
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>
#include "component/cpu/sh4/jit/compiler.h"

// Invoked by --mir-selftest after its existing fixture is initialized. No second
// arithmetic oracle: execute the real, unfused interpreter instruction handlers.
static int mir_div_selftest(SH4::core &cpu, SH4::sh4_mir &jit,
                            SH4::sh4_mir_layout layout, u16 *ram, u32 va) {
    const auto saved_regs = cpu.regs;
    const auto saved_cycles = *cpu.tmu.master_cycles;
    const auto saved_acc = cpu.clk_acc, saved_retired = cpu.retired_instr;
    const auto saved_timing = jit.timing, saved_icount = jit.icount;
    const auto saved_scale = jit.clk_inv_q16;
    const bool saved_fold = jit.div_idioms;
    auto offset = [&](const void *p) { return static_cast<i64>(static_cast<const char *>(p) - reinterpret_cast<const char *>(&cpu)); };
    layout.clk_acc = offset(&cpu.clk_acc);
    layout.retired_instr = offset(&cpu.retired_instr);
    constexpr std::array<u32, 16> edges = {0, 1, 2, 3, 7, 0x7fff, 0x8000, 0xffff,
        0x10000, 0x7ffffffe, 0x7fffffff, 0x80000000, 0x80000001, 0xfffffffd, 0xfffffffe, 0xffffffff};
    u64 rng = 0x35c60dab0831fed7ull;
    auto random = [&]() { rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17; return static_cast<u32>(rng >> 16); };
    int failures = 0, cases = 0; u64 trials = 0;
    // unsigned, signed quotient prep, signed remainder prep (saved sign).
    // Rotate all working registers through low/high and the stack-register number.
    for (u32 form = 0; form < 3; form++) for (u32 rotate : {0u, 5u, 10u, 13u})
    for (u32 tail = 0; tail < 4; tail++) {
        const u32 lo = (1 + rotate) & 15, hi = (3 + rotate) & 15,
                  divisor = rotate, zero = (2 + rotate) & 15, sign = (4 + rotate) & 15;
        auto rr = [](u16 op, u32 n, u32 m) { return static_cast<u16>(op | (n << 8) | (m << 4)); };
        std::vector<u16> ops;
        if (!form) ops = {static_cast<u16>(0xe000 | (hi << 8)), 0x0019};
        else {
            ops = {static_cast<u16>(0xe000 | (zero << 8)), rr(0x2007, lo, zero)};
            if (form == 2) ops.push_back(static_cast<u16>(0x0029 | (sign << 8)));
            ops.push_back(rr(0x300a, hi, hi));
            ops.push_back(rr(0x300a, lo, zero));
            ops.push_back(rr(0x2007, hi, divisor));
        }
        const u32 prefix = static_cast<u32>(ops.size());
        for (u32 i = 0; i < 32; i++) {
            ops.push_back(static_cast<u16>(0x4024 | (lo << 8)));
            ops.push_back(rr(0x3004, hi, divisor));
        }
        if (tail == 1) { // quotient completion, then a T-dependent branch
            ops.push_back(static_cast<u16>(0x4024 | (lo << 8)));
            if (form) ops.push_back(rr(0x300e, lo, zero));
            ops.push_back(0x8902);
        } else if (tail == 2) { // remainder sign/correction setup consumes hi and SR
            if (form) {
                ops.push_back(rr(0x2007, hi, zero));
                ops.push_back(static_cast<u16>(0x0029 | (zero << 8)));
                ops.push_back(rr(0x2007, hi, divisor));
                ops.push_back(static_cast<u16>(0x4021 | (hi << 8)));
                ops.push_back(rr(0x3004, hi, divisor));
            } else ops.push_back(static_cast<u16>(0x0029 | (sign << 8)));
            ops.push_back(0x8b02);
        } else if (tail == 3) {
            ops.push_back(0x000b); ops.push_back(0x0009); // RTS; NOP delay slot
        }
        // Negative recognizer tests: truncation, mutation, unknown zero and alias.
        if (tail == 0) {
            std::array<u32, 16> known{};
            known.fill(0);
            for (u32 n = 0; n < ops.size() - 1; n++) {
                const auto m = SH4::match_div32(ops.data() + 1, n, 0xffff, known.data());
                if (m.count) failures++;
            }
            if (SH4::match_div32(ops.data() + 1, static_cast<u32>(ops.size() - 1), 0, known.data()).count) failures++;
            auto bad = ops; bad[prefix + 63] ^= 0x10;
            if (SH4::match_div32(bad.data() + 1, static_cast<u32>(bad.size() - 1), 0xffff, known.data()).count) failures++;
            bad = ops; bad[prefix] = static_cast<u16>(0x4024 | (hi << 8));
            if (SH4::match_div32(bad.data() + 1, static_cast<u32>(bad.size() - 1), 0xffff, known.data()).count) failures++;
        }
        std::copy(ops.begin(), ops.end(), ram);
        jit.timing = tail & 1;
        jit.clk_inv_q16 = tail == 0 ? 65536 : tail == 1 ? 49152 : 87381;
        jit.icount = 1;
        jit.div_idioms = false;
        auto plain = jit.compile_block(ram, static_cast<u32>(ops.size()), layout, va + static_cast<u32>(ops.size()) * 2);
        jit.div_idioms = true;
        auto fused = jit.compile_block(ram, static_cast<u32>(ops.size()), layout, va + static_cast<u32>(ops.size()) * 2);
        if (!plain || !fused || jit.last_div_idioms != 1) {
            printf("[mir-div] compile/fold FAIL form=%u rotate=%u tail=%u folds=%u\n", form, rotate, tail, jit.last_div_idioms);
            failures++; continue;
        }
        int bad = 0;
        for (u32 trial = 0; trial < edges.size()*edges.size() + 5000; trial++) {
            const u32 a = trial < edges.size()*edges.size() ? edges[trial / edges.size()] : random();
            const u32 d = trial < edges.size()*edges.size() ? edges[trial % edges.size()] : random();
            const u32 sr = random(); // preserve ALL unrelated bits, vary Q/M/T input too
            auto seed = [&]() {
                cpu.regs = saved_regs;
                for (u32 i = 0; i < 16; i++) cpu.regs.R[i] = 0x45670100u + i;
                cpu.regs.R[lo] = a; cpu.regs.R[divisor] = d;
                cpu.regs.PC = va; cpu.regs.SR.u = sr;
                cpu.regs.FPSCR.u = 0; cpu.update_decode_slice();
                *cpu.tmu.master_cycles = 1000; cpu.clk_acc = 0x1234; cpu.retired_instr = 99;
            };
            seed();
            for (u32 i = 0; i < ops.size() - (tail == 3 ? 1 : 0); i++) cpu.step_one();
            const auto reference = cpu.regs;
            seed(); SH4::sh4_jit_enter(plain, &cpu, nullptr);
            const auto plain_cycles = *cpu.tmu.master_cycles, plain_acc = cpu.clk_acc, plain_retired = cpu.retired_instr;
            const bool plain_ok = std::memcmp(&reference, &cpu.regs, sizeof(reference)) == 0;
            seed(); SH4::sh4_jit_enter(fused, &cpu, nullptr);
            const bool fused_ok = std::memcmp(&reference, &cpu.regs, sizeof(reference)) == 0;
            const bool cycles_ok = *cpu.tmu.master_cycles == plain_cycles && cpu.clk_acc == plain_acc && cpu.retired_instr == plain_retired;
            if (!plain_ok || !fused_ok || !cycles_ok) {
                if (bad++ < 2) printf("[mir-div] FAIL form=%u rotate=%u tail=%u a=%08x d=%08x SR=%08x refSR=%08x gotSR=%08x refLo=%08x gotLo=%08x refHi=%08x gotHi=%08x plain=%d fused=%d cycles=%d\n",
                    form, rotate, tail, a, d, sr, reference.SR.u, cpu.regs.SR.u,
                    reference.R[lo], cpu.regs.R[lo], reference.R[hi], cpu.regs.R[hi], plain_ok, fused_ok, cycles_ok);
            }
            trials++;
        }
        failures += bad; cases++;
    }
    // A fault immediately AFTER a folded idiom must observe all dirty registers
    // and T, and receive the ORIGINAL cell index/PC. This exercises the MMU emit
    // path with a deterministic translation-failure callback, not a real TLB.
    struct Fault { SH4::REGS regs{}; u32 address{}, pc{}, cell{}, calls{}; };
    static Fault fault;
    const auto saved_xlate = jit.xlate_rd;
    jit.xlate_rd = [](void *ptr, u32 address, u32 pc, u32 cell) -> u32 {
        auto &c = *static_cast<SH4::core *>(ptr);
        fault = {c.regs, address, pc, cell, fault.calls + 1};
        c.regs.PC = 0x0c001234;
        return 0;
    };
    std::vector<u16> fault_ops = {0xe300, 0x0019};
    for (u32 i = 0; i < 32; i++) { fault_ops.push_back(0x4124); fault_ops.push_back(0x3304); }
    fault_ops.push_back(0x6212); // MOV.L @R1,R2, deliberately fails translation
    std::copy(fault_ops.begin(), fault_ops.end(), ram);
    const auto n = static_cast<u32>(fault_ops.size());
    SH4::sh4_mir_link fault_link{};
    fault_link.start_pc = va; fault_link.blk_off = va & 0xffffff;
    jit.div_idioms = false;
    auto plain_fault = jit.compile_block(ram, n, layout, va + n*2, 0, &fault_link, true, true);
    jit.div_idioms = true;
    auto fused_fault = jit.compile_block(ram, n, layout, va + n*2, 0, &fault_link, true, true);
    if (!plain_fault || !fused_fault || jit.last_div_idioms != 1) failures++;
    else for (u32 i = 0; i < 5000; i++) {
        const u32 a = random(), d = i % 31 ? random() : 0, sr = random();
        auto seed = [&] {
            cpu.regs = saved_regs; cpu.regs.PC = va; cpu.regs.SR.u = sr;
            cpu.regs.R[0] = d; cpu.regs.R[1] = a; cpu.regs.R[3] = 0xabcdef01;
            *cpu.tmu.master_cycles = 1000; cpu.clk_acc = 0x1234; cpu.retired_instr = 99;
            fault.calls = 0;
        };
        seed(); SH4::sh4_jit_enter(plain_fault, &cpu, nullptr);
        const auto ref = fault;
        const auto out = cpu.regs;
        const auto cycles = *cpu.tmu.master_cycles, acc = cpu.clk_acc, retired = cpu.retired_instr;
        seed(); SH4::sh4_jit_enter(fused_fault, &cpu, nullptr);
        if (fault.calls != 1 || ref.calls != 1 || fault.pc != va + (n-1)*2 || fault.cell != n-1 ||
            fault.address != ref.address || std::memcmp(&ref.regs, &fault.regs, sizeof(ref.regs)) ||
            std::memcmp(&out, &cpu.regs, sizeof(out)) || *cpu.tmu.master_cycles != cycles ||
            cpu.clk_acc != acc || cpu.retired_instr != retired) {
            if (failures++ < 3) printf("[mir-div] post-idiom fault FAIL trial=%u pc=%08x cell=%u\n", i, fault.pc, fault.cell);
        }
    }
    jit.xlate_rd = saved_xlate;
    jit.div_idioms = saved_fold; jit.timing = saved_timing; jit.icount = saved_icount; jit.clk_inv_q16 = saved_scale;
    cpu.regs = saved_regs; cpu.update_decode_slice();
    *cpu.tmu.master_cycles = saved_cycles; cpu.clk_acc = saved_acc; cpu.retired_instr = saved_retired;
    printf("[mir-div] %d cases, %llu interpreter/unfused/fused trials + 5000 MMU fault trials, %d failures (cycles, scaling carry and retired counts compared)\n",
           cases, static_cast<unsigned long long>(trials), failures);
    return failures;
}
