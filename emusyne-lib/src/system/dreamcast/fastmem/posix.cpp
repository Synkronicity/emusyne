#include "dc_fastmem.h"
#include "x86_rmw_fault.h"

#if (defined(__aarch64__) || (defined(__x86_64__) && defined(__linux__))) && (defined(__APPLE__) || defined(__linux__))
#define DC_FASTMEM_AVAILABLE 1
#include "component/cpu/sh4/sh4.h"
#include <sys/mman.h>
#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <cstdio>
#include <cstring>
#include <algorithm>
#include <cstdlib>
#include <unordered_map>
#include <vector>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#include <sys/syscall.h>
#endif
#ifndef MAP_ANONYMOUS
#define MAP_ANONYMOUS MAP_ANON
#endif

namespace dc_fastmem {

static constexpr u64 FASTMEM_SIZE = EL1_FASTMEM_SIZE;
static constexpr u64 RAM_SIZE = EL1_RAM_SIZE;
static constexpr auto &RAM_MIRRORS = EL1_RAM_MIRRORS;
static constexpr auto &REGION_BASES = EL1_REGION_BASES;

static u8 *g_base = nullptr;
static SH4::core *g_core = nullptr;
static void *g_el1_window = nullptr;
static void *g_el1_mapper_opaque = nullptr;
static el1_map_fn g_el1_mapper = nullptr;
static struct sigaction g_old_segv{}, g_old_bus{};

void set_el1_window(void *base) { g_el1_window = base; }
void set_el1_mapper(void *opaque, el1_map_fn fn) { g_el1_mapper_opaque = opaque; g_el1_mapper = fn; }
bool el1_active() { return g_el1_window != nullptr; }
void *el1_ram_base() { return g_core ? static_cast<void *>(g_core->ram_base) : nullptr; }

#if defined(__aarch64__)
#if defined(__APPLE__)
static inline u64 get_reg(ucontext_t *uc, u32 n) {
    auto &s = uc->uc_mcontext->__ss;
    if (n <= 28) return s.__x[n];
    if (n == 29) return s.__fp;
    if (n == 30) return s.__lr;
    return 0; // 31 = xzr
}

static inline void set_reg(ucontext_t *uc, u32 n, u64 v) {
    auto &s = uc->uc_mcontext->__ss;
    if (n <= 28) s.__x[n] = v; else if (n == 29) s.__fp = v; else if (n == 30) s.__lr = v;
}

static inline u64 get_pc(ucontext_t *uc) { return uc->uc_mcontext->__ss.__pc; }
static inline void set_pc(ucontext_t *uc, u64 v) { uc->uc_mcontext->__ss.__pc = v; }
// A scalar FP/SIMD load: the register's other bits clear.
static inline bool get_vreg(ucontext_t *uc, u32 n, u64 &v) { v = static_cast<u64>(uc->uc_mcontext->__ns.__v[n]); return true; }
static inline bool set_vreg(ucontext_t *uc, u32 n, u64 v) { uc->uc_mcontext->__ns.__v[n] = v; return true; }
// A data abort's ESR: WnR (bit 6) tells a write from a read.
static inline bool fault_is_write(ucontext_t *uc) { return (uc->uc_mcontext->__es.__esr >> 6) & 1; }
#else
static inline u64 get_reg(ucontext_t *uc, u32 n) { return n < 31 ? uc->uc_mcontext.regs[n] : 0; }
static inline void set_reg(ucontext_t *uc, u32 n, u64 v) { if (n < 31) uc->uc_mcontext.regs[n] = v; }
static inline u64 get_pc(ucontext_t *uc) { return uc->uc_mcontext.pc; }
static inline void set_pc(ucontext_t *uc, u64 v) { uc->uc_mcontext.pc = v; }
// The FP/SIMD bank lives in a variable record of __reserved here.
static inline bool get_vreg(ucontext_t *, u32, u64 &) { return false; }
static inline bool set_vreg(ucontext_t *, u32, u64) { return false; }
static inline bool fault_is_write(ucontext_t *) { return false; } // the ESR is in __reserved too
#endif
// LDR/STR with an unsigned 12-bit offset: bits 29:24 = 111001, 111101 for FP/SIMD; a register
// offset: 111000 / 111100 with bit 21 set, bits 11:10 = 10.
enum a64_load_kind : u8 { a64_zero = 0, a64_sign64 = 1, a64_sign32 = 2, a64_fp = 3 };
static bool decode_access(ucontext_t *uc, bool &is_write, u8 &sz, u64 &sval, u32 &ilen, u32 &lreg, u8 &lkind) {
    const u32 insn = *reinterpret_cast<u32 *>(get_pc(uc));
    const u32 fam = (insn >> 24) & 0x3F;
    if ((fam & ~0x05u) != 0x38) return false;
    if (!(fam & 1)) { // not the 12-bit form
        const u32 mode = (insn >> 10) & 3, reg_form = (insn >> 21) & 1;
        if (!(reg_form ? mode == 2 : mode == 0)) return false;
    }
    const bool fp = (fam & 0x04) != 0;
    const u32 size = insn >> 30, opc = (insn >> 22) & 3;
    u8 kind = a64_zero;
    if (fp) {
        u64 bank;
        if ((opc & 2) || !get_vreg(uc, 0, bank)) return false; // a Q register
        is_write = opc == 0; kind = a64_fp;
    } else {
        if (opc == 2 && size == 3) return false; // PRFM
        if (opc == 3 && size >= 2) return false; // unallocated
        is_write = opc == 0;
        kind = opc == 2 ? a64_sign64 : opc == 3 ? a64_sign32 : a64_zero;
    }
    sz = static_cast<u8>(1u << size);
    lreg = insn & 0x1F; lkind = static_cast<u8>(kind | (size << 4));
    if (is_write) {
        if (!fp) sval = get_reg(uc, lreg);
        else get_vreg(uc, lreg, sval);
        if (sz < 8) sval &= (1ull << (sz * 8)) - 1;
    }
    ilen = 4;
    return true;
}

// MOV.B/MOV.W are LDRSB/LDRSH, so a negative byte or word from a register reads negative.
static void complete_load(ucontext_t *uc, u32 lreg, u8 lkind, u64 val) {
    const u32 bits = 8u << ((lkind >> 4) & 3);
    const u64 sext = bits < 64 ? static_cast<u64>(static_cast<i64>(val << (64 - bits)) >> (64 - bits)) : val;
    switch (static_cast<a64_load_kind>(lkind & 3)) {
        case a64_zero: set_reg(uc, lreg, val); break;
        case a64_sign64: set_reg(uc, lreg, sext); break;
        case a64_sign32: set_reg(uc, lreg, static_cast<u32>(sext)); break;
        case a64_fp: set_vreg(uc, lreg, val); break;
    }
}

#elif defined(__x86_64__)
static inline u64 get_pc(ucontext_t *uc) { return static_cast<u64>(uc->uc_mcontext.gregs[REG_RIP]); }
static inline void set_pc(ucontext_t *uc, u64 v) { uc->uc_mcontext.gregs[REG_RIP] = static_cast<greg_t>(v); }
static const i32 GREG_MAP[16] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                                  REG_R8, REG_R9, REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};
static inline u64 get_reg(ucontext_t *uc, u32 n) { return static_cast<u64>(uc->uc_mcontext.gregs[GREG_MAP[n & 15]]); }
static inline void set_reg(ucontext_t *uc, u32 n, u64 v) { uc->uc_mcontext.gregs[GREG_MAP[n & 15]] = static_cast<greg_t>(v); }

static bool decode_access(ucontext_t *uc, bool &is_write, u8 &sz, u64 &sval, u32 &ilen, u32 &lreg, u8 &lkind) {
    const u8 *p0 = reinterpret_cast<const u8 *>(get_pc(uc)), *ip = p0;
    bool osz = false; u8 rex = 0;
    for (;;) {
        if (*ip == 0x66) { osz = true; ip++; continue; }
        if ((*ip & 0xF0) == 0x40) { rex = *ip; ip++; continue; }
        break;
    }
    u8 op = *ip++, op2 = 0; bool two = false;
    if (op == 0x0F) { two = true; op2 = *ip++; }
    const bool w = (rex & 8) != 0;
    lkind = 0;
    u8 g1 = 0;
    if (!two && op < 0x40 && (op & 7) < 4) {
        // ADD/OR/ADC/SBB/AND/SUB/XOR/CMP between r/m and a register: memory destination (00-01, 08-09, ...)
        // writes except CMP, register destination (02-03, ...) only reads
        sz = (op & 1) ? (w ? 8 : (osz ? 2 : 4)) : 1;
        is_write = !(op & 2) && (op >> 3) != 7;
        lkind = 100;
    } else if (!two) {
        switch (op) {
            case 0x8A: is_write = false; sz = 1; lkind = 2; break;
            case 0x8B: is_write = false; sz = w ? 8 : (osz ? 2 : 4); lkind = w ? 0 : (osz ? 3 : 1); break;
            case 0x88: is_write = true; sz = 1; break;
            case 0x89: is_write = true; sz = w ? 8 : (osz ? 2 : 4); break;
            case 0xC6: is_write = true; sz = 1; break;
            case 0xC7: is_write = true; sz = w ? 8 : (osz ? 2 : 4); break;
            case 0x80: g1 = 0x80; sz = 1; break; // grp1 r/m8, imm8
            case 0x81: g1 = 0x81; sz = w ? 8 : (osz ? 2 : 4); break; // grp1 r/m, imm16/32
            case 0x83: g1 = 0x83; sz = w ? 8 : (osz ? 2 : 4); break; // grp1 r/m, imm8 (sign-ext)
            case 0x84: is_write = false; sz = 1; lkind = 100; break; // test r/m8, r8   (flags only)
            case 0x85: is_write = false; sz = w ? 8 : (osz ? 2 : 4); lkind = 100; break; // test r/m, r
            case 0xF6: g1 = 0xF6; sz = 1; break; // grp3 r/m8  (/0,/1 test imm)
            case 0xF7: g1 = 0xF7; sz = w ? 8 : (osz ? 2 : 4); break; // grp3 r/m   (/0,/1 test imm)
            default: return false;
        }
    } else {
        switch (op2) {
            case 0xB6: is_write = false; sz = 1; lkind = 4; break; // movzx r, r/m8
            case 0xB7: is_write = false; sz = 2; lkind = 4; break; // movzx r, r/m16
            case 0xBE: is_write = false; sz = 1; lkind = w ? 6 : 5; break; // movsx r, r/m8
            case 0xBF: is_write = false; sz = 2; lkind = w ? 8 : 7; break; // movsx r, r/m16
            case 0xAF: is_write = false; sz = w ? 8 : (osz ? 2 : 4); lkind = 100; break; // imul r, r/m
            default: return false;
        }
    }
    u8 modrm = *ip++;
    const u8 mod = modrm >> 6, reg = (modrm >> 3) & 7, rm = modrm & 7;
    if (mod == 3) return false;
    if ((op == 0x8A || op == 0x88) && !rex && reg >= 4) return false;
    if (g1) {
        // modrm.reg is the sub-op. grp1: /7 CMP is read, /0../6 (ADD/OR/ADC/SBB/AND/SUB/XOR) are RMW.
        // grp3: /2 NOT and /3 NEG are RMW, /0../1 TEST and /4../7 MUL/DIV are reads.
        is_write = (g1 == 0xF6 || g1 == 0xF7) ? (reg == 2 || reg == 3) : (reg != 7);
        lkind = 100;
    }
    if (rm == 4) { u8 sib = *ip++; if (mod == 0 && (sib & 7) == 5) ip += 4; }
    else if (mod == 0 && rm == 5) ip += 4;
    if (mod == 1) ip += 1; else if (mod == 2) ip += 4;
    const u32 dreg = reg | ((rex & 4) ? 8u : 0u);
    if (op == 0xC6) { sval = *ip; ip += 1; }
    else if (op == 0xC7) { i32 imm; memcpy(&imm, ip, 4); ip += 4; sval = static_cast<u64>(static_cast<i64>(imm)); }
    else if (g1 == 0x80) ip += 1; // grp1 imm8
    else if (g1 == 0x81) ip += (osz ? 2 : 4); // grp1 imm16/32
    else if (g1 == 0x83) ip += 1; // grp1 imm8 (sign-ext)
    else if ((g1 == 0xF6) && (reg == 0 || reg == 1)) ip += 1; // grp3 test imm8
    else if ((g1 == 0xF7) && (reg == 0 || reg == 1)) ip += (osz ? 2 : 4); // grp3 test imm16/32
    else if (is_write && !g1) { u64 v = get_reg(uc, dreg);
                           sval = sz == 1 ? (v & 0xFF) : sz == 2 ? (v & 0xFFFF) : sz == 4                         ? (v & 0xFFFF'FFFFull) : v; }
    lreg = dreg;
    ilen = static_cast<u32>(ip - p0);
    return true;
}

static void complete_load(ucontext_t *uc, u32 lreg, u8 lkind, u64 val) {
    switch (lkind) {
        case 1: set_reg(uc, lreg, val & 0xFFFF'FFFFull); break;
        case 2: set_reg(uc, lreg, (get_reg(uc, lreg) & ~0xFFull) | (val & 0xFF)); break;
        case 3: set_reg(uc, lreg, (get_reg(uc, lreg) & ~0xFFFFull) | (val & 0xFFFF)); break;
        case 5: set_reg(uc, lreg, static_cast<u32>(static_cast<i32>(static_cast<i8>(val)))); break; // movsx8 -> r32 (zero-ext to 64)
        case 6: set_reg(uc, lreg, static_cast<u64>(static_cast<i64>(static_cast<i8>(val)))); break; // movsx8 -> r64
        case 7: set_reg(uc, lreg, static_cast<u32>(static_cast<i32>(static_cast<i16>(val)))); break; // movsx16 -> r32
        case 8: set_reg(uc, lreg, static_cast<u64>(static_cast<i64>(static_cast<i16>(val)))); break; // movsx16 -> r64
        default: set_reg(uc, lreg, val); break;
    }
}
#endif

static constexpr u64 g_winsz = 0x1'0000'0000ull;
static constexpr i32 MMU_ASID_SLOTS = 16;
static constexpr u64 ram_shm_size() { return RAM_SIZE; }
static u8 *g_pool = nullptr;
static u8 *g_ram_shm = nullptr;
static u8 *g_cur_win = nullptr;

static bool g_el1_mmu = false;
static void *g_el1_mmu_opaque = nullptr;
static el1_mmu_asid_fn g_el1_asid = nullptr;
static el1_mmu_map_fn g_el1_map = nullptr;
static el1_mmu_unmap_fn g_el1_unmap = nullptr;
static el1_mmu_flush_fn g_el1_flush = nullptr;
void set_el1_mmu_backend(void *opaque, el1_mmu_asid_fn asid, el1_mmu_map_fn map,
                         el1_mmu_unmap_fn unmap, el1_mmu_flush_fn flush) {
    g_el1_mmu_opaque = opaque; g_el1_asid = asid; g_el1_map = map;
    g_el1_unmap = unmap; g_el1_flush = flush;
}

static i32 g_slot_asid[MMU_ASID_SLOTS];
static constexpr u32 MAPTRK_CAP = 1u << 16;
static u8 *g_maptrk_dst[MAPTRK_CAP]; static size_t g_maptrk_len[MAPTRK_CAP]; static u32 g_maptrk_n = 0;
static bool g_maptrk_ovf = false;
static u32 g_slot_rr = 0;
static i32 g_ramfd = -1;
static inline u8 *win_of_slot(i32 s) { return g_pool + static_cast<u64>(s) * g_winsz; }
static hm_stats g_hm{};
void hostmmu_stats(hm_stats &out) { out = g_hm; }

#if defined(__linux__) && defined(__x86_64__)
#define DC_CODEPROT_POSIX 1
static constexpr u32 CP_NP = static_cast<u32>(RAM_SIZE >> 12);
static u8 *g_cp_state = nullptr;
static u8 *g_cp_writes = nullptr;
static std::vector<u32> *g_cp_alias = nullptr;
static std::unordered_map<u32, u32> *g_cp_live = nullptr;
static volatile bool g_cp_flush = false;
static bool g_codeprot_en = false;
static u64 g_cp_protects = 0, g_cp_write_events = 0, g_cp_refused = 0;
static bool cp_alias_live(i32 slot, u32 idx, u32 page) {
    if (g_slot_asid[slot] < 0) return false;
    const auto it = g_cp_live[slot].find(idx);
    return it != g_cp_live[slot].end() && it->second == page;
}

static void cp_compact(u32 page) {
    auto &al = g_cp_alias[page];
    std::sort(al.begin(), al.end());
    al.erase(std::unique(al.begin(), al.end()), al.end());
    size_t w = 0;
    for (u32 a : al) if (cp_alias_live(static_cast<i32>(a >> 20), a & 0xF'FFFFu, page)) al[w++] = a;
    al.resize(w);
}

static void cp_note_map(i32 slot, u32 idx0, u32 page0, u32 n, u8 *dst) {
    auto &live = g_cp_live[slot];
    for (u32 g = 0; g < n && page0 + g < CP_NP; g++) {
        const u32 p = page0 + g;
        live[idx0 + g] = p;
        auto &al = g_cp_alias[p];
        al.push_back((static_cast<u32>(slot) << 20) | (idx0 + g));
        if (al.size() >= 32 && (al.size() & 31) == 0) cp_compact(p);
        if (g_cp_state[p] == 1) mprotect(dst + (static_cast<u64>(g) << 12), 4096, PROT_READ);
    }
}

static void cp_forget(i32 slot, u64 begin, u64 end) {
    if (!g_codeprot_en) return;
    auto &live = g_cp_live[slot];
    if (live.empty()) return;
    if (end - begin >= (static_cast<u64>(live.size()) << 12)) {
        for (auto it = live.begin(); it != live.end();) {
            const u64 at = static_cast<u64>(it->first) << 12;
            if (at >= begin && at < end) it = live.erase(it); else ++it;
        }
        return;
    }
    for (u64 at = begin; at < end; at += 4096) live.erase(static_cast<u32>(at >> 12));
}

static void cp_forget_all() {
    if (!g_codeprot_en) return;
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) g_cp_live[s].clear();
}
#else
#define DC_CODEPROT_POSIX 0
#endif
static u32 g_hpsz = 0, g_bake_np = 0;
static u8 *g_bake_state = nullptr;
static volatile bool g_bake_flush = false;
static bool g_bake_enabled = true;
static void bake_mprotect_page(u32 hp, i32 prot) {
    u32 base = hp * g_hpsz;
    for (u32 r : REGION_BASES) for (u32 m : RAM_MIRRORS) mprotect(g_base + r + m + base, g_hpsz, prot);
}

u8 bake_page_state(u32 off) { return (g_base && g_bake_state && g_bake_enabled) ? g_bake_state[(off & 0x00FF'FFFF) / g_hpsz] : 2; }
void bake_set_enabled(bool e) { if (e == g_bake_enabled) return; g_bake_enabled = e; if (!e) bake_reset(); }

void bake_protect(u32 off) {
    if (!g_base || !g_bake_state) return;
    u32 hp = (off & 0x00FF'FFFF) / g_hpsz;
    if (g_bake_state[hp] != 0) return;
    g_bake_state[hp] = 1;
    bake_mprotect_page(hp, PROT_READ);
}

bool bake_take_flush() { if (!g_bake_flush) return false; g_bake_flush = false; return true; }

void bake_reset() {
    if (!g_bake_state) return;
    for (u32 hp = 0; hp < g_bake_np; hp++) if (g_bake_state[hp] == 1) bake_mprotect_page(hp, PROT_READ | PROT_WRITE);
    memset(g_bake_state, 0, g_bake_np);
    g_bake_flush = false;
}


static bool handle_mmu(siginfo_t *si, void *ctx);
static bool handle(i32 sig, siginfo_t *si, void *ctx) {
    u8 *addr = static_cast<u8 *>(si->si_addr);
    if (g_pool && addr >= g_pool && addr < g_pool + static_cast<u64>(MMU_ASID_SLOTS) * g_winsz) return handle_mmu(si, ctx);
#if DC_CODEPROT_POSIX
    if (g_cp_state && g_ram_shm && addr >= g_ram_shm && addr < g_ram_shm + ram_shm_size() &&
        (static_cast<ucontext_t *>(ctx)->uc_mcontext.gregs[REG_ERR] & 2) &&
        codeprot_write(static_cast<u32>(addr - g_ram_shm)))
        return true;
#endif
    if (!g_base || addr < g_base || addr >= g_base + FASTMEM_SIZE) return false;
    if (g_bake_state) {
        u32 ro = static_cast<u32>(addr - g_base) & 0x1FFF'FFFF;
        if (ro - 0x0C00'0000u < 0x0400'0000u) {
            u32 hp = (ro & 0x00FF'FFFF) / g_hpsz;
            if (g_bake_state[hp] == 1) { bake_mprotect_page(hp, PROT_READ | PROT_WRITE); g_bake_state[hp] = 2; g_bake_flush = true; return true; }
        }
    }
    ucontext_t *uc = static_cast<ucontext_t *>(ctx);
    bool is_write; u8 sz; u64 sval = 0; u32 ilen, lreg; u8 lkind;
    if (!decode_access(uc, is_write, sz, sval, ilen, lreg, lkind)) return false;
    u32 va = static_cast<u32>(addr - g_base);
#ifdef DC_FASTMEM_DIAG
    { static u64 hist[64]{}, tot = 0; hist[(va >> 26) & 63]++; if ((++tot & 0xFFFFF) == 0) { fprintf(stderr, "[fastmem-flt] %lluM by 64M bucket:", (unsigned long long)(tot / 1000000)); for (i32 i = 0; i < 64; i++) if (hist[i] > tot / 100) fprintf(stderr, " %08llx=%lluK", (unsigned long long)i << 26, (unsigned long long)(hist[i] / 1000)); fprintf(stderr, "\n"); } }
#endif
    g_core->note_fastmem_fault();
#if defined(__x86_64__)
    if (lkind == 100) {
        fused_access f;
        if (!decode_fused(reinterpret_cast<const u8 *>(get_pc(uc)), f) || f.sz == 8) return false;
        u64 result = 0, flags = 0; bool writes = false;
        run_fused(f, g_core->jit_bus_read(va, f.sz), get_reg(uc, f.src),
                  static_cast<u64>(uc->uc_mcontext.gregs[REG_EFL]), result, writes, flags);
        if (writes && f.to_reg) set_reg(uc, f.src, fused_reg_result(f, get_reg(uc, f.src), result));
        else if (writes) g_core->jit_bus_write(va, f.sz, result);
        uc->uc_mcontext.gregs[REG_EFL] = static_cast<greg_t>(flags);
        set_pc(uc, get_pc(uc) + f.len);
        return true;
    }
#endif
    if (is_write) g_core->jit_bus_write(va, sz, sval);
    else complete_load(uc, lreg, lkind, g_core->jit_bus_read(va, sz));
    set_pc(uc, get_pc(uc) + ilen);
    return true;
}

static void chain(struct sigaction *old, i32 sig, siginfo_t *si, void *ctx) {
    if (old->sa_flags & SA_SIGINFO) { if (old->sa_sigaction) { old->sa_sigaction(sig, si, ctx); return; } }
    else if (old->sa_handler == SIG_IGN) return;
    else if (old->sa_handler && old->sa_handler != SIG_DFL) { old->sa_handler(sig); return; }
    signal(sig, SIG_DFL); raise(sig);
}

static void on_signal(i32 sig, siginfo_t *si, void *ctx) {
    if (handle(sig, si, ctx)) return;
    chain(sig == SIGBUS ? &g_old_bus : &g_old_segv, sig, si, ctx);
}

bool handle_el1_fault(u64 address, u64 *gprs, u64 *pc, u64 *simd_low, u64 *simd_high) {
#if defined(__aarch64__) && defined(__APPLE__)
    const auto load = [&](__darwin_mcontext64 &m) {
        for (u32 i = 0; i <= 28; i++) m.__ss.__x[i] = gprs[i];
        m.__ss.__fp = gprs[29]; m.__ss.__lr = gprs[30]; m.__ss.__pc = *pc;
        for (u32 i = 0; i < 32; i++) m.__ns.__v[i] = (static_cast<__uint128_t>(simd_high[i]) << 64) | simd_low[i];
    };
    const auto store = [&](const __darwin_mcontext64 &m) {
        for (u32 i = 0; i <= 28; i++) gprs[i] = m.__ss.__x[i];
        gprs[29] = m.__ss.__fp; gprs[30] = m.__ss.__lr; *pc = m.__ss.__pc;
        for (u32 i = 0; i < 32; i++) { simd_low[i] = static_cast<u64>(m.__ns.__v[i]); simd_high[i] = static_cast<u64>(m.__ns.__v[i] >> 64); }
    };
    const bool in_fastmem = g_base && address >= reinterpret_cast<u64>(g_base) &&
                            address < reinterpret_cast<u64>(g_base) + FASTMEM_SIZE;
    const bool in_pool = g_el1_mmu && g_pool && address >= reinterpret_cast<u64>(g_pool) &&
                         address < reinterpret_cast<u64>(g_pool) +
                                      static_cast<u64>(MMU_ASID_SLOTS) * g_winsz;
    if (!in_fastmem && !in_pool) return false;
    if (g_el1_mmu && g_pool && address >= reinterpret_cast<u64>(g_pool) &&
        address < reinterpret_cast<u64>(g_pool) + static_cast<u64>(MMU_ASID_SLOTS) * g_winsz) {
        ucontext_t muc{};
        __darwin_mcontext64 mmc{};
        muc.uc_mcontext = &mmc;
        load(mmc);
        bool is_write = false; u8 sz = 4; u64 val = 0; u32 ilen = 0, lreg = 0; u8 lkind = 100;
        const bool decoded = decode_access(&muc, is_write, sz, val, ilen, lreg, lkind);
        if (!decoded) return false;
        const u64 eoff = (address - reinterpret_cast<u64>(g_pool)) % g_winsz;
        const u32 va = static_cast<u32>(eoff);
        const i32 r = g_core->jit_mmu_fault(va, sz, is_write, val);
        if (r == 3) return false;
        if (r == 0) return true;
        if (r == 1 && decoded && lkind != 100) {
            g_core->note_fastmem_fault();
            if (!is_write) complete_load(&muc, lreg, lkind, val);
            set_pc(&muc, get_pc(&muc) + ilen);
        } else {
#if SH4_CI_WIN_OK
            if (g_core->ci_win && !g_core->in_native) siglongjmp(g_core->ci_jmp, 1);
#endif
            if (!g_core->in_native || !g_core->mmu_bail_target) return false;
            set_pc(&muc, reinterpret_cast<u64>(g_core->mmu_bail_target));
        }
        store(mmc);
        return true;
    }
    const u64 full = address - reinterpret_cast<u64>(g_base);
    const u32 m = static_cast<u32>(full & 0x1F00'0000ull);
    if (m >= 0x0C00'0000u && m <= 0x0F00'0000u) { // RAM alias: 0x0C..0x0F
        if (!g_el1_mapper) return false;
        return g_el1_mapper(g_el1_mapper_opaque, full & ~0x00FF'FFFFull, 0, RAM_SIZE, true);
    }
    ucontext_t uc{};
    __darwin_mcontext64 mc{};
    uc.uc_mcontext = &mc;
    load(mc);
    siginfo_t si{}; si.si_addr = reinterpret_cast<void *>(address);
    if (!handle(0, &si, &uc)) return false;
    store(mc);
    return true;
#else
    return false;
#endif
}

u8 *setup(SH4::core *sh4, void *cur_ram, u8 **ram_out) {
    if (g_base) {
        if (g_core && g_core != sh4) {
            fprintf(stderr, "[fastmem] refused: another SH4 core owns the fastmem region (one per process); this core runs without fastmem\n");
            return nullptr;
        }
        *ram_out = g_el1_window ? g_core->ram_base : g_base + 0x0C00'0000; return g_base;
    }
    if (g_el1_window) {
        u8 *ram = static_cast<u8 *>(mmap(nullptr, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0));
        if (ram == MAP_FAILED) { perror("[fastmem] EL1 RAM backing"); return nullptr; }
        memcpy(ram, cur_ram, RAM_SIZE);
        g_base = static_cast<u8 *>(g_el1_window);
        g_core = sh4;
        g_hpsz = static_cast<u32>(sysconf(_SC_PAGESIZE));
        g_bake_np = 0; g_bake_state = nullptr;
        fprintf(stderr, "[fastmem] EL1 resident window %p; RAM backing %p (linear, stage-1 aliases)\n",
                static_cast<void *>(g_base), static_cast<void *>(ram));
        *ram_out = ram;
        return g_base;
    }
#if defined(__APPLE__)
    char name[64]; snprintf(name, sizeof name, "/jcdcram.%d", static_cast<i32>(getpid()));
    i32 fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd >= 0) shm_unlink(name);
#else
    i32 fd = (i32)syscall(SYS_memfd_create, "jcdcram", 0u);
#endif
    if (fd < 0) { perror("[fastmem] shm"); return nullptr; }
    if (ftruncate(fd, RAM_SIZE) != 0) { perror("[fastmem] ftruncate"); close(fd); return nullptr; }
    void *base = mmap(nullptr, FASTMEM_SIZE, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (base == MAP_FAILED) { perror("[fastmem] reserve"); close(fd); return nullptr; }
    for (u32 rb : REGION_BASES) for (u32 m : RAM_MIRRORS) {
        void *p = mmap(static_cast<u8 *>(base) + rb + m, RAM_SIZE, PROT_READ | PROT_WRITE, MAP_FIXED | MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) { perror("[fastmem] map RAM mirror"); munmap(base, FASTMEM_SIZE); close(fd); return nullptr; }
    }
    close(fd);
    u8 *ram = static_cast<u8 *>(base) + 0x0C00'0000;
    memcpy(ram, cur_ram, RAM_SIZE);

    g_base = static_cast<u8 *>(base);
    g_core = sh4;
    g_hpsz = static_cast<u32>(sysconf(_SC_PAGESIZE));
    g_bake_np = static_cast<u32>(RAM_SIZE) / g_hpsz;
    g_bake_state = static_cast<u8 *>(calloc(g_bake_np, 1));
    struct sigaction sa{}; sa.sa_sigaction = on_signal; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_old_segv);
    sigaction(SIGBUS, &sa, &g_old_bus);
    fprintf(stderr, "[fastmem] hardware fastmem up: region %p (4GB full-VA, linear), RAM mapped at 28 aliases\n", base);
    *ram_out = ram;
    return g_base;
}

void teardown(u8 *base) {
    if (!base) return;
    if (g_el1_window) {
        g_base = nullptr; g_pool = nullptr; g_cur_win = nullptr;
        g_core = nullptr; g_el1_mmu = false;
        return;
    }
    bake_reset();
    if (g_bake_state) { free(g_bake_state); g_bake_state = nullptr; }
    if (!g_pool) {
        sigaction(SIGSEGV, &g_old_segv, nullptr);
        sigaction(SIGBUS, &g_old_bus, nullptr);
        g_core = nullptr;
    }
    munmap(base, FASTMEM_SIZE);
    g_base = nullptr;
}


static bool handle_mmu(siginfo_t *si, void *ctx) {
    ucontext_t *uc = static_cast<ucontext_t *>(ctx);
    u64 eoff = static_cast<u64>(static_cast<u8 *>(si->si_addr) - g_pool) % g_winsz;
    u32 va = static_cast<u32>(eoff);
    bool is_write; u8 sz; u64 val = 0; u32 ilen = 0, lreg = 0; u8 lkind;
    // The page-fault error code gives read-vs-write.
    bool decoded = decode_access(uc, is_write, sz, val, ilen, lreg, lkind);
    if (!decoded) {
#if defined(__x86_64__)
        is_write = (uc->uc_mcontext.gregs[REG_ERR] & 2) != 0;
#else
        is_write = fault_is_write(uc);
#endif
        sz = 4; lkind = 100; g_hm.decode_fallbacks++;
    }
    i32 r = g_core->jit_mmu_fault(va, sz, is_write, val);
    switch (r & 3) { case 0: g_hm.map_faults++; break; case 1: g_hm.mmio_faults++; break;
                     case 2: g_hm.true_bails++; break; default: g_hm.chain_faults++; break; }
    if (r == 3) return false;
    if (r == 0) return true;
    if (r == 1 && lkind != 100) {
        g_core->note_fastmem_fault();
        if (!is_write) complete_load(uc, lreg, lkind, val);
        set_pc(uc, get_pc(uc) + ilen); return true;
    }
#if SH4_CI_WIN_OK
    if (!g_core->in_native)
        siglongjmp(g_core->ci_jmp, 1);
#endif
    set_pc(uc, reinterpret_cast<u64>(g_core->mmu_bail_target));
    return true;
}

u8 *setup_mmu(SH4::core *sh4, void *cur_ram, u8 **ram_out, u8 **win_out) {
    if (g_pool) { *ram_out = g_ram_shm; *win_out = g_cur_win; return g_cur_win; }
    if (sysconf(_SC_PAGESIZE) != 4096) {
        fprintf(stderr, "[hostmmu] flat windows require 4KB host pages or EL1; using software MMU\n");
        return nullptr;
    }
#if defined(__APPLE__)
    char name[64]; snprintf(name, sizeof name, "/jcdcmmu.%d", static_cast<i32>(getpid()));
    i32 fd = shm_open(name, O_CREAT | O_RDWR | O_EXCL, 0600);
    if (fd >= 0) shm_unlink(name);
#else
    i32 fd = (i32)syscall(SYS_memfd_create, "jcdcmmu", 0u);
#endif
    if (fd < 0) { perror("[hostmmu] shm"); return nullptr; }
    if (ftruncate(fd, ram_shm_size()) != 0) { perror("[hostmmu] ftruncate"); close(fd); return nullptr; }
    void *ram = mmap(nullptr, ram_shm_size(), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (ram == MAP_FAILED) { perror("[hostmmu] map RAM"); close(fd); return nullptr; }
    memcpy(ram, cur_ram, RAM_SIZE);
    void *pool = mmap(nullptr, static_cast<u64>(MMU_ASID_SLOTS) * g_winsz, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (pool == MAP_FAILED) { perror("[hostmmu] reserve window pool"); munmap(ram, ram_shm_size()); close(fd); return nullptr; }
    g_pool = static_cast<u8 *>(pool); g_ram_shm = static_cast<u8 *>(ram); g_ramfd = fd; g_core = sh4;
    g_maptrk_n = 0; g_maptrk_ovf = false;
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) g_slot_asid[s] = -1;
    g_slot_asid[0] = static_cast<i32>(sh4->regs.PTEH.asid); g_cur_win = win_of_slot(0);
#if DC_CODEPROT_POSIX
    g_cp_state = static_cast<u8 *>(calloc(CP_NP, 1));
    g_cp_writes = static_cast<u8 *>(calloc(CP_NP, 1));
    g_cp_alias = new std::vector<u32>[CP_NP];
    g_cp_live = new std::unordered_map<u32, u32>[MMU_ASID_SLOTS];
    g_cp_flush = false; g_codeprot_en = false;
#endif
    struct sigaction sa{}; sa.sa_sigaction = on_signal; sa.sa_flags = SA_SIGINFO | SA_RESTART; sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &g_old_segv);
    sigaction(SIGBUS, &sa, &g_old_bus);
    fprintf(stderr, "[hostmmu] host-MMU fastmem up: pool %p (%dx%lluGB per-ASID, flat 4KB), RAM shm %.0fMB\n", pool, MMU_ASID_SLOTS, static_cast<unsigned long long>(g_winsz >> 30), static_cast<f64>(ram_shm_size()) / 1048576.0);
    *ram_out = static_cast<u8 *>(ram); *win_out = g_cur_win;
    return g_cur_win;
}

u8 *relayout_el1(u8 **win_out, u8 **ram_out) {
    if (!g_el1_asid || !g_el1_map || !g_el1_unmap || !g_el1_flush || !g_core) return nullptr;
    if (!g_el1_mmu) g_pool = static_cast<u8 *>(g_el1_asid(g_el1_mmu_opaque, 0));
    g_el1_mmu = true;
    g_cur_win = static_cast<u8 *>(g_el1_asid(g_el1_mmu_opaque, g_core->regs.PTEH.asid));
    *win_out = g_cur_win;
    *ram_out = g_core->ram_base;
    fprintf(stderr, "[fastmem] EL1 stage-1 host-MMU window %p (linear RAM, flat 4KB leaves)\n",
            static_cast<void *>(g_cur_win));
    return g_cur_win;
}

static bool g_px_lazy = false;
static u32 g_px_gen = 0;
static u32 g_px_slot_gen[MMU_ASID_SLOTS];
static std::unordered_map<u32, u32> g_px_views[MMU_ASID_SLOTS];
static i32 px_cur_slot() { return static_cast<i32>((g_cur_win - g_pool) / g_winsz); }

static void px_forget(i32 slot, u64 begin, u64 end) {
    auto &vs = g_px_views[slot];
    if (vs.empty()) return;
    if (end - begin >= (static_cast<u64>(vs.size()) << 12)) {
        for (auto it = vs.begin(); it != vs.end();) {
            const u64 at = static_cast<u64>(it->first) << 12;
            if (at >= begin && at < end) it = vs.erase(it); else ++it;
        }
        return;
    }
    for (u64 at = begin; at < end; at += 4096) vs.erase(static_cast<u32>(at >> 12));
}

static void px_evict_slot(i32 slot) {
    if (!g_px_views[slot].empty())
        mmap(win_of_slot(slot), g_winsz, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
    g_px_views[slot].clear();
#if DC_CODEPROT_POSIX
    if (g_codeprot_en) g_cp_live[slot].clear();
#endif
}

void *mmu_set_asid(u32 asid) {
    if (g_el1_mmu) { g_cur_win = static_cast<u8 *>(g_el1_asid(g_el1_mmu_opaque, asid)); return g_cur_win; }
    if (!g_pool) return g_cur_win;
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) if (g_slot_asid[s] == static_cast<i32>(asid)) {
        if (g_px_slot_gen[s] != g_px_gen && s != px_cur_slot()) px_evict_slot(s);
        g_px_slot_gen[s] = g_px_gen;
        g_cur_win = win_of_slot(s); return g_cur_win;
    }
    g_hm.asid_switches++;
    i32 slot = -1;
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) if (g_slot_asid[s] < 0) { slot = s; break; }
    if (slot < 0) { slot = static_cast<i32>(g_slot_rr++ % MMU_ASID_SLOTS); g_hm.asid_evicts++;
                    mmap(win_of_slot(slot), g_winsz, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
#if DC_CODEPROT_POSIX
                    if (g_codeprot_en) g_cp_live[slot].clear();
#endif
    }
    g_px_views[slot].clear(); g_px_slot_gen[slot] = g_px_gen;
    g_slot_asid[slot] = static_cast<i32>(asid); g_cur_win = win_of_slot(slot);
    return g_cur_win;
}

void mmu_map_page(u32 va, u32 pa, u8 pr, u32 pgbytes) {
    if (g_el1_mmu) {
        if (!g_el1_map(g_el1_mmu_opaque, va, pa, pr, pgbytes)) {
            fprintf(stderr, "[el1-dc] cannot map va=%08x pa=%08x bytes=%x; refusing retry\n", va, pa, pgbytes);
            std::abort();
        }
        return;
    }
    if (!g_cur_win) return;
    if (!pgbytes || ((va | pa | pgbytes) & 0xFFFu) ||
        static_cast<u64>(va) + pgbytes > g_winsz) std::abort();
    i32 prot = PROT_READ | ((pr & 2) ? PROT_WRITE : 0);
    u8 *dst0 = g_cur_win + va;
    for (u32 off = 0; off < pgbytes;) {
        u32 p = (pa + off) & 0x00FF'FFFFu;
        u32 len = std::min(pgbytes - off, static_cast<u32>(RAM_SIZE) - p);
        if (mmap(dst0 + off, len, prot, MAP_FIXED | MAP_SHARED, g_ramfd, p) == MAP_FAILED) {
            perror("[hostmmu] map flat RAM"); std::abort();
        }
#if DC_CODEPROT_POSIX
        if (g_codeprot_en)
            cp_note_map(static_cast<i32>((g_cur_win - g_pool) / g_winsz), (va + off) >> 12, p >> 12, len >> 12, dst0 + off);
#endif
        {
            auto &vs = g_px_views[px_cur_slot()];
            for (u32 g = 0; g < (len >> 12); g++) vs[((va + off) >> 12) + g] = (p >> 12) + g;
        }
        g_hm.mmap_calls++; g_hm.mapped_granules += len >> 12;
        off += len;
    }
    size_t rlen = pgbytes;
    if (g_maptrk_n > 0 && g_maptrk_dst[g_maptrk_n - 1] + g_maptrk_len[g_maptrk_n - 1] == dst0) {
        g_maptrk_len[g_maptrk_n - 1] += rlen;
    } else if (g_maptrk_n > 0 && dst0 + rlen == g_maptrk_dst[g_maptrk_n - 1]) {
        g_maptrk_dst[g_maptrk_n - 1] = dst0; g_maptrk_len[g_maptrk_n - 1] += rlen;
    } else if (g_maptrk_n < MAPTRK_CAP) {
        g_maptrk_dst[g_maptrk_n] = dst0; g_maptrk_len[g_maptrk_n] = rlen; g_maptrk_n++;
    } else g_maptrk_ovf = true;
}

void mmu_unmap_page(u32 va, u32 pgbytes) {
    if (g_el1_mmu) { g_el1_unmap(g_el1_mmu_opaque, va, pgbytes); return; }
    if (!g_pool || !pgbytes) return;
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) {
        if (g_slot_asid[s] < 0) continue;
        u8 *win = win_of_slot(s);
        u64 begin = va & ~0xFFFu, end = (static_cast<u64>(va) + pgbytes + 0xFFFu) & ~0xFFFull;
        while (begin < end) {
            u64 len = std::min<u64>(end - begin, g_winsz - (begin & 0xFFFF'FFFFull));
            if (mmap(win + (begin & 0xFFFF'FFFFull), len, PROT_NONE,
                     MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED) std::abort();
#if DC_CODEPROT_POSIX
            cp_forget(s, begin & 0xFFFF'FFFFull, (begin & 0xFFFF'FFFFull) + len);
#endif
            px_forget(s, begin & 0xFFFF'FFFFull, (begin & 0xFFFF'FFFFull) + len);
            g_hm.unmap_calls++;
            begin += len;
        }
    }
}

void teardown_mmu() {
    if (!g_pool) return;
    if (g_el1_mmu) { teardown(g_base); return; }
#if DC_CODEPROT_POSIX
    if (g_codeprot_en) fprintf(stderr, "[codeprot] protected-pages=%llu write-events=%llu refused-blocks=%llu\n",
            (unsigned long long)g_cp_protects, (unsigned long long)g_cp_write_events, (unsigned long long)g_cp_refused);
    g_codeprot_en = false;
    free(g_cp_state); g_cp_state = nullptr; free(g_cp_writes); g_cp_writes = nullptr;
    delete[] g_cp_alias; g_cp_alias = nullptr;
    delete[] g_cp_live; g_cp_live = nullptr;
#endif
    sigaction(SIGSEGV, &g_old_segv, nullptr);
    sigaction(SIGBUS, &g_old_bus, nullptr);
    munmap(g_pool, static_cast<u64>(MMU_ASID_SLOTS) * g_winsz);
    if (g_ram_shm) munmap(g_ram_shm, ram_shm_size());
    if (g_ramfd >= 0) close(g_ramfd);
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) { g_px_views[s].clear(); g_px_slot_gen[s] = 0; }
    g_px_gen = 0;
    g_pool = nullptr; g_cur_win = nullptr; g_ram_shm = nullptr; g_ramfd = -1; g_core = nullptr;
}
#if defined(__linux__)
void set_ti_lazy(bool e) { g_px_lazy = e; }
#else
void set_ti_lazy(bool) {}
#endif
#if DC_CODEPROT_POSIX
void set_codeprot(bool e) {
    const bool on = e && g_cp_state && !g_el1_mmu;
    if (on && !g_codeprot_en) {
        const bool lazy = g_px_lazy;
        g_px_lazy = false; mmu_flush(); g_px_lazy = lazy;
    }
    g_codeprot_en = on;
}

u8 codeprot_protect(u32 off, u32 span) {
    if (!g_codeprot_en || !g_ram_shm) return 0;
    const u32 o = off & 0x00FF'FFFFu;
    const u32 p0 = o >> 12, p1 = (o + (span ? span - 1 : 0)) >> 12;
    if (p1 >= CP_NP) return 0;
    for (u32 p = p0; p <= p1; p++) if (g_cp_writes[p] >= 2) { g_cp_refused++; return 0; }
    for (u32 p = p0; p <= p1; p++) {
        if (g_cp_state[p] == 1) continue;
        g_cp_state[p] = 1; g_cp_protects++;
        mprotect(g_ram_shm + (static_cast<u64>(p) << 12), 4096, PROT_READ);
        cp_compact(p);
        for (u32 a : g_cp_alias[p])
            mprotect(win_of_slot(static_cast<i32>(a >> 20)) + (static_cast<u64>(a & 0xF'FFFFu) << 12), 4096, PROT_READ);
    }
    return 1;
}

bool codeprot_write(u32 off) {
    if (!g_cp_state) return false;
    const u32 p = (off & 0x00FF'FFFFu) >> 12;
    if (g_cp_state[p] != 1) return false;
    g_cp_state[p] = 2;
    if (g_cp_writes[p] < 255) g_cp_writes[p]++;
    g_cp_write_events++;
    mprotect(g_ram_shm + (static_cast<u64>(p) << 12), 4096, PROT_READ | PROT_WRITE);
    g_cp_flush = true;
    return true;
}

bool codeprot_take_flush() { if (!g_cp_flush) return false; g_cp_flush = false; return true; }
#else
void set_codeprot(bool) {}
u8 codeprot_protect(u32, u32) { return 0; }
bool codeprot_write(u32) { return false; }
bool codeprot_take_flush() { return false; }
#endif
void mmu_flush() {
    if (g_el1_mmu) { g_el1_flush(g_el1_mmu_opaque); return; }
    if (!g_pool) return;
    g_hm.flushes++;
    if (g_px_lazy && g_core) {
        // P1/P2 are identity.
        g_px_gen++;
        const i32 slot = px_cur_slot();
        auto &vs = g_px_views[slot];
        static std::vector<u32> stale;
        stale.clear();
        for (const auto &kv : vs) {
            const u32 va = kv.first << 12;
            if (va & 0x8000'0000u) continue;
            u32 pg = 0, ptel = 0;
            const bool ok = g_core->wince_walk_pa(va, pg, &ptel) && (ptel & ((1u << 7) | (1u << 4))) &&
                            !(pg & 3u) && ((((pg >> 2) ^ kv.second) & 0xFFFu) == 0);
            if (!ok) stale.push_back(kv.first);
        }
        std::sort(stale.begin(), stale.end());
        u8 *win = win_of_slot(slot);
        for (size_t i = 0; i < stale.size();) {
            size_t j = i + 1;
            while (j < stale.size() && stale[j] == stale[j - 1] + 1) j++;
            const u64 begin = static_cast<u64>(stale[i]) << 12, end = static_cast<u64>(stale[j - 1] + 1) << 12;
            mmap(win + begin, end - begin, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
#if DC_CODEPROT_POSIX
            cp_forget(slot, begin, end);
#endif
            g_hm.unmap_calls++;
            i = j;
        }
        for (u32 idx : stale) vs.erase(idx);
        g_px_slot_gen[slot] = g_px_gen;
        g_hm.flush_ranges++;
        return;
    }
#if DC_CODEPROT_POSIX
    cp_forget_all();
#endif
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) g_px_views[s].clear();
    if (g_maptrk_ovf) {
        mmap(g_pool, static_cast<u64>(MMU_ASID_SLOTS) * g_winsz, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0);
        g_hm.flush_wholepool++;
    } else if (g_maptrk_n == 0) {
    } else {
        static u32 g_srt[MAPTRK_CAP];
        for (u32 i = 0; i < g_maptrk_n; i++) g_srt[i] = i;
        std::sort(g_srt, g_srt + g_maptrk_n, [](u32 a, u32 b) { return g_maptrk_dst[a] < g_maptrk_dst[b]; });
        u32 nsys = 0;
        u8 *lo = g_maptrk_dst[g_srt[0]], *hi = lo + g_maptrk_len[g_srt[0]];
        for (u32 k = 1; k < g_maptrk_n; k++) {
            u8 *d = g_maptrk_dst[g_srt[k]], *e = d + g_maptrk_len[g_srt[k]];
            if (d <= hi) { if (e > hi) hi = e; }
            else { mmap(lo, static_cast<size_t>(hi - lo), PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0); nsys++; lo = d; hi = e; }
        }
        mmap(lo, static_cast<size_t>(hi - lo), PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE | MAP_FIXED, -1, 0); nsys++;
        g_hm.flush_ranges += nsys;
    }
    g_maptrk_n = 0; g_maptrk_ovf = false;
}

}
#endif
