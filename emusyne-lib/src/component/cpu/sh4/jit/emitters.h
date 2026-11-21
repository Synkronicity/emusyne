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
    MIR_item_t fi;
    MIR_reg_t cpu;
    MIR_reg_t t0, t1, t2, t3, taddr, tval, tpa, txa, tptr, tc, tfn, tbr, tmc, tbit;
    MIR_reg_t ft0, ft1, ft2, fv[4], dt0, dt1, dt2, r[16];
    bool *wrote_t{};
    bool *dirty_t{};
    const sh4_mir_layout *L;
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
    MIR_op_t MEM(i64 off) { return MIR_new_mem_op(ctx, MIR_T_I32, off, cpu, 0, 1); }
    MIR_op_t reg(MIR_reg_t x) { return MIR_new_reg_op(ctx, x); }
    MIR_op_t imm(i64 v) { return MIR_new_int_op(ctx, v); }
    MIR_op_t Rr(u32 i) { return reg(r[i]); }
    void pin_csync_pre() {
        for (u32 p = SH4_JIT_RPIN_NCALLEE; p < n_pinned; p++) {
            u32 gi = sh4_rpin_base + p;
            e2(MIR_MOV, MEM(L->r + static_cast<i64>(gi) * 4), Rr(gi));
        }
    }

    void pin_csync_post() {
        for (u32 p = SH4_JIT_RPIN_NCALLEE; p < n_pinned; p++) {
            u32 gi = sh4_rpin_base + p;
            e2(MIR_MOV, Rr(gi), MEM(L->r + static_cast<i64>(gi) * 4));
        }
    }

    void e3(MIR_insn_code_t c, MIR_op_t d, MIR_op_t a, MIR_op_t b) { MIR_append_insn(ctx, fi, MIR_new_insn(ctx, c, d, a, b)); }
    void e2(MIR_insn_code_t c, MIR_op_t d, MIR_op_t a) { MIR_append_insn(ctx, fi, MIR_new_insn(ctx, c, d, a)); }
    void fp_const(MIR_reg_t dst, const f32 *value) {
        e2(MIR_MOV, reg(tfn), imm(reinterpret_cast<i64>(value)));
        e2(MIR_FMOV, reg(dst), MIR_new_mem_op(ctx, MIR_T_F, 0, tfn, 0, 1));
    }

    void fp_const(MIR_reg_t dst, const f64 *value) {
        e2(MIR_MOV, reg(tfn), imm(reinterpret_cast<i64>(value)));
        e2(MIR_DMOV, reg(dst), MIR_new_mem_op(ctx, MIR_T_D, 0, tfn, 0, 1));
    }

    void log_imm(MIR_insn_code_t c, MIR_op_t d, MIR_op_t a, i64 v) {
        e2(MIR_MOV, reg(t3), imm(v));
        e3(c, d, a, reg(t3));
    }

    u32 n() const { return (op >> 8) & 0xF; }
    u32 m() const { return (op >> 4) & 0xF; }
    u32 f9() const { return op & 0xF00F; }
    u32 fb() const { return op & 0xF0FF; }
    u32 fh() const { return op & 0xFF00; }
    i64 simm() const { return sign_extend<8>(op & 0xFF); }
    i64 zimm() const { return static_cast<i64>(op & 0xFF); }
    i64 disp() const { return static_cast<i64>(op & 0xF); }
    u32 cur_pc() const { return end_pc - (nops - cur_cell) * 2; }
    MIR_op_t T() { return reg(tbit); }
    void setTr(MIR_reg_t tv) {
        e2(MIR_MOV, reg(tbit), reg(tv));
        *wrote_t = true;
        if (dirty_t) *dirty_t = true;
    }

    void setTi(i64 v) {
        e2(MIR_MOV, reg(tbit), imm(v));
        *wrote_t = true;
        if (dirty_t) *dirty_t = true;
    }

    void flushT() {
        e2(MIR_MOV, reg(t2), MEM(L->sr));
        e3(MIR_ANDS, reg(t2), reg(t2), imm(-2));
        e3(MIR_ORS, reg(t2), reg(t2), reg(tbit));
        e2(MIR_MOV, MEM(L->sr), reg(t2));
        if (dirty_t) *dirty_t = false;
    }

    void reloadT() {
        e2(MIR_MOV, reg(tbit), MEM(L->sr));
        e3(MIR_ANDS, reg(tbit), reg(tbit), imm(1));
        if (dirty_t) *dirty_t = false;
    }

    u32 dn() const { return (op >> 9) & 7; }
    u32 dm() const { return (op >> 5) & 7; }
    MIR_op_t FRf(u32 i) { return MIR_new_mem_op(ctx, MIR_T_F, L->fb0 + static_cast<i64>((i ^ 1) * 4), cpu, 0, 1); }
    MIR_op_t FRu(u32 i) { return MIR_new_mem_op(ctx, MIR_T_U32, L->fb0 + static_cast<i64>((i ^ 1) * 4), cpu, 0, 1); }
    MIR_op_t XFf(u32 i) { return MIR_new_mem_op(ctx, MIR_T_F, L->fb1 + static_cast<i64>((i ^ 1) * 4), cpu, 0, 1); }
    MIR_op_t DRX(u32 field) { return MIR_new_mem_op(ctx, MIR_T_I64, ((field & 1) ? L->fb1 : L->fb0) + static_cast<i64>(field >> 1) * 8, cpu, 0, 1); }
    MIR_op_t DRf(u32 i) { return MIR_new_mem_op(ctx, MIR_T_D, L->fb0 + static_cast<i64>(i) * 8, cpu, 0, 1); }
    MIR_op_t DRu(u32 i) { return MIR_new_mem_op(ctx, MIR_T_I64, L->fb0 + static_cast<i64>(i) * 8, cpu, 0, 1); }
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
    bool *rd{};
    bool *wr{};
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
        char c = pat[k];
        if (c == '0' || c == '1') {
            if (c == '1') mask |= (1u << bitpos);
            continue;
        }
        if (c == 'n') {
            n_w = (n_w << 1) | 1;
            n_sh = bitpos;
        } else if (c == 'm') {
            m_w = (m_w << 1) | 1;
            m_sh = bitpos;
        } else if (c == 'i') {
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
static void emit_CLRT(sh4_emit_ctx &e) { e.setTi(0); }
static void emit_SETT(sh4_emit_ctx &e) { e.setTi(1); }

static void emit_CLRMAC(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.t0), e.imm(0));
    e.e2(MIR_MOV, e.MEM(e.L->macl), e.reg(e.t0));
    e.e2(MIR_MOV, e.MEM(e.L->mach), e.reg(e.t0));
}

static void emit_DIV0U(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.t0), e.MEM(e.L->sr));
    e.log_imm(MIR_ANDS, e.reg(e.t0), e.reg(e.t0), ~0x301);
    e.e2(MIR_MOV, e.MEM(e.L->sr), e.reg(e.t0));
    e.setTi(0);
}

static void emit_CLRS(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.t0), e.MEM(e.L->sr));
    e.log_imm(MIR_ANDS, e.reg(e.t0), e.reg(e.t0), ~0x2);
    e.e2(MIR_MOV, e.MEM(e.L->sr), e.reg(e.t0));
}

static void emit_SETS(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.t0), e.MEM(e.L->sr));
    e.e3(MIR_ORS, e.reg(e.t0), e.reg(e.t0), e.imm(2));
    e.e2(MIR_MOV, e.MEM(e.L->sr), e.reg(e.t0));
}

static void emit_OCB(sh4_emit_ctx &) {}

static void emit_SLEEP(sh4_emit_ctx &e) {
#if SH4_REFINE_STATS
    e.e2(MIR_MOV, e.reg(e.tc), e.imm(reinterpret_cast<i64>(&g_refine.sleep_native)));
    e.e2(MIR_MOV, e.reg(e.t3), MIR_new_mem_op(e.ctx, MIR_T_I64, 0, e.tc, 0, 1));
    e.e3(MIR_ADD, e.reg(e.t3), e.reg(e.t3), e.imm(1));
    e.e2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I64, 0, e.tc, 0, 1), e.reg(e.t3));
#else
#endif
}

static void emit_MOVT(sh4_emit_ctx &e) { e.e2(MIR_MOV, e.Rr(e.n()), e.T()); }
static void emit_MOV(sh4_emit_ctx &e) { e.e2(MIR_MOV, e.Rr(e.n()), e.Rr(e.m())); }
static void emit_MOVI(sh4_emit_ctx &e) { e.e2(MIR_MOV, e.Rr(e.n()), e.imm(e.simm())); }

static void emit_MOVA(sh4_emit_ctx &e) {
    u32 pc = e.cur_pc();
    e.e2(MIR_MOV, e.Rr(0), e.imm(static_cast<i64>(static_cast<u32>((pc & 0xFFFFFFFCu) + static_cast<u32>(e.op & 0xFF) * 4 + 4))));
}

static void emit_SHLL(sh4_emit_ctx &e) {
    e.e3(MIR_URSHS, e.reg(e.t1), e.Rr(e.n()), e.imm(31));
    e.e3(MIR_ANDS, e.reg(e.t1), e.reg(e.t1), e.imm(1));
    e.e3(MIR_LSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(1));
    e.setTr(e.t1);
}

static void emit_SHLR(sh4_emit_ctx &e) {
    e.e3(MIR_ANDS, e.reg(e.t1), e.Rr(e.n()), e.imm(1));
    e.e3(MIR_URSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(1));
    e.setTr(e.t1);
}

static void emit_SHAR(sh4_emit_ctx &e) {
    e.e3(MIR_ANDS, e.reg(e.t1), e.Rr(e.n()), e.imm(1));
    e.e3(MIR_RSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(1));
    e.setTr(e.t1);
}

static void emit_SHLL2(sh4_emit_ctx &e) { e.e3(MIR_LSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(2)); }
static void emit_SHLL8(sh4_emit_ctx &e) { e.e3(MIR_LSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(8)); }
static void emit_SHLL16(sh4_emit_ctx &e) { e.e3(MIR_LSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(16)); }
static void emit_SHLR2(sh4_emit_ctx &e) { e.e3(MIR_URSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(2)); }
static void emit_SHLR8(sh4_emit_ctx &e) { e.e3(MIR_URSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(8)); }
static void emit_SHLR16(sh4_emit_ctx &e) { e.e3(MIR_URSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(16)); }

static void emit_ROTL(sh4_emit_ctx &e) {
    e.e3(MIR_URSHS, e.reg(e.t1), e.Rr(e.n()), e.imm(31));
    e.e3(MIR_LSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(1));
    e.e3(MIR_ORS, e.Rr(e.n()), e.Rr(e.n()), e.reg(e.t1));
    e.setTr(e.t1);
}

static void emit_ROTR(sh4_emit_ctx &e) {
    e.e3(MIR_ANDS, e.reg(e.t1), e.Rr(e.n()), e.imm(1));
    e.e3(MIR_URSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(1));
    e.e3(MIR_LSHS, e.reg(e.t2), e.reg(e.t1), e.imm(31));
    e.e3(MIR_ORS, e.Rr(e.n()), e.Rr(e.n()), e.reg(e.t2));
    e.setTr(e.t1);
}

static void emit_ROTCL(sh4_emit_ctx &e) {
    e.e3(MIR_URSHS, e.reg(e.t1), e.Rr(e.n()), e.imm(31));
    e.e2(MIR_MOV, e.reg(e.t2), e.T());
    e.e3(MIR_LSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(1));
    e.e3(MIR_ORS, e.Rr(e.n()), e.Rr(e.n()), e.reg(e.t2));
    e.setTr(e.t1);
}

static void emit_ROTCR(sh4_emit_ctx &e) {
    e.e3(MIR_ANDS, e.reg(e.t1), e.Rr(e.n()), e.imm(1));
    e.e2(MIR_MOV, e.reg(e.t2), e.T());
    e.e3(MIR_LSHS, e.reg(e.t2), e.reg(e.t2), e.imm(31));
    e.e3(MIR_URSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(1));
    e.e3(MIR_ORS, e.Rr(e.n()), e.Rr(e.n()), e.reg(e.t2));
    e.setTr(e.t1);
}

static void emit_DT(sh4_emit_ctx &e) {
    e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.imm(1));
    e.e3(MIR_EQS, e.reg(e.t1), e.Rr(e.n()), e.imm(0));
    e.setTr(e.t1);
}

static void emit_CMPPZ(sh4_emit_ctx &e) {
    e.e3(MIR_GES, e.reg(e.t1), e.Rr(e.n()), e.imm(0));
    e.setTr(e.t1);
}

static void emit_CMPPL(sh4_emit_ctx &e) {
    e.e3(MIR_GTS, e.reg(e.t1), e.Rr(e.n()), e.imm(0));
    e.setTr(e.t1);
}

static void emit_ADD(sh4_emit_ctx &e) { e.e3(MIR_ADDS, e.Rr(e.n()), e.Rr(e.n()), e.Rr(e.m())); }
static void emit_SUB(sh4_emit_ctx &e) { e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.Rr(e.m())); }
static void emit_AND(sh4_emit_ctx &e) { e.e3(MIR_ANDS, e.Rr(e.n()), e.Rr(e.n()), e.Rr(e.m())); }
static void emit_OR(sh4_emit_ctx &e) { e.e3(MIR_ORS, e.Rr(e.n()), e.Rr(e.n()), e.Rr(e.m())); }
static void emit_XOR(sh4_emit_ctx &e) { e.e3(MIR_XORS, e.Rr(e.n()), e.Rr(e.n()), e.Rr(e.m())); }

static void emit_TST(sh4_emit_ctx &e) {
    e.e3(MIR_ANDS, e.reg(e.t0), e.Rr(e.n()), e.Rr(e.m()));
    e.e3(MIR_EQS, e.reg(e.t1), e.reg(e.t0), e.imm(0));
    e.setTr(e.t1);
}

static void emit_NOT(sh4_emit_ctx &e) { e.e3(MIR_XORS, e.Rr(e.n()), e.Rr(e.m()), e.imm(-1)); }
static void emit_NEG(sh4_emit_ctx &e) { e.e2(MIR_NEGS, e.Rr(e.n()), e.Rr(e.m())); }
static void emit_EXTUB(sh4_emit_ctx &e) { e.e3(MIR_ANDS, e.Rr(e.n()), e.Rr(e.m()), e.imm(0xFF)); }
static void emit_EXTUW(sh4_emit_ctx &e) { e.e3(MIR_ANDS, e.Rr(e.n()), e.Rr(e.m()), e.imm(0xFFFF)); }
static void emit_EXTSB(sh4_emit_ctx &e) { e.e2(MIR_EXT8, e.Rr(e.n()), e.Rr(e.m())); }
static void emit_EXTSW(sh4_emit_ctx &e) { e.e2(MIR_EXT16, e.Rr(e.n()), e.Rr(e.m())); }

static void emit_CMPEQ(sh4_emit_ctx &e) {
    e.e3(MIR_EQS, e.reg(e.t1), e.Rr(e.n()), e.Rr(e.m()));
    e.setTr(e.t1);
}

static void emit_CMPHS(sh4_emit_ctx &e) {
    e.e3(MIR_UGES, e.reg(e.t1), e.Rr(e.n()), e.Rr(e.m()));
    e.setTr(e.t1);
}

static void emit_CMPGE(sh4_emit_ctx &e) {
    e.e3(MIR_GES, e.reg(e.t1), e.Rr(e.n()), e.Rr(e.m()));
    e.setTr(e.t1);
}

static void emit_CMPHI(sh4_emit_ctx &e) {
    e.e3(MIR_UGTS, e.reg(e.t1), e.Rr(e.n()), e.Rr(e.m()));
    e.setTr(e.t1);
}

static void emit_CMPGT(sh4_emit_ctx &e) {
    e.e3(MIR_GTS, e.reg(e.t1), e.Rr(e.n()), e.Rr(e.m()));
    e.setTr(e.t1);
}

static void emit_MULL(sh4_emit_ctx &e) {
    e.e3(MIR_MULS, e.reg(e.t0), e.Rr(e.n()), e.Rr(e.m()));
    e.e2(MIR_MOV, e.MEM(e.L->macl), e.reg(e.t0));
}

static void emit_SWAPB(sh4_emit_ctx &e) {
    e.log_imm(MIR_ANDS, e.reg(e.t0), e.Rr(e.m()), 0xFFFF0000);
    e.e3(MIR_URSHS, e.reg(e.t1), e.Rr(e.m()), e.imm(8));
    e.log_imm(MIR_ANDS, e.reg(e.t1), e.reg(e.t1), 0xFF);
    e.e3(MIR_LSHS, e.reg(e.t2), e.Rr(e.m()), e.imm(8));
    e.log_imm(MIR_ANDS, e.reg(e.t2), e.reg(e.t2), 0xFF00);
    e.e3(MIR_ORS, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
    e.e3(MIR_ORS, e.Rr(e.n()), e.reg(e.t0), e.reg(e.t2));
}

static void emit_SWAPW(sh4_emit_ctx &e) {
    e.e3(MIR_URSHS, e.reg(e.t0), e.Rr(e.m()), e.imm(16));
    e.e3(MIR_LSHS, e.reg(e.t1), e.Rr(e.m()), e.imm(16));
    e.e3(MIR_ORS, e.Rr(e.n()), e.reg(e.t0), e.reg(e.t1));
}

static void emit_XTRCT(sh4_emit_ctx &e) {
    e.e3(MIR_LSHS, e.reg(e.t0), e.Rr(e.m()), e.imm(16));
    e.e3(MIR_URSHS, e.reg(e.t1), e.Rr(e.n()), e.imm(16));
    e.e3(MIR_ORS, e.Rr(e.n()), e.reg(e.t0), e.reg(e.t1));
}

static void emit_MULSW(sh4_emit_ctx &e) {
    e.e2(MIR_EXT16, e.reg(e.t0), e.Rr(e.n()));
    e.e2(MIR_EXT16, e.reg(e.t1), e.Rr(e.m()));
    e.e3(MIR_MULS, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
    e.e2(MIR_MOV, e.MEM(e.L->macl), e.reg(e.t0));
}

static void emit_MULUW(sh4_emit_ctx &e) {
    e.e3(MIR_ANDS, e.reg(e.t0), e.Rr(e.n()), e.imm(0xFFFF));
    e.e3(MIR_ANDS, e.reg(e.t1), e.Rr(e.m()), e.imm(0xFFFF));
    e.e3(MIR_MULS, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
    e.e2(MIR_MOV, e.MEM(e.L->macl), e.reg(e.t0));
}

static void emit_DMULSL(sh4_emit_ctx &e) {
    e.e2(MIR_EXT32, e.reg(e.t0), e.Rr(e.n()));
    e.e2(MIR_EXT32, e.reg(e.t1), e.Rr(e.m()));
    e.e3(MIR_MUL, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
    e.e2(MIR_MOV, e.MEM(e.L->macl), e.reg(e.t0));
    e.e3(MIR_RSH, e.reg(e.t1), e.reg(e.t0), e.imm(32));
    e.e2(MIR_MOV, e.MEM(e.L->mach), e.reg(e.t1));
}

static void emit_DMULUL(sh4_emit_ctx &e) {
    e.e2(MIR_UEXT32, e.reg(e.t0), e.Rr(e.n()));
    e.e2(MIR_UEXT32, e.reg(e.t1), e.Rr(e.m()));
    e.e3(MIR_MUL, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
    e.e2(MIR_MOV, e.MEM(e.L->macl), e.reg(e.t0));
    e.e3(MIR_URSH, e.reg(e.t1), e.reg(e.t0), e.imm(32));
    e.e2(MIR_MOV, e.MEM(e.L->mach), e.reg(e.t1));
}

static void emit_CMPSTR(sh4_emit_ctx &e) {
    e.e3(MIR_XORS, e.reg(e.t0), e.Rr(e.n()), e.Rr(e.m()));
    e.e2(MIR_MOV, e.reg(e.t3), e.imm(0x01010101));
    e.e3(MIR_SUBS, e.reg(e.t1), e.reg(e.t0), e.reg(e.t3));
    e.log_imm(MIR_XORS, e.reg(e.t2), e.reg(e.t0), 0xFFFFFFFF);
    e.e3(MIR_ANDS, e.reg(e.t1), e.reg(e.t1), e.reg(e.t2));
    e.log_imm(MIR_ANDS, e.reg(e.t1), e.reg(e.t1), 0x80808080);
    e.e3(MIR_NES, e.reg(e.t1), e.reg(e.t1), e.imm(0));
    e.setTr(e.t1);
}

static void emit_ADDC(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.t0), e.Rr(e.n()), e.Rr(e.m()));
    e.e2(MIR_MOV, e.reg(e.t1), e.T());
    e.e3(MIR_UGTS, e.reg(e.t3), e.Rr(e.n()), e.reg(e.t0));
    e.e3(MIR_ADDS, e.Rr(e.n()), e.reg(e.t0), e.reg(e.t1));
    e.e3(MIR_UGTS, e.reg(e.t2), e.reg(e.t0), e.Rr(e.n()));
    e.e3(MIR_ORS, e.reg(e.t3), e.reg(e.t3), e.reg(e.t2));
    e.setTr(e.t3);
}

static void emit_SUBC(sh4_emit_ctx &e) {
    e.e3(MIR_SUBS, e.reg(e.t0), e.Rr(e.n()), e.Rr(e.m()));
    e.e2(MIR_MOV, e.reg(e.t1), e.T());
    e.e3(MIR_ULTS, e.reg(e.t3), e.Rr(e.n()), e.reg(e.t0));
    e.e3(MIR_SUBS, e.Rr(e.n()), e.reg(e.t0), e.reg(e.t1));
    e.e3(MIR_ULTS, e.reg(e.t2), e.reg(e.t0), e.Rr(e.n()));
    e.e3(MIR_ORS, e.reg(e.t3), e.reg(e.t3), e.reg(e.t2));
    e.setTr(e.t3);
}

static void emit_ADDV(sh4_emit_ctx &e) {
    e.e2(MIR_EXT32, e.reg(e.t0), e.Rr(e.n()));
    e.e2(MIR_EXT32, e.reg(e.t1), e.Rr(e.m()));
    e.e3(MIR_ADD, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
    e.e2(MIR_EXT32, e.reg(e.t3), e.reg(e.t0));
    e.e3(MIR_NE, e.reg(e.t3), e.reg(e.t0), e.reg(e.t3));
    e.e3(MIR_ADDS, e.Rr(e.n()), e.Rr(e.n()), e.Rr(e.m()));
    e.setTr(e.t3);
}

static void emit_SUBV(sh4_emit_ctx &e) {
    e.e2(MIR_EXT32, e.reg(e.t0), e.Rr(e.n()));
    e.e2(MIR_EXT32, e.reg(e.t1), e.Rr(e.m()));
    e.e3(MIR_SUB, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
    e.e2(MIR_EXT32, e.reg(e.t3), e.reg(e.t0));
    e.e3(MIR_NE, e.reg(e.t3), e.reg(e.t0), e.reg(e.t3));
    e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.Rr(e.m()));
    e.setTr(e.t3);
}

static void emit_NEGC(sh4_emit_ctx &e) {
    e.e2(MIR_NEGS, e.reg(e.t0), e.Rr(e.m()));
    e.e2(MIR_MOV, e.reg(e.t1), e.T());
    e.e3(MIR_SUBS, e.Rr(e.n()), e.reg(e.t0), e.reg(e.t1));
    e.e3(MIR_NES, e.reg(e.t3), e.reg(e.t0), e.imm(0));
    e.e3(MIR_ULTS, e.reg(e.t2), e.reg(e.t0), e.Rr(e.n()));
    e.e3(MIR_ORS, e.reg(e.t3), e.reg(e.t3), e.reg(e.t2));
    e.setTr(e.t3);
}

static void emit_DIV0S(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.t0), e.MEM(e.L->sr));
    e.log_imm(MIR_ANDS, e.reg(e.t0), e.reg(e.t0), ~0x301);
    e.e3(MIR_URSHS, e.reg(e.t1), e.Rr(e.n()), e.imm(31));
    e.e3(MIR_URSHS, e.reg(e.t2), e.Rr(e.m()), e.imm(31));
    e.e3(MIR_XORS, e.reg(e.t3), e.reg(e.t1), e.reg(e.t2));
    e.e3(MIR_LSHS, e.reg(e.t1), e.reg(e.t1), e.imm(8));
    e.e3(MIR_ORS, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
    e.e3(MIR_LSHS, e.reg(e.t2), e.reg(e.t2), e.imm(9));
    e.e3(MIR_ORS, e.reg(e.t0), e.reg(e.t0), e.reg(e.t2));
    e.e3(MIR_ORS, e.reg(e.t0), e.reg(e.t0), e.reg(e.t3));
    e.e2(MIR_MOV, e.MEM(e.L->sr), e.reg(e.t0));
    e.reloadT();
}

static void emit_DIV1(sh4_emit_ctx &e) {
    e.flushT();
    MIR_label_t Lsub = MIR_new_label(e.ctx), Ldone = MIR_new_label(e.ctx);
    e.e2(MIR_MOV, e.reg(e.t0), e.MEM(e.L->sr));
    e.e3(MIR_URSHS, e.reg(e.t1), e.Rr(e.n()), e.imm(31));
    e.e3(MIR_ANDS, e.reg(e.t2), e.reg(e.t0), e.imm(1));
    e.e3(MIR_LSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(1));
    e.e3(MIR_ORS, e.Rr(e.n()), e.Rr(e.n()), e.reg(e.t2));
    e.e3(MIR_URSHS, e.reg(e.t2), e.reg(e.t0), e.imm(8));
    e.e3(MIR_ANDS, e.reg(e.t2), e.reg(e.t2), e.imm(1));
    e.e3(MIR_URSHS, e.reg(e.t3), e.reg(e.t0), e.imm(9));
    e.e3(MIR_ANDS, e.reg(e.t3), e.reg(e.t3), e.imm(1));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BEQ, MIR_new_label_op(e.ctx, Lsub), e.reg(e.t2), e.reg(e.t3)));
    e.e2(MIR_MOV, e.reg(e.t0), e.Rr(e.n()));
    e.e3(MIR_ADDS, e.Rr(e.n()), e.Rr(e.n()), e.Rr(e.m()));
    e.e3(MIR_ULTS, e.reg(e.t0), e.Rr(e.n()), e.reg(e.t0));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Ldone)));
    MIR_append_insn(e.ctx, e.fi, Lsub);
    e.e2(MIR_MOV, e.reg(e.t0), e.Rr(e.n()));
    e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.Rr(e.m()));
    e.e3(MIR_UGTS, e.reg(e.t0), e.Rr(e.n()), e.reg(e.t0));
    MIR_append_insn(e.ctx, e.fi, Ldone);
    e.e3(MIR_XORS, e.reg(e.t1), e.reg(e.t1), e.reg(e.t0));
    e.e3(MIR_XORS, e.reg(e.t1), e.reg(e.t1), e.reg(e.t3));
    e.e3(MIR_EQS, e.reg(e.t2), e.reg(e.t1), e.reg(e.t3));
    e.e2(MIR_MOV, e.reg(e.t0), e.MEM(e.L->sr));
    e.log_imm(MIR_ANDS, e.reg(e.t0), e.reg(e.t0), ~0x101);
    e.e3(MIR_LSHS, e.reg(e.t1), e.reg(e.t1), e.imm(8));
    e.e3(MIR_ORS, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
    e.e3(MIR_ORS, e.reg(e.t0), e.reg(e.t0), e.reg(e.t2));
    e.e2(MIR_MOV, e.MEM(e.L->sr), e.reg(e.t0));
    e.reloadT();
}

struct sh4_div32_idiom {
    u32 prefix{}, count{}, lo{}, hi{}, divisor{};
    bool is_signed{};
};

static sh4_div32_idiom match_div32(const u16 *ops, u32 size, u32 known, const u32 *values) {
    sh4_div32_idiom out{};
    if (size < 65) return out;
    auto zero = [&](u32 r) { return (known & (1u << r)) && values[r] == 0; };
    u32 p = 0;
    if (ops[0] == 0x0019) { // DIV0U; (ROTCL lo; DIV1 divisor,hi) x32
        out.lo = (ops[1] >> 8) & 15;
        out.hi = (ops[2] >> 8) & 15;
        out.divisor = (ops[2] >> 4) & 15;
        if (!zero(out.hi)) return {};
    } else if ((ops[0] & 0xf00f) == 0x2007) {
        // DIV0S zero,lo; [MOVT sign]; SUBC hi,hi; SUBC zero,lo; DIV0S divisor,hi.
        out.is_signed = true;
        out.lo = (ops[0] >> 8) & 15;
        const u32 z = (ops[0] >> 4) & 15;
        if (!zero(z)) return {};
        p = 1;
        const bool saves_sign = (ops[p] & 0xf0ff) == 0x0029;
        const u32 sign_reg = (ops[p] >> 8) & 15;
        if (saves_sign) p++;
        out.hi = (ops[p] >> 8) & 15;
        if (ops[p++] != (0x300a | (out.hi << 8) | (out.hi << 4)) ||
            ops[p++] != (0x300a | (out.lo << 8) | (z << 4))) return {};
        out.divisor = (ops[p] >> 4) & 15;
        if (ops[p] != (0x2007 | (out.hi << 8) | (out.divisor << 4)) ||
            z == out.lo || z == out.hi || z == out.divisor) return {};
        if (saves_sign && (sign_reg == z || sign_reg == out.lo ||
                           sign_reg == out.hi || sign_reg == out.divisor)) return {};
        out.prefix = p;
    } else return {};
    if (out.lo == out.hi || out.lo == out.divisor || out.hi == out.divisor || size < p + 65) return {};
    for (u32 i = 0; i < 32; i++) {
        if (ops[p + 1 + i * 2] != (0x4024 | (out.lo << 8)) ||
            ops[p + 2 + i * 2] != (0x3004 | (out.hi << 8) | (out.divisor << 4))) return {};
    }
    out.count = p + 65;
    return out;
}

static void emit_div32(sh4_emit_ctx &e, const sh4_div32_idiom &d) {
    auto nr = [&](const char *name) {
        char buf[48];
        snprintf(buf, sizeof(buf), "div%08x_%u_%s", e.blk_start, e.cur_cell, name);
        return MIR_new_func_reg(e.ctx, e.fi->u.func, MIR_T_I64, buf);
    };
    const auto a = nr("a"), an = nr("an"), m = nr("m"), sign = nr("sign"),
               amag = nr("amag"), dmag = nr("dmag"), q = nr("q"), rem = nr("rem"),
               qt = nr("qt"), t = nr("t"), Q = nr("Q"), tmp = nr("tmp"), sr = nr("sr");
    auto r = [&](MIR_reg_t v) { return e.reg(v); };
    if (d.is_signed) {
        // Prepared hi is 0/-1 and lo is original dividend - sign(dividend).
        e.e3(MIR_ANDS, r(an), e.Rr(d.hi), e.imm(1));
        e.e3(MIR_ADDS, r(a), e.Rr(d.lo), r(an));
        e.e3(MIR_URSHS, r(m), e.Rr(d.divisor), e.imm(31));
        e.e3(MIR_XORS, r(sign), r(an), r(m));
        e.e2(MIR_NEGS, r(tmp), r(an));
        e.e3(MIR_XORS, r(amag), r(a), r(tmp));
        e.e3(MIR_ADDS, r(amag), r(amag), r(an));
        e.e2(MIR_NEGS, r(tmp), r(m));
        e.e3(MIR_XORS, r(dmag), e.Rr(d.divisor), r(tmp));
        e.e3(MIR_ADDS, r(dmag), r(dmag), r(m));
    } else {
        e.e2(MIR_MOV, r(an), e.imm(0));
        e.e2(MIR_MOV, r(m), e.imm(0));
        e.e2(MIR_MOV, r(sign), e.imm(0));
        e.e2(MIR_MOV, r(a), e.Rr(d.lo));
        e.e2(MIR_MOV, r(amag), r(a));
        e.e2(MIR_MOV, r(dmag), e.Rr(d.divisor));
    }
    // A zero divisor is not an SH4 exception: this idiom produces the all-one magnitude quotient.
    // x86 DIV traps; ARM UDIV returns a different value.
    MIR_label_t divided = MIR_new_label(e.ctx);
    e.e2(MIR_MOV, r(q), e.imm(-1));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BEQS, MIR_new_label_op(e.ctx, divided), r(dmag), e.imm(0)));
    e.e3(MIR_UDIVS, r(q), r(amag), r(dmag));
    MIR_append_insn(e.ctx, e.fi, divided);
    e.e2(MIR_NEGS, r(tmp), r(sign));
    e.e3(MIR_XORS, r(q), r(q), r(tmp));
    e.e3(MIR_ADDS, r(q), r(q), r(sign));
    e.e3(MIR_MULS, r(tmp), r(q), e.Rr(d.divisor));
    e.e3(MIR_SUBS, r(rem), r(a), r(tmp));

    // The exact *intermediate* state after the 32nd DIV1. All arithmetic is modulo 2^32:
    // qt=q-sign; T=qt&1; Q=M xor !T;
    // lo=(qt>>1)|(sign<<31); hi=rem-an+(an-Q)*abs(divisor).
    e.e3(MIR_SUBS, r(qt), r(q), r(sign));
    e.e3(MIR_ANDS, r(t), r(qt), e.imm(1));
    e.e3(MIR_XORS, r(Q), r(m), r(t));
    e.e3(MIR_XORS, r(Q), r(Q), e.imm(1));
    e.e3(MIR_SUBS, r(tmp), r(an), r(Q));
    e.e3(MIR_MULS, r(tmp), r(tmp), r(dmag));
    e.e3(MIR_SUBS, e.Rr(d.hi), r(rem), r(an));
    e.e3(MIR_ADDS, e.Rr(d.hi), e.Rr(d.hi), r(tmp));
    e.e3(MIR_URSHS, e.Rr(d.lo), r(qt), e.imm(1));
    e.e3(MIR_LSHS, r(tmp), r(sign), e.imm(31));
    e.e3(MIR_ORS, e.Rr(d.lo), e.Rr(d.lo), r(tmp));
    e.e2(MIR_MOV, r(sr), e.MEM(e.L->sr));
    e.e3(MIR_ANDS, r(sr), r(sr), e.imm(~0x301));
    e.e3(MIR_LSHS, r(tmp), r(Q), e.imm(8));
    e.e3(MIR_ORS, r(sr), r(sr), r(tmp));
    e.e3(MIR_LSHS, r(tmp), r(m), e.imm(9));
    e.e3(MIR_ORS, r(sr), r(sr), r(tmp));
    e.e3(MIR_ORS, r(sr), r(sr), r(t));
    e.e2(MIR_MOV, e.MEM(e.L->sr), r(sr));
    e.setTr(t);
}

static void emit_SHLD(sh4_emit_ctx &e) {
    MIR_label_t Lneg = MIR_new_label(e.ctx), Lz = MIR_new_label(e.ctx), Lend = MIR_new_label(e.ctx);
    e.e3(MIR_ANDS, e.reg(e.t0), e.Rr(e.m()), e.imm(0x1F));
    e.log_imm(MIR_ANDS, e.reg(e.t1), e.Rr(e.m()), 0x80000000);
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lneg), e.reg(e.t1), e.imm(0)));
    e.e3(MIR_LSHS, e.Rr(e.n()), e.Rr(e.n()), e.reg(e.t0));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lend)));
    MIR_append_insn(e.ctx, e.fi, Lneg);
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lz), e.reg(e.t0), e.imm(0)));
    e.e2(MIR_MOV, e.Rr(e.n()), e.imm(0));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lend)));
    MIR_append_insn(e.ctx, e.fi, Lz);
    e.e2(MIR_MOV, e.reg(e.t1), e.imm(32));
    e.e3(MIR_SUBS, e.reg(e.t1), e.reg(e.t1), e.reg(e.t0));
    e.e3(MIR_URSHS, e.Rr(e.n()), e.Rr(e.n()), e.reg(e.t1));
    MIR_append_insn(e.ctx, e.fi, Lend);
}

static void emit_SHAD(sh4_emit_ctx &e) {
    MIR_label_t Lneg = MIR_new_label(e.ctx), Lz = MIR_new_label(e.ctx), Lend = MIR_new_label(e.ctx);
    e.e3(MIR_ANDS, e.reg(e.t0), e.Rr(e.m()), e.imm(0x1F));
    e.log_imm(MIR_ANDS, e.reg(e.t1), e.Rr(e.m()), 0x80000000);
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lneg), e.reg(e.t1), e.imm(0)));
    e.e3(MIR_LSHS, e.Rr(e.n()), e.Rr(e.n()), e.reg(e.t0));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lend)));
    MIR_append_insn(e.ctx, e.fi, Lneg);
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lz), e.reg(e.t0), e.imm(0)));
    e.e3(MIR_RSHS, e.Rr(e.n()), e.Rr(e.n()), e.imm(31));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lend)));
    MIR_append_insn(e.ctx, e.fi, Lz);
    e.e2(MIR_MOV, e.reg(e.t1), e.imm(32));
    e.e3(MIR_SUBS, e.reg(e.t1), e.reg(e.t1), e.reg(e.t0));
    e.e3(MIR_RSHS, e.Rr(e.n()), e.Rr(e.n()), e.reg(e.t1));
    MIR_append_insn(e.ctx, e.fi, Lend);
}

static void emit_ADDIMM(sh4_emit_ctx &e) { e.e3(MIR_ADDS, e.Rr(e.n()), e.Rr(e.n()), e.imm(e.simm())); }

static void emit_CMPEQIMM(sh4_emit_ctx &e) {
    e.e3(MIR_EQS, e.reg(e.t1), e.Rr(0), e.imm(e.simm()));
    e.setTr(e.t1);
}

static void emit_TSTIMM(sh4_emit_ctx &e) {
    e.log_imm(MIR_ANDS, e.reg(e.t0), e.Rr(0), e.zimm());
    e.e3(MIR_EQS, e.reg(e.t1), e.reg(e.t0), e.imm(0));
    e.setTr(e.t1);
}

static void emit_ANDIMM(sh4_emit_ctx &e) { e.log_imm(MIR_ANDS, e.Rr(0), e.Rr(0), e.zimm()); }
static void emit_XORIMM(sh4_emit_ctx &e) { e.log_imm(MIR_XORS, e.Rr(0), e.Rr(0), e.zimm()); }
static void emit_ORIMM(sh4_emit_ctx &e) { e.log_imm(MIR_ORS, e.Rr(0), e.Rr(0), e.zimm()); }

static void emit_MOVCAL(sh4_emit_ctx &e) { e.emit_store(e.r[e.n()], 4, e.r[0]); }

static void emit_TASB(sh4_emit_ctx &e) {
    e.emit_load(e.r[e.n()], 1, e.tval);
    e.e3(MIR_EQS, e.reg(e.t1), e.reg(e.tval), e.imm(0));
    e.setTr(e.t1);
    e.e3(MIR_ORS, e.reg(e.t0), e.reg(e.tval), e.imm(0x80));
    e.emit_store(e.r[e.n()], 1, e.t0);
}

static void emit_MACX(sh4_emit_ctx &e) {
    i32 sz = ((e.op & 0xF00F) == 0x000F) ? 4 : 2;
    e.emit_load(e.r[e.n()], sz, e.t0);
    if (sz == 4) e.e2(MIR_EXT32, e.reg(e.t0), e.reg(e.t0));
    e.emit_load(e.r[e.m()], sz, e.t1);
    if (sz == 4) e.e2(MIR_EXT32, e.reg(e.t1), e.reg(e.t1));
    e.e3(MIR_ADDS, e.Rr(e.n()), e.Rr(e.n()), e.imm(sz));
    e.e3(MIR_ADDS, e.Rr(e.m()), e.Rr(e.m()), e.imm(sz));
    e.e3(MIR_MUL, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
    e.e2(MIR_MOV, e.reg(e.t1), MIR_new_mem_op(e.ctx, MIR_T_U32, e.L->mach, e.cpu, 0, 1));
    e.e3(MIR_LSH, e.reg(e.t1), e.reg(e.t1), e.imm(32));
    e.e2(MIR_MOV, e.reg(e.t2), MIR_new_mem_op(e.ctx, MIR_T_U32, e.L->macl, e.cpu, 0, 1));
    e.e3(MIR_OR, e.reg(e.t1), e.reg(e.t1), e.reg(e.t2));
    e.e3(MIR_ADD, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
    e.e2(MIR_MOV, e.MEM(e.L->macl), e.reg(e.t0));
    e.e3(MIR_RSH, e.reg(e.t0), e.reg(e.t0), e.imm(32));
    e.e2(MIR_MOV, e.MEM(e.L->mach), e.reg(e.t0));
}
static constexpr u32 no_lit_off = 0xFFFF'FFFFu;
// Within one TLB page, PA is contiguous.
static inline u32 mmu_lit_off(const sh4_emit_ctx &e, u32 addr) {
    if (e.nofast && !e.lit_pg_mask) return no_lit_off;
    u32 ofm = e.lit_pg_mask ? e.lit_pg_mask : 0x3FFu;
    if ((addr & ~ofm) != (e.blk_start & ~ofm)) return no_lit_off;
    return ((e.blk_off & ~ofm) | (addr & ofm)) & 0x00FF'FFFFu;
}

static void emit_MOVx_RAMG(sh4_emit_ctx &e) {
    bool isL = (e.op & 0xF000) == 0xD000;
    u32 pc = e.cur_pc();
    u32 addr = isL ? (((pc & 0xFFFFFFFCu) + static_cast<u32>(e.op & 0xFF) * 4) + 4) : (pc + static_cast<u32>(e.op & 0xFF) * 2 + 4);
    u32 pa = addr & 0x1FFFFFFFu;
    if (!e.mmu && e.ram_ptr && static_cast<u32>(pa - 0x0C000000u) < 0x02000000u) {
        u8 *p = static_cast<u8 *>(e.ram_ptr) + (pa & 0x00FFFFFFu);
        if (e.bake_state && e.bake_state(pa & 0x00FFFFFFu) == 1) {
            i64 v = isL ? static_cast<i64>(*reinterpret_cast<const u32 *>(p))
                        : static_cast<i64>(sign_extend<16>(*reinterpret_cast<const u16 *>(p)));
            e.e2(MIR_MOV, e.Rr(e.n()), e.imm(v));
            return;
        }
        e.e2(MIR_MOV, e.reg(e.tptr), e.imm(reinterpret_cast<i64>(p)));
        if (isL) e.e2(MIR_MOV, e.Rr(e.n()), MIR_new_mem_op(e.ctx, MIR_T_U32, 0, e.tptr, 0, 1));
        else e.e2(MIR_MOV, e.Rr(e.n()), MIR_new_mem_op(e.ctx, MIR_T_I16, 0, e.tptr, 0, 1));
    } else if (e.mmu && e.ram_ptr && mmu_lit_off(e, addr) != no_lit_off) {
        // A literal in the same TLB PAGE as the code shares the code's mapping.
        u32 lit_off = mmu_lit_off(e, addr);
        u8 *p = static_cast<u8 *>(e.ram_ptr) + (lit_off);
        e.e2(MIR_MOV, e.reg(e.tptr), e.imm(reinterpret_cast<i64>(p)));
        if (isL) e.e2(MIR_MOV, e.Rr(e.n()), MIR_new_mem_op(e.ctx, MIR_T_U32, 0, e.tptr, 0, 1));
        else e.e2(MIR_MOV, e.Rr(e.n()), MIR_new_mem_op(e.ctx, MIR_T_I16, 0, e.tptr, 0, 1));
    } else {
        e.e2(MIR_MOV, e.reg(e.taddr), e.imm(static_cast<i64>(addr)));
        e.emit_load(e.taddr, isL ? 4 : 2, e.r[e.n()]);
    }
}

static void emit_MOVBL(sh4_emit_ctx &e) { e.emit_load(e.r[e.m()], 1, e.r[e.n()]); }
static void emit_MOVWL(sh4_emit_ctx &e) { e.emit_load(e.r[e.m()], 2, e.r[e.n()]); }
static void emit_MOVLL(sh4_emit_ctx &e) { e.emit_load(e.r[e.m()], 4, e.r[e.n()]); }

static void emit_MOVBP(sh4_emit_ctx &e) {
    e.emit_load(e.r[e.m()], 1, e.r[e.n()]);
    if (e.n() != e.m()) e.e3(MIR_ADDS, e.Rr(e.m()), e.Rr(e.m()), e.imm(1));
}

static void emit_MOVWP(sh4_emit_ctx &e) {
    e.emit_load(e.r[e.m()], 2, e.r[e.n()]);
    if (e.n() != e.m()) e.e3(MIR_ADDS, e.Rr(e.m()), e.Rr(e.m()), e.imm(2));
}

static void emit_MOVLP(sh4_emit_ctx &e) {
    e.emit_load(e.r[e.m()], 4, e.r[e.n()]);
    if (e.n() != e.m()) e.e3(MIR_ADDS, e.Rr(e.m()), e.Rr(e.m()), e.imm(4));
}

static void emit_MOVBS(sh4_emit_ctx &e) { e.emit_store(e.r[e.n()], 1, e.r[e.m()]); }
static void emit_MOVWS(sh4_emit_ctx &e) { e.emit_store(e.r[e.n()], 2, e.r[e.m()]); }
static void emit_MOVLS(sh4_emit_ctx &e) { e.emit_store(e.r[e.n()], 4, e.r[e.m()]); }

static void emit_MOVBM(sh4_emit_ctx &e) {
    e.e3(MIR_SUBS, e.reg(e.taddr), e.Rr(e.n()), e.imm(1));
    e.emit_store(e.taddr, 1, e.r[e.m()]);
    e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.imm(1));
}

static void emit_MOVWM(sh4_emit_ctx &e) {
    e.e3(MIR_SUBS, e.reg(e.taddr), e.Rr(e.n()), e.imm(2));
    e.emit_store(e.taddr, 2, e.r[e.m()]);
    e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.imm(2));
}

static void emit_MOVLM(sh4_emit_ctx &e) {
    e.e3(MIR_SUBS, e.reg(e.taddr), e.Rr(e.n()), e.imm(4));
    e.emit_store(e.taddr, 4, e.r[e.m()]);
    e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.imm(4));
}

static void emit_MOVBL0(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(0), e.Rr(e.m()));
    e.emit_load(e.taddr, 1, e.r[e.n()]);
}

static void emit_MOVWL0(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(0), e.Rr(e.m()));
    e.emit_load(e.taddr, 2, e.r[e.n()]);
}

static void emit_MOVLL0(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(0), e.Rr(e.m()));
    e.emit_load(e.taddr, 4, e.r[e.n()]);
}

static void emit_MOVBS0(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(0), e.Rr(e.n()));
    e.emit_store(e.taddr, 1, e.r[e.m()]);
}

static void emit_MOVWS0(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(0), e.Rr(e.n()));
    e.emit_store(e.taddr, 2, e.r[e.m()]);
}

static void emit_MOVLS0(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(0), e.Rr(e.n()));
    e.emit_store(e.taddr, 4, e.r[e.m()]);
}

static void emit_MOVLL4(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(e.m()), e.imm(e.disp() * 4));
    e.emit_load(e.taddr, 4, e.r[e.n()]);
}

static void emit_MOVLS4(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(e.n()), e.imm(e.disp() * 4));
    e.emit_store(e.taddr, 4, e.r[e.m()]);
}

static void emit_MOVBL4(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(e.m()), e.imm(e.disp()));
    e.emit_load(e.taddr, 1, e.r[0]);
}

static void emit_MOVWL4(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(e.m()), e.imm(e.disp() * 2));
    e.emit_load(e.taddr, 2, e.r[0]);
}

static void emit_MOVBS4(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(e.m()), e.imm(e.disp()));
    e.emit_store(e.taddr, 1, e.r[0]);
}

static void emit_MOVWS4(sh4_emit_ctx &e) {
    e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(e.m()), e.imm(e.disp() * 2));
    e.emit_store(e.taddr, 2, e.r[0]);
}

static void emit_MOVBLG(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.taddr), e.MEM(e.L->gbr));
    e.e3(MIR_ADDS, e.reg(e.taddr), e.reg(e.taddr), e.imm(e.zimm() * 1));
    e.emit_load(e.taddr, 1, e.r[0]);
}

static void emit_MOVWLG(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.taddr), e.MEM(e.L->gbr));
    e.e3(MIR_ADDS, e.reg(e.taddr), e.reg(e.taddr), e.imm(e.zimm() * 2));
    e.emit_load(e.taddr, 2, e.r[0]);
}

static void emit_MOVLLG(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.taddr), e.MEM(e.L->gbr));
    e.e3(MIR_ADDS, e.reg(e.taddr), e.reg(e.taddr), e.imm(e.zimm() * 4));
    e.emit_load(e.taddr, 4, e.r[0]);
}

static void emit_MOVBSG(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.taddr), e.MEM(e.L->gbr));
    e.e3(MIR_ADDS, e.reg(e.taddr), e.reg(e.taddr), e.imm(e.zimm() * 1));
    e.emit_store(e.taddr, 1, e.r[0]);
}

static void emit_MOVWSG(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.taddr), e.MEM(e.L->gbr));
    e.e3(MIR_ADDS, e.reg(e.taddr), e.reg(e.taddr), e.imm(e.zimm() * 2));
    e.emit_store(e.taddr, 2, e.r[0]);
}

static void emit_MOVLSG(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.taddr), e.MEM(e.L->gbr));
    e.e3(MIR_ADDS, e.reg(e.taddr), e.reg(e.taddr), e.imm(e.zimm() * 4));
    e.emit_store(e.taddr, 4, e.r[0]);
}

static void emit_TSTB_GBR(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.taddr), e.MEM(e.L->gbr));
    e.e3(MIR_ADDS, e.reg(e.taddr), e.reg(e.taddr), e.Rr(0));
    e.emit_load(e.taddr, 1, e.t0);
    e.log_imm(MIR_ANDS, e.reg(e.t0), e.reg(e.t0), e.zimm());
    e.e3(MIR_EQS, e.reg(e.t1), e.reg(e.t0), e.imm(0));
    e.setTr(e.t1);
}

static void emit_ANDB_GBR(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.taddr), e.MEM(e.L->gbr));
    e.e3(MIR_ADDS, e.reg(e.taddr), e.reg(e.taddr), e.Rr(0));
    e.emit_load(e.taddr, 1, e.t0);
    e.log_imm(MIR_ANDS, e.reg(e.t0), e.reg(e.t0), e.zimm());
    e.emit_store(e.taddr, 1, e.t0);
}

static void emit_XORB_GBR(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.taddr), e.MEM(e.L->gbr));
    e.e3(MIR_ADDS, e.reg(e.taddr), e.reg(e.taddr), e.Rr(0));
    e.emit_load(e.taddr, 1, e.t0);
    e.log_imm(MIR_XORS, e.reg(e.t0), e.reg(e.t0), e.zimm());
    e.emit_store(e.taddr, 1, e.t0);
}

static void emit_ORB_GBR(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.taddr), e.MEM(e.L->gbr));
    e.e3(MIR_ADDS, e.reg(e.taddr), e.reg(e.taddr), e.Rr(0));
    e.emit_load(e.taddr, 1, e.t0);
    e.log_imm(MIR_ORS, e.reg(e.t0), e.reg(e.t0), e.zimm());
    e.emit_store(e.taddr, 1, e.t0);
}

static void emit_STS(sh4_emit_ctx &e) {
    i64 so = (e.fb() == 0x000A) ? e.L->mach : (e.fb() == 0x001A) ? e.L->macl : (e.fb() == 0x002A)                                     ? e.L->pr : e.L->fpul;
    e.e2(MIR_MOV, e.Rr(e.n()), MIR_new_mem_op(e.ctx, MIR_T_I32, so, e.cpu, 0, 1));
}

static void emit_LDS(sh4_emit_ctx &e) {
    i64 so = (e.fb() == 0x400A) ? e.L->mach : (e.fb() == 0x401A) ? e.L->macl : (e.fb() == 0x402A)                                     ? e.L->pr : e.L->fpul;
    e.e2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, so, e.cpu, 0, 1), e.Rr(e.n()));
}

static void emit_STSL(sh4_emit_ctx &e) {
    i64 so = (e.fb() == 0x4002) ? e.L->mach : (e.fb() == 0x4012) ? e.L->macl : (e.fb() == 0x4022)                                     ? e.L->pr : e.L->fpul;
    e.e3(MIR_SUBS, e.reg(e.taddr), e.Rr(e.n()), e.imm(4));
    e.e2(MIR_MOV, e.reg(e.t0), MIR_new_mem_op(e.ctx, MIR_T_I32, so, e.cpu, 0, 1));
    e.emit_store(e.taddr, 4, e.t0);
    e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.imm(4));
}

static void emit_LDSL(sh4_emit_ctx &e) {
    i64 so = (e.fb() == 0x4006) ? e.L->mach : (e.fb() == 0x4016) ? e.L->macl : (e.fb() == 0x4026)                                     ? e.L->pr : e.L->fpul;
    e.emit_load(e.r[e.n()], 4, e.t0);
    e.e2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, so, e.cpu, 0, 1), e.reg(e.t0));
    e.e3(MIR_ADDS, e.Rr(e.n()), e.Rr(e.n()), e.imm(4));
}

// 0x4X36 = lds.l @Rm+,SGR, undocumented selector 3.
static void emit_LDSMSGR(sh4_emit_ctx &e) {
    e.emit_load(e.r[e.n()], 4, e.t0);
    e.e2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, e.L->sgr, e.cpu, 0, 1), e.reg(e.t0));
    e.e3(MIR_ADDS, e.Rr(e.n()), e.Rr(e.n()), e.imm(4));
}

static void emit_STC(sh4_emit_ctx &e) {
    if (e.fb() == 0x0002) e.flushT();
    i64 so = (e.fb() == 0x0012) ? e.L->gbr : (e.fb() == 0x0002) ? e.L->sr : (e.fb() == 0x0022)                                    ? e.L->vbr :
             (e.fb() == 0x0032)                                    ? e.L->ssr : (e.fb() == 0x003A)                                    ? e.L->sgr : (e.fb() == 0x0042)                                    ? e.L->spc :
             (e.fb() == 0x00FA)                                    ? e.L->dbr : e.L->fpscr; // 0x006A = STS FPSCR,Rn
    e.e2(MIR_MOV, e.Rr(e.n()), MIR_new_mem_op(e.ctx, MIR_T_I32, so, e.cpu, 0, 1));
}

static void emit_LDC(sh4_emit_ctx &e) { // LDC Rm,{GBR,VBR,SSR,SPC,DBR}
    i64 so = (e.fb() == 0x401E) ? e.L->gbr : (e.fb() == 0x402E) ? e.L->vbr : (e.fb() == 0x403E)                                    ? e.L->ssr :
             (e.fb() == 0x404E)                                    ? e.L->spc : e.L->dbr;
    e.e2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, so, e.cpu, 0, 1), e.Rr(e.n()));
}

static void emit_STCL(sh4_emit_ctx &e) { // STC.L {GBR,SR,VBR,SSR,SGR,SPC,DBR},@-Rn + STS.L FPSCR,@-Rn
    if (e.fb() == 0x4003) e.flushT();
    i64 so = (e.fb() == 0x4013) ? e.L->gbr : (e.fb() == 0x4003) ? e.L->sr : (e.fb() == 0x4023)                                    ? e.L->vbr :
             (e.fb() == 0x4033)                                    ? e.L->ssr : (e.fb() == 0x4032)                                    ? e.L->sgr : (e.fb() == 0x4043)                                    ? e.L->spc :
             (e.fb() == 0x40F2)                                    ? e.L->dbr : e.L->fpscr;
    e.e3(MIR_SUBS, e.reg(e.taddr), e.Rr(e.n()), e.imm(4));
    e.e2(MIR_MOV, e.reg(e.t0), MIR_new_mem_op(e.ctx, MIR_T_I32, so, e.cpu, 0, 1));
    e.emit_store(e.taddr, 4, e.t0);
    e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.imm(4));
}

static void emit_LDCL(sh4_emit_ctx &e) {
    i64 so = (e.fb() == 0x4017) ? e.L->gbr : (e.fb() == 0x4027) ? e.L->vbr : (e.fb() == 0x4037)                                    ? e.L->ssr :
             (e.fb() == 0x4047)                                    ? e.L->spc : e.L->dbr; // 0x40F6 = DBR
    e.emit_load(e.r[e.n()], 4, e.t0);
    e.e2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, so, e.cpu, 0, 1), e.reg(e.t0));
    e.e3(MIR_ADDS, e.Rr(e.n()), e.Rr(e.n()), e.imm(4));
}

static void emit_LDC_RBANK(sh4_emit_ctx &e) {
    u32 idx = (e.op >> 4) & 7;
    e.e2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, e.L->rbank + static_cast<i64>(idx) * 4, e.cpu, 0, 1), e.Rr(e.n()));
}

static void emit_STC_RBANK(sh4_emit_ctx &e) {
    u32 idx = (e.op >> 4) & 7;
    e.e2(MIR_MOV, e.Rr(e.n()), MIR_new_mem_op(e.ctx, MIR_T_I32, e.L->rbank + static_cast<i64>(idx) * 4, e.cpu, 0, 1));
}

static void emit_LDCL_RBANK(sh4_emit_ctx &e) {
    u32 idx = (e.op >> 4) & 7;
    e.emit_load(e.r[e.n()], 4, e.t0);
    e.e2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I32, e.L->rbank + static_cast<i64>(idx) * 4, e.cpu, 0, 1), e.reg(e.t0));
    e.e3(MIR_ADDS, e.Rr(e.n()), e.Rr(e.n()), e.imm(4));
}

static void emit_STCL_RBANK(sh4_emit_ctx &e) {
    u32 idx = (e.op >> 4) & 7;
    e.e3(MIR_SUBS, e.reg(e.taddr), e.Rr(e.n()), e.imm(4));
    e.e2(MIR_MOV, e.reg(e.t0), MIR_new_mem_op(e.ctx, MIR_T_I32, e.L->rbank + static_cast<i64>(idx) * 4, e.cpu, 0, 1));
    e.emit_store(e.taddr, 4, e.t0);
    e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.imm(4));
}

static void emit_FADD(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.e2(MIR_DMOV, e.reg(e.dt0), e.DRf(e.dn()));
        e.e2(MIR_DMOV, e.reg(e.dt1), e.DRf(e.dm()));
        e.e3(MIR_DADD, e.reg(e.dt0), e.reg(e.dt0), e.reg(e.dt1));
        e.e2(MIR_DMOV, e.DRf(e.dn()), e.reg(e.dt0));
    } else {
        e.e2(MIR_FMOV, e.reg(e.ft0), e.FRf(e.n()));
        e.e2(MIR_FMOV, e.reg(e.ft1), e.FRf(e.m()));
        e.e3(MIR_FADD, e.reg(e.ft0), e.reg(e.ft0), e.reg(e.ft1));
        e.e2(MIR_FMOV, e.FRf(e.n()), e.reg(e.ft0));
    }
}

static void emit_FSUB(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.e2(MIR_DMOV, e.reg(e.dt0), e.DRf(e.dn()));
        e.e2(MIR_DMOV, e.reg(e.dt1), e.DRf(e.dm()));
        e.e3(MIR_DSUB, e.reg(e.dt0), e.reg(e.dt0), e.reg(e.dt1));
        e.e2(MIR_DMOV, e.DRf(e.dn()), e.reg(e.dt0));
    } else {
        e.e2(MIR_FMOV, e.reg(e.ft0), e.FRf(e.n()));
        e.e2(MIR_FMOV, e.reg(e.ft1), e.FRf(e.m()));
        e.e3(MIR_FSUB, e.reg(e.ft0), e.reg(e.ft0), e.reg(e.ft1));
        e.e2(MIR_FMOV, e.FRf(e.n()), e.reg(e.ft0));
    }
}

static void emit_FMUL(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.e2(MIR_DMOV, e.reg(e.dt0), e.DRf(e.dn()));
        e.e2(MIR_DMOV, e.reg(e.dt1), e.DRf(e.dm()));
        e.e3(MIR_DMUL, e.reg(e.dt0), e.reg(e.dt0), e.reg(e.dt1));
        e.e2(MIR_DMOV, e.DRf(e.dn()), e.reg(e.dt0));
    } else {
        e.e2(MIR_FMOV, e.reg(e.ft0), e.FRf(e.n()));
        e.e2(MIR_FMOV, e.reg(e.ft1), e.FRf(e.m()));
        e.e3(MIR_FMUL, e.reg(e.ft0), e.reg(e.ft0), e.reg(e.ft1));
        e.e2(MIR_FMOV, e.FRf(e.n()), e.reg(e.ft0));
    }
}

static void emit_FDIV(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.e2(MIR_DMOV, e.reg(e.dt0), e.DRf(e.dn()));
        e.e2(MIR_DMOV, e.reg(e.dt1), e.DRf(e.dm()));
        e.e3(MIR_DDIV, e.reg(e.dt0), e.reg(e.dt0), e.reg(e.dt1));
        e.e2(MIR_DMOV, e.DRf(e.dn()), e.reg(e.dt0));
    } else {
        e.e2(MIR_FMOV, e.reg(e.ft0), e.FRf(e.n()));
        e.e2(MIR_FMOV, e.reg(e.ft1), e.FRf(e.m()));
        e.e3(MIR_FDIV, e.reg(e.ft0), e.reg(e.ft0), e.reg(e.ft1));
        e.e2(MIR_FMOV, e.FRf(e.n()), e.reg(e.ft0));
    }
}

static void emit_FCMPEQ(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.e2(MIR_MOV, e.reg(e.t0), e.DRu(e.dn()));
        e.e2(MIR_MOV, e.reg(e.t3), e.DRu(e.dm()));
        e.e3(MIR_EQ, e.reg(e.t1), e.reg(e.t0), e.reg(e.t3));
        e.setTr(e.t1);
    } else {
        e.e2(MIR_FMOV, e.reg(e.ft0), e.FRf(e.n()));
        e.e2(MIR_FMOV, e.reg(e.ft1), e.FRf(e.m()));
        e.e3(MIR_FEQ, e.reg(e.t1), e.reg(e.ft0), e.reg(e.ft1));
        e.setTr(e.t1);
    }
}

static void emit_FCMPGT(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.e2(MIR_DMOV, e.reg(e.dt0), e.DRf(e.dn()));
        e.e2(MIR_DMOV, e.reg(e.dt1), e.DRf(e.dm()));
        e.e3(MIR_DGT, e.reg(e.t1), e.reg(e.dt0), e.reg(e.dt1));
        e.setTr(e.t1);
    } else {
        e.e2(MIR_FMOV, e.reg(e.ft0), e.FRf(e.n()));
        e.e2(MIR_FMOV, e.reg(e.ft1), e.FRf(e.m()));
        e.e3(MIR_FGT, e.reg(e.t1), e.reg(e.ft0), e.reg(e.ft1));
        e.setTr(e.t1);
    }
}

static void emit_FMOVREG(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.e2(MIR_MOV, e.reg(e.t0), e.DRX(e.m()));
        e.e2(MIR_MOV, e.DRX(e.n()), e.reg(e.t0));
    } else {
        e.e2(MIR_MOV, e.reg(e.t0), e.FRu(e.m()));
        e.e2(MIR_MOV, e.FRu(e.n()), e.reg(e.t0));
    }
}

static void emit_FNEG(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.e2(MIR_MOV, e.reg(e.t0), e.DRu(e.dn()));
        e.log_imm(MIR_XOR, e.reg(e.t0), e.reg(e.t0), static_cast<i64>(0x8000000000000000ULL));
        e.e2(MIR_MOV, e.DRu(e.dn()), e.reg(e.t0));
    } else {
        e.e2(MIR_MOV, e.reg(e.t0), e.FRu(e.n()));
        e.log_imm(MIR_XORS, e.reg(e.t0), e.reg(e.t0), 0x80000000);
        e.e2(MIR_MOV, e.FRu(e.n()), e.reg(e.t0));
    }
}

static void emit_FABS(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.e2(MIR_MOV, e.reg(e.t0), e.DRu(e.dn()));
        e.log_imm(MIR_AND, e.reg(e.t0), e.reg(e.t0), static_cast<i64>(0x7FFFFFFFFFFFFFFFULL));
        e.e2(MIR_MOV, e.DRu(e.dn()), e.reg(e.t0));
    } else {
        e.e2(MIR_MOV, e.reg(e.t0), e.FRu(e.n()));
        e.log_imm(MIR_ANDS, e.reg(e.t0), e.reg(e.t0), 0x7FFFFFFF);
        e.e2(MIR_MOV, e.FRu(e.n()), e.reg(e.t0));
    }
}

static void emit_FLDI0(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.t0), e.imm(0));
    e.e2(MIR_MOV, e.FRu(e.n()), e.reg(e.t0));
}

static void emit_FLDI1(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.t0), e.imm(0x3F800000));
    e.e2(MIR_MOV, e.FRu(e.n()), e.reg(e.t0));
}

static void emit_FMOVSL(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.e2(MIR_MOV, e.reg(e.taddr), e.Rr(e.m()));
        e.emit_load_pair32(e.taddr, e.t0, e.t1);
        e.e3(MIR_LSH, e.reg(e.t0), e.reg(e.t0), e.imm(32));
        e.e3(MIR_OR, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
        e.e2(MIR_MOV, e.DRX(e.n()), e.reg(e.t0));
    } else {
        e.e2(MIR_MOV, e.reg(e.taddr), e.Rr(e.m()));
        e.emit_load(e.taddr, 4, e.t0);
        e.e2(MIR_MOV, e.FRu(e.n()), e.reg(e.t0));
    }
}

static void emit_FMOVSLP(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.e2(MIR_MOV, e.reg(e.taddr), e.Rr(e.m()));
        e.emit_load_pair32(e.taddr, e.t0, e.t1);
        e.e3(MIR_LSH, e.reg(e.t0), e.reg(e.t0), e.imm(32));
        e.e3(MIR_OR, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
        e.e2(MIR_MOV, e.DRX(e.n()), e.reg(e.t0));
        e.e3(MIR_ADDS, e.Rr(e.m()), e.Rr(e.m()), e.imm(8));
    } else {
        e.e2(MIR_MOV, e.reg(e.taddr), e.Rr(e.m()));
        e.emit_load(e.taddr, 4, e.t0);
        e.e2(MIR_MOV, e.FRu(e.n()), e.reg(e.t0));
        e.e3(MIR_ADDS, e.Rr(e.m()), e.Rr(e.m()), e.imm(4));
    }
}

static void emit_FMOVSL0(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(0), e.Rr(e.m()));
        e.emit_load_pair32(e.taddr, e.t0, e.t1);
        e.e3(MIR_LSH, e.reg(e.t0), e.reg(e.t0), e.imm(32));
        e.e3(MIR_OR, e.reg(e.t0), e.reg(e.t0), e.reg(e.t1));
        e.e2(MIR_MOV, e.DRX(e.n()), e.reg(e.t0));
    } else {
        e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(0), e.Rr(e.m()));
        e.emit_load(e.taddr, 4, e.t0);
        e.e2(MIR_MOV, e.FRu(e.n()), e.reg(e.t0));
    }
}

static void emit_FMOVSS(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.e2(MIR_MOV, e.reg(e.t0), e.DRX(e.m()));
        e.e3(MIR_URSH, e.reg(e.t1), e.reg(e.t0), e.imm(32));
        e.e2(MIR_MOV, e.reg(e.taddr), e.Rr(e.n()));
        e.emit_store_pair32(e.taddr, e.t1, e.t0);
    } else {
        e.e2(MIR_MOV, e.reg(e.taddr), e.Rr(e.n()));
        e.e2(MIR_MOV, e.reg(e.t0), e.FRu(e.m()));
        e.emit_store(e.taddr, 4, e.t0);
    }
}

static void emit_FMOVSSM(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.e3(MIR_SUBS, e.reg(e.taddr), e.Rr(e.n()), e.imm(8));
        e.e2(MIR_MOV, e.reg(e.t0), e.DRX(e.m()));
        e.e3(MIR_URSH, e.reg(e.t1), e.reg(e.t0), e.imm(32));
        e.emit_store_pair32(e.taddr, e.t1, e.t0);
        e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.imm(8));
    } else {
        e.e3(MIR_SUBS, e.reg(e.taddr), e.Rr(e.n()), e.imm(4));
        e.e2(MIR_MOV, e.reg(e.t0), e.FRu(e.m()));
        e.emit_store(e.taddr, 4, e.t0);
        e.e3(MIR_SUBS, e.Rr(e.n()), e.Rr(e.n()), e.imm(4));
    }
}

static void emit_FMOVSS0(sh4_emit_ctx &e) {
    if (e.cur_sz) {
        e.e2(MIR_MOV, e.reg(e.t0), e.DRX(e.m()));
        e.e3(MIR_URSH, e.reg(e.t1), e.reg(e.t0), e.imm(32));
        e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(0), e.Rr(e.n()));
        e.emit_store_pair32(e.taddr, e.t1, e.t0);
    } else {
        e.e3(MIR_ADDS, e.reg(e.taddr), e.Rr(0), e.Rr(e.n()));
        e.e2(MIR_MOV, e.reg(e.t0), e.FRu(e.m()));
        e.emit_store(e.taddr, 4, e.t0);
    }
}

static void emit_FLDS(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.t0), e.FRu(e.n()));
    e.e2(MIR_MOV, e.MEM(e.L->fpul), e.reg(e.t0));
}

static void emit_FSTS(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.t0), e.MEM(e.L->fpul));
    e.e2(MIR_MOV, e.FRu(e.n()), e.reg(e.t0));
}

// PR=0 FCNVSD/FCNVDS is undefined
static void emit_FCNVSD(sh4_emit_ctx &e) {
    if (!e.cur_pr) return;
    e.e2(MIR_F2D, e.reg(e.dt0), MIR_new_mem_op(e.ctx, MIR_T_F, e.L->fpul, e.cpu, 0, 1));
    e.e2(MIR_DMOV, e.DRf(e.dn()), e.reg(e.dt0));
}

static void emit_FCNVDS(sh4_emit_ctx &e) {
    if (!e.cur_pr) return;
    e.e2(MIR_DMOV, e.reg(e.dt0), e.DRf(e.dn()));
    e.e2(MIR_D2F, MIR_new_mem_op(e.ctx, MIR_T_F, e.L->fpul, e.cpu, 0, 1), e.reg(e.dt0));
}

static void emit_FLOAT(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.e2(MIR_MOV, e.reg(e.t0), e.MEM(e.L->fpul));
        e.e2(MIR_I2D, e.reg(e.dt0), e.reg(e.t0));
        e.e2(MIR_DMOV, e.DRf(e.dn()), e.reg(e.dt0));
    } else {
        e.e2(MIR_MOV, e.reg(e.t0), e.MEM(e.L->fpul));
        e.e2(MIR_I2F, e.reg(e.ft0), e.reg(e.t0));
        e.e2(MIR_FMOV, e.FRf(e.n()), e.reg(e.ft0));
    }
}

static void emit_FTRC(sh4_emit_ctx &e) {
    if (e.cur_pr) { // FTRC_double DRm,FPUL: NaN -> 0x80000000; >=2^31-1 -> 0x7FFFFFFF; <=-2^31 -> 0x80000000; else trunc
        MIR_label_t Ldnum = MIR_new_label(e.ctx), Ldup = MIR_new_label(e.ctx), Ldlo = MIR_new_label(e.ctx), Lddone = MIR_new_label(e.ctx);
        e.e2(MIR_DMOV, e.reg(e.dt0), e.DRf(e.dn()));
        e.e3(MIR_DNE, e.reg(e.t0), e.reg(e.dt0), e.reg(e.dt0));
        MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BEQ, MIR_new_label_op(e.ctx, Ldnum), e.reg(e.t0), e.imm(0)));
        e.e2(MIR_MOV, e.reg(e.t0), e.imm(0x80000000));
        e.e2(MIR_MOV, e.MEM(e.L->fpul), e.reg(e.t0));
        MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lddone)));
        MIR_append_insn(e.ctx, e.fi, Ldnum);
        e.fp_const(e.dt1, &jit_ftrc_double_hi);
        e.e3(MIR_DGE, e.reg(e.t0), e.reg(e.dt0), e.reg(e.dt1));
        MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BEQ, MIR_new_label_op(e.ctx, Ldup), e.reg(e.t0), e.imm(0)));
        e.e2(MIR_MOV, e.reg(e.t0), e.imm(0x7FFFFFFF));
        e.e2(MIR_MOV, e.MEM(e.L->fpul), e.reg(e.t0));
        MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lddone)));
        MIR_append_insn(e.ctx, e.fi, Ldup);
        e.fp_const(e.dt1, &jit_ftrc_double_lo);
        e.e3(MIR_DLE, e.reg(e.t0), e.reg(e.dt0), e.reg(e.dt1));
        MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BEQ, MIR_new_label_op(e.ctx, Ldlo), e.reg(e.t0), e.imm(0)));
        e.e2(MIR_MOV, e.reg(e.t0), e.imm(0x80000000));
        e.e2(MIR_MOV, e.MEM(e.L->fpul), e.reg(e.t0));
        MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Lddone)));
        MIR_append_insn(e.ctx, e.fi, Ldlo);
        e.e2(MIR_D2I, e.reg(e.t0), e.reg(e.dt0));
        e.e2(MIR_MOV, e.MEM(e.L->fpul), e.reg(e.t0));
        MIR_append_insn(e.ctx, e.fi, Lddone);
        return;
    }
    e.e2(MIR_FMOV, e.reg(e.ft0), e.FRf(e.n()));
    MIR_label_t Lku = MIR_new_label(e.ctx), Lkl = MIR_new_label(e.ctx), Lnum = MIR_new_label(e.ctx), Ldone = MIR_new_label(e.ctx);
    e.e3(MIR_FNE, e.reg(e.t0), e.reg(e.ft0), e.reg(e.ft0));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BEQ, MIR_new_label_op(e.ctx, Lnum), e.reg(e.t0), e.imm(0)));
    e.e2(MIR_MOV, e.reg(e.t0), e.imm(0x80000000));
    e.e2(MIR_MOV, e.MEM(e.L->fpul), e.reg(e.t0));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Ldone)));
    MIR_append_insn(e.ctx, e.fi, Lnum);
    e.fp_const(e.ft1, &jit_ftrc_float_hi);
    e.e3(MIR_FLT, e.reg(e.t0), e.reg(e.ft0), e.reg(e.ft1));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lku), e.reg(e.t0), e.imm(0)));
    e.e2(MIR_FMOV, e.reg(e.ft0), e.reg(e.ft1));
    MIR_append_insn(e.ctx, e.fi, Lku);
    e.fp_const(e.ft1, &jit_ftrc_float_lo);
    e.e3(MIR_FGT, e.reg(e.t0), e.reg(e.ft0), e.reg(e.ft1));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lkl), e.reg(e.t0), e.imm(0)));
    e.e2(MIR_FMOV, e.reg(e.ft0), e.reg(e.ft1));
    MIR_append_insn(e.ctx, e.fi, Lkl);
    e.e2(MIR_F2I, e.reg(e.t0), e.reg(e.ft0));
    e.e2(MIR_MOV, e.MEM(e.L->fpul), e.reg(e.t0));
    MIR_append_insn(e.ctx, e.fi, Ldone);
}

static void emit_FMAC(sh4_emit_ctx &e) {
    e.e2(MIR_F2D, e.reg(e.dt0), e.FRf(e.n()));
    e.e2(MIR_F2D, e.reg(e.dt1), e.FRf(0));
    e.e2(MIR_F2D, e.reg(e.dt2), e.FRf(e.m()));
    e.e3(MIR_DMUL, e.reg(e.dt1), e.reg(e.dt1), e.reg(e.dt2));
    e.e3(MIR_DADD, e.reg(e.dt0), e.reg(e.dt0), e.reg(e.dt1));
    e.e2(MIR_D2F, e.FRf(e.n()), e.reg(e.dt0));
}

static void emit_FSQRT(sh4_emit_ctx &e) {
    if (e.cur_pr) {
        e.e2(MIR_DMOV, e.reg(e.dt1), e.DRf(e.dn()));
        e.e2(MIR_MOV, e.reg(e.tfn), e.imm(reinterpret_cast<i64>(e.fsqrt_d)));
        e.pin_csync_pre();
        MIR_append_insn(e.ctx, e.fi, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_sqrt_d), e.reg(e.tfn), e.reg(e.dt0), e.reg(e.dt1)));
        e.pin_csync_post();
        e.e2(MIR_DMOV, e.DRf(e.dn()), e.reg(e.dt0));
        return;
    }
    e.e2(MIR_FMOV, e.reg(e.ft1), e.FRf(e.n()));
    e.e2(MIR_MOV, e.reg(e.tfn), e.imm(reinterpret_cast<i64>(e.fsqrt_f)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.fi, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_sqrt), e.reg(e.tfn), e.reg(e.ft0), e.reg(e.ft1)));
    e.pin_csync_post();
    e.e2(MIR_FMOV, e.FRf(e.n()), e.reg(e.ft0));
}

static void emit_LDTLB(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.tfn), e.imm(reinterpret_cast<i64>(e.ldtlb)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.fi, MIR_new_call_insn(e.ctx, 3, MIR_new_ref_op(e.ctx, e.proto_ldtlb), e.reg(e.tfn), e.reg(e.cpu)));
    e.pin_csync_post();
}

static void emit_PREF(sh4_emit_ctx &e) {
    MIR_label_t Lskip = MIR_new_label(e.ctx);
    e.e3(MIR_AND, e.reg(e.tc), e.Rr(e.n()), e.imm(0xEC000000));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lskip), e.reg(e.tc), e.imm(0xE0000000)));
    e.e2(MIR_MOV, e.reg(e.taddr), e.Rr(e.n()));
    e.e2(MIR_MOV, e.reg(e.tfn), e.imm(reinterpret_cast<i64>(e.pref)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.fi, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_pref), e.reg(e.tfn), e.reg(e.cpu), e.reg(e.taddr)));
    e.pin_csync_post();
    MIR_append_insn(e.ctx, e.fi, Lskip);
}

static void emit_FSCHG(sh4_emit_ctx &e) { // FSCHG: ~FPSCR.SZ
    extern ins_t decoded[2][2][4][65536], decoded_mmu[2][2][4][65536];
    auto(*Dt)[2][4][65536] = e.mmu ? decoded_mmu : decoded;
    e.e2(MIR_MOV, e.reg(e.t0), MIR_new_mem_op(e.ctx, MIR_T_U32, e.L->fpscr, e.cpu, 0, 1));
    e.e3(MIR_XOR, e.reg(e.t0), e.reg(e.t0), e.imm(1u << 20)); // SZ
    e.e2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_U32, e.L->fpscr, e.cpu, 0, 1), e.reg(e.t0));
    e.e3(MIR_URSH, e.reg(e.t0), e.reg(e.t0), e.imm(19));
    e.e3(MIR_AND, e.reg(e.t0), e.reg(e.t0), e.imm(3));
    e.e3(MIR_MUL, e.reg(e.t0), e.reg(e.t0), e.imm(static_cast<i64>(sizeof(ins_t)) * 65536));
    for (u32 c = 0; c < 2; c++) for (u32 d = 0; d < 2; d++) {
        e.e2(MIR_MOV, e.reg(e.t1), e.imm(reinterpret_cast<i64>(&Dt[c][d][0][0])));
        e.e3(MIR_ADD, e.reg(e.t1), e.reg(e.t1), e.reg(e.t0));
        e.e2(MIR_MOV, MIR_new_mem_op(e.ctx, MIR_T_I64, e.L->dslice + static_cast<i64>(c * 2 + d) * 8, e.cpu, 0, 1), e.reg(e.t1));
    }
}

static void emit_FRCHG(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.tfn), e.imm(reinterpret_cast<i64>(e.frchg)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.fi, MIR_new_call_insn(e.ctx, 3, MIR_new_ref_op(e.ctx, e.proto_frchg), e.reg(e.tfn), e.reg(e.cpu)));
    e.pin_csync_post();
}

static void emit_LDSFPSCR(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.tfn), e.imm(reinterpret_cast<i64>(e.ldsfpscr)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.fi, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_ldsf), e.reg(e.tfn), e.reg(e.cpu), e.Rr(e.n())));
    e.pin_csync_post();
}

static void emit_LDSMFPSCR(sh4_emit_ctx &e) {
    e.emit_load(e.r[e.n()], 4, e.t0);
    e.e2(MIR_MOV, e.reg(e.tfn), e.imm(reinterpret_cast<i64>(e.ldsfpscr)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.fi, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_ldsf), e.reg(e.tfn), e.reg(e.cpu), e.reg(e.t0)));
    e.pin_csync_post();
    e.e3(MIR_ADDS, e.Rr(e.n()), e.Rr(e.n()), e.imm(4));
}

// LDC Rm,SR / LDC.L @Rm+,SR may swap the GPR bank. R8-15 unbanked.
static void emit_LDCSR(sh4_emit_ctx &e) {
    if (e.fb() == 0x4007) {
        e.emit_load(e.r[e.n()], 4, e.t0);
        e.e3(MIR_ADDS, e.Rr(e.n()), e.Rr(e.n()), e.imm(4));
    } else { e.e2(MIR_MOV, e.reg(e.t0), e.Rr(e.n())); }
    MIR_label_t Lslow = MIR_new_label(e.ctx), Ldone = MIR_new_label(e.ctx);
    e.e3(MIR_ANDS, e.reg(e.t1), e.reg(e.t0), e.imm(0x700083F3));
    e.e2(MIR_MOV, e.reg(e.t2), e.MEM(e.L->sr));
    e.e3(MIR_XOR, e.reg(e.t2), e.reg(e.t2), e.reg(e.t1));
    e.e3(MIR_ANDS, e.reg(e.t2), e.reg(e.t2), e.imm(0x60008000)); // MD | RB | FD
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lslow), e.reg(e.t2), e.imm(0)));
    e.e2(MIR_MOV, e.reg(e.t2), MIR_new_mem_op(e.ctx, MIR_T_U32, e.L->ihp, e.cpu, 0, 1));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_BNE, MIR_new_label_op(e.ctx, Lslow), e.reg(e.t2), e.imm(0)));
    e.e2(MIR_MOV, e.MEM(e.L->sr), e.reg(e.t1));
    MIR_append_insn(e.ctx, e.fi, MIR_new_insn(e.ctx, MIR_JMP, MIR_new_label_op(e.ctx, Ldone)));
    MIR_append_insn(e.ctx, e.fi, Lslow);
    for (i32 i = 0; i < 8; i++) if (e.rd[i] || e.wr[i] || sh4_rpinned(static_cast<u32>(i), e.n_pinned)) e.e2(MIR_MOV, e.MEM(e.L->r + static_cast<i64>(i) * 4), e.Rr(i));
    e.e2(MIR_MOV, e.reg(e.tfn), e.imm(reinterpret_cast<i64>(e.ldcsr)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.fi, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_ldcsr), e.reg(e.tfn), e.reg(e.cpu), e.reg(e.t0)));
    e.pin_csync_post();
    for (i32 i = 0; i < 8; i++) if (e.rd[i] || e.wr[i] || sh4_rpinned(static_cast<u32>(i), e.n_pinned)) e.e2(MIR_MOV, e.Rr(i), e.MEM(e.L->r + static_cast<i64>(i) * 4));
    MIR_append_insn(e.ctx, e.fi, Ldone);
    e.reloadT();
}

// FTRV reads ALL of FVn before writing.
static void emit_FSRRA(sh4_emit_ctx &e) {
    e.e2(MIR_FMOV, e.reg(e.ft1), e.FRf(e.n()));
    e.e2(MIR_MOV, e.reg(e.tfn), e.imm(reinterpret_cast<i64>(e.fsqrt_f)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.fi, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_sqrt), e.reg(e.tfn), e.reg(e.ft0), e.reg(e.ft1)));
    e.pin_csync_post();
    e.fp_const(e.ft1, &jit_fp_one);
    e.e3(MIR_FDIV, e.reg(e.ft0), e.reg(e.ft1), e.reg(e.ft0));
    e.e2(MIR_FMOV, e.FRf(e.n()), e.reg(e.ft0));
}

static void emit_FIPR(sh4_emit_ctx &e) {
    u32 fn = (static_cast<u32>(e.op >> 10) & 3) << 2, fm = (static_cast<u32>(e.op >> 8) & 3) << 2;
    e.e2(MIR_F2D, e.reg(e.dt0), e.FRf(fn + 0));
    e.e2(MIR_F2D, e.reg(e.dt1), e.FRf(fm + 0));
    e.e3(MIR_DMUL, e.reg(e.dt0), e.reg(e.dt0), e.reg(e.dt1));
    e.e2(MIR_D2F, e.reg(e.ft0), e.reg(e.dt0));
    for (u32 k = 1; k < 4; k++) {
        e.e2(MIR_F2D, e.reg(e.dt0), e.reg(e.ft0));
        e.e2(MIR_F2D, e.reg(e.dt1), e.FRf(fn + k));
        e.e2(MIR_F2D, e.reg(e.dt2), e.FRf(fm + k));
        e.e3(MIR_DMUL, e.reg(e.dt1), e.reg(e.dt1), e.reg(e.dt2));
        e.e3(MIR_DADD, e.reg(e.dt0), e.reg(e.dt0), e.reg(e.dt1));
        e.e2(MIR_D2F, e.reg(e.ft0), e.reg(e.dt0));
    }
    e.e2(MIR_FMOV, e.FRf(fn + 3), e.reg(e.ft0));
}

static void emit_FTRV(sh4_emit_ctx &e) {
    u32 fn = (static_cast<u32>(e.op >> 10) & 3) << 2;
    e.e2(MIR_MOV, e.reg(e.tfn), e.imm(reinterpret_cast<i64>(e.ftrv)));
    e.e2(MIR_MOV, e.reg(e.taddr), e.imm(static_cast<i64>(fn)));
    e.pin_csync_pre();
    MIR_append_insn(e.ctx, e.fi, MIR_new_call_insn(e.ctx, 4, MIR_new_ref_op(e.ctx, e.proto_ftrv), e.reg(e.tfn), e.reg(e.cpu), e.reg(e.taddr)));
    e.pin_csync_post();
}

static void emit_FSCA(sh4_emit_ctx &e) {
    u32 fn = (static_cast<u32>(e.op >> 9) & 7) << 1;
    e.e2(MIR_MOV, e.reg(e.t0), e.MEM(e.L->fpul));
    e.e3(MIR_ANDS, e.reg(e.t0), e.reg(e.t0), e.imm(0xFFFF));
    e.e2(MIR_MOV, e.reg(e.t1), e.imm(reinterpret_cast<i64>(e.fsca_table)));
    e.e3(MIR_LSH, e.reg(e.t0), e.reg(e.t0), e.imm(2));
    e.e3(MIR_ADD, e.reg(e.t0), e.reg(e.t1), e.reg(e.t0));
    e.e2(MIR_FMOV, e.reg(e.ft0), MIR_new_mem_op(e.ctx, MIR_T_F, 0, e.t0, 0, 1));
    e.e2(MIR_FMOV, e.FRf(fn), e.reg(e.ft0));
    e.e3(MIR_ADD, e.reg(e.t0), e.reg(e.t0), e.imm(0x10000));
    e.e2(MIR_FMOV, e.reg(e.ft0), MIR_new_mem_op(e.ctx, MIR_T_F, 0, e.t0, 0, 1));
    e.e2(MIR_FMOV, e.FRf(fn | 1), e.reg(e.ft0));
}

static void emit_BT_BF(sh4_emit_ctx &e) {
    i32 d = sign_extend<8>(e.op & 0xFF);
    u32 bpc = e.end_pc - 2;
    u32 not_taken = bpc + 2, taken = bpc + 4 + static_cast<u32>(d << 1);
    i32 delta = static_cast<i32>(taken - not_taken);
    e.e2(MIR_MOV, e.reg(e.t1), e.T());
    if (e.fh() == 0x8B00) e.e3(MIR_XORS, e.reg(e.t1), e.reg(e.t1), e.imm(1));
    e.e2(MIR_MOV, e.reg(e.tc), e.imm(static_cast<i64>(delta)));
    e.e3(MIR_MULS, e.reg(e.t1), e.reg(e.t1), e.reg(e.tc));
    e.e2(MIR_MOV, e.reg(e.t0), e.imm(static_cast<i64>(not_taken)));
    e.e3(MIR_ADDS, e.reg(e.t1), e.reg(e.t1), e.reg(e.t0));
    e.e2(MIR_MOV, e.MEM(e.L->pc), e.reg(e.t1));
    *e.ends_in_branch = true;
}

static void emit_BRA_BSR(sh4_emit_ctx &e) {
    i32 d = sign_extend<12>(e.op & 0xFFF);
    e.e2(MIR_MOV, e.reg(e.tbr), e.imm(static_cast<i64>(e.end_pc + static_cast<u32>(d << 1))));
    if ((e.op & 0xF000) == 0xB000) {
        e.e2(MIR_MOV, e.reg(e.t0), e.imm(static_cast<i64>(e.end_pc)));
        e.e2(MIR_MOV, e.MEM(e.L->pr), e.reg(e.t0));
    }
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_BTS_BFS(sh4_emit_ctx &e) {
    i32 d = sign_extend<8>(e.op & 0xFF);
    i32 delta = static_cast<i32>(d << 1);
    e.e2(MIR_MOV, e.reg(e.t1), e.T());
    if (e.fh() == 0x8F00) e.e3(MIR_XORS, e.reg(e.t1), e.reg(e.t1), e.imm(1));
    e.e2(MIR_MOV, e.reg(e.tc), e.imm(static_cast<i64>(delta)));
    e.e3(MIR_MULS, e.reg(e.t1), e.reg(e.t1), e.reg(e.tc));
    e.e2(MIR_MOV, e.reg(e.t0), e.imm(static_cast<i64>(e.end_pc)));
    e.e3(MIR_ADDS, e.reg(e.tbr), e.reg(e.t1), e.reg(e.t0));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_JMP(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.tbr), e.Rr(e.n()));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_JSR(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.tbr), e.Rr(e.n()));
    e.e2(MIR_MOV, e.reg(e.t0), e.imm(static_cast<i64>(e.end_pc)));
    e.e2(MIR_MOV, e.MEM(e.L->pr), e.reg(e.t0));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_BRAF(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.t0), e.imm(static_cast<i64>(e.end_pc)));
    e.e3(MIR_ADDS, e.reg(e.tbr), e.Rr(e.n()), e.reg(e.t0));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_BSRF(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.t0), e.imm(static_cast<i64>(e.end_pc)));
    e.e3(MIR_ADDS, e.reg(e.tbr), e.Rr(e.n()), e.reg(e.t0));
    e.e2(MIR_MOV, e.MEM(e.L->pr), e.reg(e.t0));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_RTS(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.tbr), e.MEM(e.L->pr));
    *e.have_delayed = *e.ends_in_branch = true;
}

static void emit_RTE(sh4_emit_ctx &e) {
    e.e2(MIR_MOV, e.reg(e.tbr), e.MEM(e.L->spc));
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
