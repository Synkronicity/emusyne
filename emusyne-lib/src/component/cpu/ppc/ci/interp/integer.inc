// ---- Integer ----

// rD = (rA|0) + imm (addi; addis with the immediate shifted at build).
template<bool RA0> PPC_CI_CC void h_addi(CI_ARGS) {
    gpr(cpu, c->p.r.rd) = (RA0 ? 0 : gpr(cpu, c->p.r.ra)) + static_cast<u64>(static_cast<i64>(c->p.r.imm));
    CI_NEXT;
}
PPC_CI_CC void h_mulli(CI_ARGS) {
    gpr(cpu, c->p.r.rd) = static_cast<u64>(static_cast<i64>(gpr(cpu, c->p.r.ra)) * static_cast<i64>(c->p.r.imm));
    CI_NEXT;
}
// subfic: rD = ~rA + imm + 1, CA its carry in the mode's width.
template<bool SF> PPC_CI_CC void h_subfic(CI_ARGS) {
    const u64 a = ~gpr(cpu, c->p.r.ra), b = static_cast<u64>(static_cast<i64>(c->p.r.imm));
    const u64 r = a + b + 1;
    u64 carry;
    if constexpr (SF) carry = static_cast<u64>((static_cast<unsigned __int128>(a) + b + 1) >> 64);
    else carry = (zext32(a) + zext32(b) + 1) >> 32;
    gpr(cpu, c->p.r.rd) = r;
    set_ca(cpu, carry);
    CI_NEXT;
}

// Logical immediates: rA = f(rS, uimm); andi./andis. record.
struct op_or { static u64 f(u64 a, u64 b) { return a | b; } };
struct op_xor { static u64 f(u64 a, u64 b) { return a ^ b; } };
struct op_and { static u64 f(u64 a, u64 b) { return a & b; } };
struct op_andc { static u64 f(u64 a, u64 b) { return a & ~b; } };
struct op_orc { static u64 f(u64 a, u64 b) { return a | ~b; } };
struct op_nand { static u64 f(u64 a, u64 b) { return ~(a & b); } };
struct op_nor { static u64 f(u64 a, u64 b) { return ~(a | b); } };
struct op_eqv { static u64 f(u64 a, u64 b) { return ~(a ^ b); } };
struct op_slw { static u64 f(u64 a, u64 b) { return (zext32(a) << (b & 63)) & 0xffffffffull; } };
struct op_srw { static u64 f(u64 a, u64 b) { return zext32(a) >> (b & 63); } };
struct op_sld { static u64 f(u64 a, u64 b) { return (b & 64) ? 0 : a << (b & 63); } };
struct op_srd { static u64 f(u64 a, u64 b) { return (b & 64) ? 0 : a >> (b & 63); } };
template<class Op, bool RC, bool SF> PPC_CI_CC void h_logic_imm(CI_ARGS) {
    const u64 v = Op::f(gpr(cpu, c->p.r.rd), static_cast<u32>(c->p.r.imm));
    gpr(cpu, c->p.r.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
// X-form logical and shifts: rA = f(rS, rB).
template<class Op, bool RC, bool SF> PPC_CI_CC void h_logic(CI_ARGS) {
    const u64 v = Op::f(gpr(cpu, c->p.r.rd), gpr(cpu, c->p.r.rb));
    gpr(cpu, c->p.r.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
// One-source logical: rA = f(rS).
struct op_extsb { static u64 f(u64 a) { return static_cast<u64>(static_cast<i64>(static_cast<i8>(a))); } };
struct op_extsh { static u64 f(u64 a) { return static_cast<u64>(static_cast<i64>(static_cast<i16>(a))); } };
struct op_extsw { static u64 f(u64 a) { return sext32(a); } };
struct op_cntlzw { static u64 f(u64 a) { return static_cast<u64>(std::countl_zero(static_cast<u32>(a))); } };
struct op_cntlzd { static u64 f(u64 a) { return static_cast<u64>(std::countl_zero(a)); } };
template<class Op, bool RC, bool SF> PPC_CI_CC void h_logic1(CI_ARGS) {
    const u64 v = Op::f(gpr(cpu, c->p.r.rd));
    gpr(cpu, c->p.r.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
// XO-form without OE: rD = f(rA, rB).
struct op_add { static u64 f(u64 a, u64 b) { return a + b; } };
struct op_subf { static u64 f(u64 a, u64 b) { return b - a; } };
struct op_mullw {
    static u64 f(u64 a, u64 b) { return static_cast<u64>(static_cast<i64>(static_cast<i32>(a)) * static_cast<i32>(b)); }
};
struct op_mulld { static u64 f(u64 a, u64 b) { return a * b; } };
struct op_mulhdu {
    static u64 f(u64 a, u64 b) { return static_cast<u64>((static_cast<unsigned __int128>(a) * b) >> 64); }
};
template<class Op, bool RC, bool SF> PPC_CI_CC void h_xo(CI_ARGS) {
    const u64 v = Op::f(gpr(cpu, c->p.r.ra), gpr(cpu, c->p.r.rb));
    gpr(cpu, c->p.r.rd) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
template<bool RC, bool SF> PPC_CI_CC void h_neg(CI_ARGS) {
    const u64 v = ~gpr(cpu, c->p.r.ra) + 1;
    gpr(cpu, c->p.r.rd) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
// srawi: CA when a negative value loses one bits.
template<bool RC, bool SF> PPC_CI_CC void h_srawi(CI_ARGS) {
    const i32 s = static_cast<i32>(gpr(cpu, c->p.r.rd));
    const u32 n = c->p.r.rb;
    set_ca(cpu, static_cast<u64>(s < 0) & static_cast<u64>((static_cast<u32>(s) & ((1u << n) - 1)) != 0));
    const u64 v = sext32(static_cast<u32>(s >> n));
    gpr(cpu, c->p.r.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}

// ---- Rotates ----

// rlwinm: the mask's upper word is all ones when it wraps (WRAP), else zero.
template<bool RC, bool SF, bool WRAP> PPC_CI_CC void h_rlwinm(CI_ARGS) {
    const u64 mask = (WRAP ? 0xffffffff00000000ull : 0) | c->p.m.mask;
    const u64 v = rotl32(gpr(cpu, c->p.m.rs), c->p.m.sh) & mask;
    gpr(cpu, c->p.m.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
template<bool RC, bool SF, bool WRAP> PPC_CI_CC void h_rlwnm(CI_ARGS) {
    const u64 mask = (WRAP ? 0xffffffff00000000ull : 0) | c->p.m.mask;
    const u64 v = rotl32(gpr(cpu, c->p.m.rs), static_cast<u32>(gpr(cpu, c->p.m.rb)) & 31) & mask;
    gpr(cpu, c->p.m.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
template<bool RC, bool SF, bool WRAP> PPC_CI_CC void h_rlwimi(CI_ARGS) {
    const u64 mask = (WRAP ? 0xffffffff00000000ull : 0) | c->p.m.mask;
    const u64 v = (rotl32(gpr(cpu, c->p.m.rs), c->p.m.sh) & mask) | (gpr(cpu, c->p.m.ra) & ~mask);
    gpr(cpu, c->p.m.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT;
}
// The 64-bit rotates: the mask in the extension cell. INSERT keeps rA's bits outside it; BY_RB
// rotates by rB's low six bits.
template<bool RC, bool SF, bool INSERT, bool BY_RB> PPC_CI_CC void h_rld(CI_ARGS) {
    const u64 mask = c[1].p.raw;
    const u32 n = BY_RB ? static_cast<u32>(gpr(cpu, c->p.m.rb)) & 63 : c->p.m.sh;
    const u64 r = std::rotl(gpr(cpu, c->p.m.rs), static_cast<int>(n));
    const u64 v = INSERT ? (r & mask) | (gpr(cpu, c->p.m.ra) & ~mask) : r & mask;
    gpr(cpu, c->p.m.ra) = v;
    if constexpr (RC) record<SF>(cpu, v);
    CI_NEXT2;
}

// ---- Compares: L picks the doubleword; IMM compares with the cell's immediate ----

template<bool L, bool IMM> PPC_CI_CC void h_cmp(CI_ARGS) {
    const u64 a = gpr(cpu, c->p.r.ra);
    const i64 x = L ? static_cast<i64>(a) : static_cast<i64>(static_cast<i32>(a));
    i64 y;
    if constexpr (IMM) y = c->p.r.imm;
    else {
        const u64 b = gpr(cpu, c->p.r.rb);
        y = L ? static_cast<i64>(b) : static_cast<i64>(static_cast<i32>(b));
    }
    set_crf(cpu, c->p.r.crf, compare(x, y) | so(cpu));
    CI_NEXT;
}
template<bool L, bool IMM> PPC_CI_CC void h_cmpl(CI_ARGS) {
    const u64 a = gpr(cpu, c->p.r.ra);
    const u64 x = L ? a : zext32(a);
    u64 y;
    if constexpr (IMM) y = static_cast<u32>(c->p.r.imm);
    else {
        const u64 b = gpr(cpu, c->p.r.rb);
        y = L ? b : zext32(b);
    }
    set_crf(cpu, c->p.r.crf, compare_u(x, y) | so(cpu));
    CI_NEXT;
}
