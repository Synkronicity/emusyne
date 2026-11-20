#pragma once
#include "component/cpu/sh4/memory/access.h"
#include "component/cpu/sh4/jit/compiler.h"
#if !defined(_WIN32)
#include <sys/mman.h>

SH4_PRESERVE_NONE static void flat_test_end(SH4::core *, SH4::ins_t *) {}

// Exercise actual generated loads and CI handlers, not a second address formula.
// Sparse ordinary memory stands in for the flat aperture; only a few pages are touched.
static int sh4_flat_window_selftest(SH4::core &cpu, SH4::sh4_mir &jit,
                                  SH4::sh4_mir_layout layout) {
    constexpr size_t bytes = (size_t{1} << 32) + 16384;
    auto *window = static_cast<u8 *>(mmap(nullptr, bytes, PROT_READ | PROT_WRITE,
                                        MAP_PRIVATE | MAP_ANON, -1, 0));
    if (window == MAP_FAILED) { printf("[flat-window] reserve FAIL\n"); return 1; }
    const auto regs = cpu.regs;
    const auto cycles = *cpu.tmu.master_cycles;
    const auto old_base = cpu.mmu_win_base;
    const auto old_pc = cpu.cur_base_pc;
    const auto old_fault = cpu.mmu_fault_pc;
    const auto old_bail = cpu.mmu_bail_target;
    const auto old_on = cpu.mmu_on, old_ci = cpu.ci_win, old_host = cpu.mmu_hostmem;
    const bool jit_host = jit.mmu_hostmem, jit_hw = jit.hw_fastmem;
    const u8 timing = jit.timing;
    auto offset = [&](const void *p) { return static_cast<i64>(static_cast<const char *>(p) - reinterpret_cast<const char *>(&cpu)); };
    layout.mmu_win_base = offset(&cpu.mmu_win_base);
    layout.mmu_fault_pc = offset(&cpu.mmu_fault_pc);
    layout.mmu_bail_target = offset(&cpu.mmu_bail_target);
    cpu.set_mmu_enabled(true);
    int failures = 0, trials = 0;
    for (u32 s = 0; s < 4; ++s) for (u32 op = 0; op < 65536; ++op)
        if (!SH4::decoded_chain_mmu[s][op].exec) ++failures;
    // DMA/debugger bulk copies must remain contiguous across the 1KB and 16KB
    // boundaries. Sentinel bytes also detect a too-wide copy.
    u8 ram[32768], input[20000], output[20000];
    memset(ram, 0xa5, sizeof ram);
    for (u32 i = 0; i < sizeof input; ++i) input[i] = static_cast<u8>(i * 37);
    SH4::sh4_ram_wr(ram, 0x3fe, input, sizeof input);
    SH4::sh4_ram_rd(output, ram, 0x3fe, sizeof output);
    if (memcmp(input, output, sizeof input) || memcmp(ram + 0x3fe, input, sizeof input) ||
        ram[0x3fd] != 0xa5 || ram[0x3fe + sizeof input] != 0xa5) ++failures;
    ++trials;
    for (u32 off : {0x3ffu, 0x400u, 0xfffu, 0x1000u, 0x3fffu, 0x4000u, 0xffffffu})
        if (cpu.ram_at(off) != cpu.ram_base + off) ++failures;
    cpu.mmu_win_base = window;
    cpu.mmu_on = cpu.ci_win = cpu.mmu_hostmem = true;
    cpu.regs.MMUCR.at = 1;
    cpu.regs.SR.u = 0;
    jit.mmu_hostmem = true; jit.hw_fastmem = false; jit.timing = 0;
    constexpr u32 pc = 0x10000000;
    SH4::sh4_mir_link link{};
    link.start_pc = pc; link.blk_off = 0;
    const u16 load_pair[] = {0xF218}; // FMOV @R1,DR2, SZ=1
    auto pair = jit.compile_block(load_pair, 1, layout, pc + 2, 2, &link, true);
    if (!pair) ++failures;
    // Quadword FMOV requires eight-byte alignment. End-of-page/address-space
    // cases must end at the boundary, not model an illegal unaligned wrap.
    for (u32 address : {0x10000100u, 0x100003f8u, 0x10000ff8u, 0x10003ff8u, 0xfffffff8u}) {
        const u32 next = address + 4;
        *reinterpret_cast<u32 *>(window + address) = 0x12345678;
        *reinterpret_cast<u32 *>(window + next) = 0x9abcdef0;
        // A legal access must never touch the adjacent ASID window.
        *reinterpret_cast<u32 *>(window + (size_t{1} << 32)) = 0xdeadbeef;
        cpu.regs.R[1] = address; cpu.regs.PC = pc; cpu.regs.FPSCR.u = 0x00100000;
        cpu.regs.fb[0].U64[1] = 0;
        if (pair) SH4::sh4_jit_enter(pair, &cpu, nullptr);
        if (!pair || cpu.regs.fb[0].U64[1] != 0x123456789abcdef0ull || cpu.mmu_fault_pc != pc) {
            printf("[flat-window] native pair FAIL address=%08x value=%016llx fault-pc=%08x\n",
                address, (unsigned long long)cpu.regs.fb[0].U64[1], cpu.mmu_fault_pc);
            ++failures;
        }
        ++trials;
    }
    SH4::sh4_block_t block{};
    block.ins.resize(2); block.ins[1].exec = &flat_test_end;
    cpu.cur_block = &block; cpu.cur_base_pc = pc;
    for (u32 address : {0x10000100u, 0x100003fcu, 0x10000ffcu, 0x10003ffcu}) {
        cpu.regs.R[1] = address; cpu.regs.R[2] = 0;
        *reinterpret_cast<u32 *>(window + address) = 0x89abcdef;
        block.ins[0] = SH4::decoded_chain_mmu[0][0x6212]; // MOV.L @R1,R2
        block.ins[0].exec(&cpu, block.ins.data());
        if (cpu.regs.R[2] != 0x89abcdef || cpu.mmu_fault_pc != pc) ++failures;
        cpu.regs.R[2] = 0x76543210;
        block.ins[0] = SH4::decoded_chain_mmu[0][0x2122]; // MOV.L R2,@R1
        block.ins[0].exec(&cpu, block.ins.data());
        if (*reinterpret_cast<u32 *>(window + address) != 0x76543210) ++failures;
        trials += 2;
    }
    cpu.cur_block = nullptr;
    cpu.set_mmu_enabled(old_on);
    cpu.regs = regs; cpu.update_decode_slice(); *cpu.tmu.master_cycles = cycles;
    cpu.mmu_win_base = old_base; cpu.cur_base_pc = old_pc;
    cpu.mmu_fault_pc = old_fault; cpu.mmu_bail_target = old_bail;
    cpu.mmu_on = old_on; cpu.ci_win = old_ci; cpu.mmu_hostmem = old_host;
    jit.mmu_hostmem = jit_host; jit.hw_fastmem = jit_hw; jit.timing = timing;
    munmap(window, bytes);
    printf("[flat-window] 262144 decoder entries, %d CI/native boundary trials, %d failures\n", trials, failures);
    return failures;
}
#else
static int sh4_flat_window_selftest(SH4::core &, SH4::sh4_mir &, SH4::sh4_mir_layout) { return 0; }
#endif
