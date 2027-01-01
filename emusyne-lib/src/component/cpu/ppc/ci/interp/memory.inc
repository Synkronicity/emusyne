// ---- Loads and stores, through the data window ----

// The forms: D (rA|0 + d), X (rA|0 + rB), and their update forms (rA + ..., rA written after).
enum form : u8 { F_D, F_D0, F_X, F_X0, F_DU, F_XU };

// The whole 64-bit effective address: an update form writes it to rA in either mode (Book I
// 1.12.3); 32-bit mode drops its upper word only for the access (window_offset, access_address).
template<form F> inline u64 effective(core *cpu, const cell *c) {
    const u64 base = (F == F_D0 || F == F_X0) ? 0 : gpr(cpu, c->p.r.ra);
    const bool indexed = F == F_X || F == F_X0 || F == F_XU;
    return base + (indexed ? gpr(cpu, c->p.r.rb) : static_cast<u64>(static_cast<i64>(c->p.r.imm)));
}
template<bool SF> inline u64 access_address(u64 ea) { return SF ? ea : zext32(ea); }
// The window offset: the address itself below 4 GB; above it a keyed real-mode address's low word
// (folds), anything else in the reserved upper half that is never mapped.
template<bool SF> inline u64 window_offset(const core *cpu, const run_state *rs, u64 ea) {
    if constexpr (!SF) return zext32(ea);
    else {
        if (!(ea >> 32)) [[likely]] return ea;
        return folds(ea, cpu->regs.msr, MSR_DR, rs) ? (ea & 0x7fffffffull) : (zext32(ea) | 1ull << 32);
    }
}
template<u32 SIZE> inline u64 swap(u64 v) {
    if constexpr (SIZE == 1) return v;
    else if constexpr (SIZE == 2) return std::byteswap(static_cast<u16>(v));
    else if constexpr (SIZE == 4) return std::byteswap(static_cast<u32>(v));
    else return std::byteswap(v);
}
template<u32 SIZE> inline u64 extend(u64 v) {
    if constexpr (SIZE == 1) return static_cast<u64>(static_cast<i64>(static_cast<i8>(v)));
    else if constexpr (SIZE == 2) return static_cast<u64>(static_cast<i64>(static_cast<i16>(v)));
    else if constexpr (SIZE == 4) return sext32(v);
    else return v;
}

// REV: the byte-reversed forms, whose value is the bytes as they lie, read as little-endian.
template<u32 SIZE, bool SIGN, bool REV, form F, bool SF> PPC_CI_CC void h_load(CI_ARGS) {
    const u64 ea = effective<F>(cpu, c);
    const u64 raw = fault_map::load<SIZE>(cpu, c, rs->window + window_offset<SF>(cpu, rs, ea));
    const u64 v = REV ? raw : swap<SIZE>(raw);
    gpr(cpu, c->p.r.rd) = SIGN ? extend<SIZE>(v) : v;
    if constexpr (F == F_DU || F == F_XU) gpr(cpu, c->p.r.ra) = ea;
    CI_NEXT;
}
template<u32 SIZE, bool REV, form F, bool SF> PPC_CI_CC void h_store(CI_ARGS) {
    const u64 ea = effective<F>(cpu, c);
    const u64 v = gpr(cpu, c->p.r.rd);
    fault_map::store<SIZE>(cpu, c, rs->window + window_offset<SF>(cpu, rs, ea), REV ? v : swap<SIZE>(v));
    if constexpr (F == F_DU || F == F_XU) gpr(cpu, c->p.r.ra) = ea;
    CI_NEXT;
}

// dcbz (dcbz128 with bit 21): 32 (128) zero bytes at the address aligned down to them, as the
// interpreter's (op_dcbz), a doubleword at a time through the window. The block lies in one page, so
// only the first store can fault, before any byte is written: a slow access leaves for the
// interpreter at the instruction (it is not io_capable, so never demoted). The hypervisor's page
// zeroing loop (dcbzl at 0x3D0, real mode, so the CI's) was 57% of the exits to the interpreter on
// Dishonored's boat ride.
template<u32 BYTES, form F, bool SF> PPC_CI_CC void h_dcbz(CI_ARGS) {
    const u64 ea = effective<F>(cpu, c) & ~static_cast<u64>(BYTES - 1);
    u8 *const at = rs->window + window_offset<SF>(cpu, rs, ea);
    for (u32 i = 0; i < BYTES; i += 8) fault_map::store<8>(cpu, c, at + i, 0);
    CI_NEXT;
}
