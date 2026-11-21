#include "dc_aica.h"
#include "../dc_debugger.h"

#include <algorithm>
#include <bit>

namespace DREAMCAST::AICA {

#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS || DC_ARM_INS
extern u64 g_aica_arm_ins;
#endif

template<u8 sz, bool do_debug>
static u32 arm_read_data(void *ptr, u32 addr, u8 access) {
    auto *th = static_cast<core *>(ptr);
    return th->arm_read<sz, do_debug>(addr, access, true);
}

template<u8 sz, bool do_debug>
static void arm_write_data(void *ptr, u32 addr, u8 access, u32 val) {
    auto *th = static_cast<core *>(ptr);
    th->arm_write<sz, do_debug>(addr, access, val);
}


void core::cpu_mem_delay(u8 sz) {
    u32 bus_reads = sz == 4 ? 2 : 1;
    timing.next_block_cycle += bus_reads * ARM_R16;
}

template<u8 sz, bool do_debug>
static u32 arm_read_ins(void *ptr, u32 addr, u8 access) {
    return arm_read_data<sz, do_debug>(ptr, addr, access);
}

template<u8 sz, bool do_debug>
static u32 arm_read_ins_peek(void *ptr, u32 addr, u8 access) {
    return static_cast<core *>(ptr)->arm_read<sz, do_debug>(addr, access, false);
}

template<u8 sz>
static u32 arm_ins_timing(void *ptr, u32 addr, u8 access) {
    static_cast<core *>(ptr)->cpu_mem_delay(sz);
    return 0;
}

static void arm_noop_cb(void *, u64, u64, u32) {}

void core::arm_force_event() {
    arm_sched.add_next(0, this, &arm_noop_cb, nullptr);
}

static void aica_arm_run_cb(void *ptr, u64, u64, u32) {
    auto *th = static_cast<core *>(ptr);
    auto &cpu = th->cpu;
    i64 deadline = th->arm_sched.next_event_tc;
    if (th->regs.ARMRST) {
        th->timing.next_block_cycle = static_cast<u64>(deadline) * ARM_TSCALE;
        th->arm_sched_clock = static_cast<u64>(deadline);
        return;
    }
    while (th->timing.next_block_cycle < static_cast<u64>(th->arm_sched.next_event_tc) * ARM_TSCALE) {
#if ARM32_LOCKSTEP
        bool lockstep = th->arm_ls.on;
        bool irq_pend = cpu.regs.IRQ_line, fiq_pend = cpu.regs.FIQ_line;
#endif
        cpu.IRQcheck<false, false, false>();
#if ARM32_LOCKSTEP
        if (lockstep) {
            th->arm_ls.shadow->regs.IRQ_line = irq_pend;
            th->arm_ls.shadow->regs.FIQ_line = fiq_pend;
            th->arm_ls.shadow->IRQcheck<false, false, false>();
        }
        u64 clock_before = th->timing.next_block_cycle;
        u64 executed_before = cpu.executed_instructions;
#endif
        u32 fetch_addr = (cpu.regs.R[15] - 8) & 0x1F'FFFF;
        auto entry = th->arm_jit.lookup(fetch_addr);
        if (!entry) {
            void *native = th->arm_jit.compile_block(fetch_addr, static_cast<const u8 *>(th->RAM));
            if (native) {
                th->arm_jit.install(fetch_addr, native);
                th->arm_jit.mark_code(fetch_addr, th->arm_jit.last_block_words);
                entry = th->arm_jit.lookup(fetch_addr);
            } else {
                th->arm_jit.mark_nojit(fetch_addr);
                entry = th->arm_jit.ENTRY_NOJIT_FN();
            }
        }
        bool via_ci = (entry == th->arm_jit.ENTRY_NOJIT_FN());
        if (via_ci) {
            auto *block = cpu.template get_next_block<false>();
            cpu.template execute_cached_block<false, false, false, false, false>(block);
        } else {
            void *hot_ctx = &th->arm_jit.hot;
            for (void *next = entry(hot_ctx); next;) next = reinterpret_cast<ARM32::arm_native_fn>(next)(hot_ctx);
        }
#if ARM32_LOCKSTEP
        if (lockstep) th->arm_lockstep_step_shadow(cpu.executed_instructions - executed_before, fetch_addr,
                                             th->timing.next_block_cycle - clock_before);
#endif
    }
    th->arm_sched_clock = th->timing.next_block_cycle / ARM_TSCALE;
}

// sz is 1 or 4: ARM7DI byte/word.
static u32 aica_arm_slow_read(void *ptr, u32 addr, u32 sz) {
    auto *th = static_cast<core *>(static_cast<ARM32::arm_hot_ctx *>(ptr)->owner);
    return sz == 1 ? th->arm_read<1, false>(addr, 0, true) : th->arm_read<4, false>(addr, 0, true);
}

// R15 = pc+8
static void aica_arm_interp_one(void *ptr, u32 opcode) {
    auto *th = static_cast<core *>(static_cast<ARM32::arm_hot_ctx *>(ptr)->owner);
    th->cpu.template decode_and_exec_ARM<false>(opcode, th->cpu.regs.R[15] - 8);
}

static void aica_arm_msr_exit(void *ptr) {
    auto *th = static_cast<core *>(static_cast<ARM32::arm_hot_ctx *>(ptr)->owner);
    th->cpu.fill_regmap();
    th->cpu.template schedule_IRQ_check<false>();
}

static void aica_arm_mul_charge(void *ptr, u32 multiplier, u32 accumulate) {
    auto *th = static_cast<core *>(static_cast<ARM32::arm_hot_ctx *>(ptr)->owner);
    u32 booth_cycles = std::countl_zero(multiplier) >> 1; // ARM7DI MUL booth cycles, bounded [0,16]
    th->timing.next_block_cycle += (booth_cycles + (accumulate ? 1 : 0)) * ARM_CYC;
}

static void aica_arm_slow_write(void *ptr, u32 addr, u32 val, u32 sz) {
    auto *th = static_cast<core *>(static_cast<ARM32::arm_hot_ctx *>(ptr)->owner);
    if (sz == 1) th->arm_write<1, false>(addr, 0, val);
    else th->arm_write<4, false>(addr, 0, val);
    // Register-file writes can change the ARM's own IRQ state.
    if ((addr & 0x00FF'FFFF) >= 0x80'0000) th->arm_force_event();
}

// Sound drivers are uploaded low in wave RAM and streamed sample data lands above.
static void *aica_get_cached_block(void *ptr, u32 addr) {
    return static_cast<core *>(ptr)->arm_block_cache.template peek_block<0>(addr & 0x1F'FFFF, 0);
}

static void aica_register_cached_block(void *ptr, void *block_ptr) {
    auto *th = static_cast<core *>(ptr);
    th->arm_block_cache.template commit<0>(block_ptr);
    auto *block = static_cast<ARM32::core<ARM32::AT_ARM7DI, scheduler_t>::cached_block_t *>(block_ptr);
    if (block->cached_addr < th->arm_code_lo) th->arm_code_lo = block->cached_addr;
    if (block->cached_addr + block->sz > th->arm_code_hi) th->arm_code_hi = block->cached_addr + block->sz;
}

static void arm_idle(void *ptr, u32 num) {
    auto *th = static_cast<core *>(ptr);
    th->timing.next_block_cycle += num * ARM_CYC;
}

void core::init_arm() {
    cpu.read_ptr = this;
    cpu.fetch_ptr = this;
    cpu.write_ptr = this;
    cpu.read_func8 = &arm_read_data<1, false>;
    cpu.read_func16 = &arm_read_data<2, false>;
    cpu.read_func32 = &arm_read_data<4, false>;
    cpu.write_func8 = &arm_write_data<1, false>;
    cpu.write_func16 = &arm_write_data<2, false>;
    cpu.write_func32 = &arm_write_data<4, false>;
    cpu.fetch_ins_func16 = &arm_read_ins<2, false>;
    cpu.fetch_ins_func32 = &arm_read_ins<4, false>;

    cpu.read_func8_debug = &arm_read_data<1, true>;
    cpu.read_func16_debug = &arm_read_data<2, true>;
    cpu.read_func32_debug = &arm_read_data<4, true>;
    cpu.write_func8_debug = &arm_write_data<1, true>;
    cpu.write_func16_debug = &arm_write_data<2, true>;
    cpu.write_func32_debug = &arm_write_data<4, true>;
    cpu.fetch_ins_func16_debug = &arm_read_ins<2, true>;
    cpu.fetch_ins_func32_debug = &arm_read_ins<4, true>;

    cpu.idle_ptr = this;
    cpu.idle_func = &arm_idle;

    cpu.cached_block_ptr = this;
    cpu.cached_max_block_size = ARM_CACHED_MAX_BLOCK;
    cpu.ins_timing_ptr = this;
    cpu.ins_timing16 = &arm_ins_timing<2>;
    cpu.ins_timing32 = &arm_ins_timing<4>;
    cpu.fetch_ins_func16_peek = &arm_read_ins_peek<2, false>;
    cpu.fetch_ins_func32_peek = &arm_read_ins_peek<4, false>;
    cpu.fetch_ins_func16_peek_debug = &arm_read_ins_peek<2, true>;
    cpu.fetch_ins_func32_peek_debug = &arm_read_ins_peek<4, true>;
    cpu.get_cached_block = &aica_get_cached_block;
    cpu.get_cached_block_debug = &aica_get_cached_block;
    cpu.register_cached_block = &aica_register_cached_block;
    cpu.register_cached_block_debug = &aica_register_cached_block;

    {
        u32 cap = static_cast<u32>(timing.arm_block_budget / (4.0 * timing.ram_16bit_divisor));
        cpu.cached_max_block_size = std::clamp(cap, 8u, ARM_CACHED_MAX_BLOCK);
    }

    {
        auto &jit_layout = arm_jit.L;
        auto &jit_hot = arm_jit.hot;
        jit_hot.regs = &cpu.regs.R[0];
        jit_hot.clock = &timing.next_block_cycle;
        jit_hot.next_event = &arm_sched.next_event_tc;
        jit_hot.ram = static_cast<u8 *>(RAM);
        jit_hot.owner = this;
        jit_layout.cpsr_rel = reinterpret_cast<const char *>(&cpu.regs.CPSR.lo) - reinterpret_cast<const char *>(&cpu.regs.R[0]);
        jit_layout.nzcv_rel = reinterpret_cast<const char *>(&cpu.regs.N) - reinterpret_cast<const char *>(&cpu.regs.R[0]);
        static_assert(offsetof(ARM32::REGS, V) - offsetof(ARM32::REGS, N) == 12, "emitter indexes NZCV as four contiguous u32s off nzcv_rel");
        jit_layout.clock_scale = ARM_TSCALE;
        arm_sched.run.func[0] = &aica_arm_run_cb;
        arm_sched.run.func[1] = &aica_arm_run_cb;
        arm_sched.run.ptr = this;
        jit_layout.addr_mask = 0x00FF'FFFF;
        jit_layout.ram_bit = 0x80'0000;
        jit_layout.ram_mask = 0x1F'FFFF;
        jit_layout.fetch_charge = 2 * ARM_R16;
        jit_layout.data_charge16 = ARM_R16;
        jit_layout.data_charge32 = 2 * ARM_R16;
        jit_layout.reg_charge = ARM_CYC;
        jit_layout.idle_charge = ARM_CYC;
        jit_layout.slow_read = &aica_arm_slow_read;
        jit_layout.slow_write = &aica_arm_slow_write;
        jit_layout.mul_charge = reinterpret_cast<void (*)(void *, u32, u32)>(&aica_arm_mul_charge);
        jit_layout.interp_one = &aica_arm_interp_one;
        jit_layout.msr_exit = &aica_arm_msr_exit;
#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS || DC_ARM_INS
        arm_jit.hot.icount = &cpu.executed_instructions;
#endif
        arm_jit.init(0x20'0000, cpu.cached_max_block_size);
    }
}

template<bool do_debug>
void core::run_arm_block() {
    run_arm_block<do_debug>(timing.next_block_cycle + timing.arm_budget_scaled);
}

template<bool do_debug>
void core::run_arm_block(u64 block_end) {
    if (regs.ARMRST) return; // ARM held in reset
    if (!do_debug && arm_jit_on) {
#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS || DC_ARM_INS
        u64 before = cpu.executed_instructions;
#endif
        arm_sched_clock = timing.next_block_cycle / ARM_TSCALE;
        arm_sched.only_add_abs_w_tag(static_cast<i64>((block_end + ARM_TSCALE - 1) / ARM_TSCALE), 0, this, &arm_noop_cb, nullptr, 1);
        arm_sched.run_til_tag<false>(1);
#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS || DC_ARM_INS
        g_aica_arm_ins += cpu.executed_instructions - before;
#endif
    } else if (!do_debug && arm_cached) {
#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS || DC_ARM_INS
        u64 before = cpu.executed_instructions;
#endif
        do {
            auto *block = cpu.get_next_block<false>();
            cpu.execute_cached_block<false, false, true, false, false>(block);
        } while (timing.next_block_cycle < block_end);
#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS || DC_ARM_INS
        g_aica_arm_ins += cpu.executed_instructions - before;
#endif
    } else {
        do {
            cpu.IRQcheck<do_debug, false, false>();
            cpu.run_ARM<do_debug>();
#if DC_DIAG || DC_BRANCH_STATS || DC_PRPIN_STATS || DC_JIT_STATS || DC_ARM_INS
            g_aica_arm_ins++;
#endif
        } while (timing.next_block_cycle < block_end);
    }
}

template<bool do_debug>
void core::cpu_tick() {
    if (regs.ARMRST) {
        timing.next_block_cycle += ARM_CYC;
        schedule_next_cpu_tick();
        return;
    }
    run_arm_block<do_debug>();
    schedule_next_cpu_tick();
}

template void core::cpu_tick<false>();
template void core::cpu_tick<true>();
template void core::run_arm_block<false>(u64 block_end);
template void core::run_arm_block<true>(u64 block_end);

} // namespace DREAMCAST::AICA
