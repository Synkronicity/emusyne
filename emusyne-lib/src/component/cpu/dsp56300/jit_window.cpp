#include "jit.h"
#include "helpers/console_diagnostics.h"
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "helpers/test_env.h"

// X's three pages (0-0xbff), the GP's MIXBUF at 0xc00 and again at 0x1400; Y's: the GP's two, the
// EP's one, of which its 256 words are the start.
namespace DSP56300::JIT {
namespace {
window_backend backend;
std::vector<region *> code;
std::array<u64, 8> ranges{};
u32 range_count{};
bool any_window(u64 address) {
    for (u32 k = 0; k < range_count; ++k) if (address - ranges[k] < core::window_bytes) return true;
    return false;
}

bool fastmem_off() {
    const char *v = test_env("EMUSYNE_DSP_FASTMEM");
    return v && !std::strcmp(v, "0");
}

bool fastmem_fault_test(kind model) {
    const char *v = test_env("EMUSYNE_DSP_FASTMEM");
    if (!v) return false;
    return !std::strcmp(v, "fault") || !std::strcmp(v, model == kind::general ? "fault-gp" : "fault-ep");
}

bool inside(const core &dsp, u64 address) {
    for (const u8 *w : {dsp.window, dsp.window_unmapped})
        if (w && address - reinterpret_cast<u64>(w) < core::window_bytes) return true;
    return false;
}
}

void install_window_backend(const window_backend &b) { backend = b; }

static u8 *reserve_near(const core &dsp) {
    const i64 here = static_cast<i64>(reinterpret_cast<uintptr_t>(&dsp)) & ~static_cast<i64>(0xffff), step = static_cast<i64>(64) << 20, reach = (static_cast<i64>(1) << 31) - 2 * static_cast<i64>(core::window_bytes);
    for (i64 d = step; d < reach; d += step)
        for (const i64 at : {here - d - static_cast<i64>(core::window_bytes), here + d}) {
            if (at <= 0) continue;
            if (void *w = backend.reserve(core::window_bytes, reinterpret_cast<void *>(at))) return static_cast<u8 *>(w);
        }
    return static_cast<u8 *>(backend.reserve(core::window_bytes, nullptr));
}

bool window_ready(core &dsp) {
    if (dsp.window) return backend.resident && backend.resident();
    if (dsp.window_tried || !backend.resident || !backend.resident() || fastmem_off()) return false;
    dsp.window_tried = true;
    const auto page = [](const void *p) { return !(reinterpret_cast<uintptr_t>(p) & 4095); };
    if (!page(dsp.x.data()) || !page(dsp.y.data()) || !page(dsp.mix.data())) {
        std::fprintf(stderr, "[dsp-jit] the %s's memories are not page-aligned: no window\n", dsp.model == kind::general ? "GP" : "EP");
        return false;
    }
    u8 *const w = reserve_near(dsp);
    if (!w || w == reinterpret_cast<u8 *>(~uintptr_t{0})) return false;
    const u64 at = reinterpret_cast<u64>(w);
    const bool gp = dsp.model == kind::general;
    bool ok = backend.map(at, dsp.x.data(), 0x3000);
    if (gp) ok = ok && backend.map(at + 0x3000, dsp.mix.data(), 0x1000) && backend.map(at + 0x5000, dsp.mix.data(), 0x1000);
    ok = ok && backend.map(at + core::y_window, dsp.y.data(), gp ? 0x2000 : 0x1000);
    if (!ok) {
        std::fprintf(stderr, "[dsp-jit] the %s's window did not map: none\n", gp ? "GP" : "EP");
        return false;
    }
    if (fastmem_fault_test(dsp.model)) {
        u8 *const none = reserve_near(dsp);
        if (!none || none == reinterpret_cast<u8 *>(~uintptr_t{0})) return false;
        dsp.window_unmapped = none;
    }
    dsp.window = w;
    if (range_count < ranges.size()) ranges[range_count++] = at;
    if (dsp.window_unmapped && range_count < ranges.size()) ranges[range_count++] = reinterpret_cast<u64>(dsp.window_unmapped);
    if (console_diagnostics) std::fprintf(stderr, "[dsp-jit] %s: RAM through a window at %p (%+lld MB from the core)%s\n", gp ? "GP" : "EP", static_cast<void *>(w),
                 static_cast<long long>((static_cast<i64>(at) - static_cast<i64>(reinterpret_cast<uintptr_t>(&dsp))) / (static_cast<i64>(1) << 20)),
                 dsp.window_unmapped ? " (every unchecked access faults: EMUSYNE_DSP_FASTMEM=fault)" : "");
    return true;
}

void add_window_code(region &r) {
    if (r.points.empty()) return;
    code.push_back(&r);
}

void remove_window_code(region &r) {
    code.erase(std::remove(code.begin(), code.end(), &r), code.end());
}

region::~region() { if (!points.empty()) remove_window_code(*this); }

bool handle_window_fault(u64 address, const u64 *gpr, u64 &pc) {
    if (!any_window(address)) return false;
    for (region *r : code) {
        if (pc - r->machine >= r->machine_bytes) continue;
        if (!r->dsp || !inside(*r->dsp, address)) return false;
        const u32 offset = static_cast<u32>(pc - r->machine);
        const auto it = std::lower_bound(r->points.begin(), r->points.end(), offset,
                                       [](const fault_point &p, u32 o) { return p.offset < o; });
        if (it == r->points.end() || it->offset != offset) return false;
        const fault_site &s = r->sites[it->site];
        const auto value = [&](const location &l) -> u64 {
            switch (l.kind) {
                case location::reg: return gpr[l.base];
                case location::stack32: { u32 v; std::memcpy(&v, reinterpret_cast<const void *>(gpr[l.base] + l.value), 4); return v; }
                case location::stack64: { u64 v; std::memcpy(&v, reinterpret_cast<const void *>(gpr[l.base] + l.value), 8); return v; }
                default: return l.value;
            }
        };
        core &dsp = *r->dsp;
        auto *const base = reinterpret_cast<u8 *>(&dsp);
        u32 flags_clear = 0, flags_set = 0;
        for (size_t k = 0; k < s.items.size(); ++k) {
            const auto &item = s.items[k];
            const u64 v = value(it->at[k]);
            switch (item.kind) {
                case fault_site::item::accumulator: { const u64 a = v & ((static_cast<u64>(1) << 56) - 1); std::memcpy(base + item.offset, &a, 8); break; }
                case fault_site::item::word: { const u32 w = static_cast<u32>(v); std::memcpy(base + item.offset, &w, 4); break; }
                case fault_site::item::eu: {
                    const i64 s = static_cast<i64>(v);
                    flags_clear |= 3u << 4;
                    flags_set |= static_cast<u32>(static_cast<u64>((s >> 1) + 1) > 1) << 5 | static_cast<u32>(((s ^ (s >> 1)) & 1) ^ 1) << 4;
                    break;
                }
                default: flags_clear |= 1u << item.bit; flags_set |= static_cast<u32>(v & 1) << item.bit; break;
            }
        }
        dsp.cpu.sr = (dsp.cpu.sr & ~flags_clear) | flags_set;
        const i64 left = static_cast<i64>(value(it->at[s.items.size()])) + s.left_adjust;
        dsp.cpu.instructions = static_cast<u64>(dsp.jit_base - left);
        dsp.cpu.pc = s.pc;
        dsp.jit_exit = static_cast<u32>(exit::interpret);
        dsp.jit_left = left;
        if (dsp.jit) ++dsp.jit->stats.window_faults;
        pc = r->landing;
        return true;
    }
    return false;
}
}
