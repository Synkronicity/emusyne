#pragma once

#ifndef ARM32_LOCKSTEP
#define ARM32_LOCKSTEP 0
#endif

// ARM7DI: ARMv3, no Thumb.

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <map>
#include <string>
#include <vector>
#include "helpers/int.h"
#include "helpers/mir_code_allocator.h"
#include "helpers/mir_error.h"
#include "arm32.h"

#include "mir.h"
#include "mir-gen.h"

namespace ARM32 {

struct arm_hot_ctx {
    u32 *regs{};
    u64 *clock{};
    i64 *next_event{};
    u8 *ram{};
    u32 *entries{};
    u8 *code_base{};
    u64 *icount{};
    void *owner{};
};

struct arm32_mir_layout {
    i64 cpsr_rel{};
    i64 nzcv_rel{};
    u32 ram_mask{}; // AICA: 0x1FFFFF
    u32 ram_bit{}; // address bit selecting the register-file region, AICA: 1<<23 after 24-bit fold
    u32 addr_mask{}; // address-bus fold, AICA: 0x00FFFFFF
    // AICA: 1/1764 master cycle, the exact common grid of the 200MHz master and
    // 22.5792MHz ARM domains.
    i64 clock_scale{1};
    i64 fetch_charge{};
    i64 data_charge16{};
    i64 data_charge32{};
    i64 reg_charge{};
    i64 idle_charge{}; // one I-cycle: LDR result, MUL steps
    u32 (*slow_read)(void *ctx, u32 addr, u32 sz){};
    void (*slow_write)(void *ctx, u32 addr, u32 val, u32 sz){};
    // MUL/MLA booth-cycle charge: data-dependent, +1 for accumulate.
    void (*mul_charge)(void *ctx, u32 multiplier, u32 accumulate){};
    void (*interp_one)(void *ctx, u32 opcode){};
    void (*msr_exit)(void *ctx){};
};

using arm_native_fn = void *(*)(void *ctx);

template<armtype cpukind>
struct arm32_mir {
    arm32_mir_layout L{};
    arm_hot_ctx hot{};
    MIR_context_t ctx{};
    u32 max_block{16};
    u64 blocks_compiled{}, blocks_bailed{};
#if ARM32_LOCKSTEP
    bool lockstep{};
#endif
    bool hardlink{true};

    std::vector<u32> entries;
    u32 *entries_data{};
    u8 *code_base{};
    u32 table_span{}; // AICA: 2MB
    std::vector<u64> code_bits;
    u64 *code_bits_data{};
    void mark_code(u32 addr, u32 nwords) {
        u32 w = (addr & (table_span - 1)) >> 2;
        for (u32 i = 0; i < nwords; i++, w++) code_bits[w >> 6] |= 1ull << (w & 63);
    }

    bool covers(u32 addr, u32 sz) const {
        u32 w0 = (addr & (table_span - 1)) >> 2, w1 = ((addr + sz - 1) & (table_span - 1)) >> 2;
        if (code_bits[w0 >> 6] & (1ull << (w0 & 63))) return true;
        return w1 != w0 && (code_bits[w1 >> 6] & (1ull << (w1 & 63)));
    }
    u32 last_block_words{};

    void init(u32 span_bytes, u32 max_block_ins) {
        table_span = span_bytes;
        max_block = max_block_ins;
        entries.assign(span_bytes / 4, 0u);
        entries_data = entries.data();
        code_bits.assign(span_bytes / 4 / 64 + 1, 0ull);
        code_bits_data = code_bits.data();
        hot.entries = entries_data;
        if (!ctx) {
            ctx = MIR_init2(nullptr, jsm::mir_code::sh4_allocator());
            MIR_set_error_func(ctx, jsm::mir_code::end_on_error);
            MIR_gen_init(ctx);
        }
    }

    void term() {
        if (ctx) { MIR_gen_finish(ctx); MIR_finish(ctx); ctx = nullptr; }
        entries.clear();
    }

    void flush() {
        std::fill(entries.begin(), entries.end(), 0u);
        std::fill(code_bits.begin(), code_bits.end(), 0ull);
        code_base = nullptr; hot.code_base = nullptr;
    }
    static constexpr u32 ENTRY_NOJIT = 0xFFFF'FFFF;
    static arm_native_fn ENTRY_NOJIT_FN() { return reinterpret_cast<arm_native_fn>(1); }
    arm_native_fn lookup(u32 addr) const {
        u32 idx = (addr & (table_span - 1)) >> 2;
        u32 e = entries[idx];
        if (!e) return nullptr;
        if (e == ENTRY_NOJIT) return ENTRY_NOJIT_FN();
        return reinterpret_cast<arm_native_fn>(code_base + (e - 1));
    }

    void mark_nojit(u32 addr) { entries[(addr & (table_span - 1)) >> 2] = ENTRY_NOJIT; }
    void install(u32 addr, void *native) {
        u8 *p = static_cast<u8 *>(native);
        if (!code_base) { code_base = p; hot.code_base = p; }
        i64 delta = p - code_base;
        if (delta < 0 || delta >= 0xFFFF'FFFEll) {
            flush();
            code_base = p; hot.code_base = p;
            delta = 0;
        }
        u32 idx = (addr & (table_span - 1)) >> 2;
        entries[idx] = static_cast<u32>(delta) + 1;
    }

    void *compile_block(u32 start_pc, const u8 *ram);

private:
    u64 uniq_n{};

    struct emit_state {
        MIR_item_t fi{};
        MIR_func_t fn{};
        MIR_reg_t cpu{};
        MIR_reg_t ramr{};
        MIR_reg_t hotr{};
        MIR_label_t head{};
        MIR_reg_t clkr{};
        MIR_reg_t tsc{};
        std::map<i64, MIR_reg_t> charge_consts;
        MIR_reg_t clkaddr{}, nevaddr{};
        MIR_reg_t icaddr{};
        MIR_reg_t rn{}, rz{}, rc{}, rv{};
        MIR_reg_t t0{}, t1{}, t2{}, t3{}, a0{};
        MIR_item_t proto_r{}, imp_r{}, proto_w{}, imp_w{}, imp_mc{};
        MIR_item_t proto_i{}, imp_i{};
        MIR_item_t proto_m{}, imp_m{};
        bool flags_live{};
        MIR_reg_t gr[16]{};
        bool gr_dirty[16]{};
        struct dexit { MIR_label_t lab; u32 target; bool has_target; u32 pc; bool is_msr; };
        std::vector<dexit> dexits;
        MIR_reg_t rr{};
        MIR_label_t ret_lab{};
        i64 pending_charge{};
        u32 pending_icount{};
        u32 pc{};
    };

    MIR_op_t R(MIR_reg_t r);
    MIR_op_t I(i64 v);
    MIR_op_t D(f64 v);
    MIR_op_t MB(MIR_type_t ty, i64 d, MIR_reg_t b);
    MIR_op_t MX(MIR_type_t ty, i64 d, MIR_reg_t b, MIR_reg_t x, u8 s);
    void AP(emit_state &S, MIR_insn_t i);
    void e2(emit_state &S, MIR_insn_code_t c, MIR_op_t a, MIR_op_t b);
    void e3(emit_state &S, MIR_insn_code_t c, MIR_op_t a, MIR_op_t b, MIR_op_t d);
    MIR_reg_t gr_ref(emit_state &S, u32 i);
    MIR_op_t guest_reg(emit_state &S, u32 i);
    void set_guest(emit_state &S, u32 i, MIR_op_t src);
    void writeback_guest(emit_state &S);
    MIR_op_t charge_const(emit_state &S, i64 v);
    void emit_charge(emit_state &S, i64 amt);
    void flush_charge(emit_state &S);
    void need_flags(emit_state &S);
    void compose_cpsr(emit_state &S, MIR_reg_t dst);
    void writeback_flags(emit_state &S);
    void block_exit(emit_state &S);
    void emit_link_ret(emit_state &S, u32 target);
    std::string uniq(emit_state &S, const char *stem);
    void flush_icount(emit_state &S);
    MIR_label_t emit_cond_guard(emit_state &S, u32 cond);
    void set_pc_exit(emit_state &S, u32 fetch_ahead_pc);
    void emit_interp_one(emit_state &S, u32 opc);
    MIR_op_t I_op64(emit_state &S);
    void clk_sync_call(emit_state &S);
    void clk_reload(emit_state &S);
    void emit_slow_read(emit_state &S, MIR_reg_t addr, u32 sz, MIR_reg_t out);
    void emit_slow_write(emit_state &S, MIR_reg_t addr, MIR_reg_t val, u32 sz);
    void writeback_flags_keep(emit_state &S);
    std::string uniq_mod();
    bool emit_operand2(emit_state &S, u32 opc, bool wanted_carry, MIR_reg_t val);
    bool emit_mrs(emit_state &S, u32 opc);
    bool emit_msr(emit_state &S, u32 opc, bool imm_form);
    bool emit_data_proc(emit_state &S, u32 opc);
    bool emit_b_bl(emit_state &S, u32 opc, u32 block_start);
    bool emit_ldr_str(emit_state &S, u32 opc);
    void emit_ldr_rotate(emit_state &S, MIR_reg_t addr_reg);
    bool emit_ldm_stm(emit_state &S, u32 opc);
    void emit_mem_word_load(emit_state &S, MIR_reg_t ea, MIR_reg_t out);
    bool emit_mul_mla(emit_state &S, u32 opc);
};

} // namespace ARM32

#include "arm32_mir_emit.h"
#include "arm32_mir_instructions.h"
#include "arm32_mir_compile.h"
