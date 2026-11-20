
#include <cstdio>
#include <cassert>

#include "m680x0.h"
#include "m680x0_disassembler.h"
#include "m680x0_disassembler.h"

#define jss(...) out.sprintf(__VA_ARGS__)
namespace M68x {

static constexpr char conditions[16][3] = {
        "t ", "f ", "hi", "ls", "cc", "cs", "ne", "eq",
        "vc", "vs", "pl", "mi", "ge", "lt", "gt", "le",
};

static constexpr char movem_from_mem[16][3] = {
        "a7", "a6", "a5", "a4", "a3", "a2", "a1", "a0",
        "d7", "d6", "d5", "d4", "d3", "d2", "d1", "d0",
};

static constexpr char movem_to_mem[16][3] = {
        "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7",
        "a0", "a1", "a2", "a3", "a4", "a5", "a6", "a7",
};


static u32 read_disp(u32 &PC, jsm_debug_read_trace &rt)
{
    const u32 val = rt.read_trace_m68k(rt.ptr, PC, 1, 1) & 0xFFFF;
    PC += 2;
    return val;
}

static u32 read_index(u32 &PC, jsm_debug_read_trace &rt)
{
    const u32 val = rt.read_trace_m68k(rt.ptr, PC, 1, 1) & 0xFF;
    PC += 2;
    return val;
}

static u32 read_pc(u32 &PC, jsm_debug_read_trace &rt)
{
    const u32 val = rt.read_trace_m68k(rt.ptr, PC, 1, 1);
    PC += 2;
    return val;
}

static u32 read_pc32(u32 &PC, jsm_debug_read_trace &rt)
{
    u32 val = rt.read_trace_m68k(rt.ptr, PC, 1, 1) << 16;
    PC += 2;
    val |= rt.read_trace_m68k(rt.ptr, PC, 1, 1);
    PC += 2;
    return val;
}
void ins_suffix(const char* ins, u32 sz, jsm_string &out, const char *spaces)
{
    switch (sz) {
        case 1:
            jss("%s.b%s", ins, spaces);
            break;
        case 2:
            jss("%s.w%s", ins, spaces);
            break;
        case 4:
            jss("%s.l%s", ins, spaces);
            break;
        default:
            assert(1==0);
            break;
    }
}


// An-index/PC-index EA formatting (brief AND 68020+ full format), shared by dodea()'s case 6
// (An-index) and case 10 (PC-index). Field positions match jocasta's own UOP_EA_EXT1 exec code
// exactly (m680x0_exec.h) -- both were derived/corpus-verified against the same Musashi ground
// truth; syntax mirrors Musashi's own get_ea_mode_str() (~/dev/musashi_ssts/m68kdasm.c). The
// PREVIOUS version of this code (both cases) was brief-format-only and additionally never
// checked the index register's own A-vs-D select bit (always printed "d%d") or the 68020+ scale
// factor -- wrong even for plain 68000 brief-format An-index disassembly, not just 020+ full
// format. Full-format instructions (bit8 set) consume additional base-displacement/outer-
// displacement extension words that the old code never read at all, desyncing PC for every
// following instruction's disassembly too.
static void dodea_index(EA *ea, bool is_pc, jsm_string &out, u32 &PC, jsm_debug_read_trace &rt, ctxt &ct)
{
    const u32 ext = read_pc(PC, rt);
    const bool idx_is_a = (ext & 0x8000) != 0;
    const u32 idx_reg = (ext >> 12) & 7;
    const char idx_kind = idx_is_a ? 'a' : 'd';
    const char idx_sz = (ext & 0x800) ? 'l' : 'w';
    const u32 scale = (ext >> 9) & 3;
    if (!is_pc) ct.a |= 1 << ea->reg;

    if (!(ext & 0x100)) {
        // Brief format (also the ONLY format below 68020, where bit8 is simply part of the
        // 8-bit displacement instead of a full/brief selector -- real hardware never sets it
        // meaningfully there, so treating it as always-brief pre-020 is correct).
        const i32 disp = static_cast<i8>(ext & 0xFF);
        if (is_pc) jss("($%x,pc,%c%d.%c", disp, idx_kind, idx_reg, idx_sz);
        else jss("($%x,a%d,%c%d.%c", disp, ea->reg, idx_kind, idx_reg, idx_sz);
        if (scale) jss("*%d", 1 << scale);
        jss(")");
        if (idx_is_a) ct.a |= 1 << idx_reg; else ct.d |= 1 << idx_reg;
        return;
    }

    // Full format (68020+ only).
    const bool base_suppress = (ext & 0x80) != 0;
    const bool index_suppress = (ext & 0x40) != 0;
    const u32 bdsize = (ext >> 4) & 3;
    const u32 iis = ext & 7;

    i32 bd = 0;
    if (bdsize == 2) bd = static_cast<i16>(read_pc(PC, rt));
    else if (bdsize == 3) bd = static_cast<i32>(read_pc32(PC, rt));

    // iis!=0 means memory-indirect is active; bit1 of iis gates whether an outer displacement
    // word/long is present, bit0 selects its size, bit2 selects pre- vs post-index.
    const bool have_indirect = iis != 0;
    const bool have_outer = (iis & 2) != 0;
    const bool outer_long = (iis & 1) != 0;
    const bool postindex = have_indirect && (iis & 4) != 0;
    const bool preindex = have_indirect && !postindex;
    i32 od = 0;
    if (have_outer) od = outer_long ? static_cast<i32>(read_pc32(PC, rt)) : static_cast<i16>(read_pc(PC, rt));

    bool comma = false;
    jss("(");
    if (preindex || postindex) jss("[");
    if (bdsize >= 2) { jss("%s$%x", comma ? "," : "", bd); comma = true; }
    if (!base_suppress) {
        if (is_pc) jss("%spc", comma ? "," : "");
        else jss("%sa%d", comma ? "," : "", ea->reg);
        comma = true;
        if (!is_pc) ct.a |= 1 << ea->reg;
    }
    if (postindex) { jss("]"); comma = true; }
    if (!index_suppress) {
        jss("%s%c%d.%c", comma ? "," : "", idx_kind, idx_reg, idx_sz);
        if (scale) jss("*%d", 1 << scale);
        comma = true;
        if (idx_is_a) ct.a |= 1 << idx_reg; else ct.d |= 1 << idx_reg;
    }
    if (preindex) { jss("]"); comma = true; }
    if (have_outer) jss("%s$%x", comma ? "," : "", od);
    jss(")");
}

static void dodea(EA *ea, u32 IR, jsm_string &out, u32 sz, u32 &PC, jsm_debug_read_trace &rt, ctxt &ct)
{
    switch (ea->kind) {
        case 0:
            jss("d%d", ea->reg);
            ct.d |= 1 << ea->reg;
            return;
        case 1:
            jss("a%d", ea->reg);
            ct.a |= 1 << ea->reg;
            return;
        case 2:
            jss("(a%d)", ea->reg);
            ct.a |= 1 << ea->reg;
            return;
        case 3:
            jss("(a%d)+", ea->reg);
            ct.a |= 1 << ea->reg;
            return;
        case 4:
            jss("-(a%d)", ea->reg);
            ct.a |= 1 << ea->reg;
            return;
        case 5:
            jss("($%04x,a%d)", read_disp(PC, rt), ea->reg);
            ct.a |= 1 << ea->reg;
            return;
        case 6:
            dodea_index(ea, false, out, PC, rt, ct);
            return;
        case 7:
            jss("$%04x.w", read_pc(PC, rt));
            return;
        case 8:
            jss("$%06x.l", read_pc32(PC, rt));
            return;
        case 9:
            jss("(d%d,PC)", ea->reg);
            return;
        case 10:
            dodea_index(ea, true, out, PC, rt, ct);
            return;
        case 11: {
            jss("%d", ea->reg);
            return; }
        case AM_immediate: {
            u32 n;
            switch (sz) {
                case 1:
                    n = read_pc(PC, rt);
                    jss("$%x", n);
                    break;
                case 2:
                    n = read_pc(PC, rt);
                    jss("$%x", n);
                    break;
                case 4:
                    n = read_pc32(PC, rt);
                    jss("$%x", n);
                    break;
            }
            return; }
        default:
            jss("???");
            printf("\nHOW DID I GET HERE!?");
            return;
    }
}

static u32 readabyte(u32 addr, jsm_debug_read_trace &rt)
{
    u32 v;
    if (addr & 1) {
        v = rt.read_trace_m68k(rt.ptr, addr, 0, 1) & 0xFF;
    }
    else {
        v = rt.read_trace_m68k(rt.ptr, addr, 1, 0) >> 8;
    }
    return v;
}

static void print_imm(u32 &PC, jsm_debug_read_trace &rt, u32 sz, u32 do_comma, jsm_string &out)
{
    u32 v;
    switch (sz) {
        case 1:
            v = readabyte(PC, rt);
            PC+=2;
            if (do_comma) jss("$%02x,", v);
            else jss("$%02x", v);
            break;
        case 2:
            v = rt.read_trace_m68k(rt.ptr, PC, 1, 1);
            PC+=2;
            if (do_comma) jss("$%04x,", v);
            else jss("$%04x", v);
            break;
        case 4:
            v = read_pc32(PC, rt);
            if (do_comma) jss("$%08x,", v);
            else jss("$%08x", v);
            break;
        default:
            printf("\nWHAAAT!?");
            assert(1==0);
    }
}

void disasm_BADINS(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    out.sprintf("%04x  UNKNOWN", ins.opcode);
}

#define dea(ea, sz) dodea(ea, 0, out, sz, PC, rt, ct)
#define dea2(sz) dea(&ins.ea[0], sz); jss(","); dea(&ins.ea[1], sz)

void disasm_ABCD(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("abcd    ");
    dea2(1);
}

void disasm_ADD(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("add", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_ADDA(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("adda", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_ADDI(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("addi", ins.sz, out, "  ");
    print_imm(PC, rt, ins.sz, 1, out);
    dea(&ins.ea[0], ins.sz);
}

void disasm_ADDQ(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("addq", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_ADDQ_ar(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("addq", ins.sz, out, "  ");
    out.sprintf("%d,a%d", ins.ea[0].reg, ins.ea[1].reg);
}


void disasm_ADDX(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("addx", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_AND(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("and", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_ANDI(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("andi", ins.sz, out, "  ");
    print_imm(PC, rt, ins.sz, 1, out);
    dea(&ins.ea[0], ins.sz);
}

void disasm_ANDI_TO_CCR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("andi    %02x,ccr", read_pc(PC, rt));
}

void disasm_ANDI_TO_SR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("andi    %04x,sr", read_pc32(PC, rt));
}

void disasm_ASL_qimm_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("asl", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_ASL_dr_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("asl", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_ASL_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("asl", ins.sz, out, "   ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_ASR_qimm_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("asr", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_ASR_dr_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("asr", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_ASR_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("asr", ins.sz, out, "   ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_BCC(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("b%s     $%02x", conditions[ins.ea[0].reg], ins.ea[1].reg);
}

// 68881/040 FPU predicate mnemonics, indices 0x00-0x1F.
static const char *const fp_conditions[32] = {
    "f",    "eq",   "ogt",  "oge",  "olt",  "ole",  "ogl",  "or",
    "un",   "ueq",  "ugt",  "uge",  "ult",  "ule",  "ne",   "t",
    "sf",   "seq",  "gt",   "ge",   "lt",   "le",   "gl",   "gle",
    "ngle", "ngl",  "nle",  "nlt",  "nge",  "ngt",  "sne",  "st",
};

void disasm_FBCC(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    if (ins.ea[1].reg == 0xFF) {
        const u32 hi = read_disp(PC, rt), lo = read_disp(PC, rt);
        jss("fb%s.l  $%08x", fp_conditions[ins.ea[0].reg & 0x1F], (hi << 16) | lo);
    } else {
        jss("fb%s.w  $%04x", fp_conditions[ins.ea[0].reg & 0x1F], read_disp(PC, rt));
    }
}

void disasm_FSCC(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    const u32 cond = read_disp(PC, rt) & 0x1F; // predicate rides the ext word
    jss("fs%s    ", fp_conditions[cond]);
    dea(&ins.ea[1], 1);
}

void disasm_FDBCC(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    const u32 cond = read_disp(PC, rt) & 0x1F;
    const u32 disp = read_disp(PC, rt);
    jss("fdb%s   D%d,$%04x", fp_conditions[cond], ins.ea[1].reg, disp);
    ct.d |= 1 << ins.ea[1].reg;
}

void disasm_FTRAPCC(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    const u32 cond = read_disp(PC, rt) & 0x1F;
    jss("ftrap%s", fp_conditions[cond]);
    if (ins.variant == 0) {
        jss("  #$%04x", read_disp(PC, rt));
    } else if (ins.variant == 1) {
        const u32 hi = read_disp(PC, rt), lo = read_disp(PC, rt);
        jss("  #$%08x", (hi << 16) | lo);
    }
}

// The 040's fs/fd variants: opmode bit6, with bit2 selecting double.
static const char *fp_base_opmode(u32 opmode)
{
    switch (opmode) {
        case 0x00: return "move";   case 0x01: return "int";    case 0x02: return "sinh";
        case 0x03: return "intrz";  case 0x04: return "sqrt";   case 0x06: return "lognp1";
        case 0x08: return "etoxm1"; case 0x09: return "tanh";   case 0x0A: return "atan";
        case 0x0C: return "asin";   case 0x0D: return "atanh";  case 0x0E: return "sin";
        case 0x0F: return "tan";    case 0x10: return "etox";   case 0x11: return "twotox";
        case 0x12: return "tentox"; case 0x14: return "logn";   case 0x15: return "log10";
        case 0x16: return "log2";   case 0x18: return "abs";    case 0x19: return "cosh";
        case 0x1A: return "neg";    case 0x1C: return "acos";   case 0x1D: return "cos";
        case 0x1E: return "getexp"; case 0x1F: return "getman"; case 0x20: return "div";
        case 0x21: return "mod";    case 0x22: return "add";    case 0x23: return "mul";
        case 0x24: return "sgldiv"; case 0x25: return "rem";    case 0x26: return "scale";
        case 0x27: return "sglmul"; case 0x28: return "sub";
        case 0x30: case 0x31: case 0x32: case 0x33:
        case 0x34: case 0x35: case 0x36: case 0x37: return "sincos";
        case 0x38: return "cmp";    case 0x3A: return "tst";
        default: return nullptr;
    }
}

// F200-F23F: FP arithmetic, reg and <ea> source, FMOVE out, FMOVECR, FMOVEM of FP data and
// control registers.
void disasm_FPGEN(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    static const char fmt_letter[8] = {'l', 's', 'x', 'p', 'w', 'd', 'b', 'p'};
    static const u32 fmt_bytes[8] = {4, 4, 12, 12, 2, 8, 2, 12}; // instruction-stream bytes of an immediate
    const u32 ext = read_disp(PC, rt);
    const u32 subop = (ext >> 13) & 7;
    const u32 src = (ext >> 10) & 7;
    const u32 dst = (ext >> 7) & 7;

    if (subop == 2 && src == 7) { jss("fmovecr #$%02x,fp%d", ext & 0x7F, dst); return; }

    switch (subop) {
        case 0: // FPm -> FPn
        case 2: { // <ea> -> FPn
            u32 opmode = ext & 0x7F;
            const char *round = "";
            if ((opmode & 0x44) == 0x44) { round = "d"; opmode &= ~0x44u; }
            else if (opmode & 0x40) { round = "s"; opmode &= ~0x40u; }
            const char *base = fp_base_opmode(opmode);
            const bool sincos = (opmode & 0x78) == 0x30;
            if (!base) { jss("fpgen?  #$%04x", ext); return; }
            if (subop == 2) {
                jss("f%s%s.%c ", round, base, fmt_letter[src]);
                if (ins.ea[0].kind == AM_immediate && fmt_bytes[src] != 4) {
                    jss("#$");
                    for (u32 i = 0; i < fmt_bytes[src]; i += 2) jss("%04x", read_disp(PC, rt));
                } else {
                    dea(&ins.ea[0], fmt_bytes[src] < 4 ? fmt_bytes[src] : 4);
                }
                jss(",fp%d", dst);
            } else {
                jss("f%s%s.x fp%d,fp%d", round, base, src, dst);
            }
            if (sincos) jss(":fp%d", ext & 7); // cos lands in the opmode's low bits
            break;
        }
        case 3: // FMOVE FPn -> <ea>
            jss("fmove.%c fp%d,", fmt_letter[src], dst);
            dea(&ins.ea[0], 4);
            if (src == 3) jss(" {#%d}", static_cast<i32>(ext & 0x7F) - ((ext & 0x40) ? 0x80 : 0));
            else if (src == 7) { jss(" {d%d}", (ext >> 4) & 7); ct.d |= 1 << ((ext >> 4) & 7); }
            break;
        case 4: // <ea> -> control regs
        case 5: { // control regs -> <ea>
            jss("fmovem.l ");
            const char *sep = "";
            if (subop == 4) { dea(&ins.ea[0], 4); jss(","); }
            if (ext & 0x1000) { jss("fpcr"); sep = "/"; }
            if (ext & 0x0800) { jss("%sfpsr", sep); sep = "/"; }
            if (ext & 0x0400) { jss("%sfpiar", sep); }
            if (subop == 5) { jss(","); dea(&ins.ea[0], 4); }
            break;
        }
        case 6: // mem -> FP regs
        case 7: { // FP regs -> mem
            jss("fmovem.x ");
            if (subop == 6) { dea(&ins.ea[0], 4); jss(","); }
            if ((ext >> 11) & 1) { // dynamic list in Dn
                jss("d%d", (ext >> 4) & 7);
                ct.d |= 1 << ((ext >> 4) & 7);
            } else {
                const char *sep = "";
                for (u32 i = 0; i < 8; i++) {
                    if (!(ext & (1u << i))) continue;
                    // Postincrement/control masks name fp0 in bit7; predecrement in bit0.
                    jss("%sfp%d", sep, ((ext >> 12) & 1) ? (7 - i) : i);
                    sep = "/";
                }
            }
            if (subop == 7) { jss(","); dea(&ins.ea[0], 4); }
            break;
        }
    }
}

void disasm_CHK2CMP2(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    const u32 ext = read_disp(PC, rt);
    const u32 reg = (ext >> 12) & 7;
    ins_suffix((ext & 0x0800) ? "chk2" : "cmp2", ins.sz, out, "  ");
    dea(&ins.ea[0], ins.sz);
    jss(",%c%d", (ext & 0x8000) ? 'a' : 'd', reg);
    if (ext & 0x8000) ct.a |= 1 << reg; else ct.d |= 1 << reg;
}

void disasm_MOVE16(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    const u32 r = ins.ea[0].reg;
    ct.a |= 1 << r;
    switch (ins.variant) {
        case 0: { const u32 a = read_pc32(PC, rt); jss("move16  (a%d)+,$%08x.l", r, a); break; }
        case 1: { const u32 a = read_pc32(PC, rt); jss("move16  $%08x.l,(a%d)+", a, r); break; }
        case 2: { const u32 a = read_pc32(PC, rt); jss("move16  (a%d),$%08x.l", r, a); break; }
        case 3: { const u32 a = read_pc32(PC, rt); jss("move16  $%08x.l,(a%d)", a, r); break; }
        default: {
            const u32 ay = (read_disp(PC, rt) >> 12) & 7;
            jss("move16  (a%d)+,(a%d)+", r, ay);
            ct.a |= 1 << ay;
            break;
        }
    }
}

void disasm_CACHE040(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    static const char *const caches[4] = {"nc", "dc", "ic", "bc"};
    const u32 op = ins.opcode;
    const char *nm = (op & 0x20) ? "cpush" : "cinv";
    const char scope = "?lpa"[(op >> 3) & 3];
    if (((op >> 3) & 3) == 3) {
        jss("%s%c  %s", nm, scope, caches[(op >> 6) & 3]);
    } else {
        jss("%s%c  %s,(a%d)", nm, scope, caches[(op >> 6) & 3], op & 7);
        ct.a |= 1 << (op & 7);
    }
}

void disasm_FSAVE(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    const u32 r = ins.opcode & 7;
    if ((ins.opcode & 0x38) == 0x20) jss("fsave   -(a%d)", r);
    else jss("fsave   (a%d)+", r);
    ct.a |= 1 << r;
}

void disasm_FRESTORE(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    const u32 r = ins.opcode & 7;
    if ((ins.opcode & 0x38) == 0x18) jss("frestore (a%d)+", r);
    else jss("frestore (a%d)", r);
    ct.a |= 1 << r;
}

void disasm_PFLUSH040(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    const u32 r = ins.opcode & 7;
    switch ((ins.opcode >> 3) & 3) {
        case 0: jss("pflushn (a%d)", r); ct.a |= 1 << r; break;
        case 1: jss("pflush  (a%d)", r); ct.a |= 1 << r; break;
        case 2: jss("pflushan"); break;
        default: jss("pflusha"); break;
    }
}

void disasm_PTEST040(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    const u32 r = ins.opcode & 7;
    jss("ptest%c  (a%d)", (ins.opcode & 0x20) ? 'r' : 'w', r);
    ct.a |= 1 << r;
}

void disasm_BCHG_dr_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("bchg", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_BCHG_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("bchg", ins.sz, out, "  ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_BCLR_dr_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("bclr", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_BCLR_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("bclr", ins.sz, out, "  ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_BRA(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("bra     $%02x", ins.ea[0].reg);
}

void disasm_BSET_dr_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("bset", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_BSET_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("bset", ins.sz, out, "  ");
    dea(&ins.ea[0], ins.sz);
}


void disasm_BSR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("bsr     $%02x", ins.ea[0].reg);
}

void disasm_BTST_dr_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("btst", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_BTST_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("btst", ins.sz, out, "  ");
    dea(&ins.ea[0], ins.sz);
    jss(",#$%x", read_pc(PC, rt));
}

void disasm_CHK(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("chk", ins.sz, out, "   ");
    dea2(2);
}

void disasm_CLR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("clr", ins.sz, out, "   ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_CMP(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("cmp", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_CMPA(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("cmpa", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_CMPI(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("cmpi", ins.sz, out, "  ");
    print_imm(PC, rt, ins.sz, 1, out);
    dea(&ins.ea[0], ins.sz);
}

void disasm_CMPM(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("cmpm", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_DBCC(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    if (ins.opcode == 0x082d) {
        int a =4;
        a++;
    }
    jss("db%s    d%d,$%04x", conditions[ins.ea[0].reg], ins.ea[1].reg, read_disp(PC, rt));
    ct.d |= 1 << ins.ea[1].reg;
}

void disasm_DIVS(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("divs.w  ");
    dea2(2);
}

void disasm_DIVU(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("divu.w  ");
    dea2(2);
}

void disasm_EOR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("eor", ins.sz, out, "   ");
    switch (ins.variant) {
        case 0:
        dea2(ins.sz);
            return;
        case 1:
            dea(&ins.ea[0], ins.sz);
            return;
        default:
            printf("\nWHAAAT?");
            assert(1==0);
            return;
    }
}

void disasm_EORI(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("eori", ins.sz, out, "  ");
    print_imm(PC, rt, ins.sz, 1, out);
    dea(&ins.ea[0], ins.sz);
}

void disasm_EORI_TO_CCR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("eori    %02x,ccr", read_pc(PC, rt));
}

void disasm_EORI_TO_SR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("eori    %04x,sr", read_pc32(PC, rt));
}

void disasm_EXG(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("exg     ");
    dea2(4);
}

void disasm_EXT(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("ext", ins.sz, out, "   ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_ILLEGAL(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("illegal ");
}

void disasm_JMP(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("jmp     ");
    dea(&ins.ea[0], 4);
}

void disasm_JSR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("jsr     ");
    dea(&ins.ea[0], 4);
}

void disasm_LEA(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("lea     ");
    dea2(4);
}

void disasm_LINK(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("link    ");
    dea(&ins.ea[0], 4);
    jss(",");
    print_imm(PC, rt, ins.sz, 0, out);
}

void disasm_LSL_qimm_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("lsl", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_LSL_dr_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("lsl", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_LSL_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("lsl", ins.sz, out, "   ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_LSR_qimm_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("lsr", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_LSR_dr_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("lsr", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_LSR_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("lsr", ins.sz, out, "   ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_MOVE(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("move", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_MOVEA(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("movea", ins.sz, out, " ");
    dea2(ins.sz);
}

void disasm_MOVEM_TO_MEM(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("movem", ins.sz, out, " ");
    u32 lst = read_pc(PC, rt);
    for (u32 i = 0; i < 16; i++) {
        if (lst & 1)
            jss("%s,", movem_to_mem[i]);
        lst >>= 1;
    }
    dea(&ins.ea[0], ins.sz);
}

void disasm_MOVEM_TO_REG(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("movem", ins.sz, out, " ");
    PC -= 2;
    u32 lst = read_pc(PC, rt);
    for (u32 i = 0; i < 16; i++) {
        if (lst & 1)
            jss("%s,", movem_from_mem[15 - i]);
        lst >>= 1;
    }
    dea(&ins.ea[0], ins.sz);
}

void disasm_MOVEP(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("movep", ins.sz, out, " ");
    dea2(ins.sz);
}

void disasm_MOVEQ(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("moveq   #$%02x,d%d", ins.ea[0].reg, ins.ea[1].reg);
}

void disasm_MOVE_FROM_SR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("move    sr,");
    dea(&ins.ea[0], 2);
}

void disasm_MOVE_TO_CCR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("move   ");
    dea(&ins.ea[0], 1);
    jss(",ccr");
}

void disasm_MOVE_TO_SR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("move   ");
    dea(&ins.ea[0], 2);
    jss(",sr");
}

void disasm_MOVE_FROM_USP(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("move    usp,");
    dea(&ins.ea[0], ins.sz);
}

void disasm_MOVE_TO_USP(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("move    ");
    dea(&ins.ea[0], ins.sz);
    jss(",usp");
}

void disasm_MULS(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("muls.w  ");
    dea2(2);
}

void disasm_MULU(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("mulu.w  ");
    dea2(2);
}

void disasm_NBCD(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("nbcd    ");
    dea(&ins.ea[0], 1);
}

void disasm_NEG(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("neg", ins.sz, out, "   ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_NEGX(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("negx", ins.sz, out, "  ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_NOP(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("nop     ");
}

void disasm_NOT(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("not", ins.sz, out, "   ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_OR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("or", ins.sz, out, "    ");
    dea2(ins.sz);
}

void disasm_ORI(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("ori", ins.sz, out, "   ");
    print_imm(PC, rt, ins.sz, 1, out);
    dea(&ins.ea[0], ins.sz);
}

void disasm_ORI_TO_CCR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("ori     #$%02x,ccr", read_index(PC, rt));
}

void disasm_ORI_TO_SR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("ori     #$%04x,sr", read_pc(PC, rt));
}

void disasm_PEA(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("pea     ");
    dea(&ins.ea[0], 4);
}

void disasm_RESET_POWER(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("reset(pwr)");
}


void disasm_RESET(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("reset   ");
}

void disasm_ROL_qimm_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("rol", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_ROL_dr_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("rol", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_ROL_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("rol", ins.sz, out, "   ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_ROR_qimm_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("ror", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_ROR_dr_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("ror", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_ROR_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("ror", ins.sz, out, "   ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_ROXL_qimm_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("roxl", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_ROXL_dr_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("roxl", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_ROXL_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("roxl", ins.sz, out, "  ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_ROXR_qimm_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("roxr", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_ROXR_dr_dr(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("roxr", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_ROXR_ea(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("roxr", ins.sz, out, "  ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_RTE(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("rte     ");
}

void disasm_RTR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("rtr     ");
}

void disasm_RTS(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("rts     ");
}

void disasm_RTD(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("rtd     #");
    print_imm(PC, rt, 2, 0, out);
}

void disasm_MOVE_FROM_CCR(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("move    ccr,");
    dea(&ins.ea[0], 2);
}

void disasm_MOVEC(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss(ins.variant == 0 ? "movec   rc,rn" : "movec   rn,rc");
}

void disasm_MOVES(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("moves   ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_EXTB_L(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("extb.l  ");
    dea(&ins.ea[0], 4);
}

void disasm_TRAPCC(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("trap%s  ", conditions[ins.ea[0].reg]);
    if (ins.variant == 1) print_imm(PC, rt, 2, 0, out);
    else if (ins.variant == 2) print_imm(PC, rt, 4, 0, out);
}

void disasm_MUL_L(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("mul.l   ");
    dea(&ins.ea[0], 4);
}

void disasm_DIV_L(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("div.l   ");
    dea(&ins.ea[0], 4);
}

static const char *bitfield_names[8] = {
    "bftst  ", "bfextu ", "bfchg  ", "bfexts ", "bfclr  ", "bfffo  ", "bfset  ", "bfins  ",
};
void disasm_BITFIELD(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("%s", bitfield_names[ins.variant]);
    dea(&ins.ea[0], 4);
}

void disasm_CAS(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("cas", ins.sz, out, "   ");
    dea(&ins.ea[0], ins.sz);
}

// CAS2 is opcode-fixed (no static mode/reg bits at all) -- both register pairs and the
// pointer registers all live in the runtime 32-bit extension word (see UOP_CAS2_FINISH/
// UOP_CAS2_RD_SETUP's own field-position doc): Rn1 bits31-28, Du1 bits22-20, Dc1 bits18-16,
// Rn2 bits15-12, Du2 bits6-4, Dc2 bits2-0 (Rn's own top bit selects A-vs-D, like every other
// da-packed reg field in this codebase).
void disasm_CAS2(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("cas2", ins.sz, out, " ");
    const u32 word2 = read_pc32(PC, rt);
    const u32 rn1 = (word2 >> 28) & 15, rn2 = (word2 >> 12) & 15;
    const u32 du1 = (word2 >> 22) & 7, dc1 = (word2 >> 16) & 7;
    const u32 du2 = (word2 >> 6) & 7, dc2 = word2 & 7;
    jss("d%d:d%d,d%d:d%d,(%s%d):(%s%d)", dc1, dc2, du1, du2,
        (rn1 & 8) ? "a" : "d", rn1 & 7, (rn2 & 8) ? "a" : "d", rn2 & 7);
}

void disasm_LINKL(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("linkl   a%d,", ins.ea[0].reg);
    ct.a |= 1 << ins.ea[0].reg;
    print_imm(PC, rt, 4, 0, out);
}

void disasm_RTM(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("rtm     ");
    dea(&ins.ea[0], 4);
}

// Real Motorola syntax is `CALLM #<data>,<ea>`, immediate first; the argument-count word
// trails the EA's own extension words in the instruction stream.
void disasm_CALLM(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("callm   ");
    dea(&ins.ea[0], 4);
    jss(",");
    print_imm(PC, rt, 1, 0, out);
}

void disasm_PACK(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("pack    ");
    dea2(1);
}

void disasm_UNPK(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("unpk    ");
    dea2(1);
}

void disasm_SBCD(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("sbcd    ");
    dea2(1);
}


void disasm_SCC(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("s%s     ", conditions[ins.ea[0].reg]);
    dea(&ins.ea[1], 1);
}

void disasm_STOP(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("stop    #");
    print_imm(PC, rt, 2, 0, out);
}

void disasm_SUB(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("sub", ins.sz, out, "   ");
    dea2(ins.sz);
}

void disasm_SUBA(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("suba", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_SUBI(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("subi", ins.sz, out, "  ");
    print_imm(PC, rt, ins.sz, 1, out);
    dea(&ins.ea[0], ins.sz);
}

void disasm_SUBQ(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    switch (ins.sz) {
        case 1:
            jss("subq.b  #$%01x", ins.ea[0].reg);
            break;
        case 2:
            jss("subq.w  #$%02x,", ins.ea[0].reg);
            break;
        case 4:
            jss("subq.l  #$%04x,", ins.ea[0].reg);
            break;
        default:
            assert(1==0);
    }
    dea(&ins.ea[1], ins.sz);
}

void disasm_SUBQ_ar(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    switch (ins.sz) {
        case 2:
            jss("subq.w  #$%02x,", ins.ea[0].reg);
            break;
        case 4:
            jss("subq.l  #$%04x,", ins.ea[0].reg);
            break;
        default:
            assert(1==0);
    }
    dea(&ins.ea[1], ins.sz);
}

void disasm_SUBX(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("subx", ins.sz, out, "  ");
    dea2(ins.sz);
}

void disasm_SWAP(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("swap    ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_TAS(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("tas     ");
    dea(&ins.ea[0], 1);
}

void disasm_TRAP(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("trap    #%d", ins.ea[0].reg);
}

void disasm_TRAPV(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("trapv      ");
}


void disasm_TST(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    ins_suffix("tst", ins.sz, out, "  ");
    dea(&ins.ea[0], ins.sz);
}

void disasm_UNLK(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("unlk    a%d", ins.ea[0].reg);
}


void disasm_ALINE(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("illegal  a-line");
}

void disasm_FLINE(ins_t &ins, u32 &PC, jsm_debug_read_trace &rt, jsm_string &out, ctxt &ct)
{
    jss("illegal  f-line");
}

template<M68x_kinds cpukind>
void disassemble(u32 PC, u16 IR, jsm_debug_read_trace &rt, jsm_string &out, jsm_string *out_ctxt, core<cpukind> *ctxt_core)
{
    u16 opcode = IR;
    ins_t &ins = ctxt_core->decoded[opcode];
    ctxt ct{};
    ct.a = ct.d = 0;
    u32 mPC = (PC+2)&0xFFFFFF;
    ins.disasm(ins, mPC, rt, out, ct);

    if (out_ctxt) {
        for (u32 d = 0; d < 8; d++) {
            if (ct.d & (1<<d))
                out_ctxt->sprintf("D%d:%08x  ", d, ctxt_core->regs.D[d]);
        }
        for (u32 a = 0; a < 8; a++) {
            if (ct.a & (1<<a))
                out_ctxt->sprintf("A%d:%08x  ", a, ctxt_core->regs.A[a]);
        }
        out_ctxt->sprintf("SR:%04x  ", ctxt_core->regs.SR.u);
    }
}

template void disassemble<M68K_M68000>(u32 PC, u16 IR, jsm_debug_read_trace &rt, jsm_string &out, jsm_string *out_ctxt, core<M68K_M68000> *ctxt_core);
template void disassemble<M68K_M68010>(u32 PC, u16 IR, jsm_debug_read_trace &rt, jsm_string &out, jsm_string *out_ctxt, core<M68K_M68010> *ctxt_core);
template void disassemble<M68K_M68020>(u32 PC, u16 IR, jsm_debug_read_trace &rt, jsm_string &out, jsm_string *out_ctxt, core<M68K_M68020> *ctxt_core);
template void disassemble<M68K_M68040>(u32 PC, u16 IR, jsm_debug_read_trace &rt, jsm_string &out, jsm_string *out_ctxt, core<M68K_M68040> *ctxt_core);

}
