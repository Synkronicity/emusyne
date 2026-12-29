#include "dc_aica.h"
#include "helpers/dc_diag.h"
#include "helpers/setbits.h"
#include "helpers/minmax.h"
#include "helpers/mir_code_allocator.h"
#include "helpers/mir_error.h"
#include "mir.h"
#include "mir-gen.h"

namespace DREAMCAST::AICA {

// AICA DSP.
// Emusyne implementation written from Neill Corlett's notes and the AICA manual.
// Flycast was used only as a behavioral reference, not copied.
// Runs all 128 microprogram steps once per 44.1 kHz output sample: reads MEMS/MIXS/EXTS, multiplies
// by COEF, uses a delay-line ring buffer in wave RAM, writes EFREG[16].


// AICA 16-bit float <-> 24-bit signed int for the ring buffer.
static i32 dsp_fp_to_int(u16 value) {
    i32 sign = (value >> 15) & 1, exp = (value >> 11) & 0xF, mant = value & 0x7FF;
    i32 result = (mant << 11) | (sign << 22);
    if (exp > 11) exp = 11;
    else result ^= 1 << 22;
    result |= sign << 23;
    return sign_extend<24>(result) >> exp;
}

static u16 dsp_int_to_fp(i32 value) {
    i32 sign = (value >> 23) & 1, exp = 0;
    i32 sign_changes = (value ^ (value << 1)) & 0xFFFFFF;
    while (exp < 12 && !(sign_changes & 0x800000)) {
        sign_changes <<= 1;
        exp++;
    }
    value <<= (exp < 12 ? exp : 11);
    value = (value >> 11) & 0x7FF;
    return static_cast<u16>(value | (sign << 15) | (exp << 11));
}

void core::dsp_decode() {
    dsp.dirty = false;
    dsp.stopped = true;
    for (u32 s = 0; s < 128; s++) {
        u64 ins = dsp.MPRO[s];
        if (ins) dsp.stopped = false;
        u32 w0 = (ins >> 48) & 0xFFFF, w1 = (ins >> 32) & 0xFFFF, w2 = (ins >> 16) & 0xFFFF, w3 = ins & 0xFFFF;
        auto &inst = dsp.op[s];
        inst.TRA = (w0 >> 9) & 0x7F;
        inst.TWT = (w0 >> 8) & 1;
        inst.TWA = (w0 >> 1) & 0x7F;
        inst.XSEL = (w1 >> 15) & 1;
        inst.YSEL = (w1 >> 13) & 3;
        inst.IRA = (w1 >> 7) & 0x3F;
        inst.IWT = (w1 >> 6) & 1;
        inst.IWA = (w1 >> 1) & 0x1F;
        inst.TABLE = (w2 >> 15) & 1;
        inst.MWT = (w2 >> 14) & 1;
        inst.MRD = (w2 >> 13) & 1;
        inst.EWT = (w2 >> 12) & 1;
        inst.EWA = (w2 >> 8) & 0xF;
        inst.ADRL = (w2 >> 7) & 1;
        inst.FRCL = (w2 >> 6) & 1;
        inst.SHFT = (w2 >> 4) & 3;
        inst.YRL = (w2 >> 3) & 1;
        inst.NEGB = (w2 >> 2) & 1;
        inst.ZERO = (w2 >> 1) & 1;
        inst.BSEL = w2 & 1;
        inst.NOFL = (w3 >> 15) & 1;
        inst.MASA = (w3 >> 9) & 0x3F;
        inst.ADREB = (w3 >> 8) & 1;
        inst.NXADR = (w3 >> 7) & 1;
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
        const auto &inst = dsp.op[step];

        // INPUTS read, promoted to 24-bit: MEMS(24) / MIXS(20)<<4 / EXTS(16)<<8
        if (inst.IRA < 0x20) INPUTS = sign_extend<24>(dsp.MEMS[inst.IRA]);
        else if (inst.IRA < 0x30) INPUTS = sign_extend<24>(static_cast<i32>(dsp.MIXS[inst.IRA - 0x20]) << 4);
        else if (inst.IRA < 0x32) INPUTS = static_cast<i32>(static_cast<i16>(dsp.EXTS[inst.IRA - 0x30])) << 8;
        else INPUTS = 0;

        if (inst.IWT) dsp.MEMS[inst.IWA] = MEMVAL[step & 3] & 0xFFFFFF; // result of a MRD 2-3 steps back

        if (inst.ZERO) B = 0;
        else {
            B = inst.BSEL ? ACC : sign_extend<24>(dsp.TEMP[(inst.TRA + dsp.MDEC_CT) & 0x7F]);
            if (inst.NEGB) B = -B;
        }
        X = inst.XSEL ? INPUTS : sign_extend<24>(dsp.TEMP[(inst.TRA + dsp.MDEC_CT) & 0x7F]);
        switch (inst.YSEL) {
            case 0: Y = FRC_REG; break;
            case 1: Y = static_cast<i32>(static_cast<i16>(dsp.COEF[step])) >> 3; break; // 16-bit reg -> 13-bit signed
            case 2: Y = Y_REG >> 11; break; // bits 23:11
            case 3: Y = (Y_REG >> 4) & 0x0FFF; break; // bits 15:4
        }
        if (inst.YRL) Y_REG = INPUTS;

        // shift the PREVIOUS step's accumulator
        SHIFTED = (inst.SHFT == 1 || inst.SHFT == 2) ? (ACC << 1) : ACC;
        if (inst.SHFT < 2) SHIFTED = CLAMP(SHIFTED, -0x800000, 0x7FFFFF); // SHFT 0/1: saturate
        else SHIFTED = sign_extend<24>(SHIFTED); // SHFT 2/3: truncate to 24-bit

        ACC = static_cast<i32>((static_cast<i64>(X) * static_cast<i64>(Y)) >> 12) + B;

        if (inst.TWT) dsp.TEMP[(inst.TWA + dsp.MDEC_CT) & 0x7F] = SHIFTED & 0xFFFFFF;

        if (inst.FRCL) FRC_REG = (inst.SHFT == 3) ? (SHIFTED & 0xFFF) : ((SHIFTED >> 11) & 0x1FFF);

        if (inst.MRD || inst.MWT) {
            u32 addr = dsp.MADRS[inst.MASA];
            if (!inst.TABLE) addr += dsp.MDEC_CT;
            if (inst.ADREB) addr += ADRS_REG & 0xFFF;
            if (inst.NXADR) addr += 1;
            addr &= inst.TABLE ? 0xFFFFu : ringmask;
            // word->byte via <<1, wrap to the 2 MB wave RAM.
            addr = ((addr << 1) + regs.RBP) & 0x1FFFFF;
            if (inst.MRD) {
                u16 raw = *reinterpret_cast<u16 *>(ram + addr);
                MEMVAL[(step + 2) & 3] = inst.NOFL ? (static_cast<i32>(static_cast<i16>(raw)) << 8) : dsp_fp_to_int(raw);
            }
            if (inst.MWT) *reinterpret_cast<u16 *>(ram + addr) = inst.NOFL ? static_cast<u16>(SHIFTED >> 8) : dsp_int_to_fp(SHIFTED);
        }

        if (inst.ADRL) ADRS_REG = (inst.SHFT == 3) ? ((SHIFTED >> 12) & 0xFFF) : (static_cast<u32>(INPUTS >> 16) & 0xFFF);

        if (inst.EWT) dsp.EFREG[inst.EWA] = (SHIFTED >> 8) & 0xFFFF;
    }
    if (--dsp.MDEC_CT == 0) dsp.MDEC_CT = ringmask + 1;
}

u64 core::dsp_mpro_hash() const {
    u64 hash = 1469598103934665603ull;
    for (u32 i = 0; i < 128; i++) {
        hash ^= dsp.MPRO[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

void core::compile_dsp() {
    dsp.jit_pending = false;
#if DC_DSP_NOJIT
    dsp.jit = nullptr;
#else
    MIR_context_t ctx = static_cast<MIR_context_t>(dsp.mir_ctx);
    if (!ctx) {
        ctx = MIR_init2(nullptr, jsm::mir_code::sh4_allocator());
        MIR_set_error_func(ctx, jsm::mir_code::end_on_error);
        MIR_gen_init(ctx);
        dsp.mir_ctx = ctx;
    }

    MIR_module_t mod = MIR_new_module(ctx, "dspm");
    MIR_type_t i32t = MIR_T_I32;
    MIR_item_t proto_fp2i = MIR_new_proto(ctx, "fp2i", 1, &i32t, 1, MIR_T_I32, "v");
    MIR_item_t proto_i2fp = MIR_new_proto(ctx, "i2fp", 1, &i32t, 1, MIR_T_I32, "v");
    MIR_item_t func_item = MIR_new_func(ctx, "dspjit", 0, nullptr, 1, MIR_T_P, "cpu");
    MIR_func_t func = func_item->u.func;
    MIR_reg_t cpu = MIR_reg(ctx, "cpu", func);
    auto new_reg = [&](const char *name) { return MIR_new_func_reg(ctx, func, MIR_T_I64, name); };
    MIR_reg_t ACC = new_reg("ACC"), SHF = new_reg("SHF"), X = new_reg("X"), Y = new_reg("Y"), B = new_reg("B"), IN = new_reg("IN");
    MIR_reg_t MV[4] = {new_reg("MV0"), new_reg("MV1"), new_reg("MV2"), new_reg("MV3")}, FRC = new_reg("FRC"), YRG = new_reg("YRG"), ADR = new_reg("ADR");
    MIR_reg_t MDEC = new_reg("MDEC"), RMASK = new_reg("RMASK"), RBPr = new_reg("RBPr"), RAMr = new_reg("RAMr");
    MIR_reg_t tmp0 = new_reg("t0"), tmp1 = new_reg("t1"), tmp2 = new_reg("t2"), mem_addr = new_reg("ad"), call_target = new_reg("fnr"), temp_value = new_reg("tem");
    auto append = [&](MIR_insn_t insn) { MIR_append_insn(ctx, func_item, insn); };
    auto reg_op = [&](MIR_reg_t reg) { return MIR_new_reg_op(ctx, reg); };
    auto int_op = [&](int64_t value) { return MIR_new_int_op(ctx, value); };
    auto mem_disp = [&](MIR_type_t type, int64_t disp, MIR_reg_t base) { return MIR_new_mem_op(ctx, type, disp, base, 0, 1); };
    auto mem_index = [&](MIR_type_t type, MIR_reg_t base, MIR_reg_t index) { return MIR_new_mem_op(ctx, type, 0, base, index, 1); };
    auto emit2 = [&](MIR_insn_code_t code, MIR_op_t op1, MIR_op_t op2) { append(MIR_new_insn(ctx, code, op1, op2)); };
    auto emit3 = [&](MIR_insn_code_t code, MIR_op_t op1, MIR_op_t op2, MIR_op_t op3) { append(MIR_new_insn(ctx, code, op1, op2, op3)); };
    auto field_off = [&](const void *field) { return static_cast<int64_t>(static_cast<const char *>(field) - reinterpret_cast<const char *>(this)); };
    const int64_t oMEMS = field_off(&dsp.MEMS[0]), oTEMP = field_off(&dsp.TEMP[0]), oEFR = field_off(&dsp.EFREG[0]), oMIXS = field_off(&dsp.MIXS[0]),
        oEXTS = field_off(&dsp.EXTS[0]), oCOEF = field_off(&dsp.COEF[0]), oMADRS = field_off(&dsp.MADRS[0]), oMDEC = field_off(&dsp.MDEC_CT),
        oRBP = field_off(&regs.RBP), oRBL = field_off(&regs.RBL), oRAM = field_off(&RAM);
    auto sign_extend24 = [&](MIR_reg_t reg) {
        emit3(MIR_LSHS, reg_op(reg), reg_op(reg), int_op(8));
        emit3(MIR_RSHS, reg_op(reg), reg_op(reg), int_op(8));
    };

    emit2(MIR_MOV, reg_op(RAMr), mem_disp(MIR_T_P, oRAM, cpu));
    emit2(MIR_MOV, reg_op(MDEC), mem_disp(MIR_T_U32, oMDEC, cpu));
    emit2(MIR_MOV, reg_op(tmp0), mem_disp(MIR_T_U32, oRBL, cpu));
    emit3(MIR_ANDS, reg_op(tmp0), reg_op(tmp0), int_op(3));
    emit2(MIR_MOV, reg_op(RMASK), int_op(0x2000));
    emit3(MIR_LSHS, reg_op(RMASK), reg_op(RMASK), reg_op(tmp0));
    emit3(MIR_SUBS, reg_op(RMASK), reg_op(RMASK), int_op(1));
    emit2(MIR_MOV, reg_op(RBPr), mem_disp(MIR_T_U32, oRBP, cpu));
    for (MIR_reg_t r : {ACC, SHF, X, Y, B, IN, MV[0], MV[1], MV[2], MV[3], FRC, YRG, ADR}) emit2(MIR_MOV, reg_op(r), int_op(0));

    for (u32 k = 0; k < 128; k++) {
        const auto &inst = dsp.op[k];
        bool need_temp = (!inst.ZERO && !inst.BSEL) || !inst.XSEL;
        if (need_temp) {
            emit3(MIR_ADDS, reg_op(mem_addr), reg_op(MDEC), int_op(inst.TRA));
            emit3(MIR_ANDS, reg_op(mem_addr), reg_op(mem_addr), int_op(0x7F));
            emit3(MIR_LSHS, reg_op(mem_addr), reg_op(mem_addr), int_op(2));
            emit3(MIR_ADD, reg_op(mem_addr), reg_op(mem_addr), int_op(oTEMP));
            emit2(MIR_MOV, reg_op(temp_value), mem_index(MIR_T_U32, cpu, mem_addr));
            sign_extend24(temp_value);
        }

        if (inst.IRA < 0x20) {
            emit2(MIR_MOV, reg_op(IN), mem_disp(MIR_T_U32, oMEMS + inst.IRA * 4, cpu));
            sign_extend24(IN);
        } else if (inst.IRA < 0x30) {
            emit2(MIR_MOV, reg_op(IN), mem_disp(MIR_T_U32, oMIXS + (inst.IRA - 0x20) * 4, cpu));
            emit3(MIR_LSHS, reg_op(IN), reg_op(IN), int_op(4));
            sign_extend24(IN);
        } else if (inst.IRA < 0x32) {
            emit2(MIR_MOV, reg_op(IN), mem_disp(MIR_T_I16, oEXTS + (inst.IRA - 0x30) * 4, cpu));
            emit3(MIR_LSHS, reg_op(IN), reg_op(IN), int_op(8));
        } else emit2(MIR_MOV, reg_op(IN), int_op(0));
        if (inst.IWT) {
            emit3(MIR_ANDS, reg_op(tmp0), reg_op(MV[k & 3]), int_op(0xFFFFFF));
            emit2(MIR_MOV, mem_disp(MIR_T_U32, oMEMS + inst.IWA * 4, cpu), reg_op(tmp0));
        }
        if (inst.ZERO) emit2(MIR_MOV, reg_op(B), int_op(0));
        else {
            if (inst.BSEL) emit2(MIR_MOV, reg_op(B), reg_op(ACC));
            else emit2(MIR_MOV, reg_op(B), reg_op(temp_value));
            if (inst.NEGB) emit2(MIR_NEGS, reg_op(B), reg_op(B));
        }
        if (inst.XSEL) emit2(MIR_MOV, reg_op(X), reg_op(IN));
        else emit2(MIR_MOV, reg_op(X), reg_op(temp_value));
        switch (inst.YSEL) {
            case 0: emit2(MIR_MOV, reg_op(Y), reg_op(FRC)); break;
            case 1: emit2(MIR_MOV, reg_op(Y), mem_disp(MIR_T_I16, oCOEF + k * 2, cpu)); emit3(MIR_RSHS, reg_op(Y), reg_op(Y), int_op(3)); break;
            case 2: emit3(MIR_RSHS, reg_op(Y), reg_op(YRG), int_op(11)); break;
            case 3: emit3(MIR_RSHS, reg_op(Y), reg_op(YRG), int_op(4)); emit3(MIR_ANDS, reg_op(Y), reg_op(Y), int_op(0xFFF)); break;
        }
        if (inst.YRL) emit2(MIR_MOV, reg_op(YRG), reg_op(IN));
        // SHIFTED from the OLD ACC, before ACC updates
        if (inst.SHFT == 1 || inst.SHFT == 2) emit3(MIR_LSHS, reg_op(SHF), reg_op(ACC), int_op(1));
        else emit2(MIR_MOV, reg_op(SHF), reg_op(ACC));
        if (inst.SHFT < 2) {
            MIR_label_t skip_high_clamp = MIR_new_label(ctx), skip_low_clamp = MIR_new_label(ctx);
            append(MIR_new_insn(ctx, MIR_BLES, MIR_new_label_op(ctx, skip_high_clamp), reg_op(SHF), int_op(0x7FFFFF)));
            emit2(MIR_MOV, reg_op(SHF), int_op(0x7FFFFF));
            append(skip_high_clamp);
            append(MIR_new_insn(ctx, MIR_BGES, MIR_new_label_op(ctx, skip_low_clamp), reg_op(SHF), int_op(-0x800000)));
            emit2(MIR_MOV, reg_op(SHF), int_op(-0x800000));
            append(skip_low_clamp);
        } else sign_extend24(SHF);
        emit2(MIR_EXT32, reg_op(tmp0), reg_op(X));
        emit2(MIR_EXT32, reg_op(tmp1), reg_op(Y));
        emit3(MIR_MUL, reg_op(tmp0), reg_op(tmp0), reg_op(tmp1));
        emit3(MIR_RSH, reg_op(tmp0), reg_op(tmp0), int_op(12));
        emit3(MIR_ADDS, reg_op(ACC), reg_op(tmp0), reg_op(B));
        if (inst.TWT) {
            emit3(MIR_ADDS, reg_op(mem_addr), reg_op(MDEC), int_op(inst.TWA));
            emit3(MIR_ANDS, reg_op(mem_addr), reg_op(mem_addr), int_op(0x7F));
            emit3(MIR_LSHS, reg_op(mem_addr), reg_op(mem_addr), int_op(2));
            emit3(MIR_ADD, reg_op(mem_addr), reg_op(mem_addr), int_op(oTEMP));
            emit3(MIR_ANDS, reg_op(tmp0), reg_op(SHF), int_op(0xFFFFFF));
            emit2(MIR_MOV, mem_index(MIR_T_U32, cpu, mem_addr), reg_op(tmp0));
        }
        if (inst.FRCL) {
            if (inst.SHFT == 3) {
                emit3(MIR_ANDS, reg_op(FRC), reg_op(SHF), int_op(0xFFF));
            } else {
                emit3(MIR_RSHS, reg_op(FRC), reg_op(SHF), int_op(11));
                emit3(MIR_ANDS, reg_op(FRC), reg_op(FRC), int_op(0x1FFF));
            }
        }
        if (inst.MRD || inst.MWT) {
            emit2(MIR_MOV, reg_op(mem_addr), mem_disp(MIR_T_U32, oMADRS + inst.MASA * 4, cpu));
            if (!inst.TABLE) emit3(MIR_ADDS, reg_op(mem_addr), reg_op(mem_addr), reg_op(MDEC));
            if (inst.ADREB) {
                emit3(MIR_ANDS, reg_op(tmp0), reg_op(ADR), int_op(0xFFF));
                emit3(MIR_ADDS, reg_op(mem_addr), reg_op(mem_addr), reg_op(tmp0));
            }
            if (inst.NXADR) emit3(MIR_ADDS, reg_op(mem_addr), reg_op(mem_addr), int_op(1));
            emit3(MIR_ANDS, reg_op(mem_addr), reg_op(mem_addr), int_op(inst.TABLE ? 0xFFFF : 0)); // TABLE: &0xFFFF else &ringmask
            if (!inst.TABLE) emit3(MIR_ANDS, reg_op(mem_addr), reg_op(mem_addr), reg_op(RMASK));
            emit3(MIR_LSHS, reg_op(mem_addr), reg_op(mem_addr), int_op(1));
            emit3(MIR_ADDS, reg_op(mem_addr), reg_op(mem_addr), reg_op(RBPr));
            emit3(MIR_ANDS, reg_op(mem_addr), reg_op(mem_addr), int_op(0x1FFFFF));
            if (inst.MRD) {
                emit2(MIR_MOV, reg_op(tmp1), mem_index(MIR_T_U16, RAMr, mem_addr));
                if (inst.NOFL) {
                    emit3(MIR_LSHS, reg_op(tmp1), reg_op(tmp1), int_op(16));
                    emit3(MIR_RSHS, reg_op(tmp1), reg_op(tmp1), int_op(16));
                    emit3(MIR_LSHS, reg_op(tmp1), reg_op(tmp1), int_op(8));
                    emit2(MIR_MOV, reg_op(MV[(k + 2) & 3]), reg_op(tmp1));
                } else {
                    emit2(MIR_MOV, reg_op(call_target), int_op(static_cast<int64_t>(reinterpret_cast<intptr_t>(&dsp_fp_to_int))));
                    append(MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, proto_fp2i), reg_op(call_target), reg_op(tmp0), reg_op(tmp1)));
                    emit2(MIR_MOV, reg_op(MV[(k + 2) & 3]), reg_op(tmp0));
                }
            }
            if (inst.MWT) {
                if (inst.NOFL) { emit3(MIR_RSHS, reg_op(tmp0), reg_op(SHF), int_op(8)); }
                else {
                    emit2(MIR_MOV, reg_op(call_target), int_op(static_cast<int64_t>(reinterpret_cast<intptr_t>(&dsp_int_to_fp))));
                    append(MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, proto_i2fp), reg_op(call_target), reg_op(tmp0), reg_op(SHF)));
                }
                emit2(MIR_MOV, mem_index(MIR_T_U16, RAMr, mem_addr), reg_op(tmp0)); }
        }
        if (inst.ADRL) {
            if (inst.SHFT == 3) {
                emit3(MIR_RSHS, reg_op(ADR), reg_op(SHF), int_op(12));
                emit3(MIR_ANDS, reg_op(ADR), reg_op(ADR), int_op(0xFFF));
            } else {
                emit3(MIR_URSHS, reg_op(ADR), reg_op(IN), int_op(16));
                emit3(MIR_ANDS, reg_op(ADR), reg_op(ADR), int_op(0xFFF));
            }
        }
        if (inst.EWT) {
            emit3(MIR_RSHS, reg_op(tmp0), reg_op(SHF), int_op(8));
            emit3(MIR_ANDS, reg_op(tmp0), reg_op(tmp0), int_op(0xFFFF));
            emit2(MIR_MOV, mem_disp(MIR_T_U32, oEFR + inst.EWA * 4, cpu), reg_op(tmp0));
        }
    }
    emit3(MIR_SUBS, reg_op(MDEC), reg_op(MDEC), int_op(1));
    {
        MIR_label_t skip_wrap = MIR_new_label(ctx);
        append(MIR_new_insn(ctx, MIR_BNES, MIR_new_label_op(ctx, skip_wrap), reg_op(MDEC), int_op(0)));
        emit3(MIR_ADDS, reg_op(MDEC), reg_op(RMASK), int_op(1));
        append(skip_wrap);
    }
    emit2(MIR_MOV, mem_disp(MIR_T_U32, oMDEC, cpu), reg_op(MDEC));
    append(MIR_new_ret_insn(ctx, 0));

    MIR_finish_func(ctx);
    MIR_finish_module(ctx);
    MIR_load_module(ctx, mod);
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    dsp.jit = reinterpret_cast<void (*)(core *)>(MIR_gen(ctx, func_item));
#endif
}

void core::compile_dsp_if_pending() {
    if (dsp.jit_pending && !dsp.stopped) compile_dsp();
    else dsp.jit_pending = false;
}

} // namespace DREAMCAST::AICA
