#pragma once
#include <cstdio>
#include <functional>
#include "mir.h"
#include "abi.h"
#include "../sh4.h"

namespace SH4 {

inline constexpr f32 jit_fp_one = 1.0f;
inline constexpr f32 jit_ftrc_float_hi = 2147483520.0f;
inline constexpr f32 jit_ftrc_float_lo = -2147483648.0f;
inline constexpr f64 jit_ftrc_double_hi = 2147483647.0;
inline constexpr f64 jit_ftrc_double_lo = -2147483648.0;

struct sh4_emit_ctx {
    MIR_context_t ctx;
    MIR_item_t func_item;
    MIR_reg_t cpu;
    MIR_reg_t tmp0, tmp1, tmp2, tmp3, taddr, tval, tpa, txa, tptr, tmp_const, tfn, tbr, tmc, tbit;
    MIR_reg_t ft0, ft1, ft2, fv[4], dt0, dt1, dt2, gpr_reg[16];
    bool *wrote_t{};
    bool *dirty_t{};
    const sh4_mir_layout *layout;
    u32 cur_cell, blk_start, blk_off, end_pc, nops;
    bool cur_pr, cur_sz, mmu, nofast;
    u16 op;
    u8 n_pinned;
    u32 lit_pg_mask;
    void *ram_ptr;
    u8 (*bake_state)(u32){};
    std::function<void(MIR_reg_t addr, i32 sz, MIR_reg_t dst)> emit_load;
    std::function<void(MIR_reg_t addr, i32 sz, MIR_reg_t val)> emit_store;
    std::function<void(MIR_reg_t addr, MIR_reg_t dst_lo, MIR_reg_t dst_hi)> emit_load_pair32;
    std::function<void(MIR_reg_t addr, MIR_reg_t val_lo, MIR_reg_t val_hi)> emit_store_pair32;
    MIR_op_t cpu_field(i64 off) { return MIR_new_mem_op(ctx, MIR_T_I32, off, cpu, 0, 1); }
    MIR_op_t reg_op(MIR_reg_t x) { return MIR_new_reg_op(ctx, x); }
    MIR_op_t int_op(i64 v) { return MIR_new_int_op(ctx, v); }
    MIR_op_t gpr(u32 i) { return reg_op(gpr_reg[i]); }
    void pin_csync_pre() {
        for (u32 p = SH4_JIT_RPIN_NCALLEE; p < n_pinned; p++) {
            u32 gpr_index = sh4_rpin_base + p;
            emit2(MIR_MOV, cpu_field(layout->r + static_cast<i64>(gpr_index) * 4), gpr(gpr_index));
        }
    }

    void pin_csync_post() {
        for (u32 p = SH4_JIT_RPIN_NCALLEE; p < n_pinned; p++) {
            u32 gpr_index = sh4_rpin_base + p;
            emit2(MIR_MOV, gpr(gpr_index), cpu_field(layout->r + static_cast<i64>(gpr_index) * 4));
        }
    }

    void emit3(MIR_insn_code_t c, MIR_op_t d, MIR_op_t a, MIR_op_t b) { MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, c, d, a, b)); }
    void emit2(MIR_insn_code_t c, MIR_op_t d, MIR_op_t a) { MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, c, d, a)); }
    void fp_const(MIR_reg_t dst, const f32 *value) {
        emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(value)));
        emit2(MIR_FMOV, reg_op(dst), MIR_new_mem_op(ctx, MIR_T_F, 0, tfn, 0, 1));
    }

    void fp_const(MIR_reg_t dst, const f64 *value) {
        emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(value)));
        emit2(MIR_DMOV, reg_op(dst), MIR_new_mem_op(ctx, MIR_T_D, 0, tfn, 0, 1));
    }

    void log_imm(MIR_insn_code_t c, MIR_op_t d, MIR_op_t a, i64 v) {
        emit2(MIR_MOV, reg_op(tmp3), int_op(v));
        emit3(c, d, a, reg_op(tmp3));
    }

    u32 n_field() const { return (op >> 8) & 0xF; }
    u32 m_field() const { return (op >> 4) & 0xF; }
    u32 op_without_nm() const { return op & 0xF00F; }
    u32 op_without_n() const { return op & 0xF0FF; }
    u32 op_high_byte() const { return op & 0xFF00; }
    i64 simm() const { return sign_extend<8>(op & 0xFF); }
    i64 zimm() const { return static_cast<i64>(op & 0xFF); }
    i64 disp() const { return static_cast<i64>(op & 0xF); }
    u32 cur_pc() const { return end_pc - (nops - cur_cell) * 2; }
    MIR_op_t tbit_op() { return reg_op(tbit); }
    void set_tbit(MIR_reg_t tv) {
        emit2(MIR_MOV, reg_op(tbit), reg_op(tv));
        *wrote_t = true;
        if (dirty_t) *dirty_t = true;
    }

    void set_tbit_imm(i64 v) {
        emit2(MIR_MOV, reg_op(tbit), int_op(v));
        *wrote_t = true;
        if (dirty_t) *dirty_t = true;
    }

    void flush_tbit() {
        emit2(MIR_MOV, reg_op(tmp2), cpu_field(layout->sr));
        emit3(MIR_ANDS, reg_op(tmp2), reg_op(tmp2), int_op(-2));
        emit3(MIR_ORS, reg_op(tmp2), reg_op(tmp2), reg_op(tbit));
        emit2(MIR_MOV, cpu_field(layout->sr), reg_op(tmp2));
        if (dirty_t) *dirty_t = false;
    }

    void reload_tbit() {
        emit2(MIR_MOV, reg_op(tbit), cpu_field(layout->sr));
        emit3(MIR_ANDS, reg_op(tbit), reg_op(tbit), int_op(1));
        if (dirty_t) *dirty_t = false;
    }

    u32 dr_n_field() const { return (op >> 9) & 7; }
    u32 dr_m_field() const { return (op >> 5) & 7; }
    MIR_op_t FRf(u32 i) { return MIR_new_mem_op(ctx, MIR_T_F, layout->fb0 + static_cast<i64>((i ^ 1) * 4), cpu, 0, 1); }
    MIR_op_t FRu(u32 i) { return MIR_new_mem_op(ctx, MIR_T_U32, layout->fb0 + static_cast<i64>((i ^ 1) * 4), cpu, 0, 1); }
    MIR_op_t XFf(u32 i) { return MIR_new_mem_op(ctx, MIR_T_F, layout->fb1 + static_cast<i64>((i ^ 1) * 4), cpu, 0, 1); }
    MIR_op_t DRX(u32 field) { return MIR_new_mem_op(ctx, MIR_T_I64, ((field & 1) ? layout->fb1 : layout->fb0) + static_cast<i64>(field >> 1) * 8, cpu, 0, 1); }
    MIR_op_t DRf(u32 i) { return MIR_new_mem_op(ctx, MIR_T_D, layout->fb0 + static_cast<i64>(i) * 8, cpu, 0, 1); }
    MIR_op_t DRu(u32 i) { return MIR_new_mem_op(ctx, MIR_T_I64, layout->fb0 + static_cast<i64>(i) * 8, cpu, 0, 1); }
    f32 (*fsqrt_f)(f32){};
    f64 (*fsqrt_d)(f64){};
    MIR_item_t proto_sqrt{}, proto_sqrt_d{};
    void (*ldtlb)(void *cpu){};
    void (*fschg)(void *cpu){};
    void (*frchg)(void *cpu){};
    void (*ldsfpscr)(void *cpu, u32 val){};
    void (*ldcsr)(void *cpu, u32 val){};
    void (*pref)(void *cpu, u32 addr){};
    void (*ftrv)(void *cpu, u32 n){};
    MIR_item_t proto_ldtlb{}, proto_fschg{}, proto_frchg{}, proto_ldsf{}, proto_ldcsr{}, proto_pref{}, proto_ftrv{};
    bool *regs_read{};
    bool *regs_written{};
    const f32 *fsca_table{};
    bool *have_delayed{};
    bool *ends_in_branch{};
    bool *is_rte{};
};

inline void (*mir_emit[65536])(sh4_emit_ctx &) = {};

static void OE_EMIT(const char *pat, void (*fn)(sh4_emit_ctx &)) {
    u32 n_w = 0, m_w = 0, d_w = 0, i_w = 0;
    u32 n_sh = 0, m_sh = 0, d_sh = 0, i_sh = 0;
    u32 mask = 0;
    for (u32 k = 0; k < 16; k++) {
        u32 bitpos = 15 - k;
        char pattern_char = pat[k];
        if (pattern_char == '0' || pattern_char == '1') {
            if (pattern_char == '1') mask |= (1u << bitpos);
            continue;
        }
        if (pattern_char == 'n') {
            n_w = (n_w << 1) | 1;
            n_sh = bitpos;
        } else if (pattern_char == 'm') {
            m_w = (m_w << 1) | 1;
            m_sh = bitpos;
        } else if (pattern_char == 'i') {
            i_w = (i_w << 1) | 1;
            i_sh = bitpos;
        } else {
            d_w = (d_w << 1) | 1;
            d_sh = bitpos;
        }
    }
    u32 n_max = n_w + 1, m_max = m_w + 1, d_max = d_w + 1, i_max = i_w + 1;
    for (u32 n = 0; n < n_max; n++)
    for (u32 m = 0; m < m_max; m++)
    for (u32 d = 0; d < d_max; d++)
    for (u32 i = 0; i < i_max; i++)
        mir_emit[mask | (n << n_sh) | (m << m_sh) | (d << d_sh) | (i << i_sh)] = fn;
}

static void emit_NOP(sh4_emit_ctx &) {}
static void emit_CLRT(sh4_emit_ctx &e) { e.set_tbit_imm(0); }
static void emit_SETT(sh4_emit_ctx &e) { e.set_tbit_imm(1); }

static void emit_CLRMAC(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(0));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->macl), e.reg_op(e.tmp0));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->mach), e.reg_op(e.tmp0));
}

static void emit_DIV0U(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.cpu_field(e.layout->sr));
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), ~0x301);
    e.emit2(MIR_MOV, e.cpu_field(e.layout->sr), e.reg_op(e.tmp0));
    e.set_tbit_imm(0);
}

static void emit_CLRS(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.cpu_field(e.layout->sr));
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), ~0x2);
    e.emit2(MIR_MOV, e.cpu_field(e.layout->sr), e.reg_op(e.tmp0));
}

static void emit_SETS(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.cpu_field(e.layout->sr));
    e.emit3(MIR_ORS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(2));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->sr), e.reg_op(e.tmp0));
}

static void emit_OCB(sh4_emit_ctx &) {}

static void emit_SLEEP(sh4_emit_ctx &e) {
#if SH4_REFINE_STATS
    e.emit2(MIR_MOV, e.reg_op(e.tmp_const), e.int_op(reinterpret_cast<i64>(&g_refine.sleep_native)));
    e.emit2(MIR_MOV, e.reg_op(e.tmp3), MIR_new_mem_op(e.ctx, MIR_T_I64, 0, e.tmp_const, 0, 1));
    e.emit3(MIR_ADD, e.reg_op(e.tmp3), e.reg_op(e.tmp3), e.int_op(1));
    e.emit2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I64, 0, e.tmp_const, 0, 1), e.reg_op(e.tmp3));
#else
#endif
}

static void emit_MOVT(sh4_emit_ctx &e) { e.emit2(MIR_MOV, e.gpr(e.n_field()), e.tbit_op()); }
static void emit_MOV(sh4_emit_ctx &e) { e.emit2(MIR_MOV, e.gpr(e.n_field()), e.gpr(e.m_field())); }
static void emit_MOVI(sh4_emit_ctx &e) { e.emit2(MIR_MOV, e.gpr(e.n_field()), e.int_op(e.simm())); }

static void emit_MOVA(sh4_emit_ctx &e) {
    u32 pc = e.cur_pc();
    e.emit2(MIR_MOV, e.gpr(0), e.int_op(static_cast<i64>(static_cast<u32>((pc & 0xFFFFFFFCu) + static_cast<u32>(e.op & 0xFF) * 4 + 4))));
}

static void emit_SHLL(sh4_emit_ctx &e) {
    e.emit3(MIR_URSHS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(31));
    e.emit3(MIR_ANDS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.int_op(1));
    e.emit3(MIR_LSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(1));
    e.set_tbit(e.tmp1);
}

static void emit_SHLR(sh4_emit_ctx &e) {
    e.emit3(MIR_ANDS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(1));
    e.emit3(MIR_URSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(1));
    e.set_tbit(e.tmp1);
}

static void emit_SHAR(sh4_emit_ctx &e) {
    e.emit3(MIR_ANDS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(1));
    e.emit3(MIR_RSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(1));
    e.set_tbit(e.tmp1);
}

static void emit_SHLL2(sh4_emit_ctx &e) { e.emit3(MIR_LSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(2)); }
static void emit_SHLL8(sh4_emit_ctx &e) { e.emit3(MIR_LSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(8)); }
static void emit_SHLL16(sh4_emit_ctx &e) { e.emit3(MIR_LSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(16)); }
static void emit_SHLR2(sh4_emit_ctx &e) { e.emit3(MIR_URSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(2)); }
static void emit_SHLR8(sh4_emit_ctx &e) { e.emit3(MIR_URSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(8)); }
static void emit_SHLR16(sh4_emit_ctx &e) { e.emit3(MIR_URSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(16)); }

static void emit_ROTL(sh4_emit_ctx &e) {
    e.emit3(MIR_URSHS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(31));
    e.emit3(MIR_LSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(1));
    e.emit3(MIR_ORS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.reg_op(e.tmp1));
    e.set_tbit(e.tmp1);
}

static void emit_ROTR(sh4_emit_ctx &e) {
    e.emit3(MIR_ANDS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(1));
    e.emit3(MIR_URSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(1));
    e.emit3(MIR_LSHS, e.reg_op(e.tmp2), e.reg_op(e.tmp1), e.int_op(31));
    e.emit3(MIR_ORS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.reg_op(e.tmp2));
    e.set_tbit(e.tmp1);
}

static void emit_ROTCL(sh4_emit_ctx &e) {
    e.emit3(MIR_URSHS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(31));
    e.emit2(MIR_MOV, e.reg_op(e.tmp2), e.tbit_op());
    e.emit3(MIR_LSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(1));
    e.emit3(MIR_ORS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.reg_op(e.tmp2));
    e.set_tbit(e.tmp1);
}

static void emit_ROTCR(sh4_emit_ctx &e) {
    e.emit3(MIR_ANDS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(1));
    e.emit2(MIR_MOV, e.reg_op(e.tmp2), e.tbit_op());
    e.emit3(MIR_LSHS, e.reg_op(e.tmp2), e.reg_op(e.tmp2), e.int_op(31));
    e.emit3(MIR_URSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(1));
    e.emit3(MIR_ORS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.reg_op(e.tmp2));
    e.set_tbit(e.tmp1);
}

static void emit_DT(sh4_emit_ctx &e) {
    e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(1));
    e.emit3(MIR_EQS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(0));
    e.set_tbit(e.tmp1);
}

static void emit_CMPPZ(sh4_emit_ctx &e) {
    e.emit3(MIR_GES, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(0));
    e.set_tbit(e.tmp1);
}

static void emit_CMPPL(sh4_emit_ctx &e) {
    e.emit3(MIR_GTS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(0));
    e.set_tbit(e.tmp1);
}

static void emit_ADD(sh4_emit_ctx &e) { e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.gpr(e.m_field())); }
static void emit_SUB(sh4_emit_ctx &e) { e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.gpr(e.m_field())); }
static void emit_AND(sh4_emit_ctx &e) { e.emit3(MIR_ANDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.gpr(e.m_field())); }
static void emit_OR(sh4_emit_ctx &e) { e.emit3(MIR_ORS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.gpr(e.m_field())); }
static void emit_XOR(sh4_emit_ctx &e) { e.emit3(MIR_XORS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.gpr(e.m_field())); }

static void emit_TST(sh4_emit_ctx &e) {
    e.emit3(MIR_ANDS, e.reg_op(e.tmp0), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.emit3(MIR_EQS, e.reg_op(e.tmp1), e.reg_op(e.tmp0), e.int_op(0));
    e.set_tbit(e.tmp1);
}

static void emit_NOT(sh4_emit_ctx &e) { e.emit3(MIR_XORS, e.gpr(e.n_field()), e.gpr(e.m_field()), e.int_op(-1)); }
static void emit_NEG(sh4_emit_ctx &e) { e.emit2(MIR_NEGS, e.gpr(e.n_field()), e.gpr(e.m_field())); }
static void emit_EXTUB(sh4_emit_ctx &e) { e.emit3(MIR_ANDS, e.gpr(e.n_field()), e.gpr(e.m_field()), e.int_op(0xFF)); }
static void emit_EXTUW(sh4_emit_ctx &e) { e.emit3(MIR_ANDS, e.gpr(e.n_field()), e.gpr(e.m_field()), e.int_op(0xFFFF)); }
static void emit_EXTSB(sh4_emit_ctx &e) { e.emit2(MIR_EXT8, e.gpr(e.n_field()), e.gpr(e.m_field())); }
static void emit_EXTSW(sh4_emit_ctx &e) { e.emit2(MIR_EXT16, e.gpr(e.n_field()), e.gpr(e.m_field())); }

static void emit_CMPEQ(sh4_emit_ctx &e) {
    e.emit3(MIR_EQS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.set_tbit(e.tmp1);
}

static void emit_CMPHS(sh4_emit_ctx &e) {
    e.emit3(MIR_UGES, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.set_tbit(e.tmp1);
}

static void emit_CMPGE(sh4_emit_ctx &e) {
    e.emit3(MIR_GES, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.set_tbit(e.tmp1);
}

static void emit_CMPHI(sh4_emit_ctx &e) {
    e.emit3(MIR_UGTS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.set_tbit(e.tmp1);
}

static void emit_CMPGT(sh4_emit_ctx &e) {
    e.emit3(MIR_GTS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.set_tbit(e.tmp1);
}

static void emit_MULL(sh4_emit_ctx &e) {
    e.emit3(MIR_MULS, e.reg_op(e.tmp0), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->macl), e.reg_op(e.tmp0));
}

static void emit_SWAPB(sh4_emit_ctx &e) {
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp0), e.gpr(e.m_field()), 0xFFFF0000);
    e.emit3(MIR_URSHS, e.reg_op(e.tmp1), e.gpr(e.m_field()), e.int_op(8));
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), 0xFF);
    e.emit3(MIR_LSHS, e.reg_op(e.tmp2), e.gpr(e.m_field()), e.int_op(8));
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp2), e.reg_op(e.tmp2), 0xFF00);
    e.emit3(MIR_ORS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit3(MIR_ORS, e.gpr(e.n_field()), e.reg_op(e.tmp0), e.reg_op(e.tmp2));
}

static void emit_SWAPW(sh4_emit_ctx &e) {
    e.emit3(MIR_URSHS, e.reg_op(e.tmp0), e.gpr(e.m_field()), e.int_op(16));
    e.emit3(MIR_LSHS, e.reg_op(e.tmp1), e.gpr(e.m_field()), e.int_op(16));
    e.emit3(MIR_ORS, e.gpr(e.n_field()), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
}

static void emit_XTRCT(sh4_emit_ctx &e) {
    e.emit3(MIR_LSHS, e.reg_op(e.tmp0), e.gpr(e.m_field()), e.int_op(16));
    e.emit3(MIR_URSHS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(16));
    e.emit3(MIR_ORS, e.gpr(e.n_field()), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
}

static void emit_MULSW(sh4_emit_ctx &e) {
    e.emit2(MIR_EXT16, e.reg_op(e.tmp0), e.gpr(e.n_field()));
    e.emit2(MIR_EXT16, e.reg_op(e.tmp1), e.gpr(e.m_field()));
    e.emit3(MIR_MULS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->macl), e.reg_op(e.tmp0));
}

static void emit_MULUW(sh4_emit_ctx &e) {
    e.emit3(MIR_ANDS, e.reg_op(e.tmp0), e.gpr(e.n_field()), e.int_op(0xFFFF));
    e.emit3(MIR_ANDS, e.reg_op(e.tmp1), e.gpr(e.m_field()), e.int_op(0xFFFF));
    e.emit3(MIR_MULS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->macl), e.reg_op(e.tmp0));
}

static void emit_DMULSL(sh4_emit_ctx &e) {
    e.emit2(MIR_EXT32, e.reg_op(e.tmp0), e.gpr(e.n_field()));
    e.emit2(MIR_EXT32, e.reg_op(e.tmp1), e.gpr(e.m_field()));
    e.emit3(MIR_MUL, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->macl), e.reg_op(e.tmp0));
    e.emit3(MIR_RSH, e.reg_op(e.tmp1), e.reg_op(e.tmp0), e.int_op(32));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->mach), e.reg_op(e.tmp1));
}

static void emit_DMULUL(sh4_emit_ctx &e) {
    e.emit2(MIR_UEXT32, e.reg_op(e.tmp0), e.gpr(e.n_field()));
    e.emit2(MIR_UEXT32, e.reg_op(e.tmp1), e.gpr(e.m_field()));
    e.emit3(MIR_MUL, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->macl), e.reg_op(e.tmp0));
    e.emit3(MIR_URSH, e.reg_op(e.tmp1), e.reg_op(e.tmp0), e.int_op(32));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->mach), e.reg_op(e.tmp1));
}

static void emit_CMPSTR(sh4_emit_ctx &e) {
    e.emit3(MIR_XORS, e.reg_op(e.tmp0), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.emit2(MIR_MOV, e.reg_op(e.tmp3), e.int_op(0x01010101));
    e.emit3(MIR_SUBS, e.reg_op(e.tmp1), e.reg_op(e.tmp0), e.reg_op(e.tmp3));
    e.log_imm(MIR_XORS, e.reg_op(e.tmp2), e.reg_op(e.tmp0), 0xFFFFFFFF);
    e.emit3(MIR_ANDS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.reg_op(e.tmp2));
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), 0x80808080);
    e.emit3(MIR_NES, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.int_op(0));
    e.set_tbit(e.tmp1);
}

static void emit_ADDC(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.tmp0), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.emit2(MIR_MOV, e.reg_op(e.tmp1), e.tbit_op());
    e.emit3(MIR_UGTS, e.reg_op(e.tmp3), e.gpr(e.n_field()), e.reg_op(e.tmp0));
    e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit3(MIR_UGTS, e.reg_op(e.tmp2), e.reg_op(e.tmp0), e.gpr(e.n_field()));
    e.emit3(MIR_ORS, e.reg_op(e.tmp3), e.reg_op(e.tmp3), e.reg_op(e.tmp2));
    e.set_tbit(e.tmp3);
}

static void emit_SUBC(sh4_emit_ctx &e) {
    e.emit3(MIR_SUBS, e.reg_op(e.tmp0), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.emit2(MIR_MOV, e.reg_op(e.tmp1), e.tbit_op());
    e.emit3(MIR_ULTS, e.reg_op(e.tmp3), e.gpr(e.n_field()), e.reg_op(e.tmp0));
    e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit3(MIR_ULTS, e.reg_op(e.tmp2), e.reg_op(e.tmp0), e.gpr(e.n_field()));
    e.emit3(MIR_ORS, e.reg_op(e.tmp3), e.reg_op(e.tmp3), e.reg_op(e.tmp2));
    e.set_tbit(e.tmp3);
}

static void emit_ADDV(sh4_emit_ctx &e) {
    e.emit2(MIR_EXT32, e.reg_op(e.tmp0), e.gpr(e.n_field()));
    e.emit2(MIR_EXT32, e.reg_op(e.tmp1), e.gpr(e.m_field()));
    e.emit3(MIR_ADD, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit2(MIR_EXT32, e.reg_op(e.tmp3), e.reg_op(e.tmp0));
    e.emit3(MIR_NE, e.reg_op(e.tmp3), e.reg_op(e.tmp0), e.reg_op(e.tmp3));
    e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.set_tbit(e.tmp3);
}

static void emit_SUBV(sh4_emit_ctx &e) {
    e.emit2(MIR_EXT32, e.reg_op(e.tmp0), e.gpr(e.n_field()));
    e.emit2(MIR_EXT32, e.reg_op(e.tmp1), e.gpr(e.m_field()));
    e.emit3(MIR_SUB, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit2(MIR_EXT32, e.reg_op(e.tmp3), e.reg_op(e.tmp0));
    e.emit3(MIR_NE, e.reg_op(e.tmp3), e.reg_op(e.tmp0), e.reg_op(e.tmp3));
    e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.set_tbit(e.tmp3);
}

static void emit_NEGC(sh4_emit_ctx &e) {
    e.emit2(MIR_NEGS, e.reg_op(e.tmp0), e.gpr(e.m_field()));
    e.emit2(MIR_MOV, e.reg_op(e.tmp1), e.tbit_op());
    e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit3(MIR_NES, e.reg_op(e.tmp3), e.reg_op(e.tmp0), e.int_op(0));
    e.emit3(MIR_ULTS, e.reg_op(e.tmp2), e.reg_op(e.tmp0), e.gpr(e.n_field()));
    e.emit3(MIR_ORS, e.reg_op(e.tmp3), e.reg_op(e.tmp3), e.reg_op(e.tmp2));
    e.set_tbit(e.tmp3);
}

static void emit_DIV0S(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.cpu_field(e.layout->sr));
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), ~0x301);
    e.emit3(MIR_URSHS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(31));
    e.emit3(MIR_URSHS, e.reg_op(e.tmp2), e.gpr(e.m_field()), e.int_op(31));
    e.emit3(MIR_XORS, e.reg_op(e.tmp3), e.reg_op(e.tmp1), e.reg_op(e.tmp2));
    e.emit3(MIR_LSHS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.int_op(8));
    e.emit3(MIR_ORS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit3(MIR_LSHS, e.reg_op(e.tmp2), e.reg_op(e.tmp2), e.int_op(9));
    e.emit3(MIR_ORS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp2));
    e.emit3(MIR_ORS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp3));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->sr), e.reg_op(e.tmp0));
    e.reload_tbit();
}

static void emit_DIV1(sh4_emit_ctx &e) {
    e.flush_tbit();
    MIR_label_t Lsub = MIR_new_label(e.ctx), Ldone = MIR_new_label(e.ctx);
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.cpu_field(e.layout->sr));
    e.emit3(MIR_URSHS, e.reg_op(e.tmp1), e.gpr(e.n_field()), e.int_op(31));
    e.emit3(MIR_ANDS, e.reg_op(e.tmp2), e.reg_op(e.tmp0), e.int_op(1));
    e.emit3(MIR_LSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(1));
    e.emit3(MIR_ORS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.reg_op(e.tmp2));
    e.emit3(MIR_URSHS, e.reg_op(e.tmp2), e.reg_op(e.tmp0), e.int_op(8));
    e.emit3(MIR_ANDS, e.reg_op(e.tmp2), e.reg_op(e.tmp2), e.int_op(1));
    e.emit3(MIR_URSHS, e.reg_op(e.tmp3), e.reg_op(e.tmp0), e.int_op(9));
    e.emit3(MIR_ANDS, e.reg_op(e.tmp3), e.reg_op(e.tmp3), e.int_op(1));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BEQ, MIR_new_label_op(e.ctx, Lsub), e.reg_op(e.tmp2), e.reg_op(e.tmp3)));
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.gpr(e.n_field()));
    e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.emit3(MIR_ULTS, e.reg_op(e.tmp0), e.gpr(e.n_field()), e.reg_op(e.tmp0));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Ldone)));
    MIR_append_insn(e.ctx, e.func_item, Lsub);
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.gpr(e.n_field()));
    e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.gpr(e.m_field()));
    e.emit3(MIR_UGTS, e.reg_op(e.tmp0), e.gpr(e.n_field()), e.reg_op(e.tmp0));
    MIR_append_insn(e.ctx, e.func_item, Ldone);
    e.emit3(MIR_XORS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.reg_op(e.tmp0));
    e.emit3(MIR_XORS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.reg_op(e.tmp3));
    e.emit3(MIR_EQS, e.reg_op(e.tmp2), e.reg_op(e.tmp1), e.reg_op(e.tmp3));
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.cpu_field(e.layout->sr));
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), ~0x101);
    e.emit3(MIR_LSHS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.int_op(8));
    e.emit3(MIR_ORS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit3(MIR_ORS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp2));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->sr), e.reg_op(e.tmp0));
    e.reload_tbit();
}

struct sh4_div32_idiom {
    u32 prefix{}, count{}, lo{}, hi{}, divisor{};
    bool is_signed{};
};

static sh4_div32_idiom match_div32(const u16 *ops, u32 size, u32 known, const u32 *values) {
    sh4_div32_idiom out{};
    if (size < 65) return out;
    auto zero = [&](u32 reg) { return (known & (1u << reg)) && values[reg] == 0; };
    u32 pos = 0;
    if (ops[0] == 0x0019) { // DIV0U; (ROTCL lo; DIV1 divisor,hi) x32
        out.lo = (ops[1] >> 8) & 15;
        out.hi = (ops[2] >> 8) & 15;
        out.divisor = (ops[2] >> 4) & 15;
        if (!zero(out.hi)) return {};
    } else if ((ops[0] & 0xf00f) == 0x2007) {
        // DIV0S zero,lo; [MOVT sign]; SUBC hi,hi; SUBC zero,lo; DIV0S divisor,hi.
        out.is_signed = true;
        out.lo = (ops[0] >> 8) & 15;
        const u32 zero_reg = (ops[0] >> 4) & 15;
        if (!zero(zero_reg)) return {};
        pos = 1;
        const bool saves_sign = (ops[pos] & 0xf0ff) == 0x0029;
        const u32 sign_reg = (ops[pos] >> 8) & 15;
        if (saves_sign) pos++;
        out.hi = (ops[pos] >> 8) & 15;
        if (ops[pos++] != (0x300a | (out.hi << 8) | (out.hi << 4)) ||
            ops[pos++] != (0x300a | (out.lo << 8) | (zero_reg << 4))) return {};
        out.divisor = (ops[pos] >> 4) & 15;
        if (ops[pos] != (0x2007 | (out.hi << 8) | (out.divisor << 4)) ||
            zero_reg == out.lo || zero_reg == out.hi || zero_reg == out.divisor) return {};
        if (saves_sign && (sign_reg == zero_reg || sign_reg == out.lo ||
                           sign_reg == out.hi || sign_reg == out.divisor)) return {};
        out.prefix = pos;
    } else return {};
    if (out.lo == out.hi || out.lo == out.divisor || out.hi == out.divisor || size < pos + 65) return {};
    for (u32 i = 0; i < 32; i++) {
        if (ops[pos + 1 + i * 2] != (0x4024 | (out.lo << 8)) ||
            ops[pos + 2 + i * 2] != (0x3004 | (out.hi << 8) | (out.divisor << 4))) return {};
    }
    out.count = pos + 65;
    return out;
}

static void emit_div32(sh4_emit_ctx &e, const sh4_div32_idiom &d) {
    auto new_reg = [&](const char *name) {
        char buf[48];
        snprintf(buf, sizeof(buf), "div%08x_%u_%s", e.blk_start, e.cur_cell, name);
        return MIR_new_func_reg(e.ctx, e.func_item->u.func, MIR_T_I64, buf);
    };
    const auto a = new_reg("a"), an = new_reg("an"), m = new_reg("m"), sign = new_reg("sign"),
               amag = new_reg("amag"), dmag = new_reg("dmag"), q = new_reg("q"), rem = new_reg("rem"),
               qt = new_reg("qt"), t = new_reg("t"), Q = new_reg("Q"), tmp = new_reg("tmp"), sr = new_reg("sr");
    auto reg_op = [&](MIR_reg_t reg) { return e.reg_op(reg); };
    if (d.is_signed) {
        // Prepared hi is 0/-1 and lo is original dividend - sign(dividend).
        e.emit3(MIR_ANDS, reg_op(an), e.gpr(d.hi), e.int_op(1));
        e.emit3(MIR_ADDS, reg_op(a), e.gpr(d.lo), reg_op(an));
        e.emit3(MIR_URSHS, reg_op(m), e.gpr(d.divisor), e.int_op(31));
        e.emit3(MIR_XORS, reg_op(sign), reg_op(an), reg_op(m));
        e.emit2(MIR_NEGS, reg_op(tmp), reg_op(an));
        e.emit3(MIR_XORS, reg_op(amag), reg_op(a), reg_op(tmp));
        e.emit3(MIR_ADDS, reg_op(amag), reg_op(amag), reg_op(an));
        e.emit2(MIR_NEGS, reg_op(tmp), reg_op(m));
        e.emit3(MIR_XORS, reg_op(dmag), e.gpr(d.divisor), reg_op(tmp));
        e.emit3(MIR_ADDS, reg_op(dmag), reg_op(dmag), reg_op(m));
    } else {
        e.emit2(MIR_MOV, reg_op(an), e.int_op(0));
        e.emit2(MIR_MOV, reg_op(m), e.int_op(0));
        e.emit2(MIR_MOV, reg_op(sign), e.int_op(0));
        e.emit2(MIR_MOV, reg_op(a), e.gpr(d.lo));
        e.emit2(MIR_MOV, reg_op(amag), reg_op(a));
        e.emit2(MIR_MOV, reg_op(dmag), e.gpr(d.divisor));
    }
    // A zero divisor is not an SH4 exception: this idiom produces the all-one magnitude quotient.
    // x86 DIV traps; ARM UDIV returns a different value.
    MIR_label_t divided = MIR_new_label(e.ctx);
    e.emit2(MIR_MOV, reg_op(q), e.int_op(-1));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BEQS, MIR_new_label_op(e.ctx, divided), reg_op(dmag), e.int_op(0)));
    e.emit3(MIR_UDIVS, reg_op(q), reg_op(amag), reg_op(dmag));
    MIR_append_insn(e.ctx, e.func_item, divided);
    e.emit2(MIR_NEGS, reg_op(tmp), reg_op(sign));
    e.emit3(MIR_XORS, reg_op(q), reg_op(q), reg_op(tmp));
    e.emit3(MIR_ADDS, reg_op(q), reg_op(q), reg_op(sign));
    e.emit3(MIR_MULS, reg_op(tmp), reg_op(q), e.gpr(d.divisor));
    e.emit3(MIR_SUBS, reg_op(rem), reg_op(a), reg_op(tmp));

    // The exact *intermediate* state after the 32nd DIV1. All arithmetic is modulo 2^32:
    // qt=q-sign; T=qt&1; Q=M xor !T;
    // lo=(qt>>1)|(sign<<31); hi=rem-an+(an-Q)*abs(divisor).
    e.emit3(MIR_SUBS, reg_op(qt), reg_op(q), reg_op(sign));
    e.emit3(MIR_ANDS, reg_op(t), reg_op(qt), e.int_op(1));
    e.emit3(MIR_XORS, reg_op(Q), reg_op(m), reg_op(t));
    e.emit3(MIR_XORS, reg_op(Q), reg_op(Q), e.int_op(1));
    e.emit3(MIR_SUBS, reg_op(tmp), reg_op(an), reg_op(Q));
    e.emit3(MIR_MULS, reg_op(tmp), reg_op(tmp), reg_op(dmag));
    e.emit3(MIR_SUBS, e.gpr(d.hi), reg_op(rem), reg_op(an));
    e.emit3(MIR_ADDS, e.gpr(d.hi), e.gpr(d.hi), reg_op(tmp));
    e.emit3(MIR_URSHS, e.gpr(d.lo), reg_op(qt), e.int_op(1));
    e.emit3(MIR_LSHS, reg_op(tmp), reg_op(sign), e.int_op(31));
    e.emit3(MIR_ORS, e.gpr(d.lo), e.gpr(d.lo), reg_op(tmp));
    e.emit2(MIR_MOV, reg_op(sr), e.cpu_field(e.layout->sr));
    e.emit3(MIR_ANDS, reg_op(sr), reg_op(sr), e.int_op(~0x301));
    e.emit3(MIR_LSHS, reg_op(tmp), reg_op(Q), e.int_op(8));
    e.emit3(MIR_ORS, reg_op(sr), reg_op(sr), reg_op(tmp));
    e.emit3(MIR_LSHS, reg_op(tmp), reg_op(m), e.int_op(9));
    e.emit3(MIR_ORS, reg_op(sr), reg_op(sr), reg_op(tmp));
    e.emit3(MIR_ORS, reg_op(sr), reg_op(sr), reg_op(t));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->sr), reg_op(sr));
    e.set_tbit(t);
}

static void emit_SHLD(sh4_emit_ctx &e) {
    MIR_label_t Lneg = MIR_new_label(e.ctx), Lshift_right = MIR_new_label(e.ctx), Lend = MIR_new_label(e.ctx);
    e.emit3(MIR_ANDS, e.reg_op(e.tmp0), e.gpr(e.m_field()), e.int_op(0x1F));
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp1), e.gpr(e.m_field()), 0x80000000);
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lneg), e.reg_op(e.tmp1), e.int_op(0)));
    e.emit3(MIR_LSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.reg_op(e.tmp0));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lend)));
    MIR_append_insn(e.ctx, e.func_item, Lneg);
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lshift_right), e.reg_op(e.tmp0), e.int_op(0)));
    e.emit2(MIR_MOV, e.gpr(e.n_field()), e.int_op(0));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lend)));
    MIR_append_insn(e.ctx, e.func_item, Lshift_right);
    e.emit2(MIR_MOV, e.reg_op(e.tmp1), e.int_op(32));
    e.emit3(MIR_SUBS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.reg_op(e.tmp0));
    e.emit3(MIR_URSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.reg_op(e.tmp1));
    MIR_append_insn(e.ctx, e.func_item, Lend);
}

static void emit_SHAD(sh4_emit_ctx &e) {
    MIR_label_t Lneg = MIR_new_label(e.ctx), Lshift_right = MIR_new_label(e.ctx), Lend = MIR_new_label(e.ctx);
    e.emit3(MIR_ANDS, e.reg_op(e.tmp0), e.gpr(e.m_field()), e.int_op(0x1F));
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp1), e.gpr(e.m_field()), 0x80000000);
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lneg), e.reg_op(e.tmp1), e.int_op(0)));
    e.emit3(MIR_LSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.reg_op(e.tmp0));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lend)));
    MIR_append_insn(e.ctx, e.func_item, Lneg);
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lshift_right), e.reg_op(e.tmp0), e.int_op(0)));
    e.emit3(MIR_RSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(31));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lend)));
    MIR_append_insn(e.ctx, e.func_item, Lshift_right);
    e.emit2(MIR_MOV, e.reg_op(e.tmp1), e.int_op(32));
    e.emit3(MIR_SUBS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.reg_op(e.tmp0));
    e.emit3(MIR_RSHS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.reg_op(e.tmp1));
    MIR_append_insn(e.ctx, e.func_item, Lend);
}

static void emit_ADDIMM(sh4_emit_ctx &e) { e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(e.simm())); }

static void emit_CMPEQIMM(sh4_emit_ctx &e) {
    e.emit3(MIR_EQS, e.reg_op(e.tmp1), e.gpr(0), e.int_op(e.simm()));
    e.set_tbit(e.tmp1);
}

static void emit_TSTIMM(sh4_emit_ctx &e) {
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp0), e.gpr(0), e.zimm());
    e.emit3(MIR_EQS, e.reg_op(e.tmp1), e.reg_op(e.tmp0), e.int_op(0));
    e.set_tbit(e.tmp1);
}

static void emit_ANDIMM(sh4_emit_ctx &e) { e.log_imm(MIR_ANDS, e.gpr(0), e.gpr(0), e.zimm()); }
static void emit_XORIMM(sh4_emit_ctx &e) { e.log_imm(MIR_XORS, e.gpr(0), e.gpr(0), e.zimm()); }
static void emit_ORIMM(sh4_emit_ctx &e) { e.log_imm(MIR_ORS, e.gpr(0), e.gpr(0), e.zimm()); }

static void emit_MOVCAL(sh4_emit_ctx &e) { e.emit_store(e.gpr_reg[e.n_field()], 4, e.gpr_reg[0]); }

static void emit_TASB(sh4_emit_ctx &e) {
    e.emit_load(e.gpr_reg[e.n_field()], 1, e.tval);
    e.emit3(MIR_EQS, e.reg_op(e.tmp1), e.reg_op(e.tval), e.int_op(0));
    e.set_tbit(e.tmp1);
    e.emit3(MIR_ORS, e.reg_op(e.tmp0), e.reg_op(e.tval), e.int_op(0x80));
    e.emit_store(e.gpr_reg[e.n_field()], 1, e.tmp0);
}

static void emit_MACX(sh4_emit_ctx &e) {
    i32 size = ((e.op & 0xF00F) == 0x000F) ? 4 : 2;
    e.emit_load(e.gpr_reg[e.n_field()], size, e.tmp0);
    if (size == 4) e.emit2(MIR_EXT32, e.reg_op(e.tmp0), e.reg_op(e.tmp0));
    e.emit_load(e.gpr_reg[e.m_field()], size, e.tmp1);
    if (size == 4) e.emit2(MIR_EXT32, e.reg_op(e.tmp1), e.reg_op(e.tmp1));
    e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(size));
    e.emit3(MIR_ADDS, e.gpr(e.m_field()), e.gpr(e.m_field()), e.int_op(size));
    e.emit3(MIR_MUL, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit2(MIR_MOV, e.reg_op(e.tmp1), MIR_new_mem_op(e.ctx, MIR_T_U32, e.layout->mach, e.cpu, 0, 1));
    e.emit3(MIR_LSH, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.int_op(32));
    e.emit2(MIR_MOV, e.reg_op(e.tmp2), MIR_new_mem_op(e.ctx, MIR_T_U32, e.layout->macl, e.cpu, 0, 1));
    e.emit3(MIR_OR, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.reg_op(e.tmp2));
    e.emit3(MIR_ADD, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->macl), e.reg_op(e.tmp0));
    e.emit3(MIR_RSH, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(32));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->mach), e.reg_op(e.tmp0));
}
static constexpr u32 no_lit_off = 0xFFFF'FFFFu;
// Within one TLB page, PA is contiguous.
static inline u32 mmu_lit_off(const sh4_emit_ctx &e, u32 addr) {
    if (e.nofast && !e.lit_pg_mask) return no_lit_off;
    u32 page_mask = e.lit_pg_mask ? e.lit_pg_mask : 0x3FFu;
    if ((addr & ~page_mask) != (e.blk_start & ~page_mask)) return no_lit_off;
    return ((e.blk_off & ~page_mask) | (addr & page_mask)) & 0x00FF'FFFFu;
}

static void emit_MOVx_RAMG(sh4_emit_ctx &e) {
    bool is_long = (e.op & 0xF000) == 0xD000;
    u32 pc = e.cur_pc();
    u32 addr = is_long ? (((pc & 0xFFFFFFFCu) + static_cast<u32>(e.op & 0xFF) * 4) + 4) : (pc + static_cast<u32>(e.op & 0xFF) * 2 + 4);
    u32 pa = addr & 0x1FFFFFFFu;
    if (!e.mmu && e.ram_ptr && static_cast<u32>(pa - 0x0C000000u) < 0x02000000u) {
        u8 *lit_ptr = static_cast<u8 *>(e.ram_ptr) + (pa & 0x00FFFFFFu);
        if (e.bake_state && e.bake_state(pa & 0x00FFFFFFu) == 1) {
            i64 literal = is_long ? static_cast<i64>(*reinterpret_cast<const u32 *>(lit_ptr))
                        : static_cast<i64>(sign_extend<16>(*reinterpret_cast<const u16 *>(lit_ptr)));
            e.emit2(MIR_MOV, e.gpr(e.n_field()), e.int_op(literal));
            return;
        }
        e.emit2(MIR_MOV, e.reg_op(e.tptr), e.int_op(reinterpret_cast<i64>(lit_ptr)));
        if (is_long) e.emit2(MIR_MOV, e.gpr(e.n_field()), MIR_new_mem_op(e.ctx, MIR_T_U32, 0, e.tptr, 0, 1));
        else e.emit2(MIR_MOV, e.gpr(e.n_field()), MIR_new_mem_op(e.ctx, MIR_T_I16, 0, e.tptr, 0, 1));
    } else if (e.mmu && e.ram_ptr && mmu_lit_off(e, addr) != no_lit_off) {
        // A literal in the same TLB PAGE as the code shares the code's mapping.
        u32 lit_off = mmu_lit_off(e, addr);
        u8 *lit_ptr = static_cast<u8 *>(e.ram_ptr) + (lit_off);
        e.emit2(MIR_MOV, e.reg_op(e.tptr), e.int_op(reinterpret_cast<i64>(lit_ptr)));
        if (is_long) e.emit2(MIR_MOV, e.gpr(e.n_field()), MIR_new_mem_op(e.ctx, MIR_T_U32, 0, e.tptr, 0, 1));
        else e.emit2(MIR_MOV, e.gpr(e.n_field()), MIR_new_mem_op(e.ctx, MIR_T_I16, 0, e.tptr, 0, 1));
    } else {
        e.emit2(MIR_MOV, e.reg_op(e.taddr), e.int_op(static_cast<i64>(addr)));
        e.emit_load(e.taddr, is_long ? 4 : 2, e.gpr_reg[e.n_field()]);
    }
}

static void emit_MOVBL(sh4_emit_ctx &e) { e.emit_load(e.gpr_reg[e.m_field()], 1, e.gpr_reg[e.n_field()]); }
static void emit_MOVWL(sh4_emit_ctx &e) { e.emit_load(e.gpr_reg[e.m_field()], 2, e.gpr_reg[e.n_field()]); }
static void emit_MOVLL(sh4_emit_ctx &e) { e.emit_load(e.gpr_reg[e.m_field()], 4, e.gpr_reg[e.n_field()]); }

static void emit_MOVBP(sh4_emit_ctx &e) {
    e.emit_load(e.gpr_reg[e.m_field()], 1, e.gpr_reg[e.n_field()]);
    if (e.n_field() != e.m_field()) e.emit3(MIR_ADDS, e.gpr(e.m_field()), e.gpr(e.m_field()), e.int_op(1));
}

static void emit_MOVWP(sh4_emit_ctx &e) {
    e.emit_load(e.gpr_reg[e.m_field()], 2, e.gpr_reg[e.n_field()]);
    if (e.n_field() != e.m_field()) e.emit3(MIR_ADDS, e.gpr(e.m_field()), e.gpr(e.m_field()), e.int_op(2));
}

static void emit_MOVLP(sh4_emit_ctx &e) {
    e.emit_load(e.gpr_reg[e.m_field()], 4, e.gpr_reg[e.n_field()]);
    if (e.n_field() != e.m_field()) e.emit3(MIR_ADDS, e.gpr(e.m_field()), e.gpr(e.m_field()), e.int_op(4));
}

static void emit_MOVBS(sh4_emit_ctx &e) { e.emit_store(e.gpr_reg[e.n_field()], 1, e.gpr_reg[e.m_field()]); }
static void emit_MOVWS(sh4_emit_ctx &e) { e.emit_store(e.gpr_reg[e.n_field()], 2, e.gpr_reg[e.m_field()]); }
static void emit_MOVLS(sh4_emit_ctx &e) { e.emit_store(e.gpr_reg[e.n_field()], 4, e.gpr_reg[e.m_field()]); }

static void emit_MOVBM(sh4_emit_ctx &e) {
    e.emit3(MIR_SUBS, e.reg_op(e.taddr), e.gpr(e.n_field()), e.int_op(1));
    e.emit_store(e.taddr, 1, e.gpr_reg[e.m_field()]);
    e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(1));
}

static void emit_MOVWM(sh4_emit_ctx &e) {
    e.emit3(MIR_SUBS, e.reg_op(e.taddr), e.gpr(e.n_field()), e.int_op(2));
    e.emit_store(e.taddr, 2, e.gpr_reg[e.m_field()]);
    e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(2));
}

static void emit_MOVLM(sh4_emit_ctx &e) {
    e.emit3(MIR_SUBS, e.reg_op(e.taddr), e.gpr(e.n_field()), e.int_op(4));
    e.emit_store(e.taddr, 4, e.gpr_reg[e.m_field()]);
    e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(4));
}

static void emit_MOVBL0(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(0), e.gpr(e.m_field()));
    e.emit_load(e.taddr, 1, e.gpr_reg[e.n_field()]);
}

static void emit_MOVWL0(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(0), e.gpr(e.m_field()));
    e.emit_load(e.taddr, 2, e.gpr_reg[e.n_field()]);
}

static void emit_MOVLL0(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(0), e.gpr(e.m_field()));
    e.emit_load(e.taddr, 4, e.gpr_reg[e.n_field()]);
}

static void emit_MOVBS0(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(0), e.gpr(e.n_field()));
    e.emit_store(e.taddr, 1, e.gpr_reg[e.m_field()]);
}

static void emit_MOVWS0(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(0), e.gpr(e.n_field()));
    e.emit_store(e.taddr, 2, e.gpr_reg[e.m_field()]);
}

static void emit_MOVLS0(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(0), e.gpr(e.n_field()));
    e.emit_store(e.taddr, 4, e.gpr_reg[e.m_field()]);
}

static void emit_MOVLL4(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(e.m_field()), e.int_op(e.disp() * 4));
    e.emit_load(e.taddr, 4, e.gpr_reg[e.n_field()]);
}

static void emit_MOVLS4(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(e.n_field()), e.int_op(e.disp() * 4));
    e.emit_store(e.taddr, 4, e.gpr_reg[e.m_field()]);
}

static void emit_MOVBL4(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(e.m_field()), e.int_op(e.disp()));
    e.emit_load(e.taddr, 1, e.gpr_reg[0]);
}

static void emit_MOVWL4(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(e.m_field()), e.int_op(e.disp() * 2));
    e.emit_load(e.taddr, 2, e.gpr_reg[0]);
}

static void emit_MOVBS4(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(e.m_field()), e.int_op(e.disp()));
    e.emit_store(e.taddr, 1, e.gpr_reg[0]);
}

static void emit_MOVWS4(sh4_emit_ctx &e) {
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(e.m_field()), e.int_op(e.disp() * 2));
    e.emit_store(e.taddr, 2, e.gpr_reg[0]);
}

static void emit_MOVBLG(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.cpu_field(e.layout->gbr));
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.reg_op(e.taddr), e.int_op(e.zimm() * 1));
    e.emit_load(e.taddr, 1, e.gpr_reg[0]);
}

static void emit_MOVWLG(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.cpu_field(e.layout->gbr));
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.reg_op(e.taddr), e.int_op(e.zimm() * 2));
    e.emit_load(e.taddr, 2, e.gpr_reg[0]);
}

static void emit_MOVLLG(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.cpu_field(e.layout->gbr));
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.reg_op(e.taddr), e.int_op(e.zimm() * 4));
    e.emit_load(e.taddr, 4, e.gpr_reg[0]);
}

static void emit_MOVBSG(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.cpu_field(e.layout->gbr));
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.reg_op(e.taddr), e.int_op(e.zimm() * 1));
    e.emit_store(e.taddr, 1, e.gpr_reg[0]);
}

static void emit_MOVWSG(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.cpu_field(e.layout->gbr));
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.reg_op(e.taddr), e.int_op(e.zimm() * 2));
    e.emit_store(e.taddr, 2, e.gpr_reg[0]);
}

static void emit_MOVLSG(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.cpu_field(e.layout->gbr));
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.reg_op(e.taddr), e.int_op(e.zimm() * 4));
    e.emit_store(e.taddr, 4, e.gpr_reg[0]);
}

static void emit_TSTB_GBR(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.cpu_field(e.layout->gbr));
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.reg_op(e.taddr), e.gpr(0));
    e.emit_load(e.taddr, 1, e.tmp0);
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.zimm());
    e.emit3(MIR_EQS, e.reg_op(e.tmp1), e.reg_op(e.tmp0), e.int_op(0));
    e.set_tbit(e.tmp1);
}

static void emit_ANDB_GBR(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.cpu_field(e.layout->gbr));
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.reg_op(e.taddr), e.gpr(0));
    e.emit_load(e.taddr, 1, e.tmp0);
    e.log_imm(MIR_ANDS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.zimm());
    e.emit_store(e.taddr, 1, e.tmp0);
}

static void emit_XORB_GBR(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.cpu_field(e.layout->gbr));
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.reg_op(e.taddr), e.gpr(0));
    e.emit_load(e.taddr, 1, e.tmp0);
    e.log_imm(MIR_XORS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.zimm());
    e.emit_store(e.taddr, 1, e.tmp0);
}

static void emit_ORB_GBR(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.cpu_field(e.layout->gbr));
    e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.reg_op(e.taddr), e.gpr(0));
    e.emit_load(e.taddr, 1, e.tmp0);
    e.log_imm(MIR_ORS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.zimm());
    e.emit_store(e.taddr, 1, e.tmp0);
}

static void emit_STS(sh4_emit_ctx &e) {
    i64 sysreg_off = (e.op_without_n() == 0x000A) ? e.layout->mach : (e.op_without_n() == 0x001A) ? e.layout->macl : (e.op_without_n() == 0x002A)                                                            ? e.layout->pr : e.layout->fpul;
    e.emit2(MIR_MOV, e.gpr(e.n_field()), MIR_new_mem_op(e.ctx, MIR_T_I32, sysreg_off, e.cpu, 0, 1));
}

static void emit_LDS(sh4_emit_ctx &e) {
    i64 sysreg_off = (e.op_without_n() == 0x400A) ? e.layout->mach : (e.op_without_n() == 0x401A) ? e.layout->macl : (e.op_without_n() == 0x402A)                                                            ? e.layout->pr : e.layout->fpul;
    e.emit2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, sysreg_off, e.cpu, 0, 1), e.gpr(e.n_field()));
}

static void emit_STSL(sh4_emit_ctx &e) {
    i64 sysreg_off = (e.op_without_n() == 0x4002) ? e.layout->mach : (e.op_without_n() == 0x4012) ? e.layout->macl : (e.op_without_n() == 0x4022)                                                            ? e.layout->pr : e.layout->fpul;
    e.emit3(MIR_SUBS, e.reg_op(e.taddr), e.gpr(e.n_field()), e.int_op(4));
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), MIR_new_mem_op(e.ctx, MIR_T_I32, sysreg_off, e.cpu, 0, 1));
    e.emit_store(e.taddr, 4, e.tmp0);
    e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(4));
}

static void emit_LDSL(sh4_emit_ctx &e) {
    i64 sysreg_off = (e.op_without_n() == 0x4006) ? e.layout->mach : (e.op_without_n() == 0x4016) ? e.layout->macl : (e.op_without_n() == 0x4026)                                                            ? e.layout->pr : e.layout->fpul;
    e.emit_load(e.gpr_reg[e.n_field()], 4, e.tmp0);
    e.emit2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, sysreg_off, e.cpu, 0, 1), e.reg_op(e.tmp0));
    e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(4));
}

// 0x4X36 = lds.l @Rm+,SGR, undocumented selector 3.
static void emit_LDSMSGR(sh4_emit_ctx &e) {
    e.emit_load(e.gpr_reg[e.n_field()], 4, e.tmp0);
    e.emit2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, e.layout->sgr, e.cpu, 0, 1), e.reg_op(e.tmp0));
    e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(4));
}

static void emit_STC(sh4_emit_ctx &e) {
    if (e.op_without_n() == 0x0002) e.flush_tbit();
    i64 sysreg_off = (e.op_without_n() == 0x0012) ? e.layout->gbr : (e.op_without_n() == 0x0002) ? e.layout->sr : (e.op_without_n() == 0x0022)                                                           ? e.layout->vbr :
             (e.op_without_n() == 0x0032)                                                           ? e.layout->ssr : (e.op_without_n() == 0x003A)                                                           ? e.layout->sgr : (e.op_without_n() == 0x0042)                                                           ? e.layout->spc :
             (e.op_without_n() == 0x00FA)                                                           ? e.layout->dbr : e.layout->fpscr; // 0x006A = STS FPSCR,Rn
    e.emit2(MIR_MOV, e.gpr(e.n_field()), MIR_new_mem_op(e.ctx, MIR_T_I32, sysreg_off, e.cpu, 0, 1));
}

static void emit_LDC(sh4_emit_ctx &e) { // LDC Rm,{GBR,VBR,SSR,SPC,DBR}
    i64 sysreg_off = (e.op_without_n() == 0x401E) ? e.layout->gbr : (e.op_without_n() == 0x402E) ? e.layout->vbr : (e.op_without_n() == 0x403E)                                                           ? e.layout->ssr :
             (e.op_without_n() == 0x404E)                                                           ? e.layout->spc : e.layout->dbr;
    e.emit2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, sysreg_off, e.cpu, 0, 1), e.gpr(e.n_field()));
}

static void emit_STCL(sh4_emit_ctx &e) { // STC.L {GBR,SR,VBR,SSR,SGR,SPC,DBR},@-Rn + STS.L FPSCR,@-Rn
    if (e.op_without_n() == 0x4003) e.flush_tbit();
    i64 sysreg_off = (e.op_without_n() == 0x4013) ? e.layout->gbr : (e.op_without_n() == 0x4003) ? e.layout->sr : (e.op_without_n() == 0x4023)                                                           ? e.layout->vbr :
             (e.op_without_n() == 0x4033)                                                           ? e.layout->ssr : (e.op_without_n() == 0x4032)                                                           ? e.layout->sgr : (e.op_without_n() == 0x4043)                                                           ? e.layout->spc :
             (e.op_without_n() == 0x40F2)                                                           ? e.layout->dbr : e.layout->fpscr;
    e.emit3(MIR_SUBS, e.reg_op(e.taddr), e.gpr(e.n_field()), e.int_op(4));
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), MIR_new_mem_op(e.ctx, MIR_T_I32, sysreg_off, e.cpu, 0, 1));
    e.emit_store(e.taddr, 4, e.tmp0);
    e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(4));
}

static void emit_LDCL(sh4_emit_ctx &e) {
    i64 sysreg_off = (e.op_without_n() == 0x4017) ? e.layout->gbr : (e.op_without_n() == 0x4027) ? e.layout->vbr : (e.op_without_n() == 0x4037)                                                           ? e.layout->ssr :
             (e.op_without_n() == 0x4047)                                                           ? e.layout->spc : e.layout->dbr; // 0x40F6 = DBR
    e.emit_load(e.gpr_reg[e.n_field()], 4, e.tmp0);
    e.emit2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, sysreg_off, e.cpu, 0, 1), e.reg_op(e.tmp0));
    e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(4));
}

static void emit_LDC_RBANK(sh4_emit_ctx &e) {
    u32 idx = (e.op >> 4) & 7;
    e.emit2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, e.layout->rbank + static_cast<i64>(idx) * 4, e.cpu, 0, 1), e.gpr(e.n_field()));
}

static void emit_STC_RBANK(sh4_emit_ctx &e) {
    u32 idx = (e.op >> 4) & 7;
    e.emit2(MIR_MOV, e.gpr(e.n_field()), MIR_new_mem_op(e.ctx, MIR_T_I32, e.layout->rbank + static_cast<i64>(idx) * 4, e.cpu, 0, 1));
}

static void emit_LDCL_RBANK(sh4_emit_ctx &e) {
    u32 idx = (e.op >> 4) & 7;
    e.emit_load(e.gpr_reg[e.n_field()], 4, e.tmp0);
    e.emit2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, e.layout->rbank + static_cast<i64>(idx) * 4, e.cpu, 0, 1), e.reg_op(e.tmp0));
    e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(4));
}

static void emit_STCL_RBANK(sh4_emit_ctx &e) {
    u32 idx = (e.op >> 4) & 7;
    e.emit3(MIR_SUBS, e.reg_op(e.taddr), e.gpr(e.n_field()), e.int_op(4));
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), MIR_new_mem_op(e.ctx, MIR_T_I32, e.layout->rbank + static_cast<i64>(idx) * 4, e.cpu, 0, 1));
    e.emit_store(e.taddr, 4, e.tmp0);
    e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(4));
}

static void emit_FADD(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.emit2(MIR_DMOV, e.reg_op(e.dt0), e.DRf(e.dr_n_field()));
        e.emit2(MIR_DMOV, e.reg_op(e.dt1), e.DRf(e.dr_m_field()));
        e.emit3(MIR_DADD, e.reg_op(e.dt0), e.reg_op(e.dt0), e.reg_op(e.dt1));
        e.emit2(MIR_DMOV, e.DRf(e.dr_n_field()), e.reg_op(e.dt0));
    } else {
        e.emit2(MIR_FMOV, e.reg_op(e.ft0), e.FRf(e.n_field()));
        e.emit2(MIR_FMOV, e.reg_op(e.ft1), e.FRf(e.m_field()));
        e.emit3(MIR_FADD, e.reg_op(e.ft0), e.reg_op(e.ft0), e.reg_op(e.ft1));
        e.emit2(MIR_FMOV, e.FRf(e.n_field()), e.reg_op(e.ft0));
    }
}

static void emit_FSUB(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.emit2(MIR_DMOV, e.reg_op(e.dt0), e.DRf(e.dr_n_field()));
        e.emit2(MIR_DMOV, e.reg_op(e.dt1), e.DRf(e.dr_m_field()));
        e.emit3(MIR_DSUB, e.reg_op(e.dt0), e.reg_op(e.dt0), e.reg_op(e.dt1));
        e.emit2(MIR_DMOV, e.DRf(e.dr_n_field()), e.reg_op(e.dt0));
    } else {
        e.emit2(MIR_FMOV, e.reg_op(e.ft0), e.FRf(e.n_field()));
        e.emit2(MIR_FMOV, e.reg_op(e.ft1), e.FRf(e.m_field()));
        e.emit3(MIR_FSUB, e.reg_op(e.ft0), e.reg_op(e.ft0), e.reg_op(e.ft1));
        e.emit2(MIR_FMOV, e.FRf(e.n_field()), e.reg_op(e.ft0));
    }
}

static void emit_FMUL(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.emit2(MIR_DMOV, e.reg_op(e.dt0), e.DRf(e.dr_n_field()));
        e.emit2(MIR_DMOV, e.reg_op(e.dt1), e.DRf(e.dr_m_field()));
        e.emit3(MIR_DMUL, e.reg_op(e.dt0), e.reg_op(e.dt0), e.reg_op(e.dt1));
        e.emit2(MIR_DMOV, e.DRf(e.dr_n_field()), e.reg_op(e.dt0));
    } else {
        e.emit2(MIR_FMOV, e.reg_op(e.ft0), e.FRf(e.n_field()));
        e.emit2(MIR_FMOV, e.reg_op(e.ft1), e.FRf(e.m_field()));
        e.emit3(MIR_FMUL, e.reg_op(e.ft0), e.reg_op(e.ft0), e.reg_op(e.ft1));
        e.emit2(MIR_FMOV, e.FRf(e.n_field()), e.reg_op(e.ft0));
    }
}

static void emit_FDIV(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.emit2(MIR_DMOV, e.reg_op(e.dt0), e.DRf(e.dr_n_field()));
        e.emit2(MIR_DMOV, e.reg_op(e.dt1), e.DRf(e.dr_m_field()));
        e.emit3(MIR_DDIV, e.reg_op(e.dt0), e.reg_op(e.dt0), e.reg_op(e.dt1));
        e.emit2(MIR_DMOV, e.DRf(e.dr_n_field()), e.reg_op(e.dt0));
    } else {
        e.emit2(MIR_FMOV, e.reg_op(e.ft0), e.FRf(e.n_field()));
        e.emit2(MIR_FMOV, e.reg_op(e.ft1), e.FRf(e.m_field()));
        e.emit3(MIR_FDIV, e.reg_op(e.ft0), e.reg_op(e.ft0), e.reg_op(e.ft1));
        e.emit2(MIR_FMOV, e.FRf(e.n_field()), e.reg_op(e.ft0));
    }
}

static void emit_FCMPEQ(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.DRu(e.dr_n_field()));
        e.emit2(MIR_MOV, e.reg_op(e.tmp3), e.DRu(e.dr_m_field()));
        e.emit3(MIR_EQ, e.reg_op(e.tmp1), e.reg_op(e.tmp0), e.reg_op(e.tmp3));
        e.set_tbit(e.tmp1);
    } else {
        e.emit2(MIR_FMOV, e.reg_op(e.ft0), e.FRf(e.n_field()));
        e.emit2(MIR_FMOV, e.reg_op(e.ft1), e.FRf(e.m_field()));
        e.emit3(MIR_FEQ, e.reg_op(e.tmp1), e.reg_op(e.ft0), e.reg_op(e.ft1));
        e.set_tbit(e.tmp1);
    }
}

static void emit_FCMPGT(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.emit2(MIR_DMOV, e.reg_op(e.dt0), e.DRf(e.dr_n_field()));
        e.emit2(MIR_DMOV, e.reg_op(e.dt1), e.DRf(e.dr_m_field()));
        e.emit3(MIR_DGT, e.reg_op(e.tmp1), e.reg_op(e.dt0), e.reg_op(e.dt1));
        e.set_tbit(e.tmp1);
    } else {
        e.emit2(MIR_FMOV, e.reg_op(e.ft0), e.FRf(e.n_field()));
        e.emit2(MIR_FMOV, e.reg_op(e.ft1), e.FRf(e.m_field()));
        e.emit3(MIR_FGT, e.reg_op(e.tmp1), e.reg_op(e.ft0), e.reg_op(e.ft1));
        e.set_tbit(e.tmp1);
    }
}

static void emit_FMOVREG(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.DRX(e.m_field()));
        e.emit2(MIR_MOV, e.DRX(e.n_field()), e.reg_op(e.tmp0));
    } else {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.FRu(e.m_field()));
        e.emit2(MIR_MOV, e.FRu(e.n_field()), e.reg_op(e.tmp0));
    }
}

static void emit_FNEG(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.DRu(e.dr_n_field()));
        e.log_imm(MIR_XOR, e.reg_op(e.tmp0), e.reg_op(e.tmp0), static_cast<i64>(0x8000000000000000ULL));
        e.emit2(MIR_MOV, e.DRu(e.dr_n_field()), e.reg_op(e.tmp0));
    } else {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.FRu(e.n_field()));
        e.log_imm(MIR_XORS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), 0x80000000);
        e.emit2(MIR_MOV, e.FRu(e.n_field()), e.reg_op(e.tmp0));
    }
}

static void emit_FABS(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.DRu(e.dr_n_field()));
        e.log_imm(MIR_AND, e.reg_op(e.tmp0), e.reg_op(e.tmp0), static_cast<i64>(0x7FFFFFFFFFFFFFFFULL));
        e.emit2(MIR_MOV, e.DRu(e.dr_n_field()), e.reg_op(e.tmp0));
    } else {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.FRu(e.n_field()));
        e.log_imm(MIR_ANDS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), 0x7FFFFFFF);
        e.emit2(MIR_MOV, e.FRu(e.n_field()), e.reg_op(e.tmp0));
    }
}

static void emit_FLDI0(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(0));
    e.emit2(MIR_MOV, e.FRu(e.n_field()), e.reg_op(e.tmp0));
}

static void emit_FLDI1(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(0x3F800000));
    e.emit2(MIR_MOV, e.FRu(e.n_field()), e.reg_op(e.tmp0));
}

static void emit_FMOVSL(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.emit2(MIR_MOV, e.reg_op(e.taddr), e.gpr(e.m_field()));
        e.emit_load_pair32(e.taddr, e.tmp0, e.tmp1);
        e.emit3(MIR_LSH, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(32));
        e.emit3(MIR_OR, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
        e.emit2(MIR_MOV, e.DRX(e.n_field()), e.reg_op(e.tmp0));
    } else {
        e.emit2(MIR_MOV, e.reg_op(e.taddr), e.gpr(e.m_field()));
        e.emit_load(e.taddr, 4, e.tmp0);
        e.emit2(MIR_MOV, e.FRu(e.n_field()), e.reg_op(e.tmp0));
    }
}

static void emit_FMOVSLP(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.emit2(MIR_MOV, e.reg_op(e.taddr), e.gpr(e.m_field()));
        e.emit_load_pair32(e.taddr, e.tmp0, e.tmp1);
        e.emit3(MIR_LSH, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(32));
        e.emit3(MIR_OR, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
        e.emit2(MIR_MOV, e.DRX(e.n_field()), e.reg_op(e.tmp0));
        e.emit3(MIR_ADDS, e.gpr(e.m_field()), e.gpr(e.m_field()), e.int_op(8));
    } else {
        e.emit2(MIR_MOV, e.reg_op(e.taddr), e.gpr(e.m_field()));
        e.emit_load(e.taddr, 4, e.tmp0);
        e.emit2(MIR_MOV, e.FRu(e.n_field()), e.reg_op(e.tmp0));
        e.emit3(MIR_ADDS, e.gpr(e.m_field()), e.gpr(e.m_field()), e.int_op(4));
    }
}

static void emit_FMOVSL0(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(0), e.gpr(e.m_field()));
        e.emit_load_pair32(e.taddr, e.tmp0, e.tmp1);
        e.emit3(MIR_LSH, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(32));
        e.emit3(MIR_OR, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.reg_op(e.tmp1));
        e.emit2(MIR_MOV, e.DRX(e.n_field()), e.reg_op(e.tmp0));
    } else {
        e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(0), e.gpr(e.m_field()));
        e.emit_load(e.taddr, 4, e.tmp0);
        e.emit2(MIR_MOV, e.FRu(e.n_field()), e.reg_op(e.tmp0));
    }
}

static void emit_FMOVSS(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.DRX(e.m_field()));
        e.emit3(MIR_URSH, e.reg_op(e.tmp1), e.reg_op(e.tmp0), e.int_op(32));
        e.emit2(MIR_MOV, e.reg_op(e.taddr), e.gpr(e.n_field()));
        e.emit_store_pair32(e.taddr, e.tmp1, e.tmp0);
    } else {
        e.emit2(MIR_MOV, e.reg_op(e.taddr), e.gpr(e.n_field()));
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.FRu(e.m_field()));
        e.emit_store(e.taddr, 4, e.tmp0);
    }
}

static void emit_FMOVSSM(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.emit3(MIR_SUBS, e.reg_op(e.taddr), e.gpr(e.n_field()), e.int_op(8));
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.DRX(e.m_field()));
        e.emit3(MIR_URSH, e.reg_op(e.tmp1), e.reg_op(e.tmp0), e.int_op(32));
        e.emit_store_pair32(e.taddr, e.tmp1, e.tmp0);
        e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(8));
    } else {
        e.emit3(MIR_SUBS, e.reg_op(e.taddr), e.gpr(e.n_field()), e.int_op(4));
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.FRu(e.m_field()));
        e.emit_store(e.taddr, 4, e.tmp0);
        e.emit3(MIR_SUBS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(4));
    }
}

static void emit_FMOVSS0(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.DRX(e.m_field()));
        e.emit3(MIR_URSH, e.reg_op(e.tmp1), e.reg_op(e.tmp0), e.int_op(32));
        e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(0), e.gpr(e.n_field()));
        e.emit_store_pair32(e.taddr, e.tmp1, e.tmp0);
    } else {
        e.emit3(MIR_ADDS, e.reg_op(e.taddr), e.gpr(0), e.gpr(e.n_field()));
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.FRu(e.m_field()));
        e.emit_store(e.taddr, 4, e.tmp0);
    }
}

static void emit_FLDS(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.FRu(e.n_field()));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->fpul), e.reg_op(e.tmp0));
}

static void emit_FSTS(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.cpu_field(e.layout->fpul));
    e.emit2(MIR_MOV, e.FRu(e.n_field()), e.reg_op(e.tmp0));
}

// PR=0 FCNVSD/FCNVDS is undefined
static void emit_FCNVSD(sh4_emit_ctx &e) {
    if (!e.cur_pr) return;
    e.emit2(MIR_F2D, e.reg_op(e.dt0), MIR_new_mem_op(e.ctx, MIR_T_F, e.layout->fpul, e.cpu, 0, 1));
    e.emit2(MIR_DMOV, e.DRf(e.dr_n_field()), e.reg_op(e.dt0));
}

static void emit_FCNVDS(sh4_emit_ctx &e) {
    if (!e.cur_pr) return;
    e.emit2(MIR_DMOV, e.reg_op(e.dt0), e.DRf(e.dr_n_field()));
    e.emit2(MIR_D2F, MIR_new_mem_op(e.ctx, MIR_T_F, e.layout->fpul, e.cpu, 0, 1), e.reg_op(e.dt0));
}

static void emit_FLOAT(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.cpu_field(e.layout->fpul));
        e.emit2(MIR_I2D, e.reg_op(e.dt0), e.reg_op(e.tmp0));
        e.emit2(MIR_DMOV, e.DRf(e.dr_n_field()), e.reg_op(e.dt0));
    } else {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.cpu_field(e.layout->fpul));
        e.emit2(MIR_I2F, e.reg_op(e.ft0), e.reg_op(e.tmp0));
        e.emit2(MIR_FMOV, e.FRf(e.n_field()), e.reg_op(e.ft0));
    }
}

static void emit_FTRC(sh4_emit_ctx &e) {
    if (e.cur_pr) { // FTRC_double DRm,FPUL: NaN -> 0x80000000; >=2^31-1 -> 0x7FFFFFFF; <=-2^31 -> 0x80000000; else trunc
        MIR_label_t Ldnum = MIR_new_label(e.ctx), Ldup = MIR_new_label(e.ctx), Ldlo = MIR_new_label(e.ctx), Lddone = MIR_new_label(e.ctx);
        e.emit2(MIR_DMOV, e.reg_op(e.dt0), e.DRf(e.dr_n_field()));
        e.emit3(MIR_DNE, e.reg_op(e.tmp0), e.reg_op(e.dt0), e.reg_op(e.dt0));
        MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BEQ, MIR_new_label_op(e.ctx, Ldnum), e.reg_op(e.tmp0), e.int_op(0)));
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(0x80000000));
        e.emit2(MIR_MOV, e.cpu_field(e.layout->fpul), e.reg_op(e.tmp0));
        MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lddone)));
        MIR_append_insn(e.ctx, e.func_item, Ldnum);
        e.fp_const(e.dt1, &jit_ftrc_double_hi);
        e.emit3(MIR_DGE, e.reg_op(e.tmp0), e.reg_op(e.dt0), e.reg_op(e.dt1));
        MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BEQ, MIR_new_label_op(e.ctx, Ldup), e.reg_op(e.tmp0), e.int_op(0)));
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(0x7FFFFFFF));
        e.emit2(MIR_MOV, e.cpu_field(e.layout->fpul), e.reg_op(e.tmp0));
        MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lddone)));
        MIR_append_insn(e.ctx, e.func_item, Ldup);
        e.fp_const(e.dt1, &jit_ftrc_double_lo);
        e.emit3(MIR_DLE, e.reg_op(e.tmp0), e.reg_op(e.dt0), e.reg_op(e.dt1));
        MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BEQ, MIR_new_label_op(e.ctx, Ldlo), e.reg_op(e.tmp0), e.int_op(0)));
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(0x80000000));
        e.emit2(MIR_MOV, e.cpu_field(e.layout->fpul), e.reg_op(e.tmp0));
        MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lddone)));
        MIR_append_insn(e.ctx, e.func_item, Ldlo);
        e.emit2(MIR_D2I, e.reg_op(e.tmp0), e.reg_op(e.dt0));
        e.emit2(MIR_MOV, e.cpu_field(e.layout->fpul), e.reg_op(e.tmp0));
        MIR_append_insn(e.ctx, e.func_item, Lddone);
        return;
    }
    e.emit2(MIR_FMOV, e.reg_op(e.ft0), e.FRf(e.n_field()));
    MIR_label_t Lku = MIR_new_label(e.ctx), Lkl = MIR_new_label(e.ctx), Lnum = MIR_new_label(e.ctx), Ldone = MIR_new_label(e.ctx);
    e.emit3(MIR_FNE, e.reg_op(e.tmp0), e.reg_op(e.ft0), e.reg_op(e.ft0));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BEQ, MIR_new_label_op(e.ctx, Lnum), e.reg_op(e.tmp0), e.int_op(0)));
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(0x80000000));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->fpul), e.reg_op(e.tmp0));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Ldone)));
    MIR_append_insn(e.ctx, e.func_item, Lnum);
    e.fp_const(e.ft1, &jit_ftrc_float_hi);
    e.emit3(MIR_FLT, e.reg_op(e.tmp0), e.reg_op(e.ft0), e.reg_op(e.ft1));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lku), e.reg_op(e.tmp0), e.int_op(0)));
    e.emit2(MIR_FMOV, e.reg_op(e.ft0), e.reg_op(e.ft1));
    MIR_append_insn(e.ctx, e.func_item, Lku);
    e.fp_const(e.ft1, &jit_ftrc_float_lo);
    e.emit3(MIR_FGT, e.reg_op(e.tmp0), e.reg_op(e.ft0), e.reg_op(e.ft1));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lkl), e.reg_op(e.tmp0), e.int_op(0)));
    e.emit2(MIR_FMOV, e.reg_op(e.ft0), e.reg_op(e.ft1));
    MIR_append_insn(e.ctx, e.func_item, Lkl);
    e.emit2(MIR_F2I, e.reg_op(e.tmp0), e.reg_op(e.ft0));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->fpul), e.reg_op(e.tmp0));
    MIR_append_insn(e.ctx, e.func_item, Ldone);
}

static void emit_FMAC(sh4_emit_ctx &e) {
    e.emit2(MIR_F2D, e.reg_op(e.dt0), e.FRf(e.n_field()));
    e.emit2(MIR_F2D, e.reg_op(e.dt1), e.FRf(0));
    e.emit2(MIR_F2D, e.reg_op(e.dt2), e.FRf(e.m_field()));
    e.emit3(MIR_DMUL, e.reg_op(e.dt1), e.reg_op(e.dt1), e.reg_op(e.dt2));
    e.emit3(MIR_DADD, e.reg_op(e.dt0), e.reg_op(e.dt0), e.reg_op(e.dt1));
    e.emit2(MIR_D2F, e.FRf(e.n_field()), e.reg_op(e.dt0));
}

static void emit_FSQRT(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.emit2(MIR_DMOV, e.reg_op(e.dt1), e.DRf(e.dr_n_field()));
        e.emit2(MIR_MOV, e.reg_op(e.tfn), e.int_op(reinterpret_cast<i64>(e.fsqrt_d)));
        e.pin_csync_pre();
        MIR_append_insn(e.ctx, e.func_item, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_sqrt_d), e.reg_op(e.tfn), e.reg_op(e.dt0), e.reg_op(e.dt1)));
        e.pin_csync_post();
        e.emit2(MIR_DMOV, e.DRf(e.dr_n_field()), e.reg_op(e.dt0));
        return;
    }
    e.emit2(MIR_FMOV, e.reg_op(e.ft1), e.FRf(e.n_field()));
    e.emit2(MIR_MOV, e.reg_op(e.tfn), e.int_op(reinterpret_cast<i64>(e.fsqrt_f)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.func_item, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_sqrt), e.reg_op(e.tfn), e.reg_op(e.ft0), e.reg_op(e.ft1)));
    e.pin_csync_post();
    e.emit2(MIR_FMOV, e.FRf(e.n_field()), e.reg_op(e.ft0));
}

static void emit_LDTLB(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tfn), e.int_op(reinterpret_cast<i64>(e.ldtlb)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.func_item, MIR_new_call_insn(e.ctx, 3, MIR_new_ref_op(e.ctx, e.proto_ldtlb), e.reg_op(e.tfn), e.reg_op(e.cpu)));
    e.pin_csync_post();
}

static void emit_PREF(sh4_emit_ctx &e) {
    MIR_label_t Lskip = MIR_new_label(e.ctx);
    e.emit3(MIR_AND, e.reg_op(e.tmp_const), e.gpr(e.n_field()), e.int_op(0xEC000000));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lskip), e.reg_op(e.tmp_const), e.int_op(0xE0000000)));
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.gpr(e.n_field()));
    e.emit2(MIR_MOV, e.reg_op(e.tfn), e.int_op(reinterpret_cast<i64>(e.pref)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.func_item, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_pref), e.reg_op(e.tfn), e.reg_op(e.cpu), e.reg_op(e.taddr)));
    e.pin_csync_post();
    MIR_append_insn(e.ctx, e.func_item, Lskip);
}

static void emit_FSCHG(sh4_emit_ctx &e) { // FSCHG: ~FPSCR.SZ
    extern ins_t decoded[2][2][4][65536], decoded_mmu[2][2][4][65536];
    auto(*Dt)[2][4][65536] = e.mmu ? decoded_mmu : decoded;
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), MIR_new_mem_op(e.ctx, MIR_T_U32, e.layout->fpscr, e.cpu, 0, 1));
    e.emit3(MIR_XOR, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(1u << 20)); // SZ
    e.emit2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_U32, e.layout->fpscr, e.cpu, 0, 1), e.reg_op(e.tmp0));
    e.emit3(MIR_URSH, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(19));
    e.emit3(MIR_AND, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(3));
    e.emit3(MIR_MUL, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(static_cast<i64>(sizeof(ins_t)) * 65536));
    for (u32 c = 0; c < 2; c++) for (u32 d = 0; d < 2; d++) {
        e.emit2(MIR_MOV, e.reg_op(e.tmp1), e.int_op(reinterpret_cast<i64>(&Dt[c][d][0][0])));
        e.emit3(MIR_ADD, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.reg_op(e.tmp0));
        e.emit2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I64, e.layout->dslice + static_cast<i64>(c * 2 + d) * 8, e.cpu, 0, 1), e.reg_op(e.tmp1));
    }
}

static void emit_FRCHG(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tfn), e.int_op(reinterpret_cast<i64>(e.frchg)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.func_item, MIR_new_call_insn(e.ctx, 3, MIR_new_ref_op(e.ctx, e.proto_frchg), e.reg_op(e.tfn), e.reg_op(e.cpu)));
    e.pin_csync_post();
}

static void emit_LDSFPSCR(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tfn), e.int_op(reinterpret_cast<i64>(e.ldsfpscr)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.func_item, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_ldsf), e.reg_op(e.tfn), e.reg_op(e.cpu), e.gpr(e.n_field())));
    e.pin_csync_post();
}

static void emit_LDSMFPSCR(sh4_emit_ctx &e) {
    e.emit_load(e.gpr_reg[e.n_field()], 4, e.tmp0);
    e.emit2(MIR_MOV, e.reg_op(e.tfn), e.int_op(reinterpret_cast<i64>(e.ldsfpscr)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.func_item, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_ldsf), e.reg_op(e.tfn), e.reg_op(e.cpu), e.reg_op(e.tmp0)));
    e.pin_csync_post();
    e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(4));
}

// LDC Rm,SR / LDC.L @Rm+,SR may swap the GPR bank. R8-15 unbanked.
static void emit_LDCSR(sh4_emit_ctx &e) {
    if (e.op_without_n() == 0x4007) {
        e.emit_load(e.gpr_reg[e.n_field()], 4, e.tmp0);
        e.emit3(MIR_ADDS, e.gpr(e.n_field()), e.gpr(e.n_field()), e.int_op(4));
    } else { e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.gpr(e.n_field())); }
    MIR_label_t Lslow = MIR_new_label(e.ctx), Ldone = MIR_new_label(e.ctx);
    e.emit3(MIR_ANDS, e.reg_op(e.tmp1), e.reg_op(e.tmp0), e.int_op(0x700083F3));
    e.emit2(MIR_MOV, e.reg_op(e.tmp2), e.cpu_field(e.layout->sr));
    e.emit3(MIR_XOR, e.reg_op(e.tmp2), e.reg_op(e.tmp2), e.reg_op(e.tmp1));
    e.emit3(MIR_ANDS, e.reg_op(e.tmp2), e.reg_op(e.tmp2), e.int_op(0x60008000)); // MD | RB | FD
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lslow), e.reg_op(e.tmp2), e.int_op(0)));
    e.emit2(MIR_MOV, e.reg_op(e.tmp2), MIR_new_mem_op(e.ctx, MIR_T_U32, e.layout->ihp, e.cpu, 0, 1));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lslow), e.reg_op(e.tmp2), e.int_op(0)));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->sr), e.reg_op(e.tmp1));
    MIR_append_insn(e.ctx, e.func_item, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Ldone)));
    MIR_append_insn(e.ctx, e.func_item, Lslow);
    for (i32 i = 0; i < 8; i++) if (e.regs_read[i] || e.regs_written[i] || sh4_rpinned(static_cast<u32>(i), e.n_pinned)) e.emit2(MIR_MOV, e.cpu_field(e.layout->r + static_cast<i64>(i) * 4), e.gpr(i));
    e.emit2(MIR_MOV, e.reg_op(e.tfn), e.int_op(reinterpret_cast<i64>(e.ldcsr)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.func_item, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_ldcsr), e.reg_op(e.tfn), e.reg_op(e.cpu), e.reg_op(e.tmp0)));
    e.pin_csync_post();
    for (i32 i = 0; i < 8; i++) if (e.regs_read[i] || e.regs_written[i] || sh4_rpinned(static_cast<u32>(i), e.n_pinned)) e.emit2(MIR_MOV, e.gpr(i), e.cpu_field(e.layout->r + static_cast<i64>(i) * 4));
    MIR_append_insn(e.ctx, e.func_item, Ldone);
    e.reload_tbit();
}

// FTRV reads ALL of FVn before writing.
static void emit_FSRRA(sh4_emit_ctx &e) {
    e.emit2(MIR_FMOV, e.reg_op(e.ft1), e.FRf(e.n_field()));
    e.emit2(MIR_MOV, e.reg_op(e.tfn), e.int_op(reinterpret_cast<i64>(e.fsqrt_f)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.func_item, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_sqrt), e.reg_op(e.tfn), e.reg_op(e.ft0), e.reg_op(e.ft1)));
    e.pin_csync_post();
    e.fp_const(e.ft1, &jit_fp_one);
    e.emit3(MIR_FDIV, e.reg_op(e.ft0), e.reg_op(e.ft1), e.reg_op(e.ft0));
    e.emit2(MIR_FMOV, e.FRf(e.n_field()), e.reg_op(e.ft0));
}

static void emit_FIPR(sh4_emit_ctx &e) {
    u32 fv_n_first = (static_cast<u32>(e.op >> 10) & 3) << 2, fv_m_first = (static_cast<u32>(e.op >> 8) & 3) << 2;
    e.emit2(MIR_F2D, e.reg_op(e.dt0), e.FRf(fv_n_first + 0));
    e.emit2(MIR_F2D, e.reg_op(e.dt1), e.FRf(fv_m_first + 0));
    e.emit3(MIR_DMUL, e.reg_op(e.dt0), e.reg_op(e.dt0), e.reg_op(e.dt1));
    e.emit2(MIR_D2F, e.reg_op(e.ft0), e.reg_op(e.dt0));
    for (u32 k = 1; k < 4; k++) {
        e.emit2(MIR_F2D, e.reg_op(e.dt0), e.reg_op(e.ft0));
        e.emit2(MIR_F2D, e.reg_op(e.dt1), e.FRf(fv_n_first + k));
        e.emit2(MIR_F2D, e.reg_op(e.dt2), e.FRf(fv_m_first + k));
        e.emit3(MIR_DMUL, e.reg_op(e.dt1), e.reg_op(e.dt1), e.reg_op(e.dt2));
        e.emit3(MIR_DADD, e.reg_op(e.dt0), e.reg_op(e.dt0), e.reg_op(e.dt1));
        e.emit2(MIR_D2F, e.reg_op(e.ft0), e.reg_op(e.dt0));
    }
    e.emit2(MIR_FMOV, e.FRf(fv_n_first + 3), e.reg_op(e.ft0));
}

static void emit_FTRV(sh4_emit_ctx &e) {
    u32 fv_n_first = (static_cast<u32>(e.op >> 10) & 3) << 2;
    e.emit2(MIR_MOV, e.reg_op(e.tfn), e.int_op(reinterpret_cast<i64>(e.ftrv)));
    e.emit2(MIR_MOV, e.reg_op(e.taddr), e.int_op(static_cast<i64>(fv_n_first)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.func_item, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_ftrv), e.reg_op(e.tfn), e.reg_op(e.cpu), e.reg_op(e.taddr)));
    e.pin_csync_post();
}

static void emit_FSCA(sh4_emit_ctx &e) {
    u32 fr_n = (static_cast<u32>(e.op >> 9) & 7) << 1;
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.cpu_field(e.layout->fpul));
    e.emit3(MIR_ANDS, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(0xFFFF));
    e.emit2(MIR_MOV, e.reg_op(e.tmp1), e.int_op(reinterpret_cast<i64>(e.fsca_table)));
    e.emit3(MIR_LSH, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(2));
    e.emit3(MIR_ADD, e.reg_op(e.tmp0), e.reg_op(e.tmp1), e.reg_op(e.tmp0));
    e.emit2(MIR_FMOV, e.reg_op(e.ft0), MIR_new_mem_op(e.ctx, MIR_T_F, 0, e.tmp0, 0, 1));
    e.emit2(MIR_FMOV, e.FRf(fr_n), e.reg_op(e.ft0));
    e.emit3(MIR_ADD, e.reg_op(e.tmp0), e.reg_op(e.tmp0), e.int_op(0x10000));
    e.emit2(MIR_FMOV, e.reg_op(e.ft0), MIR_new_mem_op(e.ctx, MIR_T_F, 0, e.tmp0, 0, 1));
    e.emit2(MIR_FMOV, e.FRf(fr_n | 1), e.reg_op(e.ft0));
}

static void emit_BT_BF(sh4_emit_ctx &e) {
    i32 d = sign_extend<8>(e.op & 0xFF);
    u32 branch_pc = e.end_pc - 2;
    u32 not_taken = branch_pc + 2, taken = branch_pc + 4 + static_cast<u32>(d << 1);
    i32 delta = static_cast<i32>(taken - not_taken);
    e.emit2(MIR_MOV, e.reg_op(e.tmp1), e.tbit_op());
    if (e.op_high_byte() == 0x8B00) e.emit3(MIR_XORS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.int_op(1));
    e.emit2(MIR_MOV, e.reg_op(e.tmp_const), e.int_op(static_cast<i64>(delta)));
    e.emit3(MIR_MULS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.reg_op(e.tmp_const));
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(static_cast<i64>(not_taken)));
    e.emit3(MIR_ADDS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.reg_op(e.tmp0));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->pc), e.reg_op(e.tmp1));
    *e.ends_in_branch = true;
}

static void emit_BRA_BSR(sh4_emit_ctx &e) {
    i32 d = sign_extend<12>(e.op & 0xFFF);
    e.emit2(MIR_MOV, e.reg_op(e.tbr), e.int_op(static_cast<i64>(e.end_pc + static_cast<u32>(d << 1))));
    if ((e.op & 0xF000) == 0xB000) {
        e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(static_cast<i64>(e.end_pc)));
        e.emit2(MIR_MOV, e.cpu_field(e.layout->pr), e.reg_op(e.tmp0));
    }
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_BTS_BFS(sh4_emit_ctx &e) {
    i32 d = sign_extend<8>(e.op & 0xFF);
    i32 delta = static_cast<i32>(d << 1);
    e.emit2(MIR_MOV, e.reg_op(e.tmp1), e.tbit_op());
    if (e.op_high_byte() == 0x8F00) e.emit3(MIR_XORS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.int_op(1));
    e.emit2(MIR_MOV, e.reg_op(e.tmp_const), e.int_op(static_cast<i64>(delta)));
    e.emit3(MIR_MULS, e.reg_op(e.tmp1), e.reg_op(e.tmp1), e.reg_op(e.tmp_const));
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(static_cast<i64>(e.end_pc)));
    e.emit3(MIR_ADDS, e.reg_op(e.tbr), e.reg_op(e.tmp1), e.reg_op(e.tmp0));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_JMP(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tbr), e.gpr(e.n_field()));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_JSR(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tbr), e.gpr(e.n_field()));
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(static_cast<i64>(e.end_pc)));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->pr), e.reg_op(e.tmp0));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_BRAF(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(static_cast<i64>(e.end_pc)));
    e.emit3(MIR_ADDS, e.reg_op(e.tbr), e.gpr(e.n_field()), e.reg_op(e.tmp0));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_BSRF(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tmp0), e.int_op(static_cast<i64>(e.end_pc)));
    e.emit3(MIR_ADDS, e.reg_op(e.tbr), e.gpr(e.n_field()), e.reg_op(e.tmp0));
    e.emit2(MIR_MOV, e.cpu_field(e.layout->pr), e.reg_op(e.tmp0));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_RTS(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tbr), e.cpu_field(e.layout->pr));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_RTE(sh4_emit_ctx &e) {
    e.emit2(MIR_MOV, e.reg_op(e.tbr), e.cpu_field(e.layout->spc));
    *e.have_delayed = *e.ends_in_branch = *e.is_rte = true;
}

inline void mir_emit_table_init() {
    static bool done = false;
    if (done) return;
    done = true;
    mir_emit[0x0009] = emit_NOP;
    mir_emit[0x0000] = emit_NOP; /* 0x0000 = "nop0" on real SH4 */
    mir_emit[0x0008] = emit_CLRT;
    mir_emit[0x0018] = emit_SETT;
    mir_emit[0x0028] = emit_CLRMAC;
    mir_emit[0x0019] = emit_DIV0U;
    mir_emit[0x0048] = emit_CLRS;
    mir_emit[0x0058] = emit_SETS;
    mir_emit[0x001B] = emit_SLEEP;
    OE_EMIT("0000nnnn10010011", emit_OCB);
    OE_EMIT("0000nnnn10100011", emit_OCB);
    OE_EMIT("0000nnnn10110011", emit_OCB);
    OE_EMIT("0000nnnn10000011", emit_PREF);
    OE_EMIT("11000011iiiiiiii", emit_SLEEP);
    OE_EMIT("0000nnnn00101001", emit_MOVT);
    OE_EMIT("0110nnnnmmmm0011", emit_MOV);
    OE_EMIT("1110nnnniiiiiiii", emit_MOVI);
    OE_EMIT("11000111dddddddd", emit_MOVA);
    OE_EMIT("0100nnnn00000000", emit_SHLL);
    OE_EMIT("0100nnnn00100000", emit_SHLL);
    OE_EMIT("0100nnnn00000001", emit_SHLR);
    OE_EMIT("0100nnnn00100001", emit_SHAR);
    OE_EMIT("0100nnnn00001000", emit_SHLL2);
    OE_EMIT("0100nnnn00011000", emit_SHLL8);
    OE_EMIT("0100nnnn00101000", emit_SHLL16);
    OE_EMIT("0100nnnn00001001", emit_SHLR2);
    OE_EMIT("0100nnnn00011001", emit_SHLR8);
    OE_EMIT("0100nnnn00101001", emit_SHLR16);
    OE_EMIT("0100nnnn00000100", emit_ROTL);
    OE_EMIT("0100nnnn00000101", emit_ROTR);
    OE_EMIT("0100nnnn00100100", emit_ROTCL);
    OE_EMIT("0100nnnn00100101", emit_ROTCR);
    OE_EMIT("0100nnnn00010000", emit_DT);
    OE_EMIT("0100nnnn00010001", emit_CMPPZ);
    OE_EMIT("0100nnnn00010101", emit_CMPPL);
    OE_EMIT("0011nnnnmmmm1100", emit_ADD);
    OE_EMIT("0011nnnnmmmm1000", emit_SUB);
    OE_EMIT("0010nnnnmmmm1001", emit_AND);
    OE_EMIT("0010nnnnmmmm1011", emit_OR);
    OE_EMIT("0010nnnnmmmm1010", emit_XOR);
    OE_EMIT("0010nnnnmmmm1000", emit_TST);
    OE_EMIT("0110nnnnmmmm0111", emit_NOT);
    OE_EMIT("0110nnnnmmmm1011", emit_NEG);
    OE_EMIT("0110nnnnmmmm1100", emit_EXTUB);
    OE_EMIT("0110nnnnmmmm1101", emit_EXTUW);
    OE_EMIT("0110nnnnmmmm1110", emit_EXTSB);
    OE_EMIT("0110nnnnmmmm1111", emit_EXTSW);
    OE_EMIT("0011nnnnmmmm0000", emit_CMPEQ);
    OE_EMIT("0011nnnnmmmm0010", emit_CMPHS);
    OE_EMIT("0011nnnnmmmm0011", emit_CMPGE);
    OE_EMIT("0011nnnnmmmm0110", emit_CMPHI);
    OE_EMIT("0011nnnnmmmm0111", emit_CMPGT);
    OE_EMIT("0000nnnnmmmm0111", emit_MULL);
    OE_EMIT("0110nnnnmmmm1000", emit_SWAPB);
    OE_EMIT("0110nnnnmmmm1001", emit_SWAPW);
    OE_EMIT("0010nnnnmmmm1101", emit_XTRCT);
    OE_EMIT("0010nnnnmmmm1111", emit_MULSW);
    OE_EMIT("0010nnnnmmmm1110", emit_MULUW);
    OE_EMIT("0011nnnnmmmm1101", emit_DMULSL);
    OE_EMIT("0011nnnnmmmm0101", emit_DMULUL);
    OE_EMIT("0010nnnnmmmm1100", emit_CMPSTR);
    OE_EMIT("0011nnnnmmmm1110", emit_ADDC);
    OE_EMIT("0011nnnnmmmm1010", emit_SUBC);
    OE_EMIT("0011nnnnmmmm1111", emit_ADDV);
    OE_EMIT("0011nnnnmmmm1011", emit_SUBV);
    OE_EMIT("0110nnnnmmmm1010", emit_NEGC);
    OE_EMIT("0010nnnnmmmm0111", emit_DIV0S);
    OE_EMIT("0011nnnnmmmm0100", emit_DIV1);
    OE_EMIT("0100nnnnmmmm1101", emit_SHLD);
    OE_EMIT("0100nnnnmmmm1100", emit_SHAD);
    OE_EMIT("0111nnnniiiiiiii", emit_ADDIMM);
    OE_EMIT("10001000iiiiiiii", emit_CMPEQIMM);
    OE_EMIT("11001000iiiiiiii", emit_TSTIMM);
    OE_EMIT("11001001iiiiiiii", emit_ANDIMM);
    OE_EMIT("11001010iiiiiiii", emit_XORIMM);
    OE_EMIT("11001011iiiiiiii", emit_ORIMM);
    OE_EMIT("0000nnnn11000011", emit_MOVCAL);
    OE_EMIT("0100nnnn00011011", emit_TASB);
    OE_EMIT("0000nnnnmmmm1111", emit_MACX);
    OE_EMIT("0100nnnnmmmm1111", emit_MACX);
    OE_EMIT("1101nnnndddddddd", emit_MOVx_RAMG);
    OE_EMIT("1001nnnndddddddd", emit_MOVx_RAMG);
    OE_EMIT("0110nnnnmmmm0000", emit_MOVBL);
    OE_EMIT("0110nnnnmmmm0001", emit_MOVWL);
    OE_EMIT("0110nnnnmmmm0010", emit_MOVLL);
    OE_EMIT("0110nnnnmmmm0100", emit_MOVBP);
    OE_EMIT("0110nnnnmmmm0101", emit_MOVWP);
    OE_EMIT("0110nnnnmmmm0110", emit_MOVLP);
    OE_EMIT("0010nnnnmmmm0000", emit_MOVBS);
    OE_EMIT("0010nnnnmmmm0001", emit_MOVWS);
    OE_EMIT("0010nnnnmmmm0010", emit_MOVLS);
    OE_EMIT("0010nnnnmmmm0100", emit_MOVBM);
    OE_EMIT("0010nnnnmmmm0101", emit_MOVWM);
    OE_EMIT("0010nnnnmmmm0110", emit_MOVLM);
    OE_EMIT("0000nnnnmmmm1100", emit_MOVBL0);
    OE_EMIT("0000nnnnmmmm1101", emit_MOVWL0);
    OE_EMIT("0000nnnnmmmm1110", emit_MOVLL0);
    OE_EMIT("0000nnnnmmmm0100", emit_MOVBS0);
    OE_EMIT("0000nnnnmmmm0101", emit_MOVWS0);
    OE_EMIT("0000nnnnmmmm0110", emit_MOVLS0);
    OE_EMIT("0101nnnnmmmmdddd", emit_MOVLL4);
    OE_EMIT("0001nnnnmmmmdddd", emit_MOVLS4);
    OE_EMIT("10000100mmmmdddd", emit_MOVBL4);
    OE_EMIT("10000101mmmmdddd", emit_MOVWL4);
    OE_EMIT("10000000mmmmdddd", emit_MOVBS4);
    OE_EMIT("10000001mmmmdddd", emit_MOVWS4);
    OE_EMIT("11000100iiiiiiii", emit_MOVBLG);
    OE_EMIT("11000101iiiiiiii", emit_MOVWLG);
    OE_EMIT("11000110iiiiiiii", emit_MOVLLG);
    OE_EMIT("11000000iiiiiiii", emit_MOVBSG);
    OE_EMIT("11000001iiiiiiii", emit_MOVWSG);
    OE_EMIT("11000010iiiiiiii", emit_MOVLSG);
    OE_EMIT("11001100iiiiiiii", emit_TSTB_GBR);
    OE_EMIT("11001101iiiiiiii", emit_ANDB_GBR);
    OE_EMIT("11001110iiiiiiii", emit_XORB_GBR);
    OE_EMIT("11001111iiiiiiii", emit_ORB_GBR);
    OE_EMIT("0000nnnn00001010", emit_STS);
    OE_EMIT("0000nnnn00011010", emit_STS);
    OE_EMIT("0000nnnn00101010", emit_STS);
    OE_EMIT("0000nnnn01011010", emit_STS);
    OE_EMIT("0100nnnn00001010", emit_LDS);
    OE_EMIT("0100nnnn00011010", emit_LDS);
    OE_EMIT("0100nnnn00101010", emit_LDS);
    OE_EMIT("0100nnnn01011010", emit_LDS);
    OE_EMIT("0100nnnn00000010", emit_STSL);
    OE_EMIT("0100nnnn00010010", emit_STSL);
    OE_EMIT("0100nnnn00100010", emit_STSL);
    OE_EMIT("0100nnnn01010010", emit_STSL);
    OE_EMIT("0100nnnn00000110", emit_LDSL);
    OE_EMIT("0100nnnn00010110", emit_LDSL);
    OE_EMIT("0100nnnn00100110", emit_LDSL);
    OE_EMIT("0100nnnn01010110", emit_LDSL);
    OE_EMIT("0100nnnn00110110", emit_LDSMSGR);
    OE_EMIT("0000nnnn00010010", emit_STC);
    OE_EMIT("0000nnnn00000010", emit_STC);
    OE_EMIT("0000nnnn00100010", emit_STC);
    OE_EMIT("0000nnnn00110010", emit_STC);
    OE_EMIT("0000nnnn00111010", emit_STC);
    OE_EMIT("0000nnnn01000010", emit_STC);
    OE_EMIT("0000nnnn11111010", emit_STC);
    OE_EMIT("0000nnnn01101010", emit_STC);
    OE_EMIT("0100nnnn00011110", emit_LDC);
    OE_EMIT("0100nnnn00101110", emit_LDC);
    OE_EMIT("0100nnnn00111110", emit_LDC);
    OE_EMIT("0100nnnn01001110", emit_LDC);
    OE_EMIT("0100nnnn11111010", emit_LDC);
    OE_EMIT("0100nnnn00010011", emit_STCL);
    OE_EMIT("0100nnnn00000011", emit_STCL);
    OE_EMIT("0100nnnn00100011", emit_STCL);
    OE_EMIT("0100nnnn00110011", emit_STCL);
    OE_EMIT("0100nnnn00110010", emit_STCL);
    OE_EMIT("0100nnnn01000011", emit_STCL);
    OE_EMIT("0100nnnn11110010", emit_STCL);
    OE_EMIT("0100nnnn01100010", emit_STCL);
    OE_EMIT("0100nnnn00010111", emit_LDCL);
    OE_EMIT("0100nnnn00100111", emit_LDCL);
    OE_EMIT("0100nnnn00110111", emit_LDCL);
    OE_EMIT("0100nnnn01000111", emit_LDCL);
    OE_EMIT("0100nnnn11110110", emit_LDCL);
    OE_EMIT("0100nnnn1mmm1110", emit_LDC_RBANK);
    OE_EMIT("0000nnnn1mmm0010", emit_STC_RBANK);
    OE_EMIT("0100nnnn1mmm0111", emit_LDCL_RBANK);
    OE_EMIT("0100nnnn1mmm0011", emit_STCL_RBANK);
    OE_EMIT("1111nnnnmmmm0000", emit_FADD);
    OE_EMIT("1111nnnnmmmm0001", emit_FSUB);
    OE_EMIT("1111nnnnmmmm0010", emit_FMUL);
    OE_EMIT("1111nnnnmmmm0011", emit_FDIV);
    OE_EMIT("1111nnnnmmmm0100", emit_FCMPEQ);
    OE_EMIT("1111nnnnmmmm0101", emit_FCMPGT);
    OE_EMIT("1111nnnnmmmm1100", emit_FMOVREG);
    OE_EMIT("1111nnnnmmmm1000", emit_FMOVSL);
    OE_EMIT("1111nnnnmmmm1001", emit_FMOVSLP);
    OE_EMIT("1111nnnnmmmm0110", emit_FMOVSL0);
    OE_EMIT("1111nnnnmmmm1010", emit_FMOVSS);
    OE_EMIT("1111nnnnmmmm1011", emit_FMOVSSM);
    OE_EMIT("1111nnnnmmmm0111", emit_FMOVSS0);
    OE_EMIT("1111nnnnmmmm1110", emit_FMAC);
    OE_EMIT("1111nnnn01001101", emit_FNEG);
    OE_EMIT("1111nnnn01011101", emit_FABS);
    OE_EMIT("1111nnnn10001101", emit_FLDI0);
    OE_EMIT("1111nnnn10011101", emit_FLDI1);
    OE_EMIT("1111nnnn00011101", emit_FLDS);
    OE_EMIT("1111nnnn00001101", emit_FSTS);
    OE_EMIT("1111nnnn10101101", emit_FCNVSD);
    OE_EMIT("1111nnnn10111101", emit_FCNVDS);
    OE_EMIT("1111nnnn00101101", emit_FLOAT);
    OE_EMIT("1111nnnn00111101", emit_FTRC);
    OE_EMIT("1111nnnn01101101", emit_FSQRT);
    mir_emit[0x0038] = emit_LDTLB;
    mir_emit[0xF3FD] = emit_FSCHG;
    mir_emit[0xFBFD] = emit_FRCHG;
    OE_EMIT("0100nnnn01101010", emit_LDSFPSCR);
    OE_EMIT("0100nnnn01100110", emit_LDSMFPSCR);
    OE_EMIT("0100nnnn00001110", emit_LDCSR);
    OE_EMIT("0100nnnn00000111", emit_LDCSR);
    OE_EMIT("1111nnnn01111101", emit_FSRRA);
    OE_EMIT("1111nnnn11101101", emit_FIPR);
    OE_EMIT("1111nnn011111101", emit_FSCA);
    OE_EMIT("1111nn0111111101", emit_FTRV);
    OE_EMIT("10001001dddddddd", emit_BT_BF);
    OE_EMIT("10001011dddddddd", emit_BT_BF);
    OE_EMIT("1010dddddddddddd", emit_BRA_BSR);
    OE_EMIT("1011dddddddddddd", emit_BRA_BSR);
    OE_EMIT("10001101dddddddd", emit_BTS_BFS);
    OE_EMIT("10001111dddddddd", emit_BTS_BFS);
    OE_EMIT("0100nnnn00101011", emit_JMP);
    OE_EMIT("0100nnnn00001011", emit_JSR);
    OE_EMIT("0000nnnn00100011", emit_BRAF);
    OE_EMIT("0000nnnn00000011", emit_BSRF);
    mir_emit[0x000B] = emit_RTS;
    mir_emit[0x002B] = emit_RTE;
}


} // namespace SH4
