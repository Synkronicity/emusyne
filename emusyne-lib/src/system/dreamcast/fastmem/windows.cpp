#include "dc_fastmem.h"
#include "x86_rmw_fault.h"

#if defined(_WIN32) && defined(__x86_64__)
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
#include "helpers/host_memory/process_context.h"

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

using host_memory::fault_access;
using host_memory::fault_result;
using fault_context = host_memory::host_fault_context;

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
static inline u32 view_len(u64 view) { return static_cast<u32>(view); }
static inline u32 view_pa0(u64 view) { return static_cast<u32>(view >> 32); }
u64 g_dbg_coal_retry = 0, g_dbg_coal_fail = 0;
static constexpr u64 g_widx_n = 0x1'0000'0000ull >> 12;

static constexpr u32 CP_NP = static_cast<u32>(RAM_SIZE >> 12);
static u8 *g_cp_state = nullptr;
static u8 *g_cp_writes = nullptr;
static std::vector<u32> *g_cp_alias = nullptr;
static volatile bool g_cp_flush = false;
static bool g_codeprot_en = false;
static u64 g_cp_protects = 0, g_cp_write_events = 0, g_cp_refused = 0;
static void cp_note_map(i32 slot, u32 base_idx, u32 page0, u32 count, u8 *dst);

static u32 g_win_gen = 0;
#if DC_HOSTMMU_DIAG
enum : u8 { FEV_FAULT = 1, FEV_TI, FEV_EVICT, FEV_SWITCH, FEV_UNMAP, FEV_SWITCH_EVICT };
struct forensic_ev { u64 seq; u32 tid; u8 type; u8 aux; u32 va; u32 slot; u32 gen; u64 rip; };
static forensic_ev g_fring[512];
static volatile long long g_fseq = 0;
static void fring_push(u8 type, u32 va, u32 slot, u32 gen, u64 rip = 0, u8 aux = 0) {
    u64 seq = static_cast<u64>(_InterlockedIncrement64(&g_fseq)) - 1;
    forensic_ev &event = g_fring[seq & 511];
    event.seq = seq;
    event.tid = GetCurrentThreadId();
    event.type = type;
    event.aux = aux;
    event.va = va;
    event.slot = slot;
    event.gen = gen;
    event.rip = rip;
}
#endif
static hm_stats g_hm{};
static inline u8 *win_of_slot(i32 slot) { return g_pool + static_cast<u64>(slot) * g_winsz; }
void hostmmu_stats(hm_stats &out) { out = g_hm; }

#if DC_MMU_PROF
extern "C" unsigned long long __rdtsc(void);
static unsigned long long g_mmup_map, g_mmup_unmap, g_mmup_veh, g_mmup_reval, g_mmup_t0;
static unsigned long long g_mmup_map_n, g_mmup_unmap_n;
struct mmup_scope { unsigned long long *a, t0; explicit mmup_scope(unsigned long long *x) : a(x), t0(__rdtsc()) {} ~mmup_scope() { *a += __rdtsc() - t0; } };
static void mmuprof_dump() {
    unsigned long long span = __rdtsc() - g_mmup_t0;
    if (!span) return;
    auto p = [&](unsigned long long v) { return 100.0 * static_cast<f64>(v) / static_cast<f64>(span); };
    fprintf(stderr, "[mmu-prof] of wall: MapView %.2f%% (%llu calls) UnmapView %.2f%% (%llu calls) VEH-total %.2f%% TI-reval %.2f%%\n",
            p(g_mmup_map), g_mmup_map_n, p(g_mmup_unmap), g_mmup_unmap_n, p(g_mmup_veh), p(g_mmup_reval));
}

static struct mmup_init_t {
    mmup_init_t() {
        g_mmup_t0 = __rdtsc();
        atexit(mmuprof_dump);
    }
} g_mmup_init;
#endif

static constexpr u64 ram_shm_size() { return RAM_SIZE; }
static inline bool tbit(const u8 *bitmap, u64 bit) { return (bitmap[bit >> 3] >> (bit & 7)) & 1; }
static inline void sbit(u8 *bitmap, u64 bit) { bitmap[bit >> 3] |= static_cast<u8>(1u << (bit & 7)); }
static inline void cbit(u8 *bitmap, u64 bit) { bitmap[bit >> 3] &= static_cast<u8>(~(1u << (bit & 7))); }

// UnmapViewOfFileEx, kernelbase, Win8+: needed for MEM_PRESERVE_PLACEHOLDER unmaps.
typedef BOOL(WINAPI *UnmapViewOfFileEx_fn)(PVOID, ULONG);
static UnmapViewOfFileEx_fn p_UnmapViewOfFileEx = nullptr;

static fault_result handle_mmu(u8 *addr, bool hw_write, fault_context *context);

static bool map_view_at(u8 *dst, u64 file_off, u64 bytes, DWORD prot);

static inline u64 slotbit(i32 slot, u64 idx) { return static_cast<u64>(slot) * g_widx_n + idx; }

static void unmap_view(i32 slot, u32 base_idx, u32 granules) {
    {
#if DC_MMU_PROF
        mmup_scope s(&g_mmup_unmap);
        g_mmup_unmap_n++;
#endif
        p_UnmapViewOfFileEx(win_of_slot(slot) + (static_cast<u64>(base_idx) << 12), MEM_PRESERVE_PLACEHOLDER);
    }
    for (u32 g = 0; g < granules; g++) cbit(g_wmapped, slotbit(slot, base_idx + g));
    g_hm.unmap_calls++;
}

static constexpr u32 MAX_VIEW_GRAN = 0x10000 >> 12;

static void drop_overlap(i32 slot, u32 base, u32 count) {
    auto &views = g_slot_views[slot];
    if (views.empty()) return;
    for (u32 g = 0; g < count;) {
        u32 idx = base + g;
        if (idx >= g_widx_n || !tbit(g_wmapped, slotbit(slot, idx))) {
            g++;
            continue;
        }
        u32 lo = idx >= (MAX_VIEW_GRAN - 1) ? idx - (MAX_VIEW_GRAN - 1) : 0;
        u32 found_base = 0, found_len = 0;
        for (u32 b = idx;; b--) {
            auto it = views.find(b);
            if (it != views.end() && b + view_len(it->second) > idx) {
                found_base = b;
                found_len = view_len(it->second);
                break;
            }
            if (b == lo) break;
        }
        if (found_len) {
            unmap_view(slot, found_base, found_len);
            views.erase(found_base);
            g = (found_base + found_len) - base;
        } else {
            cbit(g_wmapped, slotbit(slot, idx));
            g++;
        }
    }
}

static bool map_run(i32 slot, u32 base_idx, u64 base_gran, u32 count, DWORD prot) {
    u8 *dst = win_of_slot(slot) + (static_cast<u64>(base_idx) << 12);
    const SIZE_T size = static_cast<SIZE_T>(count) << 12;
    drop_overlap(slot, base_idx, count); // Fails, 487, if it is already exactly count pages.
    VirtualFree(dst, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
    if (!map_view_at(dst, base_gran << 12, size, prot)) {
        g_dbg_coal_retry++;
        VirtualFree(dst, size, MEM_RELEASE | MEM_COALESCE_PLACEHOLDERS);
        VirtualFree(dst, size, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        if (!map_view_at(dst, base_gran << 12, size, prot)) {
            g_dbg_coal_fail++;
            return false;
        }
    }
    for (u32 g = 0; g < count; g++) sbit(g_wmapped, slotbit(slot, base_idx + g));
    g_slot_views[slot][base_idx] = (static_cast<u64>(base_gran) << 32) | count;
    g_hm.mmap_calls++;
    g_hm.mapped_granules += count;
    if (g_codeprot_en) cp_note_map(slot, base_idx, static_cast<u32>(base_gran), count, dst);
    return true;
}

static void map_run_safe(i32 slot, u32 base_idx, u64 base_gran, u32 count, DWORD prot) {
    for (u32 c = 0; c < count; c += MAX_VIEW_GRAN) {
        u32 chunk = (count - c) > MAX_VIEW_GRAN ? MAX_VIEW_GRAN : (count - c);
        if (map_run(slot, base_idx + c, base_gran + c, chunk, prot)) continue;
        if (chunk > 1)
            for (u32 g = 0; g < chunk; g++) map_run(slot, base_idx + c + g, base_gran + c + g, 1, prot);
    }
}

static void evict_slot(i32 slot) {
    auto &views = g_slot_views[slot];
#if DC_HOSTMMU_DIAG
    fring_push(FEV_EVICT, static_cast<u32>(views.size()), static_cast<u32>(slot), g_win_gen);
#endif
    for (auto &kv : views) unmap_view(slot, kv.first, view_len(kv.second));
    views.clear();
}

static bool cp_alias_live(i32 slot, u32 idx, u32 page) {
    if (idx >= g_widx_n || !tbit(g_wmapped, slotbit(slot, idx))) return false;
    auto &views = g_slot_views[slot];
    u32 lo = idx >= (MAX_VIEW_GRAN - 1) ? idx - (MAX_VIEW_GRAN - 1) : 0;
    for (u32 b = idx;; b--) {
        auto it = views.find(b);
        if (it != views.end() && b + view_len(it->second) > idx) return view_pa0(it->second) + (idx - b) == page;
        if (b == lo) return false;
    }
}

static void cp_compact(u32 page) {
    auto &aliases = g_cp_alias[page];
    std::sort(aliases.begin(), aliases.end());
    aliases.erase(std::unique(aliases.begin(), aliases.end()), aliases.end());
    size_t kept = 0;
    for (u32 a : aliases) if (cp_alias_live(static_cast<i32>(a >> 20), a & 0xF'FFFFu, page)) aliases[kept++] = a;
    aliases.resize(kept);
}

static void cp_note_map(i32 slot, u32 base_idx, u32 page0, u32 count, u8 *dst) {
    for (u32 g = 0; g < count && page0 + g < CP_NP; g++) {
        const u32 page = page0 + g;
        auto &aliases = g_cp_alias[page];
        aliases.push_back((static_cast<u32>(slot) << 20) | (base_idx + g));
        if (aliases.size() >= 32 && (aliases.size() & 31) == 0) cp_compact(page);
        if (g_cp_state[page] == 1) {
            DWORD old;
            VirtualProtect(dst + (static_cast<u64>(g) << 12), 4096, PAGE_READONLY, &old);
        }
    }
}

void set_codeprot(bool enabled) { g_codeprot_en = enabled && g_cp_state; }

u8 codeprot_protect(u32 off, u32 span) {
    if (!g_codeprot_en || !g_ram_shm) return 0;
    const u32 ram_offset = off & 0x00FF'FFFFu;
    const u32 first_page = ram_offset >> 12, last_page = (ram_offset + (span ? span - 1 : 0)) >> 12;
    if (last_page >= CP_NP) return 0;
    for (u32 p = first_page; p <= last_page; p++) if (g_cp_writes[p] >= 2) {
        g_cp_refused++;
        return 0;
    }
    for (u32 p = first_page; p <= last_page; p++) {
        if (g_cp_state[p] == 1) continue;
        g_cp_state[p] = 1;
        g_cp_protects++;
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
    const u32 page = (off & 0x00FF'FFFFu) >> 12;
    if (g_cp_state[page] != 1) return false;
    g_cp_state[page] = 2;
    if (g_cp_writes[page] < 255) g_cp_writes[page]++;
    g_cp_write_events++;
    DWORD old;
    VirtualProtect(g_ram_shm + (static_cast<u64>(page) << 12), 4096, PAGE_READWRITE, &old);
    g_cp_flush = true;
    return true;
}

bool codeprot_take_flush() {
    if (!g_cp_flush) return false;
    g_cp_flush = false;
    return true;
}

// VirtualAlloc2 / MapViewOfFile3 live in kernelbase.dll, Win10+.
typedef PVOID(WINAPI *VirtualAlloc2_fn)(HANDLE, PVOID, SIZE_T, ULONG, ULONG, PVOID, ULONG);
typedef PVOID(WINAPI *MapViewOfFile3_fn)(HANDLE, HANDLE, PVOID, ULONG64, SIZE_T, ULONG, ULONG, PVOID, ULONG);
static VirtualAlloc2_fn p_VirtualAlloc2 = nullptr;
static MapViewOfFile3_fn p_MapViewOfFile3 = nullptr;
static bool resolve_apis() {
    if (p_VirtualAlloc2 && p_MapViewOfFile3) return true;
    HMODULE kernelbase = GetModuleHandleW(L"kernelbase.dll");
    if (!kernelbase) kernelbase = LoadLibraryW(L"kernelbase.dll");
    if (!kernelbase) return false;
    p_VirtualAlloc2 = reinterpret_cast<VirtualAlloc2_fn>(reinterpret_cast<void *>(GetProcAddress(kernelbase, "VirtualAlloc2")));
    p_MapViewOfFile3 = reinterpret_cast<MapViewOfFile3_fn>(reinterpret_cast<void *>(GetProcAddress(kernelbase, "MapViewOfFile3")));
    p_UnmapViewOfFileEx = reinterpret_cast<UnmapViewOfFileEx_fn>(reinterpret_cast<void *>(GetProcAddress(kernelbase, "UnmapViewOfFileEx")));
    return p_VirtualAlloc2 && p_MapViewOfFile3;
}

static bool map_view_at(u8 *dst, u64 file_off, u64 bytes, DWORD prot) {
#if DC_MMU_PROF
    mmup_scope s(&g_mmup_map);
    g_mmup_map_n++;
#endif
    if (!p_MapViewOfFile3(g_mmu_section, GetCurrentProcess(), dst, file_off, static_cast<SIZE_T>(bytes),
                          MEM_REPLACE_PLACEHOLDER, prot, nullptr, 0)) {
        g_hm.true_bails++;
#if DC_HOSTMMU_DIAG
        {
            static u64 failures = 0;
            if (failures++ < 12)
            fprintf(stderr, "[hmmap] FAIL err=%lu dst=%p foff=%llx bytes=%llx prot=%lx\n",
                    GetLastError(), (void *)dst, (unsigned long long)file_off, (unsigned long long)bytes, prot);
        }
#endif
        return false;
    }
    return true;
}

static inline u64 get_pc(const fault_context *context) { return context->pc; }
static inline void set_pc(fault_context *context, u64 value) { context->pc = value; }
static inline u64 get_reg(const fault_context *context, u32 reg) { return context->gpr[reg & 15]; }
static inline void set_reg(fault_context *context, u32 reg, u64 value) { context->gpr[reg & 15] = value; }

#include "x86_fault_decode.inc"

static u32 g_hpsz = 0, g_bake_np = 0;
static u8 *g_bake_state = nullptr;
static volatile bool g_bake_flush = false;
static bool g_bake_enabled = true;
static void bake_vprotect_page(u32 host_page, DWORD prot) {
    u32 base = host_page * g_hpsz;
    DWORD old;
    for (u32 r : REGION_BASES) for (u32 m : RAM_MIRRORS) VirtualProtect(g_base + r + m + base, g_hpsz, prot, &old);
}

u8 bake_page_state(u32 off) { return (g_base && g_bake_state && g_bake_enabled) ? g_bake_state[(off & 0x00FF'FFFF) / g_hpsz] : 2; }

void bake_protect(u32 off) {
    if (!g_base || !g_bake_state) return;
    u32 host_page = (off & 0x00FF'FFFF) / g_hpsz;
    if (g_bake_state[host_page] != 0) return;
    g_bake_state[host_page] = 1;
    bake_vprotect_page(host_page, PAGE_READONLY);
}

bool bake_take_flush() {
    if (!g_bake_flush) return false;
    g_bake_flush = false;
    return true;
}

void bake_reset() {
    if (!g_bake_state) return;
    for (u32 hp = 0; hp < g_bake_np; hp++) if (g_bake_state[hp] == 1) bake_vprotect_page(hp, PAGE_READWRITE);
    memset(g_bake_state, 0, g_bake_np);
    g_bake_flush = false;
}

void bake_set_enabled(bool enabled) {
    if (enabled == g_bake_enabled) return;
    g_bake_enabled = enabled;
    if (!enabled) bake_reset();
}

static bool bake_on_write_fault(u8 *addr) {
    if (!g_bake_state) return false;
    if (addr < g_base || addr >= g_base + FASTMEM_SIZE) return false;
    u32 phys_offset = static_cast<u32>(addr - g_base) & 0x1FFF'FFFF;
    if (phys_offset - 0x0C00'0000u >= 0x0400'0000u) return false; // not in the 64MB RAM-mirror region
    u32 host_page = (phys_offset & 0x00FF'FFFF) / g_hpsz;
    if (g_bake_state[host_page] != 1) return false;
    bake_vprotect_page(host_page, PAGE_READWRITE);
    g_bake_state[host_page] = 2;
    g_bake_flush = true;
    return true;
}

static fault_result handle_fault(u8 *addr, fault_context *context) {
    if (!g_base || addr < g_base || addr >= g_base + FASTMEM_SIZE) return fault_result::not_ours;
    bool is_write;
    u8 sz;
    u64 store_value = 0;
    u32 insn_length, load_reg;
    u8 load_kind;
    if (!decode_access(context, is_write, sz, store_value, insn_length, load_reg, load_kind)) return fault_result::not_ours;
    u32 va = static_cast<u32>(addr - g_base);
    g_core->note_fastmem_fault();
    if (load_kind == 100) {
        fused_access fused;
        if (!decode_fused(reinterpret_cast<const u8 *>(get_pc(context)), fused) || fused.sz == 8) return fault_result::not_ours;
        u64 result = 0, flags = 0;
        bool writes = false;
        run_fused(fused, g_core->jit_bus_read(va, fused.sz), get_reg(context, fused.src), context->flags, result, writes, flags);
        if (writes && fused.to_reg) set_reg(context, fused.src, fused_reg_result(fused, get_reg(context, fused.src), result));
        else if (writes) g_core->jit_bus_write(va, fused.sz, result);
        context->flags = flags;
        set_pc(context, get_pc(context) + fused.len);
        return fault_result::resume;
    }
    if (is_write) g_core->jit_bus_write(va, sz, store_value);
    else complete_load(context, load_reg, load_kind, g_core->jit_bus_read(va, sz));
    set_pc(context, get_pc(context) + insn_length);
    return fault_result::resume;
}

static void crash_report(const char *where, u8 *addr, bool is_write, const fault_context *context) {
    static u64 reports = 0;
    if (reports++ >= 8) return;
    const char *region = "other";
    if (g_pool && addr >= g_pool && addr < g_pool + static_cast<u64>(MMU_ASID_SLOTS) * g_winsz) {
        i32 slot = static_cast<i32>((addr - g_pool) / g_winsz);
        u64 window_offset = (addr - g_pool) - static_cast<u64>(slot) * g_winsz;
        u32 va = static_cast<u32>(window_offset);
        fprintf(stderr, "[CRASH] %s window addr=%p slot=%d va=%08x wr=%d rip=%p\n",
                where, (void *)addr, slot, va, is_write, (void *)get_pc(context));
        return;
    }
    u64 rip = get_pc(context);
    u8 *module_base = reinterpret_cast<u8 *>(GetModuleHandleW(nullptr));
    if (g_ram_shm && addr >= g_ram_shm && addr < g_ram_shm + ram_shm_size()) region = "ram_shm";
    else if (g_base && addr >= g_base && addr < g_base + FASTMEM_SIZE) region = "nonmmu-fastmem";
    MEMORY_BASIC_INFORMATION addr_info{};
    SIZE_T query_bytes = VirtualQuery(addr, &addr_info, sizeof addr_info);
    const char *state = !query_bytes ? "query-fail" : addr_info.State == MEM_COMMIT ? "COMMIT" : addr_info.State == MEM_RESERVE                                            ? "RESERVE" : "FREE";
    MEMORY_BASIC_INFORMATION shm_info{};
    VirtualQuery(g_ram_shm, &shm_info, sizeof shm_info);
    const char *shm_state = shm_info.State == MEM_COMMIT ? "COMMIT" : shm_info.State == MEM_RESERVE ? "RESERVE" : "FREE";
    void *core_ram_base = g_core ? g_core->ram_base : nullptr;
    fprintf(stderr, "[CRASH] %s addr=%p (shm+%lld) region=%s wr=%d rip=%p rva=%llx | vq:%s prot=%lx base=%p rgn=%llx | g_ram_shm=%p vq:%s rgn=%llx | core.ram_base=%p\n",
            where, (void *)addr, g_ram_shm ? (long long)(addr - g_ram_shm) : -1LL, region, is_write, (void *)rip,
            (unsigned long long)(rip - reinterpret_cast<u64>(module_base)), state, addr_info.Protect,
            addr_info.AllocationBase, (unsigned long long)addr_info.RegionSize,
            (void *)g_ram_shm, shm_state, (unsigned long long)shm_info.RegionSize, core_ram_base);
    const u8 *insn_bytes = reinterpret_cast<const u8 *>(rip);
    fprintf(stderr, "[CRASH] instruction bytes: %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x\n",
            insn_bytes[0], insn_bytes[1], insn_bytes[2], insn_bytes[3], insn_bytes[4], insn_bytes[5], insn_bytes[6], insn_bytes[7], insn_bytes[8], insn_bytes[9]);
}

static bool in_pool(const u8 *addr) {
    return g_pool && addr >= g_pool && addr < g_pool + static_cast<u64>(MMU_ASID_SLOTS) * g_winsz;
}

// The Dreamcast's handler for a fault in its window or MMU pool (services.h's fault_handler).
static fault_result handle_window_fault(void *, u64 address, fault_access access, fault_context &context) {
    u8 *addr = reinterpret_cast<u8 *>(address);
    const bool is_write = access == fault_access::write;
    if (in_pool(addr)) return handle_mmu(addr, is_write, &context);
    if (is_write && g_ram_shm && addr >= g_ram_shm && addr < g_ram_shm + ram_shm_size()
        && codeprot_write(static_cast<u32>(addr - g_ram_shm))) return fault_result::retry;
    if (is_write && bake_on_write_fault(addr)) return fault_result::retry;
    return handle_fault(addr, &context);
}

// The process host's entry: the exception's context as the host's fault_context, and back.
static LONG WINAPI veh(EXCEPTION_POINTERS *exception_info) {
    const EXCEPTION_RECORD *record = exception_info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
#if DC_MMU_PROF
    mmup_scope s(&g_mmup_veh);
#endif
    u8 *addr = reinterpret_cast<u8 *>(record->ExceptionInformation[1]); // faulting VA
    const fault_access access = host_memory::process_context::access(*record);
    fault_context context{};
    host_memory::process_context::load(*exception_info->ContextRecord, context);
    const fault_result result = handle_window_fault(nullptr, reinterpret_cast<u64>(addr), access, context);
    if (result == fault_result::resume) host_memory::process_context::store(context, *exception_info->ContextRecord);
    if (result != fault_result::not_ours) return EXCEPTION_CONTINUE_EXECUTION;
    crash_report(in_pool(addr) ? "window-unhandled" : "outside-regions", addr, access == fault_access::write, &context);
    return EXCEPTION_CONTINUE_SEARCH;
}

u8 *setup(SH4::core *sh4, void *cur_ram, u8 **ram_out) {
    if (g_base) {
        if (g_core && g_core != sh4) {
            fprintf(stderr, "[fastmem] refused: another SH4 core owns the fastmem region (one per process); this core runs without fastmem\n");
            return nullptr;
        }
        *ram_out = g_base + 0x0C00'0000;
        return g_base;
    }
    if (!resolve_apis()) {
        fprintf(stderr, "[fastmem] VirtualAlloc2/MapViewOfFile3 unavailable (need Windows 10+); running without fastmem\n");
        return nullptr;
    }
    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                    static_cast<DWORD>(RAM_SIZE >> 32), static_cast<DWORD>(RAM_SIZE & 0xFFFF'FFFFu), nullptr);
    if (!section) {
        fprintf(stderr, "[fastmem] CreateFileMapping failed (%lu)\n", GetLastError());
        return nullptr;
    }

    u8 *base = static_cast<u8 *>(p_VirtualAlloc2(nullptr, nullptr, FASTMEM_SIZE,
                                                 MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    if (!base) {
        fprintf(stderr, "[fastmem] VirtualAlloc2 reserve failed (%lu)\n", GetLastError());
        CloseHandle(section);
        return nullptr;
    }

    i32 mapped = 0;
    for (u32 rb : REGION_BASES) for (u32 m : RAM_MIRRORS) {
        u8 *at = base + rb + m;
        if (!VirtualFree(at, RAM_SIZE, MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER)) {
            fprintf(stderr, "[fastmem] split placeholder @%p failed (%lu)\n", static_cast<void *>(at), GetLastError());
            goto fail;
        }
        if (!p_MapViewOfFile3(section, GetCurrentProcess(), at, 0, RAM_SIZE, MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)) {
            fprintf(stderr, "[fastmem] MapViewOfFile3 @%p failed (%lu)\n", static_cast<void *>(at), GetLastError());
            goto fail;
        }
        mapped++;
    }

    {
        u8 *ram = base + 0x0C00'0000;
        memcpy(ram, cur_ram, RAM_SIZE);
        {
            volatile u8 sink = 0;
            for (u32 rb : REGION_BASES) for (u32 m : RAM_MIRRORS) {
                u8 *mirror = base + rb + m;
                for (u64 off = 0; off < RAM_SIZE; off += 4096) sink = static_cast<u8>(sink + mirror[off]);
            }
            (void)sink;
        }
        g_base = base;
        g_core = sh4;
        g_section = section;
        {
            SYSTEM_INFO sys_info;
            GetSystemInfo(&sys_info);
            g_hpsz = sys_info.dwPageSize; // 4KB on Win x64
            g_bake_np = static_cast<u32>(RAM_SIZE) / g_hpsz;
            g_bake_state = static_cast<u8 *>(calloc(g_bake_np, 1));
        }
        g_veh = AddVectoredExceptionHandler(1 /*call first*/, veh);
        if (!g_veh) {
            fprintf(stderr, "[fastmem] AddVectoredExceptionHandler failed\n");
            g_base = nullptr;
            g_core = nullptr;
            g_section = nullptr;
            goto fail;
        }
        fprintf(stderr, "[fastmem] hardware fastmem up (Windows): region %p (4GB full-VA, linear), RAM mapped at 28 aliases\n", static_cast<void *>(base));
        *ram_out = ram;
        return base;
    }

fail:
    for (i32 i = 0; i < mapped; i++) {
        u32 region_base = REGION_BASES[i / 4];
        u32 mirror_base = RAM_MIRRORS[i % 4];
        UnmapViewOfFile(base + region_base + mirror_base);
    }
    VirtualFree(base, 0, MEM_RELEASE);
    CloseHandle(section);
    return nullptr;
}

void teardown(u8 *base) {
    if (!base || base != g_base) return;
    if (!g_pool) {
        if (g_veh) {
            RemoveVectoredExceptionHandler(g_veh);
            g_veh = nullptr;
        }
        g_core = nullptr;
    }
    if (g_bake_state) {
        free(g_bake_state);
        g_bake_state = nullptr;
    }
    for (u32 rb : REGION_BASES) for (u32 m : RAM_MIRRORS) UnmapViewOfFile(base + rb + m);
    VirtualFree(base, 0, MEM_RELEASE);
    if (g_section) {
        CloseHandle(g_section);
        g_section = nullptr;
    }
    g_base = nullptr;
}

void mmu_map_page(u32 va, u32 pa, u8 pr, u32 pgbytes) {
    if (!g_pool) return;
    const DWORD base_prot = (pr & 2) ? PAGE_READWRITE : PAGE_READONLY;
    if (!pgbytes || ((va | pa | pgbytes) & 0xFFFu) || static_cast<u64>(va) + pgbytes > g_winsz) std::abort();
    for (u32 off = 0; off < pgbytes;) {
        u32 ram_offset = (pa + off) & 0x00FF'FFFFu;
        u32 len = std::min(pgbytes - off, static_cast<u32>(RAM_SIZE) - ram_offset);
        map_run_safe(g_cur_slot, (va + off) >> 12, ram_offset >> 12, len >> 12, base_prot);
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
    static const char *type_names[] = {"?", "FAULT", "TI", "EVICT", "SWITCH", "UNMAP", "SW-EVICT"};
    for (u64 s = start; s < end; s++) {
        forensic_ev &event = g_fring[s & 511];
        if (event.seq != s) continue;
        const char *where = event.rip ? ((event.rip >= img_lo && event.rip < img_hi) ? "Ccode" : "JITnat") : "-";
        fprintf(stderr, "  #%-7llu tid=%-6u %-8s va=%08x slot=%u gen=%u aux=%u rip=%s\n",
                (unsigned long long)event.seq, event.tid, type_names[event.type], event.va, event.slot, event.gen, event.aux, where);
    }
    fflush(stderr);
}
#endif

static u32 g_slot_gen[MMU_ASID_SLOTS];
static bool g_ti_lazy_opt = false;
void set_ti_lazy(bool enabled) { g_ti_lazy_opt = enabled; }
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
            auto &views = g_slot_views[g_cur_slot];
            static std::vector<u32> stale;
            stale.clear();
#if DC_HOSTMMU_DIAG
            static u64 checked = 0, kept = 0, evicted = 0;
#endif
            for (auto &kv : views) {
                u32 idx = kv.first, count = view_len(kv.second), pa0 = view_pa0(kv.second);
                u32 va0 = idx << 12;
                if (va0 & 0x8000'0000u) continue; // P1/P2 identity: translation cannot change
#if DC_HOSTMMU_DIAG
                checked++;
#endif
                bool ok = true;
                for (u32 g = 0; g < count && ok; g++) {
                    u32 pa_granule = 0, ptel = 0;
                    ok = g_core->wince_walk_pa(va0 + (g << 12), pa_granule, &ptel)
                        && (ptel & ((1u << 7) | (1u << 4))) && !(pa_granule & 3u)
                        && ((((pa_granule >> 2) ^ (pa0 + g)) & 0xFFFu) == 0);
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
                auto it = views.find(idx);
                unmap_view(g_cur_slot, idx, view_len(it->second));
                views.erase(it);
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
    i32 signed_asid = static_cast<i32>(asid);
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++)
        if (g_slot_asid[s] == signed_asid) {
            if (g_slot_gen[s] != g_win_gen && s != g_cur_slot) {
#if DC_HOSTMMU_DIAG
                fring_push(FEV_SWITCH_EVICT, asid, static_cast<u32>(s), g_win_gen);
#endif
                evict_slot(s);
                g_slot_gen[s] = g_win_gen;
            }
#if DC_HOSTMMU_DIAG
            else fring_push(FEV_SWITCH, asid, static_cast<u32>(s), g_win_gen);
#endif
            g_cur_slot = s;
            return win_of_slot(s);
        }
    g_hm.asid_switches++;
    i32 slot = -1;
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) if (g_slot_asid[s] < 0) {
        slot = s;
        break;
    }
    if (slot < 0) {
        slot = static_cast<i32>(g_slot_rr++ % MMU_ASID_SLOTS);
        g_hm.asid_evicts++;
        evict_slot(slot);
    }
    g_slot_asid[slot] = signed_asid;
    g_cur_slot = slot;
    g_slot_gen[slot] = g_win_gen;
    return win_of_slot(slot);
}

static fault_result handle_mmu(u8 *addr, bool hw_write, fault_context *context) {
    u64 pool_offset = static_cast<u64>(addr - g_pool);
    i32 slot = static_cast<i32>(pool_offset / g_winsz);
    u64 window_offset = pool_offset - static_cast<u64>(slot) * g_winsz;
    u32 va = static_cast<u32>(window_offset);
    bool is_write;
    u8 sz;
    u64 val = 0;
    u32 insn_length = 0, load_reg = 0;
    u8 load_kind;
    bool decoded = decode_access(context, is_write, sz, val, insn_length, load_reg, load_kind);
    if (!decoded) {
        is_write = hw_write;
        sz = 4;
        load_kind = 100;
        g_hm.decode_fallbacks++;
    }
    i32 outcome = g_core->jit_mmu_fault(va, sz, is_write, val);
#if DC_HOSTMMU_DIAG
    fring_push(FEV_FAULT, va, static_cast<u32>(slot), g_win_gen,
               context->pc, static_cast<u8>((outcome & 3) | (is_write ? 4 : 0)));
#endif
    switch (outcome & 3) {
        case 0: g_hm.map_faults++; break;
        case 1: g_hm.mmio_faults++; break;
        case 2: g_hm.true_bails++; break;
        default: g_hm.chain_faults++; break;
    }
#if DC_HOSTMMU_DIAG
    {
        static u64 fault_count = 0;
        static u32 last_va = 0;
        static u64 same = 0;
        static u64 lowfaults = 0;
        if (va == last_va) same++;
        else same = 0;
        last_va = va;
        bool low = va < 0x8000'0000u;
        if (low) lowfaults++;
        if ((fault_count++ & 0x7F) == 0 || same == 3000 || (low && lowfaults <= 40))
            fprintf(stderr, "[hmflt] #%llu va=%08x r=%d wr=%d sz=%u same=%llu low=%llu (map=%llu bail=%llu mmio=%llu)\n",
                    (unsigned long long)fault_count, va, outcome, is_write, sz, (unsigned long long)same, (unsigned long long)lowfaults,
                    (unsigned long long)g_hm.map_faults, (unsigned long long)g_hm.true_bails, (unsigned long long)g_hm.mmio_faults);
    }
#endif
    if (outcome == 3) return fault_result::not_ours;
    if (outcome == 0) return fault_result::retry;
    if (outcome == 1 && load_kind != 100) {
        g_core->note_fastmem_fault();
        if (!is_write) complete_load(context, load_reg, load_kind, val);
        set_pc(context, get_pc(context) + insn_length);
        return fault_result::resume;
    }
#if SH4_CI_WIN_OK
    if (!g_core->in_native) SH4_CI_LONGJMP(g_core->ci_jmp);
#endif
    set_pc(context, reinterpret_cast<u64>(g_core->mmu_bail_target));
    return fault_result::resume;
}

u8 *setup_mmu(SH4::core *sh4, void *cur_ram, u8 **ram_out, u8 **win_out) {
    if (g_pool) {
        *ram_out = g_ram_shm;
        *win_out = g_pool;
        return g_pool;
    }
    if (!resolve_apis() || !p_UnmapViewOfFileEx) {
        fprintf(stderr, "[hostmmu] VirtualAlloc2/MapViewOfFile3/UnmapViewOfFileEx unavailable; staying on software MMU\n");
        *ram_out = nullptr;
        *win_out = nullptr;
        return nullptr;
    }
    SYSTEM_INFO sys_info;
    GetSystemInfo(&sys_info);
    if (!g_hpsz) g_hpsz = sys_info.dwPageSize; // 4KB on win x64
    if (g_hpsz != 4096) {
        fprintf(stderr, "[hostmmu] flat windows require 4KB host pages; using software MMU\n");
        return nullptr;
    }
    const u64 shm_bytes = RAM_SIZE;

    HANDLE section = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE,
                                    static_cast<DWORD>(shm_bytes >> 32), static_cast<DWORD>(shm_bytes & 0xFFFF'FFFFu), nullptr);
    if (!section) {
        fprintf(stderr, "[hostmmu] CreateFileMapping failed (%lu)\n", GetLastError());
        return nullptr;
    }
    u8 *shm = static_cast<u8 *>(MapViewOfFile(section, FILE_MAP_ALL_ACCESS, 0, 0, static_cast<SIZE_T>(shm_bytes)));
    if (!shm) {
        fprintf(stderr, "[hostmmu] base MapViewOfFile failed (%lu)\n", GetLastError());
        CloseHandle(section);
        return nullptr;
    }
    memcpy(shm, cur_ram, RAM_SIZE);

    const u64 pool_bytes = static_cast<u64>(MMU_ASID_SLOTS) * g_winsz;
    u8 *pool = static_cast<u8 *>(p_VirtualAlloc2(nullptr, nullptr, static_cast<SIZE_T>(pool_bytes),
                                 MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    if (!pool) {
        fprintf(stderr, "[hostmmu] reserve window pool failed (%lu)\n", GetLastError());
        UnmapViewOfFile(shm);
        CloseHandle(section);
        return nullptr;
    }

    g_pool = pool;
    g_ram_shm = shm;
    g_mmu_section = section;
    g_core = sh4;
    g_wmapped = static_cast<u8 *>(calloc((static_cast<u64>(MMU_ASID_SLOTS) * g_widx_n) >> 3, 1));
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) {
        g_slot_asid[s] = -1;
        g_slot_views[s].clear();
        g_slot_views[s].reserve(1u << 12);
    }
    g_slot_asid[0] = static_cast<i32>(sh4->regs.PTEH.asid);
    g_cur_slot = 0;
    g_slot_rr = 0;
    g_cp_state = static_cast<u8 *>(calloc(CP_NP, 1));
    g_cp_writes = static_cast<u8 *>(calloc(CP_NP, 1));
    g_cp_alias = new std::vector<u32>[CP_NP];
    g_cp_flush = false;
    g_codeprot_en = false;
    if (!g_veh) g_veh = AddVectoredExceptionHandler(1, veh);
    fprintf(stderr, "[hostmmu] host-MMU flat up (Windows): %d ASID windows @%p (%lluGB each, 4KB pages), RAM %.0fMB\n",
            MMU_ASID_SLOTS, static_cast<void *>(pool), static_cast<unsigned long long>(g_winsz >> 30), static_cast<f64>(shm_bytes) / 1048576.0);
    *ram_out = shm;
    *win_out = pool;
    return pool;
}

void teardown_mmu() {
    if (!g_pool) return;
    fprintf(stderr, "[hostmmu] coalesce-retries=%llu hard-fails=%llu\n",
            (unsigned long long)g_dbg_coal_retry, (unsigned long long)g_dbg_coal_fail);
    if (g_codeprot_en) fprintf(stderr, "[codeprot] protected-pages=%llu write-events=%llu refused-blocks=%llu\n",
            (unsigned long long)g_cp_protects, (unsigned long long)g_cp_write_events, (unsigned long long)g_cp_refused);
    g_codeprot_en = false;
    for (i32 s = 0; s < MMU_ASID_SLOTS; s++) {
        evict_slot(s);
        g_slot_asid[s] = -1;
    }
    VirtualFree(g_pool, 0, MEM_RELEASE);
    if (g_ram_shm) UnmapViewOfFile(g_ram_shm);
    if (g_mmu_section) CloseHandle(g_mmu_section);
    if (g_wmapped) {
        free(g_wmapped);
        g_wmapped = nullptr;
    }
    free(g_cp_state);
    g_cp_state = nullptr;
    free(g_cp_writes);
    g_cp_writes = nullptr;
    delete[] g_cp_alias;
    g_cp_alias = nullptr;
    g_pool = nullptr;
    g_ram_shm = nullptr;
    g_mmu_section = nullptr;
}



}

namespace SH4 {
void *sh4_low_chunk_alloc(size_t bytes) {
    if (!dc_fastmem::resolve_apis()) return nullptr; // VirtualAlloc2 (kernelbase, Win10+)
    MEM_ADDRESS_REQUIREMENTS requirements{};
    requirements.HighestEndingAddress = reinterpret_cast<PVOID>(static_cast<uintptr_t>(0x7FFF'FFFFu));
    MEM_EXTENDED_PARAMETER extended_param{};
    extended_param.Type = MemExtendedParameterAddressRequirements;
    extended_param.Pointer = &requirements;
    void *chunk = dc_fastmem::p_VirtualAlloc2(GetCurrentProcess(), nullptr, bytes,
                                          MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE, &extended_param, 1);
    static u32 logged = 0;
    if (logged < 4) {
        logged++;
        fprintf(stderr, "[blkpool] low-VA chunk %p (%zu KB)%s\n", chunk, bytes >> 10, chunk ? "" : " FAILED -> heap fallback");
    }
    return chunk;
}

void sh4_low_chunk_free(void *chunk) { if (chunk) VirtualFree(chunk, 0, MEM_RELEASE); }
} // namespace SH4
#endif
