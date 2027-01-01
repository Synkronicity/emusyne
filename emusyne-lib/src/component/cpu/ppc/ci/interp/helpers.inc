inline u64 &gpr(core *cpu, u32 r) { return cpu->regs.gpr[r]; }
inline u64 sext32(u64 v) { return static_cast<u64>(static_cast<i64>(static_cast<i32>(v))); }
inline u64 zext32(u64 v) { return v & 0xffffffffull; }
inline u32 so(const core *cpu) { return cpu->regs.xer >> 31; }
// A compare's LT, GT and EQ, without a branch.
inline u32 compare(i64 a, i64 b) {
    return (static_cast<u32>(a < b) << 3) | (static_cast<u32>(a > b) << 2) | (static_cast<u32>(a == b) << 1);
}
inline u32 compare_u(u64 a, u64 b) {
    return (static_cast<u32>(a < b) << 3) | (static_cast<u32>(a > b) << 2) | (static_cast<u32>(a == b) << 1);
}
inline void set_crf(core *cpu, u32 field, u32 v) { cpu->regs.crf[field] = static_cast<u8>(v); }
// Rc=1: CR0 from the result in the mode's width.
template<bool SF> inline void record(core *cpu, u64 r) {
    const i64 v = SF ? static_cast<i64>(r) : static_cast<i64>(static_cast<i32>(r));
    set_crf(cpu, 0, compare(v, 0) | so(cpu));
}
inline void set_ca(core *cpu, u64 ca) { cpu->regs.xer = (cpu->regs.xer & ~XER_CA) | (static_cast<u32>(ca) << 29); }
inline u64 rotl32(u64 x, u32 n) {
    const u64 low = zext32(x);
    return std::rotl(low | (low << 32), static_cast<int>(n & 31));
}
