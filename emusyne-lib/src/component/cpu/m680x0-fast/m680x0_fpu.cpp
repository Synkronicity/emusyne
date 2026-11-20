#include "m680x0.h"

#include <cmath>
#include <cstdio>
#include <cstring>

extern "C" {
#include "vendor/softfloat/jocasta_softfloat_platform.h"
#include "vendor/softfloat/milieu.h"
#include "vendor/softfloat/softfloat.h"
flag floatx80_is_nan(floatx80 a);
}

namespace M68x {
namespace {
inline ::floatx80 to_sf(fx80 v) { ::floatx80 r; r.high = v.high; r.low = v.low; return r; }
inline fx80 from_sf(::floatx80 v) { fx80 r; r.high = v.high; r.low = v.low; return r; }

inline f64 fx80_to_double(fx80 fx) {
    const ::float64 d = floatx80_to_float64(to_sf(fx));
    f64 out;
    std::memcpy(&out, &d, sizeof(out));
    return out;
}

inline fx80 double_to_fx80(f64 in) {
    ::float64 d;
    std::memcpy(&d, &in, sizeof(d));
    return from_sf(float64_to_floatx80(d));
}

fx80 load_pack_from_words(u32 dw1, u32 dw2, u32 dw3) {
    char str[128];
    char *ch = str;
    if (dw1 & 0x80000000) *ch++ = '-';
    *ch++ = static_cast<char>((dw1 & 0xf) + '0');
    *ch++ = '.';
    *ch++ = static_cast<char>(((dw2 >> 28) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw2 >> 24) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw2 >> 20) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw2 >> 16) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw2 >> 12) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw2 >> 8) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw2 >> 4) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw2 >> 0) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw3 >> 28) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw3 >> 24) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw3 >> 20) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw3 >> 16) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw3 >> 12) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw3 >> 8) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw3 >> 4) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw3 >> 0) & 0xf) + '0');
    *ch++ = 'E';
    if (dw1 & 0x40000000) *ch++ = '-';
    *ch++ = static_cast<char>(((dw1 >> 24) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw1 >> 20) & 0xf) + '0');
    *ch++ = static_cast<char>(((dw1 >> 16) & 0xf) + '0');
    *ch = '\0';

    f64 tmp = 0.0;
    std::sscanf(str, "%le", &tmp);
    return double_to_fx80(tmp);
}

// Masks for packed dwords, positive k-factor
const u32 pkmask2[18] = {
    0xffffffff, 0, 0xf0000000, 0xff000000, 0xfff00000, 0xffff0000,
    0xfffff000, 0xffffff00, 0xfffffff0, 0xffffffff,
    0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff, 0xffffffff,
    0xffffffff, 0xffffffff, 0xffffffff
};
const u32 pkmask3[18] = {
    0xffffffff, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0xf0000000, 0xff000000, 0xfff00000, 0xffff0000,
    0xfffff000, 0xffffff00, 0xfffffff0, 0xffffffff,
};

void store_pack_to_words(fx80 fpr, i32 k, u32 *dw) {
    u32 dw1 = 0, dw2 = 0, dw3 = 0;
    char str[128], *ch = &str[0];
    i32 i, j, exp;
    std::snprintf(str, sizeof(str), "%.16e", fx80_to_double(fpr));
    if (*ch == '-') { ch++; dw1 = 0x80000000; }
    if (*ch == '+') ch++;
    dw1 |= static_cast<u32>(*ch++ - '0');
    if (*ch == '.') ch++;
    if ((k <= 0) && (k >= -13)) {
        exp = 0;
        for (i = 0; i < 3; i++) {
            if (ch[18 + i] >= '0' && ch[18 + i] <= '9') exp = (exp << 4) | (ch[18 + i] - '0');
        }
        if (ch[17] == '-') exp = -exp;
        k = -k;
        k += (exp - 1);
        if (ch[k + 1] >= '5') ch[k]++;
        for (j = k + 1; j < 16; j++) ch[j] = '0';
        k = 0;
    }
    for (i = 0; i < 8; i++) {
        dw2 <<= 4;
        if (*ch >= '0' && *ch <= '9') dw2 |= static_cast<u32>(*ch++ - '0');
    }
    for (i = 0; i < 8; i++) {
        dw3 <<= 4;
        if (*ch >= '0' && *ch <= '9') dw3 |= static_cast<u32>(*ch++ - '0');
    }
    if (k >= 1) {
        if (k <= 17) { dw2 &= pkmask2[k]; dw3 &= pkmask3[k]; }
        else { dw2 &= pkmask2[17]; dw3 &= pkmask3[17]; }
    }
    if (*ch == 'e' || *ch == 'E') {
        ch++;
        if (*ch == '-') { ch++; dw1 |= 0x40000000; }
        if (*ch == '+') ch++;
        j = 0;
        for (i = 0; i < 3; i++) {
            if (*ch >= '0' && *ch <= '9') j = (j << 4) | (*ch++ - '0');
        }
        dw1 |= static_cast<u32>(j) << 16;
    }
    dw[0] = dw1; dw[1] = dw2; dw[2] = dw3;
}

inline i32 is_inf(fx80 reg) {
    if (((reg.high & 0x7fff) == 0x7fff) && ((reg.low << 1) == 0))
        return (reg.high & 0x8000) ? -1 : 1;
    return 0;
}

constexpr u32 FPCC_N = 0x08000000, FPCC_Z = 0x04000000, FPCC_I = 0x02000000, FPCC_NAN = 0x01000000;

// FMOVECR constant ROM
fx80 fmovecr_constant(u32 idx) {
    fx80 c{};
    switch (idx) {
        case 0x00: c.high = 0x4000; c.low = 0xc90fdaa22168c235ull; break; // Pi
        case 0x0b: c.high = 0x3ffd; c.low = 0x9a209a84fbcff798ull; break; // log10(2)
        case 0x0c: c.high = 0x4000; c.low = 0xadf85458a2bb4a9bull; break; // e
        case 0x0d: c.high = 0x3fff; c.low = 0xb8aa3b295c17f0bcull; break; // log2(e)
        case 0x0e: c.high = 0x3ffd; c.low = 0xde5bd8a937287195ull; break; // log10(e)
        case 0x0f: c = from_sf(int32_to_floatx80(0)); break; // 0.0
        case 0x30: c.high = 0x3ffe; c.low = 0xb17217f7d1cf79acull; break; // ln(2)
        case 0x31: c.high = 0x4000; c.low = 0x935d8dddaaa8ac17ull; break; // ln(10)
        case 0x32: c = from_sf(int32_to_floatx80(1)); break;
        case 0x33: c = from_sf(int32_to_floatx80(10)); break;
        case 0x34: c = from_sf(int32_to_floatx80(10 * 10)); break;
        case 0x35: c = from_sf(int32_to_floatx80(10000)); break;
        case 0x36: c = double_to_fx80(1e8); break;
        case 0x37: c = double_to_fx80(1e16); break;
        case 0x38: c = double_to_fx80(1e32); break;
        case 0x39: c = double_to_fx80(1e64); break;
        case 0x3a: c = double_to_fx80(1e128); break;
        case 0x3b: c = double_to_fx80(1e256); break;
        case 0x3c: { ::floatx80 s = to_sf(double_to_fx80(1e256)); s = floatx80_mul(s, s); c = from_sf(s); break; }
        case 0x3d: {
            ::floatx80 s = to_sf(double_to_fx80(1e256));
            s = floatx80_mul(s, s); s = floatx80_mul(s, s);
            c = from_sf(s);
            break;
        }
        case 0x3e: {
            ::floatx80 s = to_sf(double_to_fx80(1e256));
            s = floatx80_mul(s, s); s = floatx80_mul(s, s); s = floatx80_mul(s, s);
            c = from_sf(s);
            break;
        }
        case 0x3f: {
            ::floatx80 s = to_sf(double_to_fx80(1e256));
            s = floatx80_mul(s, s); s = floatx80_mul(s, s); s = floatx80_mul(s, s); s = floatx80_mul(s, s);
            c = from_sf(s);
            break;
        }
        default: c = from_sf(int32_to_floatx80(0)); break;
    }
    return c;
}
} // namespace

template<M68x_kinds cpukind>
bool core<cpukind>::fpgen_prepare_write(u32 write_index)
{
    const u32 subop = (moves_ext >> 13) & 7;
    if (subop == 3) {
        if (write_index != 0) return false;
        const u32 dst_format = (moves_ext >> 10) & 7;
        const u32 fp_src = (moves_ext >> 7) & 7;
        const fx80 value = FP[fp_src];
        switch (dst_format) {
            case 0: state.instruction.result = static_cast<u32>(floatx80_to_int32(to_sf(value))); return true;
            case 1: state.instruction.result = floatx80_to_float32(to_sf(value)); return true;
            case 4: state.instruction.result = static_cast<u16>(static_cast<i16>(floatx80_to_int32(to_sf(value)))); return true;
            case 6: state.instruction.result = static_cast<u8>(static_cast<i8>(floatx80_to_int32(to_sf(value)))); return true;
            default: return false;
        }
    }

    if (subop == 5) {
        const u32 reg_mask = (moves_ext >> 10) & 7;
        u32 seen = 0;
        if (reg_mask & 4) {
            if (seen++ == write_index) { state.instruction.result = FPCR; return true; }
        }
        if (reg_mask & 2) {
            if (seen++ == write_index) { state.instruction.result = FPSR; return true; }
        }
        if (reg_mask & 1) {
            if (seen++ == write_index) { state.instruction.result = FPIAR; return true; }
        }
    }
    return false;
}

template<M68x_kinds cpukind>
void core<cpukind>::fpgen_do_exec()
{
    const u32 subop = (moves_ext >> 13) & 7;
    const u32 rm = (moves_ext >> 14) & 1;
    const u32 src = (moves_ext >> 10) & 7;
    const u32 dst = (moves_ext >> 7) & 7;

    auto set_cc = [&](fx80 reg) {
        FPSR &= ~(FPCC_N | FPCC_Z | FPCC_I | FPCC_NAN);
        if (reg.high & 0x8000) FPSR |= FPCC_N;
        if (((reg.high & 0x7fff) == 0) && ((reg.low << 1) == 0)) FPSR |= FPCC_Z;
        if (((reg.high & 0x7fff) == 0x7fff) && ((reg.low << 1) == 0)) FPSR |= FPCC_I;
        if (floatx80_is_nan(to_sf(reg))) FPSR |= FPCC_NAN;
    };

    if (subop == 3) {
        const auto kind = ins->ea[0].kind;
        const u32 ea_reg = ins->ea[0].reg;
        const fx80 value = FP[dst];
        if (kind == M68x::AM_data_register_direct || kind == M68x::AM_address_register_direct) {
            u32 out = 0;
            bool write = true;
            switch (src) {
                case 0: out = static_cast<u32>(floatx80_to_int32(to_sf(value))); break;
                case 1: out = floatx80_to_float32(to_sf(value)); break;
                case 4: out = static_cast<u16>(static_cast<i16>(floatx80_to_int32(to_sf(value)))); break;
                case 6: out = static_cast<u8>(static_cast<i8>(floatx80_to_int32(to_sf(value)))); break;
                default: write = false; break;
            }
            if (write) {
                if (kind == M68x::AM_data_register_direct) regs.D[ea_reg] = out;
                else if (src == 0 || src == 1) regs.A[ea_reg] = out;
            }
        }
        return;
    }

    if (subop == 4 || subop == 5) {
        const auto kind = ins->ea[0].kind;
        const u32 ea_reg = ins->ea[0].reg;
        const u32 reg_mask = (moves_ext >> 10) & 7;
        auto read_direct_32 = [&]() -> u32 {
            if (kind == M68x::AM_data_register_direct) return regs.D[ea_reg];
            if (kind == M68x::AM_address_register_direct) return regs.A[ea_reg];
            return 0;
        };
        auto write_direct_32 = [&](u32 value) {
            if (kind == M68x::AM_data_register_direct) regs.D[ea_reg] = value;
            else if (kind == M68x::AM_address_register_direct) regs.A[ea_reg] = value;
        };
        if (kind == M68x::AM_data_register_direct || kind == M68x::AM_address_register_direct) {
            if (subop == 5) {
                if (reg_mask & 4) write_direct_32(FPCR);
                if (reg_mask & 2) write_direct_32(FPSR);
                if (reg_mask & 1) write_direct_32(FPIAR);
            } else {
                if (reg_mask & 4) FPCR = read_direct_32();
                if (reg_mask & 2) FPSR = read_direct_32();
                if (reg_mask & 1) FPIAR = read_direct_32();
            }
        } else if (subop == 4) {
            if (reg_mask & 4) FPCR = state.op[0].val;
            else if (reg_mask & 2) FPSR = state.op[0].val;
            else if (reg_mask & 1) FPIAR = state.op[0].val;
        }
        return;
    }

    if (subop != 0 && subop != 2) return;

    if (cpu_traits<cpukind>::table_timing && !(rm && src == 7)) {
        i64 c;
        // FSxxx/FDxxx rounding-flavor bits: 0x44, else 0x40.
        u32 op_cyc = moves_ext & 0x7f;
        if ((op_cyc & 0x44) == 0x44) op_cyc &= ~0x44u;
        else if (op_cyc & 0x40) op_cyc &= ~0x40u;
        switch (op_cyc) {
            case 0x00: c = 4; break;
            case 0x04: c = 109; break;
            case 0x18: case 0x1a: c = 3; break;
            case 0x0e: case 0x1d:
            case 0x30: case 0x31: case 0x32: case 0x33:
            case 0x34: case 0x35: case 0x36: case 0x37: c = 400; break;
            case 0x1e: c = 6; break;
            case 0x20: case 0x21: case 0x24: case 0x25: c = 43; break;
            case 0x22: case 0x28: c = 9; break;
            case 0x23: case 0x27: c = 11; break;
            case 0x38: case 0x3a: c = 7; break;
            default: c = 0; break;
        }
        pending_cycle_charge += c;
    }

    if (rm && src == 7) {
        // FMOVECR: the usual opmode bits aren't valid here; the low 7 bits of the SAME extension
        // word select the constant instead.
        FP[dst] = fmovecr_constant(moves_ext & 0x7f);
        set_cc(FP[dst]);
        if (cpu_traits<cpukind>::table_timing) pending_cycle_charge += 4;
        return;
    }

    fx80 source;
    if (rm) {
        const auto kind = ins->ea[0].kind;
        const bool wide_routed = (kind == M68x::AM_address_register_indirect)
                                   || (kind == M68x::AM_address_register_indirect_with_postincrement)
                                   || (kind == M68x::AM_address_register_indirect_with_predecrement)
                                   || (kind == M68x::AM_address_register_indirect_with_displacement)
                                   || (kind == M68x::AM_address_register_indirect_with_index)
                                   || (kind == M68x::AM_absolute_short_data)
                                   || (kind == M68x::AM_absolute_long_data)
                                   || (kind == M68x::AM_program_counter_with_displacement)
                                   || (kind == M68x::AM_program_counter_with_index);
        if ((src == 2 || src == 3 || src == 5) && wide_routed) {
            switch (src) {
                case 2: { // Extended
                    fx80 v;
                    v.high = static_cast<u16>(fp_mem_words[0] & 0xFFFF);
                    v.low = (static_cast<u64>(fp_mem_words[1]) << 32) | fp_mem_words[2];
                    source = v;
                    break;
                }
                case 3: // Packed decimal
                    source = load_pack_from_words(fp_mem_words[0], fp_mem_words[1], fp_mem_words[2]);
                    break;
                default: { // 5: Double
                    const ::float64 d = (static_cast<u64>(fp_mem_words[0]) << 32) | fp_mem_words[1];
                    source = from_sf(float64_to_floatx80(d));
                    break;
                }
            }
        } else {
            switch (src) {
                case 0: source = from_sf(int32_to_floatx80(static_cast<i32>(state.op[0].val))); break; // Long
                case 1: source = from_sf(float32_to_floatx80(static_cast<u32>(state.op[0].val))); break; // Single
                case 4: source = from_sf(int32_to_floatx80(static_cast<i32>(static_cast<i16>(state.op[0].val & 0xFFFF)))); break; // Word
                case 6: source = from_sf(int32_to_floatx80(static_cast<i32>(static_cast<i8>(state.op[0].val & 0xFF)))); break; // Byte
                default: source = from_sf(int32_to_floatx80(static_cast<i32>(state.op[0].val))); break;
            }
        }
    } else {
        source = FP[src];
    }

    u32 opmode = moves_ext & 0x7f;
    i32 round;
    if ((opmode & 0x44) == 0x44) { round = 2; opmode &= ~0x44u; }
    else if (opmode & 0x40) { round = 1; opmode &= ~0x40u; }
    else round = 0;

    const ::floatx80 src_sf = to_sf(source);
    switch (opmode) {
        case 0x00: // FMOVE
            FP[dst] = source;
            set_cc(FP[dst]);
            break;
        case 0x01: // FINT
            FP[dst] = from_sf(int32_to_floatx80(floatx80_to_int32(src_sf)));
            set_cc(FP[dst]);
            break;
        case 0x03: // FINTRZ
            FP[dst] = from_sf(int32_to_floatx80(floatx80_to_int32_round_to_zero(src_sf)));
            set_cc(FP[dst]);
            break;
        case 0x04: // FSQRT
            FP[dst] = from_sf(floatx80_sqrt(src_sf));
            set_cc(FP[dst]);
            break;
        case 0x18: // FABS
            FP[dst] = source;
            FP[dst].high &= 0x7fff;
            set_cc(FP[dst]);
            break;
        case 0x1a: // FNEG
            FP[dst] = source;
            FP[dst].high ^= 0x8000;
            set_cc(FP[dst]);
            break;
        case 0x0e: // FSIN
            FP[dst] = double_to_fx80(std::sin(fx80_to_double(source)));
            set_cc(FP[dst]);
            break;
        case 0x1d: // FCOS
            FP[dst] = double_to_fx80(std::cos(fx80_to_double(source)));
            set_cc(FP[dst]);
            break;
        case 0x30: case 0x31: case 0x32: case 0x33: // FSINCOS
        case 0x34: case 0x35: case 0x36: case 0x37: {
            const f64 ds = fx80_to_double(source);
            FP[dst] = double_to_fx80(std::sin(ds));
            FP[opmode & 7] = double_to_fx80(std::cos(ds));
            set_cc(FP[dst]);
            break;
        }
        case 0x1e: { // FGETEXP
            i16 temp = static_cast<i16>(source.high);
            temp -= 0x3fff;
            FP[dst] = double_to_fx80(static_cast<f64>(temp));
            set_cc(FP[dst]);
            break;
        }
        case 0x20: // FDIV
            FP[dst] = from_sf(floatx80_div(to_sf(FP[dst]), src_sf));
            set_cc(FP[dst]);
            break;
        case 0x21: // FMOD
            FP[dst] = from_sf(floatx80_rem(to_sf(FP[dst]), src_sf));
            set_cc(FP[dst]);
            break;
        case 0x24: // FSGLDIV
            FP[dst] = double_to_fx80(static_cast<f32>(fx80_to_double(from_sf(floatx80_div(to_sf(FP[dst]), src_sf)))));
            set_cc(FP[dst]);
            break;
        case 0x22: // FADD
            FP[dst] = from_sf(floatx80_add(to_sf(FP[dst]), src_sf));
            set_cc(FP[dst]);
            break;
        case 0x23: // FMUL
            FP[dst] = from_sf(floatx80_mul(to_sf(FP[dst]), src_sf));
            set_cc(FP[dst]);
            break;
        case 0x27: // FSGLMUL
            FP[dst] = double_to_fx80(static_cast<f32>(fx80_to_double(from_sf(floatx80_mul(to_sf(FP[dst]), src_sf)))));
            set_cc(FP[dst]);
            break;
        case 0x25: // FREM
            FP[dst] = from_sf(floatx80_rem(to_sf(FP[dst]), src_sf));
            set_cc(FP[dst]);
            break;
        case 0x28: // FSUB
            FP[dst] = from_sf(floatx80_sub(to_sf(FP[dst]), src_sf));
            set_cc(FP[dst]);
            break;
        case 0x38: { // FCMP
            const i32 d = is_inf(FP[dst]);
            const i32 s = is_inf(source);
            if (!floatx80_is_nan(to_sf(FP[dst])) && !floatx80_is_nan(src_sf) && (d || s)) {
                FPSR &= ~(FPCC_N | FPCC_Z | FPCC_I | FPCC_NAN);
                if (s < 0) { if (d < 0) FPSR |= FPCC_N | FPCC_Z; }
                else if (s > 0) { if (d > 0) FPSR |= FPCC_Z; else FPSR |= FPCC_N; }
                else if (d < 0) FPSR |= FPCC_N;
            } else {
                const fx80 res = from_sf(floatx80_sub(to_sf(FP[dst]), src_sf));
                set_cc(res);
            }
            break;
        }
        case 0x3a: // FTST: flags only
            set_cc(source);
            break;
        default:
            break;
    }

    if (round == 1) {
        FP[dst] = double_to_fx80(static_cast<f32>(fx80_to_double(FP[dst])));
    } else if (round == 2) {
        FP[dst] = double_to_fx80(fx80_to_double(FP[dst]));
    }
}

template<M68x_kinds cpukind>
void core<cpukind>::fpgen_control_read_done(u32 read_index)
{
    const u32 reg_mask = (moves_ext >> 10) & 7;
    u32 seen = 0;
    if (reg_mask & 4) {
        if (seen++ == read_index) {
            FPCR = state.op[0].val;
            return;
        }
    }
    if (reg_mask & 2) {
        if (seen++ == read_index) {
            FPSR = state.op[0].val;
            return;
        }
    }
    if (reg_mask & 1) {
        if (seen++ == read_index) {
            FPIAR = state.op[0].val;
            return;
        }
    }
}

template void core<M68K_M68000>::fpgen_do_exec();
template void core<M68K_M68010>::fpgen_do_exec();
template void core<M68K_M68020>::fpgen_do_exec();
template void core<M68K_M68040>::fpgen_do_exec();
template void core<M68K_M68000>::fpgen_control_read_done(u32 read_index);
template void core<M68K_M68010>::fpgen_control_read_done(u32 read_index);
template void core<M68K_M68020>::fpgen_control_read_done(u32 read_index);
template void core<M68K_M68040>::fpgen_control_read_done(u32 read_index);

// FMOVE FP->mem wide destination formats 2/3/5/7
template<M68x_kinds cpukind>
void core<cpukind>::fpgen_prepare_wide_write()
{
    const u32 fmt = (moves_ext >> 10) & 7;
    const u32 fp_src = (moves_ext >> 7) & 7;
    const fx80 value = FP[fp_src];
    if (fmt == 2) {
        // Extended: sign+exponent word, zero pad word, 64-bit mantissa.
        fp_mem_words[0] = static_cast<u32>(value.high) << 16;
        fp_mem_words[1] = static_cast<u32>(value.low >> 32);
        fp_mem_words[2] = static_cast<u32>(value.low);
    } else if (fmt == 5) {
        const ::float64 d = floatx80_to_float64(to_sf(value));
        fp_mem_words[0] = static_cast<u32>(d >> 32);
        fp_mem_words[1] = static_cast<u32>(d);
        fp_mem_words[2] = 0;
    } else {
        // Packed: fmt 3 = static k-factor (sign-extended 7-bit), fmt 7 = dynamic (Dn).
        i32 k = static_cast<i32>(moves_ext & 0x7f);
        if (fmt == 3) k = (k & 0x40) ? static_cast<i32>(k | ~0x7f) : (k & 0x7f);
        else k = static_cast<i32>(regs.D[(k >> 4) & 7]);
        store_pack_to_words(value, k, fp_mem_words);
    }
}

template void core<M68K_M68000>::fpgen_prepare_wide_write();
template void core<M68K_M68010>::fpgen_prepare_wide_write();
template void core<M68K_M68020>::fpgen_prepare_wide_write();
template void core<M68K_M68040>::fpgen_prepare_wide_write();
template bool core<M68K_M68000>::fpgen_prepare_write(u32 write_index);
template bool core<M68K_M68010>::fpgen_prepare_write(u32 write_index);
template bool core<M68K_M68020>::fpgen_prepare_write(u32 write_index);
template bool core<M68K_M68040>::fpgen_prepare_write(u32 write_index);
}
