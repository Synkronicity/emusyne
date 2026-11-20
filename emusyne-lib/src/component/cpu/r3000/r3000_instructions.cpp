//
// Created by . on 2/11/25.
//

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include "helpers/intrinsics.h"
#include "r3000.h"
#include "r3000_instructions.h"
#include "gte.h"

#define BADINS printf("\nUNIMPLEMENTED INSTRUCTION!"); assert(1==2)

// ranch_delay and cop0 default to 0
namespace R3000 {
static constexpr char reg_alias_arr[33][12] = {
        "r0", "at", "v0", "v1",
        "a0", "a1", "a2", "a3",
        "t0", "t1", "t2", "t3",
        "t4", "t5", "t6", "t7",
        "s0", "s1", "s2", "s3",
        "s4", "s5", "s6", "s7",
        "t8", "t9", "k0", "k1",
        "gp", "sp", "fp", "ra",
        "unknown reg"
};

void core::COP_write_reg(u32 COP, u32 num, u32 val)
{
    switch(COP) {
        case 0:
            // TODO: add 1-cycle delay
            regs.COP0[num] = val;
            if (num == 12) {
                if (update_sr) update_sr(update_sr_ptr, this, val);
            }
            return;
        case 2:
            gte.write_reg(num, val);
            return;
        default:
            printf("\nwrite to unimplemented COP %d", COP);
    }
}

u32 core::COP_read_reg(u32 COP, u32 num)
{
    switch(COP) {
        case 0:
            return regs.COP0[num];
        case 2:
            return gte.read_reg(num);
        default:
            printf("\nread from unimplemented COP %d", COP);
            return 0xFF;
    }
}


// default link reg to 31

void core::branch(i64 rel, bool doit, bool link, u32 link_reg)
{
    delay.branch[1].slot = true;
    delay.branch[1].taken = doit;
    delay.branch[1].target = regs.PC_next + rel;

    if (link) {
        fs_reg_write(link_reg, regs.PC_next+4);
    }
}

void core::jump(u32 new_addr, bool link, u32 link_reg)
{
    delay.branch[1].slot = delay.branch[1].taken = true;
    delay.branch[1].target = new_addr;

    if (link)
        fs_reg_write(link_reg, regs.PC_next+4);
}

u32 core::fs_reg_delay_read(i32 target) {
    if (delay.load[0].target == target) {
        u32 v = delay.load[0].value;
        delay.load[0] = {};
        return v;
    }
    return regs.R[target];
}
    
template<bool do_debug> void core::fNA(u32 opcode, OPCODE *op)
{
    printf("\nBAD INSTRUCTION %08x AT PC(+4) %08x cycle:%lld", opcode, regs.PC, current_clock());
    dbg_break("BAD INSTRUCTIONN", 0);
}

template<bool do_debug> void core::fSLL(u32 opcode, OPCODE *op)
{
    if (opcode == 0) {
        return;
    }
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;
    u32 imm5 = (opcode >> 6) & 0x1F;

    fs_reg_write(rd, regs.R[rt] << imm5);
}

template<bool do_debug> void core::fSRL(u32 opcode, OPCODE *op)
{
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;
    u32 imm5 = (opcode >> 6) & 0x1F;

    fs_reg_write(rd, regs.R[rt] >> imm5);
}

template<bool do_debug> void core::fSRA(u32 opcode, OPCODE *op)
{
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;
    u32 imm5 = (opcode >> 6) & 0x1F;

    fs_reg_write(rd, static_cast<u32>(static_cast<i32>(regs.R[rt]) >> imm5));
}

template<bool do_debug> void core::fSLLV(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;

    fs_reg_write(rd, regs.R[rt] << (regs.R[rs] & 0x1F));
}

template<bool do_debug> void core::fSRLV(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;

    fs_reg_write(rd, regs.R[rt] >> (regs.R[rs] & 0x1F));
}

template<bool do_debug> void core::fSRAV(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;

    fs_reg_write(rd, static_cast<u32>(static_cast<i32>(regs.R[rt]) >> (regs.R[rs] & 0x1F)));
}

#define DEFAULT_LINKREG 31

template<bool do_debug> void core::fJR(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    jump(regs.R[rs], false, DEFAULT_LINKREG);
}

template<bool do_debug> void core::fJALR(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;
    jump(regs.R[rs], true, rd);
}

template<bool do_debug> void core::fSYSCALL(u32 opcode, OPCODE *op)
{
    exception<do_debug>(8, 0);
}

template<bool do_debug> void core::fBREAK(u32 opcode, OPCODE *op)
{
    exception<do_debug>(9, 0);
}

void core::wait_for(u64 timecode)
{
    u64 current = *clock + *waitstates;
    if (current < timecode) {
        *waitstates += (timecode - current) - 1;
    }
}

template<bool do_debug> void core::fMFHI(u32 opcode, OPCODE *op)
{
    u32 rd = (opcode >> 11) & 0x1F;

    wait_for(multiplier.clock_end);
    multiplier.finish();
    fs_reg_write(rd, multiplier.hi);
}

template<bool do_debug> void core::fMFLO(u32 opcode, OPCODE *op)
{
    u32 rd = (opcode >> 11) & 0x1F;

    wait_for(multiplier.clock_end);
    multiplier.finish();
    fs_reg_write(rd, multiplier.lo);
}

template<bool do_debug> void core::fMTHI(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;

    wait_for(multiplier.clock_end);
    multiplier.hi = regs.R[rs];
}

template<bool do_debug> void core::fMTLO(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;

    wait_for(multiplier.clock_end);
    multiplier.lo = regs.R[rs];
}

template<bool do_debug> void core::fMULT(u32 opcode, OPCODE *op)
{
    // SIGNED multiply
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    wait_for(multiplier.clock_end);

    i32 o1 = static_cast<i32>(regs.R[rs]);
    u32 spd;
    if (o1 < 0) spd = (o1 >= -2048) ? 6 : ((o1 >= -1048576) ? 9 : 13);
    else spd = (o1 < 0x800) ? 6 : ((o1 < 0x100000) ? 9 : 13);

    multiplier.set(0, 0, static_cast<u32>(o1), regs.R[rt], 0, spd, current_clock());
}

template<bool do_debug> void core::fMULTU(u32 opcode, OPCODE *op)
{
    // UNSIGNED multiply
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    wait_for(multiplier.clock_end);

    u32 o1 = regs.R[rs];
    u32 spd = (o1 < 0x800) ? 6 : ((o1 < 0x100000) ? 9 : 13);

    multiplier.set(0, 0, o1, regs.R[rt], 1, spd, current_clock());
}

template<bool do_debug> void core::fDIV(u32 opcode, OPCODE *op)
{
    // SIGNED divide
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    wait_for(multiplier.clock_end);

    multiplier.set(0, 0, regs.R[rs], regs.R[rt], 2, 36, current_clock());
}

template<bool do_debug> void core::fDIVU(u32 opcode, OPCODE *op)
{
    // UNSIGNED divide
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    wait_for(multiplier.clock_end);

    multiplier.set(0, 0, regs.R[rs], regs.R[rt], 3, 36, current_clock());
}

template<bool do_debug> void core::fADD(u32 opcode, OPCODE *op)
{
    //   001xxx | rs   | rt   | <--immediate16bit--> | alu-imm
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;
    int r;
    if (sadd_overflow(regs.R[rs], regs.R[rt], &r)) {
        exception<do_debug>(0xC, 0);
        return;
    }
    fs_reg_write(rd, r);

}

template<bool do_debug> void core::fADDU(u32 opcode, OPCODE *op)
{
    //   001xxx | rs   | rt   | <--immediate16bit--> | alu-imm
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;

    fs_reg_write(rd, regs.R[rs] + regs.R[rt]);
}

template<bool do_debug> void core::fSUB(u32 opcode, OPCODE *op)
{
    //   001xxx | rs   | rt   | <--immediate16bit--> | alu-imm
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;
    int r;
    if (ssub_overflow(regs.R[rs], regs.R[rt], &r)) {
        exception<do_debug>(0xC, 0);
        return;
    }

    fs_reg_write(rd, r);
}

template<bool do_debug> void core::fSUBU(u32 opcode, OPCODE *op)
{
    //   001xxx | rs   | rt   | <--immediate16bit--> | alu-imm
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;

    fs_reg_write(rd, regs.R[rs] - static_cast<i32>(regs.R[rt]));
}

template<bool do_debug> void core::fAND(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;

    fs_reg_write(rd, regs.R[rs] & regs.R[rt]);
}

template<bool do_debug> void core::fOR(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;

    fs_reg_write(rd, regs.R[rs] | regs.R[rt]);
}

template<bool do_debug> void core::fXOR(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;

    fs_reg_write(rd, regs.R[rs] ^ regs.R[rt]);
}

template<bool do_debug> void core::fNOR(u32 opcode, OPCODE *op) {
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;

    fs_reg_write(rd, (regs.R[rs] | regs.R[rt]) ^ 0xFFFFFFFF);
}

template<bool do_debug> void core::fSLT(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;

    fs_reg_write(rd, +(static_cast<i32>(regs.R[rs]) < static_cast<i32>(regs.R[rt])));
}

template<bool do_debug> void core::fSLTU(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;

    fs_reg_write(rd, +(regs.R[rs] < regs.R[rt]));
}

template<bool do_debug> void core::fBcondZ(u32 opcode, OPCODE *op) {
    u32 rs = (opcode >> 21) & 0x1F;
    u32 w = (opcode >> 16) & 0x1F;
    if ((w < 0x10) || (w > 0x11)) w &= 1;
    i32 imm = opcode & 0xFFFF;
    imm = sign_extend<16>(imm);
    u32 take = regs.R[rs] >> 31;
    bool link = false;
    switch (w) {
        case 0: // BLTZ
            break;
        case 1: // BGEZ
            take ^= 1;
            break;
        case 0x10: // BLTZAL
            link = true;
            break;
        case 0x11: // BGEZAL
            take ^= 1;
            link = true;
            break;
        default:
            printf("\nBad B..Z instruction! %08x", opcode);
            return;
    }
    branch(imm * 4, take, link, DEFAULT_LINKREG);
}

template<bool do_debug> void core::fJ(u32 opcode, OPCODE *op)
{
//  00001x | <---------immediate26bit---------> | j/jal
    jump((regs.PC_next & 0xF0000000) + ((opcode & 0x3FFFFFF) << 2), false, DEFAULT_LINKREG);
}

template<bool do_debug> void core::fJAL(u32 opcode, OPCODE *op)
{

//  00001x | <---------immediate26bit---------> | j/jal
    jump((regs.PC_next & 0xF0000000) + ((opcode & 0x3FFFFFF) << 2), true, DEFAULT_LINKREG);
}

template<bool do_debug> void core::fBEQ(u32 opcode, OPCODE *op)
{
    branch(
                 (static_cast<u32>(static_cast<i16>(opcode & 0xFFFF))*4),
                 regs.R[(opcode >> 21) & 0x1F] == regs.R[(opcode >> 16) & 0x1F],
                 false, DEFAULT_LINKREG);
}

template<bool do_debug> void core::fBNE(u32 opcode, OPCODE *op)
{
    // 00010x | rs   | rt   | <--immediate16bit--> |
    branch(
                 (static_cast<u32>(static_cast<i16>(opcode & 0xFFFF))*4),
                 regs.R[(opcode >> 21) & 0x1F] != regs.R[(opcode >> 16) & 0x1F],
                 false, DEFAULT_LINKREG);
}

template<bool do_debug> void core::fBLEZ(u32 opcode, OPCODE *op)
{
    // 00010x | rs   | rt   | <--immediate16bit--> |
    branch(
                 (static_cast<u32>(static_cast<i16>(opcode & 0xFFFF))*4),
                 static_cast<i32>(regs.R[(opcode >> 21) & 0x1F]) <= 0,
                 false, DEFAULT_LINKREG);
}

template<bool do_debug> void core::fBGTZ(u32 opcode, OPCODE *op)
{
    // 00010x | rs   | rt   | <--immediate16bit--> |
    branch(
                 (static_cast<u32>(static_cast<i16>(opcode & 0xFFFF))*4),
                 static_cast<i32>(regs.R[(opcode >> 21) & 0x1F]) > 0,
                 false, DEFAULT_LINKREG);
}

template<bool do_debug> void core::fADDI(u32 opcode, OPCODE *op)
{
    //   001xxx | rs   | rt   | <--immediate16bit--> | alu-imm
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm = opcode & 0xFFFF;
    imm = sign_extend<16>(imm);
    int r;
    if (sadd_overflow(regs.R[rs], imm, &r)) {
        exception<do_debug>(0xC, 0);
        return;
    }

    // TODO: add overflow trap
    fs_reg_write(rt, regs.R[rs] + imm);
}

template<bool do_debug> void core::fADDIU(u32 opcode, OPCODE *op) {
    //   001xxx | rs   | rt   | <--immediate16bit--> | alu-imm
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));

    fs_reg_write(rt, regs.R[rs] + (u32)imm);
}

template<bool do_debug> void core::fSLTI(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    i32 imm16 = static_cast<i16>(opcode & 0xFFFF); // sign-extend

    fs_reg_write(rt, +(static_cast<i32>(regs.R[rs]) < imm16));
}

template<bool do_debug> void core::fSLTIU(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF)); // sign-extend

    // unary operator converts to 0/1
    fs_reg_write(rt, +(regs.R[rs] < imm16));
}

template<bool do_debug> void core::fANDI(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = opcode & 0xFFFF;

    fs_reg_write(rt, imm16 & regs.R[rs]);
}

template<bool do_debug> void core::fORI(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = opcode & 0xFFFF;

    fs_reg_write(rt, imm16 | regs.R[rs]);
}

template<bool do_debug> void core::fXORI(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = opcode & 0xFFFF;

    fs_reg_write(rt, imm16 ^ regs.R[rs]);
}

template<bool do_debug> void core::fLUI(u32 opcode, OPCODE *op)
{
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = opcode & 0xFFFF;

    fs_reg_write(rt, imm16 << 16);
}

void core::fMFC(u32 opcode, OPCODE *op, u32 copnum)
{
    // move FROM co
    // rt = cop[rd]
    idle(6);
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;
    fs_reg_delay(rt, COP_read_reg(copnum, rd));
}

void core::fMTC(u32 opcode, OPCODE *op, u32 copnum)
{
    // move TO co
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;
    // cop[rd] = reg[rt]
    COP_write_reg(copnum, rd, regs.R[rt]);
}

template<bool do_debug> void core::fCOP0_RFE(u32 opcode, OPCODE *op)
{
    // move FROM co
    // rt = cop[rd]
    // The RFE opcode moves some bits in cop0r12 (SR): bit2-3 are copied to bit0-1, all other bits (including bit4-5) are left unchanged.
    u32 r12 = COP_read_reg(0, RCR_SR);
    // bit4-5 are copied to bit2-3
    u32 b23 = (r12 >> 2) & 0x0C; // Move from 4-5 to 2-3
    u32 b01 = (r12 >> 2) & 3; // Move from 2-3 to 0-1
    COP_write_reg(0, 12, (r12 & 0xFFFFFFF0) | b01 | b23);
    if (update_sr) update_sr(update_sr_ptr, this, regs.COP0[RCR_SR]);
    if constexpr (do_debug) {
        if (dbg.dvptr) {
            if (dbg.dvptr->id_break[trace.rfe_id]) {
                dbg_break("RFE!", *clock);
            }
            if (dbg.dvptr->ids_enabled[trace.rfe_id]) {
                trace.str.quickempty();
                trace.str.sprintf("RFE");
                dbg.dvptr->add_printf(trace.rfe_id, *clock, DBGLS_TRACE, "%s", trace.str.ptr);
            }
        }
    }
}

template<bool do_debug> void core::fCOP(u32 opcode, OPCODE *op)
{
    u32 copnum = (opcode >> 26) & 3;

    // Opcode 0x10 is cop0, then just take the value of rs. 0 is mfc0, 4 is mtc0, and 0x10 is rfe
    u32 opc = (opcode >> 26) & 0x1F;
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 rd = (opcode >> 11) & 0x1F;
    // Opcode 0x10 is cop0, then just take the value of rs. 0 is mfc0, 4 is mtc0, and 0x10 is rfe

    if (copnum == 0) {
        // Cop0 decoding easy
        if (opc == 0x10) {
            switch (rs) {
                case 0:
                    fMFC(opcode, op, 0);
                    return;
                case 4:
                    fMTC(opcode, op, 0);
                    return;
                case 0x10:
                    fCOP0_RFE<do_debug>(opcode, op);
                    return;
                default: break;
            }
        }
        printf("\nBAD COP0 INSTRUCTION! %08x", opcode);
    }
    else {
        if (copnum != 2) {
            printf("\nBAD COP INS? %08x", opcode);
            exception<do_debug>(8, 0);
            return;
        }
        if (opcode & 0x2000000) {
            wait_for(gte.clock_end);
            gte.command(opcode, current_clock());
            return;
        }
        u32 bits5 = (opcode >> 21) & 0x1F;
        u32 low6 = (opcode & 0x3F);
        if (low6 != 0) { // TLBxxx, RFE (which is only COP0?)
            printf("\nBAD COP INSTRUCTION3 %08x", opcode);
            return;
        }
        wait_for(gte.clock_end);
        switch(bits5) {
            case 0: // MFCn rt = dat
                if (rt != 0) regs.R[rt] = gte.read_reg(rd);
                return;
            case 2: // CFCn rt = cnt
                if (rt != 0) regs.R[rt] = gte.read_reg(rd+32);
                return;
            case 4: // MTCn  dat = rt
                gte.write_reg(rd, regs.R[rt]);
                return;
            case 6: // CTCn  cnt = rt
                gte.write_reg(rd+32, regs.R[rt]);
                return;
            default:
                printf("\nUNKNOWN COP INSTRUCTION %08x", opcode);
        }
    }
}

template<bool do_debug> void core::fLB(u32 opcode, OPCODE *op)
{
    //lb  rt,imm(rs)    rt=[imm+rs]  ;byte sign-extended
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;

    u32 rd = bus_read<do_debug>(addr, 1) & 0xFF;
    rd = sign_extend<8>(rd);
    fs_reg_delay(rt, rd);
}

template<bool do_debug> void core::fLH(u32 opcode, OPCODE *op)
{
    //lb  rt,imm(rs)    rt=[imm+rs]  ;byte sign-extended
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;

    if (addr & 1) {
        exception<do_debug>(4, 0);
        return;
    }

    u32 rd = bus_read<do_debug>(addr, 2) & 0xFFFF;
    rd = sign_extend<16>(rd);

    //rd = (u32)((rd << 16) >> 16);
    fs_reg_delay(rt, rd);
}

template<bool do_debug> void core::fLWL(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;

    // Fetch register from delay if it's there, and also clobber it
    u32 data = fs_reg_delay_read(rt);
    switch (addr & 3) {
        case 0:
            data &= 0x00FFFFFF;
            data |= (bus_read<do_debug>((addr & ~3) | 0, 1) & 0xFF) << 24;
            break;
        case 1:
            data &= 0x0000FFFF;
            data |= (bus_read<do_debug>((addr & ~3) | 0, 2) & 0xFFFF) << 16;
            break;
        case 2:
            data &= 0x000000FF;
            data |= bus_read24_unaligned<do_debug>(addr & ~3) << 8;
            break;
        case 3:
            data = bus_read<do_debug>(addr & ~3, 4);
            break;
        default:
            NOGOHERE;
    }
    fs_reg_delay(rt, data);
}

template<bool do_debug> void core::fLW(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;

    if (addr & 3) {
        exception<do_debug>(4, 0);
        return;
    }

    //printf("\nLW imm16:%04x addr:%08x", imm16, addr);
    fs_reg_delay(rt, bus_read<do_debug>(addr, 4));
}

template<bool do_debug> void core::fLBU(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;

    u32 rd = bus_read<do_debug>(addr, 1);
    fs_reg_delay(rt, rd&0xFF);
}

template<bool do_debug> void core::fLHU(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;
    if (addr & 1) {
        exception<do_debug>(4, 0);
        return;
    }

    u32 rd = bus_read<do_debug>(addr, 2);
    fs_reg_delay(rt, rd&0xFFFF);
}

template<bool do_debug> void core::fLWR(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;

    // Fetch register from delay if it's there, and also clobber it
    u32 data = fs_reg_delay_read(rt);

    switch(addr & 3) {
        case 0:
            data = bus_read<do_debug>(addr & ~3, 4);
            break;
        case 1:
            data &= 0xFF000000;
            data |= bus_read24_unaligned<do_debug>((addr & ~3) | 1);
            break;
        case 2:
            data &= 0xFFFF0000;
            data |= bus_read<do_debug>((addr & ~3) | 2, 2) & 0xFFFF;
            break;
        case 3:
            data &= 0xFFFFFF00;
            data |= bus_read<do_debug>((addr & ~3) | 3, 1) & 0xFF;
            break;
        default:
            NOGOHERE;
    }
    fs_reg_delay(rt, data);
}

template<bool do_debug> void core::fSB(u32 opcode, OPCODE *op)
{
    //lb  rt,imm(rs)    rt=[imm+rs]  ;byte sign-extended
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;

    bus_write<do_debug>(addr, 1, regs.R[rt]);
}

template<bool do_debug> void core::fSH(u32 opcode, OPCODE *op)
{
    //lb  rt,imm(rs)    rt=[imm+rs]  ;byte sign-extended
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;
    if (addr & 1) {
        exception<do_debug>(5, 0);
        return;
    }

    bus_write<do_debug>(addr, 2, regs.R[rt]);
}

template<bool do_debug> void core::fSWL(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;

    u32 data = regs.R[rt];

    switch(addr & 3) {
        case 0: // upper 8
            bus_write<do_debug>(addr & ~3, 1, data >> 24);
            break;
        case 1:
            bus_write<do_debug>(addr & ~3, 2, data >> 16);
            break;
        case 2:
            bus_write24_unaligned<do_debug>(addr & ~3, data >> 8);
            break;
        case 3:
            bus_write<do_debug>(addr & ~3, 4, data);
            break;
        default: NOGOHERE;
    }
}

template<bool do_debug> void core::fSW(u32 opcode, OPCODE *op)
{
    //lb  rt,imm(rs)    rt=[imm+rs]  ;byte sign-extended
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;

    if (addr & 3) {
        exception<do_debug>(5, 0);
        return;
    }

    bus_write<do_debug>(addr, 4, regs.R[rt]);
}

template<bool do_debug> void core::fSWR(u32 opcode, OPCODE *op)
{
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;
    u32 data = regs.R[rt];

    switch(addr & 3) {
        case 0: // upper 8
            bus_write<do_debug>(addr & ~3, 4, data);
            break;
        case 1:
            bus_write24_unaligned<do_debug>((addr & ~3) | 1, data);
            break;
        case 2:
            bus_write<do_debug>((addr & ~3) | 2, 2, data);
            break;
        case 3:
            bus_write<do_debug>((addr & ~3) | 3, 1, data);
            break;
        default:
            NOGOHERE;
    }
}

template<bool do_debug> void core::fLWC(u32 opcode, OPCODE *op)
{
    // ;cop#dat_rt = [rs+imm]  ;word
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;

    u32 rd = bus_read<do_debug>(addr, 4);
    if (op->arg == 2) wait_for(gte.clock_end);
    // TODO: add the 1-cycle delay to this
    COP_write_reg(op->arg, rt, rd);
    idle(1);
}

template<bool do_debug> void core::fSWC(u32 opcode, OPCODE *op)
{
    // ;cop#dat_rt = [rs+imm]  ;word
    u32 rs = (opcode >> 21) & 0x1F;
    u32 rt = (opcode >> 16) & 0x1F;
    u32 imm16 = static_cast<u32>(static_cast<i16>(opcode & 0xFFFF));
    u32 addr = regs.R[rs] + imm16;
    u32 rd;
    switch(op->arg) {
        case 0:
            rd = regs.COP0[rt];
            break;
        case 2:
            wait_for(gte.clock_end);
            rd = gte.read_reg(rt);
            break;
        default:
            exception<do_debug>(0x0B, 0);
            return;
    }

    // TODO: add the 1-cycle delay to this
    bus_write<do_debug>(addr, 4, rd);
}

#define II(name) template void core::name<false>(u32, OPCODE *); template void core::name<true>(u32, OPCODE *)
II(fNA);
II(fSLL);
II(fSRL);
II(fSRA);
II(fSLLV);
II(fSRLV);
II(fSRAV);
II(fJR);
II(fJALR);
II(fSYSCALL);
II(fBREAK);
II(fMFHI);
II(fMFLO);
II(fMTHI);
II(fMTLO);
II(fMULT);
II(fMULTU);
II(fDIV);
II(fDIVU);
II(fADD);
II(fADDU);
II(fSUB);
II(fSUBU);
II(fAND);
II(fOR);
II(fXOR);
II(fNOR);
II(fSLT);
II(fSLTU);
II(fBcondZ);
II(fJ);
II(fJAL);
II(fBEQ);
II(fBNE);
II(fBLEZ);
II(fBGTZ);
II(fADDI);
II(fADDIU);
II(fSLTI);
II(fSLTIU);
II(fANDI);
II(fORI);
II(fXORI);
II(fLUI);
II(fCOP0_RFE);
II(fCOP);
II(fLB);
II(fLH);
II(fLWL);
II(fLW);
II(fLBU);
II(fLHU);
II(fLWR);
II(fSB);
II(fSH);
II(fSWL);
II(fSW);
II(fSWR);
II(fLWC);
II(fSWC);
#undef II

}
