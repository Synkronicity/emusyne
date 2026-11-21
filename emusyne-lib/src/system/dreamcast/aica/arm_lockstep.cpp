#include "dc_aica.h"

#include <cstdio>
#include <cstdlib>

namespace DREAMCAST::AICA {

#if ARM32_LOCKSTEP
static void arm_ls_fail(core *th, const char *why, u32 addr, u32 want, u32 got) {
    fprintf(stderr, "[arm-lockstep] %s addr=%08x primary=%08x shadow=%08x (shadow PC=%08x)\n",
            why, addr, want, got, th->arm_ls.shadow->regs.R[15]);
    th->arm_ls.fails++;
}

template<u8 sz>
static u32 arm_ls_fetch(void *ptr, u32 addr, u8 access) {
    auto *th = static_cast<core *>(ptr);
    th->arm_ls.clock += (sz == 4 ? 2u : 1u) * ARM_R16;
    addr &= 0x00FF'FFFF;
    if constexpr (sz == 2) return *reinterpret_cast<u16 *>(static_cast<u8 *>(th->RAM) + (addr & 0x1F'FFFE));
    else return *reinterpret_cast<u32 *>(static_cast<u8 *>(th->RAM) + (addr & 0x1F'FFFC));
}

template<u8 sz>
static u32 arm_ls_read(void *ptr, u32 addr, u8 access) {
    auto *th = static_cast<core *>(ptr);
    u32 bus_addr = addr & 0x00FF'FFFF;
    th->arm_ls.clock += bus_addr < 0x80'0000 ? (sz == 4 ? 2u : 1u) * ARM_R16 : ARM_CYC;
    if (th->arm_ls.reads.empty()) {
        arm_ls_fail(th, "READ underrun", addr, 0, 0);
        return 0;
    }
    auto expected = th->arm_ls.reads.front();
    th->arm_ls.reads.pop_front();
    if (expected.addr != bus_addr || expected.sz != sz) arm_ls_fail(th, "READ addr/sz mismatch", bus_addr, expected.addr, (u32)expected.sz);
    return expected.val;
}

template<u8 sz>
static void arm_ls_write(void *ptr, u32 addr, u8 access, u32 val) {
    auto *th = static_cast<core *>(ptr);
    u32 bus_addr = addr & 0x00FF'FFFF;
    th->arm_ls.clock += bus_addr < 0x80'0000 ? (sz == 4 ? 2u : 1u) * ARM_R16 : ARM_CYC;
    if (th->arm_ls.writes.empty()) {
        arm_ls_fail(th, "WRITE underrun", bus_addr, 0, val);
        return;
    }
    auto expected = th->arm_ls.writes.front();
    th->arm_ls.writes.pop_front();
    if (expected.addr != bus_addr || expected.sz != sz || expected.val != val) arm_ls_fail(th, "WRITE mismatch", bus_addr, expected.val, val);
}

static void arm_ls_idle(void *ptr, u32 num) {
    auto *th = static_cast<core *>(ptr);
    th->arm_ls.clock += num * ARM_CYC;
}

void core::arm_lockstep_enable() {
    if (arm_ls.shadow) return;
    arm_ls.shadow = new ARM32::core<ARM32::AT_ARM7DI, scheduler_t>(scheduler, &arm_ls.dummy_clock, &arm_ls.dummy_waits);
    auto &shadow = *arm_ls.shadow;
    shadow.fetch_ptr = this;
    shadow.read_ptr = this;
    shadow.write_ptr = this;
    shadow.idle_ptr = this;
    shadow.ins_timing_ptr = this;
    shadow.fetch_ins_func16 = &arm_ls_fetch<2>;
    shadow.fetch_ins_func32 = &arm_ls_fetch<4>;
    shadow.fetch_ins_func16_debug = &arm_ls_fetch<2>;
    shadow.fetch_ins_func32_debug = &arm_ls_fetch<4>;
    shadow.read_func8 = &arm_ls_read<1>;
    shadow.read_func16 = &arm_ls_read<2>;
    shadow.read_func32 = &arm_ls_read<4>;
    shadow.read_func8_debug = &arm_ls_read<1>;
    shadow.read_func16_debug = &arm_ls_read<2>;
    shadow.read_func32_debug = &arm_ls_read<4>;
    shadow.write_func8 = &arm_ls_write<1>;
    shadow.write_func16 = &arm_ls_write<2>;
    shadow.write_func32 = &arm_ls_write<4>;
    shadow.write_func8_debug = &arm_ls_write<1>;
    shadow.write_func16_debug = &arm_ls_write<2>;
    shadow.write_func32_debug = &arm_ls_write<4>;
    shadow.idle_func = &arm_ls_idle;
    shadow.regs = cpu.regs;
    shadow.fill_regmap();
    arm_ls.on = true;
    arm_ls.owner = this;
    if (!regs.ARMRST) {
        shadow.regs.R[15] = cpu.regs.R[15] - 8;
        shadow.reload_pipeline<false, false>();
    }
    arm_ls.clock = 0;
    arm_ls.reads.clear();
    arm_ls.writes.clear();
    arm_jit.lockstep = true;
    arm_jit.hot.icount = &cpu.executed_instructions;
    arm_jit.flush();
    fprintf(stderr, "[arm-lockstep] enabled (JIT primary vs plain-interp shadow)\n");
}

void core::arm_lockstep_step_shadow(u64 n_instructions, u32 block_pc, u64 primary_delta) {
    auto &shadow = *arm_ls.shadow;
    arm_ls.clock = 0;
    for (u64 i = 0; i < n_instructions; i++) shadow.run_ARM<false>();
    bool diff = false;
    for (u32 r = 0; r < 16; r++) if (*shadow.regmap[r] != *cpu.regmap[r]) diff = true;
    if (shadow.regs.cpsr_get() != cpu.regs.cpsr_get()) diff = true;
    if (diff) {
        fprintf(stderr, "\n==== ARM LOCKSTEP DIVERGENCE ====\nblock PC=%08x  n=%llu  (primary=JIT, shadow=interp)\n",
                block_pc, (unsigned long long)n_instructions);
        for (u32 r = 0; r < 16; r++)
            fprintf(stderr, "  R%-3u JIT=%08x interp=%08x%s\n", r, *cpu.regmap[r], *shadow.regmap[r],
                    *shadow.regmap[r] != *cpu.regmap[r] ? " <-- DIFF" : "");
        fprintf(stderr, "  CPSR JIT=%08x interp=%08x%s\n", cpu.regs.cpsr_get(), shadow.regs.cpsr_get(),
                shadow.regs.cpsr_get() != cpu.regs.cpsr_get() ? " <-- DIFF" : "");
        for (u64 i = 0; i < n_instructions && i < 32; i++) {
            u32 op = *reinterpret_cast<u32 *>(static_cast<u8 *>(RAM) + ((block_pc + i * 4) & 0x1F'FFFC));
            fprintf(stderr, "    [%08llx] %08x\n", (unsigned long long)(block_pc + i * 4), op);
        }
        arm_ls.fails++;
    }
    if (arm_ls.clock != primary_delta) {
        static u32 timing_reports = 0;
        if (timing_reports++ < 4) {
            fprintf(stderr, "[arm-lockstep] CHARGE mismatch block=%08x n=%llu jit=%llu interp=%llu\n",
                    block_pc, (unsigned long long)n_instructions, (unsigned long long)primary_delta,
                    (unsigned long long)arm_ls.clock);
            for (u64 i = 0; i < n_instructions && i < 18; i++) {
                u32 op = *reinterpret_cast<u32 *>(static_cast<u8 *>(RAM) + ((block_pc + i * 4) & 0x1F'FFFC));
                fprintf(stderr, "    [%08llx] %08x\n", (unsigned long long)(block_pc + i * 4), op);
            }
        }
        arm_ls.fails++;
    }
    if (!arm_ls.reads.empty() || !arm_ls.writes.empty()) {
        arm_ls_fail(this, "FIFO leftover", static_cast<u32>(arm_ls.reads.size()), static_cast<u32>(arm_ls.writes.size()), 0);
        arm_ls.reads.clear();
        arm_ls.writes.clear();
    }
    if (arm_ls.fails > 12) {
        fprintf(stderr, "[arm-lockstep] too many failures; aborting\n");
        abort();
    }
}
#endif // ARM32_LOCKSTEP

} // namespace DREAMCAST::AICA
