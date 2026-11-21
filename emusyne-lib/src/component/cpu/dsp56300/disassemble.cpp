#include "dsp56300.h"
#include <cstdio>

namespace DSP56300 {
namespace {
using op = instruction::op;
std::string hex(u32 v) {
    char t[16];
    std::snprintf(t, sizeof t, "$%x", v);
    return t;
}

std::string register_name(u32 code) {
    static const char *const data[] = {"x0", "x1", "y0", "y1", "a0", "b0", "a2", "b2", "a1", "b1", "a", "b"};
    if (code >= 4 && code < 16) return data[code - 4];
    if (code >= 16 && code < 24) return "r" + std::to_string(code - 16);
    if (code >= 24 && code < 32) return "n" + std::to_string(code - 24);
    if (code >= 32 && code < 40) return "m" + std::to_string(code - 32);
    switch (code) {
        case 42: return "ep";
        case 48: return "vba";
        case 49: return "sc";
        case 56: return "sz";
        case 57: return "sr";
        case 58: return "omr";
        case 59: return "sp";
        case 60: return "ssh";
        case 61: return "ssl";
        case 62: return "la";
        case 63: return "lc";
        default: return "?" + std::to_string(code);
    }
}

const char *condition_name(u32 cccc) {
    static const char *const names[] = {"cc", "ge", "ne", "pl", "nn", "ec", "lc", "gt", "cs", "lt", "eq", "mi", "nr", "es", "ls", "le"};
    return names[cccc & 15];
}

const char *space_name(u32 space) { return space == 0 ? "x:" : space == 1 ? "y:" : space == 2                                                      ? "p:" : ""; }

std::string operand_text(const operand &o) {
    const std::string r = "r" + std::to_string(o.rn & 7), n = "n" + std::to_string(o.rn & 7);
    switch (o.mode) {
        case 0: return "(" + r + ")-" + n;
        case 1: return "(" + r + ")+" + n;
        case 2: return "(" + r + ")-";
        case 3: return "(" + r + ")+";
        case 4: return "(" + r + ")";
        case 5: return "(" + r + "+" + n + ")";
        case 7: return "-(" + r + ")";
        case operand::absolute: return hex(o.value);
        case operand::immediate: return "#" + hex(o.value);
        case operand::reg: return register_name(o.value);
        case operand::displacement: {
            const i32 d = static_cast<i32>(o.value << 8) >> 8;
            return "(" + r + (d < 0 ? "-" : "+") + hex(static_cast<u32>(d < 0 ? -d : d)) + ")";
        }
        default: return "?mode" + std::to_string(o.mode);
    }
}

std::string spaced(u32 space, const operand &o) {
    return o.mode == operand::reg || o.mode == operand::immediate ? operand_text(o) : space_name(space) + operand_text(o);
}

const char *jjj_name(u32 jjj, u32 d) {
    static const char *const names[] = {"?", "?", "x", "y", "x0", "y0", "x1", "y1"};
    return jjj < 2 ? (d ? "a" : "b") : names[jjj];
}

const char *data_name(u32 index) {
    static const char *const n[] = {"x0", "x1", "y0", "y1"};
    return n[index & 3];
}
constexpr u8 pairs[16][2]{{0, 0}, {2, 2}, {1, 0}, {3, 2}, {0, 3}, {2, 0}, {1, 2}, {3, 1},
                          {1, 1}, {3, 3}, {0, 1}, {2, 3}, {3, 0}, {0, 2}, {2, 1}, {1, 3}};
std::string alu_text(const alu_operation &alu) {
    const char *destination = alu.accumulator ? "b" : "a";
    if (alu.kind == alu_operation::form::multiply) {
        const auto &p = pairs[alu.source & 7];
        std::string name = (alu.flags & 2) ? "mac" : "mpy";
        if (alu.flags & 1) name += "r";
        return name + " " + ((alu.flags & 4) ? "-" : "") + data_name(p[0]) + "," + data_name(p[1]) + "," + destination;
    }
    static const char *const names[] = {"add", "sub", "tfr", "cmp", "neg", "abs", "not", "clr", "tst", "addr", "addl", "asr", "asl",
        "or", "subl", "subr", "and", "lsr", "lsl", "eor", "ror", "rol", "rnd", "max", "maxm", "adc", "sbc", "cmpm"};
    const std::string name = names[static_cast<u32>(alu.op)];
    switch (alu.op) {
        case alu_op::neg: case alu_op::abs: case alu_op::not_: case alu_op::clr: case alu_op::tst: case alu_op::asr:
        case alu_op::asl: case alu_op::lsr: case alu_op::lsl: case alu_op::ror: case alu_op::rol: case alu_op::rnd:
            return name + " " + destination;
        case alu_op::max: case alu_op::maxm: return name + " a,b";
        case alu_op::addr: case alu_op::addl: case alu_op::subl: case alu_op::subr: return name + " " + (alu.accumulator ? "a" : "b") + "," + destination;
        case alu_op::and_: case alu_op::or_: case alu_op::eor:
            return name + " " + data_name(alu.source == 4 ? 0 : alu.source == 5 ? 2 : alu.source == 6                       ? 1 : 3) + "," + destination;
        default: return name + " " + jjj_name(alu.source, alu.accumulator) + "," + destination;
    }
}

std::string move_text(const transfer &t) {
    static const char *const longs[] = {"a10", "b10", "x", "y", "a", "b", "ab", "ba"};
    switch (t.kind) {
        case transfer::form::none: return "";
        case transfer::form::reg: return register_name(t.source) + "," + register_name(t.reg);
        case transfer::form::immediate: case transfer::form::short_immediate:
            return "#" + hex(t.at.value) + "," + register_name(t.reg);
        case transfer::form::update: return operand_text(t.at);
        case transfer::form::memory: {
            const std::string ea = (t.y ? "y:" : "x:") + operand_text(t.at);
            return t.load ? ea + "," + register_name(t.reg) : register_name(t.reg) + "," + ea;
        }
        case transfer::form::long_memory: {
            const std::string ea = "l:" + operand_text(t.at);
            return t.load ? ea + "," + longs[t.reg & 7] : std::string(longs[t.reg & 7]) + "," + ea;
        }
    }
    return "?";
}
}

std::string disassemble(const instruction &ins, u32 pc) {
    const std::string cc = ins.condition < 16 ? condition_name(ins.condition) : "";
    const auto target = [&](bool relative) -> std::string { return hex(((relative ? pc + ins.target : ins.target)) & 0xffffff); };
    const auto bit_operand = [&] { return "#" + std::to_string(ins.b) + "," + spaced(ins.c, ins.at); };
    switch (ins.kind) {
        case op::nop: return "nop";
        case op::cache: return "cache";
        case op::illegal: return "illegal";
        case op::trap: return "trap" + cc;
        case op::debug: return "debug" + cc;
        case op::halt: return ins.a ? "stop" : "wait";
        case op::dsp_reset: return "reset";
        case op::rts: return "rts";
        case op::rti: return "rti";
        case op::enddo: return "enddo";
        case op::brk: return "brk" + cc;
        case op::jump: {
            const std::string name = (ins.flags & 1) ? (cc.empty() ? "jsr" : "js" + cc) : (cc.empty() ? "jmp" : "j" + cc);
            return name + " " + (ins.a ? operand_text(ins.at) : target(false));
        }
        case op::branch: {
            const std::string name = (ins.flags & 1) ? (cc.empty() ? "bsr" : "bs" + cc) : (cc.empty() ? "bra" : "b" + cc);
            return name + " " + (ins.a ? "r" + std::to_string(ins.b & 7) : target(true));
        }
        case op::bit_branch: {
            std::string name = (ins.flags & 4) ? "b" : "j";
            if (ins.flags & 2) name += "s";
            name += (ins.flags & 1) ? "set" : "clr";
            if ((ins.flags & 4) && !(ins.flags & 2)) name = std::string("br") + ((ins.flags & 1) ? "set" : "clr");
            return name + " " + bit_operand() + "," + target(ins.flags & 4);
        }
        case op::bit_op: {
            static const char *const names[] = {"bclr", "bset", "bchg", "btst"};
            return std::string(names[ins.a & 3]) + " " + bit_operand();
        }
        case op::do_loop:
            return std::string((ins.flags & 1) ? "dor " : "do ") + (ins.a ? "forever" : spaced(ins.c, ins.at)) + "," + target(ins.flags & 1);
        case op::rep: return "rep " + spaced(ins.c, ins.at);
        case op::parallel: {
            std::string text = ins.alu.kind == alu_operation::form::none ? "move" : alu_text(ins.alu);
            if (ins.condition < 16) text += std::string(" if") + cc + (ins.condition_keeps_ccr ? "" : ".u");
            for (const auto &m : ins.moves) if (m.kind != transfer::form::none) text += "  " + move_text(m);
            return text;
        }
        case op::move_disp: {
            const std::string ea = space_name(ins.c) + operand_text(ins.at);
            return "move " + ((ins.flags & 1) ? ea + "," + register_name(ins.a) : register_name(ins.a) + "," + ea);
        }
        case op::movec: {
            const std::string control = register_name(32 + ins.a), other = spaced(ins.c, ins.at);
            return "movec " + ((ins.flags & 1) ? other + "," + control : control + "," + other);
        }
        case op::movem: {
            const std::string p = "p:" + operand_text(ins.at);
            return "movem " + ((ins.flags & 1) ? p + "," + register_name(ins.a) : register_name(ins.a) + "," + p);
        }
        case op::movep: {
            const std::string peripheral = spaced(ins.c, ins.at), other = spaced(ins.b, ins.second);
            return "movep " + ((ins.flags & 1) ? other + "," + peripheral : peripheral + "," + other);
        }
        case op::lua: return "lua " + operand_text(ins.at) + "," + register_name(ins.a);
        case op::lra: return "lra " + (ins.a ? "r" + std::to_string(ins.b & 7) : target(true)) + "," + register_name(ins.c);
        case op::vsl: return std::string("vsl ") + (ins.a ? "b" : "a") + "," + std::to_string(ins.b) + ",l:" + operand_text(ins.at);
        case op::alu_imm: {
            static const char *const names[] = {"add", "?", "or", "eor", "sub", "cmp", "and", "?"};
            return std::string(names[ins.a & 7]) + " #" + hex(ins.imm) + "," + (ins.b ? "b" : "a");
        }
        case op::logic_control: {
            static const char *const regs[] = {"mr", "ccr", "com", "eom"};
            return std::string((ins.flags & 1) ? "ori" : "andi") + " #" + hex(ins.imm) + "," + regs[ins.a & 3];
        }
        case op::shift: {
            static const char *const names[] = {"asl", "asr", "lsl", "lsr"};
            return std::string(names[ins.a & 3]) + " " + ((ins.flags & 2) ? "s" + std::to_string(ins.imm) : "#" + std::to_string(ins.imm)) +
                   "," + (ins.b ? "b" : "a");
        }
        case op::inc_dec: return std::string(ins.a ? "dec " : "inc ") + (ins.b ? "b" : "a");
        case op::div: return std::string("div ") + data_name(ins.a == 0 ? 0 : ins.a == 1 ? 2 : ins.a == 2                  ? 1 : 3) + "," + (ins.b ? "b" : "a");
        case op::norm: return "norm r" + std::to_string(ins.a & 7) + "," + (ins.b ? "b" : "a");
        case op::tcc: {
            std::string text = "t" + cc;
            if (ins.flags & 1) text += std::string(" ") + jjj_name(ins.a, ins.b) + "," + (ins.b ? "b" : "a");
            if (ins.flags & 2) text += " r" + std::to_string(ins.c & 7) + ",r" + std::to_string(ins.imm & 7);
            return text;
        }
        default: {
            static const char *const names[] = {"normf", "clb", "merge", "extract", "insert", "cmpu", "mpy#n", "mpyi", "mpysu", "dmac"};
            const u32 k = static_cast<u32>(ins.kind) - static_cast<u32>(op::normf);
            return std::string(k < 10 ? names[k] : "?") + " a=" + std::to_string(ins.a) + " b=" + std::to_string(ins.b) +
                   " c=" + std::to_string(ins.c) + " f=" + std::to_string(ins.flags) + " imm=" + hex(ins.imm);
        }
    }
}
}
