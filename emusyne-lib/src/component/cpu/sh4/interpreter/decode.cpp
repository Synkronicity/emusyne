#include <cstring>
#include <cmath>
#include <cassert>

#include "../fsca.h"
#include "../sh4.h"
#include "decode.h"

namespace SH4 {

#define SH4args ins_t *ins
#define PCinc rPC += 2
#define rPC regs.PC

#define R(x) regs.R[x]
#define RM R(ins->Rm)
#define RN R(ins->Rn)

#define fFR regs.FPSCR.FR
#define IMM ins->imm
#define DISP ins->disp

#define rMACL regs.MACL
#define rMACH regs.MACH

#define fpFR(x) regs.fb[0].FP32[(x) ^ 1]
#define fpFRn fpFR(ins->Rn)
#define fpFRm fpFR(ins->Rm)
#define fpFRU(x) regs.fb[0].U32[(x) ^ 1]
#define fpFRUn regs.fb[0].U32[ins->Rn ^ 1]
#define fpFRUm regs.fb[0].U32[ins->Rm ^ 1]
#define fpDR(x) regs.fb[0].FP64[(x)]
#define fpDRU(x) regs.fb[0].U64[(x)]
#define fpXF(x) regs.fb[1].FP32[(x) ^ 1]
#define fpXFU(x) regs.fb[1].U32[(x) ^ 1]
#define fpXD(x) regs.fb[1].FP64[(x)]
#define fpXDU(x) regs.fb[1].U64[(x)]
#define fpFV(x) regs.fb[0].FV[(x)]
#define fpXMTX(x) regs.fb[1].MTX

#define BADOPCODE { printf("\nUNIMPLEMENTED INSTRUCTION %s PR=%d SZ=%d", __func__, regs.FPSCR.PR, regs.FPSCR.SZ); fflush(stdout); dbg_printf("\nUNIMPLEMENTED INSTRUCTION %s PR=%d SZ=%d", __func__, regs.FPSCR.PR, regs.FPSCR.SZ); }

#define READ8(addr) mem_read(addr, 1)
#define READ16(addr) mem_read(addr, 2)
#define READ32(addr) mem_read(addr, 4)
#define READ64(addr) mem_read(addr, 8)
#define WRITE8(addr, val) mem_write(addr, 1, (val) & 0xFF)
#define WRITE16(addr, val) mem_write(addr, 2, (val) & 0xFFFF)
#define WRITE32(addr, val) mem_write(addr, 4, (val) & 0xFFFFFFFF)
#define WRITE64(addr, val) mem_write(addr, 8, val)


#define FP64SAVE(addr, from) u64 v = (from); WRITE64(addr, (v << 32) | (v >> 32))
#define FP64LOAD(addr, to) u64 v = READ64(addr); (to) = (v << 32) | (v >> 32)


#define SH4ins(x) void core::ins_##x(SH4args)

#define DELAY_SLOT { PCinc; fetch_and_exec<true>(true); }
#define fQ regs.SR.Q
#define fM regs.SR.M
#define fT regs.SR.T

#undef rPC
#undef R
#undef RN
#undef RM
#undef IMM
#undef DISP

/*#define OE(counter, ins) opcode = counter; sd = &decoded[opcode]; assert(sd->exec=nullptr); sd->exec = &ins
#define OErmrn(counter, ins) OE(counter, ins); sd->Rm = rm; sd->Rn = rn*/
/*
             opcode = 0b0110000000000011 | (rm << 8) | (rn << 4);
            sd = &decoded[opcode];
*
 */

ins_t decoded[2][2][4][65536];
ins_t decoded_chain[4][65536];
ins_t decoded_mmu[2][2][4][65536];
ins_t decoded_chain_mmu[4][65536];
char disassembled[4][65536][30];
char mnemonic[4][65536][30];

void process_instruct(sh4_str_ret *fields, const char *pattern)
{
    *fields = {};

    enum ddd{
        nothing,
        in_d,
        in_n,
        in_m,
        in_i
    } doing=nothing, new_doing=nothing;

    u32 bit = 0x10000;

    for (u32 i = 0; i < 16; i++) {
        bit >>= 1;
        u8 pattern_char = pattern[i];
        u32 *field_max = nullptr;
        u32 *field_mask = nullptr;
        if ((pattern_char == '0') || (pattern_char == '1')) {
            if (pattern_char == '1') fields->mask |= bit;
            switch(doing) {
                case nothing:
                    break;
                case in_d:
                    fields->d_shift = 16 - i;
                    break;
                case in_m:
                    fields->m_shift = 16 - i;
                    break;
                case in_n:
                    fields->n_shift = 16 - i;
                    break;
                case in_i:
                    fields->i_shift = 16 - i;
            }
            doing = nothing;
            continue;
        }
        if (pattern_char == 'n') {
            field_max = &fields->n_max;
            field_mask = &fields->n_mask;
            new_doing = in_n;
        }
        else if (pattern_char == 'm') {
            field_max = &fields->m_max;
            field_mask = &fields->m_mask;
            new_doing = in_m;
        }
        else if (pattern_char == 'i') {
            field_max = &fields->i_max;
            field_mask = &fields->i_mask;
            new_doing = in_i;
        }
        else { //if (pattern_char == 'd') {
            field_max = &fields->d_max;
            field_mask = &fields->d_mask;
            new_doing = in_d;
        }
        *field_mask = ((*field_mask) << 1) | 1;
        *field_max = (*field_mask) + 1;
        if (new_doing != doing) {
            switch(doing) {
                case nothing:
                    break;
                case in_d:
                    fields->d_shift = 16 - i;
                    break;
                case in_m:
                    fields->m_shift = 16 - i;
                    break;
                case in_n:
                    fields->n_shift = 16 - i;
                    break;
                case in_i:
                    fields->i_shift = 16 - i;
            }
        }
        doing = new_doing;
    }
}

static void emplace_mnemonic(u32 opcode, const char *mnemonic_template, u32 n, u32 m, u32 d, u32 imm, u32 szpr)
{
    strcpy(mnemonic[szpr][opcode], mnemonic_template);

    char *copy_to = disassembled[szpr][opcode];
    *copy_to = 0;

    u32 written = 0;
    for (const char *mn = const_cast<char *>(mnemonic_template); *mn != 0; mn++) {
        if ((*mn == 'R') && ((*(mn+1) == 'n') || (*(mn+1) == 'm'))) {
            // Rm or Rn
            u32 printed = snprintf(copy_to, 30, "R%d", *(mn + 1) == 'n' ? n : m);
            copy_to += printed;
            written += printed;
            mn++;
            continue;
        }
        if ((*mn == 'd') && (*(mn+1) == 'i') && (*(mn+2) == 's')) {
            // disp
            u32 printed = snprintf(copy_to, 30 - written, "%02x", d);
            copy_to += printed;
            written += printed;
            mn += 3;
            continue;
        }
        if ((*mn == 'i') && (*(mn+1) == 'm' && (*(mn+2) == 'm'))) {
            // imm
            u32 printed = snprintf(copy_to, 30 - written, "%d", imm);
            copy_to += printed;
            written += printed;
            mn += 2;
            continue;
        }
        *copy_to = *mn;
        copy_to++;
    }
    *copy_to = 0;
}

static void copy_decoded_slice(u32 dest, u32 src, bool mmu) {
    ins_t(*DEC)[2][4][65536] = mmu ? decoded_mmu : decoded;
    ins_t(*CHN)[65536] = mmu ? decoded_chain_mmu : decoded_chain;
    for (u32 c = 0; c < 2; c++) for (u32 d = 0; d < 2; d++)
        memcpy(&DEC[c][d][dest], &DEC[c][d][src], 65536 * sizeof(ins_t));
    memcpy(&CHN[dest], &CHN[src], 65536 * sizeof(ins_t));
    memcpy(&disassembled[dest][0], &disassembled[src][0], 65536*30);
    memcpy(&mnemonic[dest][0], &mnemonic[src][0], 65535*30);
}

static void iterate_opcodes(sh4_str_ret *fields, ins_func ins00, ins_func ins01, ins_func ins10, ins_func ins11, ins_func ins_chain, const char *mnemonic_template, u32 override, u32 szpr, bool mmu)
{
    ins_t(*DEC)[2][4][65536] = mmu ? decoded_mmu : decoded;
    ins_t(*CHN)[65536] = mmu ? decoded_chain_mmu : decoded_chain;
    ins_func handlers[2][2] = {{ins00, ins01}, {ins10, ins11}};
    // Go at least once through each of n, m, d, and i
    u32 n_max = fields->n_max ? fields->n_max : 1;
    u32 m_max = fields->m_max ? fields->m_max : 1;
    u32 d_max = fields->d_max ? fields->d_max : 1;
    u32 i_max = fields->i_max ? fields->i_max : 1;
    for (u32 n = 0; n < n_max; n++) {
        for (u32 m = 0; m < m_max; m++) {
            for (u32 d = 0; d < d_max; d++) {
                for (u32 i = 0; i < i_max; i++) {
                    u32 d_times = 1;
                    u32 opcode = 0;
                    if (fields->n_max > 0) opcode |= (n << fields->n_shift);
                    if (fields->m_max > 0) opcode |= (m << fields->m_shift);
                    if (fields->d_max > 0) opcode |= (d << fields->d_shift);
                    if (fields->i_max > 0) opcode |= (i << fields->i_shift);
                    opcode |= fields->mask;

                    if ((!override) && (DEC[0][0][szpr][opcode].exec != nullptr)) {
                        assert(1==0);
                    }
                    else if (override & (DEC[0][0][szpr][opcode].exec == nullptr)) {
                        assert(1==0);
                    }
                    for (u32 c = 0; c < 2; c++) for (u32 dd = 0; dd < 2; dd++) {
                        ins_t *cell = &DEC[c][dd][szpr][opcode];
                        cell->Rn = static_cast<u8>(n);
                        cell->Rm = static_cast<u8>(m);
                        cell->imm = static_cast<u16>(i);
                        cell->disp = static_cast<i16>(d * d_times);
                        cell->exec = handlers[c][dd];
                    }
                    CHN[szpr][opcode] = DEC[1][0][szpr][opcode];
                    CHN[szpr][opcode].exec = ins_chain;
                    emplace_mnemonic(opcode, mnemonic_template, n, m, d, i, szpr);

                    if (szpr > 0) {
                        // copy to szpr=3
                        for (u32 c = 0; c < 2; c++) for (u32 dd = 0; dd < 2; dd++)
                            memcpy(&DEC[c][dd][3][opcode], &DEC[c][dd][szpr][opcode], sizeof(ins_t));
                        memcpy(&CHN[3][opcode], &CHN[szpr][opcode], sizeof(ins_t));
                        memcpy(&disassembled[3][opcode][0], &disassembled[szpr][opcode][0], 30);
                        memcpy(&mnemonic[3][opcode][0], &mnemonic[szpr][opcode][0], 30);
                    }
                    //printf("\n%s", disassembled[0][opcode]);
                }
            }
        }
    }
}

static void decode_and_iterate_opcodes(const char *pattern, ins_func ins00, ins_func ins01, ins_func ins10, ins_func ins11, ins_func ins_chain, const char *mnemonic_template, u32 override, u32 szpr, bool mmu)
{
    sh4_str_ret fields;
    process_instruct(&fields, pattern);
    iterate_opcodes(&fields, ins00, ins01, ins10, ins11, ins_chain, mnemonic_template, override, szpr, mmu);
}

#define OE(opcstr, func, mn) decode_and_iterate_opcodes(opcstr, func<false,false,false,MMU>, func<false,true,false,MMU>, func<true,false,false,MMU>, func<true,true,false,MMU>, func<true,false,true,MMU>, mn, 0, 0, MMU)
#define OEo(opcstr, func, mn, sz, pr) decode_and_iterate_opcodes(opcstr, func<false,false,false,MMU>, func<false,true,false,MMU>, func<true,false,false,MMU>, func<true,true,false,MMU>, func<true,false,true,MMU>, mn, 1, ((sz<<1) | pr), MMU)

// Real-DC undefined-opcode map: of the 6535 undefined encodings, silicon NOPs 6203, traps only
// 273, and runs 59 as reserved-bit aliases of real ops. The 273 that genuinely trap are fully
// regular, n-field irrelevant: a handful of low bytes in the 0- and 4-families, plus 0xfffd.
static bool s_sh4_hw_undef_map = true;
bool hw_undef_map_enabled() { return s_sh4_hw_undef_map; }

static inline bool sh4_hw_undef_traps(u32 opcode) {
    const u32 high_nibble = opcode >> 12, low_byte = opcode & 0xFFu;
    if (high_nibble == 0x0) return low_byte == 0x3b || low_byte == 0x4b || low_byte == 0x5b || low_byte == 0x6b || low_byte == 0x7b || low_byte == 0xca || low_byte == 0xda || low_byte == 0xea;
    if (high_nibble == 0x4) return low_byte == 0xc2 || low_byte == 0xc6 || low_byte == 0xca || low_byte == 0xd2 || low_byte == 0xd6 || low_byte == 0xda || low_byte == 0xe2 || low_byte == 0xe6 || low_byte == 0xea;
    return opcode == 0xfffdu;
}

template<bool MMU>
void core::decode_fill() {
    ins_t(*DEC)[2][4][65536] = MMU ? decoded_mmu : decoded;
    ins_t(*CHN)[65536] = MMU ? decoded_chain_mmu : decoded_chain;
    for (u32 szpr = 0; szpr < 4; szpr++) {
        for (u32 i = 0; i < 65536; i++) {
            ins_t blank = (ins_t){
                    .exec = nullptr,
                    .opcode = static_cast<u16>(i),
                    .Rm = 0xFF,
                    .Rn = 0xFF,
                    .disp = 0,
                    .imm = 0,
            };
            for (u32 c = 0; c < 2; c++) for (u32 dd = 0; dd < 2; dd++) DEC[c][dd][szpr][i] = blank;
            CHN[szpr][i] = blank;
            disassembled[szpr][i][0] = 0;
            mnemonic[szpr][i][0] = 0;
        }
    }

    OE("0110nnnnmmmm0011", &core::ins_MOV, "mov Rm,Rn"); // Rm -> Rn
    OE("1110nnnniiiiiiii", &core::ins_MOVI, "mov #imm,Rn"); // imm -> sign extension -> Rn
    OE("11000111dddddddd", &core::ins_MOVA, "mova @(disp,PC),R0"); // (disp*4) + (PC & 0xFFFFFFFC) + 4 -> R0
    OE("1001nnnndddddddd", &core::ins_MOVWI, "mov.w @(disp,PC),Rn"); // (disp*2 + PC + 4) -> sign extension -> Rn
    OE("1101nnnndddddddd", &core::ins_MOVLI, "mov.l @(disp,PC),Rn"); // (disp*4 + (PC & 0xFFFFFFFC) + 4) -> sign extension -> Rn
    OE("0110nnnnmmmm0000", &core::ins_MOVBL, "mov.b @Rm,Rn"); // (Rm) -> sign extension -> Rn
    OE("0110nnnnmmmm0001", &core::ins_MOVWL, "mov.w @Rm,Rn"); // (Rm) -> sign extension -> Rn
    OE("0110nnnnmmmm0010", &core::ins_MOVLL, "mov.l @Rm,Rn"); // (Rm) -> Rn
    OE("0010nnnnmmmm0000", &core::ins_MOVBS, "mov.b Rm,@Rn"); // Rm -> (Rn)
    OE("0010nnnnmmmm0001", &core::ins_MOVWS, "mov.w Rm,@Rn"); // Rm -> (Rn)
    OE("0010nnnnmmmm0010", &core::ins_MOVLS, "mov.l Rm,@Rn"); // Rm -> (Rn)
    OE("0110nnnnmmmm0100", &core::ins_MOVBP, "mov.b @Rm+,Rn"); // (Rm) -> sign extension -> Rn, Rm+1 -> Rm
    OE("0110nnnnmmmm0101", &core::ins_MOVWP, "mov.w @Rm+,Rn"); // (Rm) -> sign extension -> Rn, Rm+2 -> Rm
    OE("0110nnnnmmmm0110", &core::ins_MOVLP, "mov.l @Rm+,Rn"); // (Rm) -> Rn, Rm+4 -> Rm
    OE("0010nnnnmmmm0100", &core::ins_MOVBM, "mov.b Rm,@-Rn"); // Rn-1 -> Rn, Rm -> (Rn)
    OE("0010nnnnmmmm0101", &core::ins_MOVWM, "mov.w Rm,@-Rn"); // Rn-2 -> Rn, Rm -> (Rn)
    OE("0010nnnnmmmm0110", &core::ins_MOVLM, "mov.l Rm,@-Rn"); // Rn-4 -> Rn, Rm -> (Rn)
    OE("10000100mmmmdddd", &core::ins_MOVBL4, "mov.b @(disp,Rm),R0"); // (disp + Rm) -> sign extension -> R0
    OE("10000101mmmmdddd", &core::ins_MOVWL4, "mov.w @(disp,Rm),R0"); // (disp*2 + Rm) -> sign extension -> R0
    OE("0101nnnnmmmmdddd", &core::ins_MOVLL4, "mov.l @(disp,Rm),Rn"); // (disp*4 + Rm) -> Rn
    OE("10000000nnnndddd", &core::ins_MOVBS4, "mov.b R0,@(disp,Rn)"); // R0 -> (disp + Rn)
    OE("10000001nnnndddd", &core::ins_MOVWS4, "mov.w R0,@(disp,Rn)"); // R0 -> (disp*2 + Rn)
    OE("0001nnnnmmmmdddd", &core::ins_MOVLS4, "mov.l Rm,@(disp,Rn)"); // Rm -> (disp*4 + Rn)
    OE("0000nnnnmmmm1100", &core::ins_MOVBL0, "mov.b @(R0,Rm),Rn"); // (R0 + Rm) -> sign extension -> Rn
    OE("0000nnnnmmmm1101", &core::ins_MOVWL0, "mov.w @(R0,Rm),Rn"); // (R0 + Rm) -> sign extension -> Rn
    OE("0000nnnnmmmm1110", &core::ins_MOVLL0, "mov.l @(R0,Rm),Rn"); // (R0 + Rm) -> Rn
    OE("0000nnnnmmmm0100", &core::ins_MOVBS0, "mov.b Rm,@(R0,Rn)"); // Rm -> (R0 + Rn)
    OE("0000nnnnmmmm0101", &core::ins_MOVWS0, "mov.w Rm,@(R0,Rn)"); // Rm -> (R0 + Rn)
    OE("0000nnnnmmmm0110", &core::ins_MOVLS0, "mov.l Rm,@(R0,Rn)"); // Rm -> (R0 + Rn)
    OE("11000100dddddddd", &core::ins_MOVBLG, "mov.b @(disp,GBR),R0"); // (disp + GBR) -> sign extension -> R0
    OE("11000101dddddddd", &core::ins_MOVWLG, "mov.w @(disp,GBR),R0"); // (disp*2 + GBR) -> sign extension -> R0
    OE("11000110dddddddd", &core::ins_MOVLLG, "mov.l @(disp,GBR),R0"); // (disp*4 + GBR) -> R0
    OE("11000000dddddddd", &core::ins_MOVBSG, "mov.b R0,@(disp,GBR)"); // R0 -> (disp + GBR)
    OE("11000001dddddddd", &core::ins_MOVWSG, "mov.w R0,@(disp,GBR)"); // R0 -> (disp*2 + GBR)
    OE("11000010dddddddd", &core::ins_MOVLSG, "mov.l R0,@(disp,GBR)"); // R0 -> (disp*4 + GBR)
    OE("0000nnnn00101001", &core::ins_MOVT, "movt Rn"); // T -> Rn
    OE("0110nnnnmmmm1000", &core::ins_SWAPB, "swap.b Rm,Rn"); // Rm -> swap lower 2 bytes -> Rn
    OE("0110nnnnmmmm1001", &core::ins_SWAPW, "swap.w Rm,Rn"); // Rm -> swap upper/lower words -> Rn
    OE("0010nnnnmmmm1101", &core::ins_XTRCT, "xtrct Rm,Rn"); // Rm:Rn middle 32 bits -> Rn
    OE("0011nnnnmmmm1100", &core::ins_ADD, "add Rm,Rn"); // Rn + Rm -> Rn
    OE("0111nnnniiiiiiii", &core::ins_ADDI, "add #imm,Rn"); // Rn + (sign extension)imm
    OE("0011nnnnmmmm1110", &core::ins_ADDC, "addc Rm,Rn"); // Rn + Rm + T -> Rn, carry -> T
    OE("0011nnnnmmmm1111", &core::ins_ADDV, "addv Rm,Rn"); // Rn + Rm -> Rn, overflow -> T
    OE("10001000iiiiiiii", &core::ins_CMPIM, "cmp/eq #imm,R0"); // If R0 = (sign extension)imm: 1 -> T, Else: 0 -> T
    OE("0011nnnnmmmm0000", &core::ins_CMPEQ, "cmp/eq Rm,Rn"); // If Rn = Rm: 1 -> T, Else: 0 -> T
    OE("0011nnnnmmmm0010", &core::ins_CMPHS, "cmp/hs Rm,Rn"); // If Rn >= Rm (unsigned): 1 -> T, Else: 0 -> T
    OE("0011nnnnmmmm0011", &core::ins_CMPGE, "cmp/ge Rm,Rn"); // If Rn >= Rm (signed): 1 -> T, Else: 0 -> T
    OE("0011nnnnmmmm0110", &core::ins_CMPHI, "cmp/hi Rm,Rn"); // If Rn > Rm (unsigned): 1 -> T, Else: 0 -> T
    OE("0011nnnnmmmm0111", &core::ins_CMPGT, "cmp/gt Rm,Rn"); // If Rn > Rm (signed): 1 -> T, Else: 0 -> T
    OE("0100nnnn00010101", &core::ins_CMPPL, "cmp/pl Rn"); // If Rn > 0 (signed): 1 -> T, Else: 0 -> T
    OE("0100nnnn00010001", &core::ins_CMPPZ, "cmp/pz Rn"); // If Rn >= 0 (signed): 1 -> T, Else: 0 -> T
    OE("0010nnnnmmmm1100", &core::ins_CMPSTR, "cmp/str Rm,Rn"); // If Rn and Rm have an equal byte: 1 -> T, Else: 0 -> T
    OE("0010nnnnmmmm0111", &core::ins_DIV0S, "div0s Rm,Rn"); // MSB of Rn -> Q, MSB of Rm -> M, M ^ Q -> T
    OE("0000000000011001", &core::ins_DIV0U, "div0u"); // 0 -> M, 0 -> Q, 0 -> T
    OE("0011nnnnmmmm0100", &core::ins_DIV1, "div1 Rm,Rn"); // 1-step division (Rn / Rm)
    OE("0011nnnnmmmm1101", &core::ins_DMULS, "dmuls.l Rm,Rn"); // Signed, Rn * Rm -> MACH:MACL, 32 * 32 -> 64 bits
    OE("0011nnnnmmmm0101", &core::ins_DMULU, "dmulu.l Rm,Rn"); // Unsigned, Rn * Rm -> MACH:MACL, 32 * 32 -> 64 bits
    OE("0100nnnn00010000", &core::ins_DT, "dt Rn"); // Rn-1 -> Rn, If Rn = 0: 1 -> T, Else: 0 -> T
    OE("0110nnnnmmmm1110", &core::ins_EXTSB, "exts.b Rm,Rn"); // Rm sign-extended from byte -> Rn
    OE("0110nnnnmmmm1111", &core::ins_EXTSW, "exts.w Rm,Rn"); // Rm sign-extended from word -> Rn
    OE("0110nnnnmmmm1100", &core::ins_EXTUB, "extu.b Rm,Rn"); // Rm zero-extended from byte -> Rn
    OE("0110nnnnmmmm1101", &core::ins_EXTUW, "extu.w Rm,Rn"); // Rm zero-extended from word -> Rn
    OE("0000nnnnmmmm1111", &core::ins_MACL, "mac.l @Rm+,@Rn+"); // Signed, (Rn) * (Rm) + MAC -> MAC, 32 * 32 + 64 -> 64 bits
    OE("0100nnnnmmmm1111", &core::ins_MACW, "mac.w @Rm+,@Rn+"); // Signed, (Rn) * (Rm) + MAC -> MAC, SH1: 16 * 16 + 42 -> 42 bits, Other: 16 * 16 + 64 -> 64 bits
    OE("0000nnnnmmmm0111", &core::ins_MULL, "mul.l Rm,Rn"); // Rn * Rm -> MACL, 32 * 32 -> 32 bits
    OE("0010nnnnmmmm1111", &core::ins_MULS, "muls.w Rm,Rn"); // Signed, Rn * Rm -> MACL, 16 * 16 -> 32 bits
    OE("0010nnnnmmmm1110", &core::ins_MULU, "mulu.w Rm,Rn"); // Unsigned, Rn * Rm -> MACL, 16 * 16 -> 32 bits
    OE("0110nnnnmmmm1011", &core::ins_NEG, "neg Rm,Rn"); // 0 - Rm -> Rn
    OE("0110nnnnmmmm1010", &core::ins_NEGC, "negc Rm,Rn"); // 0 - Rm - T -> Rn, borrow -> T
    OE("0011nnnnmmmm1000", &core::ins_SUB, "sub Rm,Rn"); // Rn - Rm -> Rn
    OE("0011nnnnmmmm1010", &core::ins_SUBC, "subc Rm,Rn"); // Rn - Rm - T -> Rn, borrow -> T
    OE("0011nnnnmmmm1011", &core::ins_SUBV, "subv Rm,Rn"); // Rn - Rm -> Rn, underflow -> T
    OE("0010nnnnmmmm1001", &core::ins_AND, "and Rm,Rn"); // Rn & Rm -> Rn
    OE("11001001iiiiiiii", &core::ins_ANDI, "and #imm,R0"); // R0 & (zero extend)imm -> R0
    OE("11001101iiiiiiii", &core::ins_ANDM, "and.b #imm,@(R0,GBR)"); // (R0 + GBR) & (zero extend)imm -> (R0 + GBR)
    OE("0110nnnnmmmm0111", &core::ins_NOT, "not Rm,Rn"); // ~Rm -> Rn
    OE("0010nnnnmmmm1011", &core::ins_OR, "or Rm,Rn"); // Rn | Rm -> Rn
    OE("11001011iiiiiiii", &core::ins_ORI, "or #imm,R0"); // R0 | (zero extend)imm -> R0
    OE("11001111iiiiiiii", &core::ins_ORM, "or.b #imm,@(R0,GBR)"); // (R0 + GBR) | (zero extend)imm -> (R0 + GBR)
    OE("0100nnnn00011011", &core::ins_TAS, "tas.b @Rn"); // If (Rn) = 0: 1 -> T, Else: 0 -> T, 1 -> MSB of (Rn)
    OE("0010nnnnmmmm1000", &core::ins_TST, "tst Rm,Rn"); // If Rn & Rm = 0: 1 -> T, Else: 0 -> T
    OE("11001000iiiiiiii", &core::ins_TSTI, "tst #imm,R0"); // If R0 & (zero extend)imm = 0: 1 -> T, Else: 0 -> T
    OE("11001100iiiiiiii", &core::ins_TSTM, "tst.b #imm,@(R0,GBR)"); // If (R0 + GBR) & (zero extend)imm = 0: 1 -> T, Else 0: -> T
    OE("0010nnnnmmmm1010", &core::ins_XOR, "xor Rm,Rn"); // Rn ^ Rm -> Rn
    OE("11001010iiiiiiii", &core::ins_XORI, "xor #imm,R0"); // R0 ^ (zero extend)imm -> R0
    OE("11001110iiiiiiii", &core::ins_XORM, "xor.b #imm,@(R0,GBR)"); // (R0 + GBR) ^ (zero extend)imm -> (R0 + GBR)
    OE("0100nnnn00100100", &core::ins_ROTCL, "rotcl Rn"); // T << Rn << T
    OE("0100nnnn00100101", &core::ins_ROTCR, "rotcr Rn"); // T >> Rn >> T
    OE("0100nnnn00000100", &core::ins_ROTL, "rotl Rn"); // T << Rn << MSB
    OE("0100nnnn00000101", &core::ins_ROTR, "rotr Rn"); // LSB >> Rn >> T
    OE("0100nnnnmmmm1100", &core::ins_SHAD, "shad Rm,Rn"); // If Rm >= 0: Rn << Rm -> Rn, If Rm < 0: Rn >> |Rm| -> [MSB -> Rn]
    OE("0100nnnn00100000", &core::ins_SHAL, "shal Rn"); // T << Rn << 0
    OE("0100nnnn00100001", &core::ins_SHAR, "shar Rn"); // MSB >> Rn >> T
    OE("0100nnnnmmmm1101", &core::ins_SHLD, "shld Rm,Rn"); // If Rm >= 0: Rn << Rm -> Rn, If Rm < 0: Rn >> |Rm| -> [0 -> Rn]
    OE("0100nnnn00000000", &core::ins_SHLL, "shll Rn"); // T << Rn << 0
    OE("0100nnnn00001000", &core::ins_SHLL2, "shll2 Rn"); // Rn << 2 -> Rn
    OE("0100nnnn00011000", &core::ins_SHLL8, "shll8 Rn"); // Rn << 8 -> Rn
    OE("0100nnnn00101000", &core::ins_SHLL16, "shll16 Rn"); // Rn << 16 -> Rn
    OE("0100nnnn00000001", &core::ins_SHLR, "shlr Rn"); // 0 >> Rn >> T
    OE("0100nnnn00001001", &core::ins_SHLR2, "shlr2 Rn"); // Rn >> 2 -> [0 -> Rn]
    OE("0100nnnn00011001", &core::ins_SHLR8, "shlr8 Rn"); // Rn >> 8 -> [0 -> Rn]
    OE("0100nnnn00101001", &core::ins_SHLR16, "shlr16 Rn"); // Rn >> 16 -> [0 -> Rn]
    OE("10001011dddddddd", &core::ins_BF, "bf disp"); // If T = 0: disp*2 + PC + 4 -> PC, Else: nop
    OE("10001111dddddddd", &core::ins_BFS, "bf/s disp"); // If T = 0: disp*2 + PC + 4 -> PC, Else: nop, (Delayed branch)
    OE("10001001dddddddd", &core::ins_BT, "bt disp"); // If T = 1: disp*2 + PC + 4 -> PC, Else: nop
    OE("10001101dddddddd", &core::ins_BTS, "bt/s disp"); // If T = 1: disp*2 + PC + 4 -> PC, Else: nop, (Delayed branch)
    OE("1010dddddddddddd", &core::ins_BRA, "bra disp"); // disp*2 + PC + 4 -> PC, (Delayed branch)
    OE("0000mmmm00100011", &core::ins_BRAF, "braf Rm"); // Rm + PC + 4 -> PC, (Delayed branch)
    OE("1011dddddddddddd", &core::ins_BSR, "bsr disp"); // PC + 4 -> PR, disp*2 + PC + 4 -> PC, (Delayed branch)
    OE("0000mmmm00000011", &core::ins_BSRF, "bsrf Rm"); // PC + 4 -> PR, Rm + PC + 4 -> PC, (Delayed branch)
    OE("0100mmmm00101011", &core::ins_JMP, "jmp @Rm"); // Rm -> PC, (Delayed branch)
    OE("0100mmmm00001011", &core::ins_JSR, "jsr @Rm"); // PC + 4 -> PR, Rm -> PC, (Delayed branch)
    OE("0000000000001011", &core::ins_RTS, "rts"); // PR -> PC, Delayed branch
    OE("0000000000101000", &core::ins_CLRMAC, "clrmac"); // 0 -> MACH, 0 -> MACL
    OE("0000000001001000", &core::ins_CLRS, "clrs"); // 0 -> S
    OE("0000000000001000", &core::ins_CLRT, "clrt"); // 0 -> T
    OE("0100mmmm00001110", &core::ins_LDCSR, "ldc Rm,SR"); // Rm -> SR
    OE("0100mmmm00000111", &core::ins_LDCMSR, "ldc.l @Rm+,SR"); // (Rm) -> SR, Rm+4 -> Rm
    OE("0100mmmm00011110", &core::ins_LDCGBR, "ldc Rm,GBR"); // Rm -> GBR
    OE("0100mmmm00010111", &core::ins_LDCMGBR, "ldc.l @Rm+,GBR"); // (Rm) -> GBR, Rm+4 -> Rm
    OE("0100mmmm00101110", &core::ins_LDCVBR, "ldc Rm,VBR"); // Rm -> VBR
    OE("0100mmmm00100111", &core::ins_LDCMVBR, "ldc.l @Rm+,VBR"); // (Rm) -> VBR, Rm+4 -> Rm
    OE("0100mmmm00111110", &core::ins_LDCSSR, "ldc Rm,SSR"); // Rm -> SSR
    OE("0100mmmm00110111", &core::ins_LDCMSSR, "ldc.l @Rm+,SSR"); // (Rm) -> SSR, Rm+4 -> Rm
    OE("0100mmmm01001110", &core::ins_LDCSPC, "ldc Rm,SPC"); // Rm -> SPC
    OE("0100mmmm01000111", &core::ins_LDCMSPC, "ldc.l @Rm+,SPC"); // (Rm) -> SPC, Rm+4 -> Rm
    OE("0100mmmm11111010", &core::ins_LDCDBR, "ldc Rm,DBR"); // Rm -> DBR
    OE("0100mmmm11110110", &core::ins_LDCMDBR, "ldc.l @Rm+,DBR"); // (Rm) -> DBR, Rm+4 -> Rm
    OE("0100mmmm1nnn1110", &core::ins_LDCRn_BANK, "ldc Rm,Rn_BANK"); // Rm -> Rn_BANK (n = 0-7)
    OE("0100mmmm1nnn0111", &core::ins_LDCMRn_BANK, "ldc.l @Rm+,Rn_BANK"); // (Rm) -> Rn_BANK, Rm+4 -> Rm
    OE("0100mmmm00001010", &core::ins_LDSMACH, "lds Rm,MACH"); // Rm -> MACH
    OE("0100mmmm00000110", &core::ins_LDSMMACH, "lds.l @Rm+,MACH"); // (Rm) -> MACH, Rm+4 -> Rm
    OE("0100mmmm00011010", &core::ins_LDSMACL, "lds Rm,MACL"); // Rm -> MACL
    OE("0100mmmm00010110", &core::ins_LDSMMACL, "lds.l @Rm+,MACL"); // (Rm) -> MACL, Rm+4 -> Rm
    OE("0100mmmm00101010", &core::ins_LDSPR, "lds Rm,PR"); // Rm -> PR
    OE("0100mmmm00100110", &core::ins_LDSMPR, "lds.l @Rm+,PR"); // (Rm) -> PR, Rm+4 -> Rm
    OE("0000000000111000", &core::ins_LDTLB, "ldtlb"); // PTEH/PTEL -> TLB
    OE("0000nnnn11000011", &core::ins_MOVCAL, "movca.l R0,@Rn"); // R0 -> (Rn) (without fetching cache block)
    OE("0000000000001001", &core::ins_NOP, "nop"); // No operation
    OE("0000000000000000", &core::ins_NOP, "nop0"); // 0x0000 acts as NOP on real SH4; MS's WinCE compiler emits it in delay slots
    OE("0000nnnn10010011", &core::ins_OCBI, "ocbi @Rn"); // Invalidate operand cache block
    OE("0000nnnn10100011", &core::ins_OCBP, "ocbp @Rn"); // Write back and invalidate operand cache block
    OE("0000nnnn10110011", &core::ins_OCBWB, "ocbwb @Rn"); // Write back operand cache block
    OE("0000nnnn10000011", &core::ins_PREF, "pref @Rn"); // (Rn) -> operand cache
    OE("0000000000101011", &core::ins_RTE, "rte"); // Delayed branch, SH1*,SH2*: stack area -> PC/SR, SH3*,SH4*: SSR/SPC -> SR/PC
    OE("0000000001011000", &core::ins_SETS, "sets"); // 1 -> S
    OE("0000000000011000", &core::ins_SETT, "sett"); // 1 -> T
    OE("0000000000011011", &core::ins_SLEEP, "sleep"); // Sleep or standby
    OE("0000nnnn00000010", &core::ins_STCSR, "stc SR,Rn"); // SR -> Rn
    OE("0100nnnn00000011", &core::ins_STCMSR, "stc.l SR,@-Rn"); // Rn-4 -> Rn, SR -> (Rn)
    OE("0000nnnn00010010", &core::ins_STCGBR, "stc GBR,Rn"); // GBR -> Rn
    OE("0100nnnn00010011", &core::ins_STCMGBR, "stc.l GBR,@-Rn"); // Rn-4 -> Rn, GBR -> (Rn)
    OE("0000nnnn00100010", &core::ins_STCVBR, "stc VBR,Rn"); // VBR -> Rn
    OE("0100nnnn00100011", &core::ins_STCMVBR, "stc.l VBR,@-Rn"); // Rn-4 -> Rn, VBR -> (Rn)
    OE("0000nnnn00111010", &core::ins_STCSGR, "stc SGR,Rn"); // SGR -> Rn
    OE("0100nnnn00110010", &core::ins_STCMSGR, "stc.l SGR,@-Rn"); // Rn-4 -> Rn, SGR -> (Rn)
    OE("0000nnnn00110010", &core::ins_STCSSR, "stc SSR,Rn"); // SSR -> Rn
    OE("0100nnnn00110011", &core::ins_STCMSSR, "stc.l SSR,@-Rn"); // Rn-4 -> Rn, SSR -> (Rn)
    OE("0000nnnn01000010", &core::ins_STCSPC, "stc SPC,Rn"); // SPC -> Rn
    OE("0100nnnn01000011", &core::ins_STCMSPC, "stc.l SPC,@-Rn"); // Rn-4 -> Rn, SPC -> (Rn)
    OE("0000nnnn11111010", &core::ins_STCDBR, "stc DBR,Rn"); // DBR -> Rn
    OE("0100nnnn11110010", &core::ins_STCMDBR, "stc.l DBR,@-Rn"); // Rn-4 -> Rn, DBR -> (Rn)
    OE("0000nnnn1mmm0010", &core::ins_STCRm_BANK, "stc Rm_BANK,Rn"); // Rm_BANK -> Rn (m = 0-7)
    OE("0100nnnn1mmm0011", &core::ins_STCMRm_BANK, "stc.l Rm_BANK,@-Rn"); // Rn-4 -> Rn, Rm_BANK -> (Rn) (m = 0-7)
    OE("0000nnnn00001010", &core::ins_STSMACH, "sts MACH,Rn"); // MACH -> Rn
    OE("0100nnnn00000010", &core::ins_STSMMACH, "sts.l MACH,@-Rn"); // Rn-4 -> Rn, MACH -> (Rn)
    OE("0000nnnn00011010", &core::ins_STSMACL, "sts MACL,Rn"); // MACL -> Rn
    OE("0100nnnn00010010", &core::ins_STSMMACL, "sts.l MACL,@-Rn"); // Rn-4 -> Rn, MACL -> (Rn)
    OE("0000nnnn00101010", &core::ins_STSPR, "sts PR,Rn"); // PR -> Rn
    OE("0100nnnn00100010", &core::ins_STSMPR, "sts.l PR,@-Rn"); // Rn-4 -> Rn, PR -> (Rn)
    OE("11000011iiiiiiii", &core::ins_TRAPA, "trapa #imm"); // SH1*,SH2*: PC/SR -> stack area, (imm*4 + VBR) -> PC, SH3*,SH4*: PC/SR -> SPC/SSR, imm*4 -> TRA, 0x160 -> EXPEVT, VBR + 0x0100 -> PC
    OE("1111nnnnmmmm1100", &core::ins_FMOV, "fmov FRm,FRn"); // FRm -> FRn
    OE("1111nnnnmmmm1000", &core::ins_FMOV_LOAD, "fmov.s @Rm,FRn"); // (Rm) -> FRn
    OE("1111nnnnmmmm1010", &core::ins_FMOV_STORE, "fmov.s FRm,@Rn"); // FRm -> (Rn)
    OE("1111nnnnmmmm1001", &core::ins_FMOV_RESTORE, "fmov.s @Rm+,FRn"); // (Rm) -> FRn, Rm+4 -> Rm
    OE("1111nnnnmmmm1011", &core::ins_FMOV_SAVE, "fmov.s FRm,@-Rn"); // Rn-4 -> Rn, FRm -> (Rn)
    OE("1111nnnnmmmm0110", &core::ins_FMOV_INDEX_LOAD, "fmov.s @(R0,Rm),FRn"); // (R0 + Rm) -> FRn
    OE("1111nnnnmmmm0111", &core::ins_FMOV_INDEX_STORE, "fmov.s FRm,@(R0,Rn)"); // FRm -> (R0 + Rn)
    OE("1111nnnn10001101", &core::ins_FLDI0, "fldi0 FRn"); // 0x00000000 -> FRn
    OE("1111nnnn10011101", &core::ins_FLDI1, "fldi1 FRn"); // 0x3F800000 -> FRn
    OE("1111mmmm00011101", &core::ins_FLDS, "flds FRm,FPUL"); // FRm -> FPUL
    OE("1111nnnn00001101", &core::ins_FSTS, "fsts FPUL,FRn"); // FPUL -> FRn
    OE("1111nnnn01011101", &core::ins_FABS, "fabs FRn"); // FRn & 0x7FFFFFFF -> FRn
    OE("1111nnnn01001101", &core::ins_FNEG, "fneg FRn"); // FRn ^ 0x80000000 -> FRn
    OE("1111nnnnmmmm0000", &core::ins_FADD, "fadd FRm,FRn"); // FRn + FRm -> FRn
    OE("1111nnnnmmmm0001", &core::ins_FSUB, "fsub FRm,FRn"); // FRn - FRm -> FRn
    OE("1111nnnnmmmm0010", &core::ins_FMUL, "fmul FRm,FRn"); // FRn * FRm -> FRn
    OE("1111nnnnmmmm1110", &core::ins_FMAC, "fmac FR0,FRm,FRn"); // FR0 * FRm + FRn -> FRn
    OE("1111nnnnmmmm0011", &core::ins_FDIV, "fdiv FRm,FRn"); // FRn / FRm -> FRn
    OE("1111nnnn01101101", &core::ins_FSQRT, "fsqrt FRn"); // sqrt (FRn) -> FRn
    OE("1111nnnnmmmm0100", &core::ins_FCMP_EQ, "fcmp/eq FRm,FRn"); // If FRn = FRm: 1 -> T, Else: 0 -> T
    OE("1111nnnnmmmm0101", &core::ins_FCMP_GT, "fcmp/gt FRm,FRn"); // If FRn > FRm: 1 -> T, Else: 0 -> T
    OE("1111nnnn00101101", &core::ins_FLOAT_single, "float FPUL,FRn"); // (float)FPUL -> FRn
    OE("1111mmmm00111101", &core::ins_FTRC_single, "ftrc FRm,FPUL"); // (long)FRm -> FPUL
    OE("1111nnmm11101101", &core::ins_FIPR, "fipr FVm,FVn"); // inner_product (FVm, FVn) -> FR[n+3]
    OE("1111nn0111111101", &core::ins_FTRV, "ftrv XMTRX,FVn"); // transform_vector (XMTRX, FVn) -> FVn
    OE("1111mmm010111101", &core::ins_FCNVDS, "fcnvds DRm,FPUL"); // double_to_float (DRm) -> FPUL
    OE("1111nnn010101101", &core::ins_FCNVSD, "fcnvsd FPUL,DRn"); // float_to_double (FPUL) -> DRn
    OE("0100mmmm01101010", &core::ins_LDSFPSCR, "lds Rm,FPSCR"); // Rm -> FPSCR
    OE("0000nnnn01101010", &core::ins_STSFPSCR, "sts FPSCR,Rn"); // FPSCR -> Rn
    OE("0100mmmm01100110", &core::ins_LDSMFPSCR, "lds.l @Rm+,FPSCR"); // (Rm) -> FPSCR, Rm+4 -> Rm
    OE("0100nnnn01100010", &core::ins_STSMFPSCR, "sts.l FPSCR,@-Rn"); // Rn-4 -> Rn, FPSCR -> (Rn)
    OE("0100mmmm01011010", &core::ins_LDSFPUL, "lds Rm,FPUL"); // Rm -> FPUL
    OE("0000nnnn01011010", &core::ins_STSFPUL, "sts FPUL,Rn"); // FPUL -> Rn
    OE("0100mmmm01010110", &core::ins_LDSMFPUL, "lds.l @Rm+,FPUL"); // (Rm) -> FPUL, Rm+4 -> Rm
    OE("0100nnnn01010010", &core::ins_STSMFPUL, "sts.l FPUL,@-Rn"); // Rn-4 -> Rn, FPUL -> (Rn)
    OE("1111101111111101", &core::ins_FRCHG, "frchg"); // If FPSCR.PR = 0: ~FPSCR.FR -> FPSCR.FR, Else: Undefined Operation
    OE("1111001111111101", &core::ins_FSCHG, "fschg"); // If FPSCR.PR = 0: ~FPSCR.SZ -> FPSCR.SZ, Else: Undefined Operation
    // fsrra and fsca are special to this particlar sh4 IIRC
    OE("1111nnnn01111101", &core::ins_FSRRA, "fsrra");
    OE("1111nnn011111101", &core::ins_FSCA, "fsca");

    // Now copy all SZ=0 PR=0 instructions to SZ=0 PR=1, SZ=1 PR=0, and SZ=1 PR=1
    for (u32 szpr = 1; szpr < 4; szpr++) {
    copy_decoded_slice(szpr, 0, MMU);
    }

    // do PR=0 SZ=1, copy to PR=1 SZ=1
    OEo("1111nnn0mmm01100", &core::ins_FMOV_DR, "fmov DRm,DRn", 1, 0); // DRm -> DRn
    OEo("1111nnn1mmm01100", &core::ins_FMOV_DRXD, "fmov DRm,XDn", 1, 0); // DRm -> XDn
    OEo("1111nnn0mmm11100", &core::ins_FMOV_XDDR, "fmov XDm,DRn", 1, 0); // XDm -> DRn
    OEo("1111nnn1mmm11100", &core::ins_FMOV_XDXD, "fmov XDm,XDn", 1, 0); // XDm -> XDn
    OEo("1111nnn0mmmm1000", &core::ins_FMOV_LOAD_DR, "fmov.d @Rm,DRn", 1, 0); // (Rm) -> DRn
    OEo("1111nnn1mmmm1000", &core::ins_FMOV_LOAD_XD, "fmov.d @Rm,XDn", 1, 0); // (Rm) -> XDn
    OEo("1111nnnnmmm01010", &core::ins_FMOV_STORE_DR, "fmov.d DRm,@Rn", 1, 0); // DRm -> (Rn)
    OEo("1111nnnnmmm11010", &core::ins_FMOV_STORE_XD, "fmov.d XDm,@Rn", 1, 0); // XDm -> (Rn)
    OEo("1111nnn0mmmm1001", &core::ins_FMOV_RESTORE_DR, "fmov.d @Rm+,DRn", 1, 0); // (Rm) -> DRn, Rm + 8 -> Rm
    OEo("1111nnn1mmmm1001", &core::ins_FMOV_RESTORE_XD, "fmov.d @Rm+,XDn", 1, 0); // (Rm) -> XDn, Rm+8 -> Rm
    OEo("1111nnnnmmm01011", &core::ins_FMOV_SAVE_DR, "fmov.d DRm,@-Rn", 1, 0); // Rn-8 -> Rn, DRm -> (Rn)
    OEo("1111nnnnmmm11011", &core::ins_FMOV_SAVE_XD, "fmov.d XDm,@-Rn", 1, 0); // Rn-8 -> Rn, (Rn) -> XDm
    OEo("1111nnn0mmmm0110", &core::ins_FMOV_INDEX_LOAD_DR, "fmov.d @(R0,Rm),DRn", 1, 0); // (R0 + Rm) -> DRn
    OEo("1111nnn1mmmm0110", &core::ins_FMOV_INDEX_LOAD_XD, "fmov.d @(R0,Rm),XDn", 1, 0); // (R0 + Rm) -> XDn
    OEo("1111nnnnmmm00111", &core::ins_FMOV_INDEX_STORE_DR, "fmov.d DRm,@(R0,Rn)", 1, 0); // DRm -> (R0 + Rn)
    OEo("1111nnnnmmm10111", &core::ins_FMOV_INDEX_STORE_XD, "fmov.d XDm,@(R0,Rn)", 1, 0); // XDm -> (R0 + Rn)

    // do PR=1 SZ=0, copy to PR=1 SZ=1
    OEo("1111nnn001011101", &core::ins_FABSDR, "fabs DRn", 0, 1); // DRn & 0x7FFFFFFFFFFFFFFF -> DRn
    OEo("1111nnn001001101", &core::ins_FNEGDR, "fneg DRn", 0, 1); // DRn ^ 0x8000000000000000 -> DRn
    OEo("1111nnn0mmm00000", &core::ins_FADDDR, "fadd DRm,DRn", 0, 1); // DRn + DRm -> DRn
    OEo("1111nnn0mmm00001", &core::ins_FSUBDR, "fsub DRm,DRn", 0, 1); // DRn - DRm -> DRn
    OEo("1111nnn0mmm00010", &core::ins_FMULDR, "fmul DRm,DRn", 0, 1); // DRn * DRm -> DRn
    OEo("1111nnn0mmm00011", &core::ins_FDIVDR, "fdiv DRm,DRn", 0, 1); // DRn / DRm -> DRn
    OEo("1111nnn001101101", &core::ins_FSQRTDR, "fsqrt DRn", 0, 1); // sqrt (DRn) -> DRn
    OEo("1111nnn0mmm00100", &core::ins_FCMP_EQDR, "fcmp/eq DRm,DRn", 0, 1); // If DRn = DRm: 1 -> T, Else: 0 -> T
    OEo("1111nnn0mmm00101", &core::ins_FCMP_GTDR, "fcmp/gt DRm,DRn", 0, 1); // If DRn > DRm: 1 -> T, Else: 0 -> T
    OEo("1111nnn000101101", &core::ins_FLOAT_double, "float FPUL,DRn", 0, 1); // (double)FPUL -> DRn
    OEo("1111mmm000111101", &core::ins_FTRC_double, "ftrc DRm,FPUL", 0, 1); // (long)DRm -> FPUL

    if (s_sh4_hw_undef_map) {
        // 0x4X36 = lds.l @Rm+,SGR: undocumented but real, lds selector 3. Real DC: reads a
        // longword through Rm, post-increments Rm by 4, and writes the value to SGR, normally
        // exception-only. Selectors 4/7, 0x4X46/0x4X76, are true NOPs: no read, no increment.
        OE("0100mmmm00110110", &core::ins_LDSMSGR, "lds.l @Rm+,SGR");
    }

    // Real DC decode map: silicon NOPs almost all undefined encodings, traps only a small
    // structured set, and its lax reserved-bit decoding makes 0x0N0b/0x0N2b, n!=0, alias RTS/RTE.
#define SH4_ASSIGN_INS(INS) do {                                              \
        DEC[0][0][szpr][i].exec = &core::INS<false,false,false,MMU>;          \
        DEC[0][1][szpr][i].exec = &core::INS<false,true,false,MMU>;           \
        DEC[1][0][szpr][i].exec = &core::INS<true,false,false,MMU>;           \
        DEC[1][1][szpr][i].exec = &core::INS<true,true,false,MMU>;            \
        CHN[szpr][i].exec = &core::INS<true,false,true,MMU>;            \
    } while (0)
    u32 unencoded = 0;
    for (u32 szpr = 0; szpr < 4; szpr++) {
        for (u32 i = 0; i < 65536; i++) {
            if (!DEC[0][0][szpr][i].exec) {
                const char *label;
                if (s_sh4_hw_undef_map && (i & 0xF0FFu) == 0x000Bu) {
                    SH4_ASSIGN_INS(ins_RTS);
                    label = "rts(n)";
                } else if (s_sh4_hw_undef_map && (i & 0xF0FFu) == 0x002Bu) {
                    SH4_ASSIGN_INS(ins_RTE);
                    label = "rte(n)";
                } else if (s_sh4_hw_undef_map && !sh4_hw_undef_traps(i)) {
                    SH4_ASSIGN_INS(ins_NOP);
                    label = "undef-nop";
                } else {
                    SH4_ASSIGN_INS(ins_EMPTY);
                    label = "UNKNOWN OPCODE";
                }
                snprintf(disassembled[szpr][i], 30, "%s %04x", label, i);
                snprintf(mnemonic[szpr][i], 30, "%s %04x", label, i);
                unencoded++;
            }
        }
    }
#undef SH4_ASSIGN_INS
}

void core::do_sh4_decode() {
    static bool decode_done = false;
    if (decode_done) {
        printf("\nDUPLICATE DECODE DO!?");
        return;
    }
    generate_fsca_table();
    sh4_timing_build();
    decode_done = true;
    decode_fill<false>();
}

void core::ensure_mmu_decode() {
    static bool mmu_decode_done = false;
    if (mmu_decode_done) return;
    mmu_decode_done = true;
    decode_fill<true>();
    accumulate_slice_sens(decoded_chain_mmu);
}

void core::set_hw_undef_map(bool on) {
    if (s_sh4_hw_undef_map == on) return;
    s_sh4_hw_undef_map = on;
    decode_fill<false>();
    decode_fill<true>();
    accumulate_slice_sens(decoded_chain_mmu);
    jit_flush_pending.store(true, std::memory_order_relaxed);
}
}
