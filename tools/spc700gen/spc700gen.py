#!/usr/bin/env python3
"""
Cycle-stepped SPC700 core generator

Emits spc700_generated_opcodes.cpp:  template<mode M> static void opcode_XX(core &cpu) { switch(cpu.regs.TCU){ ... } }
where each TCU case == one cycle == at most one bus access (read8/read8D/write8/write8D) or an idle,
and one 256-entry table per run mode (plain, debug, test).

The opcode FETCH is cycle 1 (done by core::cycle() itself, TCU==1).  Instruction-body switch cases
therefore start at TCU==2.  The last executed case sets cpu.regs.TCU = 0 to end the instruction.

ALU / flag / data-movement logic is ported VERBATIM from emusyne's spc700_core_generator.js
(SPC_funcgen).  Only the bus-access SEQUENCING is new: each fetch/read/load/store/write becomes its
own cycle, and idle ('.') / dummy-read ('r') cycles are inserted to match the authoritative
SingleStepTests per-cycle bus trace (optable.json, built from ~/dev/spc700/v1).
"""
import json, os, sys

OPT = json.load(open(os.path.join(os.path.dirname(__file__), 'optable.json')))
OPS = {int(k): v for k, v in OPT.items()}

# ---- JS->C textual transform (so ALU bodies can be pasted ~verbatim from the .js) ----
def C(s):
    s = s.replace('cpu.regs.', '\x00')          # protect already-qualified
    s = s.replace('regs.', 'cpu.regs.')
    s = s.replace('\x00', 'cpu.regs.')
    s = s.replace('>>>', '>>').replace('===', '==').replace('!==', '!=')
    s = s.replace('let ', 'u32 ').replace('true', '1').replace('false', '0')
    return s

# ============================================================================
# Emitter: a list of cycles. Each cycle has a kind (R/r/W/.) and C++ lines.
# ============================================================================
class G:
    def __init__(s):
        s.cycles = []   # list of dict(kind, note, lines)
        s.cur = None
    def cyc(s, kind, note=None):
        s.cur = dict(kind=kind, note=note, lines=[])
        s.cycles.append(s.cur)
    def L(s, line):      # add compute line(s) to current cycle (JS-syntax ok; C() applied)
        for ln in line.split('\n'):
            s.cur['lines'].append(C(ln))
    def Lraw(s, line):
        s.cur['lines'].append(line)
    def struct(s):
        return 'R' + ''.join(c['kind'] for c in s.cycles)  # leading R = opcode fetch (cycle 1)

    # ---- bus primitives: each starts a NEW cycle ----
    def fetch(s, dst, note='fetch'):
        s.cyc('R', note); s.L(f'{dst} = cpu.read8<M>(regs.PC++); regs.PC &= 0xFFFF;')
    def read(s, addr, dst, note='read'):
        s.cyc('R', note); s.L(f'{dst} = cpu.read8<M>({addr});')
    def load(s, addr, dst, note='load'):
        s.cyc('R', note); s.L(f'{dst} = cpu.read8D<M>({addr});')
    def write(s, addr, val, note='write'):
        s.cyc('W', note); s.L(f'cpu.write8<M>({addr}, {val});')
    def store(s, addr, val, note='store'):
        s.cyc('W', note); s.L(f'cpu.write8D<M>(({addr}), {val});')
    def idle(s, note='idle'):
        s.cyc('.', note)
    def dummy(s, note='dummy'):     # internal cycle that shows as a (don't-care) read of PC
        s.cyc('r', note); s.L('cpu.read8<M>(regs.PC);')

    # 16-bit helpers spanning 2 cycles
    def fetch16(s, note='fetch16'):
        s.cyc('R', note + ' lo'); s.L('regs.TA = cpu.read8<M>(regs.PC++); regs.PC &= 0xFFFF;')
        s.cyc('R', note + ' hi'); s.L('regs.TA += cpu.read8<M>(regs.PC++) << 8; regs.PC &= 0xFFFF;')
    def read16(s, where, dst, note='read16'):
        s.cyc('R', note + ' lo'); s.L(f'{dst} = cpu.read8<M>(({where}) & 0xFFFF);')
        s.cyc('R', note + ' hi'); s.L(f'{dst} += cpu.read8<M>((({where}) + 1) & 0xFFFF) << 8;')
    def load16(s, where, dst, note='load16'):
        s.cyc('R', note + ' lo'); s.L(f'{dst} = cpu.read8D<M>({where});')
        s.cyc('R', note + ' hi'); s.L(f'{dst} += cpu.read8D<M>(({where}) + 1) << 8;')

# ============================================================================
# ALU / compute ops -- ported verbatim from SPC_funcgen (JS).  Return nothing;
# they emit compute lines into the CURRENT cycle of g.
# ============================================================================
def setn(g, who): g.L(f'regs.P.N = (({who}) & 0x80) >>> 7;')
def setz(g, who): g.L(f'regs.P.Z = +(({who}) === 0);')

def op_ADC(g, who, y):
    g.L(f'u32 z = ({who}) + ({y}) + regs.P.C;')
    g.L('regs.P.C = +(z > 0xFF);')
    g.L(f'regs.P.H = ((({who}) ^ ({y}) ^ z) & 0x10) >>> 4;')
    g.L(f'regs.P.V = (((~(({who}) ^ ({y}))) & (({who}) ^ z)) & 0x80) >>> 7;')
    g.L('regs.P.N = (z & 0x80) >>> 7;')
    g.L(f'{who} = z & 0xFF;'); setz(g, who)
def op_SBC(g, who, y):
    g.L(f'i32 yy = (~({y})) & 0xFF;')
    g.L(f'i32 z = ({who}) + yy + regs.P.C;')
    g.L('regs.P.C = +(z > 0xFF);')
    g.L(f'regs.P.H = ((({who}) ^ yy ^ z) & 0x10) >>> 4;')
    g.L(f'regs.P.V = (((~(({who}) ^ yy)) & (({who}) ^ z)) & 0x80) >>> 7;')
    g.L('regs.P.N = (z & 0x80) >>> 7;')
    g.L(f'{who} = z & 0xFF;'); setz(g, who)
def op_CMP(g, a, b):
    g.L(f'i32 z = {a} - {b};')
    g.L('regs.P.C = +(z >= 0);')
    g.L('regs.P.Z = +((z & 0xFF) === 0);')
    g.L('regs.P.N = (z & 0x80) >>> 7;')
def op_AND(g, who, y): g.L(f'{who} &= ({y});'); setz(g, who); setn(g, who)
def op_OR(g, who, y):  g.L(f'{who} |= {y};'); setz(g, who); setn(g, who)
def op_EOR(g, who, y): g.L(f'{who} ^= {y};'); setz(g, who); setn(g, who)
def op_INC(g, who): g.L(f'{who} = ({who} + 1) & 0xFF;'); setz(g, who); setn(g, who)
def op_DEC(g, who): g.L(f'{who} = ({who} - 1) & 0xFF;'); setz(g, who); setn(g, who)
def op_ASL(g, who):
    g.L(f'regs.P.C = (({who}) & 0x80) >>> 7;'); g.L(f'{who} = ({who} << 1) & 0xFF;'); setz(g, who); setn(g, who)
def op_LSR(g, who):
    g.L(f'regs.P.C = ({who}) & 0x01;'); g.L(f'{who} >>>= 1;'); setz(g, who); setn(g, who)
def op_ROL(g, who):
    g.L('u32 carry = regs.P.C;'); g.L(f'regs.P.C = ({who} & 0x80) >>> 7;')
    g.L(f'{who} = (({who} << 1) | carry) & 0xFF;'); setz(g, who); setn(g, who)
def op_ROR(g, who):
    g.L('u32 carry = regs.P.C;'); g.L(f'regs.P.C = {who} & 1;')
    g.L(f'{who} = (carry << 7) | ({who} >>> 1);'); setz(g, who); setn(g, who)
def op_XCN(g):
    g.L('regs.A = ((regs.A << 4) | (regs.A >>> 4)) & 0xFF;'); setn(g, 'regs.A'); setz(g, 'regs.A')
def op_DAA(g):
    g.L('if (regs.P.C || (regs.A > 0x99)) {'); g.L('    regs.A = (regs.A + 0x60) & 0xFF;'); g.L('    regs.P.C = 1;'); g.L('}')
    g.L('if (regs.P.H || ((regs.A & 15) > 0x09)) {'); g.L('    regs.A = (regs.A + 0x06) & 0xFF;'); g.L('}')
    setz(g, 'regs.A'); setn(g, 'regs.A')
def op_DAS(g):
    g.L('if (!regs.P.C || regs.A > 0x99) {'); g.L('    regs.A -= 0x60;'); g.L('    regs.P.C = 0;'); g.L('}')
    g.L('if (!regs.P.H || ((regs.A & 15) > 0x09)) {'); g.L('    regs.A -= 0x06;'); g.L('}')
    g.L('regs.A &= 0xFF;'); setz(g, 'regs.A'); setn(g, 'regs.A')

ALU = {'ADC': op_ADC, 'SBC': op_SBC, 'AND': op_AND, 'OR': op_OR, 'EOR': op_EOR,
       'CMP': op_CMP, 'INC': op_INC, 'DEC': op_DEC, 'ASL': op_ASL, 'LSR': op_LSR,
       'ROL': op_ROL, 'ROR': op_ROR}

# branch-condition expressions per opcode
BR_COND = {
    0x10: '!regs.P.N', 0x30: 'regs.P.N', 0x50: '!regs.P.V', 0x70: 'regs.P.V',
    0x90: '!regs.P.C', 0xB0: 'regs.P.C', 0xD0: '!regs.P.Z', 0xF0: 'regs.P.Z',
    0x2F: '1',
}
# BBS/BBC dp.n,r : bit#, and set(BBS)/clear(BBC) sense (loaded byte in regs.TA)
BBC_BBS = {  # opcode -> (bit, is_BBS)
    0x03:(0,1),0x23:(1,1),0x43:(2,1),0x63:(3,1),0x83:(4,1),0xA3:(5,1),0xC3:(6,1),0xE3:(7,1),
    0x13:(0,0),0x33:(1,0),0x53:(2,0),0x73:(3,0),0x93:(4,0),0xB3:(5,0),0xD3:(6,0),0xF3:(7,0),
}
SETCLR_BIT = {  # SET1/CLR1 dp.n
    0x02:(0,1),0x22:(1,1),0x42:(2,1),0x62:(3,1),0x82:(4,1),0xA2:(5,1),0xC2:(6,1),0xE2:(7,1),
    0x12:(0,0),0x32:(1,0),0x52:(2,0),0x72:(3,0),0x92:(4,0),0xB2:(5,0),0xD2:(6,0),0xF2:(7,0),
}
REGOF = {'A': 'regs.A', 'X': 'regs.X', 'Y': 'regs.Y'}

def br_apply(g, cond, rel='regs.TR'):
    """Conditional relative branch with +2 internal cycles (BR). Emits within the cycle
       that fetched the operand: if not taken, finish; if taken, take PC then 2 idle cycles."""
    if cond == '1':
        g.L(f'regs.PC = (regs.PC + static_cast<u32>(static_cast<i8>({rel}))) & 0xFFFF;')
        g.idle('branch internal 1'); g.idle('branch internal 2')
    else:
        g.L(f'if (!({C(cond)})) {{ regs.TCU = 0; return; }}')
        g.L(f'regs.PC = (regs.PC + static_cast<u32>(static_cast<i8>({rel}))) & 0xFFFF;')
        g.idle('branch taken 1'); g.idle('branch taken 2')

def emit(opc):
    info = OPS[opc]
    am, ins, mn = info['am'], info['ins'], info['mn']
    g = G()

    # ---------- MOV (per-opcode) ----------
    if ins == 'MOV':
        emit_MOV(g, opc); return g
    if ins == 'MOVW':
        emit_MOVW(g, opc); return g

    # ---------- read-ALU into a register ----------
    if am in ('RA_IMM','RX_IMM','RY_IMM'):
        tgt = {'RA_IMM':'regs.A','RX_IMM':'regs.X','RY_IMM':'regs.Y'}[am]
        g.fetch('regs.TR', '#imm'); ALU[ins](g, tgt, 'regs.TR'); return g
    if am in ('RA_DP','RX_DP','Y_DP'):
        tgt = {'RA_DP':'regs.A','RX_DP':'regs.X','Y_DP':'regs.Y'}[am]
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TR', '[dp]'); ALU[ins](g, tgt, 'regs.TR'); return g
    if am in ('RA_A','RX_A','RY_A'):
        tgt = {'RA_A':'regs.A','RX_A':'regs.X','RY_A':'regs.Y'}[am]
        g.fetch16('!abs'); g.read('regs.TA', 'regs.TR', '[abs]'); ALU[ins](g, tgt, 'regs.TR'); return g
    if am == 'RA_DP_X':
        g.fetch('regs.TA', 'dp'); g.idle('+X'); g.L('regs.TA = (regs.TA + regs.X) & 0xFF;')
        g.load('regs.TA', 'regs.TR', '[dp+X]'); ALU[ins](g, 'regs.A', 'regs.TR'); return g
    if am in ('RA_A_X','RA_A_Y'):
        idx = 'regs.X' if am == 'RA_A_X' else 'regs.Y'
        g.fetch16('!abs'); g.idle('+idx'); g.L(f'regs.TA = (regs.TA + {idx}) & 0xFFFF;')
        g.read('regs.TA', 'regs.TR', '[abs+idx]'); ALU[ins](g, 'regs.A', 'regs.TR'); return g
    if am == 'RA_IND_X':
        g.dummy(); g.load('regs.X', 'regs.TR', '[X]'); ALU[ins](g, 'regs.A', 'regs.TR'); return g
    if am == 'RA_IND_INDEXED_X':   # A, [dp+X]
        g.fetch('regs.TA', 'dp'); g.idle('+X'); g.L('regs.TA = (regs.TA + regs.X) & 0xFF;')
        g.load('regs.TA', 'regs.TA2', '[dp+X] lo'); g.load('regs.TA + 1', 'regs.TR', '[dp+X] hi')
        g.L('regs.TA = regs.TA2 | (regs.TR << 8);')
        g.read('regs.TA', 'regs.TR', 'read'); ALU[ins](g, 'regs.A', 'regs.TR'); return g
    if am == 'RA_IND_Y_INDEXED':   # A, [dp]+Y
        g.fetch('regs.TA', 'dp'); g.idle()
        g.load('regs.TA', 'regs.TA2', '[dp] lo'); g.load('regs.TA + 1', 'regs.TR', '[dp] hi')
        g.L('regs.TA = ((regs.TA2 | (regs.TR << 8)) + regs.Y) & 0xFFFF;')
        g.read('regs.TA', 'regs.TR', 'read'); ALU[ins](g, 'regs.A', 'regs.TR'); return g
    if am == 'IND_XY':             # (X),(Y)
        g.dummy()
        g.load('regs.Y', 'regs.TA', '[Y]'); g.load('regs.X', 'regs.TR', '[X]')
        ALU[ins](g, 'regs.TR', 'regs.TA')
        if ins == 'CMP': g.idle('cmp internal')
        else: g.store('regs.X', 'regs.TR', '[X]=')
        return g
    if am == 'DP_IMM':             # dp, #imm
        g.fetch('regs.TR', '#imm'); g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TA2', '[dp]')
        ALU[ins](g, 'regs.TA2', 'regs.TR')
        if ins == 'CMP': g.idle('cmp internal')
        else: g.store('regs.TA', 'regs.TA2', '[dp]=')
        return g
    if am == 'DP_DP':              # dp, dp  (hardware interleaves: fetch src, read src, fetch dst, read dst)
        g.fetch('regs.TR', 'src dp'); g.load('regs.TR', 'regs.TR', '[src]')
        g.fetch('regs.TA', 'dst dp'); g.load('regs.TA', 'regs.TA2', '[dst]')
        ALU[ins](g, 'regs.TA2', 'regs.TR')
        if ins == 'CMP': g.idle('cmp internal')
        else: g.store('regs.TA', 'regs.TA2', '[dst]=')
        return g

    # ---------- RMW ----------
    if am == 'DP':                 # ASL/ROL/LSR/ROR/INC/DEC dp
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TR', '[dp]')
        ALU[ins](g, 'regs.TR'); g.store('regs.TA', 'regs.TR', '[dp]='); return g
    if am == 'DP_INDEXED_X':
        g.fetch('regs.TA', 'dp'); g.idle('+X'); g.L('regs.TA = (regs.TA + regs.X) & 0xFF;')
        g.load('regs.TA', 'regs.TR', '[dp+X]'); ALU[ins](g, 'regs.TR')
        g.store('regs.TA', 'regs.TR', '[dp+X]='); return g
    if am == 'A':                  # RMW !abs (ASL/ROL/LSR/ROR/INC/DEC) and TSET1/TCLR1
        g.fetch16('!abs'); g.read('regs.TA & 0xFFFF', 'regs.TR', '[abs]')
        if ins in ('TSET1','TCLR1'):
            g.L('regs.P.Z = +(((regs.A - regs.TR) & 0xFF) === 0);')
            g.L('regs.P.N = ((regs.A - regs.TR) & 0x80) >>> 7;')
            g.read('regs.TA & 0xFFFF', 'regs.TA2', 'internal re-read')
            if ins == 'TSET1': g.L('regs.TR |= regs.A;')
            else:              g.L('regs.TR &= (~regs.A) & 0xFF;')
        else:
            ALU[ins](g, 'regs.TR')
        g.write('regs.TA & 0xFFFF', 'regs.TR', '[abs]='); return g
    if am == 'DPW':                # INCW/DECW dp  (per-byte RMW: R lo, W lo, R hi, W hi)
        # carry/borrow must survive across cycles -> stash in bit8 of regs.TR (i32)
        g.fetch('regs.TA', 'dp')
        g.load('regs.TA', 'regs.TR', '[dp] lo')
        if ins == 'INCW': g.L('regs.TR = (regs.TR + 1) & 0x1FF;')   # bit8 = carry
        else:             g.L('regs.TR = (regs.TR - 1) & 0x1FF;')   # bit8 = borrow
        g.store('regs.TA', 'regs.TR & 0xFF', '[dp] lo=')
        g.load('regs.TA + 1', 'regs.TA2', '[dp] hi')
        if ins == 'INCW': g.L('regs.TA2 = (regs.TA2 + ((regs.TR >>> 8) & 1)) & 0xFF;')
        else:             g.L('regs.TA2 = (regs.TA2 - ((regs.TR >>> 8) & 1)) & 0xFF;')
        g.store('regs.TA + 1', 'regs.TA2', '[dp] hi=')
        g.L('u32 w = ((regs.TA2 << 8) | (regs.TR & 0xFF)) & 0xFFFF;')
        g.L('regs.P.Z = +(w === 0);'); g.L('regs.P.N = (w & 0x8000) >>> 15;')
        return g
    if am == 'D_BIT':              # SET1/CLR1 dp.n
        bit, is_set = SETCLR_BIT[opc]
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TR', '[dp]')
        if is_set: g.L(f'regs.TR |= {hex(1 << bit)};')
        else:      g.L(f'regs.TR &= {hex((~(1 << bit)) & 0xFF)};')
        g.store('regs.TA', 'regs.TR', '[dp]='); return g
    if am == 'MEMBITW':            # NOT1 / MOV1 m.b,C
        g.fetch16('m.b lo'); g.L('regs.TR = (regs.TA >>> 13) & 7;'); g.L('regs.TA &= 0x1FFF;')
        g.read('regs.TA', 'regs.TA2', '[m]')
        if ins == 'NOT1':
            g.L('regs.TA2 ^= (1 << regs.TR);')
        else:  # MOV1 m.b,C
            g.idle('internal')
            g.L('regs.TA2 = (regs.TA2 & ((~(1 << regs.TR)) & 0xFF)) | (regs.P.C << regs.TR);')
        g.write('regs.TA', 'regs.TA2', '[m]='); return g
    if am == 'MEMBITR':            # AND1/OR1/EOR1/MOV1 C, m.b   (read-only on memory)
        g.fetch16('m.b lo'); g.L('regs.TR = (regs.TA >>> 13) & 7;')
        g.read('regs.TA & 0x1FFF', 'regs.TA', '[m]')
        g.L('u32 bit = (regs.TA >>> regs.TR) & 1;')
        if ins == 'AND1':   g.L('regs.P.C &= bit;')
        elif ins == 'AND1f':g.L('regs.P.C &= ((~bit) & 1);')
        elif ins == 'OR1':  g.L('regs.P.C |= bit;')
        elif ins == 'OR1f': g.L('regs.P.C |= ((~bit) & 1);')
        elif ins == 'EOR1': g.L('regs.P.C ^= bit;')
        elif ins == 'MOV1': g.L('regs.P.C = bit;')
        if ins in ('OR1', 'OR1f', 'EOR1'): g.idle('internal')   # these are 5-cycle (extra idle)
        return g
    if am == 'IMM':                # PCALL #imm
        g.fetch('regs.TR', '#imm'); g.idle('internal')
        push(g, '(regs.PC >> 8) & 0xFF', 'PCH'); push(g, 'regs.PC & 0xFF', 'PCL')
        g.idle('internal'); g.L('regs.PC = (regs.TR + 0xFF00) & 0xFFFF;')
        return g

    # ---------- word ops on YA ----------
    if am == 'YA_DP':              # ADDW/SUBW/CMPW YA, dp
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TR', '[dp] lo')
        if mn == 'CMPW':
            g.load('regs.TA + 1', 'regs.TA2', '[dp] hi'); g.L('regs.TR |= (regs.TA2 << 8);')
            g.L('i32 z = ((regs.Y << 8) + regs.A) - regs.TR;')
            g.L('regs.P.C = +(z >= 0);'); g.L('regs.P.Z = +((z & 0xFFFF) === 0);')
            g.L('regs.P.N = (z & 0x8000) >>> 15;')
        else:
            g.idle('internal'); g.load('regs.TA + 1', 'regs.TA2', '[dp] hi')
            g.L('regs.TR |= (regs.TA2 << 8);')
            if mn == 'ADDW': emit_ADDW(g)
            else:            emit_SUBW(g)
        return g

    # ---------- branches ----------
    if am == 'PC_R':               # Bcc r
        g.fetch('regs.TR', 'rel'); br_apply(g, BR_COND[opc]); return g
    if am == 'PC_R_BIT':           # BBS/BBC dp.n, r
        bit, is_bbs = BBC_BBS[opc]
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TA', '[dp]'); g.idle('internal')
        g.fetch('regs.TR', 'rel')
        cond = f'regs.TA & {hex(1 << bit)}' if is_bbs else f'(regs.TA & {hex(1 << bit)}) === 0'
        br_apply(g, cond); return g
    if am == 'PC_R_D':             # CBNE dp, r
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TA', '[dp]'); g.idle('internal')
        g.fetch('regs.TR', 'rel'); br_apply(g, 'regs.A !== regs.TA'); return g
    if am == 'PC_R_D_X':           # CBNE dp+X, r
        g.fetch('regs.TA', 'dp'); g.idle('+X'); g.L('regs.TA = (regs.TA + regs.X) & 0xFF;')
        g.load('regs.TA', 'regs.TA', '[dp+X]'); g.idle('internal'); g.fetch('regs.TR', 'rel')
        br_apply(g, 'regs.A !== regs.TA'); return g
    if am == 'DP_R':               # DBNZ dp, r
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TA2', '[dp]')
        g.L('regs.TA2 = (regs.TA2 - 1) & 0xFF;'); g.store('regs.TA', 'regs.TA2', '[dp]=')
        g.fetch('regs.TR', 'rel'); br_apply(g, 'regs.TA2 !== 0'); return g
    if am == 'RY_R':               # DBNZ Y, r
        g.dummy(); g.idle('internal'); g.fetch('regs.TR', 'rel')
        g.L('regs.Y = (regs.Y - 1) & 0xFF;'); br_apply(g, 'regs.Y !== 0'); return g

    # ---------- jumps / calls ----------
    if am == 'JMPA':               # JMP !abs
        g.fetch16('!abs'); g.L('regs.PC = regs.TA;'); return g
    if am == 'A_IND_X':            # JMP [!abs+X]
        g.fetch16('!abs'); g.idle('+X'); g.L('regs.TA = (regs.TA + regs.X) & 0xFFFF;')
        g.read16('regs.TA', 'regs.TR', 'vec'); g.L('regs.PC = regs.TR;'); return g
    if am == 'A16':                # CALL !abs
        g.fetch16('!abs'); g.idle('internal')
        push(g, '(regs.PC >> 8) & 0xFF', 'PCH'); push(g, 'regs.PC & 0xFF', 'PCL')
        g.idle('internal'); g.idle('internal'); g.L('regs.PC = regs.TA;'); return g

    # ---------- stack ----------
    if am == 'STACK':
        if mn == 'PUSH':
            g.dummy()
            val = {0x2D:'regs.A', 0x0D:'(regs.P.v & 0xFF)', 0x4D:'regs.X', 0x6D:'regs.Y'}[opc]
            g.write('0x100 + regs.SP', val, 'push'); g.L('regs.SP = (regs.SP - 1) & 0xFF;')
            g.idle('internal'); return g
        else:  # POP
            g.dummy(); g.idle('internal')
            g.L('regs.SP = (regs.SP + 1) & 0xFF;')
            if opc == 0x8E:   # POP P
                g.read('0x100 + regs.SP', 'regs.TR', 'pop'); g.L('regs.P.setbyte(regs.TR);')
            else:
                dst = {0xAE:'regs.A', 0xCE:'regs.X', 0xEE:'regs.Y'}[opc]
                g.read('0x100 + regs.SP', dst, 'pop')
            return g

    # ---------- implied / misc ----------
    if am in ('RA','RX','RY'):     # INC/DEC/ASL/ROL/LSR/ROR on a register
        reg = {'RA':'regs.A','RX':'regs.X','RY':'regs.Y'}[am]
        g.dummy(); ALU[ins](g, reg); return g
    if am == 'RYA':                # MUL YA
        g.dummy()
        for _ in range(6): g.idle()
        g.L('u32 YA = regs.Y * regs.A;'); g.L('regs.A = YA & 0xFF;'); g.L('regs.Y = (YA >>> 8) & 0xFF;')
        setz(g, 'regs.Y'); setn(g, 'regs.Y')
        g.idle(); return g
    if am == 'YA_X':               # DIV YA, X
        g.dummy()
        for _ in range(10): g.idle()
        emit_DIV(g); return g

    if am == 'I':
        emit_implied(g, opc, mn); return g

    raise SystemExit(f'unhandled opcode {opc:02X} am={am} ins={ins}')

# ---------------- ADDW / SUBW / DIV ----------------
def emit_ADDW(g):
    g.L('u32 z; regs.P.C = 0;')
    g.L('u32 y = regs.TR & 0xFF;')
    g.L('z = regs.A + y;'); g.L('regs.P.C = +(z > 0xFF);'); g.L('regs.A = z & 0xFF;')
    g.L('y = (regs.TR >>> 8) & 0xFF;')
    g.L('z = regs.Y + y + regs.P.C;'); g.L('regs.P.C = +(z > 0xFF);')
    g.L('regs.P.H = ((regs.Y ^ y ^ z) & 0x10) >>> 4;')
    g.L('regs.P.V = (((~(regs.Y ^ y)) & (regs.Y ^ z)) & 0x80) >>> 7;')
    g.L('regs.P.N = (z & 0x80) >>> 7;'); g.L('regs.Y = z & 0xFF;')
    g.L('regs.P.Z = +(regs.A === 0 && regs.Y === 0);')
def emit_SUBW(g):
    g.L('regs.P.C = 1;'); g.L('i32 x, y, z;')
    g.L('x = regs.A;'); g.L('y = (~regs.TR) & 0xFF;')
    g.L('z = (x & 0xFF) + y + regs.P.C;'); g.L('regs.P.C = +(z > 0xFF);')
    g.L('x = regs.Y;'); g.L('regs.A = z & 0xFF;')
    g.L('y = ((~regs.TR) >>> 8) & 0xFF;')
    g.L('z = (x & 0xFF) + y + regs.P.C;'); g.L('regs.P.C = +(z > 0xFF);')
    g.L('regs.P.H = ((x ^ y ^ z) & 0x10) >>> 4;')
    g.L('regs.P.V = (((~(x ^ y)) & (x ^ z)) & 0x80) >>> 7;')
    g.L('regs.P.N = (z & 0x80) >>> 7;'); g.L('regs.Y = z & 0xFF;')
    g.L('regs.P.Z = +(regs.Y === 0 && regs.A === 0);')
def emit_DIV(g):
    g.L('u32 YA = (regs.Y << 8) + regs.A;')
    g.L('regs.P.H = +((regs.Y & 15) >= (regs.X & 15));')
    g.L('regs.P.V = +(regs.Y >= regs.X);')
    g.L('if (regs.Y < (regs.X << 1)) {')
    g.L('    regs.A = (YA / regs.X) & 0xFF;')
    g.L('    regs.Y = (YA % regs.X) & 0xFF;')
    g.L('} else {')
    g.L('    regs.A = (255 - ((YA - (regs.X << 9)) / (256 - regs.X))) & 0xFF;')
    g.L('    regs.Y = (regs.X + (YA - (regs.X << 9)) % (256 - regs.X)) & 0xFF;')
    g.L('}')
    setz(g, 'regs.A'); setn(g, 'regs.A')

def push(g, val, note='push'):
    g.write('0x100 + regs.SP', val, note); g.L('regs.SP = (regs.SP - 1) & 0xFF;')

# ---------------- implied / control ----------------
def emit_implied(g, opc, mn):
    if mn == 'NOP':
        g.dummy(); return
    if mn in ('CLRC','SETC','NOTC','CLRP','SETP','CLRV','EI','DI'):
        # 2-cycle (Rr) for CLRC/SETC/CLRV; 3-cycle (Rr.) for DI/EI/NOTC
        g.dummy()
        if g_extra_idle(opc): g.idle('internal')
        if mn == 'CLRC': g.L('regs.P.C = 0;')
        elif mn == 'SETC': g.L('regs.P.C = 1;')
        elif mn == 'NOTC': g.L('regs.P.C = regs.P.C ? 0 : 1;')
        elif mn == 'CLRP': g.L('regs.P.P = 0;'); g.L('regs.P.DO = 0;')
        elif mn == 'SETP': g.L('regs.P.P = 1;'); g.L('regs.P.DO = 0x100;')
        elif mn == 'CLRV': g.L('regs.P.V = 0;'); g.L('regs.P.H = 0;')
        elif mn == 'EI':   g.L('regs.P.I = 1;')
        elif mn == 'DI':   g.L('regs.P.I = 0;')
        return
    if mn == 'XCN':
        g.dummy(); g.idle(); g.idle(); g.idle(); op_XCN(g); return
    if mn == 'DAA':
        g.dummy(); g.idle(); op_DAA(g); return
    if mn == 'DAS':
        g.dummy(); g.idle(); op_DAS(g); return
    if mn == 'TCALL':
        vec = 0xFFDE - ((opc & 0xF0) >> 3)
        g.read('regs.PC', 'regs.TR', 'internal'); g.idle()
        push(g, '(regs.PC >> 8) & 0xFF', 'PCH'); push(g, 'regs.PC & 0xFF', 'PCL')
        g.idle('internal')
        g.read(hex(vec), 'regs.PC', 'vec lo'); g.read(hex(vec + 1), 'regs.TR', 'vec hi')
        g.L('regs.PC |= regs.TR << 8;'); return
    if mn == 'RET':
        g.dummy(); g.idle()
        g.L('regs.SP = (regs.SP + 1) & 0xFF;'); g.read('0x100 + regs.SP', 'regs.PC', 'PCL')
        g.L('regs.SP = (regs.SP + 1) & 0xFF;'); g.read('0x100 + regs.SP', 'regs.TR', 'PCH')
        g.L('regs.PC |= regs.TR << 8;'); return
    if mn == 'RET1':
        g.dummy(); g.idle()
        g.L('regs.SP = (regs.SP + 1) & 0xFF;'); g.read('0x100 + regs.SP', 'regs.TR', 'P')
        g.L('regs.P.setbyte(regs.TR);')
        g.L('regs.SP = (regs.SP + 1) & 0xFF;'); g.read('0x100 + regs.SP', 'regs.PC', 'PCL')
        g.L('regs.SP = (regs.SP + 1) & 0xFF;'); g.read('0x100 + regs.SP', 'regs.TR', 'PCH')
        g.L('regs.PC |= regs.TR << 8;'); return
    if mn == 'PCALL':              # actually IMM mode? handled here if needed
        g.fetch('regs.TR', '#imm'); g.idle()
        push(g, '(regs.PC >> 8) & 0xFF', 'PCH'); push(g, 'regs.PC & 0xFF', 'PCL')
        g.idle(); g.L('regs.PC = regs.TR + 0xFF00;'); return
    if mn == 'BRK':                # RrWWW.RR
        g.dummy()
        push(g, '(regs.PC >> 8) & 0xFF', 'PCH'); push(g, 'regs.PC & 0xFF', 'PCL')
        push(g, '(regs.P.v & 0xFF)', 'P')
        g.L('regs.P.I = 0;'); g.L('regs.P.B = 1;')
        g.idle('internal')
        g.read16('0xFFDE', 'regs.PC', 'vec'); return
    if mn in ('SLEEP','STOP'):     # Rr.r.r.
        g.dummy()
        g.L('cpu.WAI = 1;') if mn == 'SLEEP' else g.L('cpu.STP = 1;')
        g.idle(); g.dummy(); g.idle(); g.dummy(); g.idle()
        return
    raise SystemExit(f'unhandled implied {opc:02X} {mn}')

def g_extra_idle(opc):
    # opcodes whose flag-op is 3 cycles (Rr.) vs 2 (Rr): DI(C0) EI(A0) NOTC(ED)
    return opc in (0xC0, 0xA0, 0xED)

# ---------------- MOV (per-opcode) ----------------
def _idxff(g, idx):   # dp+idx (8-bit wrap), costs an idle
    g.idle('+idx'); g.L(f'regs.TA = (regs.TA + {idx}) & 0xFF;')
def _idxffff(g, idx): # !abs+idx (16-bit), costs an idle
    g.idle('+idx'); g.L(f'regs.TA = (regs.TA + {idx}) & 0xFFFF;')

def emit_MOV(g, opc):
    def flags(reg): setz(g, reg); setn(g, reg)
    # register/immediate moves (2-cycle)
    if opc == 0x5D:
        g.dummy(); g.L('regs.X = regs.A;'); flags('regs.X')
    elif opc == 0x7D:
        g.dummy(); g.L('regs.A = regs.X;'); flags('regs.A')
    elif opc == 0x9D:
        g.dummy(); g.L('regs.X = regs.SP;'); flags('regs.X')
    elif opc == 0xBD:
        g.dummy(); g.L('regs.SP = regs.X;')
    elif opc == 0xDD:
        g.dummy(); g.L('regs.A = regs.Y;'); flags('regs.A')
    elif opc == 0xFD:
        g.dummy(); g.L('regs.Y = regs.A;'); flags('regs.Y')
    elif opc == 0x8D:
        g.fetch('regs.Y', '#imm'); flags('regs.Y')
    elif opc == 0xCD:
        g.fetch('regs.X', '#imm'); flags('regs.X')
    elif opc == 0xE8:
        g.fetch('regs.A', '#imm'); flags('regs.A')
    # loads
    elif opc == 0xE4:
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.A', '[dp]'); flags('regs.A')
    elif opc == 0xEB:
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.Y', '[dp]'); flags('regs.Y')
    elif opc == 0xF8:
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.X', '[dp]'); flags('regs.X')
    elif opc == 0xE5:
        g.fetch16('!abs'); g.read('regs.TA', 'regs.A', '[abs]'); flags('regs.A')
    elif opc == 0xE9:
        g.fetch16('!abs'); g.read('regs.TA', 'regs.X', '[abs]'); flags('regs.X')
    elif opc == 0xEC:
        g.fetch16('!abs'); g.read('regs.TA', 'regs.Y', '[abs]'); flags('regs.Y')
    elif opc == 0xE6:
        g.dummy(); g.load('regs.X', 'regs.A', '[X]'); flags('regs.A')
    elif opc == 0xBF:
        g.dummy(); g.load('regs.X', 'regs.A', '[X]+'); g.idle()
        g.L('regs.X = (regs.X + 1) & 0xFF;'); flags('regs.A')
    elif opc == 0xF4:
        g.fetch('regs.TA', 'dp'); _idxff(g, 'regs.X'); g.load('regs.TA', 'regs.A', '[dp+X]'); flags('regs.A')
    elif opc == 0xF9:
        g.fetch('regs.TA', 'dp'); _idxff(g, 'regs.Y'); g.load('regs.TA', 'regs.X', '[dp+Y]'); flags('regs.X')
    elif opc == 0xFB:
        g.fetch('regs.TA', 'dp'); _idxff(g, 'regs.X'); g.load('regs.TA', 'regs.Y', '[dp+X]'); flags('regs.Y')
    elif opc == 0xF5:
        g.fetch16('!abs'); _idxffff(g, 'regs.X'); g.read('regs.TA', 'regs.A', '[abs+X]'); flags('regs.A')
    elif opc == 0xF6:
        g.fetch16('!abs'); _idxffff(g, 'regs.Y'); g.read('regs.TA', 'regs.A', '[abs+Y]'); flags('regs.A')
    elif opc == 0xE7:
        g.fetch('regs.TA', 'dp'); _idxff(g, 'regs.X')
        g.load('regs.TA', 'regs.TA2', '[dp+X] lo'); g.load('regs.TA + 1', 'regs.TR', '[dp+X] hi')
        g.L('regs.TA2 |= (regs.TR << 8);'); g.read('regs.TA2', 'regs.A', 'read'); flags('regs.A')
    elif opc == 0xF7:
        g.fetch('regs.TR', 'dp'); g.idle()
        g.load('regs.TR', 'regs.TA', '[dp] lo'); g.load('regs.TR + 1', 'regs.TA2', '[dp] hi')
        g.L('regs.TA = ((regs.TA | (regs.TA2 << 8)) + regs.Y) & 0xFFFF;')
        g.read('regs.TA', 'regs.A', 'read'); flags('regs.A')
    # stores
    elif opc == 0x8F:
        g.fetch('regs.TR', '#imm'); g.fetch('regs.TA', 'dp')
        g.load('regs.TA', 'regs.TA2', '[dp] dummy'); g.store('regs.TA', 'regs.TR', '[dp]=')
    elif opc == 0xC4:
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TR', '[dp] dummy'); g.store('regs.TA', 'regs.A', '[dp]=')
    elif opc == 0xCB:
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TR', '[dp] dummy'); g.store('regs.TA', 'regs.Y', '[dp]=')
    elif opc == 0xD8:
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TR', '[dp] dummy'); g.store('regs.TA', 'regs.X', '[dp]=')
    elif opc == 0xC5:
        g.fetch16('!abs'); g.read('regs.TA', 'regs.TR', '[abs] dummy'); g.write('regs.TA', 'regs.A', '[abs]=')
    elif opc == 0xC9:
        g.fetch16('!abs'); g.read('regs.TA', 'regs.TR', '[abs] dummy'); g.write('regs.TA', 'regs.X', '[abs]=')
    elif opc == 0xCC:
        g.fetch16('!abs'); g.read('regs.TA', 'regs.TR', '[abs] dummy'); g.write('regs.TA', 'regs.Y', '[abs]=')
    elif opc == 0xFA:   # interleave: fetch src, read src, fetch dst, write dst
        g.fetch('regs.TR', 'src dp'); g.load('regs.TR', 'regs.TR', '[src]')
        g.fetch('regs.TA', 'dst dp'); g.store('regs.TA', 'regs.TR', '[dst]=')
    elif opc == 0xAF:
        g.dummy(); g.idle(); g.store('regs.X', 'regs.A', '[X]='); g.L('regs.X = (regs.X + 1) & 0xFF;')
    elif opc == 0xC6:
        g.dummy(); g.load('regs.X', 'regs.TR', '[X] dummy'); g.store('regs.X', 'regs.A', '[X]=')
    elif opc == 0xD4:
        g.fetch('regs.TA', 'dp'); _idxff(g, 'regs.X')
        g.load('regs.TA', 'regs.TR', '[dp+X] dummy'); g.store('regs.TA', 'regs.A', '[dp+X]=')
    elif opc == 0xD9:
        g.fetch('regs.TA', 'dp'); _idxff(g, 'regs.Y')
        g.load('regs.TA', 'regs.TR', '[dp+Y] dummy'); g.store('regs.TA', 'regs.X', '[dp+Y]=')
    elif opc == 0xDB:
        g.fetch('regs.TA', 'dp'); _idxff(g, 'regs.X')
        g.load('regs.TA', 'regs.TR', '[dp+X] dummy'); g.store('regs.TA', 'regs.Y', '[dp+X]=')
    elif opc == 0xD5:
        g.fetch16('!abs'); _idxffff(g, 'regs.X')
        g.read('regs.TA', 'regs.TR', '[abs+X] dummy'); g.write('regs.TA', 'regs.A', '[abs+X]=')
    elif opc == 0xD6:
        g.fetch16('!abs'); _idxffff(g, 'regs.Y')
        g.read('regs.TA', 'regs.TR', '[abs+Y] dummy'); g.write('regs.TA', 'regs.A', '[abs+Y]=')
    elif opc == 0xC7:
        g.fetch('regs.TA', 'dp'); _idxff(g, 'regs.X')
        g.load('regs.TA', 'regs.TA2', '[dp+X] lo'); g.load('regs.TA + 1', 'regs.TR', '[dp+X] hi')
        g.L('regs.TA2 |= (regs.TR << 8);'); g.read('regs.TA2', 'regs.TR', 'dummy')
        g.write('regs.TA2', 'regs.A', '[X-ind]=')
    elif opc == 0xD7:
        g.fetch('regs.TR', 'dp')
        g.load('regs.TR', 'regs.TA', '[dp] lo'); g.load('regs.TR + 1', 'regs.TA2', '[dp] hi')
        g.L('regs.TA = ((regs.TA | (regs.TA2 << 8)) + regs.Y) & 0xFFFF;'); g.idle()
        g.read('regs.TA', 'regs.TR', 'dummy'); g.write('regs.TA', 'regs.A', '[Y-ind]=')
    else:
        raise SystemExit(f'unhandled MOV {opc:02X}')

def emit_MOVW(g, opc):
    if opc == 0xBA:   # YA, dp
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.A', '[dp] lo'); g.idle()
        g.load('regs.TA + 1', 'regs.Y', '[dp] hi')
        g.L('regs.P.N = (regs.Y & 0x80) >>> 7;'); g.L('regs.P.Z = +(!regs.A && !regs.Y);')
    elif opc == 0xDA: # dp, YA
        g.fetch('regs.TA', 'dp'); g.load('regs.TA', 'regs.TR', '[dp] dummy')
        g.store('regs.TA', 'regs.A', '[dp] lo='); g.store('regs.TA + 1', 'regs.Y', '[dp] hi=')
    else:
        raise SystemExit(f'unhandled MOVW {opc:02X}')

# ============================================================================
# C++ emission + structure self-check
# ============================================================================
BRANCH_AM = {'PC_R', 'PC_R_BIT', 'PC_R_D', 'PC_R_D_X', 'DP_R', 'RY_R'}

def func_name(opc):
    return f'opcode_{opc:02x}'

def emit_cpp(opc):
    info = OPS[opc]
    g = emit(opc)
    lines = ['template<mode M>', f'static void {func_name(opc)}(core &cpu)']
    lines.append('{')
    lines.append('    switch (cpu.regs.TCU) {')
    n = len(g.cycles)
    for i, cyc in enumerate(g.cycles):
        case_no = i + 2          # body cases start at TCU==2
        is_last = (i == n - 1)
        lines.append(f'        case {case_no}: {{')
        for ln in cyc['lines']:
            lines.append('            ' + ln)
        if is_last:
            lines.append('            cpu.regs.TCU = 0;')
        lines.append('            break; }')
    lines.append('    }')
    lines.append('}')
    return '\n'.join(lines)

def check_structures():
    bad = []
    for opc in range(0x100):
        g = emit(opc)
        got = g.struct()
        want = OPS[opc]['struct']
        am = OPS[opc]['am']
        if am in BRANCH_AM:
            # taken path = full struct; not-taken = struct minus trailing 2 idles
            ok = (got == want) or (got[:-2] == want)
            if not ok:
                bad.append((opc, am, got, want, 'BR'))
        else:
            if got != want:
                bad.append((opc, am, got, want, ''))
    return bad

def emit_file():
    out = []
    out.append('// Auto-generated by tools/spc700gen/spc700gen.py -- CYCLE-STEPPED.')
    out.append('// One TCU case == one cycle == at most one bus access. Opcode fetch is cycle 1')
    out.append('// core::cycle; body cases start at TCU==2). ALU logic ported from spc700_core_generator.js.')
    out.append('#include "spc700.h"')
    out.append('')
    out.append('namespace SPC700 {')
    out.append('')
    for opc in range(0x100):
        out.append(emit_cpp(opc))
        out.append('')
    # dispatch table
    out.append('const ins_func decoded_opcodes[3][0x100] = {')
    for mode in ('plain', 'debug', 'test'):
        out.append('    {')
        row = []
        for opc in range(0x100):
            row.append(f'&{func_name(opc)}<mode::{mode}>')
            if len(row) == 4:
                out.append('        ' + ', '.join(row) + ',')
                row = []
        out.append('    },')
    out.append('};')
    out.append('')
    out.append('}')
    return '\n'.join(out)

if __name__ == '__main__':
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument('--check', action='store_true', help='structure self-check vs SSTs')
    ap.add_argument('--one', type=lambda x: int(x, 16), help='print one opcode (hex)')
    ap.add_argument('-o', '--out', help='write generated cpp to path')
    args = ap.parse_args()
    if args.one is not None:
        print(emit_cpp(args.one)); sys.exit(0)
    if args.check:
        bad = check_structures()
        if not bad:
            print('STRUCTURE OK: all 256 opcodes match SST structure (branch taken/not-taken allowed)')
        else:
            print(f'STRUCTURE MISMATCHES: {len(bad)}')
            for opc, am, got, want, tag in bad:
                print(f'  {opc:02X} {OPS[opc]["mn"]:5} {am:18} got={got:14} want={want:14} {tag}')
        sys.exit(0 if not bad else 1)
    if args.out:
        open(args.out, 'w').write(emit_file() + '\n')
        print(f'wrote {args.out}')
    else:
        print(emit_file())
