#include <cstdarg>
#include <cstdio>
#include <cstring>

#include "x86_disassembler.h"

namespace X86 {
namespace {

// SDM opcode-map notation: the letter says where an operand is encoded and the suffix gives its
// size; v: the operand size; z: a 16- or 32-bit immediate; x: 128 bits.
enum opnd : u8 {
    nil,
    Eb, Ew, Ed, Ev,
    Evw, // r/m16 whose register form is written at the operand size (MOV Sreg, SLDT, LAR, ...)
    Ewd, // r32 or m16 (PINSRW)
    Gb, Gw, Gd, Gv,
    M, Mb, Md, Mq, Mx,
    Mp, // far pointer m16:16 or m16:32 (LDS and relatives)
    Fp, // the same pointer as the target of a far CALL or JMP
    Ma, // BOUND's pair of limits
    Ms, // the 6-byte pseudo-descriptor of SGDT and relatives
    Rd, // r/m as a 32-bit register whatever mod says (MOV to and from CRn, DRn, TRn)
    Cd, Dd, Td, Sw,
    Pq, Qd, Qq, Nq, // MMX register from reg; MMX register or memory from r/m; MMX register from r/m
    Vx, Wd, Wq, Wx, Ux, // XMM register from reg; XMM register or memory from r/m; XMM register from r/m
    Ib, Iw, Iz,
    Ibs, // imm8 sign-extended to the operand size
    One, // the constant 1 of the shift-by-one forms
    Jb, Jz, Ap, Ob, Ov,
    Xs, Ys, // string source DS:[eSI] and destination ES:[eDI], sized by the opcode's low bit
    Acc, // AL, or eAX when the opcode's low bit is set
    AL, CL, DX, eAX,
    Zb, Zv, // general register in the opcode's low three bits
    sES, sCS, sSS, sDS, sFS, sGS,
};

constexpr bool uses_modrm(opnd o) { return o >= Eb && o <= Ux; }
constexpr bool memory_only(opnd o) { return o >= M && o <= Ms; }
constexpr bool register_only(opnd o) { return o == Nq || o == Ux; }

enum msize : u8 { MS_none, MS_byte, MS_word, MS_dword, MS_fword, MS_qword, MS_tbyte, MS_xmm };

const char *const size_names[] = {
    "", "byte ptr ", "word ptr ", "dword ptr ", "fword ptr ", "qword ptr ", "tbyte ptr ", "xmmword ptr ",
};
const char *const reg8[8] = {"al", "cl", "dl", "bl", "ah", "ch", "dh", "bh"};
const char *const reg16[8] = {"ax", "cx", "dx", "bx", "sp", "bp", "si", "di"};
const char *const reg32[8] = {"eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"};
const char *const sregs[6] = {"es", "cs", "ss", "ds", "fs", "gs"};
const char *const mem16[8] = {"bx+si", "bx+di", "bp+si", "bp+di", "si", "di", "bp", "bx"};
const char *const conditions[16] = {
    "o", "no", "b", "ae", "e", "ne", "be", "a", "s", "ns", "p", "np", "l", "ge", "le", "g",
};

struct opinfo {
    const char *name{};
    opnd a{}, b{}, c{};
    const opinfo *group{}; // the ModR/M reg field selects one of these eight
};

constexpr opinfo grp1[8] = {{"add"}, {"or"}, {"adc"}, {"sbb"}, {"and"}, {"sub"}, {"xor"}, {"cmp"}};
constexpr opinfo grp1a[8] = {{"pop"}};
// /6 is an undocumented duplicate of SHL that IA-32 parts execute.
constexpr opinfo grp2[8] = {{"rol"}, {"ror"}, {"rcl"}, {"rcr"}, {"shl"}, {"shr"}, {"sal"}, {"sar"}};
// /1 is an undocumented duplicate of TEST.
constexpr opinfo grp3b[8] = {{"test", Eb, Ib}, {"test", Eb, Ib}, {"not", Eb}, {"neg", Eb},
                             {"mul", Eb}, {"imul", Eb}, {"div", Eb}, {"idiv", Eb}};
constexpr opinfo grp3v[8] = {{"test", Ev, Iz}, {"test", Ev, Iz}, {"not", Ev}, {"neg", Ev},
                             {"mul", Ev}, {"imul", Ev}, {"div", Ev}, {"idiv", Ev}};
constexpr opinfo grp4[8] = {{"inc", Eb}, {"dec", Eb}};
constexpr opinfo grp5[8] = {{"inc", Ev}, {"dec", Ev}, {"call", Ev}, {"call", Fp},
                            {"jmp", Ev}, {"jmp", Fp}, {"push", Ev}};
constexpr opinfo grp11[8] = {{"mov"}};
// Before the 286, group 5 /7 is a second PUSH rather than #UD.
constexpr opinfo grp5_pre286[8] = {{"inc", Ev}, {"dec", Ev}, {"call", Ev}, {"call", Fp},
                                   {"jmp", Ev}, {"jmp", Fp}, {"push", Ev}, {"push", Ev}};
constexpr opinfo ff_pre286{nullptr, nil, nil, nil, grp5_pre286};

#define ALU(n) {n, Eb, Gb}, {n, Ev, Gv}, {n, Gb, Eb}, {n, Gv, Ev}, {n, AL, Ib}, {n, eAX, Iz}
#define X8(...) {__VA_ARGS__}, {__VA_ARGS__}, {__VA_ARGS__}, {__VA_ARGS__}, \
                {__VA_ARGS__}, {__VA_ARGS__}, {__VA_ARGS__}, {__VA_ARGS__}

constexpr opinfo one_byte[] = {
    /* 00 */ ALU("add"), {"push", sES}, {"pop", sES},
    /* 08 */ ALU("or"), {"push", sCS}, {},
    /* 10 */ ALU("adc"), {"push", sSS}, {"pop", sSS},
    /* 18 */ ALU("sbb"), {"push", sDS}, {"pop", sDS},
    /* 20 */ ALU("and"), {}, {"daa"},
    /* 28 */ ALU("sub"), {}, {"das"},
    /* 30 */ ALU("xor"), {}, {"aaa"},
    /* 38 */ ALU("cmp"), {}, {"aas"},
    /* 40 */ X8("inc", Zv),
    /* 48 */ X8("dec", Zv),
    /* 50 */ X8("push", Zv),
    /* 58 */ X8("pop", Zv),
    /* 60 */ {"pusha|pushad"}, {"popa|popad"}, {"bound", Gv, Ma}, {"arpl", Ew, Gw}, {}, {}, {}, {},
    /* 68 */ {"push", Iz}, {"imul", Gv, Ev, Iz}, {"push", Ibs}, {"imul", Gv, Ev, Ibs}, {}, {}, {}, {},
    /* 70 */ {}, {}, {}, {}, {}, {}, {}, {},
    /* 78 */ {}, {}, {}, {}, {}, {}, {}, {},
    /* 80 */ {nullptr, Eb, Ib, nil, grp1}, {nullptr, Ev, Iz, nil, grp1},
             {nullptr, Eb, Ib, nil, grp1}, {nullptr, Ev, Ibs, nil, grp1},
             {"test", Eb, Gb}, {"test", Ev, Gv}, {"xchg", Eb, Gb}, {"xchg", Ev, Gv},
    /* 88 */ {"mov", Eb, Gb}, {"mov", Ev, Gv}, {"mov", Gb, Eb}, {"mov", Gv, Ev},
             {"mov", Evw, Sw}, {"lea", Gv, M}, {"mov", Sw, Evw}, {nullptr, Ev, nil, nil, grp1a},
    /* 90 */ {}, {"xchg", Zv, eAX}, {"xchg", Zv, eAX}, {"xchg", Zv, eAX},
             {"xchg", Zv, eAX}, {"xchg", Zv, eAX}, {"xchg", Zv, eAX}, {"xchg", Zv, eAX},
    /* 98 */ {"cbw|cwde"}, {"cwd|cdq"}, {"call", Ap}, {"fwait"},
             {"pushf|pushfd"}, {"popf|popfd"}, {"sahf"}, {"lahf"},
    /* A0 */ {"mov", AL, Ob}, {"mov", eAX, Ov}, {"mov", Ob, AL}, {"mov", Ov, eAX}, {}, {}, {}, {},
    /* A8 */ {"test", AL, Ib}, {"test", eAX, Iz}, {}, {}, {}, {}, {}, {},
    /* B0 */ X8("mov", Zb, Ib),
    /* B8 */ X8("mov", Zv, Iz),
    /* C0 */ {nullptr, Eb, Ib, nil, grp2}, {nullptr, Ev, Ib, nil, grp2}, {"ret", Iw}, {"ret"},
             {"les", Gv, Mp}, {"lds", Gv, Mp}, {nullptr, Eb, Ib, nil, grp11}, {nullptr, Ev, Iz, nil, grp11},
    /* C8 */ {"enter", Iw, Ib}, {"leave"}, {"retf", Iw}, {"retf"},
             {"int3"}, {"int", Ib}, {"into"}, {"iret|iretd"},
    /* D0 */ {nullptr, Eb, One, nil, grp2}, {nullptr, Ev, One, nil, grp2},
             {nullptr, Eb, CL, nil, grp2}, {nullptr, Ev, CL, nil, grp2}, {}, {}, {"salc"}, {},
    /* D8 */ {}, {}, {}, {}, {}, {}, {}, {},
    /* E0 */ {"loopne", Jb}, {"loope", Jb}, {"loop", Jb}, {},
             {"in", AL, Ib}, {"in", eAX, Ib}, {"out", Ib, AL}, {"out", Ib, eAX},
    /* E8 */ {"call", Jz}, {"jmp", Jz}, {"jmp", Ap}, {"jmp", Jb},
             {"in", AL, DX}, {"in", eAX, DX}, {"out", DX, AL}, {"out", DX, eAX},
    /* F0 */ {}, {"int1"}, {}, {}, {"hlt"}, {"cmc"},
             {nullptr, Eb, nil, nil, grp3b}, {nullptr, Ev, nil, nil, grp3v},
    /* F8 */ {"clc"}, {"stc"}, {"cli"}, {"sti"}, {"cld"}, {"std"},
             {nullptr, Eb, nil, nil, grp4}, {nullptr, nil, nil, nil, grp5},
};

#undef ALU
#undef X8

// The mandatory prefix that selects a SIMD form: the last F2/F3, else 66, else none.
enum : u8 { ANY = 1 };
enum rm_rule : u8 { RM_any, RM_reg, RM_raw };

struct form0f {
    u8 op;
    u8 pfx;
    const char *name;
    opnd a{}, b{}, c{};
    i8 reg{-1};
    rm_rule rm{RM_any};
};

#define MMX(op, n) {op, 0x00, n, Pq, Qq}, {op, 0x66, n, Vx, Wx}
#define PACKED(op, n) {op, 0x00, n "ps", Vx, Wx}, {op, 0x66, n "pd", Vx, Wx}
#define ARITH(op, n) PACKED(op, n), {op, 0xF3, n "ss", Vx, Wd}, {op, 0xF2, n "sd", Vx, Wq}
#define SHIFT_IMM(op, n, r) {op, 0x00, n, Nq, Ib, nil, r}, {op, 0x66, n, Ux, Ib, nil, r}

constexpr form0f forms_0f[] = {
    {0x00, ANY, "sldt", Evw, nil, nil, 0}, {0x00, ANY, "str", Evw, nil, nil, 1},
    {0x00, ANY, "lldt", Ew, nil, nil, 2}, {0x00, ANY, "ltr", Ew, nil, nil, 3},
    {0x00, ANY, "verr", Ew, nil, nil, 4}, {0x00, ANY, "verw", Ew, nil, nil, 5},
    {0x01, ANY, "sgdt", Ms, nil, nil, 0}, {0x01, ANY, "sidt", Ms, nil, nil, 1},
    {0x01, ANY, "lgdt", Ms, nil, nil, 2}, {0x01, ANY, "lidt", Ms, nil, nil, 3},
    {0x01, ANY, "smsw", Evw, nil, nil, 4}, {0x01, ANY, "lmsw", Ew, nil, nil, 6},
    {0x01, ANY, "invlpg", Mb, nil, nil, 7},
    {0x02, ANY, "lar", Gv, Evw}, {0x03, ANY, "lsl", Gv, Evw},
    {0x06, ANY, "clts"}, {0x08, ANY, "invd"}, {0x09, ANY, "wbinvd"}, {0x0B, ANY, "ud2"},
    {0x10, 0x00, "movups", Vx, Wx}, {0x10, 0x66, "movupd", Vx, Wx},
    {0x10, 0xF3, "movss", Vx, Wd}, {0x10, 0xF2, "movsd", Vx, Wq},
    {0x11, 0x00, "movups", Wx, Vx}, {0x11, 0x66, "movupd", Wx, Vx},
    {0x11, 0xF3, "movss", Wd, Vx}, {0x11, 0xF2, "movsd", Wq, Vx},
    {0x12, 0x00, "movlps", Vx, Mq}, {0x12, 0x00, "movhlps", Vx, Ux}, {0x12, 0x66, "movlpd", Vx, Mq},
    {0x12, 0xF3, "movsldup", Vx, Wx}, {0x12, 0xF2, "movddup", Vx, Wq},
    {0x13, 0x00, "movlps", Mq, Vx}, {0x13, 0x66, "movlpd", Mq, Vx},
    PACKED(0x14, "unpckl"), PACKED(0x15, "unpckh"),
    {0x16, 0x00, "movhps", Vx, Mq}, {0x16, 0x00, "movlhps", Vx, Ux}, {0x16, 0x66, "movhpd", Vx, Mq},
    {0x16, 0xF3, "movshdup", Vx, Wx},
    {0x17, 0x00, "movhps", Mq, Vx}, {0x17, 0x66, "movhpd", Mq, Vx},
    // The hint space: PREFETCHh, and NOPs for everything else (P6 onward).
    {0x18, ANY, "prefetchnta", Mb, nil, nil, 0}, {0x18, ANY, "prefetcht0", Mb, nil, nil, 1},
    {0x18, ANY, "prefetcht1", Mb, nil, nil, 2}, {0x18, ANY, "prefetcht2", Mb, nil, nil, 3},
    {0x18, ANY, "nop", Ev}, {0x19, ANY, "nop", Ev}, {0x1A, ANY, "nop", Ev}, {0x1B, ANY, "nop", Ev},
    {0x1C, ANY, "nop", Ev}, {0x1D, ANY, "nop", Ev}, {0x1E, ANY, "nop", Ev}, {0x1F, ANY, "nop", Ev},
    {0x20, ANY, "mov", Rd, Cd, nil, -1, RM_raw}, {0x21, ANY, "mov", Rd, Dd, nil, -1, RM_raw},
    {0x22, ANY, "mov", Cd, Rd, nil, -1, RM_raw}, {0x23, ANY, "mov", Dd, Rd, nil, -1, RM_raw},
    {0x24, ANY, "mov", Rd, Td, nil, -1, RM_raw}, {0x26, ANY, "mov", Td, Rd, nil, -1, RM_raw},
    {0x28, 0x00, "movaps", Vx, Wx}, {0x28, 0x66, "movapd", Vx, Wx},
    {0x29, 0x00, "movaps", Wx, Vx}, {0x29, 0x66, "movapd", Wx, Vx},
    {0x2A, 0x00, "cvtpi2ps", Vx, Qq}, {0x2A, 0x66, "cvtpi2pd", Vx, Qq},
    {0x2A, 0xF3, "cvtsi2ss", Vx, Ed}, {0x2A, 0xF2, "cvtsi2sd", Vx, Ed},
    {0x2B, 0x00, "movntps", Mx, Vx}, {0x2B, 0x66, "movntpd", Mx, Vx},
    {0x2C, 0x00, "cvttps2pi", Pq, Wq}, {0x2C, 0x66, "cvttpd2pi", Pq, Wx},
    {0x2C, 0xF3, "cvttss2si", Gd, Wd}, {0x2C, 0xF2, "cvttsd2si", Gd, Wq},
    {0x2D, 0x00, "cvtps2pi", Pq, Wq}, {0x2D, 0x66, "cvtpd2pi", Pq, Wx},
    {0x2D, 0xF3, "cvtss2si", Gd, Wd}, {0x2D, 0xF2, "cvtsd2si", Gd, Wq},
    {0x2E, 0x00, "ucomiss", Vx, Wd}, {0x2E, 0x66, "ucomisd", Vx, Wq},
    {0x2F, 0x00, "comiss", Vx, Wd}, {0x2F, 0x66, "comisd", Vx, Wq},
    {0x30, ANY, "wrmsr"}, {0x31, ANY, "rdtsc"}, {0x32, ANY, "rdmsr"}, {0x33, ANY, "rdpmc"},
    {0x34, ANY, "sysenter"}, {0x35, ANY, "sysexit"},
    {0x50, 0x00, "movmskps", Gd, Ux}, {0x50, 0x66, "movmskpd", Gd, Ux},
    ARITH(0x51, "sqrt"),
    {0x52, 0x00, "rsqrtps", Vx, Wx}, {0x52, 0xF3, "rsqrtss", Vx, Wd},
    {0x53, 0x00, "rcpps", Vx, Wx}, {0x53, 0xF3, "rcpss", Vx, Wd},
    PACKED(0x54, "and"), PACKED(0x55, "andn"), PACKED(0x56, "or"), PACKED(0x57, "xor"),
    ARITH(0x58, "add"), ARITH(0x59, "mul"),
    {0x5A, 0x00, "cvtps2pd", Vx, Wq}, {0x5A, 0x66, "cvtpd2ps", Vx, Wx},
    {0x5A, 0xF3, "cvtss2sd", Vx, Wd}, {0x5A, 0xF2, "cvtsd2ss", Vx, Wq},
    {0x5B, 0x00, "cvtdq2ps", Vx, Wx}, {0x5B, 0x66, "cvtps2dq", Vx, Wx}, {0x5B, 0xF3, "cvttps2dq", Vx, Wx},
    ARITH(0x5C, "sub"), ARITH(0x5D, "min"), ARITH(0x5E, "div"), ARITH(0x5F, "max"),
    // The low unpacks read only 32 bits of an MMX memory operand.
    {0x60, 0x00, "punpcklbw", Pq, Qd}, {0x60, 0x66, "punpcklbw", Vx, Wx},
    {0x61, 0x00, "punpcklwd", Pq, Qd}, {0x61, 0x66, "punpcklwd", Vx, Wx},
    {0x62, 0x00, "punpckldq", Pq, Qd}, {0x62, 0x66, "punpckldq", Vx, Wx},
    MMX(0x63, "packsswb"), MMX(0x64, "pcmpgtb"), MMX(0x65, "pcmpgtw"), MMX(0x66, "pcmpgtd"),
    MMX(0x67, "packuswb"), MMX(0x68, "punpckhbw"), MMX(0x69, "punpckhwd"), MMX(0x6A, "punpckhdq"),
    MMX(0x6B, "packssdw"),
    {0x6C, 0x66, "punpcklqdq", Vx, Wx}, {0x6D, 0x66, "punpckhqdq", Vx, Wx},
    {0x6E, 0x00, "movd", Pq, Ed}, {0x6E, 0x66, "movd", Vx, Ed},
    {0x6F, 0x00, "movq", Pq, Qq}, {0x6F, 0x66, "movdqa", Vx, Wx}, {0x6F, 0xF3, "movdqu", Vx, Wx},
    {0x70, 0x00, "pshufw", Pq, Qq, Ib}, {0x70, 0x66, "pshufd", Vx, Wx, Ib},
    {0x70, 0xF3, "pshufhw", Vx, Wx, Ib}, {0x70, 0xF2, "pshuflw", Vx, Wx, Ib},
    SHIFT_IMM(0x71, "psrlw", 2), SHIFT_IMM(0x71, "psraw", 4), SHIFT_IMM(0x71, "psllw", 6),
    SHIFT_IMM(0x72, "psrld", 2), SHIFT_IMM(0x72, "psrad", 4), SHIFT_IMM(0x72, "pslld", 6),
    SHIFT_IMM(0x73, "psrlq", 2), {0x73, 0x66, "psrldq", Ux, Ib, nil, 3},
    SHIFT_IMM(0x73, "psllq", 6), {0x73, 0x66, "pslldq", Ux, Ib, nil, 7},
    MMX(0x74, "pcmpeqb"), MMX(0x75, "pcmpeqw"), MMX(0x76, "pcmpeqd"),
    {0x77, 0x00, "emms"},
    {0x7C, 0x66, "haddpd", Vx, Wx}, {0x7C, 0xF2, "haddps", Vx, Wx},
    {0x7D, 0x66, "hsubpd", Vx, Wx}, {0x7D, 0xF2, "hsubps", Vx, Wx},
    {0x7E, 0x00, "movd", Ed, Pq}, {0x7E, 0x66, "movd", Ed, Vx}, {0x7E, 0xF3, "movq", Vx, Wq},
    {0x7F, 0x00, "movq", Qq, Pq}, {0x7F, 0x66, "movdqa", Wx, Vx}, {0x7F, 0xF3, "movdqu", Wx, Vx},
    {0xA0, ANY, "push", sFS}, {0xA1, ANY, "pop", sFS}, {0xA2, ANY, "cpuid"}, {0xA3, ANY, "bt", Ev, Gv},
    {0xA4, ANY, "shld", Ev, Gv, Ib}, {0xA5, ANY, "shld", Ev, Gv, CL},
    {0xA8, ANY, "push", sGS}, {0xA9, ANY, "pop", sGS}, {0xAA, ANY, "rsm"}, {0xAB, ANY, "bts", Ev, Gv},
    {0xAC, ANY, "shrd", Ev, Gv, Ib}, {0xAD, ANY, "shrd", Ev, Gv, CL},
    {0xAE, 0x00, "fxsave", M, nil, nil, 0}, {0xAE, 0x00, "fxrstor", M, nil, nil, 1},
    {0xAE, 0x00, "ldmxcsr", Md, nil, nil, 2}, {0xAE, 0x00, "stmxcsr", Md, nil, nil, 3},
    {0xAE, 0x00, "lfence", nil, nil, nil, 5, RM_reg}, {0xAE, 0x00, "mfence", nil, nil, nil, 6, RM_reg},
    {0xAE, 0x00, "sfence", nil, nil, nil, 7, RM_reg}, {0xAE, 0x00, "clflush", Mb, nil, nil, 7},
    {0xAF, ANY, "imul", Gv, Ev},
    {0xB0, ANY, "cmpxchg", Eb, Gb}, {0xB1, ANY, "cmpxchg", Ev, Gv}, {0xB2, ANY, "lss", Gv, Mp},
    {0xB3, ANY, "btr", Ev, Gv}, {0xB4, ANY, "lfs", Gv, Mp}, {0xB5, ANY, "lgs", Gv, Mp},
    {0xB6, ANY, "movzx", Gv, Eb}, {0xB7, ANY, "movzx", Gv, Ew},
    {0xB9, ANY, "ud1", Gv, Ev},
    {0xBA, ANY, "bt", Ev, Ib, nil, 4}, {0xBA, ANY, "bts", Ev, Ib, nil, 5},
    {0xBA, ANY, "btr", Ev, Ib, nil, 6}, {0xBA, ANY, "btc", Ev, Ib, nil, 7},
    {0xBB, ANY, "btc", Ev, Gv}, {0xBC, ANY, "bsf", Gv, Ev}, {0xBD, ANY, "bsr", Gv, Ev},
    {0xBE, ANY, "movsx", Gv, Eb}, {0xBF, ANY, "movsx", Gv, Ew},
    {0xC0, ANY, "xadd", Eb, Gb}, {0xC1, ANY, "xadd", Ev, Gv},
    {0xC2, 0x00, "cmpps", Vx, Wx, Ib}, {0xC2, 0x66, "cmppd", Vx, Wx, Ib},
    {0xC2, 0xF3, "cmpss", Vx, Wd, Ib}, {0xC2, 0xF2, "cmpsd", Vx, Wq, Ib},
    {0xC3, 0x00, "movnti", Md, Gd},
    {0xC4, 0x00, "pinsrw", Pq, Ewd, Ib}, {0xC4, 0x66, "pinsrw", Vx, Ewd, Ib},
    {0xC5, 0x00, "pextrw", Gd, Nq, Ib}, {0xC5, 0x66, "pextrw", Gd, Ux, Ib},
    {0xC6, 0x00, "shufps", Vx, Wx, Ib}, {0xC6, 0x66, "shufpd", Vx, Wx, Ib},
    {0xC7, ANY, "cmpxchg8b", Mq, nil, nil, 1},
    {0xC8, ANY, "bswap", Zv}, {0xC9, ANY, "bswap", Zv}, {0xCA, ANY, "bswap", Zv}, {0xCB, ANY, "bswap", Zv},
    {0xCC, ANY, "bswap", Zv}, {0xCD, ANY, "bswap", Zv}, {0xCE, ANY, "bswap", Zv}, {0xCF, ANY, "bswap", Zv},
    {0xD0, 0x66, "addsubpd", Vx, Wx}, {0xD0, 0xF2, "addsubps", Vx, Wx},
    MMX(0xD1, "psrlw"), MMX(0xD2, "psrld"), MMX(0xD3, "psrlq"), MMX(0xD4, "paddq"), MMX(0xD5, "pmullw"),
    {0xD6, 0x66, "movq", Wq, Vx}, {0xD6, 0xF3, "movq2dq", Vx, Nq}, {0xD6, 0xF2, "movdq2q", Pq, Ux},
    {0xD7, 0x00, "pmovmskb", Gd, Nq}, {0xD7, 0x66, "pmovmskb", Gd, Ux},
    MMX(0xD8, "psubusb"), MMX(0xD9, "psubusw"), MMX(0xDA, "pminub"), MMX(0xDB, "pand"),
    MMX(0xDC, "paddusb"), MMX(0xDD, "paddusw"), MMX(0xDE, "pmaxub"), MMX(0xDF, "pandn"),
    MMX(0xE0, "pavgb"), MMX(0xE1, "psraw"), MMX(0xE2, "psrad"), MMX(0xE3, "pavgw"),
    MMX(0xE4, "pmulhuw"), MMX(0xE5, "pmulhw"),
    {0xE6, 0x66, "cvttpd2dq", Vx, Wx}, {0xE6, 0xF3, "cvtdq2pd", Vx, Wq}, {0xE6, 0xF2, "cvtpd2dq", Vx, Wx},
    {0xE7, 0x00, "movntq", Mq, Pq}, {0xE7, 0x66, "movntdq", Mx, Vx},
    MMX(0xE8, "psubsb"), MMX(0xE9, "psubsw"), MMX(0xEA, "pminsw"), MMX(0xEB, "por"),
    MMX(0xEC, "paddsb"), MMX(0xED, "paddsw"), MMX(0xEE, "pmaxsw"), MMX(0xEF, "pxor"),
    {0xF0, 0xF2, "lddqu", Vx, Mx},
    MMX(0xF1, "psllw"), MMX(0xF2, "pslld"), MMX(0xF3, "psllq"), MMX(0xF4, "pmuludq"),
    MMX(0xF5, "pmaddwd"), MMX(0xF6, "psadbw"),
    {0xF7, 0x00, "maskmovq", Pq, Nq}, {0xF7, 0x66, "maskmovdqu", Vx, Ux},
    MMX(0xF8, "psubb"), MMX(0xF9, "psubw"), MMX(0xFA, "psubd"), MMX(0xFB, "psubq"),
    MMX(0xFC, "paddb"), MMX(0xFD, "paddw"), MMX(0xFE, "paddd"),
};

#undef MMX
#undef PACKED
#undef ARITH
#undef SHIFT_IMM

static_assert(sizeof(one_byte) / sizeof(one_byte[0]) == 256);

constexpr bool forms_0f_sorted()
{
    for (size_t i = 1; i < sizeof(forms_0f) / sizeof(forms_0f[0]); i++)
        if (forms_0f[i].op < forms_0f[i - 1].op) return false;
    return true;
}

struct x87_memory_form {
    const char *name{};
    msize size{};
};

// ESC opcode (D8-DF) by ModR/M reg.
constexpr x87_memory_form x87_memory[8][8] = {
    {{"fadd", MS_dword}, {"fmul", MS_dword}, {"fcom", MS_dword}, {"fcomp", MS_dword},
     {"fsub", MS_dword}, {"fsubr", MS_dword}, {"fdiv", MS_dword}, {"fdivr", MS_dword}},
    {{"fld", MS_dword}, {}, {"fst", MS_dword}, {"fstp", MS_dword},
     {"fldenv", MS_none}, {"fldcw", MS_word}, {"fnstenv", MS_none}, {"fnstcw", MS_word}},
    {{"fiadd", MS_dword}, {"fimul", MS_dword}, {"ficom", MS_dword}, {"ficomp", MS_dword},
     {"fisub", MS_dword}, {"fisubr", MS_dword}, {"fidiv", MS_dword}, {"fidivr", MS_dword}},
    {{"fild", MS_dword}, {"fisttp", MS_dword}, {"fist", MS_dword}, {"fistp", MS_dword},
     {}, {"fld", MS_tbyte}, {}, {"fstp", MS_tbyte}},
    {{"fadd", MS_qword}, {"fmul", MS_qword}, {"fcom", MS_qword}, {"fcomp", MS_qword},
     {"fsub", MS_qword}, {"fsubr", MS_qword}, {"fdiv", MS_qword}, {"fdivr", MS_qword}},
    {{"fld", MS_qword}, {"fisttp", MS_qword}, {"fst", MS_qword}, {"fstp", MS_qword},
     {"frstor", MS_none}, {}, {"fnsave", MS_none}, {"fnstsw", MS_word}},
    {{"fiadd", MS_word}, {"fimul", MS_word}, {"ficom", MS_word}, {"ficomp", MS_word},
     {"fisub", MS_word}, {"fisubr", MS_word}, {"fidiv", MS_word}, {"fidivr", MS_word}},
    {{"fild", MS_word}, {"fisttp", MS_word}, {"fist", MS_word}, {"fistp", MS_word},
     {"fbld", MS_tbyte}, {"fild", MS_qword}, {"fbstp", MS_tbyte}, {"fistp", MS_qword}},
};

enum x87_operands : u8 { XO_sti, XO_st0_sti, XO_sti_st0 };

struct x87_register_form {
    const char *name{};
    x87_operands operands{};
};

// Register forms by ESC opcode and ModR/M reg. The undocumented duplicates are named after the
// instruction they execute as: D9 /3 and DF /2 /3 FSTP, DC /2 FCOM, DC /3 and DE /2 FCOMP,
// DD /1 and DF /1 FXCH.
constexpr x87_register_form x87_register[8][8] = {
    {{"fadd", XO_st0_sti}, {"fmul", XO_st0_sti}, {"fcom", XO_sti}, {"fcomp", XO_sti},
     {"fsub", XO_st0_sti}, {"fsubr", XO_st0_sti}, {"fdiv", XO_st0_sti}, {"fdivr", XO_st0_sti}},
    {{"fld", XO_sti}, {"fxch", XO_sti}, {}, {"fstp", XO_sti}, {}, {}, {}, {}},
    {{"fcmovb", XO_st0_sti}, {"fcmove", XO_st0_sti}, {"fcmovbe", XO_st0_sti}, {"fcmovu", XO_st0_sti},
     {}, {}, {}, {}},
    {{"fcmovnb", XO_st0_sti}, {"fcmovne", XO_st0_sti}, {"fcmovnbe", XO_st0_sti}, {"fcmovnu", XO_st0_sti},
     {}, {"fucomi", XO_st0_sti}, {"fcomi", XO_st0_sti}, {}},
    {{"fadd", XO_sti_st0}, {"fmul", XO_sti_st0}, {"fcom", XO_sti}, {"fcomp", XO_sti},
     {"fsubr", XO_sti_st0}, {"fsub", XO_sti_st0}, {"fdivr", XO_sti_st0}, {"fdiv", XO_sti_st0}},
    {{"ffree", XO_sti}, {"fxch", XO_sti}, {"fst", XO_sti}, {"fstp", XO_sti},
     {"fucom", XO_sti}, {"fucomp", XO_sti}, {}, {}},
    {{"faddp", XO_sti_st0}, {"fmulp", XO_sti_st0}, {"fcomp", XO_sti}, {},
     {"fsubrp", XO_sti_st0}, {"fsubp", XO_sti_st0}, {"fdivrp", XO_sti_st0}, {"fdivp", XO_sti_st0}},
    {{"ffreep", XO_sti}, {"fxch", XO_sti}, {"fstp", XO_sti}, {"fstp", XO_sti},
     {}, {"fucomip", XO_st0_sti}, {"fcomip", XO_st0_sti}, {}},
};

const char *x87_special(u32 esc, u32 reg, u32 rm)
{
    static const char *const d9_e0[32] = {
        "fchs", "fabs", nullptr, nullptr, "ftst", "fxam", nullptr, nullptr,
        "fld1", "fldl2t", "fldl2e", "fldpi", "fldlg2", "fldln2", "fldz", nullptr,
        "f2xm1", "fyl2x", "fptan", "fpatan", "fxtract", "fprem1", "fdecstp", "fincstp",
        "fprem", "fyl2xp1", "fsqrt", "fsincos", "frndint", "fscale", "fsin", "fcos",
    };
    // 8087 interrupt-mask and 287 protected-mode controls; the 387 and later execute them as FNOP.
    static const char *const db_e0[8] = {
        "fneni", "fndisi", "fnclex", "fninit", "fnsetpm", nullptr, nullptr, nullptr,
    };
    switch (esc * 8 + reg) {
        case 1 * 8 + 2: return rm == 0 ? "fnop" : nullptr;
        case 1 * 8 + 4: case 1 * 8 + 5: case 1 * 8 + 6: case 1 * 8 + 7: return d9_e0[(reg - 4) * 8 + rm];
        case 2 * 8 + 5: return rm == 1 ? "fucompp" : nullptr;
        case 3 * 8 + 4: return db_e0[rm];
        case 6 * 8 + 3: return rm == 1 ? "fcompp" : nullptr;
        case 7 * 8 + 4: return rm == 0 ? "fnstsw" : nullptr;
        default: return nullptr;
    }
}

struct textbuf {
    char s[160]{};
    u32 n{};

    void add(const char *fmt, ...)
    {
        if (n + 1 >= sizeof(s)) return;
        va_list va;
        va_start(va, fmt);
        const i32 w = vsnprintf(s + n, sizeof(s) - n, fmt, va);
        va_end(va);
        if (w > 0) n = (n + static_cast<u32>(w) < sizeof(s)) ? n + static_cast<u32>(w) : sizeof(s) - 1;
    }
};

struct decoder {
    decoder(const dasm_mode &m, jsm_debug_read_trace &t, u32 ip) :
        mode(m), rt(t), eip(ip), is286(m.cpu >= v80286),
        is386(m.cpu >= v80386), code32(is386 && m.code32), o32(code32), a32(code32) {}

    void run();
    void render(jsm_string &out) const;

    const dasm_mode &mode;
    jsm_debug_read_trace &rt;
    const u32 eip;
    const bool is286, is386;
    const bool code32;
    u32 len{};

    bool o32, a32;
    bool p66{}, p67{}, lock{};
    u8 rep{};
    i32 seg{-1};
    bool o_used{}, a_used{}, seg_used{}, rep_used{};

    bool bad{};
    u8 op{};

    bool has_modrm{};
    u32 mod{}, reg{}, rm{};
    i32 base{-1};
    i32 index{-1};
    u32 scale{};
    u32 disp{};
    bool has_disp{};

    char mn[32]{};
    textbuf ops;
    u32 nops{};

private:
    u8 fetch();
    u32 fetch_imm(u32 bytes);
    void modrm(bool decode_ea = true);
    bool prefix(u8 b);
    void one_byte_op();
    void two_byte_op();
    void string_op();
    void x87();
    void form(const opinfo &e);
    void name(const char *n);
    u32 vsize();
    void sep() { if (nops++) ops.add(", "); }
    void put(opnd o);
    void put_gpr(u32 size, u32 n);
    void put_E(u32 size);
    void put_mem(msize size);
    void put_mem_only(msize size);
    void put_target(u32 rel);
    void put_moffs(msize size);
    void put_string(bool destination);
};

u8 decoder::fetch()
{
    const u32 offset = code32 ? eip + len : static_cast<u16>(eip + len);
    len++;
    return static_cast<u8>(rt.read_trace(rt.ptr, mode.cs_base + offset));
}

u32 decoder::fetch_imm(u32 bytes)
{
    u32 v = 0;
    for (u32 i = 0; i < bytes; i++) v |= static_cast<u32>(fetch()) << (8 * i);
    return v;
}

void decoder::modrm(bool decode_ea)
{
    if (has_modrm) return;
    has_modrm = true;
    const u8 b = fetch();
    mod = b >> 6;
    reg = (b >> 3) & 7;
    rm = b & 7;
    if (mod == 3 || !decode_ea) return;
    if (a32) {
        base = static_cast<i32>(rm);
        if (rm == 4) {
            const u8 sib = fetch();
            scale = sib >> 6;
            index = ((sib >> 3) & 7) == 4 ? -1 : (sib >> 3) & 7; // no index; a scale is ignored
            base = sib & 7;
        }
        if (base == 5 && mod == 0) {
            base = -1;
            disp = fetch_imm(4);
            has_disp = true;
        }
    } else {
        base = static_cast<i32>(rm);
        if (mod == 0 && rm == 6) {
            base = -1;
            disp = fetch_imm(2);
            has_disp = true;
        }
    }
    if (mod == 1) {
        disp = static_cast<u32>(static_cast<i32>(static_cast<i8>(fetch())));
        has_disp = true;
    } else if (mod == 2) {
        disp = fetch_imm(a32 ? 4 : 2);
        has_disp = true;
    }
}

bool decoder::prefix(u8 b)
{
    switch (b) {
        case 0x26: seg = 0; return true;
        case 0x2E: seg = 1; return true;
        case 0x36: seg = 2; return true;
        case 0x3E: seg = 3; return true;
        case 0x64: if (!is386) return false; seg = 4; return true;
        case 0x65: if (!is386) return false; seg = 5; return true;
        case 0x66: if (!is386) return false; p66 = true; o32 = !code32; return true;
        case 0x67: if (!is386) return false; p67 = true; a32 = !code32; return true;
        case 0xF0: lock = true; return true;
        case 0xF1: if (is386) return false; lock = true; return true; // LOCK's alias before INT1
        case 0xF2: case 0xF3: rep = b; return true;
        default: return false;
    }
}

void decoder::run()
{
    for (;;) {
        op = fetch();
        if (!prefix(op)) break;
        if (len == 15) { // longer than any instruction can be
            bad = true;
            return;
        }
    }
    one_byte_op();
    if ((is386 && len > 15) || (is286 && !is386 && len > 10)) bad = true;
}

void decoder::one_byte_op()
{
    if (!is286) {
        // The 8086 decodes 0F as POP CS, 60-6F as the Jcc row, and C0/C1/C8/C9 as the RETs two
        // columns over.
        if (op == 0x0F) {
            name("pop");
            put(sCS);
            return;
        }
        if (op >= 0x60 && op <= 0x6F) op += 0x10;
        else if (op == 0xC0 || op == 0xC1 || op == 0xC8 || op == 0xC9) op += 2;
    } else if (!is386 && op >= (is286 ? 0x64 : 0x63) && op <= 0x67) {
        bad = true;
        return;
    }
    if (!is286 && op == 0xFF) {
        form(ff_pre286);
        return;
    }

    if (op >= 0x70 && op <= 0x7F) {
        snprintf(mn, sizeof(mn), "j%s", conditions[op & 15]);
        put(Jb);
        return;
    }
    switch (op) {
        case 0x0F:
            two_byte_op();
            return;
        case 0x6C: case 0x6D: case 0x6E: case 0x6F:
        case 0xA4: case 0xA5: case 0xA6: case 0xA7:
        case 0xAA: case 0xAB: case 0xAC: case 0xAD: case 0xAE: case 0xAF:
            string_op();
            return;
        case 0x90:
            if (rep == 0xF3) { // the spin-wait hint; a plain NOP before the Pentium 4
                rep_used = true;
                name("pause");
            } else {
                name("nop");
            }
            return;
        case 0xD4: case 0xD5: { // base 10 is the documented form
            const u8 base10 = fetch();
            name(op == 0xD4 ? "aam" : "aad");
            if (base10 != 10) {
                sep();
                ops.add("0x%x", base10);
            }
            return;
        }
        case 0xD7:
            if (seg >= 0 || a32 != code32) {
                name("xlat");
                sep();
                a_used = true;
                ops.add("byte ptr ");
                if (seg >= 0) {
                    ops.add("%s:", sregs[seg]);
                    seg_used = true;
                }
                ops.add(a32 ? "[ebx]" : "[bx]");
            } else {
                name("xlatb");
            }
            return;
        case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF:
            x87();
            return;
        case 0xE3:
            a_used = true;
            name(a32 ? "jecxz" : "jcxz");
            put(Jb);
            return;
        default:
            form(one_byte[op]);
            return;
    }
}

void decoder::two_byte_op()
{
    op = fetch();
    if (op >= 0x40 && op <= 0x4F) {
        snprintf(mn, sizeof(mn), "cmov%s", conditions[op & 15]);
        modrm();
        put(Gv);
        put(Ev);
        return;
    }
    if (op >= 0x80 && op <= 0x8F) {
        snprintf(mn, sizeof(mn), "j%s", conditions[op & 15]);
        put(Jz);
        return;
    }
    if (op >= 0x90 && op <= 0x9F) { // the reg field is ignored
        snprintf(mn, sizeof(mn), "set%s", conditions[op & 15]);
        modrm();
        put(Eb);
        return;
    }
    switch (op) {
        case 0x01: // MONITOR and MWAIT live in group 7's register space
            modrm();
            if (mod == 3 && reg == 1 && rm <= 1) {
                name(rm ? "mwait" : "monitor");
                return;
            }
            break;
        case 0x05: // the 286's LOADALL; reserved on later Intel parts
            if (mode.cpu == v80286) name("loadall");
            else bad = true;
            return;
        case 0x07: // the 386's LOADALL
            if (mode.cpu == v80386) name("loadall");
            else bad = true;
            return;
        case 0xFF:
            // Architecturally reserved: #UD.
            if (!is386) {
                bad = true;
                return;
            }
            name("hypercall");
            put(Ib);
            return;
        default:
            break;
    }

    const form0f *const end = forms_0f + sizeof(forms_0f) / sizeof(forms_0f[0]);
    const form0f *f = forms_0f;
    while (f < end && f->op != op) f++;
    if (f == end) {
        bad = true;
        return;
    }
    if (f->rm == RM_raw) modrm(false);
    else if (f->reg >= 0 || f->rm != RM_any || uses_modrm(f->a) || uses_modrm(f->b) || uses_modrm(f->c))
        modrm();

    const u8 mandatory = rep ? rep : p66 ? 0x66 : 0;
    for (; f < end && f->op == op; f++) {
        if (f->pfx != ANY && f->pfx != mandatory) continue;
        if (f->reg >= 0 && static_cast<u32>(f->reg) != reg) continue;
        const bool memory = mod != 3;
        if (f->rm == RM_reg && memory) continue;
        if (f->rm != RM_raw) {
            if (memory && (register_only(f->a) || register_only(f->b) || register_only(f->c))) continue;
            if (!memory && (memory_only(f->a) || memory_only(f->b) || memory_only(f->c))) continue;
        }
        if (f->pfx == 0x66) o_used = true;
        else if (f->pfx != ANY && f->pfx != 0) rep_used = true;

        name(f->name);
        put(f->a);
        put(f->b);
        if (op == 0xC2) {
            static const char *const predicates[8] = {"eq", "lt", "le", "unord", "neq", "nlt", "nle", "ord"};
            const u8 predicate = fetch();
            if (predicate < 8) {
                snprintf(mn, sizeof(mn), "cmp%s%s", predicates[predicate], f->name + 3);
            } else {
                sep();
                ops.add("0x%x", predicate);
            }
            return;
        }
        put(f->c);
        return;
    }
    bad = true;
}

void decoder::string_op()
{
    struct string_form {
        const char *name{};
        opnd a{}, b{};
        bool compares{}; // F3 is REPE and F2 REPNE; the others take F3 as REP
    };
    static const string_form forms[] = {
        {"ins", Ys, DX}, {"outs", DX, Xs}, {"movs", Ys, Xs}, {"cmps", Xs, Ys, true},
        {"stos", Ys, Acc}, {"lods", Acc, Xs}, {"scas", Acc, Ys, true},
    };
    const u32 row = op < 0xA0 ? (op - 0x6C) / 2 : op < 0xA8 ? 2 + (op - 0xA4) / 2 : 4 + (op - 0xAA) / 2;
    const string_form &f = forms[row];
    const bool has_source = f.a == Xs || f.b == Xs;
    const char *repeat = "";
    if (rep) {
        rep_used = true;
        repeat = rep == 0xF2 ? "repne " : f.compares ? "repe " : "rep ";
    }
    if (a32 == code32 && (seg < 0 || !has_source)) {
        const char *suffix = !(op & 1) ? "b" : o32 ? "d" : "w";
        if (op & 1) o_used = true;
        snprintf(mn, sizeof(mn), "%s%s%s", repeat, f.name, suffix);
        return;
    }
    snprintf(mn, sizeof(mn), "%s%s", repeat, f.name);
    put(f.a);
    put(f.b);
}

void decoder::x87()
{
    modrm();
    const u32 esc = op - 0xD8;
    if (mod != 3) {
        const x87_memory_form &f = x87_memory[esc][reg];
        if (!f.name) {
            bad = true;
            return;
        }
        name(f.name);
        sep();
        put_mem(f.size);
        return;
    }
    const x87_register_form &f = x87_register[esc][reg];
    if (f.name) {
        name(f.name);
        sep();
        switch (f.operands) {
            case XO_sti: ops.add("st(%u)", rm); break;
            case XO_st0_sti: ops.add("st(0), st(%u)", rm); break;
            case XO_sti_st0: ops.add("st(%u), st(0)", rm); break;
        }
        return;
    }
    const char *special = x87_special(esc, reg, rm);
    if (!special) {
        bad = true;
        return;
    }
    name(special);
    if (esc == 7) { // FNSTSW AX
        sep();
        ops.add("ax");
    }
}

void decoder::form(const opinfo &e)
{
    const opinfo *f = &e;
    if (e.group) {
        modrm();
        f = &e.group[reg];
    }
    if (!f->name) {
        bad = true;
        return;
    }
    const opinfo &o = f->a != nil ? *f : e;
    if (uses_modrm(o.a) || uses_modrm(o.b) || uses_modrm(o.c)) modrm();
    name(f->name);
    put(o.a);
    put(o.b);
    put(o.c);
}

void decoder::name(const char *n)
{
    const char *bar = strchr(n, '|');
    if (!bar) {
        snprintf(mn, sizeof(mn), "%s", n);
        return;
    }
    o_used = true;
    if (o32) snprintf(mn, sizeof(mn), "%s", bar + 1);
    else snprintf(mn, sizeof(mn), "%.*s", static_cast<i32>(bar - n), n);
}

u32 decoder::vsize()
{
    o_used = true;
    return o32 ? 4 : 2;
}

void decoder::put_gpr(u32 size, u32 n)
{
    ops.add("%s", size == 1 ? reg8[n] : size == 2 ? reg16[n] : reg32[n]);
}

void decoder::put_E(u32 size)
{
    if (mod == 3) put_gpr(size, rm);
    else put_mem(size == 1 ? MS_byte : size == 2 ? MS_word : MS_dword);
}

void decoder::put_mem(msize size)
{
    a_used = true;
    ops.add("%s", size_names[size]);
    if (seg >= 0) {
        ops.add("%s:", sregs[seg]);
        seg_used = true;
    }
    ops.add("[");
    bool any = false;
    if (a32) {
        if (base >= 0) {
            ops.add("%s", reg32[base]);
            any = true;
        }
        if (index >= 0) {
            ops.add(any ? "+%s" : "%s", reg32[index]);
            if (scale) ops.add("*%u", 1u << scale);
            any = true;
        }
    } else if (base >= 0) {
        ops.add("%s", mem16[base]);
        any = true;
    }
    if (!any) {
        ops.add(a32 ? "0x%08x" : "0x%04x", disp);
    } else if (has_disp) {
        const i64 d = a32 ? static_cast<i32>(disp) : static_cast<i16>(disp);
        if (d < 0) ops.add("-0x%x", static_cast<u32>(-d));
        else if (d > 0) ops.add("+0x%x", static_cast<u32>(d));
    }
    ops.add("]");
}

void decoder::put_mem_only(msize size)
{
    if (mod == 3) bad = true;
    else put_mem(size);
}

void decoder::put_target(u32 rel)
{
    o_used = true;
    u32 target = eip + len + rel;
    if (!o32) target &= 0xFFFF;
    ops.add(o32 ? "0x%08x" : "0x%04x", target);
}

void decoder::put_moffs(msize size)
{
    a_used = true;
    const u32 address = fetch_imm(a32 ? 4 : 2);
    ops.add("%s", size_names[size]);
    if (seg >= 0) {
        ops.add("%s:", sregs[seg]);
        seg_used = true;
    }
    ops.add(a32 ? "[0x%08x]" : "[0x%04x]", address);
}

void decoder::put_string(bool destination)
{
    a_used = true;
    const msize size = !(op & 1) ? MS_byte : vsize() == 4 ? MS_dword : MS_word;
    ops.add("%s", size_names[size]);
    if (destination) {
        ops.add("es:"); // no override reaches the destination
    } else if (seg >= 0) {
        ops.add("%s:", sregs[seg]);
        seg_used = true;
    }
    ops.add("%s", destination ? (a32 ? "[edi]" : "[di]") : (a32 ? "[esi]" : "[si]"));
}

void decoder::put(opnd o)
{
    if (o == nil || bad) return;
    sep();
    switch (o) {
        case Eb: put_E(1); break;
        case Ew: put_E(2); break;
        case Ed: put_E(4); break;
        case Ev: put_E(vsize()); break;
        case Evw:
            if (mod == 3) put_gpr(vsize(), rm);
            else put_mem(MS_word);
            break;
        case Ewd:
            if (mod == 3) put_gpr(4, rm);
            else put_mem(MS_word);
            break;
        case Gb: put_gpr(1, reg); break;
        case Gw: put_gpr(2, reg); break;
        case Gd: put_gpr(4, reg); break;
        case Gv: put_gpr(vsize(), reg); break;
        case M: put_mem_only(MS_none); break;
        case Mb: put_mem_only(MS_byte); break;
        case Md: put_mem_only(MS_dword); break;
        case Mq: put_mem_only(MS_qword); break;
        case Mx: put_mem_only(MS_xmm); break;
        case Mp: put_mem_only(vsize() == 4 ? MS_fword : MS_dword); break;
        case Fp:
            ops.add("far ");
            put_mem_only(vsize() == 4 ? MS_fword : MS_dword);
            break;
        case Ma: put_mem_only(vsize() == 4 ? MS_qword : MS_dword); break;
        case Ms: put_mem_only(MS_fword); break;
        case Rd: ops.add("%s", reg32[rm]); break;
        case Cd: ops.add("cr%u", reg); break;
        case Dd: ops.add("dr%u", reg); break;
        case Td: ops.add("tr%u", reg); break;
        case Sw: {
            const u32 s = is386 ? reg : reg & 3; // earlier parts ignore bit 2
            if (s > 5) bad = true;
            else ops.add("%s", sregs[s]);
            break;
        }
        case Pq: ops.add("mm%u", reg); break;
        case Qd:
            if (mod == 3) ops.add("mm%u", rm);
            else put_mem(MS_dword);
            break;
        case Qq:
            if (mod == 3) ops.add("mm%u", rm);
            else put_mem(MS_qword);
            break;
        case Nq:
            if (mod == 3) ops.add("mm%u", rm);
            else bad = true;
            break;
        case Vx: ops.add("xmm%u", reg); break;
        case Wd:
            if (mod == 3) ops.add("xmm%u", rm);
            else put_mem(MS_dword);
            break;
        case Wq:
            if (mod == 3) ops.add("xmm%u", rm);
            else put_mem(MS_qword);
            break;
        case Wx:
            if (mod == 3) ops.add("xmm%u", rm);
            else put_mem(MS_xmm);
            break;
        case Ux:
            if (mod == 3) ops.add("xmm%u", rm);
            else bad = true;
            break;
        case Ib: ops.add("0x%x", fetch()); break;
        case Iw: ops.add("0x%x", fetch_imm(2)); break;
        case Iz: ops.add("0x%x", fetch_imm(o32 ? 4 : 2)); break;
        case Ibs: {
            const u32 v = static_cast<u32>(static_cast<i32>(static_cast<i8>(fetch())));
            ops.add("0x%x", o32 ? v : v & 0xFFFF);
            break;
        }
        case One: ops.add("1"); break;
        case Jb: put_target(static_cast<u32>(static_cast<i32>(static_cast<i8>(fetch())))); break;
        case Jz:
            put_target(o32 ? fetch_imm(4) : static_cast<u32>(static_cast<i32>(static_cast<i16>(fetch_imm(2)))));
            break;
        case Ap: {
            const u32 offset = fetch_imm(vsize());
            const u32 selector = fetch_imm(2);
            ops.add(o32 ? "far 0x%04x:0x%08x" : "far 0x%04x:0x%04x", selector, offset);
            break;
        }
        case Ob: put_moffs(MS_byte); break;
        case Ov: put_moffs(vsize() == 4 ? MS_dword : MS_word); break;
        case Xs: put_string(false); break;
        case Ys: put_string(true); break;
        case Acc:
            if (op & 1) put_gpr(vsize(), 0);
            else ops.add("al");
            break;
        case AL: ops.add("al"); break;
        case CL: ops.add("cl"); break;
        case DX: ops.add("dx"); break;
        case eAX: put_gpr(vsize(), 0); break;
        case Zb: put_gpr(1, op & 7); break;
        case Zv: put_gpr(vsize(), op & 7); break;
        case sES: case sCS: case sSS: case sDS: case sFS: case sGS:
            ops.add("%s", sregs[o - sES]);
            break;
        case nil: break;
    }
}

void decoder::render(jsm_string &out) const
{
    if (bad) {
        out.sprintf("(bad)");
        return;
    }
    textbuf line;
    if (seg >= 0 && !seg_used) line.add("%s ", sregs[seg]);
    if (p66 && !o_used) line.add(o32 ? "o32 " : "o16 ");
    if (p67 && !a_used) line.add(a32 ? "a32 " : "a16 ");
    if (lock) line.add("lock ");
    if (rep && !rep_used) line.add(rep == 0xF3 ? "rep " : "repne ");
    line.add("%s", mn);
    if (nops) {
        const u32 width = line.n < 7 ? 7 - line.n : 1;
        line.add("%*s%s", static_cast<i32>(width), "", ops.s);
    }
    out.sprintf("%s", line.s);
}

} // namespace

static_assert(forms_0f_sorted(), "rows for one 0F opcode must be contiguous");

u32 disassemble(u32 &EIP, const dasm_mode &mode, jsm_debug_read_trace &rt, jsm_string &out)
{
    decoder d(mode, rt, EIP);
    d.run();
    d.render(out);
    EIP = d.code32 ? EIP + d.len : static_cast<u16>(EIP + d.len);
    return d.len;
}

void disassemble_entry(const dasm_mode &mode, jsm_debug_read_trace &rt, disassembly_entry &entry)
{
    entry.dasm.quickempty();
    entry.context.quickempty();
    u32 EIP = entry.addr - mode.cs_base;
    entry.ins_size_bytes = disassemble(EIP, mode, rt, entry.dasm);
}

}
