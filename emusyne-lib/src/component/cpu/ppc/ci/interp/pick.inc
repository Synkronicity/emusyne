// ---- Choosing a handler: the instruction's table entry names it; its fields fill the cell ----

inline u32 f_rd(u32 op) { return (op >> 21) & 31; }
inline u32 f_ra(u32 op) { return (op >> 16) & 31; }
inline u32 f_rb(u32 op) { return (op >> 11) & 31; }
inline bool f_rc(u32 op) { return op & 1; }
inline bool f_oe(u32 op) { return (op >> 10) & 1; }
inline i32 f_simm(u32 op) { return static_cast<i16>(op & 0xffff); }
inline u32 f_uimm(u32 op) { return op & 0xffff; }
inline u32 f_crf(u32 op) { return (op >> 23) & 7; }
inline u64 mask64(u32 mb, u32 me) {
    const u64 from_mb = ~0ull >> mb, to_me = ~0ull << (63 - me);
    return mb <= me ? (from_mb & to_me) : (from_mb | to_me);
}

template<u32 SIZE, bool SIGN, bool REV, form F> handler pick_load(bool sf) {
    return sf ? &h_load<SIZE, SIGN, REV, F, true> : &h_load<SIZE, SIGN, REV, F, false>;
}
template<u32 SIZE, bool SIGN, bool REV> handler pick_load_form(form f, bool sf) {
    switch (f) {
        case F_D: return pick_load<SIZE, SIGN, REV, F_D>(sf);
        case F_D0: return pick_load<SIZE, SIGN, REV, F_D0>(sf);
        case F_X: return pick_load<SIZE, SIGN, REV, F_X>(sf);
        case F_X0: return pick_load<SIZE, SIGN, REV, F_X0>(sf);
        case F_DU: return pick_load<SIZE, SIGN, REV, F_DU>(sf);
        case F_XU: return pick_load<SIZE, SIGN, REV, F_XU>(sf);
    }
    return nullptr;
}
template<u32 SIZE, bool REV, form F> handler pick_store(bool sf) {
    return sf ? &h_store<SIZE, REV, F, true> : &h_store<SIZE, REV, F, false>;
}
template<u32 SIZE, bool REV> handler pick_store_form(form f, bool sf) {
    switch (f) {
        case F_D: return pick_store<SIZE, REV, F_D>(sf);
        case F_D0: return pick_store<SIZE, REV, F_D0>(sf);
        case F_X: return pick_store<SIZE, REV, F_X>(sf);
        case F_X0: return pick_store<SIZE, REV, F_X0>(sf);
        case F_DU: return pick_store<SIZE, REV, F_DU>(sf);
        case F_XU: return pick_store<SIZE, REV, F_XU>(sf);
    }
    return nullptr;
}

// A load or store by its table name: size, sign, byte order, form. Unknown names: false.
struct access_kind {
    u32 size{};
    bool sign{}, rev{}, store{}, ds{};
    char shape{}; // 'd' displacement, 'x' indexed
    bool update{};
};
bool access_of(op_id id, access_kind &k) {
    struct row { op_id id; u32 size; bool sign, rev, store, ds; char shape; bool update; };
    static constexpr row rows[] = {
        {op_id::lbz, 1, false, false, false, false, 'd', false}, {op_id::lbzu, 1, false, false, false, false, 'd', true},
        {op_id::lbzx, 1, false, false, false, false, 'x', false}, {op_id::lbzux, 1, false, false, false, false, 'x', true},
        {op_id::lhz, 2, false, false, false, false, 'd', false}, {op_id::lhzu, 2, false, false, false, false, 'd', true},
        {op_id::lhzx, 2, false, false, false, false, 'x', false}, {op_id::lhzux, 2, false, false, false, false, 'x', true},
        {op_id::lha, 2, true, false, false, false, 'd', false}, {op_id::lhau, 2, true, false, false, false, 'd', true},
        {op_id::lhax, 2, true, false, false, false, 'x', false}, {op_id::lhaux, 2, true, false, false, false, 'x', true},
        {op_id::lwz, 4, false, false, false, false, 'd', false}, {op_id::lwzu, 4, false, false, false, false, 'd', true},
        {op_id::lwzx, 4, false, false, false, false, 'x', false}, {op_id::lwzux, 4, false, false, false, false, 'x', true},
        {op_id::lwa, 4, true, false, false, true, 'd', false}, {op_id::lwax, 4, true, false, false, false, 'x', false},
        {op_id::lwaux, 4, true, false, false, false, 'x', true},
        {op_id::ld, 8, false, false, false, true, 'd', false}, {op_id::ldu, 8, false, false, false, true, 'd', true},
        {op_id::ldx, 8, false, false, false, false, 'x', false}, {op_id::ldux, 8, false, false, false, false, 'x', true},
        {op_id::lhbrx, 2, false, true, false, false, 'x', false}, {op_id::lwbrx, 4, false, true, false, false, 'x', false},
        {op_id::ldbrx, 8, false, true, false, false, 'x', false},
        {op_id::stb, 1, false, false, true, false, 'd', false}, {op_id::stbu, 1, false, false, true, false, 'd', true},
        {op_id::stbx, 1, false, false, true, false, 'x', false}, {op_id::stbux, 1, false, false, true, false, 'x', true},
        {op_id::sth, 2, false, false, true, false, 'd', false}, {op_id::sthu, 2, false, false, true, false, 'd', true},
        {op_id::sthx, 2, false, false, true, false, 'x', false}, {op_id::sthux, 2, false, false, true, false, 'x', true},
        {op_id::stw, 4, false, false, true, false, 'd', false}, {op_id::stwu, 4, false, false, true, false, 'd', true},
        {op_id::stwx, 4, false, false, true, false, 'x', false}, {op_id::stwux, 4, false, false, true, false, 'x', true},
        {op_id::std, 8, false, false, true, true, 'd', false}, {op_id::stdu, 8, false, false, true, true, 'd', true},
        {op_id::stdx, 8, false, false, true, false, 'x', false}, {op_id::stdux, 8, false, false, true, false, 'x', true},
        {op_id::sthbrx, 2, false, true, true, false, 'x', false}, {op_id::stwbrx, 4, false, true, true, false, 'x', false},
        {op_id::stdbrx, 8, false, true, true, false, 'x', false},
    };
    for (const row &r : rows)
        if (id == r.id) {
            k = {r.size, r.sign, r.rev, r.store, r.ds, r.shape, r.update};
            return true;
        }
    return false;
}

template<u32 SIZE, bool SIGN, bool REV> handler pick_io_load_form(form f, bool sf) {
#define IO_L(FF) (sf ? &h_io_load<SIZE, SIGN, REV, FF, true> : &h_io_load<SIZE, SIGN, REV, FF, false>)
    switch (f) {
        case F_D: return IO_L(F_D);
        case F_D0: return IO_L(F_D0);
        case F_X: return IO_L(F_X);
        case F_X0: return IO_L(F_X0);
        case F_DU: return IO_L(F_DU);
        case F_XU: return IO_L(F_XU);
    }
#undef IO_L
    return nullptr;
}
template<u32 SIZE, bool REV> handler pick_io_store_form(form f, bool sf) {
#define IO_S(FF) (sf ? &h_io_store<SIZE, REV, FF, true> : &h_io_store<SIZE, REV, FF, false>)
    switch (f) {
        case F_D: return IO_S(F_D);
        case F_D0: return IO_S(F_D0);
        case F_X: return IO_S(F_X);
        case F_X0: return IO_S(F_X0);
        case F_DU: return IO_S(F_DU);
        case F_XU: return IO_S(F_XU);
    }
#undef IO_S
    return nullptr;
}

// Picks among the RC and SF instantiations.
#define PICK_RC_SF(T, ...)                                                                                 \
    (rc ? (sf ? &T<__VA_ARGS__ __VA_OPT__(, ) true, true> : &T<__VA_ARGS__ __VA_OPT__(, ) true, false>)    \
        : (sf ? &T<__VA_ARGS__ __VA_OPT__(, ) false, true> : &T<__VA_ARGS__ __VA_OPT__(, ) false, false>))

struct built {
    cell first{}, extension{};
    bool uses_extension{}, terminator{}, charge_back{}; // charge_back: h_exec's, the charge of what follows it in the top of its raw
    // A static branch's link cells after the extension (b one, bc two): 0 linkable (its target in
    // the block's page), 1 never.
    u32 links{};
    u64 link_init[2]{};
};

template<bool SF, ctr_mode CTR, cond_mode COND, bool KEY>
handler pick_bc_key(u32 kind, bool lk) {
    if (kind == 0) return lk ? &h_bc<SF, CTR, COND, true, KEY> : &h_bc<SF, CTR, COND, false, KEY>;
    if (kind == 1) return lk ? &h_bclr<SF, CTR, COND, true, KEY> : &h_bclr<SF, CTR, COND, false, KEY>;
    if constexpr (CTR == CTR_NONE) return lk ? &h_bcctr<SF, COND, true, KEY> : &h_bcctr<SF, COND, false, KEY>;
    return nullptr;
}
// Keyed blocks are 64-bit mode's only (folds needs a 64-bit address).
template<bool SF, ctr_mode CTR, cond_mode COND>
handler pick_bc(u32 kind, bool lk, bool keyed) {
    if constexpr (SF)
        if (keyed) return pick_bc_key<SF, CTR, COND, true>(kind, lk);
    return pick_bc_key<SF, CTR, COND, false>(kind, lk);
}
template<bool SF> handler pick_bc_modes(u32 bo, u32 kind, bool lk, bool keyed) {
    const bool use_ctr = kind != 2 && !(bo & 4);
    const ctr_mode ctr = !use_ctr ? CTR_NONE : (bo & 2) ? CTR_Z : CTR_NZ;
    const cond_mode cond = (bo & 0x10) ? COND_ALWAYS : (bo & 8) ? COND_SET : COND_CLEAR;
#define PICK_COND(CTRV)                                                                                     \
    (cond == COND_ALWAYS ? pick_bc<SF, CTRV, COND_ALWAYS>(kind, lk, keyed)                                  \
                         : cond == COND_SET ? pick_bc<SF, CTRV, COND_SET>(kind, lk, keyed) : pick_bc<SF, CTRV, COND_CLEAR>(kind, lk, keyed))
    return ctr == CTR_NONE ? PICK_COND(CTR_NONE) : ctr == CTR_NZ ? PICK_COND(CTR_NZ) : PICK_COND(CTR_Z);
#undef PICK_COND
}

// The cell for op at cia, or false where this CI has none (the interpreter runs it).
// Whether an instruction can be an I/O cell: a plain integer load or store (access_of's), where the
// CI's fast accesses are on. Only these are demoted (engine::demote) or built as I/O cells: an I/O
// flag on anything else (an FP, VMX or cache instruction that reached a device, or another
// instruction now at that physical address) would have its extension slot taken from the next
// instruction's cell, whose operands build then overwrote with a refund (CoD2's script compile
// error, 2026-12-06).
bool io_capable(u32 op) {
    const op_entry *e = decode(op);
    access_kind k;
    return e && fault_map::available && access_of(e->id, k);
}
