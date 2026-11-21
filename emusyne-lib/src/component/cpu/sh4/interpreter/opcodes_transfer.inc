SH4ins(MOV) {
    RN = RM;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVI) {
    RN = sign_extend<8>(IMM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVA) {
    cpu->regs.R[0] = (CUR_PC & 0xFFFFFFFC) + (DISP * 4) + 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWI) {
    u32 addr = CUR_PC + (DISP * 2) + 4;
    u32 val = READ16(addr);
    RN = sign_extend<16>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLI) {
    u32 addr = (CUR_PC & 0xFFFFFFFC) + (DISP * 4) + 4;
    RN = READ32(addr);
    PCinc;
    DISPATCH_NEXT;
}

#define BAKED_OFF(ins) ((static_cast<u32>(static_cast<u16>((ins)->disp)) << 16) | static_cast<u32>((ins)->imm))
#if SH4_BAKE_AUDIT
#define BAKE_AUDIT_LIT(ins) g_bake_audit.on_lit_exec(BAKED_OFF(ins));
#else
#define BAKE_AUDIT_LIT(ins)
#endif
SH4ins(MOVLI_RAM) {
    BAKE_AUDIT_LIT(ins) auto *p = cpu->ram_at(BAKED_OFF(ins));
    RN = *reinterpret_cast<u32 *>(p);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWI_RAM) {
    BAKE_AUDIT_LIT(ins) auto *p = cpu->ram_at(BAKED_OFF(ins));
    RN = sign_extend<16>(*reinterpret_cast<u16 *>(p));
    PCinc;
    DISPATCH_NEXT;
}
#define BAKED_VAL(ins) ((static_cast<u32>(static_cast<u16>((ins)->disp)) << 16) | static_cast<u32>((ins)->imm))
SH4ins(MOVLI_CONST) {
    RN = BAKED_VAL(ins);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWI_CONST) {
    RN = sign_extend<16>(static_cast<u16>((ins)->imm));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBL)
{
    u32 val = READ8(RM);
    RN = sign_extend<8>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWL)
{
    u32 val = READ16(RM);
    RN = sign_extend<16>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLL)
{
    RN = READ32(RM);
    /*R[n] = Read_32 (R[m]);
    PC += 2;*/
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBS)
{
    WRITE8(RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWS)
{
    WRITE16(RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLS)
{
    WRITE32(RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBP)
{
    u32 val = READ8(RM);
    RN = sign_extend<8>(val);
    if (ins->Rn != ins->Rm)
        RM += 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWP)
{
    u32 val = READ16(RM);
    RN = sign_extend<16>(val);
    if (ins->Rn != ins->Rm)
        RM += 2;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLP)
{
    RN = READ32(RM);
    if (ins->Rn != ins->Rm)
        RM += 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBM)
{
    WRITE8(RN - 1, RM);
    RN -= 1;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWM)
{
    WRITE16(RN - 2, RM);
    RN -= 2;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLM)
{
    WRITE32(RN - 4, RM);
    RN -= 4;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBL4)
{
    u32 val = READ8(RM + DISP);
    R(0) = sign_extend<8>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWL4)
{
    u32 val = READ16(RM + (DISP * 2));
    R(0) = sign_extend<16>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLL4)
{
    RN = READ32(RM + (DISP * 4));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBS4)
{
    WRITE8(RN + DISP, R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWS4) {
    WRITE16(RN + (DISP * 2), R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLS4) {
    WRITE32(RN + (DISP << 2), RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBL0) {
    u32 val = READ8(R(0) + RM);
    RN = sign_extend<8>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWL0) {
    RN = READ16(RM + R(0));
    RN = sign_extend<16>(RN);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLL0) {
    RN = READ32(R(0) + RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBS0) {
    WRITE8(R(0) + RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWS0) {
    WRITE16(R(0) + RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLS0) {
    WRITE32(R(0) + RN, RM);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBLG) {
    u32 val = READ8(ins->disp + cpu->regs.GBR);
    R(0) = sign_extend<8>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWLG) {
    u32 val = READ16((ins->disp * 2) + cpu->regs.GBR);
    R(0) = sign_extend<16>(val);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLLG) {
    R(0) = READ32((ins->disp * 4) + cpu->regs.GBR);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVBSG) {
    WRITE8(ins->disp + cpu->regs.GBR, R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVWSG) {
    WRITE16((ins->disp << 1) + cpu->regs.GBR, R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVLSG) {
    WRITE32((ins->disp << 2) + cpu->regs.GBR, R(0));
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(MOVT) {
    RN = cpu->regs.SR.T;
    assert(RN < 2); // TODO: remove
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SWAPB) {
    u32 tmp = RM;
    RN = tmp & 0xFFFF0000;
    RN |= ((tmp >> 8) & 0xFF);
    RN |= (tmp << 8) & 0xFF00;
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(SWAPW) {
    RN = ((RM & 0xFFFF0000) >> 16) | ((RM & 0xFFFF) << 16);
    PCinc;
    DISPATCH_NEXT;
}

SH4ins(XTRCT) {
    RN = ((RM << 16) & 0xFFFF0000) | ((RN >> 16) & 0x0000FFFF);
    PCinc;
    DISPATCH_NEXT;
}
