#include "helpers/report_unmodelled.h"
#include "ppc.h"
#include <atomic>
#include <cstdio>
#include <cstdlib>

// The Cell-family PPE's software-loaded TLB, as the Xenon's boot code uses it. Register layouts are
// from CBE Registers v1.5 12.1.10-12.1.12 (IBM numbering: bit 0 is the most significant, so IBM bit
// n is bit 63 - n of the value):
//   TLB_Index (947): LVPN 16:18 (VPN 57:59), TI 52:59 (congruence class), TS 60:63 (ways, one-hot,
//                    1000 = way 0); writing it loads TLB_VPN and TLB_RPN from the entry it names.
//   TLB_VPN (948):   AVPN 15:56 (VA 15:56), L 61 (large page), V 63; writing it commits the entry.
//   TLB_RPN (949):   ARPN 22:50, LP 51 (large page size select; for a 4 KB page, RPN bit 51),
//                    AC 54, R 55, C 56, W 57, I 58, M 59, G 60, N 61, PP 62:63.
// A virtual address is VSID || the effective address's low 28 bits (Book III 4.4); the VSID is the
// SLB's, found by the effective address's top 36 bits (its ESID).
namespace PPC {

namespace {
constexpr u64 VSID_MASK = (1ull << 37) - 1; // VA 15:51
constexpr u64 RPN_ADDRESS = 0x3fffffff000ull; // RPN 22:51
constexpr u64 RPN_LP = 1ull << 12;
constexpr u64 RPN_R = 1ull << 8, RPN_W = 1ull << 6, RPN_M = 1ull << 4;
constexpr u64 VPN_L = 1ull << 2;
// slbmte's words (Book III Figure 32; the PPE's LP at RS 59, Handbook 4.2.5.1).
constexpr u64 SLB_V = 1ull << 27;
constexpr u64 SLB_KS = 1ull << 11, SLB_KP = 1ull << 10, SLB_N = 1ull << 9, SLB_L = 1ull << 8, SLB_LP = 1ull << 4;

// The congruence class the PPE's hash gives a virtual page (Handbook Figure 4-3).
u32 tlb_class(u64 vsid, u32 offset_page, u32 shift) {
    const u32 ea36 = (offset_page << shift) >> 24 & 0xf; // EA 36:39
    switch (shift) {
        case 24: return static_cast<u32>((vsid & 0xf) << 4) | ea36; // VA 48:55
        case 20: return offset_page & 0xff;                         // VA 52:59
        // 64 KB: (VA 52:55 ^ VA 56:59) || VA 60:63; 4 KB: (VA 52:55 ^ VA 60:63) || VA 64:67. Either
        // way the page number's last 8 bits, the upper nibble XORed with EA 36:39.
        default: return ((ea36 ^ (offset_page >> 4 & 0xf)) << 4) | (offset_page & 0xf);
    }
}
// The pseudo-LRU tree after `way` is used: its bits point away from it.
u8 lru_touch(u8 lru, u32 way) {
    switch (way) {
        case 0: return static_cast<u8>(lru | 1 | 2);          // to C/D, and to B
        case 1: return static_cast<u8>((lru | 1) & ~2);       // to C/D, and to A
        case 2: return static_cast<u8>((lru & ~1) | 4);       // to A/B, and to D
        default: return static_cast<u8>(lru & ~1 & ~4);       // to A/B, and to C
    }
}
// On by default (XBOX360_TLB_VICTIMS=0 turns it off): Dishonored's boat ran at a quarter of its
// speed without it (2026-12-09).
const bool victims_on = [] {
    const char *v = std::getenv("XBOX360_TLB_VICTIMS");
    return !v || *v != '0';
}();
// A writer of the shared TLB (tlb_commit, tlb_invalidate): the writers' lock, then the sequence made
// odd for the time of the write and even again after it, so a lookup on another host thread sees
// a whole entry or tries again.
struct tlb_writer {
    core_shared::tlb_sync_state &s;
    explicit tlb_writer(core_shared::tlb_sync_state &state) : s(state) {
        while (__atomic_exchange_n(&s.lock, 1u, __ATOMIC_ACQUIRE))
            while (__atomic_load_n(&s.lock, __ATOMIC_RELAXED)) {}
        __atomic_store_n(&s.sequence, s.sequence + 1, __ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_RELEASE);
    }
    ~tlb_writer() {
        __atomic_store_n(&s.sequence, s.sequence + 1, __ATOMIC_RELEASE);
        __atomic_store_n(&s.lock, 0u, __ATOMIC_RELEASE);
    }
    tlb_writer(const tlb_writer &) = delete;
    tlb_writer &operator=(const tlb_writer &) = delete;
};
} // namespace

// HID6[LB] (Handbook Table 4-3): bits 16:17 the size an L=1, LP=0 entry has, 18:19 an LP=1 one.
u32 core::large_page_shift(bool lp) {
    switch ((shared->hid[6] >> (lp ? 44 : 46)) & 3) {
        case 0: return 24;
        case 1: return 20;
        case 2: return 16;
        default:
            stop("a large TLB page whose HID6 size select is the reserved value (HID6 %016llx)",
                 static_cast<unsigned long long>(shared->hid[6]));
            return 24;
    }
}

tlb_event_counts tlb_counts;

void core::tlb_drop(u32 slot) {
    tlb_entry &e = shared->tlb[slot];
    if (!e.valid()) return;
    e.vpn &= ~1ull;
    const bool edge = e.vsid == 0 && shared->tlb_vsid0 == 1;
    shared->tlb_vsid0 -= e.vsid == 0;
    for (u32 i = 0; i < shared->tlb_valid_count; ++i)
        if (shared->tlb_valid[i] == slot) {
            shared->tlb_valid[i] = shared->tlb_valid[--shared->tlb_valid_count];
            break;
        }
    for (u32 &last : tlb_last)
        if (last == slot) last = ~0u;
    const u64 begin = static_cast<u64>(e.offset_page) << e.shift;
    tlb_changed({mapping_change::tlb_entry, e.vsid, begin, begin + (1ull << e.shift), edge});
}

void core::tlb_victim_drop(u32 cls, u32 i) {
    tlb_entry &e = shared->tlb_victim[cls][i];
    if (!e.valid()) return;
    e.vpn &= ~1ull;
    const u64 begin = static_cast<u64>(e.offset_page) << e.shift;
    tlb_changed({mapping_change::tlb_entry, e.vsid, begin, begin + (1ull << e.shift), false});
}

void core::send_tlb_notices() {
    for (size_t i = 0; i < tlb_notices.size(); ++i) mapping_changed(tlb_notices[i]);
    tlb_notices.clear();
}

void core::tlb_select() {
    const u64 index = regs.tlb_access[1];
    const u32 ts = index & 0xf;
    if (!ts) return;
    const u32 way = ts & 8 ? 0 : ts & 4 ? 1 : ts & 2 ? 2 : 3;
    const tlb_entry &e = shared->tlb[((index >> 4) & 0xff) * TLB_WAYS + way];
    regs.tlb_access[2] = e.vpn;
    regs.tlb_access[3] = e.rpn;
}

void core::tlb_commit() {
    {
        const tlb_writer writer(shared->tlb_sync);
        tlb_commit_held();
    }
    send_tlb_notices();
}

void core::tlb_commit_held() {
    tlb_counts.commits.fetch_add(1, std::memory_order_relaxed);
    const u64 index = regs.tlb_access[1], vpn = regs.tlb_access[2], rpn = regs.tlb_access[3];
    const u32 ti = (index >> 4) & 0xff, ts = index & 0xf, lvpn = (index >> 45) & 7;
    if (!ts) {
        report_unmodelled("ppc TLB", "a TLB_VPN write while TLB_Index selects no way: no entry written");
        return;
    }
    tlb_entry e{};
    e.vpn = vpn;
    e.rpn = (rpn | RPN_R | RPN_M) & ~RPN_W; // R and M read as 1, W as 0 (Registers 12.1.12)
    e.lpid = shared->lpidr & 31;
    e.vsid = (vpn >> 12) & VSID_MASK;
    const u32 ea36_40 = (vpn >> 7) & 0x1f; // VA 52:56 = EA 36:40
    e.shift = static_cast<u8>((vpn & VPN_L) ? large_page_shift(rpn & RPN_LP) : 12);
    // The page's offset bits that the VPN does not hold come from LVPN and from the class itself.
    switch (e.shift) {
        case 24:
            // VPN bit 56 (EA 40) lies inside a 16 MB page. Book III says software keeps it 0, but the
            // page search compares only VPN bits 0:79-p, so the entry matches either way; the 1888
            // hypervisor's 16 MB reload (HV 0x129C) copies the faulting address in unmasked.
            if (ea36_40 & 1)
                report_unmodelled("ppc TLB", "a 16 MB page's TLB_VPN with bit 56 (inside the page) set: not compared, as Book III's page search (inferred for this TLB)");
            e.offset_page = ea36_40 >> 1;
            break;
        case 20: e.offset_page = (ea36_40 << 3) | lvpn; break;
        case 16: e.offset_page = (ea36_40 << 7) | (lvpn << 4) | (ti & 0xf); break;
        default: e.offset_page = (ea36_40 << 11) | (lvpn << 8) | ((((ti >> 4) ^ (ea36_40 >> 1)) & 0xf) << 4) | (ti & 0xf);
    }
    // Software picks the class; one other than the hash's would never be found by the hardware, so
    // it means the page sizes here (HID6) are not the machine's.
    if (const u32 hashed = tlb_class(e.vsid, e.offset_page, e.shift); hashed != ti) {
        stop("TLB entry (VPN %016llx, RPN %016llx) written at class %02x, but a %u KB page there hashes to class "
             "%02x: the page sizes taken from HID6 (%016llx) are not the ones the code expects",
             static_cast<unsigned long long>(vpn), static_cast<unsigned long long>(rpn), ti, (1u << e.shift) >> 10,
             hashed, static_cast<unsigned long long>(shared->hid[6]));
        return;
    }
    if (const u64 low = rpn & RPN_ADDRESS & ((1ull << e.shift) - 1) & ~(e.shift > 12 ? RPN_LP : 0); low) {
        stop("TLB_RPN %016llx: a %u KB page's real address is not aligned to its size",
             static_cast<unsigned long long>(rpn), (1u << e.shift) >> 10);
        return;
    }
    // XBOX360_TLB_RETURNS=1: how many commits bring back an entry this class lost to an earlier
    // commit, among the last 32 it lost (what a larger TLB would have kept), now and then.
    static const bool victim_stats = std::getenv("XBOX360_TLB_RETURNS") != nullptr;
    if (victim_stats) {
        struct lost { u64 vsid; u32 offset_page; u8 shift, lpid, used; };
        // Each core's TLB its own (the pairs' writers hold their own TLB's lock only).
        static std::atomic<const void *> owners[8];
        static lost all_victims[8][256][32];
        static u32 all_next[8][256];
        static std::atomic<u64> commits, returns, by_age[4];
        u32 core_index = 0;
        for (; core_index < 7; ++core_index) {
            const void *expected = nullptr;
            if (owners[core_index].load() == shared || owners[core_index].compare_exchange_strong(expected, shared) ||
                owners[core_index].load() == shared)
                break;
        }
        auto &victims = all_victims[core_index];
        auto &next_victim = all_next[core_index];
        ++commits;
        for (u32 i = 0; i < 32; ++i) {
            lost &v = victims[ti][i];
            if (v.used && v.vsid == e.vsid && v.offset_page == e.offset_page && v.shift == e.shift && v.lpid == e.lpid) {
                ++returns;
                const u32 age = (next_victim[ti] - i - 1) & 31;
                ++by_age[age < 4 ? 0 : age < 8 ? 1 : age < 16 ? 2 : 3];
                v.used = 0;
                break;
            }
        }
        for (u32 way = 0; way < TLB_WAYS; ++way) {
            if (!(ts & (8u >> way))) continue;
            const tlb_entry &old = shared->tlb[ti * TLB_WAYS + way];
            if (!old.valid()) continue;
            victims[ti][next_victim[ti]++ & 31] = {old.vsid, old.offset_page, old.shift, old.lpid, 1};
        }
        if (!(commits % 200000))
            std::fprintf(stderr, "[ppc TLB] %llu commits, %llu (%.1f%%) bring back an entry the class lost: among its last 4 lost %llu, "
                                 "5-8 %llu, 9-16 %llu, 17-32 %llu\n",
                         static_cast<unsigned long long>(commits.load()), static_cast<unsigned long long>(returns.load()),
                         100.0 * returns.load() / commits.load(), static_cast<unsigned long long>(by_age[0].load()),
                         static_cast<unsigned long long>(by_age[1].load()), static_cast<unsigned long long>(by_age[2].load()),
                         static_cast<unsigned long long>(by_age[3].load()));
    }
    if (victims_on && e.valid()) {
        // The page coming back: its victim goes (the commit's notice covers the page).
        for (tlb_entry &v : shared->tlb_victim[ti])
            if (v.valid() && v.vsid == e.vsid && v.lpid == e.lpid && v.shift == e.shift && v.offset_page == e.offset_page) {
                v.vpn &= ~1ull;
                tlb_counts.commits_of_victims.fetch_add(1, std::memory_order_relaxed);
            }
    }
    if (e.valid()) tlb_counts.commits_by_size[e.shift == 12 ? 0 : e.shift == 16 ? 1 : e.shift == 20 ? 2 : 3].fetch_add(1, std::memory_order_relaxed);
    for (u32 way = 0; way < TLB_WAYS; ++way) {
        if (!(ts & (8u >> way))) continue;
        const u32 slot = ti * TLB_WAYS + way;
        if (tlb_entry &old = shared->tlb[slot]; victims_on && e.valid() && old.valid() && old.vsid != 0) {
            // Pushed out by another entry: on into the class's victims, no notice, it still
            // translates. (An entry written invalid over it is an invalidation: it goes.)
            const u32 at = shared->tlb_victim_next[ti]++ % core_shared::TLB_VICTIMS;
            tlb_victim_drop(ti, at);
            shared->tlb_victim[ti][at] = old;
            old.vpn &= ~1ull;
            for (u32 i = 0; i < shared->tlb_valid_count; ++i)
                if (shared->tlb_valid[i] == slot) {
                    shared->tlb_valid[i] = shared->tlb_valid[--shared->tlb_valid_count];
                    break;
                }
            for (u32 &last : tlb_last)
                if (last == slot) last = ~0u;
        }
        tlb_drop(slot);
        shared->tlb[slot] = e;
        shared->tlb_lru[ti] = lru_touch(shared->tlb_lru[ti], way);
        if (e.valid()) {
            shared->tlb_valid[shared->tlb_valid_count++] = static_cast<u16>(slot);
            const bool edge = e.vsid == 0 && shared->tlb_vsid0 == 0;
            shared->tlb_vsid0 += e.vsid == 0;
            // The new entry may shadow a translation made another way (real mode's HRMOR).
            const u64 begin = static_cast<u64>(e.offset_page) << e.shift;
            tlb_changed({mapping_change::tlb_entry, e.vsid, begin, begin + (1ull << e.shift), edge});
        }
    }
}

u32 core::esids_for_vsid(u64 vsid, u64 *out, u32 most) const {
    u32 n = 0;
    for (const auto &e : regs.slb)
        if ((e.esid & SLB_V) && ((e.vsid >> 12) & VSID_MASK) == vsid && n < most) out[n++] = e.esid >> 28;
    return n;
}

bool core::segment_lookup(u64 ea, bool fetch, segment &out) {
    const u64 esid = ea >> 28;
    const auto matches = [&](u32 i) { return (regs.slb[i].esid & SLB_V) && (regs.slb[i].esid >> 28) == esid; };
    // Software keeps at most one entry per ESID (Handbook 4.2.5.2), so the last hit, if it still
    // matches, is the one.
    u32 &last = slb_last[fetch];
    if (!matches(last)) {
        u32 i = 0;
        while (i < 64 && !matches(i)) ++i;
        if (i == 64) return false;
        last = i;
    }
    const u64 v = regs.slb[last].vsid;
    out.vsid = (v >> 12) & VSID_MASK;
    out.shift = (v & SLB_L) ? large_page_shift(v & SLB_LP) : 12;
    out.ks = v & SLB_KS;
    out.kp = v & SLB_KP;
    out.no_execute = v & SLB_N;
    return true;
}

bool core::tlb_translate(u64 vsid, u64 ea, u32 shift, bool fetch, tlb_hit &hit) {
    // A lookup sees no half-written entry: it waits out a writer and tries again if one wrote meanwhile.
    for (;;) {
        const u32 before = __atomic_load_n(&shared->tlb_sync.sequence, __ATOMIC_ACQUIRE);
        if (before & 1) continue;
        const bool found = tlb_lookup(vsid, ea, shift, fetch, hit);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&shared->tlb_sync.sequence, __ATOMIC_RELAXED) == before) return found;
    }
}

bool core::tlb_lookup(u64 vsid, u64 ea, u32 shift, bool fetch, tlb_hit &hit) {
    const u64 offset = ea & 0x0fffffffull;
    const u8 lpid = shared->lpidr & 31;
    const auto matches = [&](u32 slot) {
        const tlb_entry &e = shared->tlb[slot];
        return e.valid() && e.vsid == vsid && e.lpid == lpid && (!shift || e.shift == shift) &&
               (offset >> e.shift) == e.offset_page;
    };
    u32 &last = tlb_last[fetch];
    u32 slot = ~0u;
    if (last != ~0u && matches(last)) slot = last;
    else {
        // As the hardware looks: the page's class by the hash, then its four ways. Every entry sits
        // in its own hash's class (tlb_commit checks it). Without a size (real mode), each size the
        // TLB holds is tried.
        static constexpr u32 sizes[] = {12, 16, 20, 24};
        for (const u32 s : sizes) {
            if (shift && s != shift) continue;
            const u32 cls = tlb_class(vsid, static_cast<u32>(offset >> s), s), base = cls * TLB_WAYS;
            for (u32 way = 0; way < TLB_WAYS && slot == ~0u; ++way)
                if (matches(base + way)) slot = last = base + way;
            if (slot != ~0u) break;
            if (victims_on)
                for (const tlb_entry &v : shared->tlb_victim[cls])
                    if (v.valid() && v.vsid == vsid && v.lpid == lpid && v.shift == s && (offset >> s) == v.offset_page) {
                        const u64 page = 1ull << v.shift;
                        hit.page_bytes = page;
                        hit.rpn = v.rpn;
                        hit.physical = (v.rpn & RPN_ADDRESS & ~(page - 1)) | (ea & (page - 1));
                        return true;
                    }
        }
    }
    if (slot == ~0u) return false;
    // A lookup leaves the pseudo-LRU alone: only a commit moves it. The hardware moves it on a TLB
    // lookup, which follows an ERAT miss (not modelled), not every access; the cached interpreter's
    // window accesses and in-block fetches look nothing up, so a per-lookup touch would make the
    // replacement hint, and so which way the hypervisor's reload evicts, differ between it and the
    // plain interpreter (decided 2026-12-03, the agreed accuracy for speed).
    const tlb_entry &e = shared->tlb[slot];
    const u64 page = 1ull << e.shift;
    hit.page_bytes = page;
    hit.rpn = e.rpn;
    hit.physical = (e.rpn & RPN_ADDRESS & ~(page - 1)) | (ea & (page - 1));
    return true;
}

// The replacement choice (CBE Handbook 4.2.7.3): the lowest invalid way, else the pseudo-LRU's.
// The replacement management table (SPR 951) could exclude ways; with it still zero, as nothing has
// written it, none is excluded.
void core::tlb_miss_hint(u64 vsid, u64 ea, u32 shift) {
    if (regs.tlb_access[5]) report_unmodelled("ppc TLB", "the replacement management table (SPR 951) is ignored");
    const u32 cls = tlb_class(vsid, static_cast<u32>((ea & 0x0fffffffull) >> shift), shift);
    u32 way = TLB_WAYS;
    for (u32 w = 0; w < TLB_WAYS && way == TLB_WAYS; ++w)
        if (!shared->tlb[cls * TLB_WAYS + w].valid()) way = w;
    if (way == TLB_WAYS) {
        const u8 lru = shared->tlb_lru[cls];
        way = (lru & 1) ? ((lru & 4) ? 3 : 2) : ((lru & 2) ? 1 : 0);
    }
    regs.tlb_access[0] = (static_cast<u64>(cls) << 4) | (8u >> way);
}

// tlbie and tlbiel (Handbook Table 4-7). IS is RB 52:53, its low bit ignored. IS = 0x:
// drop the entries of RB's page size whose VA 38:(79-p) equals RB 22:(63-p). IS = 1x: drop every
// entry of the congruence class RB 44:51 (the PPE has no tlbia: software clears the TLB with 256
// of these). L = 1 also clears the ERATs, which are not modelled: every access is translated afresh.
void core::tlb_invalidate(u64 rb, bool large, bool) {
    {
        const tlb_writer writer(shared->tlb_sync);
        tlb_invalidate_held(rb, large);
    }
    send_tlb_notices();
}

void core::tlb_invalidate_held(u64 rb, bool large) {
    tlb_counts.invalidations.fetch_add(1, std::memory_order_relaxed);
    if ((rb >> 11) & 1) {
        tlb_counts.class_invalidations.fetch_add(1, std::memory_order_relaxed);
        const u32 cls = static_cast<u32>((rb >> 12) & 0xff), base = cls * TLB_WAYS;
        for (u32 way = 0; way < TLB_WAYS; ++way) tlb_drop(base + way);
        if (victims_on)
            for (u32 i = 0; i < core_shared::TLB_VICTIMS; ++i) tlb_victim_drop(cls, i);
        return;
    }
    const u32 shift = large ? large_page_shift(rb & RPN_LP) : 12;
    const u64 mask = (1ull << (42 - shift)) - 1;
    const u64 want = (rb >> shift) & mask;
    const u8 lpid = shared->lpidr & 31;
    if (victims_on) {
        // The page's class: its offset within the segment and the VSID's low bits are in RB.
        const u32 cls = tlb_class(want >> (28 - shift), static_cast<u32>(want & ((1ull << (28 - shift)) - 1)), shift);
        for (u32 i = 0; i < core_shared::TLB_VICTIMS; ++i) {
            const tlb_entry &v = shared->tlb_victim[cls][i];
            if (!v.valid() || v.shift != shift || v.lpid != lpid) continue;
            if ((((v.vsid << (28 - shift)) | v.offset_page) & mask) == want) tlb_victim_drop(cls, i);
        }
    }
    for (u32 i = shared->tlb_valid_count; i-- > 0;) {
        const u32 slot = shared->tlb_valid[i];
        const tlb_entry &e = shared->tlb[slot];
        if (e.shift != shift || e.lpid != lpid) continue;
        const u64 va_page = (e.vsid << (28 - shift)) | e.offset_page;
        if ((va_page & mask) == want) tlb_drop(slot);
    }
}

} // namespace PPC
