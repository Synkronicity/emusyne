#include <cstring>
#include <cassert>
#include <cstdio>

#include "sh7604.h"
#include "sh2_opcodes.h"

namespace SH7604 {

ins_t decoded[2][65536];
ins_func step_exec[65536];
u8 ra_class[65536];
u8 cycle_states[65536];
u16 hazard_flags[65536];
char disassembled[65536][30];
char mnemonic[65536][30];

#include "sh2_opcodes_impl.h"

static void process_instruct(sh2_str_ret *r, const char *stri)
{
    *r = {};

    enum ddd { nothing, in_d, in_n, in_m, in_i } doing = nothing, new_doing = nothing;

    u32 val = 0x10000;

    for (u32 i = 0; i < 16; i++) {
        val >>= 1;
        u8 chr = static_cast<u8>(stri[i]);
        u32 *max = nullptr;
        u32 *msk = nullptr;
        if ((chr == '0') || (chr == '1')) {
            if (chr == '1') r->mask |= val;
            switch (doing) {
                case nothing: break;
                case in_d: r->d_shift = 16 - i; break;
                case in_m: r->m_shift = 16 - i; break;
                case in_n: r->n_shift = 16 - i; break;
                case in_i: r->i_shift = 16 - i; break;
            }
            doing = nothing;
            continue;
        }
        if (chr == 'n') { max = &r->n_max; msk = &r->n_mask; new_doing = in_n; }
        else if (chr == 'm') { max = &r->m_max; msk = &r->m_mask; new_doing = in_m; }
        else if (chr == 'i') { max = &r->i_max; msk = &r->i_mask; new_doing = in_i; }
        else { max = &r->d_max; msk = &r->d_mask; new_doing = in_d; }
        *msk = ((*msk) << 1) | 1;
        *max = (*msk) + 1;
        if (new_doing != doing) {
            switch (doing) {
                case nothing: break;
                case in_d: r->d_shift = 16 - i; break;
                case in_m: r->m_shift = 16 - i; break;
                case in_n: r->n_shift = 16 - i; break;
                case in_i: r->i_shift = 16 - i; break;
            }
        }
        doing = new_doing;
    }
}

static void emplace_mnemonic(u32 opcode, const char *mnon, u32 n, u32 m, u32 d, u32 imm)
{
    strcpy(mnemonic[opcode], mnon);

    char *copy_to = disassembled[opcode];
    *copy_to = 0;

    u32 l = 0;
    for (const char *mn = mnon; *mn != 0; mn++) {
        if ((*mn == 'R') && ((*(mn + 1) == 'n') || (*(mn + 1) == 'm'))) {
            u32 rl = static_cast<u32>(snprintf(copy_to, 30, "R%d", *(mn + 1) == 'n' ? n : m));
            copy_to += rl;
            l += rl;
            mn++;
            continue;
        }
        if ((*mn == 'd') && (*(mn + 1) == 'i') && (*(mn + 2) == 's')) {
            u32 rl = static_cast<u32>(snprintf(copy_to, 30 - l, "%02x", d));
            copy_to += rl;
            l += rl;
            mn += 3;
            continue;
        }
        if ((*mn == 'i') && (*(mn + 1) == 'm') && (*(mn + 2) == 'm')) {
            u32 rl = static_cast<u32>(snprintf(copy_to, 30 - l, "%d", imm));
            copy_to += rl;
            l += rl;
            mn += 2;
            continue;
        }
        *copy_to = *mn;
        copy_to++;
    }
    *copy_to = 0;
}

static void iterate_opcodes(sh2_str_ret *r, ins_func ins0, ins_func ins1, ins_func stp, const char *mnem, u8 cyc, u16 hz)
{
    u32 n_max = r->n_max ? r->n_max : 1;
    u32 m_max = r->m_max ? r->m_max : 1;
    u32 d_max = r->d_max ? r->d_max : 1;
    u32 i_max = r->i_max ? r->i_max : 1;
    for (u32 n = 0; n < n_max; n++) {
        for (u32 m = 0; m < m_max; m++) {
            for (u32 d = 0; d < d_max; d++) {
                for (u32 i = 0; i < i_max; i++) {
                    u32 opcode = 0;
                    if (r->n_max > 0) opcode |= (n << r->n_shift);
                    if (r->m_max > 0) opcode |= (m << r->m_shift);
                    if (r->d_max > 0) opcode |= (d << r->d_shift);
                    if (r->i_max > 0) opcode |= (i << r->i_shift);
                    opcode |= r->mask;

                    cycle_states[opcode] = cyc;
                    hazard_flags[opcode] = hz;
                    step_exec[opcode] = stp;

                    ins_t *is = &decoded[0][opcode];
                    assert(!is->exec);
                    is->Rn = static_cast<u8>(n);
                    is->Rm = static_cast<u8>(m);
                    is->imm = static_cast<u16>(i);
                    is->disp = static_cast<i16>(d);
                    is->exec = ins0;
                    emplace_mnemonic(opcode, mnem, n, m, d, i);

                    is = &decoded[1][opcode];
                    is->Rn = static_cast<u8>(n);
                    is->Rm = static_cast<u8>(m);
                    is->imm = static_cast<u16>(i);
                    is->disp = static_cast<i16>(d);
                    is->exec = ins1;
                }
            }
        }
    }
}

static void decode_and_iterate(const char *inpt, ins_func ins0, ins_func ins1, ins_func stp, const char *mnem, u8 cyc, u16 hz)
{
    sh2_str_ret a;
    process_instruct(&a, inpt);
    iterate_opcodes(&a, ins0, ins1, stp, mnem, cyc, hz);
}

// cyc = minimum base execution states, SH7604 manual tables 2.12-2.19
#define OE(opcstr, func, mn, cyc, ...) decode_and_iterate(opcstr, func<false>, func<true>, \
    &core::step<func<false>, cyc, u16{__VA_ARGS__}>, mn, cyc, u16{__VA_ARGS__})

void core::do_sh2_decode() {
    static bool decode_done = false;
    if (decode_done)
        return;
    decode_done = true;

    for (u32 i = 0; i < 65536; i++) {
        decoded[0][i] = (ins_t){
            .exec = nullptr,
            .opcode = static_cast<u16>(i),
            .Rm = 0xFF,
            .Rn = 0xFF,
            .disp = 0,
            .imm = 0,
        };
        decoded[1][i] = decoded[0][i];
        cycle_states[i] = 1;
        hazard_flags[i] = 0;
        step_exec[i] = nullptr;
        disassembled[i][0] = 0;
        mnemonic[i][0] = 0;
    }

    OE("0110nnnnmmmm0011", &core::ins_MOV, "mov Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("1110nnnniiiiiiii", &core::ins_MOVI, "mov #imm,Rn", 1, HZ_EX_RN);
    OE("11000111dddddddd", &core::ins_MOVA, "mova @(disp,PC),R0", 1, HZ_EX_R0);
    OE("1001nnnndddddddd", &core::ins_MOVWI, "mov.w @(disp,PC),Rn", 1, HZ_LOAD_RN);
    OE("1101nnnndddddddd", &core::ins_MOVLI, "mov.l @(disp,PC),Rn", 1, HZ_LOAD_RN);
    OE("0110nnnnmmmm0000", &core::ins_MOVBL, "mov.b @Rm,Rn", 1, HZ_LOAD_RN | HZ_EX_RM);
    OE("0110nnnnmmmm0001", &core::ins_MOVWL, "mov.w @Rm,Rn", 1, HZ_LOAD_RN | HZ_EX_RM);
    OE("0110nnnnmmmm0010", &core::ins_MOVLL, "mov.l @Rm,Rn", 1, HZ_LOAD_RN | HZ_EX_RM);
    OE("0010nnnnmmmm0000", &core::ins_MOVBS, "mov.b Rm,@Rn", 1, HZ_STORE);
    OE("0010nnnnmmmm0001", &core::ins_MOVWS, "mov.w Rm,@Rn", 1, HZ_STORE);
    OE("0010nnnnmmmm0010", &core::ins_MOVLS, "mov.l Rm,@Rn", 1, HZ_STORE);
    OE("0110nnnnmmmm0100", &core::ins_MOVBP, "mov.b @Rm+,Rn", 1, HZ_LOAD_RN | HZ_EX_RM);
    OE("0110nnnnmmmm0101", &core::ins_MOVWP, "mov.w @Rm+,Rn", 1, HZ_LOAD_RN | HZ_EX_RM);
    OE("0110nnnnmmmm0110", &core::ins_MOVLP, "mov.l @Rm+,Rn", 1, HZ_LOAD_RN | HZ_EX_RM);
    OE("0010nnnnmmmm0100", &core::ins_MOVBM, "mov.b Rm,@-Rn", 1, HZ_STORE);
    OE("0010nnnnmmmm0101", &core::ins_MOVWM, "mov.w Rm,@-Rn", 1, HZ_STORE);
    OE("0010nnnnmmmm0110", &core::ins_MOVLM, "mov.l Rm,@-Rn", 1, HZ_STORE);
    OE("10000100mmmmdddd", &core::ins_MOVBL4, "mov.b @(disp,Rm),R0", 1, HZ_LOAD_R0 | HZ_EX_RM);
    OE("10000101mmmmdddd", &core::ins_MOVWL4, "mov.w @(disp,Rm),R0", 1, HZ_LOAD_R0 | HZ_EX_RM);
    OE("0101nnnnmmmmdddd", &core::ins_MOVLL4, "mov.l @(disp,Rm),Rn", 1, HZ_LOAD_RN | HZ_EX_RM);
    OE("10000000nnnndddd", &core::ins_MOVBS4, "mov.b R0,@(disp,Rn)", 1, HZ_STORE);
    OE("10000001nnnndddd", &core::ins_MOVWS4, "mov.w R0,@(disp,Rn)", 1, HZ_STORE);
    OE("0001nnnnmmmmdddd", &core::ins_MOVLS4, "mov.l Rm,@(disp,Rn)", 1, HZ_STORE);
    OE("0000nnnnmmmm1100", &core::ins_MOVBL0, "mov.b @(R0,Rm),Rn", 1, HZ_LOAD_RN | HZ_EX_RM | HZ_EX_R0);
    OE("0000nnnnmmmm1101", &core::ins_MOVWL0, "mov.w @(R0,Rm),Rn", 1, HZ_LOAD_RN | HZ_EX_RM | HZ_EX_R0);
    OE("0000nnnnmmmm1110", &core::ins_MOVLL0, "mov.l @(R0,Rm),Rn", 1, HZ_LOAD_RN | HZ_EX_RM | HZ_EX_R0);
    OE("0000nnnnmmmm0100", &core::ins_MOVBS0, "mov.b Rm,@(R0,Rn)", 1, HZ_STORE);
    OE("0000nnnnmmmm0101", &core::ins_MOVWS0, "mov.w Rm,@(R0,Rn)", 1, HZ_STORE);
    OE("0000nnnnmmmm0110", &core::ins_MOVLS0, "mov.l Rm,@(R0,Rn)", 1, HZ_STORE);
    OE("11000100dddddddd", &core::ins_MOVBLG, "mov.b @(disp,GBR),R0", 1, HZ_LOAD_R0);
    OE("11000101dddddddd", &core::ins_MOVWLG, "mov.w @(disp,GBR),R0", 1, HZ_LOAD_R0);
    OE("11000110dddddddd", &core::ins_MOVLLG, "mov.l @(disp,GBR),R0", 1, HZ_LOAD_R0);
    OE("11000000dddddddd", &core::ins_MOVBSG, "mov.b R0,@(disp,GBR)", 1, HZ_STORE);
    OE("11000001dddddddd", &core::ins_MOVWSG, "mov.w R0,@(disp,GBR)", 1, HZ_STORE);
    OE("11000010dddddddd", &core::ins_MOVLSG, "mov.l R0,@(disp,GBR)", 1, HZ_STORE);
    OE("0000nnnn00101001", &core::ins_MOVT, "movt Rn", 1, HZ_EX_RN);
    OE("0110nnnnmmmm1000", &core::ins_SWAPB, "swap.b Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0110nnnnmmmm1001", &core::ins_SWAPW, "swap.w Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0010nnnnmmmm1101", &core::ins_XTRCT, "xtrct Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0011nnnnmmmm1100", &core::ins_ADD, "add Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0111nnnniiiiiiii", &core::ins_ADDI, "add #imm,Rn", 1, HZ_EX_RN);
    OE("0011nnnnmmmm1110", &core::ins_ADDC, "addc Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0011nnnnmmmm1111", &core::ins_ADDV, "addv Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("10001000iiiiiiii", &core::ins_CMPIM, "cmp/eq #imm,R0", 1, HZ_EX_R0);
    OE("0011nnnnmmmm0000", &core::ins_CMPEQ, "cmp/eq Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0011nnnnmmmm0010", &core::ins_CMPHS, "cmp/hs Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0011nnnnmmmm0011", &core::ins_CMPGE, "cmp/ge Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0011nnnnmmmm0110", &core::ins_CMPHI, "cmp/hi Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0011nnnnmmmm0111", &core::ins_CMPGT, "cmp/gt Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0100nnnn00010101", &core::ins_CMPPL, "cmp/pl Rn", 1, HZ_EX_RN);
    OE("0100nnnn00010001", &core::ins_CMPPZ, "cmp/pz Rn", 1, HZ_EX_RN);
    OE("0010nnnnmmmm1100", &core::ins_CMPSTR, "cmp/str Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0010nnnnmmmm0111", &core::ins_DIV0S, "div0s Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0000000000011001", &core::ins_DIV0U, "div0u", 1);
    OE("0011nnnnmmmm0100", &core::ins_DIV1, "div1 Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0011nnnnmmmm1101", &core::ins_DMULS, "dmuls.l Rm,Rn", 2, HZ_MUL_L);
    OE("0011nnnnmmmm0101", &core::ins_DMULU, "dmulu.l Rm,Rn", 2, HZ_MUL_L);
    OE("0100nnnn00010000", &core::ins_DT, "dt Rn", 1, HZ_EX_RN);
    OE("0110nnnnmmmm1110", &core::ins_EXTSB, "exts.b Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0110nnnnmmmm1111", &core::ins_EXTSW, "exts.w Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0110nnnnmmmm1100", &core::ins_EXTUB, "extu.b Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0110nnnnmmmm1101", &core::ins_EXTUW, "extu.w Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0000nnnnmmmm1111", &core::ins_MACL, "mac.l @Rm+,@Rn+", 3, HZ_MAC_L);
    OE("0100nnnnmmmm1111", &core::ins_MACW, "mac.w @Rm+,@Rn+", 3, HZ_MAC_W);
    OE("0000nnnnmmmm0111", &core::ins_MULL, "mul.l Rm,Rn", 2, HZ_MUL_L);
    OE("0010nnnnmmmm1111", &core::ins_MULS, "muls.w Rm,Rn", 1, HZ_MUL_W);
    OE("0010nnnnmmmm1110", &core::ins_MULU, "mulu.w Rm,Rn", 1, HZ_MUL_W);
    OE("0110nnnnmmmm1011", &core::ins_NEG, "neg Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0110nnnnmmmm1010", &core::ins_NEGC, "negc Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0011nnnnmmmm1000", &core::ins_SUB, "sub Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0011nnnnmmmm1010", &core::ins_SUBC, "subc Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0011nnnnmmmm1011", &core::ins_SUBV, "subv Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0010nnnnmmmm1001", &core::ins_AND, "and Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("11001001iiiiiiii", &core::ins_ANDI, "and #imm,R0", 1, HZ_EX_R0);
    OE("11001101iiiiiiii", &core::ins_ANDM, "and.b #imm,@(R0,GBR)", 3);
    OE("0110nnnnmmmm0111", &core::ins_NOT, "not Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("0010nnnnmmmm1011", &core::ins_OR, "or Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("11001011iiiiiiii", &core::ins_ORI, "or #imm,R0", 1, HZ_EX_R0);
    OE("11001111iiiiiiii", &core::ins_ORM, "or.b #imm,@(R0,GBR)", 3);
    OE("0100nnnn00011011", &core::ins_TAS, "tas.b @Rn", 4, HZ_STORE);
    OE("0010nnnnmmmm1000", &core::ins_TST, "tst Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("11001000iiiiiiii", &core::ins_TSTI, "tst #imm,R0", 1, HZ_EX_R0);
    OE("11001100iiiiiiii", &core::ins_TSTM, "tst.b #imm,@(R0,GBR)", 3);
    OE("0010nnnnmmmm1010", &core::ins_XOR, "xor Rm,Rn", 1, HZ_EX_RN | HZ_EX_RM);
    OE("11001010iiiiiiii", &core::ins_XORI, "xor #imm,R0", 1, HZ_EX_R0);
    OE("11001110iiiiiiii", &core::ins_XORM, "xor.b #imm,@(R0,GBR)", 3);
    OE("0100nnnn00100100", &core::ins_ROTCL, "rotcl Rn", 1, HZ_EX_RN);
    OE("0100nnnn00100101", &core::ins_ROTCR, "rotcr Rn", 1, HZ_EX_RN);
    OE("0100nnnn00000100", &core::ins_ROTL, "rotl Rn", 1, HZ_EX_RN);
    OE("0100nnnn00000101", &core::ins_ROTR, "rotr Rn", 1, HZ_EX_RN);
    OE("0100nnnn00100000", &core::ins_SHAL, "shal Rn", 1, HZ_EX_RN);
    OE("0100nnnn00100001", &core::ins_SHAR, "shar Rn", 1, HZ_EX_RN);
    OE("0100nnnn00000000", &core::ins_SHLL, "shll Rn", 1, HZ_EX_RN);
    OE("0100nnnn00001000", &core::ins_SHLL2, "shll2 Rn", 1, HZ_EX_RN);
    OE("0100nnnn00011000", &core::ins_SHLL8, "shll8 Rn", 1, HZ_EX_RN);
    OE("0100nnnn00101000", &core::ins_SHLL16, "shll16 Rn", 1, HZ_EX_RN);
    OE("0100nnnn00000001", &core::ins_SHLR, "shlr Rn", 1, HZ_EX_RN);
    OE("0100nnnn00001001", &core::ins_SHLR2, "shlr2 Rn", 1, HZ_EX_RN);
    OE("0100nnnn00011001", &core::ins_SHLR8, "shlr8 Rn", 1, HZ_EX_RN);
    OE("0100nnnn00101001", &core::ins_SHLR16, "shlr16 Rn", 1, HZ_EX_RN);
    OE("10001011dddddddd", &core::ins_BF, "bf disp", 1);
    OE("10001111dddddddd", &core::ins_BFS, "bf/s disp", 1);
    OE("10001001dddddddd", &core::ins_BT, "bt disp", 1);
    OE("10001101dddddddd", &core::ins_BTS, "bt/s disp", 1);
    OE("1010dddddddddddd", &core::ins_BRA, "bra disp", 2);
    OE("0000mmmm00100011", &core::ins_BRAF, "braf Rm", 2);
    OE("1011dddddddddddd", &core::ins_BSR, "bsr disp", 2);
    OE("0000mmmm00000011", &core::ins_BSRF, "bsrf Rm", 2);
    OE("0100mmmm00101011", &core::ins_JMP, "jmp @Rm", 2);
    OE("0100mmmm00001011", &core::ins_JSR, "jsr @Rm", 2);
    OE("0000000000001011", &core::ins_RTS, "rts", 2);
    OE("0000000000101000", &core::ins_CLRMAC, "clrmac", 1);
    OE("0000000000001000", &core::ins_CLRT, "clrt", 1);
    OE("0100mmmm00001110", &core::ins_LDCSR, "ldc Rm,SR", 1);
    OE("0100mmmm00000111", &core::ins_LDCMSR, "ldc.l @Rm+,SR", 3);
    OE("0100mmmm00011110", &core::ins_LDCGBR, "ldc Rm,GBR", 1);
    OE("0100mmmm00010111", &core::ins_LDCMGBR, "ldc.l @Rm+,GBR", 3);
    OE("0100mmmm00101110", &core::ins_LDCVBR, "ldc Rm,VBR", 1);
    OE("0100mmmm00100111", &core::ins_LDCMVBR, "ldc.l @Rm+,VBR", 3);
    OE("0100mmmm00001010", &core::ins_LDSMACH, "lds Rm,MACH", 1, HZ_MM_USE);
    OE("0100mmmm00000110", &core::ins_LDSMMACH, "lds.l @Rm+,MACH", 1, HZ_MM_USE);
    OE("0100mmmm00011010", &core::ins_LDSMACL, "lds Rm,MACL", 1, HZ_MM_USE);
    OE("0100mmmm00010110", &core::ins_LDSMMACL, "lds.l @Rm+,MACL", 1, HZ_MM_USE);
    OE("0100mmmm00101010", &core::ins_LDSPR, "lds Rm,PR", 1);
    OE("0100mmmm00100110", &core::ins_LDSMPR, "lds.l @Rm+,PR", 1);
    OE("0000000000001001", &core::ins_NOP, "nop", 1);
    OE("0000000000101011", &core::ins_RTE, "rte", 4);
    OE("0000000000011000", &core::ins_SETT, "sett", 1);
    OE("0000000000011011", &core::ins_SLEEP, "sleep", 3);
    OE("0000nnnn00000010", &core::ins_STCSR, "stc SR,Rn", 1);
    OE("0100nnnn00000011", &core::ins_STCMSR, "stc.l SR,@-Rn", 2, HZ_STORE);
    OE("0000nnnn00010010", &core::ins_STCGBR, "stc GBR,Rn", 1);
    OE("0100nnnn00010011", &core::ins_STCMGBR, "stc.l GBR,@-Rn", 2, HZ_STORE);
    OE("0000nnnn00100010", &core::ins_STCVBR, "stc VBR,Rn", 1);
    OE("0100nnnn00100011", &core::ins_STCMVBR, "stc.l VBR,@-Rn", 2, HZ_STORE);
    OE("0000nnnn00001010", &core::ins_STSMACH, "sts MACH,Rn", 1, HZ_MM_USE);
    OE("0100nnnn00000010", &core::ins_STSMMACH, "sts.l MACH,@-Rn", 1, HZ_MM_USE | HZ_STORE);
    OE("0000nnnn00011010", &core::ins_STSMACL, "sts MACL,Rn", 1, HZ_MM_USE);
    OE("0100nnnn00010010", &core::ins_STSMMACL, "sts.l MACL,@-Rn", 1, HZ_MM_USE | HZ_STORE);
    OE("0000nnnn00101010", &core::ins_STSPR, "sts PR,Rn", 1);
    OE("0100nnnn00100010", &core::ins_STSMPR, "sts.l PR,@-Rn", 1, HZ_STORE);
    OE("11000011iiiiiiii", &core::ins_TRAPA, "trapa #imm", 8);

#undef OE

    struct { ins_func f; u8 cls; } ra_of[] = {
#define A(x) { &core::ins_##x<false>, RA_ALU }
        A(MOV), A(MOVI), A(MOVA), A(MOVT), A(SWAPB), A(SWAPW), A(XTRCT),
        A(ADD), A(ADDI), A(ADDC), A(ADDV), A(CMPIM), A(CMPEQ), A(CMPHS), A(CMPGE), A(CMPHI), A(CMPGT),
        A(CMPPL), A(CMPPZ), A(CMPSTR), A(DIV0S), A(DIV0U), A(DIV1), A(DMULS), A(DMULU), A(DT),
        A(EXTSB), A(EXTSW), A(EXTUB), A(EXTUW), A(MULL), A(MULS), A(MULU), A(NEG), A(NEGC),
        A(SUB), A(SUBC), A(SUBV), A(AND), A(ANDI), A(NOT), A(OR), A(ORI), A(TST), A(TSTI), A(XOR), A(XORI),
        A(ROTCL), A(ROTCR), A(ROTL), A(ROTR), A(SHAL), A(SHAR), A(SHLL), A(SHLL2), A(SHLL8), A(SHLL16),
        A(SHLR), A(SHLR2), A(SHLR8), A(SHLR16), A(BF), A(BT), A(CLRMAC), A(CLRT), A(SETT), A(NOP),
#undef A
        {&core::ins_MOVWI<false>, RA_LD_PCW}, {&core::ins_MOVLI<false>, RA_LD_PCL},
        {&core::ins_MOVBL<false>, RA_LD_RM}, {&core::ins_MOVWL<false>, RA_LD_RM}, {&core::ins_MOVLL<false>, RA_LD_RM},
        {&core::ins_MOVBP<false>, RA_LD_RM}, {&core::ins_MOVWP<false>, RA_LD_RM}, {&core::ins_MOVLP<false>, RA_LD_RM},
        {&core::ins_MOVBL4<false>, RA_LD_DRM1}, {&core::ins_MOVWL4<false>, RA_LD_DRM2}, {&core::ins_MOVLL4<false>, RA_LD_DRM4},
        {&core::ins_MOVBL0<false>, RA_LD_R0RM}, {&core::ins_MOVWL0<false>, RA_LD_R0RM}, {&core::ins_MOVLL0<false>, RA_LD_R0RM},
        {&core::ins_MOVBLG<false>, RA_LD_GBR1}, {&core::ins_MOVWLG<false>, RA_LD_GBR2}, {&core::ins_MOVLLG<false>, RA_LD_GBR4},
        {&core::ins_TSTM<false>, RA_LD_R0GBR}, {&core::ins_MACL<false>, RA_MACL}, {&core::ins_MACW<false>, RA_MACW},
#define D(x) { &core::ins_##x<false>, RA_DS }
        D(BFS), D(BTS), D(BRA), D(BRAF), D(BSR), D(BSRF), D(JMP), D(JSR), D(RTS),
#undef D
        // not ldc Rm,SR / ldc.l @Rm+,SR: the interrupt mask
#define X(x, c) { &core::ins_##x<false>, c }
        X(LDCVBR, RA_XN), X(LDSMACH, RA_XN), X(LDSMACL, RA_XN), X(LDSPR, RA_XN), X(LDCGBR, RA_XN_GBR),
        X(STCSR, RA_XN_WN), X(STCGBR, RA_XN_WN), X(STCVBR, RA_XN_WN),
        X(STSMACH, RA_XN_WN), X(STSMACL, RA_XN_WN), X(STSPR, RA_XN_WN),
        X(LDCMVBR, RA_XN_LD), X(LDSMMACH, RA_XN_LD), X(LDSMMACL, RA_XN_LD), X(LDSMPR, RA_XN_LD),
        X(LDCMGBR, RA_XN_LDGBR),
#undef X
    };
    for (u32 i = 0; i < 65536; i++) {
        ra_class[i] = RA_NO;
        for (const auto &r : ra_of)
            if (decoded[0][i].exec == r.f) { ra_class[i] = r.cls; break; }
    }

    u32 unencoded = 0;
    for (u32 i = 0; i < 65536; i++) {
        if (!decoded[0][i].exec) {
            decoded[0][i].exec = &core::ins_EMPTY<false>;
            decoded[1][i].exec = &core::ins_EMPTY<true>;
            step_exec[i] = &core::step<&core::ins_EMPTY<false>, 1, 0>;
            snprintf(disassembled[i], 30, "UNK %04x", i);
            snprintf(mnemonic[i], 30, "UNK %04x", i);
            unencoded++;
        }
    }
}

}
