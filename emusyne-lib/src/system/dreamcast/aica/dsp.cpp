#include "dc_aica.h"
#include "helpers/dc_diag.h"
#include "helpers/setbits.h"
#include "helpers/minmax.h"
#include "helpers/mir_code_allocator.h"
#include "mir.h"
#include "mir-gen.h"

namespace DREAMCAST::AICA {

// AICA DSP.
// Emusyne implementation written from Neill Corlett's notes and the AICA manual.
// Flycast was used only as a behavioral reference, not copied.
// Runs all 128 microprogram steps once per 44.1 kHz output sample: reads MEMS/MIXS/EXTS, multiplies
// by COEF, uses a delay-line ring buffer in wave RAM, writes EFREG[16].


// AICA 16-bit float <-> 24-bit signed int for the ring buffer.
static i32 dsp_fp_to_int(u16 v) {
    i32 sign = (v >> 15) & 1, exp = (v >> 11) & 0xF, mant = v & 0x7FF;
    i32 u = (mant << 11) | (sign << 22);
    if (exp > 11) exp = 11;
    else u ^= 1 << 22;
    u |= sign << 23;
    return sign_extend<24>(u) >> exp;
}

static u16 dsp_int_to_fp(i32 v) {
    i32 sign = (v >> 23) & 1, exp = 0;
    i32 t = (v ^ (v << 1)) & 0xFFFFFF;
    while (exp < 12 && !(t & 0x800000)) {
        t <<= 1;
        exp++;
    }
    v <<= (exp < 12 ? exp : 11);
    v = (v >> 11) & 0x7FF;
    return static_cast<u16>(v | (sign << 15) | (exp << 11));
}

void core::dsp_decode() {
    dsp.dirty = false;
    dsp.stopped = true;
    for (u32 s = 0; s < 128; s++) {
        u64 ins = dsp.MPRO[s];
        if (ins) dsp.stopped = false;
        u32 w0 = (ins >> 48) & 0xFFFF, w1 = (ins >> 32) & 0xFFFF, w2 = (ins >> 16) & 0xFFFF, w3 = ins & 0xFFFF;
        auto &o = dsp.op[s];
        o.TRA = (w0 >> 9) & 0x7F;
        o.TWT = (w0 >> 8) & 1;
        o.TWA = (w0 >> 1) & 0x7F;
        o.XSEL = (w1 >> 15) & 1;
        o.YSEL = (w1 >> 13) & 3;
        o.IRA = (w1 >> 7) & 0x3F;
        o.IWT = (w1 >> 6) & 1;
        o.IWA = (w1 >> 1) & 0x1F;
        o.TABLE = (w2 >> 15) & 1;
        o.MWT = (w2 >> 14) & 1;
        o.MRD = (w2 >> 13) & 1;
        o.EWT = (w2 >> 12) & 1;
        o.EWA = (w2 >> 8) & 0xF;
        o.ADRL = (w2 >> 7) & 1;
        o.FRCL = (w2 >> 6) & 1;
        o.SHFT = (w2 >> 4) & 3;
        o.YRL = (w2 >> 3) & 1;
        o.NEGB = (w2 >> 2) & 1;
        o.ZERO = (w2 >> 1) & 1;
        o.BSEL = w2 & 1;
        o.NOFL = (w3 >> 15) & 1;
        o.MASA = (w3 >> 9) & 0x3F;
        o.ADREB = (w3 >> 8) & 1;
        o.NXADR = (w3 >> 7) & 1;
    }
}

void core::run_dsp() {
    i32 ACC = 0, SHIFTED = 0, X = 0, Y = 0, B = 0, INPUTS = 0;
    i32 MEMVAL[4] = {0, 0, 0, 0};
    i32 FRC_REG = 0, Y_REG = 0;
    u32 ADRS_REG = 0;
    const u32 ringmask = (0x2000u << (regs.RBL & 3)) - 1; // RBL 0..3 -> (8/16/32/64)Kword - 1
    u8 *ram = static_cast<u8 *>(RAM);

    for (u32 step = 0; step < 128; step++) {
        const auto &o = dsp.op[step];

        // INPUTS read, promoted to 24-bit: MEMS(24) / MIXS(20)<<4 / EXTS(16)<<8
        if (o.IRA < 0x20) INPUTS = sign_extend<24>(dsp.MEMS[o.IRA]);
        else if (o.IRA < 0x30) INPUTS = sign_extend<24>(static_cast<i32>(dsp.MIXS[o.IRA - 0x20]) << 4);
        else if (o.IRA < 0x32) INPUTS = static_cast<i32>(static_cast<i16>(dsp.EXTS[o.IRA - 0x30])) << 8;
        else INPUTS = 0;

        if (o.IWT) dsp.MEMS[o.IWA] = MEMVAL[step & 3] & 0xFFFFFF; // result of a MRD 2-3 steps back

        if (o.ZERO) B = 0;
        else {
            B = o.BSEL ? ACC : sign_extend<24>(dsp.TEMP[(o.TRA + dsp.MDEC_CT) & 0x7F]);
            if (o.NEGB) B = -B;
        }
        X = o.XSEL ? INPUTS : sign_extend<24>(dsp.TEMP[(o.TRA + dsp.MDEC_CT) & 0x7F]);
        switch (o.YSEL) {
            case 0: Y = FRC_REG; break;
            case 1: Y = static_cast<i32>(static_cast<i16>(dsp.COEF[step])) >> 3; break; // 16-bit reg -> 13-bit signed
            case 2: Y = Y_REG >> 11; break; // bits 23:11
            case 3: Y = (Y_REG >> 4) & 0x0FFF; break; // bits 15:4
        }
        if (o.YRL) Y_REG = INPUTS;

        // shift the PREVIOUS step's accumulator
        SHIFTED = (o.SHFT == 1 || o.SHFT == 2) ? (ACC << 1) : ACC;
        if (o.SHFT < 2) SHIFTED = CLAMP(SHIFTED, -0x800000, 0x7FFFFF); // SHFT 0/1: saturate
        else SHIFTED = sign_extend<24>(SHIFTED); // SHFT 2/3: truncate to 24-bit

        ACC = static_cast<i32>((static_cast<i64>(X) * static_cast<i64>(Y)) >> 12) + B;

        if (o.TWT) dsp.TEMP[(o.TWA + dsp.MDEC_CT) & 0x7F] = SHIFTED & 0xFFFFFF;

        if (o.FRCL) FRC_REG = (o.SHFT == 3) ? (SHIFTED & 0xFFF) : ((SHIFTED >> 11) & 0x1FFF);

        if (o.MRD || o.MWT) {
            u32 addr = dsp.MADRS[o.MASA];
            if (!o.TABLE) addr += dsp.MDEC_CT;
            if (o.ADREB) addr += ADRS_REG & 0xFFF;
            if (o.NXADR) addr += 1;
            addr &= o.TABLE ? 0xFFFFu : ringmask;
            // word->byte via <<1, wrap to the 2 MB wave RAM.
            addr = ((addr << 1) + regs.RBP) & 0x1FFFFF;
            if (o.MRD) {
                u16 raw = *reinterpret_cast<u16 *>(ram + addr);
                MEMVAL[(step + 2) & 3] = o.NOFL ? (static_cast<i32>(static_cast<i16>(raw)) << 8) : dsp_fp_to_int(raw);
            }
            if (o.MWT) *reinterpret_cast<u16 *>(ram + addr) = o.NOFL ? static_cast<u16>(SHIFTED >> 8) : dsp_int_to_fp(SHIFTED);
        }

        if (o.ADRL) ADRS_REG = (o.SHFT == 3) ? ((SHIFTED >> 12) & 0xFFF) : (static_cast<u32>(INPUTS >> 16) & 0xFFF);

        if (o.EWT) dsp.EFREG[o.EWA] = (SHIFTED >> 8) & 0xFFFF;
    }
    if (--dsp.MDEC_CT == 0) dsp.MDEC_CT = ringmask + 1;
}

u64 core::dsp_mpro_hash() const {
    u64 h = 1469598103934665603ull;
    for (u32 i = 0; i < 128; i++) {
        h ^= dsp.MPRO[i];
        h *= 1099511628211ull;
    }
    return h;
}

void core::compile_dsp() {
    dsp.jit_pending = false;
#if DC_DSP_NOJIT
    dsp.jit = nullptr;
#else
    MIR_context_t ctx = static_cast<MIR_context_t>(dsp.mir_ctx);
    if (!ctx) {
        ctx = MIR_init2(nullptr, jsm::mir_code::sh4_allocator());
        MIR_gen_init(ctx);
        dsp.mir_ctx = ctx;
    }

    MIR_module_t mod = MIR_new_module(ctx, "dspm");
    MIR_type_t i32t = MIR_T_I32;
    MIR_item_t proto_fp2i = MIR_new_proto(ctx, "fp2i", 1, &i32t, 1, MIR_T_I32, "v");
    MIR_item_t proto_i2fp = MIR_new_proto(ctx, "i2fp", 1, &i32t, 1, MIR_T_I32, "v");
    MIR_item_t fi = MIR_new_func(ctx, "dspjit", 0, nullptr, 1, MIR_T_P, "cpu");
    MIR_func_t fn = fi->u.func;
    MIR_reg_t cpu = MIR_reg(ctx, "cpu", fn);
    auto NR = [&](const char *nm) { return MIR_new_func_reg(ctx, fn, MIR_T_I64, nm); };
    MIR_reg_t ACC = NR("ACC"), SHF = NR("SHF"), X = NR("X"), Y = NR("Y"), B = NR("B"), IN = NR("IN");
    MIR_reg_t MV[4] = {NR("MV0"), NR("MV1"), NR("MV2"), NR("MV3")}, FRC = NR("FRC"), YRG = NR("YRG"), ADR = NR("ADR");
    MIR_reg_t MDEC = NR("MDEC"), RMASK = NR("RMASK"), RBPr = NR("RBPr"), RAMr = NR("RAMr");
    MIR_reg_t t0 = NR("t0"), t1 = NR("t1"), t2 = NR("t2"), ad = NR("ad"), fnr = NR("fnr"), tem = NR("tem");
    auto AP = [&](MIR_insn_t i) { MIR_append_insn(ctx, fi, i); };
    auto R = [&](MIR_reg_t r) { return MIR_new_reg_op(ctx, r); };
    auto I = [&](int64_t v) { return MIR_new_int_op(ctx, v); };
    auto MB = [&](MIR_type_t ty, int64_t d, MIR_reg_t b) { return MIR_new_mem_op(ctx, ty, d, b, 0, 1); };
    auto MI = [&](MIR_type_t ty, MIR_reg_t b, MIR_reg_t idx) { return MIR_new_mem_op(ctx, ty, 0, b, idx, 1); };
    auto e2 = [&](MIR_insn_code_t c, MIR_op_t a, MIR_op_t b) { AP(MIR_new_insn(ctx, c, a, b)); };
    auto e3 = [&](MIR_insn_code_t c, MIR_op_t a, MIR_op_t b, MIR_op_t d) { AP(MIR_new_insn(ctx, c, a, b, d)); };
    auto OFF = [&](const void *p) { return static_cast<int64_t>(static_cast<const char *>(p) - reinterpret_cast<const char *>(this)); };
    const int64_t oMEMS = OFF(&dsp.MEMS[0]), oTEMP = OFF(&dsp.TEMP[0]), oEFR = OFF(&dsp.EFREG[0]), oMIXS = OFF(&dsp.MIXS[0]),
        oEXTS = OFF(&dsp.EXTS[0]), oCOEF = OFF(&dsp.COEF[0]), oMADRS = OFF(&dsp.MADRS[0]), oMDEC = OFF(&dsp.MDEC_CT),
        oRBP = OFF(&regs.RBP), oRBL = OFF(&regs.RBL), oRAM = OFF(&RAM);
    auto se24 = [&](MIR_reg_t r) {
        e3(MIR_LSHS,R(r),R(r),I(8));
        e3(MIR_RSHS,R(r),R(r),I(8));
    };

    e2(MIR_MOV, R(RAMr), MB(MIR_T_P, oRAM, cpu));
    e2(MIR_MOV, R(MDEC), MB(MIR_T_U32, oMDEC, cpu));
    e2(MIR_MOV, R(t0), MB(MIR_T_U32, oRBL, cpu));
    e3(MIR_ANDS, R(t0), R(t0), I(3));
    e2(MIR_MOV, R(RMASK), I(0x2000));
    e3(MIR_LSHS, R(RMASK), R(RMASK), R(t0));
    e3(MIR_SUBS, R(RMASK), R(RMASK), I(1));
    e2(MIR_MOV, R(RBPr), MB(MIR_T_U32, oRBP, cpu));
    for (MIR_reg_t r : {ACC, SHF, X, Y, B, IN, MV[0], MV[1], MV[2], MV[3], FRC, YRG, ADR}) e2(MIR_MOV, R(r), I(0));

    for (u32 k = 0; k < 128; k++) {
        const auto &o = dsp.op[k];
        bool need_temp = (!o.ZERO && !o.BSEL) || !o.XSEL;
        if (need_temp) {
            e3(MIR_ADDS, R(ad), R(MDEC), I(o.TRA));
            e3(MIR_ANDS, R(ad), R(ad), I(0x7F));
            e3(MIR_LSHS, R(ad), R(ad), I(2));
            e3(MIR_ADD, R(ad), R(ad), I(oTEMP));
            e2(MIR_MOV, R(tem), MI(MIR_T_U32, cpu, ad));
            se24(tem);
        }

        if (o.IRA < 0x20) {
            e2(MIR_MOV, R(IN), MB(MIR_T_U32, oMEMS + o.IRA * 4, cpu));
            se24(IN);
        } else if (o.IRA < 0x30) {
            e2(MIR_MOV, R(IN), MB(MIR_T_U32, oMIXS + (o.IRA - 0x20) * 4, cpu));
            e3(MIR_LSHS, R(IN), R(IN), I(4));
            se24(IN);
        } else if (o.IRA < 0x32) {
            e2(MIR_MOV, R(IN), MB(MIR_T_I16, oEXTS + (o.IRA - 0x30) * 4, cpu));
            e3(MIR_LSHS, R(IN), R(IN), I(8));
        } else e2(MIR_MOV, R(IN), I(0));
        if (o.IWT) {
            e3(MIR_ANDS, R(t0), R(MV[k & 3]), I(0xFFFFFF));
            e2(MIR_MOV, MB(MIR_T_U32, oMEMS + o.IWA * 4, cpu), R(t0));
        }
        if (o.ZERO) e2(MIR_MOV, R(B), I(0));
        else {
            if (o.BSEL) e2(MIR_MOV, R(B), R(ACC));
            else e2(MIR_MOV, R(B), R(tem));
            if (o.NEGB) e2(MIR_NEGS, R(B), R(B));
        }
        if (o.XSEL) e2(MIR_MOV, R(X), R(IN));
        else e2(MIR_MOV, R(X), R(tem));
        switch (o.YSEL) {
            case 0: e2(MIR_MOV, R(Y), R(FRC)); break;
            case 1: e2(MIR_MOV, R(Y), MB(MIR_T_I16, oCOEF + k * 2, cpu)); e3(MIR_RSHS, R(Y), R(Y), I(3)); break;
            case 2: e3(MIR_RSHS, R(Y), R(YRG), I(11)); break;
            case 3: e3(MIR_RSHS, R(Y), R(YRG), I(4)); e3(MIR_ANDS, R(Y), R(Y), I(0xFFF)); break;
        }
        if (o.YRL) e2(MIR_MOV, R(YRG), R(IN));
        // SHIFTED from the OLD ACC, before ACC updates
        if (o.SHFT == 1 || o.SHFT == 2) e3(MIR_LSHS, R(SHF), R(ACC), I(1));
        else e2(MIR_MOV, R(SHF), R(ACC));
        if (o.SHFT < 2) {
            MIR_label_t Lhi = MIR_new_label(ctx), Llo = MIR_new_label(ctx);
            AP(MIR_new_insn(ctx, MIR_BLES, MIR_new_label_op(ctx, Lhi), R(SHF), I(0x7FFFFF)));
            e2(MIR_MOV, R(SHF), I(0x7FFFFF));
            AP(Lhi);
            AP(MIR_new_insn(ctx, MIR_BGES, MIR_new_label_op(ctx, Llo), R(SHF), I(-0x800000)));
            e2(MIR_MOV, R(SHF), I(-0x800000));
            AP(Llo);
        } else se24(SHF);
        e2(MIR_EXT32, R(t0), R(X));
        e2(MIR_EXT32, R(t1), R(Y));
        e3(MIR_MUL, R(t0), R(t0), R(t1));
        e3(MIR_RSH, R(t0), R(t0), I(12));
        e3(MIR_ADDS, R(ACC), R(t0), R(B));
        if (o.TWT) {
            e3(MIR_ADDS, R(ad), R(MDEC), I(o.TWA));
            e3(MIR_ANDS, R(ad), R(ad), I(0x7F));
            e3(MIR_LSHS, R(ad), R(ad), I(2));
            e3(MIR_ADD, R(ad), R(ad), I(oTEMP));
            e3(MIR_ANDS, R(t0), R(SHF), I(0xFFFFFF));
            e2(MIR_MOV, MI(MIR_T_U32, cpu, ad), R(t0));
        }
        if (o.FRCL) {
            if (o.SHFT == 3) {
                e3(MIR_ANDS, R(FRC), R(SHF), I(0xFFF));
            } else {
                e3(MIR_RSHS, R(FRC), R(SHF), I(11));
                e3(MIR_ANDS, R(FRC), R(FRC), I(0x1FFF));
            }
        }
        if (o.MRD || o.MWT) {
            e2(MIR_MOV, R(ad), MB(MIR_T_U32, oMADRS + o.MASA * 4, cpu));
            if (!o.TABLE) e3(MIR_ADDS, R(ad), R(ad), R(MDEC));
            if (o.ADREB) {
                e3(MIR_ANDS, R(t0), R(ADR), I(0xFFF));
                e3(MIR_ADDS, R(ad), R(ad), R(t0));
            }
            if (o.NXADR) e3(MIR_ADDS, R(ad), R(ad), I(1));
            e3(MIR_ANDS, R(ad), R(ad), I(o.TABLE ? 0xFFFF : 0)); // TABLE: &0xFFFF else &ringmask
            if (!o.TABLE) e3(MIR_ANDS, R(ad), R(ad), R(RMASK));
            e3(MIR_LSHS, R(ad), R(ad), I(1));
            e3(MIR_ADDS, R(ad), R(ad), R(RBPr));
            e3(MIR_ANDS, R(ad), R(ad), I(0x1FFFFF));
            if (o.MRD) {
                e2(MIR_MOV, R(t1), MI(MIR_T_U16, RAMr, ad));
                if (o.NOFL) {
                    e3(MIR_LSHS, R(t1), R(t1), I(16));
                    e3(MIR_RSHS, R(t1), R(t1), I(16));
                    e3(MIR_LSHS, R(t1), R(t1), I(8));
                    e2(MIR_MOV, R(MV[(k + 2) & 3]), R(t1));
                } else {
                    e2(MIR_MOV, R(fnr), I(static_cast<int64_t>(reinterpret_cast<intptr_t>(&dsp_fp_to_int))));
                    AP(MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, proto_fp2i), R(fnr), R(t0), R(t1)));
                    e2(MIR_MOV, R(MV[(k + 2) & 3]), R(t0));
                }
            }
            if (o.MWT) {
                if (o.NOFL) { e3(MIR_RSHS, R(t0), R(SHF), I(8)); }
                else {
                    e2(MIR_MOV, R(fnr), I(static_cast<int64_t>(reinterpret_cast<intptr_t>(&dsp_int_to_fp))));
                    AP(MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, proto_i2fp), R(fnr), R(t0), R(SHF)));
                }
                e2(MIR_MOV, MI(MIR_T_U16, RAMr, ad), R(t0)); }
        }
        if (o.ADRL) {
            if (o.SHFT == 3) {
                e3(MIR_RSHS, R(ADR), R(SHF), I(12));
                e3(MIR_ANDS, R(ADR), R(ADR), I(0xFFF));
            } else {
                e3(MIR_URSHS, R(ADR), R(IN), I(16));
                e3(MIR_ANDS, R(ADR), R(ADR), I(0xFFF));
            }
        }
        if (o.EWT) {
            e3(MIR_RSHS, R(t0), R(SHF), I(8));
            e3(MIR_ANDS, R(t0), R(t0), I(0xFFFF));
            e2(MIR_MOV, MB(MIR_T_U32, oEFR + o.EWA * 4, cpu), R(t0));
        }
    }
    e3(MIR_SUBS, R(MDEC), R(MDEC), I(1));
    {
        MIR_label_t Lnz = MIR_new_label(ctx);
        AP(MIR_new_insn(ctx, MIR_BNES, MIR_new_label_op(ctx, Lnz), R(MDEC), I(0)));
        e3(MIR_ADDS, R(MDEC), R(RMASK), I(1));
        AP(Lnz);
    }
    e2(MIR_MOV, MB(MIR_T_U32, oMDEC, cpu), R(MDEC));
    AP(MIR_new_ret_insn(ctx, 0));

    MIR_finish_func(ctx);
    MIR_finish_module(ctx);
    MIR_load_module(ctx, mod);
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    dsp.jit = reinterpret_cast<void (*)(core *)>(MIR_gen(ctx, fi));
#endif
}

void core::compile_dsp_if_pending() {
    if (dsp.jit_pending && !dsp.stopped) compile_dsp();
    else dsp.jit_pending = false;
}

} // namespace DREAMCAST::AICA
