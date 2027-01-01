// MIR's errors (a form it does not accept): the compile is declined, the context remade.
struct mir_refused : std::runtime_error {
    using std::runtime_error::runtime_error;
};
__attribute__((noreturn)) void on_mir_error(MIR_error_type_t, const char *format, ...) {
    char text[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    throw mir_refused(text);
}

// Each compiling thread's MIR context, made once and remade every RECYCLE compiles: MIR keeps each
// function's code in its own pages until the context ends (the code run is our copy in the pool).
constexpr u32 RECYCLE = 256;
struct mir_thread {
    MIR_context_t ctx{};
    u32 compiles{};
    // The context's native seam thunks (calls into C go through them) -> their copies in the
    // pool (jit::pool_keep), which the code calls: MIR's go with the context's code.
    std::unordered_map<void *, void *> seams;
    ~mir_thread() { drop(); }
    // After MIR's error the context may hold an unfinished module, and finishing it could raise
    // again: it is let go (leaked) instead. Its errors are forms this frontend did not foresee.
    void abandon() {
        ctx = nullptr;
        compiles = 0;
        seams.clear();
    }
    void drop() {
        if (!ctx) return;
        MIR_gen_finish(ctx);
        MIR_finish(ctx);
        ctx = nullptr;
        seams.clear();
    }
    MIR_context_t get() {
        if (ctx && compiles >= RECYCLE) drop();
        if (!ctx) {
            ctx = MIR_init2(nullptr, jsm::mir_code::allocator());
            MIR_set_error_func(ctx, on_mir_error);
            MIR_gen_init(ctx);
            // XBOX360_JIT_MIR_OPT=n (a test switch, 0-3): MIR's optimization level (default 2).
            static const unsigned level = [] {
                const char *v = test_env("XBOX360_JIT_MIR_OPT");
                return v && *v >= '0' && *v <= '3' ? static_cast<unsigned>(*v - '0') : 2u;
            }();
            MIR_gen_set_optimize_level(ctx, level);
            // x86-64: the lowerings of the NEON words and FMAs use the V128 scratch registers (kept out of allocation).
            if (X86_HOST) MIR_gen_set_x86_vector_scratch(ctx, 1);
            compiles = 0;
        }
        ++compiles;
        return ctx;
    }
};
thread_local mir_thread tls_mir;

inline u32 f_rd(u32 op) { return (op >> 21) & 31; }
inline u32 f_ra(u32 op) { return (op >> 16) & 31; }
inline u32 f_rb(u32 op) { return (op >> 11) & 31; }
inline i64 f_simm(u32 op) { return static_cast<i16>(op & 0xffff); }
inline u64 f_uimm(u32 op) { return op & 0xffff; }
inline u64 mask64(u32 mb, u32 me) {
    const u64 from_mb = ~0ull >> mb;
    const u64 to_me = ~0ull << (63 - me);
    return mb <= me ? (from_mb & to_me) : (from_mb | to_me);
}

// A site's recipe (MIR_USE) and its access, as the marker callback reports them.
struct recipe_seen {
    u64 id;
    size_t offset;
    std::vector<MIR_op_t> where; // each dirty register's final location, in the order named
};
struct access_seen {
    u64 id;
    size_t offset;
};
struct seen {
    std::vector<recipe_seen> recipes;
    std::vector<access_seen> accesses;
};
void on_marker(void *data, uint64_t id, size_t offset, MIR_reg_t, MIR_insn_t insn) {
    auto *s = static_cast<seen *>(data);
    if (!insn) return;
    if (insn->code == MIR_USE) {
        const MIR_op_t &tag = insn->ops[0];
        const bool recipe = insn->nops >= 2 && ((tag.mode == MIR_OP_UINT && tag.u.u == MIR_USE_CODE_MARKER) ||
                                                (tag.mode == MIR_OP_INT && static_cast<u64>(tag.u.i) == MIR_USE_CODE_MARKER));
        if (!recipe) return;
        recipe_seen r{id, offset, {}};
        for (size_t n = 2; n < insn->nops; ++n) r.where.push_back(insn->ops[n]);
        s->recipes.push_back(std::move(r));
        return;
    }
    s->accesses.push_back({id, offset});
}
void on_fault_store(void *, size_t, size_t, MIR_insn_t) {}

// A site as the frontend planned it: its id (the marker), where it is, and the registers dirty there
// in the order the recipe names them.
struct planned_site {
    u16 instruction, segment;
    u32 dirty;
    std::vector<u32> order;
};
