// What compiled code calls in C it calls by Win64's convention on every system: arguments in rcx, rdx, r8 and r9 over 32 bytes of
// shadow space, and rsi, rdi and xmm6-15 kept, where it holds guest registers. On Windows that is each function's own; elsewhere it
// is entered through one compiled so (`Which`: one for each function, as two may be of a type).
template<int Which, typename R, typename... A> struct win64_entry {
#if defined(_WIN32)
    static const void *of(R (*f)(A...)) { return reinterpret_cast<const void *>(f); }
#else
    static inline std::atomic<R (*)(A...)> target{};
    [[gnu::ms_abi]] static R enter(A... a) { return target.load(std::memory_order_relaxed)(a...); }
    static const void *of(R (*f)(A...)) {
        target.store(f, std::memory_order_relaxed);
        return reinterpret_cast<const void *>(&enter);
    }
#endif
};
enum { IO_ACCESS, READ_TB, STORE_WAKE, HOST_CALL, HANDLER };
template<int Which, typename R, typename... A> const void *c_entry(R (*f)(A...)) { return win64_entry<Which, R, A...>::of(f); }
const void *io_access_entry(const layout &L) { return c_entry<IO_ACCESS>(reinterpret_cast<u32 (*)(core *, ci::run_state *, u64)>(L.io_access)); }
const void *read_tb_entry(const layout &L) { return c_entry<READ_TB>(reinterpret_cast<u64 (*)(core *)>(L.read_tb)); }

constexpr u8 WIN = R12, CPU = R13, RS = R14, AP = R15, BUD = RBX;
// Places by the core's own offsets: its register is past it (ci::CPU_BIAS).
constexpr mem at(u8 base, u32 disp = 0) { return place(base, base == CPU ? disp - static_cast<u32>(ci::CPU_BIAS) : disp); }
constexpr mem at(u8 base, u8 index, u8 scale, i32 disp) { return place(base, index, scale, base == CPU ? disp - ci::CPU_BIAS : disp); }
// Guest state in general registers, by the fault sites' keys.
constexpr u32 LR = site::KEY_LR, CTR = site::KEY_CTR, CA = site::KEY_CA, KEYS = site::KEYS;
// Guest state in vector registers: VRs 0-127, FPRs from here.
constexpr u32 FPR = 128, VKEYS = 160;
constexpr u32 FPCC = 8; // FPSCR[FPCC], beside the CR's eight fields
constexpr u32 COMPARE_SLOTS = 18, MXCSR_SLOT = 18, QUAD_SLOT = 20;
constexpr u32 VMX_MXCSR = 0x9fc0; // every exception masked, nearest, FTZ and DAZ
constexpr u64 REV32_LO = 0x0405060700010203ull, REV32_HI = 0x0c0d0e0f08090a0bull;
constexpr u64 ABOVE_4GB = 1ull << 32;

inline u32 f_rd(u32 op) { return (op >> 21) & 31; }
inline u32 f_ra(u32 op) { return (op >> 16) & 31; }
inline u32 f_rb(u32 op) { return (op >> 11) & 31; }
inline i64 f_simm(u32 op) { return static_cast<i16>(op & 0xffff); }
inline u64 mask64(u32 mb, u32 me) {
    const u64 from_mb = ~0ull >> mb, to_me = ~0ull << (63 - me);
    return mb <= me ? (from_mb & to_me) : (from_mb | to_me);
}
inline u64 bit(u32 k) { return 1ull << k; }

// A compare's operand: a guest register's current value, a constant, or a word of run_state::spill.
struct ref {
    enum kind_t : u8 { KEY, CONST, SLOT } kind{CONST};
    u8 n{};
    u64 v{};
    bool operator==(const ref &) const = default;
};
// A CR field: in memory; a byte known (SO, from XER, apart); or a compare of integers or of doubles not yet made a byte.
struct field {
    enum kind_t : u8 { MEM, VAL, CMP, FCMP } kind{MEM};
    u8 val{};
    bool sign{}, word{};
    ref a{}, b{};
    bool operator==(const field &) const = default;
};

struct state {
    u8 host[KEYS], key_of[16];
    u64 dirty{}, known{}, upper_zero{}; // by key: memory stale, the value a constant, its upper word zero
    u64 value[KEYS]{};
    field cr[9]{};
    u8 vhost[VKEYS], vkey_of[16];
    u64 vdirty[3]{};
    bool vmx_mode{}, mxcsr_saved{};
    // Calls the trace has followed and not yet come back from (the oldest first): noted for the returns only where it leaves.
    struct call { u64 ea; u32 physical; } calls[4]{};
    u8 calls_n{};
    state() {
        std::memset(host, NOREG, sizeof host), std::memset(key_of, NOREG, sizeof key_of);
        std::memset(vhost, NOREG, sizeof vhost), std::memset(vkey_of, NOREG, sizeof vkey_of);
    }
    bool vis_dirty(u32 k) const { return vdirty[k / 64] >> (k % 64) & 1; }
    void vset_dirty(u32 k, bool on) {
        if (on) vdirty[k / 64] |= bit(k % 64);
        else vdirty[k / 64] &= ~bit(k % 64);
    }
};

// The ways out taken (tier::count_exit).
struct exit_counts {
    enum kind_t : u32 { START, AHEAD, BEHIND, NEAR, FAR, DYNAMIC, NOTED, ENTRIES, KINDS };
    struct one { u64 trace{}, target{}, taken{}; u32 kind{}; u64 before{}; }; // (before: the window's start)
    std::deque<one> all;
    std::mutex lock;
    ~exit_counts() { tell("in all"); }
    // (The counts go on being taken meanwhile: a report.)
    void tell(const char *when) const {
        if (all.empty()) return;
        static constexpr const char *names[KINDS] = {"back to the trace's start", "ahead in the trace itself", "behind in it", "another block of its page",
                                                     "another page", "through a register (returns, calls)", "of them returns by a note", "entries"};
        u64 by[KINDS]{}, sum = 0;
        for (const one &e : all) by[e.kind] += e.taken - e.before, sum += e.kind != ENTRIES && e.kind != NOTED ? e.taken - e.before : 0;
        std::fprintf(stderr, "[ppc-x64 exits] %s: %llu taken of %zu;", when, static_cast<unsigned long long>(sum), all.size());
        for (u32 k = 0; k < KINDS; ++k)
            std::fprintf(stderr, " %s %llu (%.1f%%);", names[k], static_cast<unsigned long long>(by[k]), sum ? 100.0 * static_cast<double>(by[k]) / static_cast<double>(sum) : 0.0);
        std::fprintf(stderr, "\n");
        std::vector<const one *> v;
        for (const one &e : all)
            if (e.taken != e.before && e.kind != ENTRIES) v.push_back(&e);
        std::sort(v.begin(), v.end(), [](const one *x, const one *y) { return x->taken - x->before > y->taken - y->before; });
        for (size_t i = 0; i < v.size() && i < 60; ++i)
            std::fprintf(stderr, "[ppc-x64 exits]   %08llx -> %08llx %s: %llu\n", static_cast<unsigned long long>(v[i]->trace), static_cast<unsigned long long>(v[i]->target),
                         names[v[i]->kind], static_cast<unsigned long long>(v[i]->taken - v[i]->before));
    }
};
exit_counts g_exits;
bool exit_census() {
    static const bool on = test_env("XBOX360_JIT_X64_EXITS") != nullptr;
    return on;
}
u64 *exits_taken(u64 trace, u64 target, u32 kind) {
    const std::lock_guard held(g_exits.lock);
    g_exits.all.push_back({trace, target, 0, kind});
    return &g_exits.all.back().taken;
}
