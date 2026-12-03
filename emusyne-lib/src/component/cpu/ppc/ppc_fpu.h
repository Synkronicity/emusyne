#pragma once
#include "ppc.h"

// The floating-point instructions (ppc_fpu.cpp): Book I chapter 4, with MSR[FP] and the
// floating-point enabled exception of Book III. The opcode table in ppc_ops.cpp names them.
namespace PPC::fp {

// Loads and stores.
void op_lfs(core &c, u32 op);
void op_lfsu(core &c, u32 op);
void op_lfsx(core &c, u32 op);
void op_lfsux(core &c, u32 op);
void op_lfd(core &c, u32 op);
void op_lfdu(core &c, u32 op);
void op_lfdx(core &c, u32 op);
void op_lfdux(core &c, u32 op);
void op_stfs(core &c, u32 op);
void op_stfsu(core &c, u32 op);
void op_stfsx(core &c, u32 op);
void op_stfsux(core &c, u32 op);
void op_stfd(core &c, u32 op);
void op_stfdu(core &c, u32 op);
void op_stfdx(core &c, u32 op);
void op_stfdux(core &c, u32 op);
void op_stfiwx(core &c, u32 op);

// Moves.
void op_fmr(core &c, u32 op);
void op_fneg(core &c, u32 op);
void op_fabs(core &c, u32 op);
void op_fnabs(core &c, u32 op);

// Arithmetic: double (primary 63) and single (59).
void op_fadd(core &c, u32 op);
void op_fadds(core &c, u32 op);
void op_fsub(core &c, u32 op);
void op_fsubs(core &c, u32 op);
void op_fmul(core &c, u32 op);
void op_fmuls(core &c, u32 op);
void op_fdiv(core &c, u32 op);
void op_fdivs(core &c, u32 op);
void op_fsqrt(core &c, u32 op);
void op_fsqrts(core &c, u32 op);
void op_fres(core &c, u32 op);
void op_frsqrte(core &c, u32 op);
void op_fmadd(core &c, u32 op);
void op_fmadds(core &c, u32 op);
void op_fmsub(core &c, u32 op);
void op_fmsubs(core &c, u32 op);
void op_fnmadd(core &c, u32 op);
void op_fnmadds(core &c, u32 op);
void op_fnmsub(core &c, u32 op);
void op_fnmsubs(core &c, u32 op);
void op_fsel(core &c, u32 op);

// Rounding and conversion.
void op_frsp(core &c, u32 op);
void op_fctiw(core &c, u32 op);
void op_fctiwz(core &c, u32 op);
void op_fctid(core &c, u32 op);
void op_fctidz(core &c, u32 op);
void op_fcfid(core &c, u32 op);

// Compares.
void op_fcmpu(core &c, u32 op);
void op_fcmpo(core &c, u32 op);

// The FPSCR.
void op_mffs(core &c, u32 op);
void op_mcrfs(core &c, u32 op);
void op_mtfsfi(core &c, u32 op);
void op_mtfsf(core &c, u32 op);
void op_mtfsb0(core &c, u32 op);
void op_mtfsb1(core &c, u32 op);

} // namespace PPC::fp
