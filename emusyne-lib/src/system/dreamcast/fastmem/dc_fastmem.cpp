#include "dc_fastmem.h"
#include "x86_rmw_fault.h"
#include "helpers/test_env.h"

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

#elif defined(_WIN32) && defined(__x86_64__)
#define DC_FASTMEM_AVAILABLE 1
#include "component/cpu/sh4/sh4.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <vector>
#include <unordered_map>
#include <algorithm>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#ifndef MEM_RESERVE_PLACEHOLDER
#define MEM_RESERVE_PLACEHOLDER 0x00040000
#endif
#ifndef MEM_REPLACE_PLACEHOLDER
#define MEM_REPLACE_PLACEHOLDER 0x00004000
#endif
#ifndef MEM_PRESERVE_PLACEHOLDER
#define MEM_PRESERVE_PLACEHOLDER 0x00000002
#endif

namespace dc_fastmem {

static constexpr u64 FASTMEM_SIZE = 0x1'0000'0000ull;
static constexpr u64 RAM_SIZE = 0x0100'0000ull;
static const u32 RAM_MIRRORS[4] = {0x0C00'0000u, 0x0D00'0000u, 0x0E00'0000u, 0x0F00'0000u};
static const u32 REGION_BASES[7] = {0x0000'0000u, 0x2000'0000u, 0x4000'0000u, 0x6000'0000u,
                                      0x8000'0000u, 0xA000'0000u, 0xC000'0000u};

static u8 *g_base = nullptr;
static SH4::core *g_core = nullptr;
static HANDLE g_section = nullptr;
static PVOID g_veh = nullptr;

// Windows views are atomic.
static constexpr i32 MMU_ASID_SLOTS = 16;
static constexpr u64 g_winsz = 0x1'0000'0000ull;
static u8 *g_pool = nullptr;
static u8 *g_ram_shm = nullptr;
static HANDLE g_mmu_section = nullptr;
static i32 g_slot_asid[MMU_ASID_SLOTS];
static i32 g_cur_slot = 0;
static u32 g_slot_rr = 0;
static u8 *g_wmapped = nullptr;
static std::unordered_map<u32, u64> g_slot_views[MMU_ASID_SLOTS];
static inline u32 view_len(u64 v) { return static_cast<u32>(v); }
static inline u32 view_pa0(u64 v) { return static_cast<u32>(v >> 32); }
u64 g_dbg_coal_retry = 0, g_dbg_coal_fail = 0;
static constexpr u64 g_widx_n = 0x1'0000'0000ull >> 12;

static constexpr u32 CP_NP = static_cast<u32>(RAM_SIZE >> 12);
static u8 *g_cp_state = nullptr;
static u8 *g_cp_writes = nullptr;
static std::vector<u32> *g_cp_alias = nullptr;
static volatile bool g_cp_flush = false;
static bool g_codeprot_en = false;
static u64 g_cp_protects = 0, g_cp_write_events = 0, g_cp_refused = 0;
static void cp_note_map(i32 slot, u32 base_idx, u32 page0, u32 n, u8 *dst);

static u32 g_win_gen = 0;
#if DC_HOSTMMU_DIAG
enum : u8 { FEV_FAULT = 1, FEV_TI, FEV_EVICT, FEV_SWITCH, FEV_UNMAP, FEV_SWITCH_EVICT };
struct forensic_ev { u64 seq; u32 tid; u8 type; u8 aux; u32 va; u32 slot; u32 gen; u64 rip; };
static forensic_ev g_fring[512];
static volatile long long g_fseq = 0;
static void fring_push(u8 type, u32 va, u32 slot, u32 gen, u64 rip = 0, u8 aux = 0) {
    u64 s = static_cast<u64>(_InterlockedIncrement64(&g_fseq)) - 1;
    forensic_ev &e = g_fring[s & 511];
    e.seq = s; e.tid = GetCurrentThreadId(); e.type = type; e.aux = aux;
    e.va = va; e.slot = slot; e.gen = gen; e.rip = rip;
}
#endif
static hm_stats g_hm{};
static inline u8 *win_of_slot(i32 s) { return g_pool + static_cast<u64>(s) * g_winsz; }
void hostmmu_stats(hm_stats &out) { out = g_hm; }

#if DC_MMU_PROF
extern "C" unsigned long long __rdtsc(void);
static unsigned long long g_mmup_map, g_mmup_unmap, g_mmup_veh, g_mmup_reval, g_mmup_t0;
static unsigned long long g_mmup_map_n, g_mmup_unmap_n;
struct mmup_scope { unsigned long long *a, t0; explicit mmup_scope(unsigned long long *x) : a(x), t0(__rdtsc()) {} ~mmup_scope() { *a += __rdtsc() - t0; } };
static void mmuprof_dump() {
    unsigned long long span = __rdtsc() - g_mmup_t0; if (!span) return;
    auto p = [&](unsigned long long v) { return 100.0 * static_cast<f64>(v) / static_cast<f64>(span); };
    fprintf(stderr, "[mmu-prof] of wall: MapView %.2f%% (%llu calls) UnmapView %.2f%% (%llu calls) VEH-total %.2f%% TI-reval %.2f%%\n",
            p(g_mmup_map), g_mmup_map_n, p(g_mmup_unmap), g_mmup_unmap_n, p(g_mmup_veh), p(g_mmup_reval));
}

static struct mmup_init_t { mmup_init_t() { g_mmup_t0 = __rdtsc(); atexit(mmuprof_dump); } } g_mmup_init;
#endif

static constexpr u64 ram_shm_size() { return RAM_SIZE; }
static inline bool tbit(const u8 *bm, u64 i) { return (bm[i >> 3] >> (i & 7)) & 1; }
static inline void sbit(u8 *bm, u64 i) { bm[i >> 3] |= static_cast<u8>(1u << (i & 7)); }
static inline void cbit(u8 *bm, u64 i) { bm[i >> 3] &= static_cast<u8>(~(1u << (i & 7))); }

// UnmapViewOfFileEx, kernelbase, Win8+: needed for MEM_PRESERVE_PLACEHOLDER unmaps.
typedef BOOL(WINAPI *UnmapViewOfFileEx_fn)(PVOID, ULONG);
static UnmapViewOfFileEx_fn p_UnmapViewOfFileEx = nullptr;

static bool handle_mmu(u8 *addr, bool hw_write, CONTEXT *uc);

static bool map_view_at(u8 *dst, u64 file_off, u64 bytes, DWORD prot);

static inline u64 slotbit(i32 slot, u64 idx) { return static_cast<u64>(slot) * g_widx_n + idx; }

static void unmap_view(i32 slot, u32 base_idx, u32 ngran) {
    {
#if DC_MMU_PROF
        mmup_scope s(&g_mmup_unmap); g_mmup_unmap_n++;
#endif
        p_UnmapViewOfFileEx(win_of_slot(slot) + (static_cast<u64>(base_idx) << 12), MEM_PRESERVE_PLACEHOLDER);
    }
    for (u32 g = 0; g < ngran; g++) cbit(g_wmapped, slotbit(slot, base_idx + g));
    g_hm.unmap_calls++;
}

static constexpr u32 MAX_VIEW_GRAN = 0x10000 >> 12;

static void drop_overlap(i32 slot, u32 base, u32 n) {
    auto &vs = g_slot_views[slot];
    if (vs.empty()) return;
    for (u32 g = 0; g < n;) {
        u32 idx = base + g;
        if (idx >= g_widx_n || !tbit(g_wmapped, slotbit(slot, idx))) { g++; continue; }
        u32 lo = idx >= (MAX_VIEW_GRAN - 1) ? idx - (MAX_VIEW_GRAN - 1) : 0;
        u32 fb = 0, fn = 0;
        for (u32 b = idx;; b--) {
            auto it = vs.find(b);
            if (it != vs.end() && b + view_len(it->second) > idx) { fb = b; fn = view_len(it->second); break; }
            if (b == lo) break;
        }
        if (fn) { unmap_view(slot, fb, fn); vs.erase(fb); g = (fb + fn) - base; }
        else { cbit(g_wmapped, slotbit(slot, idx)); g++; }
    }
}

static bool map_run(i32 slot, u32 base_idx, u64 base_gran, u32 n, DWORD prot) {
    u8 *dst = win_of_slot(slot) + (static_cast<u64>(base_idx) << 12);
    const SIZE_T size = static_cast<SIZE_T>(n) << 12;
    drop_overlap(slot, base_idx, n); // Fails, 487, if it is already exactly n pages.
    VirtualFree(dst, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    if (!map_view_at(dst, base_gran << 12, size, prot)) {
        g_dbg_coal_retry++;
        VirtualFree(dst, size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
        VirtualFree(dst, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        if (!map_view_at(dst, base_gran << 12, size, prot)) { g_dbg_coal_fail++; return false; }
    }
    for (u32 g = 0; g < n; g++) sbit(g_wmapped, slotbit(slot, base_idx + g));
    g_slot_views[slot][base_idx] = (static_cast<u64>(base_gran) << 32) | n;
    g_hm.mmap_calls++; g_hm.mapped_granules += n;
    if (g_codeprot_en) cp_note_map(slot, base_idx, static_cast<u32>(base_gran), n, dst);
    return true;
}

static void map_run_safe(i32 slot, u32 base_idx, u64 base_gran, u32 n, DWORD prot) {
    for (u32 c = 0; c < n; c += MAX_VIEW_GRAN) {
        u32 cn = (n - c) > MAX_VIEW_GRAN ? MAX_VIEW_GRAN : (n - c);
        if (map_run(slot, base_idx + c, base_gran + c, cn, prot)) continue;
        if (cn > 1)
            for (u32 g = 0; g < cn; g++) map_run(slot, base_idx + c + g, base_gran + c + g, 1, prot);
    }
}

static void evict_slot(i32 slot) {
    auto &vs = g_slot_views[slot];
#if DC_HOSTMMU_DIAG
    fring_push(FEV_EVICT, static_cast<u32>(vs.size()), static_cast<u32>(slot), g_win_gen);
#endif
    for (auto &kv : vs) unmap_view(slot, kv.first, view_len(kv.second));
    vs.clear();
}

static bool cp_alias_live(i32 slot, u32 idx, u32 page) {
    if (idx >= g_widx_n || !tbit(g_wmapped, slotbit(slot, idx))) return false;
    auto &vs = g_slot_views[slot];
    u32 lo = idx >= (MAX_VIEW_GRAN - 1) ? idx - (MAX_VIEW_GRAN - 1) : 0;
    for (u32 b = idx;; b--) {
        auto it = vs.find(b);
        if (it != vs.end() && b + view_len(it->second) > idx) return view_pa0(it->second) + (idx - b) == page;
        if (b == lo) return false;
    }
}

static void cp_compact(u32 page) {
    auto &al = g_cp_alias[page];
    std::sort(al.begin(), al.end());
    al.erase(std::unique(al.begin(), al.end()), al.end());
    size_t w = 0;
    for (u32 a : al) if (cp_alias_live(static_cast<i32>(a >> 20), a & 0xF'FFFFu, page)) al[w++] = a;
    al.resize(w);
}

static void cp_note_map(i32 slot, u32 base_idx, u32 page0, u32 n, u8 *dst) {
    for (u32 g = 0; g < n && page0 + g < CP_NP; g++) {
        const u32 p = page0 + g;
        auto &al = g_cp_alias[p];
        al.push_back((static_cast<u32>(slot) << 20) | (base_idx + g));
        if (al.size() >= 32 && (al.size() & 31) == 0) cp_compact(p);
        if (g_cp_state[p] == 1) { DWORD old; VirtualProtect(dst + (static_cast<u64>(g) << 12), 4096, PAGE_READONLY, &old); }
    }
}

void set_codeprot(bool e) { g_codeprot_en = e && g_cp_state; }

u8 codeprot_protect(u32 off, u32 span) {
    if (!g_codeprot_en || !g_ram_shm) return 0;
    const u32 o = off & 0x00FF'FFFFu;
    const u32 p0 = o >> 12, p1 = (o + (span ? span - 1 : 0)) >> 12;
    if (p1 >= CP_NP) return 0;
    for (u32 p = p0; p <= p1; p++) if (g_cp_writes[p] >= 2) { g_cp_refused++; return 0; }
    for (u32 p = p0; p <= p1; p++) {
        if (g_cp_state[p] == 1) continue;
        g_cp_state[p] = 1; g_cp_protects++;
        DWORD old;
        VirtualProtect(g_ram_shm + (static_cast<u64>(p) << 12), 4096, PAGE_READONLY, &old);
        cp_compact(p);
        for (u32 a : g_cp_alias[p])
            VirtualProtect(win_of_slot(static_cast<i32>(a >> 20)) + (static_cast<u64>(a & 0xF'FFFFu) << 12), 4096, PAGE_READONLY, &old);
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
    DWORD old; VirtualProtect(g_ram_shm + (static_cast<u64>(p) << 12), 4096, PAGE_READWRITE, &old);
    g_cp_flush = true;
    return true;
}

bool codeprot_take_flush() { if (!g_cp_flush) return false; g_cp_flush = false; return true; }

// VirtualAlloc2 / MapViewOfFile3 live in kernelbase.dll, Win10+.
typedef PVOID(WINAPI *VirtualAlloc2_fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, PVOID, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3_fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, PVOID, ULONG);
static VirtualAlloc2_fn p_VirtualAlloc2 = nullptr;
static MapViewOfFile3_fn p_MapViewOfFile3 = nullptr;
static bool resolve_apis() {
    if (p_VirtualAlloc2 && p_MapViewOfFile3) return true;
    HMODULE k = GetModuleHandleW(L"kernelbase.dll");
    if (!k) k = LoadLibraryW(L"kernelbase.dll");
    if (!k) return false;
    p_VirtualAlloc2 = reinterpret_cast<VirtualAlloc2_fn>(reinterpret_cast<void *>(GetProcAddress(k, "VirtualAlloc2")));
    p_MapViewOfFile3 = reinterpret_cast<MapViewOfFile3_fn>(reinterpret_cast<void *>(GetProcAddress(k, "MapViewOfFile3")));
    p_UnmapViewOfFileEx = reinterpret_cast<UnmapViewOfFileEx_fn>(reinterpret_cast<void *>(GetProcAddress(k, "UnmapViewOfFileEx")));
    return p_VirtualAlloc2 && p_MapViewOfFile3;
}

static bool map_view_at(u8 *dst, u64 file_off, u64 bytes, DWORD prot) {
#if DC_MMU_PROF
    mmup_scope s(&g_mmup_map); g_mmup_map_n++;
#endif
    if (!p_MapViewOfFile3(g_mmu_section, GetCurrentProcess(), dst, file_off, static_cast<SIZE_T>(bytes),
                          MEM_REPLACE_PLACEHOLDER, prot, nullptr, 0)) {
        g_hm.true_bails++;
#if DC_HOSTMMU_DIAG
        { static u64 n = 0; if (n++ < 12)
            fprintf(stderr, "[hmmap] FAIL err=%lu dst=%p foff=%llx bytes=%llx prot=%lx\n",
                    GetLastError(), (void *)dst, (unsigned long long)file_off, (unsigned long long)bytes, prot); }
#endif
        return false;
    }
    return true;
}

static inline u64 get_pc(CONTEXT *c) { return c->Rip; }
static inline void set_pc(CONTEXT *c, u64 v) { c->Rip = v; }

static inline DWORD64 *reg_slot(CONTEXT *c, u32 n) {
    switch (n & 15) {
        case 0: return &c->Rax; case 1: return &c->Rcx; case 2: return &c->Rdx;  case 3: return &c->Rbx;
        case 4: return &c->Rsp; case 5: return &c->Rbp; case 6: return &c->Rsi;  case 7: return &c->Rdi;
        case 8: return &c->R8;  case 9: return &c->R9;  case 10: return &c->R10; case 11: return &c->R11;
        case 12: return &c->R12; case 13: return &c->R13; case 14: return &c->R14; default: return &c->R15;
    }
}

static inline u64 get_reg(CONTEXT *c, u32 n) { return *reg_slot(c, n); }
static inline void set_reg(CONTEXT *c, u32 n, u64 v) { *reg_slot(c, n) = v; }

static bool decode_access(CONTEXT *uc, bool &is_write, u8 &sz, u64 &sval, u32 &ilen, u32 &lreg, u8 &lkind) {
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

static void complete_load(CONTEXT *uc, u32 lreg, u8 lkind, u64 val) {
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

static u32 g_hpsz = 0, g_bake_np = 0;
static u8 *g_bake_state = nullptr;
static volatile bool g_bake_flush = false;
static bool g_bake_enabled = true;
static void bake_vprotect_page(u32 hp, DWORD prot) {
    u32 base = hp * g_hpsz; DWORD old;
    for (u32 r : REGION_BASES) for (u32 m : RAM_MIRRORS) VirtualProtect(g_base + r + m + base, g_hpsz, prot, &old);
}

u8 bake_page_state(u32 off) { return (g_base && g_bake_state && g_bake_enabled) ? g_bake_state[(off & 0x00FF'FFFF) / g_hpsz] : 2; }

void bake_protect(u32 off) {
    if (!g_base || !g_bake_state) return;
    u32 hp = (off & 0x00FF'FFFF) / g_hpsz;
    if (g_bake_state[hp] != 0) return;
    g_bake_state[hp] = 1;
    bake_vprotect_page(hp, PAGE_READONLY);
}

bool bake_take_flush() { if (!g_bake_flush) return false; g_bake_flush = false; return true; }

void bake_reset() {
    if (!g_bake_state) return;
    for (u32 hp = 0; hp < g_bake_np; hp++) if (g_bake_state[hp] == 1) bake_vprotect_page(hp, PAGE_READWRITE);
    memset(g_bake_state, 0, g_bake_np);
    g_bake_flush = false;
}

void bake_set_enabled(bool e) { if (e == g_bake_enabled) return; g_bake_enabled = e; if (!e) bake_reset(); }

static bool bake_on_write_fault(u8 *addr) {
    if (!g_bake_state) return false;
    if (addr < g_base || addr >= g_base + FASTMEM_SIZE) return false;
    u32 ro = static_cast<u32>(addr - g_base) & 0x1FFF'FFFF;
    if (ro - 0x0C00'0000u >= 0x0400'0000u) return false; // not in the 64MB RAM-mirror region
    u32 hp = (ro & 0x00FF'FFFF) / g_hpsz;
    if (g_bake_state[hp] != 1) return false;
    bake_vprotect_page(hp, PAGE_READWRITE);
    g_bake_state[hp] = 2; g_bake_flush = true;
    return true;
}

static bool handle_fault(u8 *addr, CONTEXT *uc) {
    if (!g_base || addr < g_base || addr >= g_base + FASTMEM_SIZE) return false;
    bool is_write; u8 sz; u64 sval = 0; u32 ilen, lreg; u8 lkind;
    if (!decode_access(uc, is_write, sz, sval, ilen, lreg, lkind)) return false;
    u32 va = static_cast<u32>(addr - g_base);
    g_core->note_fastmem_fault();
    if (lkind == 100) {
        fused_access f;
        if (!decode_fused(reinterpret_cast<const u8 *>(get_pc(uc)), f) || f.sz == 8) return false;
        u64 result = 0, flags = 0; bool writes = false;
        run_fused(f, g_core->jit_bus_read(va, f.sz), get_reg(uc, f.src), uc->EFlags, result, writes, flags);
        if (writes && f.to_reg) set_reg(uc, f.src, fused_reg_result(f, get_reg(uc, f.src), result));
        else if (writes) g_core->jit_bus_write(va, f.sz, result);
        uc->EFlags = static_cast<DWORD>(flags);
        set_pc(uc, get_pc(uc) + f.len);
        return true;
    }
    if (is_write) g_core->jit_bus_write(va, sz, sval);
    else complete_load(uc, lreg, lkind, g_core->jit_bus_read(va, sz));
    set_pc(uc, get_pc(uc) + ilen);
    return true;
}

static void crash_report(const char *where, u8 *addr, bool is_write, CONTEXT *uc) {
    static u64 n = 0; if (n++ >= 8) return;
    const char *reg = "other";
    if (g_pool && addr >= g_pool && addr < g_pool + static_cast<u64>(MMU_ASID_SLOTS) * g_winsz) {
        i32 slot = static_cast<i32>((addr - g_pool) / g_winsz);
        u64 eoff = (addr - g_pool) - static_cast<u64>(slot) * g_winsz;
        u32 va = static_cast<u32>(eoff);
        fprintf(stderr, "[CRASH] %s window addr=%p slot=%d va=%08x wr=%d rip=%p\n",
                where, (void *)addr, slot, va, is_write, (void *)get_pc(uc)); return;
    }
    u64 rip = get_pc(uc); u8 *modbase = reinterpret_cast<u8 *>(GetModuleHandleW(nullptr));
    if (g_ram_shm && addr >= g_ram_shm && addr < g_ram_shm + ram_shm_size()) reg = "ram_shm";
    else if (g_base && addr >= g_base && addr < g_base + FASTMEM_SIZE) reg = "nonmmu-fastmem";
    MEMORY_BASIC_INFORMATION mbi{}; SIZE_T q = VirtualQuery(addr, &mbi, sizeof mbi);
    const char *st = !q ? "query-fail" : mbi.State == MEM_COMMIT ? "COMMIT" : mbi.State == MEM_RESERVE                               ? "RESERVE" : "FREE";
    MEMORY_BASIC_INFORMATION sb{}; VirtualQuery(g_ram_shm, &sb, sizeof sb);
    const char *sst = sb.State == MEM_COMMIT ? "COMMIT" : sb.State == MEM_RESERVE ? "RESERVE" : "FREE";
    void *core_rb = g_core ? g_core->ram_base : nullptr;
    fprintf(stderr, "[CRASH] %s addr=%p (shm+%lld) region=%s wr=%d rip=%p rva=%llx | vq:%s prot=%lx base=%p rgn=%llx | g_ram_shm=%p vq:%s rgn=%llx | core.ram_base=%p\n",
            where, (void *)addr, g_ram_shm ? (long long)(addr - g_ram_shm) : -1LL, reg, is_write, (void *)rip,
            (unsigned long long)(rip - reinterpret_cast<u64>(modbase)), st, mbi.Protect,
            mbi.AllocationBase, (unsigned long long)mbi.RegionSize,
            (void *)g_ram_shm, sst, (unsigned long long)sb.RegionSize, core_rb);
    const u8 *ib = reinterpret_cast<const u8 *>(rip);
    fprintf(stderr, "[CRASH] instruction bytes: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
            ib[0], ib[1], ib[2], ib[3], ib[4], ib[5], ib[6], ib[7], ib[8], ib[9]);
}

static LONG WINAPI veh(EXCEPTION_POINTERS *ep) {
    const EXCEPTION_RECORD *er = ep->ExceptionRecord;
    if (er->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
#if DC_MMU_PROF
    mmup_scope s(&g_mmup_veh);
#endif
    u8 *addr = reinterpret_cast<u8 *>(er->ExceptionInformation[1]); // faulting VA
    const bool is_write = er->ExceptionInformation[0] == 1;
    if (g_pool && addr >= g_pool && addr < g_pool + static_cast<u64>(MMU_ASID_SLOTS) * g_winsz) {
        if (handle_mmu(addr, is_write, ep->ContextRecord)) return EXCEPTION_CONTINUE_EXECUTION;
        crash_report("window-unhandled", addr, is_write, ep->ContextRecord);
        return EXCEPTION_CONTINUE_SEARCH;
    }
    if (is_write && g_ram_shm && addr >= g_ram_shm && addr < g_ram_shm + ram_shm_size()
        && codeprot_write(static_cast<u32>(addr - g_ram_shm))) return EXCEPTION_CONTINUE_EXECUTION;
    if (is_write && bake_on_write_fault(addr)) return EXCEPTION_CONTINUE_EXECUTION;
    if (handle_fault(addr, ep->ContextRecord)) return EXCEPTION_CONTINUE_EXECUTION;
    crash_report("outside-regions", addr, is_write, ep->ContextRecord);
    return EXCEPTION_CONTINUE_SEARCH;
}

u8 *setup(SH4::core *sh4, void *cur_ram, u8 **ram_out) {
    if (g_base) {
        if (g_core && g_core != sh4) {
            fprintf(stderr, "[fastmem] refused: another SH4 core owns the fastmem region (one per process); this core runs without fastmem\n");
            return nullptr;
        }
        *ram_out = g_base + 0x0C00'0000; return g_base;
    }
    if (!resolve_apis()) {
        fprintf(stderr, "[fastmem] VirtualAlloc2/MapViewOfFile3 unavailable (need Windows 10+); running without fastmem\n");
        return nullptr;
    }
    HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                    static_cast<DWORD>(RAM_SIZE >> 32), static_cast<DWORD>(RAM_SIZE & 0xFFFF'FFFFu), nullptr);
    if (!sec) { fprintf(stderr, "[fastmem] CreateFileMapping failed (%lu)\n", GetLastError()); return nullptr; }

    u8 *base = static_cast<u8 *>(p_VirtualAlloc2(nullptr, nullptr, FASTMEM_SIZE,
                                                 MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    if (!base) { fprintf(stderr, "[fastmem] VirtualAlloc2 reserve failed (%lu)\n", GetLastError()); CloseHandle(sec); return nullptr; }

    i32 mapped = 0;
    for (u32 rb : REGION_BASES) for (u32 m : RAM_MIRRORS) {
        u8 *at = base + rb + m;
        if (!VirtualFree(at, RAM_SIZE, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            fprintf(stderr, "[fastmem] split placeholder @%p failed (%lu)\n", static_cast<void *>(at), GetLastError());
            goto fail;
        }
        if (!p_MapViewOfFile3(sec, GetCurrentProcess(), at, 0, RAM_SIZE, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) {
            fprintf(stderr, "[fastmem] MapViewOfFile3 @%p failed (%lu)\n", static_cast<void *>(at), GetLastError());
            goto fail;
        }
        mapped++;
    }

    {
        u8 *ram = base + 0x0C00'0000;
        memcpy(ram, cur_ram, RAM_SIZE);
        { volatile u8 sink = 0;
          for (u32 rb : REGION_BASES) for (u32 m : RAM_MIRRORS) {
              u8 *a = base + rb + m;
              for (u64 off = 0; off < RAM_SIZE; off += 4096) sink = static_cast<u8>(sink + a[off]);
          }
          (void)sink; }
        g_base = base; g_core = sh4; g_section = sec;
        { SYSTEM_INFO si; GetSystemInfo(&si); g_hpsz = si.dwPageSize; // 4KB on Win x64
          g_bake_np = static_cast<u32>(RAM_SIZE) / g_hpsz;
          g_bake_state = static_cast<u8 *>(calloc(g_bake_np, 1)); }
        g_veh = AddVectoredExceptionHandler(1 /*call first*/, veh);
        if (!g_veh) { fprintf(stderr, "[fastmem] AddVectoredExceptionHandler failed\n"); g_base = nullptr; g_core = nullptr; g_section = nullptr; goto fail; }
        fprintf(stderr, "[fastmem] hardware fastmem up (Windows): region %p (4GB full-VA, linear), RAM mapped at 28 aliases\n", static_cast<void *>(base));
        *ram_out = ram;
        return base;
    }

fail:
    for (i32 i = 0; i < mapped; i++) { u32 rb = REGION_BASES[i / 4]; u32 m = RAM_MIRRORS[i % 4]; UnmapViewOfFile(base + rb + m); }
    VirtualFree(base, 0, MEM_RELEASE);
    CloseHandle(sec);
    return nullptr;
}

void teardown(u8 *base) {
    if (!base || base != g_base) return;
    if (!g_pool) {
        if (g_veh) { RemoveVectoredExceptionHandler(g_veh); g_veh = nullptr; }
        g_core = nullptr;
    }
    if (g_bake_state) { free(g_bake_state); g_bake_state = nullptr; }
    for (u32 rb : REGION_BASES) for (u32 m : RAM_MIRRORS) UnmapViewOfFile(base + rb + m);
    VirtualFree(base, 0, MEM_RELEASE);
    if (g_section) { CloseHandle(g_section); g_section = nullptr; }
    g_base = nullptr;
}

void mmu_map_page(u32 va, u32 pa, u8 pr, u32 pgbytes) {
    if (!g_pool) return;
    const DWORD base_prot = (pr & 2) ? PAGE_READWRITE : PAGE_READONLY;
    if (!pgbytes || ((va | pa | pgbytes) & 0xFFFu) ||
        static_cast<u64>(va) + pgbytes > g_winsz) std::abort();
    for (u32 off = 0; off < pgbytes;) {
        u32 p = (pa + off) & 0x00FF'FFFFu;
        u32 len = std::min(pgbytes - off, static_cast<u32>(RAM_SIZE) - p);
        map_run_safe(g_cur_slot, (va + off) >> 12, p >> 12, len >> 12, base_prot);
        off += len;
    }
#if DC_HOSTMMU_DIAG
    if ((g_hm.mmap_calls & 0xFFF) == 0)
        fprintf(stderr, "[hostmmu] maps=%lluk unmaps=%lluk flush=%llu asid_sw=%llu evict=%llu retry=%llu fail=%llu slot=%d views=%zu\n",
                (unsigned long long)(g_hm.mmap_calls / 1000), (unsigned long long)(g_hm.unmap_calls / 1000),
                (unsigned long long)g_hm.flushes, (unsigned long long)g_hm.asid_switches,
                (unsigned long long)g_hm.asid_evicts, (unsigned long long)g_dbg_coal_retry,
                (unsigned long long)g_dbg_coal_fail, g_cur_slot, g_slot_views[g_cur_slot].size());
#endif
}

// Windows views are atomic.
void mmu_unmap_page(u32 va, u32 pgbytes) {
    if (!g_pool || !pgbytes) return;
#if DC_HOSTMMU_DIAG
    fring_push(FEV_UNMAP, va, pgbytes, g_win_gen);
#endif
    u64 begin = va & ~0xFFFu, end = (static_cast<u64>(va) + pgbytes + 0xFFFu) & ~0xFFFull;
    while (begin < end) {
        u64 len = std::min<u64>(end - begin, g_winsz - (begin & 0xFFFF'FFFFull));
        for (i32 s = 0; s < MMU_ASID_SLOTS; s++)
            if (!g_slot_views[s].empty()) drop_overlap(s, static_cast<u32>(begin) >> 12, len >> 12);
        begin += len;
    }
}

#if DC_HOSTMMU_DIAG
void hostmmu_forensic_dump(u32 guest_pc, u32 guest_tea, u32 expevt) {
    if (!g_pool) return;
    u64 img_lo = reinterpret_cast<u64>(GetModuleHandleW(nullptr)), img_hi = img_lo + (256ull << 20);
    u64 end = static_cast<u64>(g_fseq);
    u64 start = end > 512 ? end - 512 : 0;
    fprintf(stderr, "\n[mmu-forensics] GUEST FAULT expevt=%03x pc=%08x tea=%08x cur_slot=%d gen=%u tid=%lu\n",
            expevt, guest_pc, guest_tea, g_cur_slot, g_win_gen, GetCurrentThreadId());
    static const char *tn[] = {"?", "FAULT", "TI", "EVICT", "SWITCH", "UNMAP", "SW-EVICT"};
    for (u64 s = start; s < end; s++) {
        forensic_ev &e = g_fring[s & 511];
        if (e.seq != s) continue;
        const char *where = e.rip ? ((e.rip >= img_lo && e.rip < img_hi) ? "Ccode" : "JITnat") : "-";
        fprintf(stderr, "  #%-7llu tid=%-6u %-8s va=%08x slot=%u gen=%u aux=%u rip=%s\n",
                (unsigned long long)e.seq, e.tid, tn[e.type], e.va, e.slot, e.gen, e.aux, where);
    }
    fflush(stderr);
}
#endif

static u32 g_slot_gen[MMU_ASID_SLOTS];
static bool g_ti_lazy_opt = false;
void set_ti_lazy(bool e) { g_ti_lazy_opt = e; }
static bool ti_lazy() { return g_ti_lazy_opt; }

void mmu_flush() {
    if (!g_pool) return;
    g_hm.flushes++;
    if (ti_lazy()) {
#if DC_MMU_PROF
        mmup_scope sprof(&g_mmup_reval);
#endif
        // WinCE rewrites page tables and issues only a TI, no per-entry UTLB invalidations, during
        // level loads.
        g_win_gen++;
#if DC_HOSTMMU_DIAG
        fring_push(FEV_TI, 0, static_cast<u32>(g_cur_slot), g_win_gen, 0, 1);
#endif
        if (!g_core) evict_slot(g_cur_slot);
        else {
            auto &vs = g_slot_views[g_cur_slot];
            static std::vector<u32> stale;
            stale.clear();
#if DC_HOSTMMU_DIAG
            static u64 checked = 0, kept = 0, evicted = 0;
#endif
            for (auto &kv : vs) {
                u32 idx = kv.first, n = view_len(kv.second), pa0 = view_pa0(kv.second);
                u32 va0 = idx << 12;
                if (va0 & 0x8000'0000u) continue; // P1/P2 identity view: translation cannot change
#if DC_HOSTMMU_DIAG
                checked++;
#endif
                bool ok = true;
                for (u32 g = 0; g < n && ok; g++) {
                    u32 pg = 0, ptel = 0;
                    ok = g_core->wince_walk_pa(va0 + (g << 12), pg, &ptel)
                        && (ptel & ((1u << 7) | (1u << 4))) && !(pg & 3u)
                        && ((((pg >> 2) ^ (pa0 + g)) & 0xFFFu) == 0);
                }
                if (!ok) stale.push_back(idx);
#if DC_HOSTMMU_DIAG
                else kept++;
#endif
            }
#if DC_HOSTMMU_DIAG
            evicted += stale.size();
            if (!stale.empty()) fprintf(stderr, "[ti-reval] checked=%llu kept=%llu evicted=%llu\n",
                (unsigned long long)checked, (unsigned long long)kept, (unsigned long long)evicted);
#endif
            for (u32 idx : stale) {
                auto it = vs.find(idx);
                unmap_view(g_cur_slot, idx, view_len(it->second));
                vs.erase(it);
            }
#if DC_HOSTMMU_DIAG
            if (!stale.empty()) fring_push(FEV_EVICT, static_cast<u32>(stale.size()), static_cast<u32>(g_cur_slot), g_win_gen, 0, 3);
#endif
        }
        g_slot_gen[g_cur_slot] = g_win_gen;
        g_hm.flush_ranges++;
        return;
    }
#if DC_HOSTMMU_DIAG
    fring_push(FEV_TI, 0, static_cast<u32>(g_cur_slot), g_win_gen, 0, 0);
#endif
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) evict_slot(s);
    g_hm.flush_wholepool++;
}

// WinCE flips ASID constantly.
void *mmu_set_asid(u32 asid) {
    if (!g_pool) return g_pool;
    i32 a = static_cast<i32>(asid);
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++)
        if (g_slot_asid[s] == a) {
            if (g_slot_gen[s] != g_win_gen && s != g_cur_slot) {
#if DC_HOSTMMU_DIAG
                fring_push(FEV_SWITCH_EVICT, asid, static_cast<u32>(s), g_win_gen);
#endif
                evict_slot(s); g_slot_gen[s] = g_win_gen;
            }
#if DC_HOSTMMU_DIAG
            else fring_push(FEV_SWITCH, asid, static_cast<u32>(s), g_win_gen);
#endif
            g_cur_slot = s; return win_of_slot(s);
        }
    g_hm.asid_switches++;
    i32 slot = -1;
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) if (g_slot_asid[s] < 0) { slot = s; break; }
    if (slot < 0) { slot = static_cast<i32>(g_slot_rr++ % MMU_ASID_SLOTS); g_hm.asid_evicts++; evict_slot(slot); }
    g_slot_asid[slot] = a; g_cur_slot = slot; g_slot_gen[slot] = g_win_gen;
    return win_of_slot(slot);
}

static bool handle_mmu(u8 *addr, bool hw_write, CONTEXT *uc) {
    u64 poff = static_cast<u64>(addr - g_pool);
    i32 slot = static_cast<i32>(poff / g_winsz);
    u64 eoff = poff - static_cast<u64>(slot) * g_winsz;
    u32 va = static_cast<u32>(eoff);
    bool is_write; u8 sz; u64 val = 0; u32 ilen = 0, lreg = 0; u8 lkind;
    bool decoded = decode_access(uc, is_write, sz, val, ilen, lreg, lkind);
    if (!decoded) { is_write = hw_write; sz = 4; lkind = 100; g_hm.decode_fallbacks++; }
    i32 r = g_core->jit_mmu_fault(va, sz, is_write, val);
#if DC_HOSTMMU_DIAG
    fring_push(FEV_FAULT, va, static_cast<u32>(slot), g_win_gen,
               static_cast<u64>(uc->Rip), static_cast<u8>((r & 3) | (is_write ? 4 : 0)));
#endif
    switch (r & 3) { case 0: g_hm.map_faults++; break; case 1: g_hm.mmio_faults++; break;
                     case 2: g_hm.true_bails++; break; default: g_hm.chain_faults++; break; }
#if DC_HOSTMMU_DIAG
    { static u64 n = 0; static u32 lva = 0; static u64 same = 0; static u64 lowfaults = 0;
        if (va == lva) same++; else same = 0; lva = va;
        bool low = va < 0x8000'0000u; if (low) lowfaults++;
        if ((n++ & 0x7F) == 0 || same == 3000 || (low && lowfaults <= 40))
            fprintf(stderr, "[hmflt] #%llu va=%08x r=%d wr=%d sz=%u same=%llu low=%llu (map=%llu bail=%llu mmio=%llu)\n",
                    (unsigned long long)n, va, r, is_write, sz, (unsigned long long)same, (unsigned long long)lowfaults,
                    (unsigned long long)g_hm.map_faults, (unsigned long long)g_hm.true_bails, (unsigned long long)g_hm.mmio_faults); }
#endif
    if (r == 3) return false;
    if (r == 0) return true;
    if (r == 1 && lkind != 100) {
        g_core->note_fastmem_fault();
        if (!is_write) complete_load(uc, lreg, lkind, val);
        set_pc(uc, get_pc(uc) + ilen); return true;
    }
#if SH4_CI_WIN_OK
    if (!g_core->in_native) SH4_CI_LONGJMP(g_core->ci_jmp);
#endif
    set_pc(uc, reinterpret_cast<u64>(g_core->mmu_bail_target));
    return true;
}

u8 *setup_mmu(SH4::core *sh4, void *cur_ram, u8 **ram_out, u8 **win_out) {
    if (g_pool) { *ram_out = g_ram_shm; *win_out = g_pool; return g_pool; }
    if (!resolve_apis() || !p_UnmapViewOfFileEx) {
        fprintf(stderr, "[hostmmu] VirtualAlloc2/MapViewOfFile3/UnmapViewOfFileEx unavailable; staying on software MMU\n");
        *ram_out = nullptr; *win_out = nullptr; return nullptr;
    }
    SYSTEM_INFO si; GetSystemInfo(&si);
    if (!g_hpsz) g_hpsz = si.dwPageSize; // 4KB on win x64
    if (g_hpsz != 4096) {
        fprintf(stderr, "[hostmmu] flat windows require 4KB host pages; using software MMU\n");
        return nullptr;
    }
    const u64 shmsz = RAM_SIZE;

    HANDLE sec = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                    static_cast<DWORD>(shmsz >> 32), static_cast<DWORD>(shmsz & 0xFFFF'FFFFu), nullptr);
    if (!sec) { fprintf(stderr, "[hostmmu] CreateFileMapping failed (%lu)\n", GetLastError()); return nullptr; }
    u8 *shm = static_cast<u8 *>(MapViewOfFile(sec, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(shmsz)));
    if (!shm) { fprintf(stderr, "[hostmmu] base MapViewOfFile failed (%lu)\n", GetLastError()); CloseHandle(sec); return nullptr; }
    memcpy(shm, cur_ram, RAM_SIZE);

    const u64 poolsz = static_cast<u64>(MMU_ASID_SLOTS) * g_winsz;
    u8 *pool = static_cast<u8 *>(p_VirtualAlloc2(nullptr, nullptr, static_cast<SIZE_T>(poolsz),
                                 MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    if (!pool) { fprintf(stderr, "[hostmmu] reserve window pool failed (%lu)\n", GetLastError()); UnmapViewOfFile(shm); CloseHandle(sec); return nullptr; }

    g_pool = pool; g_ram_shm = shm; g_mmu_section = sec; g_core = sh4;
    g_wmapped = static_cast<u8 *>(calloc((static_cast<u64>(MMU_ASID_SLOTS) * g_widx_n) >> 3, 1));
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) { g_slot_asid[s] = -1; g_slot_views[s].clear(); g_slot_views[s].reserve(1u << 12); }
    g_slot_asid[0] = static_cast<i32>(sh4->regs.PTEH.asid);
    g_cur_slot = 0; g_slot_rr = 0;
    g_cp_state = static_cast<u8 *>(calloc(CP_NP, 1));
    g_cp_writes = static_cast<u8 *>(calloc(CP_NP, 1));
    g_cp_alias = new std::vector<u32>[CP_NP];
    g_cp_flush = false; g_codeprot_en = false;
    if (!g_veh) g_veh = AddVectoredExceptionHandler(1, veh);
    fprintf(stderr, "[hostmmu] host-MMU flat up (Windows): %d ASID windows @%p (%lluGB each, 4KB pages), RAM %.0fMB\n",
            MMU_ASID_SLOTS, static_cast<void *>(pool), static_cast<unsigned long long>(g_winsz >> 30), static_cast<f64>(shmsz) / 1048576.0);
    *ram_out = shm; *win_out = pool;
    return pool;
}

void teardown_mmu() {
    if (!g_pool) return;
    fprintf(stderr, "[hostmmu] coalesce-retries=%llu hard-fails=%llu\n",
            (unsigned long long)g_dbg_coal_retry, (unsigned long long)g_dbg_coal_fail);
    if (g_codeprot_en) fprintf(stderr, "[codeprot] protected-pages=%llu write-events=%llu refused-blocks=%llu\n",
            (unsigned long long)g_cp_protects, (unsigned long long)g_cp_write_events, (unsigned long long)g_cp_refused);
    g_codeprot_en = false;
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) { evict_slot(s); g_slot_asid[s] = -1; }
    VirtualFree(g_pool, 0, MEM_RELEASE);
    if (g_ram_shm) UnmapViewOfFile(g_ram_shm);
    if (g_mmu_section) CloseHandle(g_mmu_section);
    if (g_wmapped) { free(g_wmapped); g_wmapped = nullptr; }
    free(g_cp_state); g_cp_state = nullptr; free(g_cp_writes); g_cp_writes = nullptr;
    delete[] g_cp_alias; g_cp_alias = nullptr;
    g_pool = nullptr; g_ram_shm = nullptr; g_mmu_section = nullptr;
}



}

#else
namespace dc_fastmem {
u8 *setup(SH4::core *, void *, u8 **ram_out) { *ram_out = nullptr; return nullptr; }
void teardown(u8 *) {}
u8 *setup_mmu(SH4::core *, void *, u8 **ram_out, u8 **win_out) { *ram_out = nullptr; *win_out = nullptr; return nullptr; }
void teardown_mmu() {}
void *mmu_set_asid(u32) { return nullptr; }
void mmu_map_page(u32, u32, u8, u32) {}
void mmu_unmap_page(u32, u32) {}
void mmu_flush() {}
void set_ti_lazy(bool) {}
void hostmmu_stats(hm_stats &out) { out = hm_stats{}; }
void set_codeprot(bool) {}
u8 codeprot_protect(u32, u32) { return 0; }
bool codeprot_write(u32) { return false; }
bool codeprot_take_flush() { return false; }
}
#endif

#if !((defined(__aarch64__) || (defined(__x86_64__) && defined(__linux__))) && (defined(__APPLE__) || defined(__linux__)))
namespace dc_fastmem {
void set_el1_window(void *) {}
void set_el1_mapper(void *, el1_map_fn) {}
bool el1_active() { return false; }
void *el1_ram_base() { return nullptr; }
bool handle_el1_fault(u64, u64 *, u64 *, u64 *) { return false; }
void set_el1_mmu_backend(void *, el1_mmu_asid_fn, el1_mmu_map_fn,
                         el1_mmu_unmap_fn, el1_mmu_flush_fn) {}
u8 *relayout_el1(u8 **win, u8 **ram) { *win = nullptr; *ram = nullptr; return nullptr; }
}
#endif
// macOS reserves the whole low 4GB as __PAGEZERO; Linux x86-64 has MAP_32BIT.
namespace SH4 {
#if defined(_WIN32) && defined(__x86_64__)
void *sh4_low_chunk_alloc(size_t bytes) {
    if (!dc_fastmem::resolve_apis()) return nullptr; // VirtualAlloc2 (kernelbase, Win10+)
    MEM_ADDRESS_REQUIREMENTS req{};
    req.HighestEndingAddress = reinterpret_cast<PVOID>(static_cast<uintptr_t>(0x7FFF'FFFFu));
    MEM_EXTENDED_PARAMETER ep{};
    ep.Type = MemExtendedParameterAddressRequirements;
    ep.Pointer = &req;
    void *p = dc_fastmem::p_VirtualAlloc2(GetCurrentProcess(), nullptr, bytes,
                                          MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &ep, 1);
    static u32 logged = 0;
    if (logged < 4) { logged++; fprintf(stderr, "[blkpool] low-VA chunk %p (%zu KB)%s\n", p, bytes >> 10, p ? "" : " FAILED -> heap fallback"); }
    return p;
}

void sh4_low_chunk_free(void *p) { if (p) VirtualFree(p, 0, MEM_RELEASE); }
#elif defined(__linux__) && defined(__x86_64__)
// Linux x86-64: MAP_32BIT places a mapping in the first 2GB.
void *sh4_low_chunk_alloc(size_t bytes) {
    static const bool on = [] { const char *e = test_env("SH4_LOW_ARENA"); return !e || atoi(e) != 0; }();
    if (!on) return nullptr;
    const size_t total = bytes + 4096;
    void *m = mmap(nullptr, total, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
    void *p = m == MAP_FAILED ? nullptr : static_cast<u8 *>(m) + 4096;
    if (p) *static_cast<size_t *>(m) = total;
    static u32 logged = 0;
    if (logged < 4) { logged++; fprintf(stderr, "[blkpool] low-VA chunk %p (%zu KB)%s\n", p, bytes >> 10, p ? "" : " FAILED -> heap fallback"); }
    return p;
}

void sh4_low_chunk_free(void *p) {
    if (!p) return;
    u8 *m = static_cast<u8 *>(p) - 4096;
    munmap(m, *reinterpret_cast<size_t *>(m));
}
#else
void *sh4_low_chunk_alloc(size_t) { return nullptr; }
void sh4_low_chunk_free(void *) {}
#endif
} // namespace SH4
