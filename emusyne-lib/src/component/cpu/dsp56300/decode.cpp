#include "dsp56300.h"

// A word the architecture does not define takes the illegal-instruction exception.
namespace DSP56300 {
namespace {
using op = instruction::op;
constexpr u32 bits(u32 word, u32 high, u32 low) { return (word >> low) & ((1u << (high - low + 1)) - 1); }

constexpr u32 sign_extend(u32 value, u32 width) {
    return (value & (1u << (width - 1))) ? (value | (0xffffffu << width)) & 0xffffff : value;
}

// A six-bit register code (DDDDDD, table 12-14): X0-Y1, A0-B, R, N, M, EP, VBA, SC, SZ, SR, OMR,
// SP, SSH, SSL, LA, LC.
bool register6(u32 code) {
    return (code >= 4 && code < 40) || code == 42 || code == 48 || code == 49 || code >= 56;
}

// The five-bit register codes of the parallel moves, LUA and LRA: X0-Y1, A0-B, R0-R7, N0-N7.
bool register5(u32 code) { return code >= 4 && code < 32; }
// MOVE(C)'s five-bit program-controller codes (the six-bit code less 32): M0-M7, EP, VBA, SC, SZ,
// SR, OMR, SP, SSH, SSL, LA, LC.
bool control5(u32 code) { return code < 8 || code == 10 || code == 16 || code == 17 || code >= 24; }
constexpr u32 ssh6 = 60;
// The data-ALU byte of a parallel instruction: 1QQQdkkk multiplies (k2 negate, k1 accumulate,
// k0 round), else 0JJJdkkk (table 12-20; MAX and MAXM fill JJJ=001 kkk=101). 04, 08 and 0C are
// reserved.
bool decode_alu(u32 low, alu_operation &alu) {
    alu = {};
    if (!low) return true; // MOVE
    const u8 accumulator = static_cast<u8>((low >> 3) & 1);
    if (low & 0x80) {
        alu.kind = alu_operation::form::multiply;
        alu.accumulator = accumulator;
        alu.source = static_cast<u8>((low >> 4) & 7);
        alu.flags = static_cast<u8>(low & 7);
        return true;
    }
    const u32 jjj = (low >> 4) & 7, kkk = low & 7;
    alu.kind = alu_operation::form::alu;
    alu.accumulator = accumulator;
    alu.source = static_cast<u8>(jjj);
    const auto set = [&](alu_op operation) {
        alu.op = operation;
        return true;
    };
    if (jjj == 0) {
        switch (kkk) {
            case 1: return set(alu_op::tfr);
            case 2: return set(alu_op::addr);
            case 3: return set(alu_op::tst);
            case 5: return set(alu_op::cmp);
            case 6: return set(alu_op::subr);
            case 7: return set(alu_op::cmpm);
            default: return false; // 00 is MOVE; 04, 08 and 0C are reserved
        }
    }
    if (jjj == 1) {
        switch (kkk) {
            case 0: return set(alu_op::add);
            case 1: return set(alu_op::rnd);
            case 2: return set(alu_op::addl);
            case 3: return set(alu_op::clr);
            case 4: return set(alu_op::sub);
            case 5: return set(accumulator ? alu_op::max : alu_op::maxm);
            case 6: return set(alu_op::subl);
            default: return set(alu_op::not_);
        }
    }
    if (jjj < 4) {
        static constexpr alu_op x_source[8]{alu_op::add, alu_op::adc, alu_op::asr, alu_op::lsr,
                                            alu_op::sub, alu_op::sbc, alu_op::abs, alu_op::ror};
        static constexpr alu_op y_source[8]{alu_op::add, alu_op::adc, alu_op::asl, alu_op::lsl,
                                            alu_op::sub, alu_op::sbc, alu_op::neg, alu_op::rol};
        return set((jjj == 2 ? x_source : y_source)[kkk]);
    }
    static constexpr alu_op word_source[8]{alu_op::add, alu_op::tfr, alu_op::or_, alu_op::eor,
                                           alu_op::sub, alu_op::cmp, alu_op::and_, alu_op::cmpm};
    return set(word_source[kkk]);
}

u32 accumulators_of(u32 reg) { return reg >= 8 && reg < 16 ? 1u << (reg & 1) : 0; }

u32 accumulators_of_long(u32 lll) {
    switch (lll) {
        case 0: case 4: return 1;
        case 1: case 5: return 2;
        case 6: case 7: return 3;
        default: return 0;
    }
}

u32 parts_of(u32 reg) {
    switch (reg) {
        case 8: case 9: return 4; // A0/B0
        case 10: case 11: return 1; // A2/B2
        case 12: case 13: return 2; // A1/B1
        case 14: case 15: return 7; // A/B
        default: return 0;
    }
}
}

// A parallel instruction may not write one register twice: two moves into the same register, or a
// move into the accumulator the data-ALU operation writes; TST, CMP and CMPM write none; MAX and
// MAXM write B. The one combination the manual describes working is a 24-bit logic operation
// beside a move into the same accumulator's extension or LSP, `or x1,a y1,a0`: those operations
// write only the MSP.
bool core::parallel_destinations_legal(const instruction &ins) {
    u32 written[2]{}, accumulators = 0;
    std::array<u32, 2> parts{};
    for (u32 n = 0; n < 2; ++n) {
        const transfer &t = ins.moves[n];
        const bool writes = t.kind == transfer::form::reg || t.kind == transfer::form::immediate ||
                          t.kind == transfer::form::short_immediate ||
                          ((t.kind == transfer::form::memory || t.kind == transfer::form::long_memory) && t.load);
        if (!writes) continue;
        written[n] = t.kind == transfer::form::long_memory ? 0x100u | t.reg : t.reg + 1u;
        const u32 mask = t.kind == transfer::form::long_memory ? accumulators_of_long(t.reg) : accumulators_of(t.reg);
        if (mask & accumulators) return false;
        accumulators |= mask;
        for (u32 acc = 0; acc < 2; ++acc) if (mask & (1u << acc))
            parts[acc] |= t.kind == transfer::form::long_memory ? 7u : parts_of(t.reg);
    }
    if (written[0] && written[0] == written[1]) return false;
    u32 alu_writes = 0;
    bool msp_only = false;
    if (ins.alu.kind == alu_operation::form::multiply) alu_writes = 1u << ins.alu.accumulator;
    else if (ins.alu.kind == alu_operation::form::alu) {
        switch (ins.alu.op) {
            case alu_op::cmp: case alu_op::tst: case alu_op::cmpm: break;
            case alu_op::max: case alu_op::maxm: alu_writes = 2; break;
            case alu_op::and_: case alu_op::or_: case alu_op::eor: case alu_op::not_:
            case alu_op::lsl: case alu_op::lsr: case alu_op::rol: case alu_op::ror:
                msp_only = true;
                alu_writes = 1u << ins.alu.accumulator;
                break;
            default: alu_writes = 1u << ins.alu.accumulator; break;
        }
    }
    for (u32 acc = 0; acc < 2; ++acc) {
        if (!(alu_writes & accumulators & (1u << acc))) continue;
        if (!msp_only || (parts[acc] & 2)) return false;
    }
    return true;
}

// Parallel instructions: a data move in bits 23-8 beside the data-ALU operation in the low byte.
bool core::decode_parallel(u32 pc, u32 word, bool repeated, instruction &ins, fault &why) const {
    const bool class_two = (word & 0xfe4000) == 0x080000;
    if (word < 0x100000 && !class_two) return false;
    why = fault::none;
    ins.kind = op::parallel;
    if (!decode_alu(word & 0xff, ins.alu)) {
        why = fault::opcode;
        return true;
    }
    const u32 move = word >> 8;
    // MMMRRR: mode 6 is the extension word, as an absolute address (RRR 000) or immediate data
    // (RRR 100, loads only).
    const auto effective = [&](operand &target, u32 mmmrrr, bool absolute_ok, bool immediate_ok) -> bool {
        target.mode = static_cast<u8>(mmmrrr >> 3);
        target.rn = static_cast<u8>(mmmrrr & 7);
        if (target.mode != 6) return true;
        const bool immediate = target.rn == 4;
        if (!(target.rn == 0 && absolute_ok) && !(immediate && immediate_ok)) {
            why = fault::opcode;
            return false;
        }
        if (repeated) {
            why = fault::mode;
            return false;
        }
        if (!read_program((pc + 1) & 0xffffff, target.value)) {
            why = fault::program_address;
            return false;
        }
        target.value &= 0xffffff;
        ins.words = 2;
        target.mode = immediate ? operand::immediate : operand::absolute;
        return true;
    };
    const auto memory = [&](transfer &t, bool y, bool load, u32 reg, u32 mmmrrr, bool long_forms) -> bool {
        t.kind = transfer::form::memory;
        t.y = y;
        t.load = load;
        t.reg = static_cast<u8>(reg);
        if (!effective(t.at, mmmrrr, long_forms, long_forms && load)) return false;
        if (t.at.mode == operand::immediate) t.kind = transfer::form::immediate;
        return true;
    };
    static constexpr u8 x_regs[4] = {4, 5, 14, 15}, y_regs[4] = {6, 7, 14, 15};
    if (class_two) {
        // X:R class II (bit 15 clear): A/B to X:ea while X0 moves into it. R:Y class II (bit 15
        // set): Y0 into A/B while it goes to Y:ea. No absolute or immediate forms.
        const bool y = move & 0x80;
        const u32 acc = 14 + ((move >> 8) & 1);
        if (!memory(ins.moves[0], y, false, acc, move & 63, false)) return true;
        ins.moves[1] = {transfer::form::reg, static_cast<u8>(acc), static_cast<u8>(y ? 6 : 4)};
        return true;
    }
    if ((move >> 12) == 1) {
        // Class I X:R (bit 6 clear): X:ea with X0/X1/A/B, and A/B into Y0/Y1. R:Y (bit 6 set): A/B
        // into X0/X1, and Y:ea with Y0/Y1/A/B.
        const bool load = move & 0x80;
        if (!(move & 0x40)) {
            if (!memory(ins.moves[0], false, load, x_regs[(move >> 10) & 3], move & 63, true)) return true;
            ins.moves[1] = {transfer::form::reg, static_cast<u8>(6 + ((move >> 8) & 1)), static_cast<u8>(14 + ((move >> 9) & 1))};
        } else {
            if (!memory(ins.moves[0], true, load, y_regs[(move >> 8) & 3], move & 63, true)) return true;
            ins.moves[1] = {transfer::form::reg, static_cast<u8>(4 + ((move >> 10) & 1)), static_cast<u8>(14 + ((move >> 11) & 1))};
        }
        return true;
    }
    if ((move >> 13) == 1) {
        if ((move >> 10) == 0x8) {
            // 001000ee eeeddddd: no move (e=d=0), IFcc/IFcc.U (e=1), U (e=2), else R (register to
            // register).
            const u32 e = (move >> 5) & 31, d = move & 31;
            if (!e && !d) return true;
            if (e == 1) {
                if (ins.alu.kind == alu_operation::form::none) {
                    why = fault::opcode;
                    return true;
                }
                ins.condition = static_cast<u8>(d & 15);
                ins.condition_keeps_ccr = !(d & 16);
                return true;
            }
            if (e == 2) {
                ins.moves[0].kind = transfer::form::update;
                ins.moves[0].at.mode = static_cast<u8>((move >> 3) & 3);
                ins.moves[0].at.rn = static_cast<u8>(move & 7);
                return true;
            }
            if (!register5(e) || !register5(d)) {
                why = fault::opcode;
                return true;
            }
            ins.moves[0] = {transfer::form::reg, static_cast<u8>(d), static_cast<u8>(e)};
            return true;
        }
        // 001ddddd iiiiiiii: immediate short data (ddddd is 4-31 here).
        ins.moves[0].kind = transfer::form::short_immediate;
        ins.moves[0].reg = static_cast<u8>((move >> 8) & 31);
        ins.moves[0].at.mode = operand::immediate;
        ins.moves[0].at.value = move & 255;
        return true;
    }
    if ((move >> 14) == 1) {
        // 01dd0ddd / 01dd1ddd: X or Y memory with a five-bit register; register codes 0-3 are
        // instead L: moves, 0100L0LL. W0aaaaaa is an absolute short address.
        const bool load = move & 0x80, y = move & 0x800;
        const u32 reg = ((move >> 9) & 0x18) | ((move >> 8) & 7);
        transfer &t = ins.moves[0];
        const bool long_move = reg < 4;
        if (long_move) {
            t.kind = transfer::form::long_memory;
            t.load = load;
            t.reg = static_cast<u8>((y ? 4 : 0) | ((move >> 8) & 3));
        } else {
            t.kind = transfer::form::memory;
            t.y = y;
            t.load = load;
            t.reg = static_cast<u8>(reg);
        }
        if (!(move & 0x40)) {
            t.at.mode = operand::absolute;
            t.at.value = move & 63;
            return true;
        }
        // L: moves accept every memory-alterable mode, not immediate data.
        if (!effective(t.at, move & 63, true, load && !long_move)) return true;
        if (t.at.mode == operand::immediate) t.kind = transfer::form::immediate;
        return true;
    }
    // 1wmmeeff WrrMMRRR: XY double move. The X transfer uses RRR with MM (00 (Rn), 01 (Rn)+Nn,
    // 10 (Rn)-, 11 (Rn)+); the Y transfer uses rr in the other bank with mm.
    const auto xy_mode = [](u32 mm) -> u8 { return mm ? static_cast<u8>(mm) : static_cast<u8>(4); };
    const u32 rrr = move & 7, rr = (move >> 5) & 3;
    ins.moves[0].kind = transfer::form::memory;
    ins.moves[0].reg = x_regs[(move >> 10) & 3];
    ins.moves[0].load = move & 0x80;
    ins.moves[0].at.mode = xy_mode((move >> 3) & 3);
    ins.moves[0].at.rn = static_cast<u8>(rrr);
    ins.moves[1].kind = transfer::form::memory;
    ins.moves[1].reg = y_regs[(move >> 8) & 3];
    ins.moves[1].y = true;
    ins.moves[1].load = move & 0x4000;
    ins.moves[1].at.mode = xy_mode((move >> 12) & 3);
    ins.moves[1].at.rn = static_cast<u8>((rrr < 4 ? 4 : 0) + rr);
    return true;
}

bool core::decode(u32 pc, u32 word, bool repeated, instruction &ins, fault &why) const {
    ins = instruction{};
    why = fault::none;
    word &= 0xffffff;
    const auto bad = [&] {
        why = fault::opcode;
        return false;
    };
    const auto extension = [&](u32 &value) -> bool {
        if (repeated) {
            why = fault::mode;
            return false;
        }
        if (!read_program((pc + 1) & 0xffffff, value)) {
            why = fault::program_address;
            return false;
        }
        value &= 0xffffff;
        ins.words = 2;
        return true;
    };
    // MMMRRR effective address: modes 0-5 and 7 on Rn; mode 6 is the extension word, RRR 000 an
    // absolute address and RRR 100 immediate data where the instruction may read one.
    const auto effective = [&](operand &target, u32 mmmrrr, bool absolute_ok, bool immediate_ok) -> bool {
        target.mode = static_cast<u8>(mmmrrr >> 3);
        target.rn = static_cast<u8>(mmmrrr & 7);
        if (target.mode != 6) return true;
        if (target.rn == 0 && absolute_ok) {
            if (!extension(target.value)) return false;
            target.mode = operand::absolute;
            return true;
        }
        if (target.rn == 4 && immediate_ok) {
            if (!extension(target.value)) return false;
            target.mode = operand::immediate;
            return true;
        }
        return bad();
    };
    const auto absolute = [](operand &target, u32 address) {
        target.mode = operand::absolute;
        target.value = address & 0xffffff;
    };
    const auto reg = [](operand &target, u32 code) {
        target.mode = operand::reg;
        target.value = code;
    };
    // Bit numbers are five bits (0-23) in every form. The manual's 4-bit `bbbb` rows are typos: its
    // own BCHG D row, its 0-23 range, and the Dolby EP's `bset #20,omr` (0AFA74) use bit 4.
    const auto bit_number = [&](u32 w) -> bool {
        ins.b = static_cast<u8>(w & 31);
        return (w & 31) < 24;
    };
    if (decode_parallel(pc, word, repeated, ins, why)) {
        if (why == fault::none && !parallel_destinations_legal(ins)) why = fault::mode;
        return why == fault::none;
    }
    const u32 top = word >> 16, high = bits(word, 15, 14), mid = bits(word, 15, 8), low = word & 0xff;
    const bool decoded = [&]() -> bool {
    switch (top) {
    case 0x00: {
        switch (word) {
            case 0x000000: ins.kind = op::nop; return true;
            case 0x000001: case 0x000002: case 0x000003: ins.kind = op::cache; return true; // PFLUSHUN, PFREE, PFLUSH
            case 0x000004: ins.kind = op::rti; return true;
            case 0x000005: ins.kind = op::illegal; return true;
            case 0x000006: ins.kind = op::trap; return true;
            case 0x00000c: ins.kind = op::rts; return true;
            case 0x00000e: case 0x00000f: { // PUNLOCKR / PLOCKR xxxx
                u32 unused;
                if (!extension(unused)) return false;
                ins.kind = op::cache;
                return true;
            }
            case 0x000084: ins.kind = op::dsp_reset; return true;
            case 0x000086: ins.kind = op::halt; ins.a = 0; return true; // WAIT
            case 0x000087: ins.kind = op::halt; ins.a = 1; return true; // STOP
            case 0x00008c: ins.kind = op::enddo; return true;
            case 0x000200: ins.kind = op::debug; return true;
            case 0x000202: case 0x000203: { // DOR FOREVER / DO FOREVER, last address
                u32 target;
                if (!extension(target)) return false;
                ins.kind = op::do_loop;
                ins.a = 1;
                ins.flags = word == 0x000202;
                ins.target = target;
                return true;
            }
            default: break;
        }
        if ((word & 0xfffffc) == 0x000008) {
            ins.kind = op::inc_dec;
            ins.a = static_cast<u8>((word >> 1) & 1);
            ins.b = static_cast<u8>(word & 1);
            return true;
        }
        if ((word & 0xfffff0) == 0x000010) { // TRAPcc
            ins.kind = op::trap;
            ins.condition = static_cast<u8>(word & 15);
            return true;
        }
        if ((word & 0xfffff0) == 0x000210) { // BRKcc
            ins.kind = op::brk;
            ins.condition = static_cast<u8>(word & 15);
            return true;
        }
        if ((word & 0xfffff0) == 0x000300) { // DEBUGcc
            ins.kind = op::debug;
            ins.condition = static_cast<u8>(word & 15);
            return true;
        }
        if ((word & 0xff00fc) == 0x0000b8 || (word & 0xff00fc) == 0x0000f8) {
            // ANDI/ORI #xx,EE (MR, CCR, COM, EOM).
            ins.kind = op::logic_control;
            ins.imm = mid;
            ins.a = static_cast<u8>(word & 3);
            ins.flags = (word & 0x40) ? 1 : 0;
            return true;
        }
        if ((word & 0xff8080) == 0x008000) {
            // MOVEP [X or Y]:qq,P:ea and back: 0000 0000 1WMM MRRR 0Sqq qqqq. P:ea takes every
            // memory-alterable mode (absolute, never immediate).
            ins.kind = op::movep;
            ins.c = static_cast<u8>((word >> 6) & 1);
            absolute(ins.at, 0xffff80 | bits(word, 5, 0));
            ins.b = 2;
            ins.flags = static_cast<u8>((word >> 14) & 1);
            return effective(ins.second, bits(word, 13, 8), true, false);
        }
        return bad();
    }
    case 0x01: {
        if (high == 0) {
            if (!(low & 0x80)) {
                // BCLR/BSET #n,[X or Y]:qq: 0000 0001 00qq qqqq 0S?b bbbb (bit 5: set).
                if (!bit_number(word)) return bad();
                ins.kind = op::bit_op;
                ins.a = static_cast<u8>((word >> 5) & 1);
                ins.c = static_cast<u8>((word >> 6) & 1);
                absolute(ins.at, 0xffff80 | bits(word, 13, 8));
                return true;
            }
            if (!(word & 0x2000)) {
                // MPY/MPYR/MAC/MACR (+-)S,#n,D: 0000 0001 000n nnnn 11QQ dkxx.
                if ((low & 0xc0) != 0xc0) return bad();
                ins.kind = op::multiply_n;
                ins.imm = bits(word, 12, 8);
                ins.a = static_cast<u8>(bits(word, 5, 4));
                ins.b = static_cast<u8>((word >> 3) & 1);
                ins.flags = static_cast<u8>(word & 7);
                return true;
            }
            switch (mid) {
                case 0x24: case 0x25: {
                    // DMACss/su/uu: 0000 0001 0010 010s 1sdk QQQQ; ss 00 ss, 10 su, 11 uu, 01 reserved.
                    const u32 ss = (bits(word, 8, 8) << 1) | bits(word, 6, 6);
                    if (ss == 1) return bad();
                    ins.kind = op::dmac;
                    ins.a = static_cast<u8>(word & 15);
                    ins.b = static_cast<u8>((word >> 5) & 1);
                    ins.flags = static_cast<u8>(((word >> 4) & 1) | (ss << 1));
                    return true;
                }
                case 0x26: case 0x27:
                    // MACsu/uu (26) and MPYsu/uu (27): 0000 0001 0010 011m 1sdk QQQQ.
                    ins.kind = op::multiply_su;
                    ins.a = static_cast<u8>(word & 15);
                    ins.b = static_cast<u8>((word >> 5) & 1);
                    ins.flags = static_cast<u8>(((word >> 4) & 1) | (mid == 0x26 ? 2 : 0) | ((word & 0x40) ? 4 : 0));
                    return true;
                default: return bad();
            }
        }
        if (high == 1) {
            if (!(low & 0x80)) {
                // BCHG/BTST #n,[X or Y]:qq: 0000 0001 01qq qqqq 0S?b bbbb (bit 5: test).
                if (!bit_number(word)) return bad();
                ins.kind = op::bit_op;
                ins.a = static_cast<u8>(2 | ((word >> 5) & 1));
                ins.c = static_cast<u8>((word >> 6) & 1);
                absolute(ins.at, 0xffff80 | bits(word, 13, 8));
                return true;
            }
            const u32 kkk = word & 7;
            const bool alu = kkk == 0 || kkk == 2 || kkk == 3 || kkk == 4 || kkk == 5 || kkk == 6;
            if ((low & 0xf0) == 0x80) {
                // ADD/SUB/CMP/AND/OR/EOR #xx,D: 0000 0001 01ii iiii 1000 dkkk.
                if (!alu) return bad();
                ins.kind = op::alu_imm;
                ins.a = static_cast<u8>(kkk);
                ins.b = static_cast<u8>((word >> 3) & 1);
                ins.imm = bits(word, 13, 8);
                return true;
            }
            if (bits(word, 13, 8) == 0 && (low & 0xf0) == 0xc0) {
                // #xxxx: 0000 0001 0100 0000 1100 dkkk.
                if (!alu) return bad();
                u32 value;
                if (!extension(value)) return false;
                ins.kind = op::alu_imm;
                ins.a = static_cast<u8>(kkk);
                ins.b = static_cast<u8>((word >> 3) & 1);
                ins.imm = value;
                ins.flags = 1;
                return true;
            }
            if (bits(word, 13, 8) == 1 && (low & 0xc0) == 0xc0) {
                // MPYI/MPYRI/MACI/MACRI #xxxx,S,D: 0000 0001 0100 0001 11qq dkxx.
                u32 value;
                if (!extension(value)) return false;
                ins.kind = op::multiply_imm;
                ins.imm = value;
                ins.a = static_cast<u8>(bits(word, 5, 4));
                ins.b = static_cast<u8>((word >> 3) & 1);
                ins.flags = static_cast<u8>(word & 7);
                return true;
            }
            return bad();
        }
        if (!(low & 0x80)) {
            // DIV S,D: 0000 0001 1000 0000 01JJ d000. NORM Rn,D: 0000 0001 1101 1RRR 0001 d101.
            if ((word & 0xffffc7) == 0x018040) {
                ins.kind = op::div;
                ins.a = static_cast<u8>(bits(word, 5, 4));
                ins.b = static_cast<u8>((word >> 3) & 1);
                return true;
            }
            if ((word & 0xfff8f7) == 0x01d815) {
                ins.kind = op::norm;
                ins.a = static_cast<u8>(bits(word, 10, 8));
                ins.b = static_cast<u8>((word >> 3) & 1);
                return true;
            }
            return bad();
        }
        // JCLR/JSET (10) and JSCLR/JSSET (11) #n,[X or Y]:qq,xxxx: 0000 0001 1jqq qqqq 1S?b bbbb.
        if (!bit_number(word)) return bad();
        {
            u32 target;
            if (!extension(target)) return false;
            ins.kind = op::bit_branch;
            ins.c = static_cast<u8>((word >> 6) & 1);
            absolute(ins.at, 0xffff80 | bits(word, 13, 8));
            ins.flags = static_cast<u8>(((word >> 5) & 1) | (high == 3 ? 2 : 0));
            ins.target = target;
            return true;
        }
    }
    case 0x02: case 0x03: {
        if (low & 0x80) {
            // MOVE X/Y:(Rn+xxx) short displacement: 0000 001a aaaa aRRR 1aSW DDDD, DDDD a four-bit
            // data-ALU register (X0..B, codes 4-15).
            const u32 disp = (bits(word, 16, 11) << 1) | bits(word, 6, 6);
            const u32 reg = word & 15;
            if (reg < 4) return bad();
            ins.kind = op::move_disp;
            ins.a = static_cast<u8>(reg);
            ins.c = static_cast<u8>((word >> 5) & 1);
            ins.flags = static_cast<u8>((word >> 4) & 1);
            ins.at.mode = operand::displacement;
            ins.at.rn = static_cast<u8>(bits(word, 10, 8));
            ins.at.value = sign_extend(disp, 7);
            return true;
        }
        // Tcc: 0000 0010 CCCC 0000 0JJJ d000 (S1,D1), 0000 0011 CCCC 0ttt 0JJJ dTTT (both),
        // 0000 0010 CCCC 1ttt 0000 0TTT (S2,D2). JJJ: 000 the other accumulator, 100-111 X0/Y0/X1/Y1.
        const u32 jjj = bits(word, 6, 4);
        ins.kind = op::tcc;
        ins.condition = static_cast<u8>(bits(word, 15, 12));
        if (top == 0x02 && !(word & 0x800)) {
            if (bits(word, 10, 8) || (word & 7) || (jjj && jjj < 4)) return bad();
            ins.a = static_cast<u8>(jjj);
            ins.b = static_cast<u8>((word >> 3) & 1);
            ins.flags = 1;
            return true;
        }
        if (top == 0x02) {
            if (word & 0xf8) return bad();
            ins.c = static_cast<u8>(bits(word, 10, 8));
            ins.imm = word & 7;
            ins.flags = 2;
            return true;
        }
        if ((word & 0x800) || (jjj && jjj < 4)) return bad();
        ins.a = static_cast<u8>(jjj);
        ins.b = static_cast<u8>((word >> 3) & 1);
        ins.c = static_cast<u8>(bits(word, 10, 8));
        ins.imm = word & 7;
        ins.flags = 3;
        return true;
    }
    case 0x04: {
        if (high == 0) {
            // LUA/LEA (Rn+aa),D: 0000 0100 00aa aRRR aaaa dddd, dddd 0nnn R / 1nnn N.
            const u32 disp = (bits(word, 13, 11) << 4) | bits(word, 7, 4);
            ins.kind = op::lua;
            ins.at.mode = operand::displacement;
            ins.at.rn = static_cast<u8>(bits(word, 10, 8));
            ins.at.value = sign_extend(disp, 7);
            ins.a = static_cast<u8>(16 + (word & 15));
            return true;
        }
        if (high == 2) {
            // BRCLR/BRSET (bit 7 clear) and BSCLR/BSSET (bit 7 set) #n,[X or Y]:qq,xxxx:
            // 0000 0100 10qq qqqq sS?b bbbb, bit 5 set/clear.
            if (!bit_number(word)) return bad();
            u32 target;
            if (!extension(target)) return false;
            ins.kind = op::bit_branch;
            ins.c = static_cast<u8>((word >> 6) & 1);
            absolute(ins.at, 0xffff80 | bits(word, 13, 8));
            ins.flags = static_cast<u8>(((word >> 5) & 1) | ((word & 0x80) ? 2 : 0) | 4);
            ins.target = target;
            return true;
        }
        const bool w = high == 3; // bit 15: W
        const u32 other = bits(word, 13, 8);
        if ((low & 0xe0) == 0xa0) {
            // MOVE(C) S2,D1 / S1,D2: 0000 0100 W1ee eeee 101d dddd. W=1: eeeeee into the control
            // register (the Dolby EP's 04C8A0 is `movec a0,m0`, 0461A0 `movec m0,m1`).
            if (!register6(other) || !control5(low & 31)) return bad();
            ins.kind = op::movec;
            ins.a = static_cast<u8>(low & 31);
            ins.c = 3;
            reg(ins.at, other);
            ins.flags = w;
            return true;
        }
        if ((low & 0xa0) == 0x80 || (low & 0xa0) == 0x20) {
            // MOVEP X:qq,D (1q0q qqqq) and Y:qq,D (0q1q qqqq): 0000 0100 W1dd dddd. W=1: the
            // register into the peripheral.
            if (!register6(other)) return bad();
            const u32 qq = (bits(word, 6, 6) << 5) | bits(word, 4, 0);
            ins.kind = op::movep;
            ins.c = (low & 0x80) ? 0 : 1;
            absolute(ins.at, 0xffff80 | qq);
            ins.b = 3;
            reg(ins.second, other);
            ins.flags = w;
            return true;
        }
        if ((low & 0xe0) == 0x00) {
            if (!w && !(word & 0x2000)) {
                // LUA/LEA ea,D: 0000 0100 010M MRRR 000d dddd (post-update modes only).
                if (!register5(low & 31)) return bad();
                ins.kind = op::lua;
                ins.at.mode = static_cast<u8>(bits(word, 12, 11));
                ins.at.rn = static_cast<u8>(bits(word, 10, 8));
                ins.a = static_cast<u8>(low & 31);
                return true;
            }
            if (w && bits(word, 13, 11) == 0) {
                // LRA Rn,D: 0000 0100 1100 0RRR 000d dddd.
                if (!register5(low & 31)) return bad();
                ins.kind = op::lra;
                ins.a = 1;
                ins.b = static_cast<u8>(bits(word, 10, 8));
                ins.c = static_cast<u8>(low & 31);
                return true;
            }
            return bad();
        }
        if ((low & 0xe0) == 0x40 && !w && other == 0) {
            // LRA xxxx,D: 0000 0100 0100 0000 010d dddd.
            if (!register5(low & 31)) return bad();
            u32 disp;
            if (!extension(disp)) return false;
            ins.kind = op::lra;
            ins.c = static_cast<u8>(low & 31);
            ins.target = disp;
            return true;
        }
        return bad();
    }
    case 0x05: {
        if (!(low & 0x20)) {
            // Bcc (01), BScc (00), BRA (0000 11) and BSR (0000 10) xxx: 0000 0101 CCCC xxaa aa0a aaaa.
            const u32 kind = bits(word, 11, 10), cccc = bits(word, 15, 12);
            ins.target = sign_extend((bits(word, 9, 6) << 5) | bits(word, 4, 0), 9);
            if (kind == 1) {
                ins.kind = op::branch;
                ins.condition = static_cast<u8>(cccc);
                return true;
            }
            if (kind == 0) {
                ins.kind = op::branch;
                ins.condition = static_cast<u8>(cccc);
                ins.flags = 1;
                return true;
            }
            if (cccc) return bad();
            ins.kind = op::branch;
            ins.flags = kind == 2;
            return true;
        }
        const u32 control = low & 31;
        if (!control5(control)) return bad();
        if ((low & 0xc0) == 0x80) {
            // MOVE(C) #xx,D1: 0000 0101 iiii iiii 101d dddd.
            ins.kind = op::movec;
            ins.a = static_cast<u8>(control);
            ins.c = 3;
            ins.at.mode = operand::immediate;
            ins.at.value = mid;
            ins.flags = 1;
            return true;
        }
        if (low & 0x80) return bad();
        // MOVE(C) with [X or Y]:ea (0000 0101 W1MM MRRR 0S1d dddd) or :aa (W0aa aaaa): every
        // memory mode, and #xxxx into the control register.
        ins.kind = op::movec;
        ins.a = static_cast<u8>(control);
        ins.c = static_cast<u8>((word >> 6) & 1);
        ins.flags = static_cast<u8>((word >> 15) & 1);
        if (word & 0x4000) {
            if (!effective(ins.at, bits(word, 13, 8), true, (word & 0x8000) != 0)) return false;
            if (ins.at.mode == operand::immediate) ins.c = 3;
        } else absolute(ins.at, bits(word, 13, 8));
        return true;
    }
    case 0x06: {
        // DO (00), DOR (01), REP (10): #xxx (0000 0110 iiii iiii 10kk hhhh), [X or Y]:aa
        // (00aa aaaa 0Skk 0000), [X or Y]:ea (01MM MRRR 0Skk 0000), register (11DD DDDD 00kk 0000).
        const u32 kind = bits(word, 5, 4);
        if (kind == 3) return bad();
        if (low & 0x80) {
            if (low & 0x40) return bad();
            ins.at.mode = operand::immediate;
            ins.at.value = mid | (bits(word, 3, 0) << 8);
            ins.c = 3;
        } else {
            if (word & 0x0f) return bad();
            if (high == 3) {
                const u32 source = bits(word, 13, 8);
                // SSH is not a DO/DOR loop count; REP may pop it.
                if ((low & 0x40) || !register6(source) || (source == ssh6 && kind != 2)) return bad();
                reg(ins.at, source);
                ins.c = 3;
            } else if (high == 1) {
                // DO/DOR/REP take the address register indirect modes, not an extension word.
                ins.c = static_cast<u8>((word >> 6) & 1);
                if (!effective(ins.at, bits(word, 13, 8), false, false)) return false;
            } else if (high == 0) {
                ins.c = static_cast<u8>((word >> 6) & 1);
                absolute(ins.at, bits(word, 13, 8));
            } else return bad();
        }
        if (kind == 2) {
            ins.kind = op::rep;
            return true;
        }
        u32 target;
        if (!extension(target)) return false;
        ins.kind = op::do_loop;
        ins.flags = kind == 1;
        ins.target = target;
        return true;
    }
    case 0x07: {
        const bool w = word & 0x8000;
        if (word & 0x4000) {
            if (!(low & 0x80)) {
                // MOVEP X:qq,[X or Y]:ea (and back): 0000 0111 W1MM MRRR 0Sqq qqqq.
                ins.kind = op::movep;
                ins.c = 0;
                absolute(ins.at, 0xffff80 | bits(word, 5, 0));
                ins.b = static_cast<u8>((word >> 6) & 1);
                ins.flags = w;
                if (!effective(ins.second, bits(word, 13, 8), true, w)) return false;
                if (ins.second.mode == operand::immediate) ins.b = 3;
                return true;
            }
            if (low & 0x40) return bad();
            // MOVE(M) S,P:ea and back: 0000 0111 W1MM MRRR 10dd dddd.
            if (!register6(low & 63)) return bad();
            ins.kind = op::movem;
            ins.a = static_cast<u8>(low & 63);
            ins.flags = w;
            return effective(ins.at, bits(word, 13, 8), true, false);
        }
        if (low & 0x80) {
            // MOVEP Y:qq,[X or Y]:ea (and back): 0000 0111 W0MM MRRR 1Sqq qqqq.
            ins.kind = op::movep;
            ins.c = 1;
            absolute(ins.at, 0xffff80 | bits(word, 5, 0));
            ins.b = static_cast<u8>((word >> 6) & 1);
            ins.flags = w;
            if (!effective(ins.second, bits(word, 13, 8), true, w)) return false;
            if (ins.second.mode == operand::immediate) ins.b = 3;
            return true;
        }
        // MOVE(M) S,P:aa and back: 0000 0111 W0aa aaaa 00dd dddd.
        if ((low & 0x40) || !register6(low & 63)) return bad();
        ins.kind = op::movem;
        ins.a = static_cast<u8>(low & 63);
        ins.flags = w;
        absolute(ins.at, bits(word, 13, 8));
        return true;
    }
    case 0x08: case 0x09: {
        // MOVEP [X or Y]:pp (0000 100s W1.. .... xxpp pppp) with [X or Y]:ea (1S), P:ea (01) or a
        // register (00). Bit 14 clear is the X:R/R:Y class II parallel move.
        const bool w = word & 0x8000;
        ins.kind = op::movep;
        ins.c = static_cast<u8>(top & 1);
        absolute(ins.at, 0xffffc0 | bits(word, 5, 0));
        ins.flags = w;
        if (low & 0x80) {
            ins.b = static_cast<u8>((word >> 6) & 1);
            if (!effective(ins.second, bits(word, 13, 8), true, w)) return false;
            if (ins.second.mode == operand::immediate) ins.b = 3;
            return true;
        }
        if (low & 0x40) {
            ins.b = 2;
            return effective(ins.second, bits(word, 13, 8), true, false);
        }
        const u32 other = bits(word, 13, 8);
        if (!register6(other)) return bad();
        ins.b = 3;
        reg(ins.second, other);
        return true;
    }
    case 0x0a: case 0x0b: {
        const bool second_set = top & 1; // 0B: BCHG/BTST, JSCLR/JSSET, JSR/JScc, PLOCK, VSL B
        if (high == 3) {
            const u32 kind = bits(word, 7, 5), field = bits(word, 13, 8);
            if (kind < 4) {
                // Register forms: 000 JCLR/JSCLR, 001 JSET/JSSET, 010 BCLR/BCHG, 011 BSET/BTST.
                if (!register6(field) || !bit_number(word)) return bad();
                reg(ins.at, field);
                ins.c = 3;
                if (kind >= 2) {
                    ins.kind = op::bit_op;
                    ins.a = static_cast<u8>((second_set ? 2 : 0) | (kind & 1));
                    return true;
                }
                u32 target;
                if (!extension(target)) return false;
                ins.kind = op::bit_branch;
                ins.flags = static_cast<u8>((kind & 1) | (second_set ? 2 : 0));
                ins.target = target;
                return true;
            }
            if (kind == 4 && (low & 31) <= 1) {
                // JMP/JSR ea (1000 0000), PUNLOCK/PLOCK ea (1000 0001): memory-alterable modes.
                if (!effective(ins.at, field, true, false)) return false;
                if (low & 1) {
                    ins.kind = op::cache;
                    ins.a = 1;
                    return true;
                }
                ins.kind = op::jump;
                ins.a = 1;
                ins.flags = second_set;
                return true;
            }
            if (kind == 5 && !(low & 0x10)) {
                // Jcc/JScc ea: 1010 CCCC.
                if (!effective(ins.at, field, true, false)) return false;
                ins.kind = op::jump;
                ins.a = 1;
                ins.flags = second_set;
                ins.condition = static_cast<u8>(low & 15);
                return true;
            }
            if (kind == 6 && !(low & 0x0f)) {
                // VSL S,i,L:ea: 0000 101S 11MM MRRR 110i 0000.
                if (!effective(ins.at, field, true, false)) return false;
                ins.kind = op::vsl;
                ins.a = static_cast<u8>(top & 1);
                ins.b = static_cast<u8>((word >> 4) & 1);
                return true;
            }
            return bad();
        }
        // Memory forms: 01 ea, 00 aa, 10 pp. Bit 7: jump; bit 6: X/Y; bit 5: set / second operation.
        if (high == 1 && (low & 0x80) && bits(word, 13, 11) == 6) {
            // A jump's own extension word leaves its ea no absolute form. That encoding space is
            // MOVE X:(Rn+xxxx) (0A) and Y:(Rn+xxxx) (0B): 0000 101s 0111 0RRR 1WDD DDDD. (The
            // Dolby EP's 0B74C4 is `move y:(r4+$0f16),x0`, not a jump to its own data address.)
            const u32 other = low & 63;
            if (!register6(other)) return bad();
            u32 disp;
            if (!extension(disp)) return false;
            ins.kind = op::move_disp;
            ins.a = static_cast<u8>(other);
            ins.c = static_cast<u8>(top & 1);
            ins.flags = static_cast<u8>((low >> 6) & 1);
            ins.at.mode = operand::displacement;
            ins.at.rn = static_cast<u8>(bits(word, 10, 8));
            ins.at.value = disp;
            return true;
        }
        if (!bit_number(word)) return bad();
        ins.c = static_cast<u8>((word >> 6) & 1);
        const u32 address = bits(word, 13, 8);
        if (high == 1) {
            // Bit operations take every memory-alterable mode, the absolute address included.
            if (!effective(ins.at, address, !(low & 0x80), false)) return false;
        } else if (high == 0) absolute(ins.at, address);
        else absolute(ins.at, 0xffffc0 | address);
        if (low & 0x80) {
            u32 target;
            if (!extension(target)) return false;
            ins.kind = op::bit_branch;
            ins.flags = static_cast<u8>(((word >> 5) & 1) | (second_set ? 2 : 0));
            ins.target = target;
            return true;
        }
        ins.kind = op::bit_op;
        ins.a = static_cast<u8>((second_set ? 2 : 0) | ((word >> 5) & 1));
        return true;
    }
    case 0x0c: {
        if (!(word & 0xf000)) { // JMP xxx
            ins.kind = op::jump;
            ins.target = word & 0xfff;
            return true;
        }
        if (bits(word, 15, 12) == 1) {
            // The data-ALU extensions, 0000 1100 0001 ....
            switch (bits(word, 11, 8)) {
                case 0xc: case 0xd:
                    // ASR (c) / ASL (d) #ii,S2,D: 0000 1100 0001 110a Siii iiiD.
                    ins.kind = op::shift;
                    ins.a = bits(word, 11, 8) == 0xd ? 0 : 1;
                    ins.c = static_cast<u8>((word >> 7) & 1);
                    ins.b = static_cast<u8>(word & 1);
                    ins.imm = bits(word, 6, 1);
                    return true;
                case 0xe: {
                    const u32 sss = bits(word, 3, 1);
                    if ((low & 0xe0) == 0x40 || (low & 0xe0) == 0x60) {
                        // ASL (010) / ASR (011) S1,S2,D: 0000 1100 0001 1110 01aS sssD.
                        if (sss < 2) return bad();
                        ins.kind = op::shift;
                        ins.a = (low & 0x20) ? 1 : 0;
                        ins.c = static_cast<u8>((word >> 4) & 1);
                        ins.b = static_cast<u8>(word & 1);
                        ins.imm = sss;
                        ins.flags = 2;
                        return true;
                    }
                    if (low & 0x80) {
                        // LSL (10) / LSR (11) #ii,D: 0000 1100 0001 1110 1aii iiiD.
                        ins.kind = op::shift;
                        ins.a = (low & 0x40) ? 3 : 2;
                        ins.b = static_cast<u8>(word & 1);
                        ins.imm = bits(word, 5, 1);
                        return true;
                    }
                    switch (low & 0xf0) {
                        case 0x10: case 0x30: // LSL (0001) / LSR (0011) S,D
                            if (sss < 2) return bad();
                            ins.kind = op::shift;
                            ins.a = (low & 0x20) ? 3 : 2;
                            ins.b = static_cast<u8>(word & 1);
                            ins.imm = sss;
                            ins.flags = 2;
                            return true;
                        case 0x20: // NORMF S,D: 0010 sssD
                            if (sss < 2) return bad();
                            ins.kind = op::normf;
                            ins.a = static_cast<u8>(sss);
                            ins.b = static_cast<u8>(word & 1);
                            return true;
                        case 0x00: // CLB S,D: 0000 00SD
                            if (low & 0x0c) return bad();
                            ins.kind = op::clb;
                            ins.a = static_cast<u8>((word >> 1) & 1);
                            ins.b = static_cast<u8>(word & 1);
                            return true;
                        default: return bad();
                    }
                }
                case 0xf: {
                    // CMPU S1,S2: 0000 1100 0001 1111 1111 gggd (ggg 000 the other accumulator,
                    // 100-111 X0/Y0/X1/Y1).
                    const u32 ggg = bits(word, 3, 1);
                    if ((low & 0xf0) != 0xf0 || (ggg && ggg < 4)) return bad();
                    ins.kind = op::cmpu;
                    ins.a = static_cast<u8>(ggg);
                    ins.b = static_cast<u8>(word & 1);
                    return true;
                }
                case 0x8: case 0xa: {
                    // EXTRACT/EXTRACTU (bit 7) #CO,S2,D (18, u00s 000D) and S1,S2,D (1A, u00s SSSD).
                    const bool control_register = bits(word, 11, 8) == 0xa;
                    const u32 sss = bits(word, 3, 1);
                    if (low & 0x60) return bad();
                    if (control_register ? sss < 2 : sss != 0) return bad();
                    ins.kind = op::extract;
                    ins.flags = static_cast<u8>(((word >> 7) & 1) | (control_register ? 0 : 2));
                    ins.a = static_cast<u8>(sss);
                    ins.c = static_cast<u8>((word >> 4) & 1);
                    ins.b = static_cast<u8>(word & 1);
                    if (!control_register) {
                        u32 value;
                        if (!extension(value)) return false;
                        ins.imm = value;
                    }
                    return true;
                }
                case 0x9: case 0xb: {
                    // INSERT #CO,S2,D (19, 0qqq 000D) and S1,S2,D (1B, 0qqq SSSD); MERGE S,D (1B, 1000 SSSD).
                    const bool control_register = bits(word, 11, 8) == 0xb;
                    const u32 qqq = bits(word, 6, 4), sss = bits(word, 3, 1);
                    if (low & 0x80) {
                        if (!control_register || qqq || sss < 2) return bad();
                        ins.kind = op::merge;
                        ins.a = static_cast<u8>(sss);
                        ins.b = static_cast<u8>(word & 1);
                        return true;
                    }
                    if (qqq < 2 || (control_register ? sss < 2 : sss != 0)) return bad();
                    ins.kind = op::insert;
                    ins.flags = control_register ? 0 : 2;
                    ins.a = static_cast<u8>(sss);
                    ins.c = static_cast<u8>(qqq);
                    ins.b = static_cast<u8>(word & 1);
                    if (!control_register) {
                        u32 value;
                        if (!extension(value)) return false;
                        ins.imm = value;
                    }
                    return true;
                }
                default: return bad();
            }
        }
        if (!(word & 0x8000)) return bad();
        [[fallthrough]];
    }
    case 0x0d: {
        if (top == 0x0d) {
            if (!(word & 0xf000)) { // JSR xxx
                ins.kind = op::jump;
                ins.flags = 1;
                ins.target = word & 0xfff;
                return true;
            }
            if (bits(word, 15, 11) == 2 || bits(word, 15, 11) == 3) {
                // Bcc (0100 CCCC), BScc (0000 CCCC), BRA (1100 0000), BSR (1000 0000): xxxx
                // (0000 1101 0001 0000) or Rn (0000 1101 0001 1RRR).
                const bool rn = word & 0x800;
                if (!rn && bits(word, 10, 8)) return bad();
                const u32 kind = bits(word, 7, 4), cccc = word & 15;
                ins.kind = op::branch;
                ins.a = rn;
                ins.b = static_cast<u8>(bits(word, 10, 8));
                if (kind == 4 || kind == 0) {
                    ins.condition = static_cast<u8>(cccc);
                    ins.flags = kind == 0;
                } else if ((kind == 0xc || kind == 0x8) && !cccc) ins.flags = kind == 8;
                else return bad();
                if (!rn) {
                    u32 disp;
                    if (!extension(disp)) return false;
                    ins.target = disp;
                }
                return true;
            }
            if (!(word & 0x8000)) return bad();
        }
        // BRCLR/BRSET (0C) and BSCLR/BSSET (0D): 0000 110s 10MM MRRR 0S?b bbbb (ea),
        // 10aa aaaa 1S?b bbbb (aa), 11pp pppp 0S?b bbbb (pp), 11DD DDDD 10?b bbbb (register).
        if (!bit_number(word)) return bad();
        ins.kind = op::bit_branch;
        ins.flags = static_cast<u8>(((word >> 5) & 1) | (top == 0x0d ? 2 : 0) | 4);
        const u32 field = bits(word, 13, 8);
        if (high == 2) {
            ins.c = static_cast<u8>((word >> 6) & 1);
            if (low & 0x80) absolute(ins.at, field);
            else if (!effective(ins.at, field, false, false)) return false;
        } else if (!(low & 0x80)) {
            ins.c = static_cast<u8>((word >> 6) & 1);
            absolute(ins.at, 0xffffc0 | field);
        } else {
            if ((low & 0x40) || !register6(field)) return bad();
            reg(ins.at, field);
            ins.c = 3;
        }
        u32 disp;
        if (!extension(disp)) return false;
        ins.target = disp;
        return true;
    }
    case 0x0e: // Jcc xxx
        ins.kind = op::jump;
        ins.condition = static_cast<u8>(bits(word, 15, 12));
        ins.target = word & 0xfff;
        return true;
    case 0x0f: // JScc xxx
        ins.kind = op::jump;
        ins.flags = 1;
        ins.condition = static_cast<u8>(bits(word, 15, 12));
        ins.target = word & 0xfff;
        return true;
    }
    return bad();
    }();
    if (!decoded) return false;
    if (repeated) {
        // REP repeats one single-word instruction; it may not repeat a change of flow, a loop
        // control, a return, an exception source or a halt (appendix A.3.8).
        switch (ins.kind) {
            case op::jump: case op::branch: case op::bit_branch: case op::do_loop: case op::rep:
            case op::enddo: case op::brk: case op::rts: case op::rti: case op::trap: case op::halt:
                why = fault::mode;
                return false;
            default: break;
        }
    }
    return true;
}
}
