// Pinned (section 5): the CPU, the window, the run state, and the aperture (the CI's handlers'
// fourth preserve-none argument: entered with it, every way out leaves it there). 31 is SP in an
// add/sub immediate and as an address's base.
constexpr u32 CPU = 20, WIN = 21, RS = 22, AP = 23, SP = 31;
// Scratch.
constexpr u32 T0 = 9, T1 = 10, T2 = 11, T3 = 12, T4 = 13, D0 = 16, D1 = 17;
// The budget (rule 1): the run state's, held in x15 while native code runs. A block's entry loads
// it (a link enters past that load, with it live), a charge is a subs on it, and every way out
// (an exit, the dispatch, a helper call, a fault, a guard's) stores it back.
constexpr u32 BUD = 15;
// Lazy CR: a compare's field held as the host's NZCV here (mrs) until something needs its byte.
constexpr u32 CRSNAP = 14;
// XBOX360_JIT_LAZY_CR=0: each compare builds its CR byte at once, as before 2026-12-12.
bool lazy_cr() {
    static const bool on = [] {
        const char *v = test_env("XBOX360_JIT_LAZY_CR");
        return !v || *v != '0';
    }();
    return on;
}
// The CR nibble (LT GT EQ in bits 3-1) for each NZCV (N 8, Z 4, C 2, V 1), four bits each: a
// signed compare's, an unsigned one's.
constexpr u64 cr_nibbles(bool is_signed) {
    u64 t = 0;
    for (u32 f = 0; f < 16; ++f) {
        const bool n = f & 8, z = f & 4, c = f & 2, v = f & 1;
        const bool lt = is_signed ? n != v : !c, gt = is_signed ? !z && n == v : c && !z;
        t |= static_cast<u64>((lt ? 8 : 0) | (gt ? 4 : 0) | (z ? 2 : 0)) << (4 * f);
    }
    return t;
}
// Instructions a pending CR field (compiler::cr_pending) stays pending over: emitted inline, with
// no call into C, no read or write of the CR's bytes in memory (a bc's read: cr_ready; a record
// form's write: cr_from_flags), and XER[SO] unchanged (no OE form). Anything else builds it first.
bool keeps_cr(op_id id, u32 op) {
    switch (id) {
        case op_id::add: case op_id::addc: case op_id::adde: case op_id::addze: case op_id::addme: case op_id::subf:
        case op_id::subfc: case op_id::subfe: case op_id::subfze: case op_id::subfme: case op_id::neg: case op_id::mullw:
        case op_id::mulld: case op_id::divw: case op_id::divwu: case op_id::divd: case op_id::divdu:
            return !((op >> 10) & 1); // OE: XER[SO]
        case op_id::addi: case op_id::addis: case op_id::addic: case op_id::addic_rc: case op_id::subfic: case op_id::mulli:
        case op_id::mulhw: case op_id::mulhwu: case op_id::mulhd: case op_id::mulhdu:
        case op_id::and_: case op_id::andc: case op_id::andi_rc: case op_id::andis_rc: case op_id::or_: case op_id::orc:
        case op_id::ori: case op_id::oris: case op_id::xor_: case op_id::xori: case op_id::xoris: case op_id::nand:
        case op_id::nor: case op_id::eqv: case op_id::extsb: case op_id::extsh: case op_id::extsw: case op_id::cntlzw:
        case op_id::cntlzd: case op_id::rlwinm: case op_id::rlwimi: case op_id::rlwnm: case op_id::rldicl: case op_id::rldicr:
        case op_id::rldic: case op_id::rldimi: case op_id::rldcl: case op_id::rldcr: case op_id::slw: case op_id::srw:
        case op_id::sraw: case op_id::srawi: case op_id::sld: case op_id::srd: case op_id::srad: case op_id::sradi:
        case op_id::lbz: case op_id::lbzu: case op_id::lbzx: case op_id::lbzux: case op_id::lhz: case op_id::lhzu:
        case op_id::lhzx: case op_id::lhzux: case op_id::lha: case op_id::lhau: case op_id::lhax: case op_id::lhaux:
        case op_id::lwz: case op_id::lwzu: case op_id::lwzx: case op_id::lwzux: case op_id::lwa: case op_id::lwax:
        case op_id::lwaux: case op_id::ld: case op_id::ldu: case op_id::ldx: case op_id::ldux: case op_id::lhbrx:
        case op_id::lwbrx: case op_id::ldbrx: case op_id::stb: case op_id::stbu: case op_id::stbx: case op_id::stbux:
        case op_id::sth: case op_id::sthu: case op_id::sthx: case op_id::sthux: case op_id::stw: case op_id::stwu:
        case op_id::stwx: case op_id::stwux: case op_id::std: case op_id::stdu: case op_id::stdx: case op_id::stdux:
        case op_id::sthbrx: case op_id::stwbrx: case op_id::stdbrx: case op_id::cmp: case op_id::cmpi: case op_id::cmpl:
        case op_id::cmpli: case op_id::b: case op_id::bc: case op_id::bclr: case op_id::bcctr:
            return true;
        default:
            return false;
    }
}
// XBOX360_JIT_CR_AS_WAS=1: a pending CR field written to memory before a branch reads it, by record forms at once, and before
// any FP or VMX instruction, as before 2026-12-28 (a test's).
bool cr_as_was() {
    static const bool off = test_env("XBOX360_JIT_CR_AS_WAS") != nullptr;
    return off;
}
// The FP and vector instructions it stays pending over: all but those that read or write a CR field (compares, record forms)
// or more than their registers (mtfsf and its kin). One that calls into C writes it first by itself (call_interpreter).
bool keeps_cr_unit(std::string_view name, u32 op) {
    if (cr_as_was() || name.empty()) return false;
    if (name.starts_with("lf") || name.starts_with("stf") || name.starts_with("lv") || name.starts_with("stv")) return true;
    if (name[0] == 'v') return !name.starts_with("vcmp");
    return name[0] == 'f' && !name.starts_with("fcmp") && !(op & 1);
}
// XBOX360_JIT_LOOK_AT_PAGES=1 (a test's): into another page, by a link or along a trace, only where the aperture has code for the
// address now. A page whose TLB entry was evicted has none until the miss is taken, which code the engine follows passes by: the one
// thing in which it differs from the cached interpreter's on the fixed clock (Far Cry 3 to 80 G cycles: with this nothing does).
bool looks_at_pages() {
    static const bool on = test_env("XBOX360_JIT_LOOK_AT_PAGES") != nullptr;
    return on;
}
// (Test switches, looked up once: the environment has a lock of its own on macOS, and a trace asks some of them for each segment.)
bool no_links() {
    static const bool on = test_env("XBOX360_JIT_NO_LINKS") != nullptr;
    return on;
}
bool no_vmx_calls() {
    static const bool on = test_env("XBOX360_JIT_NO_VMX_CALLS") != nullptr;
    return on;
}
// The guest GPRs' host registers, in order of assignment.
constexpr u32 POOL[] = {19, 24, 25, 26, 27, 28, 0, 1, 2, 3, 4, 5, 6, 7, 8};
constexpr u32 POOL_SIZE = sizeof POOL / sizeof POOL[0];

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
