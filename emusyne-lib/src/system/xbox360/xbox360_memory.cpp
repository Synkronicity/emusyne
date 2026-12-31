#include <algorithm>
#include <optional>
#include "helpers/wall_stamp.h"
#include "helpers/emu_rdtsc.h"
#include "helpers/ram_write_log.h"
#include <atomic>
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <set>
#include <tuple>
#include <unordered_map>
#include <vector>
#include <cstdlib>
#include <map>
#include <mutex>

#include "helpers/report_unmodelled.h"
#include "xbox360_bus.h"
#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "helpers/test_env.h"

namespace XBOX360 {
namespace {

// The I/O window's address for a physical one in either of its two places.
bool io_window(u64 physical, u32 size, u32 &io) {
    u64 low = physical;
    if (physical >= IO_ALIAS + IO_LOW && physical < IO_ALIAS + IO_HIGH) low = physical - IO_ALIAS;
    if (low < IO_LOW || low + size > IO_HIGH) return false;
    io = static_cast<u32>(low);
    return true;
}

// The CPU's view of a little-endian register: its bytes in the opposite order.
u64 swap_lanes(u64 v, u32 size) {
    switch (size) {
        case 2: return std::byteswap(static_cast<u16>(v));
        case 4: return std::byteswap(static_cast<u32>(v));
        case 8: return std::byteswap(v);
        default: return v;
    }
}

} // namespace

// The regime: what a translation depends on beyond explicit invalidations (see xbox360_bus.h).
u64 core::regime() const {
    const u64 m = cpu().regs.msr;
    return ((cpu().shared->hrmor >> 20) & 0x3fffff) | (static_cast<u64>(cpu().shared->lpidr & 31) << 22) |
           ((m & PPC::MSR_DR) ? 1ull << 27 : 0) | ((m & PPC::MSR_IR) ? 1ull << 28 : 0);
}

core::real_mode_tlb_rule core::real_mode_tlb() {
    static const real_mode_tlb_rule rule = [] {
        const char *v = test_env("XBOX360_REAL_MODE_TLB");
        return !v ? REAL_MODE_TLB_BOOT : v[0] == '1' ? REAL_MODE_TLB_ALWAYS : v[0] == 'c' ? REAL_MODE_TLB_CHECK : REAL_MODE_TLB_BOOT;
    }();
    return rule;
}

void core::check_real_mode(u64 ea, access a, u64 physical) {
    PPC::core::tlb_hit hit;
    if (!cpu().tlb_translate(0, ea, 0, a == access::fetch, hit)) return;
    // The same RAM by either (HRMOR's is through a view of it: bits 40-41)?
    const u64 by_entry = hit.physical & 0x3fffffffull, by_hrmor = physical & 0x3fffffffull;
    if (by_entry == by_hrmor) return;
    static std::mutex lock;
    static std::set<std::pair<u32, u64>> said;
    const std::lock_guard held(lock);
    if (said.size() >= 400 || !said.insert({static_cast<u32>(cpu().regs.pir), ea >> 12}).second) return;
    std::fprintf(stderr, "[xbox360 real mode] frame %llu thread %u at %016llx (MSR %016llx): a %s of %llx is RAM's %llx by HRMOR; a TLB entry of VSID 0 held would have given %llx\n",
                 static_cast<unsigned long long>(frames), static_cast<u32>(cpu().regs.pir), static_cast<unsigned long long>(cpu().regs.pc),
                 static_cast<unsigned long long>(cpu().regs.msr), a == access::fetch ? "fetch" : a == access::write ? "store" : "load",
                 static_cast<unsigned long long>(ea), static_cast<unsigned long long>(by_hrmor), static_cast<unsigned long long>(by_entry));
}

// With relocation on (MSR IR for fetches, DR for data), the SLB entry for the address's segment
// gives its VSID and page size, and the TLB entry for that virtual page its real page; Book III
// 4.10.1 decides the access from the SLB's keys, the page's PP, N and G. A miss or a refusal would
// be an interrupt, which is not modelled: the access faults and the machine stops.
//
// With relocation off, an address with its top bit set names physical bits 0-41 directly (Book III
// 4.2.6). Otherwise HRMOR is ORed in (CB 8192 sets it to 0x17A03000000 and rfids to 0x030036C0, where
// it copied itself); but, while the boot loaders run (kernel_runs), in segment 0 a TLB entry under
// VSID 0 maps it first when one does: CB 8192 loads one for 0x04000000 and branches there with IR
// off, and CD runs from it before turning on only DR. Cell's documents give real mode no such path,
// so this is inferred from that code, and held to for that code alone.
translation core::translate(u64 ea, access a) {
    translation t{};
    t.epoch = xlat_epoch.load(std::memory_order_acquire);
    const bool fetch = a == access::fetch;
    if (cpu().regs.msr & (fetch ? PPC::MSR_IR : PPC::MSR_DR)) {
        t.what = translation::kind::fault;
        if (!(cpu().regs.msr & PPC::MSR_HV) && !kernel_seen.load(std::memory_order_relaxed)) {
            static std::mutex first;
            const std::lock_guard held(first);
            if (!kernel_seen.load(std::memory_order_relaxed)) {
                kernel_seen_thread = static_cast<u32>(cpu().regs.pir), kernel_seen_at = ea, kernel_seen_pc = cpu().regs.pc;
                kernel_seen.store(true, std::memory_order_release);
            }
        }
        PPC::core::segment seg;
        if (!cpu().segment_lookup(ea, fetch, seg)) {
            t.why = "no SLB entry for its segment";
            t.fault = translation::cause::segment;
            return t;
        }
        t.physical = seg.vsid;
        PPC::core::tlb_hit hit;
        if (!cpu().tlb_translate(seg.vsid, ea, seg.shift, fetch, hit)) {
            // XBOX360_QUIET_FETCHES=1 (a test's, on the fixed clock): a fetch's missing entry looked up aside, without the interrupt that
            // loads it. Whether a branch to another page meets that depends on what was compiled and dropped before, so two runs that
            // compile differently come apart by its time, and compare no more.
            static const bool quiet = test_env("XBOX360_QUIET_FETCHES") != nullptr;
            if (u64 real = 0; quiet && fetch)
                if (u32 shift = 0; probe_page(cpu(), ea, real, shift)) {
                    t.page_bytes = 0x1000;
                    t.windowed = (ea >> 31) == 0;
                    t.linear = static_cast<u32>(ea);
                    return classify(t, (real & ~((u64{1} << shift) - 1)) | (ea & ((u64{1} << shift) - 1)));
                }
            t.why = "no TLB entry for its page";
            t.fault = translation::cause::not_found;
            t.shift = seg.shift;
            return t;
        }
        const u32 pp = hit.rpn & 3;
        const bool key = (cpu().regs.msr & PPC::MSR_PR) ? seg.kp : seg.ks;
        if (fetch && (seg.no_execute || (hit.rpn & 0xc))) {
            t.why = "a fetch from a no-execute or guarded page";
            t.fault = translation::cause::no_execute;
            return t;
        }
        if (key && pp == 0) {
            t.why = "its page allows no access (PP 00, key 1)";
            t.fault = translation::cause::protection;
            return t;
        }
        t.writable = key ? pp == 2 : pp != 3;
        if (a == access::write && !t.writable) {
            t.why = "a store to a read-only page";
            t.fault = translation::cause::protection;
            return t;
        }
        // With the TLB loaded by software, a store through an entry whose C bit is clear takes a
        // page fault, so software can set C (CBE Handbook 4.2.7.5, rule 5).
        if (a == access::write && !(hit.rpn & 0x80) && (cpu().shared->lpcr & PPC::LPCR_TL)) {
            t.why = "a store through a TLB entry with C clear";
            t.fault = translation::cause::not_found;
            t.shift = seg.shift;
            return t;
        }
        t.page_bytes = hit.page_bytes;
        t.windowed = (ea >> 31) == 0;
        t.linear = static_cast<u32>(ea);
        return classify(t, hit.physical);
    }
    u64 physical{};
    t.page_bytes = 0x1000;
    t.writable = true;
    // The host layer's 32-bit window holds only addresses whose bits 31-62 are clear.
    t.windowed = ((ea >> 31) & 0xffffffffull) == 0;
    t.linear = static_cast<u32>(ea & 0x7fffffffull) | (ea >> 63 ? 0x80000000u : 0);
    if (ea >> 63) {
        physical = ea & 0x3ffffffffffull;
    } else if (PPC::core::tlb_hit hit; ea < 0x10000000 && !kernel_runs.load(std::memory_order_relaxed) && cpu().tlb_translate(0, ea, 0, fetch, hit)) {
        if (!said_real_mode_tlb) {
            said_real_mode_tlb = true;
            report_unmodelled("xbox360 memory",
                              "real mode through a TLB entry (VSID 0): inferred from CB and CD, as Cell documents none");
        }
        physical = hit.physical;
        t.page_bytes = hit.page_bytes;
        t.writable = (hit.rpn & 3) != 3;
    } else {
        if (ea >= 0x10000000)
            report_unmodelled("xbox360 memory", "a real-mode address past segment 0: HRMOR ORed in, no TLB lookup");
        physical = (ea & 0x3ffffffffffull) | (cpu().shared->hrmor & 0x3fffff00000ull);
        // XBOX360_REAL_MODE_TLB=check: each page where an entry held would have given real mode other memory, said once.
        if (real_mode_tlb() == REAL_MODE_TLB_CHECK && ea < 0x10000000 && kernel_runs.load(std::memory_order_relaxed)) check_real_mode(ea, a, physical);
    }
    return classify(t, physical);
}

// Which backing a physical address is in.
translation core::classify(translation t, u64 physical) {
    // RAM's protected views. Physical bits 40-41 choose the view: 01 hashed, 11 encrypted (10 is
    // the SoC's space); bits 30-39 the key; bits 0-29 the RAM address. The split is the 4532
    // hypervisor's own: its routine at HV+0x35E8 re-encrypts a buffer in place under a fresh key,
    // building the address as 0x300_0000_0000 | (8 random bytes & 0xFF_C000_0000) | (RAM address
    // & 0x3FFF_FF80). (The Xenon emulator, documentation only, takes bits 32-39 as the key and the
    // low word as the address; every use before that routine's fits both, as none set bit 30 or
    // 31.) CB 8192 clears and copies itself to 0x17A03000000 (RAM 0x03000000); CD maps each 64 KB
    // of its data under another key; the hypervisor copies each 64 KB page of itself from the hashed
    // view onto the same RAM through the encrypted one (0x300_0004_0000 for RAM 0x40000).
    // Encryption and hashing are identity here, as software cannot see them, so every view is the
    // RAM itself (data written under one key and read under another would differ on a console).
    if (physical < RAM_SIZE) {
        t.what = translation::kind::ram;
        t.physical = physical;
    } else if (const u64 view = physical >> 40; (view == 1 || view == 3) && (physical & 0x3fffffffull) < RAM_SIZE) {
        if (const u32 kind = view >> 1; !said_view_mode[kind]) {
            said_view_mode[kind] = true;
            report_unmodelled("xbox360 memory",
                              view == 1 ? "a hashed RAM view read as plain RAM (keys not told apart)"
                                        : "an encrypted RAM view read as plain RAM (keys not told apart)");
        }
        t.what = translation::kind::ram;
        t.physical = physical & 0x3fffffffull;
    } else {
        t.what = translation::kind::other;
        t.physical = physical;
    }
    return t;
}

// A trace runs on into other pages without a look at the MMU, so the MMU looks at the traces (ci::engine::mapping_gone):
// - a tlbie of a page they run on into: they go. By the address it names, as the entry may have been evicted before;
// - an entry loaded for one that leads elsewhere than they were built from: they go;
// - an entry evicted: nothing, its page's mapping stands, and the same one comes back at the next miss;
// - anything else (a segment, HRMOR, what every translation depends on): all of them go. Rare past the boot.
void core::code_mapping_changed(const PPC::mapping_change &c) {
    if (c.kind != PPC::mapping_change::tlb_entry && c.kind != PPC::mapping_change::tlbie_address) {
        if (c.kind == PPC::mapping_change::context && (c.begin == 318 ? !(c.end & PPC::LPCR_TL) : !c.end)) return;
        ci.forget_returns();
        return ci.mappings_gone();
    }
    // The notes of calls lead to code past the MMU too (PPC::core::notes): those of the two threads this TLB is, whatever it held.
    for (u32 t = cpu().regs.pir & ~1u, end = t + 2; t < end && t < THREADS; ++t) threads[t].forget_notes();
    if (c.real_mode_only || c.begin >= c.end || c.end > 1ull << 28) return;
    std::atomic_thread_fence(std::memory_order_seq_cst); // (the TLB as written, before the traces are looked up: engine::enqueue)
    const bool named = c.kind == PPC::mapping_change::tlbie_address;
    const u32 first = cpu().regs.pir & ~1u;
    const auto elsewhere = [&](u32 t, u64 ea, u32 physical_page) {
        PPC::core::segment seg;
        PPC::core::tlb_hit hit;
        if (!threads[t].segment_lookup(ea, true, seg) || !threads[t].tlb_translate(seg.vsid, ea, seg.shift, true, hit)) return false;
        const translation at = classify({}, hit.physical);
        return at.what != translation::kind::ram || at.physical >> 12 != physical_page;
    };
    for (u32 t = first; t < first + 2 && t < THREADS; ++t) {
        u64 esids[64];
        const u32 n = threads[t].esids_for_vsid(c.vsid, esids, 64, named ? c.vsid_bits : ~0ull);
        for (u32 i = 0; i < n; ++i) {
            if (esids[i] >> 4) continue; // (past 4 GB: no 32-bit code's)
            const u32 page = static_cast<u32>((esids[i] << 28 | c.begin) >> 12), pages = static_cast<u32>((c.end - c.begin) >> 12);
            for (u32 at = page; at < page + pages; ++at)
                if (const u32 holds = ci.mapping_of(at); holds && (named || elsewhere(t, u64{at} << 12, holds - 1))) ci.mapping_gone(at, 1);
        }
    }
}

// The specialized device cells a mapping change reaches (atomics only: no lock).
void core::specs_changed(const PPC::mapping_change &c) {
    // A specialized device cell's address may reach elsewhere now. A TLB entry's change reaches
    // only the EAs the changing core's two threads' SLBs give its VSID (as precise_tlb_change finds
    // them; real mode's below 256 MB for VSID 0): the cells' pages are compared with those, not
    // with every segment's offset (the hypervisor reloads thousands of entries a second in a game,
    // and the CI's own test, past its list's pages, forgot every cell at each; 2026-12-08).
    static const bool coarse = test_env("XBOX360_COARSE_SPECS") != nullptr;
    if (const u32 n = ci.spec_ea_count.load(std::memory_order_acquire); !coarse && c.kind == PPC::mapping_change::tlb_entry && n && n <= ci.spec_eas.size()) {
        bool hit = false;
        const u32 first = cpu().regs.pir & ~1u;
        for (u32 t = first; t < first + 2 && t < THREADS && !hit; ++t) {
            u64 esids[8];
            const u32 k = threads[t].esids_for_vsid(c.vsid, esids, 8);
            if (k == 8) hit = true; // more than it lists
            for (u32 i = 0; i < k && !hit; ++i)
                for (u32 j = 0; j < n && !hit; ++j) {
                    const u64 ea = ci.spec_eas[j].load(std::memory_order_relaxed), at = (esids[i] << 28) + c.begin;
                    // Reached, and mapped elsewhere now (not the same entry loaded again, nor gone:
                    // a page reloaded later is looked at then).
                    hit = ea + 0x1000 > at && ea < at + (c.end - c.begin) && spec_page_moved(t, ea);
                }
        }
        for (u32 j = 0; j < n && !c.vsid && !hit; ++j) {
            const u64 ea = ci.spec_eas[j].load(std::memory_order_relaxed);
            hit = ea + 0x1000 > c.begin && ea < c.end;
        }
        if (hit) ci.io_specs_hit();
    } else ci.io_specs_stale(c);
}

// What the CPU's mapping changes invalidate: the threads' translation caches (xlat_epoch), the CI's
// specialized device cells, and the host layer's contexts. A TLB entry's change (the hypervisor
// reloads the TLB in software, hundreds of times a second in a game) revokes only the pages it
// covers, in the translated contexts of the two threads sharing that core's TLB, at each EA their
// SLBs reach its VSID from (precise_tlb_change); any other change starts a new generation of every
// context (mapping_changes, in the CI's key). XBOX360_MMU_TRACE=1 prints them.
void core::mapping_changed(const PPC::mapping_change &c) {
    code_mapping_changed(c);
    if (c.kind == PPC::mapping_change::tlbie_address || c.kind == PPC::mapping_change::tlbie_class) return;
    // XBOX360_VSID0_TRACE=1 (a debugging aid): each TLB entry of VSID 0 coming and going, by the instruction that did it.
    static const bool vsid0_trace = test_env("XBOX360_VSID0_TRACE") != nullptr;
    if (vsid0_trace && c.kind == PPC::mapping_change::tlb_entry && !c.vsid) {
        static std::atomic<u32> lines{0};
        if (lines.fetch_add(1, std::memory_order_relaxed) < 4000)
            std::fprintf(stderr, "[xbox360 vsid0] frame %llu thread %u pc %016llx: [%llx, %llx) now %u held%s%s\n", static_cast<unsigned long long>(frames),
                         static_cast<u32>(cpu().regs.pir), static_cast<unsigned long long>(cpu().cia), static_cast<unsigned long long>(c.begin),
                         static_cast<unsigned long long>(c.end), cpu().shared->tlb_vsid0, c.vsid0_edge ? ", edge" : "", c.real_mode_only ? ", to the victims" : "");
    }
    if (c.kind == PPC::mapping_change::context) {
        // LPCR, LPIDR or HID6 written: a new generation only where a bit translations depend on
        // changed. Of LPCR that is TL alone (a store through an entry with C clear faults: translate);
        // its interrupt routing (LPES) is read as each interrupt is taken, and RMI, RMLS and the rest
        // are not modelled. The 17559 hypervisor flips LPCR's RMI (0x400 and 0x402) at its vector
        // 0x380 (+0x28), ~10 times a second in Dishonored, each of which had started a new generation
        // of every context: every thread's pages faulted in again (2026-12-09). Counted by register,
        // and the changes by the writer's address (report_stop).
        const u32 which = c.begin == 318 ? 0 : c.begin == 319 ? 1 : 2;
        const bool matters = which == 0 ? (c.end & PPC::LPCR_TL) != 0 : c.end != 0;
        context_writes[which][matters ? 1 : 0].fetch_add(1, std::memory_order_relaxed);
        if (!matters) return;
        const machine_guard guard(*this);
        if (context_change_pcs.size() < 64 || context_change_pcs.contains(cpu().regs.pc)) ++context_change_pcs[cpu().regs.pc];
    }
    // The kernel runs (kernel_seen): every context begun again, real mode no longer through the TLB from here on.
    const auto begins_now = [&] { return real_mode_tlb() != REAL_MODE_TLB_ALWAYS && kernel_seen.load(std::memory_order_relaxed) && !kernel_runs.load(std::memory_order_relaxed); };
    // A TLB entry's change that goes page by page touches nothing of the machine's own: without its lock. (A game's threads make
    // a hundred or so of them a picture, and stood in line for it: 3 ms of Far Cry 3's 165.) The generation read after the step: one
    // begun since has only translations made since the TLB's write.
    if (c.kind == PPC::mapping_change::tlb_entry && !begins_now() && !mmu_trace) {
        specs_changed(c);
        xlat_epoch.fetch_add(1, std::memory_order_seq_cst); // (as below)
        u8 cause;
        if (precise_tlb_change(c, cause)) return;
        const machine_guard guard(*this);
        ++mapping_changes, ++generation_causes[cause];
        return;
    }
    const machine_guard guard(*this);
    specs_changed(c);
    xlat_epoch.fetch_add(1, std::memory_order_acq_rel); // (after the TLB's write, before the revokes: translation_stands)
    const bool begins = begins_now() && !kernel_runs.exchange(true, std::memory_order_relaxed);
    u8 cause = GEN_TLB_VSID0;
    if (begins) {
        std::fprintf(stderr, "[xbox360] real mode no longer goes through TLB entries of VSID 0, the boot loaders' way: thread %u's access to %016llx from %016llx "
                             "was the first translated one outside hypervisor state (cycle %llu; entries held by the cores: %u %u %u)\n",
                     kernel_seen_thread, static_cast<unsigned long long>(kernel_seen_at), static_cast<unsigned long long>(kernel_seen_pc),
                     static_cast<unsigned long long>(machine_cycles), cores[0].tlb_vsid0, cores[1].tlb_vsid0, cores[2].tlb_vsid0);
    }
    if (begins || !precise_tlb_change(c, cause)) {
        ++mapping_changes;
        ++generation_causes[c.kind == PPC::mapping_change::tlb_entry ? cause : c.kind];
    }
    // HRMOR and HID6 are taken as one register each for the chip: a core's committed write reaches
    // every core. Only the boot loaders write them (CB and CD, on core 0: HRMOR at 0x30036A4,
    // 0x3003884 and 0x40005A0, HID6 at 0x3003484 to 0x3009844 in RAM after the boot), and the
    // hypervisor sets its per-core registers (HID1, LPCR) on every core itself, yet its first start
    // of a secondary thread (the reset vector through 0x1CA0) keeps its per-thread area at
    // real-mode 0x6_0003_0000 + 8 KB a thread, which reaches RAM's hashed view only through core
    // 0's HRMOR, and writes TLB entries for 16 MB pages, which need core 0's HID6 page sizes.
    // Cell's documents cannot tell (one PPE core); the Xenon emulator gives every core the same
    // HID6 at power-on and leaves the other cores' HRMOR at 0.
    if (c.kind == PPC::mapping_change::real_mode_offset) {
        report_unmodelled("xbox360 memory", "HRMOR taken as one register for the chip: a write reaches every core "
                                            "(inferred from the hypervisor's secondary-thread start)");
        for (auto &other : cores)
            if (&other != cpu().shared) {
                other.hrmor = cpu().shared->hrmor;
                other.hrmor_staged = false;
            }
    }
    if (c.kind == PPC::mapping_change::context && cpu().shared->hid[6] != hid6_seen) {
        hid6_seen = cpu().shared->hid[6];
        report_unmodelled("xbox360 memory", "HID6 taken as one register for the chip: a write reaches every core "
                                            "(inferred from the hypervisor's secondary-thread start)");
        for (auto &other : cores) other.hid[6] = hid6_seen;
    }
    if (!mmu_trace) return;
    static const char *const kinds[] = {"TLB entry", "segment", "all segments", "HRMOR", "translation context"};
    std::fprintf(stderr, "[xbox360 mmu] %s changed: vsid %llx [%llx, %llx) at %016llx\n", kinds[c.kind],
                 static_cast<unsigned long long>(c.vsid), static_cast<unsigned long long>(c.begin),
                 static_cast<unsigned long long>(c.end), static_cast<unsigned long long>(cpu().cia));
}

// A TLB entry's change as the pages it covers (see mapping_changed): false where it needs a new
// generation instead (no host layer, a range past a segment, a VSID-0 entry that took its core's
// count of them to or from 0, or XBOX360_PRECISE_TLB=0). Real mode below 256 MB goes through VSID-0
// entries (translate), its linear address the EA itself: a VSID-0 entry's pages are revoked in the
// core's real-mode contexts too. A key-folded context is made only while its core has no VSID-0
// entry (the fold gate, tlb_vsid0), so the first one's arrival starts a new generation, as does the
// last one's going.
bool core::precise_tlb_change(const PPC::mapping_change &c, u8 &cause) {
    static const bool off = [] {
        const char *v = test_env("XBOX360_PRECISE_TLB");
        return v && v[0] == '0';
    }();
    if (c.kind != PPC::mapping_change::tlb_entry) return false;
    cause = off || !ram_in_layer || !PPC::host_mmu::active() ? GEN_TLB_NO_LAYER
                           : !c.vsid && c.vsid0_edge && (!kernel_runs.load(std::memory_order_relaxed) || real_mode_tlb() == REAL_MODE_TLB_CHECK) ? GEN_TLB_VSID0
                           : c.end > (1ull << 28) || c.begin >= c.end        ? GEN_TLB_PAST_SEGMENT
                                                                              : 0;
    if (cause) return false;
    const u32 first_thread = cpu().regs.pir & ~1u;
    struct match_arg {
        u64 generation;
        u32 thread;
    };
    for (u32 t = first_thread; t < first_thread + 2 && t < THREADS; ++t) {
        u64 esids[8];
        // A VSID-0 entry gone to the victims: its segments' translations stand, real mode's go.
        const u32 n = c.real_mode_only ? 0 : threads[t].esids_for_vsid(c.vsid, esids, 8);
        if (n == 8) { // more than it lists: a new generation instead
            cause = GEN_TLB_MANY_EAS;
            return false;
        }
        match_arg arg{std::atomic_ref(mapping_changes).load(std::memory_order_acquire), t};
        for (u32 i = 0; i < n; ++i) {
            const u64 ea = (esids[i] << 28) + c.begin;
            // The layer's linear space is the low 32 bits of a translated EA (translate: t.linear).
            if ((ea >> 32) != ((ea + (c.end - c.begin) - 1) >> 32)) {
                cause = GEN_TLB_4GB;
                return false;
            }
            PPC::host_mmu::invalidate_matching(static_cast<u32>(ea), static_cast<u32>((c.end - c.begin + 0xfff) >> 12),
                                               [](u64 key, void *p) {
                                                   const auto &a = *static_cast<const match_arg *>(p);
                                                   // The CI's key: generation << 16 | PIR << 8 | SF HV PR IR DR.
                                                   return (key >> 16) == a.generation && ((key >> 8) & 0xff) == a.thread && (key & 3) != 0;
                                               },
                                               &arg);
        }
        // VSID 0: real mode's fetches or data (IR or DR clear) at the same addresses, below 256 MB.
        if (!c.vsid)
            PPC::host_mmu::invalidate_matching(static_cast<u32>(c.begin), static_cast<u32>((c.end - c.begin + 0xfff) >> 12),
                                               [](u64 key, void *p) {
                                                   const auto &a = *static_cast<const match_arg *>(p);
                                                   return (key >> 16) == a.generation && ((key >> 8) & 0xff) == a.thread && (key & 3) != 3;
                                               },
                                               &arg);
    }
    precise_tlb_changes.fetch_add(1, std::memory_order_relaxed);
    return true;
}

// For XBOX360_KEPT_LOG: the newest resolve kept over each page, its range and frame.
struct kept_origin { u32 begin{}, end{}; u64 frame{}; };
static std::vector<kept_origin> &kept_origins() {
    static std::vector<kept_origin> v(test_env("XBOX360_KEPT_LOG") ? static_cast<size_t>(RAM_SIZE >> 12) : 0);
    return v;
}
void core::mark_kept(u32 begin, u32 end, bool on, u64 serial, std::vector<u32> *taken) {
    if (auto &origins = kept_origins(); on && !origins.empty())
        for (u32 page = begin >> 12; page < origins.size() && u64{page} << 12 < end; ++page) origins[page] = {begin, end, frames};
    if (end <= begin || begin >= RAM_SIZE) return;
    const std::lock_guard held_pages(kept_lock);
    (on ? keeps : leaves).add({begin, end, frames, serial, false});
    const u32 first = begin >> 12, last = static_cast<u32>(std::min<u64>(u64{end} - 1, RAM_SIZE - 1) >> 12);
    u32 run = ~0u;
    bool marked = false;
    // The pages newly marked revoked from every CPU mapping, a run at a time (bits first: a fault
    // after the revoke sees them).
    const auto revoke_run = [&](u32 to) {
        if (run == ~0u) return;
        if (ram_in_layer) PPC::host_mmu::revoke_physical_range(run << 12, to << 12);
        run = ~0u;
    };
    for (u32 page = first; page <= last; ++page) {
        const u64 bit = u64{1} << (page & 63);
        if (taken_bits[page >> 6] & bit) {
            taken_bits[page >> 6] &= ~bit;
            if (on && taken) taken->push_back(page);
        }
        if (on) {
            if (serial) kept_serials[page].store(serial, std::memory_order_relaxed);
            // (Most resolves go where the last went: their pages marked already, nothing written.)
            if (!(kept_bits[page >> 6].load(std::memory_order_relaxed) & bit) &&
                !(kept_bits[page >> 6].fetch_or(bit, std::memory_order_acq_rel) & bit)) {
                kept_count.fetch_add(1, std::memory_order_acq_rel);
                marked = true;
                if (run == ~0u) run = page;
            } else {
                revoke_run(page);
            }
        } else if (kept_bits[page >> 6].fetch_and(~bit, std::memory_order_acq_rel) & bit) {
            kept_count.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
    revoke_run(last + 1);
    if (marked) xlat_epoch.fetch_add(1, std::memory_order_acq_rel); // the interpreter's cached pointers dropped
}

// What reaches a kept page now (bytes_at): 0 a CPU's read, 1 its write, 2 a device.
static thread_local int kept_direction = 2;

bool core::take_back(u32 begin, u32 end) {
    // XBOX360_TAKE_WAIT=0: only a submission in flight waited for (as to 2026-12-16); anything else, the whole copies released.
    static const bool patient = !test_env("XBOX360_TAKE_WAIT") || test_env("XBOX360_TAKE_WAIT")[0] != '0';
    using port = XENOS::renderer_port;
    // Made again after its thread gave its turn away (pass_turn): one wait still, from its beginning.
    const u32 waiter = kept_direction != 2 && tls_cpu && tls_cpu->regs.pir < THREADS ? tls_cpu->regs.pir : THREADS;
    const bool again = waiter < THREADS && take_since[waiter] && take_of[waiter] == begin && host_clock.counter() - take_since[waiter] < host_clock.counter_hz / 10;
    const u64 began = again ? take_since[waiter] : host_clock.counter();
    if (waiter < THREADS) take_since[waiter] = 0;
    bool handed = false, asked = false;
    // XBOX360_TAKE_LOG=from,to: each that waited in those frames: who, its pages, how long, and what for.
    static const std::array<u64, 2> log_frames = [] {
        const char *e = test_env("XBOX360_TAKE_LOG");
        char *end{};
        const u64 from = e ? std::strtoull(e, &end, 0) : ~0ull;
        return std::array<u64, 2>{from, e && *end == ',' ? std::strtoull(end + 1, nullptr, 0) : from};
    }();
    struct take_note {
        core &m;
        u32 begin, end;
        u64 began;
        const bool &handed, &asked;
        u32 flights{}, rounds{};
        ~take_note() {
            if (!rounds || m.frames < log_frames[0] || m.frames > log_frames[1]) return;
            const PPC::core *c = tls_cpu;
            std::fprintf(stderr, "[take] frame %llu thread %d %08x-%08x %s: %.2f ms, %u rounds (%u in flight)%s%s\n", static_cast<unsigned long long>(m.frames),
                         c && c->regs.pir < THREADS ? static_cast<int>(c->regs.pir) : -1, begin, end, kept_direction == 0 ? "read" : kept_direction == 1 ? "write" : "device",
                         1e3 * static_cast<double>(m.host_clock.counter() - began) / static_cast<double>(m.host_clock.counter_hz), rounds, flights, handed ? ", handed over" : "", asked ? ", conversion asked" : "");
        }
    } note{*this, begin, end, began, handed, asked};
    // (A quarter of a millisecond at a time, 50 ms in all, interrupts looked for between.)
    for (;;) {
        u64 wait_for = 0;
        if (take_back_now(begin, end, wait_for)) return true;
        const auto &r = xenos_gpu.cp.renderer;
        const bool coming = wait_for == port::TAKE_UNRECORDED || wait_for == port::TAKE_PUT_OFF;
        if (!wait_for || !r.wait_finished || (coming && !patient)) {
            take_refusals[end - begin > 256u << 12 ? 0 : 1].fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (host_clock.counter_hz && host_clock.counter() - began > host_clock.counter_hz / 20) {
            take_refusals[coming ? wait_for == port::TAKE_PUT_OFF ? 3 : 2 : 4].fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        // Its newest resolve in the batch the command processor is still recording: handed over. Its conversion put off: asked
        // for, with a batch. Each once, then the render worker's turn. (Rise of the Tomb Raider's lighting passes export a few KB
        // over memory old pictures had covered; released whole, the pictures' joined copies took 37 MB and ~15 ms a time.)
        if (bool &once = wait_for == port::TAKE_PUT_OFF ? asked : handed; coming && !once) {
            if (threaded)
                while (!gpu_mutex.try_lock()) {
                    give_way();
                    std::this_thread::sleep_for(std::chrono::microseconds(50));
                }
            else gpu_mutex.lock();
            const std::unique_lock held(gpu_mutex, std::adopt_lock);
            once = true;
            ++note.rounds;
            xenos_gpu.cp.hand_kept(begin, end, wait_for == port::TAKE_PUT_OFF);
            continue;
        }
        ++note.rounds, note.flights += !coming;
        give_way();
        if (!coming) pass_turn(begin, wait_for, began);
        if (coming) std::this_thread::sleep_for(std::chrono::microseconds(50));
        else r.wait_finished(r.context, wait_for, 250);
    }
}

void core::note_register_wait(u32 offset, bool write, u64 ticks) {
    const PPC::core *c = tls_cpu;
    if (!c || c->regs.pir >= THREADS || !host_clock.counter_hz) return;
    const std::lock_guard held(register_waits_lock);
    register_wait &w = register_waits[offset | write][c->regs.pir];
    ++w.count, w.ticks += ticks, w.worst = std::max(w.worst, ticks), w.over_1ms += ticks > host_clock.counter_hz / 1000;
}

void core::give_way() {
    static const bool off = test_env("XBOX360_GIVE_WAY") && test_env("XBOX360_GIVE_WAY")[0] == '0';
    PPC::core *const c = tls_cpu;
    // A CPU's own access to RAM only: one that reached a device is part done (a disc's transfer, started by the store).
    if (off || kept_direction == 2 || !c || !c->abandonable || !c->mem.external_check || !(c->regs.msr & PPC::MSR_EE) || !free_running.load(std::memory_order_acquire)) return;
    if (dec_local) c->check_live_dec();
    if (iic.deliverable(c->regs.pir) == IIC::VECTOR_NONE && !std::atomic_ref<bool>(c->dec_pending).load(std::memory_order_acquire)) return;
    // The interrupt's return address is the instruction itself.
    const u64 next = c->regs.pc, taken = c->interrupts_taken;
    c->regs.pc = c->cia;
    c->mem.external_check(c->mem.ctx, *c);
    if (c->interrupts_taken == taken) {
        c->regs.pc = next;
        return;
    }
    gave_way.fetch_add(1, std::memory_order_relaxed);
    throw PPC::interrupt_taken{};
}

// The core's turn to its other thread, where that has work: this one parks for a moment (as native_call::yield_now's does), its
// access abandoned, and makes it again after. Waiting here, it would hold the one host thread the two share: Far Cry 3 has three
// threads, one a core, read the same small resolve each picture and wait 10 to 14 ms for it, and nothing else of the game ran.
// It is passed by till that batch is done (free_turn). Not with interrupts off: what it holds then, the other may spin for.
// XBOX360_TAKE_PARK_US: how often the batch is asked for (250; 0: no parks).
void core::pass_turn(u32 begin, u64 submission, u64 began) {
    static const u64 us = test_env("XBOX360_TAKE_PARK_US") ? std::strtoull(test_env("XBOX360_TAKE_PARK_US"), nullptr, 0) : 250;
    PPC::core *const c = tls_cpu;
    if (!us || !core_mode || kept_direction == 2 || !c || !c->abandonable || !(c->regs.msr & PPC::MSR_EE) || !free_running.load(std::memory_order_acquire)) return;
    const u32 t = c->regs.pir;
    if (t >= THREADS || !shares_core(t) || tls_core != static_cast<int>(worker_of(t)) || park_until[t]) return;
    if (!core_runnable[t ^ 1] && !free_bells[t ^ 1].rung.load(std::memory_order_seq_cst)) return;
    const u64 now = host_clock.counter();
    park_began[t] = now;
    take_look = host_clock.counter_hz * us / 1'000'000;
    park_until[t] = now + take_look;
    take_since[t] = began, take_of[t] = begin, take_wait[t] = submission;
    yield_parked.fetch_or(1u << t, std::memory_order_seq_cst);
    ci.leave_soon();
    c->regs.pc = c->cia;
    turns_passed.fetch_add(1, std::memory_order_relaxed);
    throw PPC::interrupt_taken{};
}

void core::page_story(u32 physical, char *out, size_t size) {
    if (!size) return;
    out[0] = 0;
    if (physical >= RAM_SIZE) return;
    size_t at = 0;
    const auto say = [&](const char *format, auto... values) {
        if (at < size) at += static_cast<size_t>(std::max(0, std::snprintf(out + at, size - at, format, values...)));
    };
    const u32 page = physical & ~0xfffu;
    say("page %08x at frame %llu: %s", page, static_cast<unsigned long long>(frames), kept_page(page) ? "kept on the GPU" : "RAM's own");
    {
        const std::lock_guard held(kept_lock);
        const auto latest = [&](const kept_events &of, const char *none, const char *what) {
            for (u64 n = 0; n < std::min<u64>(of.made, of.ring.size()); ++n) {
                const kept_event &e = of.ring[(of.made - 1 - n) % of.ring.size()];
                if (e.begin >= page + 4096 || e.end <= page) continue;
                say("; %s %08x-%08x in frame %llu (resolve %llu)", what ? what : e.taken ? "last taken back" : "last released", e.begin, e.end,
                    static_cast<unsigned long long>(e.frame), static_cast<unsigned long long>(e.serial));
                return;
            }
            say("; %s of the last %llu", none, static_cast<unsigned long long>(std::min<u64>(of.made, of.ring.size())));
        };
        latest(keeps, "no resolve kept over it", "last resolve kept over it");
        latest(leaves, "in no range released or taken back", nullptr);
    }
    char audit[256]{};
    if (ram_in_layer) PPC::host_mmu::write_log_audit(page, audit, sizeof audit);
    if (jsm::g_ram_write_log.active()) {
        const auto h = jsm::g_ram_write_log.history(ram + page);
        say("; %s; writes: mark %llu, noted %llu, folded %llu (session %u of %u), armed %llu, stored %llu", audit, static_cast<unsigned long long>(h.mark),
            static_cast<unsigned long long>(h.noted), static_cast<unsigned long long>(h.folded), h.fold_session, h.session,
            static_cast<unsigned long long>(h.armed), static_cast<unsigned long long>(h.stored));
    }
}

bool core::take_back_now(u32 begin, u32 end, u64 &wait_for) {
    constexpr u32 MOST = 256; // pages at a time: a wider range is a surface's, better released whole
    static const bool off = test_env("XBOX360_TAKE_BACK") && test_env("XBOX360_TAKE_BACK")[0] == '0';
    const auto &r = xenos_gpu.cp.renderer;
    if (off || !r.take_back || end <= begin || begin >= RAM_SIZE) return false;
    const u32 first = begin >> 12, last = static_cast<u32>(std::min<u64>(u64{end} - 1, RAM_SIZE - 1) >> 12);
    if (last - first >= MOST) return false;
    std::array<u32, MOST> pages;
    std::array<u64, MOST> serials;
    std::array<bool, MOST> done{};
    const std::lock_guard held(kept_lock);
    u32 n = 0;
    for (u32 page = first; page <= last; ++page)
        if ((kept_bits[page >> 6].load(std::memory_order_acquire) >> (page & 63)) & 1)
            pages[n] = page << 12, serials[n++] = kept_serials[page].load(std::memory_order_relaxed);
    if (!n) return true;
    r.take_back(r.context, ram, pages.data(), serials.data(), n, done.data(), &wait_for);
    u32 got = 0;
    for (u32 i = 0; i < n; ++i)
        if (done[i]) {
            const u32 page = pages[i] >> 12;
            const u64 bit = u64{1} << (page & 63);
            taken_bits[page >> 6] |= bit;
            // Its bytes are in RAM: seen so by whoever sees it trapped no more.
            kept_bits[page >> 6].fetch_and(~bit, std::memory_order_acq_rel);
            kept_count.fetch_sub(1, std::memory_order_acq_rel);
            ++got;
        }
    pages_taken_back.fetch_add(got, std::memory_order_relaxed);
    if (got) leaves.add({begin, end, frames, serials[0], true});
    if (got < n) takes_refused.fetch_add(1, std::memory_order_relaxed);
    return got == n;
}

// The calling thread's access at page `first` is served: where it ran on from the pages an earlier one of its took, more
// pages after it, twice as many each time (to 1 MB), so a CPU that goes through a whole surface stops a few times, not
// once a page; one that touches a page here and there takes that page alone. Each thread follows four such runs (a copy
// reads one and writes another). Only pages the GPU has finished; none waited for. XBOX360_TAKE_RUN=0: none.
void core::take_ahead(u32 first) {
    static const bool off = test_env("XBOX360_TAKE_RUN") && test_env("XBOX360_TAKE_RUN")[0] == '0';
    if (off) return;
    struct run {
        u32 next{~0u}, pages{};
        u64 used{};
    };
    static thread_local std::array<run, 4> runs;
    static thread_local u64 clock = 0;
    run *r = nullptr;
    for (auto &k : runs)
        if (k.next == first) r = &k;
    if (r) {
        r->pages = std::min(r->pages * 2, 256u);
        const u64 before = pages_taken_back.load(std::memory_order_relaxed);
        u64 wait_for = 0;
        take_back_now((first + 1) << 12, static_cast<u32>(std::min<u64>(u64{first + r->pages} << 12, RAM_SIZE)), wait_for);
        takes_run_on.fetch_add(1, std::memory_order_relaxed);
        pages_ahead.fetch_add(pages_taken_back.load(std::memory_order_relaxed) - before, std::memory_order_relaxed);
    } else {
        r = &*std::min_element(runs.begin(), runs.end(), [](const run &a, const run &b) { return a.used < b.used; });
        r->pages = 1;
    }
    r->used = ++clock;
    // Where it will stop next, if it runs on: the first page still kept.
    r->next = first + 1;
    while (r->next < first + 256 && r->next < RAM_SIZE >> 12 && !kept_page(r->next << 12)) ++r->next;
}

void core::settle_kept_now(u32 physical, u32 bytes) {
    kept_traps.fetch_add(1, std::memory_order_relaxed);
    if (const u64 f = frames; traps_frame.exchange(f, std::memory_order_relaxed) != f) traps_now.store(0, std::memory_order_relaxed);
    if (const u32 n = traps_now.fetch_add(1, std::memory_order_relaxed) + 1; n > traps_most.load(std::memory_order_relaxed))
        traps_most.store(n, std::memory_order_relaxed), traps_most_frame.store(frames, std::memory_order_relaxed);
    // Each stretch the thread stands here with no interrupt taken, one ended by an interrupt (give_way's throw) too.
    struct pause_note {
        core &m;
        u64 from;
        ~pause_note() {
            if (const PPC::core *c = tls_cpu; c && c->regs.pir < THREADS && m.host_clock.counter_hz)
                m.pause_from[c->regs.pir] = 0, m.pauses[c->regs.pir].note(m.mc_per_tick.floor(m.host_clock.counter() - from), m.frames);
        }
    } pause{*this, host_clock.counter()};
    if (const PPC::core *c = tls_cpu; c && c->regs.pir < THREADS) pause_from[c->regs.pir] = pause.from;
    // XBOX360_KEPT_LOG=from_frame (a debugging aid): each CPU or device access that reaches a resolve kept on the
    // GPU, from that frame on: what reads the GPU's output, and from where (the first 4000).
    static const u64 kept_log_from = test_env("XBOX360_KEPT_LOG") ? std::strtoull(test_env("XBOX360_KEPT_LOG"), nullptr, 0) : 0;
    static std::atomic<u32> kept_logged{0};
    // (Said as it is served or given up to an interrupt: how long it stood there.)
    struct access_note {
        core &m;
        u32 physical, bytes;
        u64 from;
        bool on;
        ~access_note() {
            if (!on) return;
            const PPC::core &c = m.cpu();
            const bool cpu_own = kept_direction != 2;
            const auto &origins = kept_origins();
            const kept_origin o = (physical >> 12) < origins.size() ? origins[physical >> 12] : kept_origin{};
            std::fprintf(stderr, "[kept access] frame %llu thread %u pc %08llx lr %08llx: %s %u bytes at %08x, %.2f ms; a resolve to %08x-%08x at frame %llu\n", static_cast<unsigned long long>(m.frames),
                         static_cast<unsigned>(&c - m.threads.data()), static_cast<unsigned long long>(c.cia), static_cast<unsigned long long>(c.regs.lr),
                         !cpu_own ? "device" : kept_direction ? "write" : "read", bytes, physical,
                         1e3 * static_cast<double>(m.host_clock.counter() - from) / static_cast<double>(std::max<u64>(m.host_clock.counter_hz, 1)), o.begin, o.end,
                         static_cast<unsigned long long>(o.frame));
        }
    } said{*this, physical, bytes, host_clock.counter(),
           kept_log_from && frames >= kept_log_from && kept_logged.fetch_add(1, std::memory_order_relaxed) < 4000};
    const u32 begin = physical & ~0xfffu;
    const u32 end = static_cast<u32>(std::min<u64>((u64{physical} + bytes + 0xfff) & ~u64{0xfff}, RAM_SIZE));
    char why[240];
    bool ok;
    // Where the time goes: its pages waited for, the GPU's lock, the release under it.
    struct stage_note {
        std::array<std::atomic<u64>, 3> &ticks;
        u64 from;
        u32 stage;
        void next() {
            const u64 now = machine_lock::ticks();
            ticks[stage].fetch_add(now - from, std::memory_order_relaxed);
            from = now, ++stage;
        }
        ~stage_note() { if (stage < 3) next(); }
    } stages{pause_stages, machine_lock::ticks(), 0};
    if (take_back(begin, end)) ok = true, take_ahead((end - 1) >> 12);
    else {
        // (Another thread may hold the GPU's lock long: interrupts taken meanwhile.)
        stages.next();
        if (threaded)
            for (u32 n = 0; n < 2000 && !gpu_mutex.try_lock(); ++n) {
                give_way();
                std::this_thread::sleep_for(std::chrono::microseconds(50));
                if (n == 1999) gpu_mutex.lock();
            }
        else gpu_mutex.lock();
        const std::unique_lock held(gpu_mutex, std::adopt_lock);
        stages.next();
        ok = xenos_gpu.cp.release_kept(begin, end, why, sizeof why);
    }
    if (!ok) {
        const machine_guard guard(*this);
        cpu().stop("%s", why);
    }
}

// The bytes of a plain-memory region, or nullptr for registers and unmapped space.
u8 *core::bytes_at(const translation &t, u32 size, bool writing) {
    if (t.what == translation::kind::ram) {
        if (!ram || t.physical + size > RAM_SIZE) return nullptr;
        const struct direction {
            direction(bool w) { kept_direction = w; }
            ~direction() { kept_direction = 2; } // (left by give_way's throw too)
        } held(writing);
        settle_kept(static_cast<u32>(t.physical), size); // a resolve kept on the GPU there: into RAM first
        return ram + t.physical;
    }
    if (t.what != translation::kind::other) return nullptr;
    const u64 physical = t.physical;
    if (physical >= SRAM_BASE && physical + size <= SRAM_BASE + SRAM_SIZE) return sram.data() + (physical - SRAM_BASE);
    if (!writing && physical >= ROM_BASE && physical + size <= ROM_BASE + rom.size()) {
        const u32 at = static_cast<u32>(physical - ROM_BASE);
        for (const span_t &k : rom_known)
            if (at >= k.begin && at + size <= k.end) return rom.data() + at;
    }
    // The flash window reads the logical bytes; writes go through the controller's registers.
    if (u32 io{}; !writing && io_window(physical, size, io) && io >= NAND_IO && io + size <= NAND_IO + nand.size())
        return nand.data() + (io - NAND_IO);
    return nullptr;
}

namespace {
// XBOX360_DISK_CENSUS=1: each place (direction, first sector, sectors) the hard disk was asked for, and how often.
struct disk_place {
    u64 times{}, first_frame{}, last_frame{};
};
std::mutex disk_places_lock;
std::map<std::array<u32, 3>, disk_place> disk_places;
void disk_census(u32 way, u32 lba, u32 count, u64 frame) {
    static const bool on = test_env("XBOX360_DISK_CENSUS") != nullptr;
    if (!on) return;
    const std::lock_guard held(disk_places_lock);
    disk_place &p = disk_places[{way, lba, count}];
    if (!p.times++) p.first_frame = frame;
    p.last_frame = frame;
}
} // namespace

void core::print_disk_census() const {
    const std::lock_guard held(disk_places_lock);
    if (disk_places.empty()) return;
    std::vector<std::pair<u64, std::array<u32, 3>>> most;
    std::map<u32, u64> sizes[2];
    for (const auto &[at, p] : disk_places) most.emplace_back(p.times, at), sizes[at[0]][at[2]] += p.times;
    std::sort(most.rbegin(), most.rend());
    std::fprintf(stderr, "[xbox360 disk] %zu places; reads by sectors:", disk_places.size());
    for (const auto &[n, times] : sizes[0]) std::fprintf(stderr, " %u x%llu", n, static_cast<unsigned long long>(times));
    std::fprintf(stderr, "; writes:");
    for (const auto &[n, times] : sizes[1]) std::fprintf(stderr, " %u x%llu", n, static_cast<unsigned long long>(times));
    std::fprintf(stderr, "\n");
    for (size_t i = 0; i < most.size() && i < 30; ++i) {
        const disk_place &p = disk_places[most[i].second];
        std::fprintf(stderr, "[xbox360 disk]   %s sector %08x, %u sectors: %llu times, frames %llu to %llu\n", most[i].second[0] ? "write" : "read",
                     most[i].second[1], most[i].second[2], static_cast<unsigned long long>(p.times), static_cast<unsigned long long>(p.first_frame),
                     static_cast<unsigned long long>(p.last_frame));
    }
}

// A SATA port's registers (xbox360_sata.h). Its registers are little-endian; after each access the
// port moves any DMA it is ready for, through RAM, and its interrupt is noted.
bool core::sata_access(SATA::port &port, u32 bar, u32 offset, u32 io, u32 size, bool writing, u64 &value) {
    const char *why = "";
    const bool in_cdb = port.drive.cdb_phase; // before the write that may end it
    struct access_time {
        disk_use *u;
        u64 from;
        ~access_time() {
            if (!u) return;
            u->accesses.fetch_add(1, std::memory_order_relaxed);
            u->ticks.fetch_add(emu_rdtsc() - from, std::memory_order_relaxed);
        }
    } timed{&port == &sata_hdd ? &disk_used : nullptr, emu_rdtsc()};
    if (&port == &sata_hdd && writing && bar == 0 && offset == 7)
        if (const u32 command = static_cast<u32>(swap_lanes(value, size)) & 0xff; command == 0xc8 || command == 0xca) {
            const u32 way = command == 0xca, count = port.drive.sec_count ? port.drive.sec_count : 256;
            disk_used.commands[way].fetch_add(1, std::memory_order_relaxed);
            disk_used.sectors[way].fetch_add(count, std::memory_order_relaxed);
            disk_census(way, (u32{port.drive.drvhead} & 0xf) << 24 | u32{port.drive.lba2} << 16 | u32{port.drive.lba1} << 8 | port.drive.lba0, count,
                        xenos_gpu.cp.frame.load(std::memory_order_relaxed));
        }
    const u64 sent_at = in_cdb && &port == &sata_dvd ? emu_rdtsc() : 0;
    const bool ok = writing ? port.write(bar, offset, size, swap_lanes(value, size), why) : port.read(bar, offset, size, value, why);
    if (sent_at && !port.drive.cdb_phase && port.drive.cdb[0] == 0x28) {
        disc_used.commands[0].fetch_add(1, std::memory_order_relaxed);
        disc_used.sectors[0].fetch_add(4 * (u64{port.drive.cdb[7]} << 8 | port.drive.cdb[8]), std::memory_order_relaxed);
        disc_used.ticks.fetch_add(emu_rdtsc() - sent_at, std::memory_order_relaxed);
    }
    if (!ok) {
        cpu().stop("%s of %u bytes at I/O %08x: SATA %s BAR%u +0x%x: %s", writing ? "write" : "read", size, io, port.name,
                   bar, offset, why);
        return false;
    }
    if (!writing) value = swap_lanes(value, size);
    // XBOX360_DVD_TRACE: who sent each packet command (the drive prints the command itself).
    if (in_cdb && !port.drive.cdb_phase && port.drive.trace_packets) {
        std::fprintf(stderr, "[ATAPI] sent at machine cycle %llu by a thread at pc %08llx lr %08llx\n",
                     static_cast<unsigned long long>(machine_cycles), static_cast<unsigned long long>(cpu().regs.pc),
                     static_cast<unsigned long long>(cpu().regs.lr));
        print_back_chain(cpu().regs.gpr[1]);
    }
    if (sata_trace && writing && bar == 0) {
        const ATA::core &d = port.drive;
        if (offset == 7)
            std::printf("[sata] %s command %02x: features %02x count %02x lba %02x %02x %02x device %02x\n", port.name,
                        static_cast<unsigned>(value & 0xff), d.features, d.sec_count, d.lba0, d.lba1, d.lba2, d.drvhead);
        else if (offset == 0xa)
            std::printf("[sata] %s device control %02x\n", port.name, static_cast<unsigned>(value & 0xff));
        else if (offset == 0 && in_cdb)
            std::printf("[sata] %s packet data %0*llx\n", port.name, static_cast<int>(2 * size),
                        static_cast<unsigned long long>(swap_lanes(value, size)));
    }
    sata_lines[&port == &sata_dvd ? 0 : 1].driver = static_cast<u32>(&cpu() - threads.data());
    if (!sata_paced(port)) sata_move(port, true);
    return true;
}

// The disc read that waited for the host is over (disc_reads): the drive has its data, and it moves if the driver has
// started its transfer already. A drive timed by its bytes counts from now, with those to count.
void core::disc_data_came() {
    if (!sata_dvd.drive.take_late()) return;
    if (drive_timing_mode == 2) sata_delays[0] = {};
    if (!sata_paced(sata_dvd)) sata_move(sata_dvd);
}

// Whether a port's transfer is held for its time (sata_delays), counted from the driver's start of it.
bool core::sata_paced(SATA::port &port) {
    // XBOX360_SATA_DELAY_US=n (a test of timing; none by default): a transfer the driver starts moves,
    // and its interrupt comes, n microseconds of machine time later (advance_machine), not at once.
    static const u64 delay = test_env("XBOX360_SATA_DELAY_US") ? std::strtoull(test_env("XBOX360_SATA_DELAY_US"), nullptr, 0) * 3200 : 0;
    // The DVD's timing (drive_timing_mode: the option's or the title's). Realistic: a transfer held for
    // its staged bytes at the drive's ~12 MB a second of machine time, as a drive reads (Deus Ex streams
    // its files through a 1 MB buffer its game thread drains each frame; with every read at once the
    // buffer filled to its last byte between two drains, and a file starting there got a first chunk
    // of one byte, which its loader reads four bytes of: "Wrong DRM version data 81316b"). Fast: held
    // to just after the request (the next pass of the machine's loop). Instant: moved inside it.
    // XBOX360_DVD_MBPS=n: realistic at n MB a second (0 instant), whatever the option says.
    static const char *const forced_mbps = test_env("XBOX360_DVD_MBPS");
    const u64 dvd_mbps = forced_mbps ? std::strtoull(forced_mbps, nullptr, 0) : drive_timing_mode == 2 ? 12 : 0;
    const bool dvd_fast = !forced_mbps && drive_timing_mode == 1 && &port == &sata_dvd;
    const bool dvd_paced = (dvd_mbps && &port == &sata_dvd) || dvd_fast;
    // The drive's shortest turn: no disc read ends sooner than this after the driver starts its transfer, whatever the
    // mode (machine time, counted from now and not from the timeline's last step, which is up to a millisecond old).
    // A real drive takes a few hundred microseconds over its fastest command; one that answers in none reaches
    // orderings no console has. BioShock 2, at its sign-in: the main thread (priority 13, processor 0) raises a loader
    // thread's priority to 14, sets its processor to 1 (KeSetAffinityThread, 17559: 0x80070378) and lowers it again,
    // while the loader waits for a disc read on processor 0. Where that read ended in between, the loader stood as
    // processor 0's next thread, about to take it from the main thread; the kernel's move of such a thread (0x8007792C)
    // looks for another ready thread to stand in, finds none and names the idle thread; the main thread, lowering its
    // level, gives way to it and goes to processor 0's ready queue, which the idle loop (0x8007588C) reads only when
    // told to. Every processor idle and no picture, in 5 of 24 runs with reads ending at once and 0 of 17 with this
    // hold; it costs the load nothing (10,900 reads in its heaviest 5 s against 10,500; 7,700 at 500 us). The kernel's
    // own flaw, there on a console too, where the read cannot end inside those few microseconds.
    // XBOX360_DVD_MIN_US=n (a test switch; 0: none).
    static const u64 dvd_floor = (test_env("XBOX360_DVD_MIN_US") ? std::strtoull(test_env("XBOX360_DVD_MIN_US"), nullptr, 0) : 250) * 3200;
    // The hard disk's, where the game's row in titles[] has one; the others' commands take none.
    // XBOX360_HDD_MIN_US=n (a test switch): for any game. DVD timing "Instant" has none either.
    static const char *const forced_disk = test_env("XBOX360_HDD_MIN_US");
    const u64 disk_floor = (forced_disk ? std::strtoull(forced_disk, nullptr, 0) : title_disk_us) * 3200;
    const bool disk_paced = &port == &sata_hdd && drive_timing_mode && disk_floor;
    if (delay || dvd_paced || disk_paced) {
        sata_delay &d = sata_delays[&port == &sata_dvd ? 0 : 1];
        if (!(port.dma.command & 1)) {
            d.due = 0;
            d.released = false;
        } else {
            if (!d.due) {
                u64 hold = delay;
                if (dvd_paced && dvd_mbps) {
                    const ATA::core &drive = port.drive;
                    const u64 staged = drive.dma_data.size() > drive.dma_position ? drive.dma_data.size() - drive.dma_position : 0;
                    hold += staged * 3200 / dvd_mbps;
                }
                const bool free = device_thread && free_running.load(std::memory_order_acquire);
                u64 from = machine_cycles;
                if (const u64 floor = dvd_paced ? dvd_floor : disk_paced ? disk_floor : 0) {
                    hold = std::max(hold, floor);
                    if (free) from = std::max(from, rt_machine_at(host_clock.counter()));
                }
                d.due = from + std::max<u64>(hold, 1);
                d.released = false;
                // Free running, the machine's thread sleeps to the next event it knew of, up to a millisecond away (the
                // clock's tick), and this hold ended only there: a transfer the driver started after its data was ready
                // waited that long whatever its hold, and small reads came at ~500 a second (BioShock 2's menu load: 2,500
                // reads of 6 KB in 5 s, two thirds of it idle, no picture for 6.5 s). Rung, it steps the timeline now and
                // sleeps to this hold's end. XBOX360_SATA_WAKE=0 (a test switch): as before.
                static const bool wakes = !(test_env("XBOX360_SATA_WAKE") && test_env("XBOX360_SATA_WAKE")[0] == '0');
                if (wakes && free) free_wake(DEVICE);
            }
            if (!d.released) return true;
        }
    }
    return false;
}

// A SATA port's bus master moves what it is ready to, and its interrupt goes to the PCI line. Called at every access to the
// port's registers, ~16 a command, most with nothing to move; timed by the counter (the host's steady clock takes ~0.6 us
// in the VM: Red Dead Redemption copies its disc to the hard disk by ~3,500 commands a second as it plays, and its busiest
// thread spent 6% of its time asking the time here).
void core::sata_move(SATA::port &port, bool driver) {
    const u64 t0 = blank_trail_now.on ? host_clock.counter() : 0;
    const bool moves = (port.dma.status & 1) && (port.dma.command & 1) && port.drive.dma_pending;
    if (moves) sata_transfer(port);
    if (t0) {
        // (XBOX360_VBLANK_LOG=2: a move of over a millisecond, for the timeline's long steps.)
        const u64 t1 = host_clock.counter();
        if (t1 - t0 > host_clock.counter_hz / 1000)
            std::fprintf(stderr, "[long move] %s: %.2f ms in the transfer (moves %d, %u bytes staged, at %u)\n", port.name,
                         static_cast<double>(t1 - t0) * 1e3 / static_cast<double>(host_clock.counter_hz), moves ? 1 : 0,
                         static_cast<unsigned>(port.drive.dma_data.size()), static_cast<unsigned>(port.drive.dma_position));
    }
    if (port.irq_rose()) {
        if (sata_trace) std::printf("[sata] %s interrupt (status %02x)\n", port.name, port.drive.status);
        const u32 n = &port == &sata_dvd ? 0 : 1;
        sata_line &l = sata_lines[n];
        // 5 us: sata_answer's look at the driver decides, not the time, and at 30 the device thread woken here slept once
        // more until it was over (Red Dead Redemption's installing, commands a second: 4,300-4,400 with the line rising
        // in the access, 3,600-3,800 at 5 us, 2,700 at 30). XBOX360_SATA_ANSWER_US=n (a test switch; 0: in the access).
        static const u64 answer = (test_env("XBOX360_SATA_ANSWER_US") ? std::strtoull(test_env("XBOX360_SATA_ANSWER_US"), nullptr, 0) : 5) * 3200;
        if (!answer) {
            pci_interrupt(n + 1);
            return;
        }
        const bool free = device_thread && free_running.load(std::memory_order_acquire);
        const u64 now = free ? std::max(machine_cycles, rt_machine_at(host_clock.counter())) : machine_cycles;
        // (One still waiting keeps its time: sata_answer's limit counts from the first.)
        if (!l.due) l.rose = now;
        l.due = std::max<u64>(now + (driver ? answer : 0), 1);
        if (driver && free) free_wake(DEVICE);
    }
}

// A port's interrupt reaches its line (advance_machine, when it is due). A drive answers a command some time after the store
// that gives it; one that answers inside the store reaches orderings no console has. The kernel's drivers give their
// commands with the interrupt object's lock held, at the interrupt's own level, and the interrupt goes to another
// thread. Far Cry 3, starting: thread 2 calls every other thread (KeFlush*: an IPI of priority 0x78, sent at a low level)
// and waits for all of them to come; thread 4 gives the DVD drive a packet command; the drive's interrupt lands on
// thread 2, whose dispatcher (0x80076268) spins on the lock thread 4 holds; and thread 4 takes the call (0x80078694)
// before it lets go of the lock. Every thread waits for another for good.
// The time alone leaves that open to a host that stops the driver's thread for longer, so an interrupt that is due waits on
// while that thread's task priority still masks it, as it does from the lock's taking to its release: a console's driver is
// long out of there. Not for ever: 100 ms, reported.
void core::sata_answer(u32 n) {
    static constexpr u64 AGAIN = 30 * 3200, LIMIT = 100'000 * 3200;
    sata_line &l = sata_lines[n];
    // The driver read the drive's status before the line rose: INTRQ has fallen again, no interrupt. (A command that ends
    // while the one before still waits here renews its time: one line, high for both.)
    if (const ATA::core &d = (n ? sata_hdd : sata_dvd).drive; !d.irq || (d.devctl & 0x02)) {
        l.due = 0;
        ++l.taken_back;
        return;
    }
    u32 route{};
    if (pci_bridge.peek(0x10 + (n + 1) * 4, route) && IIC::priority(iic.blocks[l.driver]) >= ((route & 0x3f) << 2)) {
        if (machine_cycles - l.rose < LIMIT) {
            l.due = machine_cycles + AGAIN;
            ++l.put_off;
            return;
        }
        report_unmodelled("xbox360 SATA", "a drive's interrupt waited 100 ms for its driver's thread to lower its priority: raised (by port)", n);
    }
    l.due = 0;
    const bool free = device_thread && free_running.load(std::memory_order_acquire);
    const u64 now = free ? std::max(machine_cycles, rt_machine_at(host_clock.counter())) : machine_cycles, took = now - std::min(now, l.rose);
    ++l.raised;
    l.cycles += took;
    l.worst = std::max(l.worst, took);
    pci_interrupt(n + 1);
}

void core::sata_transfer(SATA::port &port) {
    const ATA::bus_master::memory mem{this,
        [](void *ctx, u64 address, u8 *out, u32 bytes) {
            auto *m = static_cast<core *>(ctx);
            if (!m->ram || address + bytes > RAM_SIZE) return false;
            m->settle_kept(static_cast<u32>(address), bytes);
            std::memcpy(out, m->ram + address, bytes);
            return true;
        },
        [](void *ctx, u64 address, const u8 *in, u32 bytes) {
            auto *m = static_cast<core *>(ctx);
            if (!m->ram || address + bytes > RAM_SIZE) return false;
            m->settle_kept(static_cast<u32>(address), bytes);
            std::memcpy(m->ram + address, in, bytes);
            // A store from the emulator's own code, which the RAM write log's protection does not
            // see: noted (a texture streamed from disc is read by the GPU after it).
            jsm::g_ram_write_log.note(m->ram + address, bytes);
            XENOS::note_device_write(static_cast<u32>(address), static_cast<u32>(address + bytes));
            m->xenos_gpu.cp.drives_read.fetch_add(bytes, std::memory_order_relaxed);
            return true;
        }};
    const u64 started = emu_rdtsc();
    port.run_dma(mem);
    if (blank_trail_now.on && (emu_rdtsc() - started) * 1000 / emu_rdtsc_hz() >= 1)
        std::fprintf(stderr, "[long move] %s: run_dma itself %.2f ms\n", port.name, static_cast<double>(emu_rdtsc() - started) * 1e3 / static_cast<double>(emu_rdtsc_hz()));
    {
        const u64 ns = (emu_rdtsc() - started) * 1'000'000'000 / emu_rdtsc_hz();
        sata_hold &h = sata_holds[&port == &sata_dvd ? 0 : 1];
        h.moves.fetch_add(1, std::memory_order_relaxed);
        h.ns.fetch_add(ns, std::memory_order_relaxed);
        for (u64 worst = h.worst_ns.load(std::memory_order_relaxed); ns > worst && !h.worst_ns.compare_exchange_weak(worst, ns);) {}
        if (ns > 1'000'000) h.over_1ms.fetch_add(1, std::memory_order_relaxed);
        if (ns > 5'000'000) {
            // Each long one (the first 500), to set beside a stutter in a recording: its port, how long,
            // the guest thread it held, and the wall clock's time.
            if (h.over_5ms.fetch_add(1, std::memory_order_relaxed) < 500) {
                char stamp[16];
                wall_stamp(stamp);
                std::fprintf(stderr, "[xbox360] %s SATA %s transfer held guest thread %u for %.1f ms\n", stamp, port.name,
                             static_cast<unsigned>(&cpu() - threads.data()), ns / 1e6);
            }
        }
    }
}

// The Fast Ethernet controller's registers (xbox360_ethernet.h), little-endian.
bool core::ethernet_access(u32 offset, u32 io, u32 size, bool writing, u64 &value) {
    char why[240];
    u32 v = writing ? static_cast<u32>(swap_lanes(value, size)) : 0;
    const bool ok = writing ? ethernet.write(offset, size, v, why, sizeof why) : ethernet.read(offset, size, v, why, sizeof why);
    if (!ok) {
        cpu().stop("%s of %u bytes at I/O %08x: %s", writing ? "write" : "read", size, io, why);
        return false;
    }
    if (!writing) value = swap_lanes(v, size);
    return true;
}

// An OHCI controller's registers (component/usb/ohci.h), little-endian, 32-bit only.
bool core::ohci_access(u32 which, u32 offset, u32 io, u32 size, bool writing, u64 &value) {
    ::USB::OHCI::core &h = ohci[which];
    u32 v = writing ? static_cast<u32>(swap_lanes(value, size)) : 0;
    const bool ok = writing ? h.write(offset, static_cast<u8>(size), v) : h.read(offset, static_cast<u8>(size), v, machine_cycles);
    if (!ok) {
        cpu().stop("%s of %u bytes at I/O %08x: PCI USB OHCI %u BAR0 +0x%x: %s", writing ? "write" : "read", size, io, which,
                   offset, size != 4 ? "OHCI registers take 32-bit accesses" : "an OHCI register not modelled");
        return false;
    }
    if (!writing) value = swap_lanes(v, size);
    // A doorbell (HcCommandStatus CLF, BLF) is taken up at once, as hardware takes it within the frame.
    if (writing && offset == 0x08 && h.operational() && ohci_bus_master(which)) h.service_lists(ohci_memory());
    ohci_interrupt(which);
    return true;
}

// Whether an OHCI controller may reach memory: its PCI command register's bus master enable.
bool core::ohci_bus_master(u32 which) const {
    for (const auto &f : pci.functions)
        if (f.bus == 1 && f.device == (which ? 5 : 4) && f.fn == 0) return (f.command & 4) != 0;
    return false;
}

::USB::OHCI::memory core::ohci_memory() {
    return {this,
            [](void *ctx, u32 address, void *data, u32 size) {
                auto *m = static_cast<core *>(ctx);
                if (!m->ram || static_cast<u64>(address) + size > RAM_SIZE) return false;
                m->settle_kept(address, size);
                std::memcpy(data, m->ram + address, size);
                return true;
            },
            [](void *ctx, u32 address, const void *data, u32 size) {
                auto *m = static_cast<core *>(ctx);
                if (!m->ram || static_cast<u64>(address) + size > RAM_SIZE) return false;
                m->settle_kept(address, size);
                std::memcpy(m->ram + address, data, size);
                jsm::g_ram_write_log.note(m->ram + address, size);
                return true;
            }};
}

void core::ohci_frames() {
    for (u32 i = 0; i < ohci.size(); ++i) {
        ::USB::OHCI::core &h = ohci[i];
        if (h.operational() && ohci_bus_master(i)) h.run_frame(ohci_memory());
        h.next_frame = h.operational() ? (machine_cycles / CLOCK_PERIOD + 1) * CLOCK_PERIOD : 0;
        ohci_interrupt(i);
    }
}

void core::ohci_interrupt(u32 which) {
    pci_line(which ? 6 : 4, ohci[which].irq(), ohci_irq[which]);
}

// The audio engines read their descriptors from RAM (little-endian words), and hand on the frames
// they play (audio_frame).
AUDIO::memory core::audio_memory() {
    return {this,
            [](void *ctx, u32 physical, u32 &value) {
                auto *m = static_cast<core *>(ctx);
                if (!m->ram || static_cast<u64>(physical) + 4 > RAM_SIZE) return false;
                std::memcpy(&value, m->ram + physical, 4); // the host is little-endian, as the word is
                return true;
            },
            [](void *ctx, u32 engine, u32 value) { static_cast<core *>(ctx)->audio_frame(engine, value); }};
}

// A frame an engine played. The first engine's (the analogue outputs) to the host: two 16-bit
// samples, little-endian, left in the low half (libxenon's sound.c writes "little-endian 16-bit
// stereo PCM" for it; the kernel's own format is taken to be the same: +0xC's fields have no
// source). The second (the digital output) is not heard: the 1888 dashboard sends IEC 61937
// bursts there (sync words F872 and 4E1F, data type 3, a pause: the Dolby Digital path idle).
// XBOX360_AUDIO_TRACE prints each second's peak of each engine and its first words.
void core::audio_frame(u32 engine, u32 value) {
    const i16 left = static_cast<i16>(value & 0xffff), right = static_cast<i16>(value >> 16);
    if (audio_trace) {
        auto &t = audio_stats[engine & 1];
        t.peak = std::max({t.peak, std::abs(static_cast<i32>(left)), std::abs(static_cast<i32>(right))});
        if (t.frames < 16 && t.shown < 4) std::fprintf(stderr, "[xbox360 audio] engine %u word %08x\n", engine, value);
        if (++t.frames == 48000) {
            ++t.shown;
            std::fprintf(stderr, "[xbox360 audio] engine %u: a second's peak %d (frame %llu)\n", engine, t.peak, static_cast<unsigned long long>(frames));
            const u32 shown = t.shown;
            t = {};
            t.shown = shown;
        }
    }
    if (engine || !audio_ring) return;
    report_unmodelled("xbox360 audio", "the first engine's frames to the host as 48 kHz 16-bit little-endian stereo (libxenon's format)");
    audio_ring->push(left / 32768.0f, right / 32768.0f);
}

void core::audio_publish() {
    for (u32 e = 0; e < 2; ++e) std::atomic_ref<u64>(audio_pub[e]).store(swap_lanes(audio.position(e), 4), std::memory_order_release);
}

// The registers native code may do itself (jit::io_spec), free running: each thread's registers at
// the interrupt controller that the kernel uses at every interrupt and IRQL change (doublewords: its
// task priority, +0x08, read and written millions of times a second; the acknowledge, +0x50 read; the
// end of interrupt, +0x60 and +0x68 written, the latter setting the priority too), and the audio
// engines' positions (+0x4, words: the audio driver polls them). Found by the access's translation now
// (thread c's); forgotten at any change.
void core::note_spec_page(PPC::core &c, u64 ea) {
    // Translated pages only (real mode's do not go through the TLB, but for VSID 0, which
    // mapping_changed takes as moved).
    if (!(c.regs.msr & PPC::MSR_DR)) return;
    PPC::core::segment seg;
    PPC::core::tlb_hit hit;
    if (!c.segment_lookup(ea, false, seg) || !c.tlb_translate(seg.vsid, ea, seg.shift, false, hit)) return;
    const u64 page = ea & ~0xfffull;
    const u32 n = std::min(spec_page_count.load(std::memory_order_acquire), SPEC_PAGES);
    for (u32 i = 0; i < n; ++i)
        if (spec_page_ea[i].load(std::memory_order_relaxed) == page) {
            spec_page_physical[i].store((hit.physical & ~0xfffull) | 1, std::memory_order_release);
            return;
        }
    const u32 i = spec_page_count.fetch_add(1, std::memory_order_acq_rel);
    if (i >= SPEC_PAGES) return;
    spec_page_ea[i].store(page, std::memory_order_relaxed);
    spec_page_physical[i].store((hit.physical & ~0xfffull) | 1, std::memory_order_release);
}

bool core::spec_page_moved(u32 t, u64 ea) {
    const u64 page = ea & ~0xfffull;
    const u32 n = std::min(spec_page_count.load(std::memory_order_acquire), SPEC_PAGES);
    for (u32 i = 0; i < n; ++i) {
        if (spec_page_ea[i].load(std::memory_order_relaxed) != page) continue;
        const u64 was = spec_page_physical[i].load(std::memory_order_acquire);
        if (!(was & 1)) return true;
        PPC::core::segment seg;
        PPC::core::tlb_hit hit;
        if (!threads[t].segment_lookup(ea, false, seg) || !threads[t].tlb_translate(seg.vsid, ea, seg.shift, false, hit)) return false;
        return (hit.physical & ~0xfffull) != (was & ~0xfffull);
    }
    return true; // not noted (real mode, or past the list): taken as moved
}

bool core::native_register(PPC::core &c, u64 ea, u32 size, bool store, PPC::jit::io_spec &s) {
    // XBOX360_NO_IO_SPECS=1: none; =iic or =audio: that one's not.
    static const char *off = test_env("XBOX360_NO_IO_SPECS");
    static const bool no_iic = off && (std::strcmp(off, "audio") != 0), no_audio = off && (std::strcmp(off, "iic") != 0);
    PPC::core *was = running;
    if (!tls_cpu) running = &c;
    const translation t = translate(ea, store ? access::write : access::read);
    if (t.what == translation::kind::fault || t.what == translation::kind::ram) {
        running = was;
        return false;
    }
    const u64 physical = t.physical;
    const u32 reg = static_cast<u32>((physical - IIC::BASE) % IIC::BLOCK);
    using spec = PPC::jit::io_spec;
    const spec::kind_t kind = physical < IIC::BASE || physical >= IIC::BASE + THREADS * IIC::BLOCK || size != 8 ? spec::NONE
                              : reg == 0x08                  ? (store ? spec::PRIORITY : spec::READ)
                              : reg == 0x50 && !store        ? spec::ACK
                              : reg == 0x60 && store         ? spec::EOI
                              : reg == 0x68 && store         ? spec::PRIORITY
                                                             : spec::NONE;
    if (!no_iic && kind != spec::NONE) {
        const u32 t0 = static_cast<u32>((physical - IIC::BASE) / IIC::BLOCK);
        auto &b = iic.blocks[t0];
        s.kind = kind;
        s.ea = ea;
        s.word = &b.task_priority;
        s.check = &b.pending; // pending, then fresh: one doubleword
        s.signal = &iic.version[t0];
        s.tally = reg >= 0x50 ? &b.in_service_count : nullptr;
        // The code is the threads' alike, each reaching its own block: where all six blocks lie at
        // addresses a block apart as they do in RAM (as the kernel maps them), the run of six.
        const u64 first = ea - u64{t0} * IIC::BLOCK;
        bool linear = ea >= u64{t0} * IIC::BLOCK;
        for (u32 i = 0; linear && i < THREADS; ++i) {
            const translation u = translate(first + u64{i} * IIC::BLOCK, store ? access::write : access::read);
            linear = u.what != translation::kind::fault && u.what != translation::kind::ram && u.physical == IIC::BASE + u64{i} * IIC::BLOCK + reg;
        }
        if (linear) {
            s.ea = first;
            s.word = &iic.blocks[0].task_priority;
            s.check = &iic.blocks[0].pending;
            s.signal = &iic.version[0];
            s.tally = reg >= 0x50 ? &iic.blocks[0].in_service_count : nullptr;
            s.count = THREADS;
            s.ea_stride = IIC::BLOCK;
            s.word_stride = sizeof(IIC::thread_block);
        }
        running = was;
        return true;
    }
    if (u32 io{}; !no_audio && !store && size == 4 && io_window(physical, 4, io))
        if (const u32 base = audio_io.load(std::memory_order_acquire); base && (io - base == 0x4 || io - base == 0x14)) {
            s.kind = PPC::jit::io_spec::READ;
            s.ea = ea;
            s.word = &audio_pub[(io - base) >> 4];
            running = was;
            return true;
        }
    running = was;
    return false;
}

bool core::audio_interrupt() { return pci_line(12, audio.irq(), audio_irq); }

void core::audio_note(char kind, u32 offset, u32 value, bool raised) {
    if (audio_events.empty() || audio_events_frozen) return;
    if (!audio.engines[0].waiting) {
        audio_wait_since = 0;
    } else if (!audio_wait_since) {
        audio_wait_since = machine_cycles;
    } else if (machine_cycles - audio_wait_since > 320'000'000) {
        audio_events_frozen = true;
        std::fprintf(stderr, "[xbox360] audio engine 0 waiting 100 ms since %llu: its event log stops\n",
                     static_cast<unsigned long long>(audio_wait_since));
        return;
    }
    audio_event &e = audio_events[audio_event_count++ % audio_events.size()];
    e.at = machine_cycles;
    for (u32 i = 0; i < 2; ++i) e.control[i] = audio.engines[i].control, e.position[i] = audio.position(i);
    e.value = value;
    e.pending = IIC::pending(iic.blocks[4]);
    e.priority = static_cast<u8>(IIC::priority(iic.blocks[4]));
    e.kind = static_cast<u8>(kind);
    e.offset = static_cast<u8>(offset);
    e.thread = tls_cpu ? static_cast<u8>(tls_cpu->regs.pir) : 9;
    e.line = static_cast<u8>((audio_irq ? 1 : 0) | (raised ? 2 : 0));
}

// An EHCI controller's registers (component/usb/ehci.h), little-endian, against machine time.
bool core::ehci_access(u32 which, u32 offset, u32 io, u32 size, bool writing, u64 &value) {
    ::USB::EHCI::core &e = ehci[which];
    const char *why = "";
    u32 v = writing ? static_cast<u32>(swap_lanes(value, size)) : 0;
    const bool ok = writing ? e.write(offset, size, v, machine_cycles, why) : e.read(offset, size, v, machine_cycles, why);
    if (!ok) {
        cpu().stop("%s of %u bytes at I/O %08x: PCI USB EHCI %u BAR0 +0x%x: %s", writing ? "write" : "read", size, io, which,
                   offset, why);
        return false;
    }
    if (!writing) value = swap_lanes(v, size);
    ehci_interrupt(which);
    return true;
}

void core::ehci_interrupt(u32 which) {
    pci_line(which ? 7 : 5, ehci[which].irq(), ehci_irq[which]);
}

// A device's interrupt line rising, through the PCI bridge's routing slot (xbox360_bar_registers.cpp,
// pci_bridge): if the slot is enabled, its vector becomes pending at its target threads. The bridge's
// +0xC mask is not modelled: reported. Lines that stay high go through pci_line.
void core::pci_interrupt(u32 slot) {
    u32 route{};
    if (!pci_bridge.peek(0x10 + slot * 4, route) || !(route & 0x800000u)) {
        report_unmodelled("xbox360 PCI bridge", "an interrupt through a routing slot not enabled: dropped (by slot)", slot);
        return;
    }
    report_unmodelled("xbox360 PCI bridge", "the +0xC mask is not applied to interrupts");
    interrupt_wakes(iic.raise(static_cast<u8>((route & 0x3f) << 2), (route >> 8) & 0x3f));
}

// Level sensitivity. Taken edge by edge, a line one status bit kept high while another set lost that
// one for good: BioShock Infinite's launch hung so in most runs, the kernel's audio interrupt clearing
// one engine's status while the other's stayed set, the first engine finishing a descriptor before
// the second was cleared, and the line never falling again (the driver then waited on the engine
// for ever). A line still high asks again once its vector is neither pending nor in service at its
// threads, as a level-sensitive line does after the end of its interrupt; how the bridge does it (a
// message again at the end of interrupt, or a resample) has no source: reported.
bool core::pci_line(u32 slot, bool level, bool &was) {
    const bool rising = level && !was;
    was = level;
    if (rising) {
        pci_interrupt(slot);
        return true;
    }
    if (!level) return false;
    u32 route{};
    if (!pci_bridge.peek(0x10 + slot * 4, route) || !(route & 0x800000u)) return false;
    const u32 targets = iic.reassert(static_cast<u8>((route & 0x3f) << 2), (route >> 8) & 0x3f);
    if (!targets) return false;
    report_unmodelled("xbox360 PCI bridge",
                      "a line still high is raised again once its vector is neither pending nor in service at its threads (level "
                      "sensitivity; the bridge's own mechanism has no source)");
    ++pci_reasserted[slot];
    interrupt_wakes(targets);
    return true;
}

// An access to a modelled device behind a BAR: true when one took it, false with the machine stopped
// where the device refused it, false and running where no modelled device is there.
bool core::bar_access(u32 io, u32 size, bool writing, u64 &value) {
    u32 bar{}, offset{};
    const PCI::function *f = pci.nearest_bar(io, bar, offset);
    if (f && f->bus == 1 && f->fn == 0 && (f->device == 1 || f->device == 2) && bar <= 1)
        return sata_access(f->device == 1 ? sata_dvd : sata_hdd, bar, offset, io, size, writing, value);
    if (f && f->bus == 1 && f->fn == 1 && (f->device == 4 || f->device == 5) && bar == 0)
        return ehci_access(f->device - 4, offset, io, size, writing, value);
    if (f && f->bus == 1 && f->fn == 0 && (f->device == 4 || f->device == 5) && bar == 0)
        return ohci_access(f->device - 4, offset, io, size, writing, value);
    if (f && f->bus == 1 && f->device == 7 && f->fn == 0 && bar == 0) return ethernet_access(offset, io, size, writing, value);
    if (!f || bar != 0) return false;
    enum { pci_bridge_bar, bridge, gpu, flash_bar, audio_bar, smc_bar, xma_bar } device;
    if (f->bus == 0 && f->device == 0 && f->fn == 0) device = pci_bridge_bar;
    else if (f->bus == 0 && f->device == 1 && f->fn == 0) device = bridge;
    else if (f->bus == 0 && f->device == 2 && f->fn == 0) device = gpu;
    else if (f->bus == 1 && f->device == 8 && f->fn == 0) device = flash_bar;
    else if (f->bus == 1 && f->device == 9 && f->fn == 0) device = audio_bar;
    else if (f->bus == 1 && f->device == 10 && f->fn == 0) device = smc_bar;
    else if (f->bus == 1 && f->device == 0 && f->fn == 0) device = xma_bar;
    else return false;
    if (f->bus == 1) report_unmodelled("xbox360 PCI", "bus 1 reached without the host bridge's address windows");
    char why[200];
    if (size != 4) {
        cpu().stop("a %u-byte %s at I/O %08x: PCI %s BAR0 +0x%x takes 32-bit accesses only here", size,
                 writing ? "write" : "read", io, f->name, offset);
        return false;
    }
    bool ok;
    // The audio controller's: its own lock too (its reads take only that: load_translated), and its
    // BAR0 noted for them.
    std::optional<audio_guard> audio_held;
    if (device == audio_bar) {
        if (bar == 0) audio_io.store(io - offset, std::memory_order_release);
        audio_held.emplace(*this);
    }
    std::optional<xma_guard> xma_held;
    if (device == xma_bar) {
        xma_io.store(io - offset, std::memory_order_release);
        xma_held.emplace(*this);
    }
    std::optional<gpu_guard> gpu_held;
    if (device == gpu) {
        if (bar == 0) {
            gpu_io_end.store(pci.base_above(io - offset), std::memory_order_relaxed);
            gpu_io.store(io - offset, std::memory_order_release);
        }
        gpu_held.emplace(*this);
    }
    if (device == flash_bar) {
        sfcx.flash = &nand_physical;
        sfcx.window = &nand;
        sfcx.ram = ram;
        sfcx.ram_size = ram ? RAM_SIZE : 0;
        sfcx.settle_context = this;
        sfcx.settle_ram = [](void *m, u32 physical, u32 bytes) { static_cast<core *>(m)->settle_kept(physical, bytes); };
    }
    if (device == xma_bar) {
        ok = xma_access(offset, writing, value, why, sizeof why);
        if (!ok) cpu().stop("%s at I/O %08x: %s", writing ? "write" : "read", io, why);
        return ok;
    }
    if (writing) {
        const u32 reg = static_cast<u32>(swap_lanes(value, 4));
        ok = device == pci_bridge_bar ? pci_bridge.write(offset, reg, why, sizeof why)
             : device == bridge ? xenos_bridge.write(offset, reg, why, sizeof why)
             : device == gpu  ? xenos_gpu.write(offset, reg, why, sizeof why)
             : device == flash_bar ? sfcx.write(offset, reg, why, sizeof why)
             : device == audio_bar ? audio.write(offset, reg, machine_cycles, audio_memory(), why, sizeof why)
                              : smc.write(offset, reg, why, sizeof why);
        // Its clock armed again with a millisecond owed (smc.clock_tick): the next at once.
        if (smc.clock_raise) {
            smc.clock_raise = false;
            pci_interrupt(0);
        }
        // A reply the SMC queued while its SMI interrupt is enabled: routing slot 3.
        if (smc.smi_raise) {
            smc.smi_raise = false;
            pci_interrupt(3);
        }
        if (device == audio_bar) audio_note('w', offset, reg, audio_interrupt());
        // A flash command's completion with its interrupt enabled: routing slot 13.
        if (sfcx.irq_raise) {
            sfcx.irq_raise = false;
            pci_interrupt(13);
        }
    } else {
        u32 reg{};
        ok = device == pci_bridge_bar ? pci_bridge.read(offset, reg, why, sizeof why)
             : device == bridge ? xenos_bridge.read(offset, reg, why, sizeof why)
             : device == gpu  ? xenos_gpu.read(offset, reg, machine_cycles, why, sizeof why)
             : device == flash_bar ? sfcx.read(offset, reg, why, sizeof why)
             : device == audio_bar ? audio.read(offset, reg, machine_cycles, audio_memory(), why, sizeof why)
                              : smc.read(offset, reg, why, sizeof why);
        if (ok) value = swap_lanes(reg, 4);
        if (device == audio_bar) {
            const bool raised = audio_interrupt();
            if ((offset & 0xc) != 0x4) audio_note('r', offset, reg, raised);
        }
    }
    if (device == audio_bar) audio_publish();
    if (!ok) cpu().stop("%s at I/O %08x: %s", writing ? "write" : "read", io, why);
    return ok;
}

// The XMA decoder's registers (xma_guard held): the kicks, stops and running bits are the decoder's (xbox360_xma.h).
bool core::xma_access(u32 offset, bool writing, u64 &value, char *why, size_t why_size, bool *beside) {
    if (xmad.trace) {
        // XBOX360_XMA_TRACE: each place in the guest's code that reaches a decoder register (its
        // thread, pc and link register), the first time only.
        static std::set<std::tuple<u32, bool, u32, u32>> seen;
        const PPC::core &by = cpu();
        const u32 pc = static_cast<u32>(by.regs.pc), lr = static_cast<u32>(by.regs.lr);
        if (seen.size() < 4096 && seen.insert({offset, writing, pc, lr}).second)
            std::fprintf(stderr, "[xma] %s +0x%03x by thread %u pc %08x lr %08x (value %08x)\n", writing ? "write" : "read", offset,
                         static_cast<unsigned>(&by - threads.data()), pc, lr, writing ? static_cast<u32>(swap_lanes(value, 4)) : 0u);
    }
    u32 reg = static_cast<u32>(swap_lanes(value, 4));
    if (writing && offset >= 0x140 && offset <= 0x164 && !(offset & 3)) {
        // A kick: the contexts named run (xbox360_xma.h), served at once, then each millisecond. XBOX360_XMA_KICK=0: from
        // the next millisecond, as before 2026-12-16.
        static const bool at_once = !(test_env("XBOX360_XMA_KICK") && test_env("XBOX360_XMA_KICK")[0] == '0');
        const u32 word = (offset - 0x140) / 4, bits = static_cast<u32>(swap_lanes(value, 4));
        xmad.kick(word, bits);
        if (u32 contexts; at_once && ram && xma.peek(0x0, contexts)) {
            const u64 now = std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire);
            if (beside) *beside = xmad.leave_kicked(word, bits, ram, RAM_SIZE, contexts, now);
            else xmad.serve_kicked(word, bits, ram, RAM_SIZE, contexts, now);
        }
        return true;
    }
    if (writing) {
        // A lock (+0x240-0x264) or clear (+0x280-0x2A4) stops the contexts it names.
        if (!(offset & 3) && ((offset >= 0x240 && offset <= 0x264) || (offset >= 0x280 && offset <= 0x2a4))) {
            u32 array = 0;
            if (!xma.peek(0x0, array)) array = 0;
            const u32 word = (offset - (offset >= 0x280 ? 0x280 : 0x240)) / 4;
            if (ram && array) xmad.serve_pending(word, reg, ram, RAM_SIZE, array, std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire));
            xmad.stop(word, reg, offset >= 0x280, ram, ram ? RAM_SIZE : 0, array);
        }
        return xma.write(offset, reg, why, why_size);
    }
    if (offset == 0x18) {
        // The context being decoded (Xenia's CurrentContextIndex, low 9 bits): the exports wait
        // while it is the one they release (1888: 0x800CA4B0). The contexts are served between
        // slices (xbox360_xma.h), so none is mid-decode when the CPU looks: 0x1FF, an index no
        // context has (320 of them; inferred).
        value = swap_lanes(0x1ff, 4);
        return true;
    }
    if (offset >= 0x40 && offset <= 0x64) {
        // The XMA decoder's running contexts, a bit each (+0x40, ten words: xbox360_bar_registers.cpp,
        // xma_registers): those kicked and not locked or cleared since (inferred: the exports read
        // it before locking one).
        value = swap_lanes(xmad.running[(offset - 0x40) / 4], 4);
        return true;
    }
    if (!xma.read(offset, reg, why, why_size)) return false;
    value = swap_lanes(reg, 4);
    return true;
}

// The interrupt controller: true when it took the access; false and stopped where it refused one;
// false and running outside its range. An IPI may wake a suspended thread: by Cell's rules only if
// its core's TSCR[WEXT] is set, which power-on clears; but the 4532 hypervisor (HV+0x1EC4) starts
// cores 1 and 2 with an IPI alone, so a thread that has never run is woken by one too (inferred).
bool core::iic_access(u64 physical, u32 size, bool writing, u64 &value) {
    if (physical < IIC::BASE || physical >= IIC::BASE + IIC::END) return false;
    const u32 offset = static_cast<u32>(physical - IIC::BASE);
    const char *why = "";
    u32 targets = 0;
    const bool ok = writing ? iic.write(offset, size, value, targets, why) : iic.read(offset, size, value, why);
    if (!ok) {
        cpu().stop("%s of %u bytes at interrupt controller +0x%x (thread %u's block): %s", writing ? "write" : "read", size,
                   offset, offset / IIC::BLOCK, why);
        return false;
    }
    // An end of interrupt: its handler's work is done, which a parked thread may be waiting on.
    if (writing && offset < IIC::BLOCK * THREADS && (offset % IIC::BLOCK == 0x60 || offset % IIC::BLOCK == 0x68)) {
        park_event_sources[1].fetch_add(1, std::memory_order_relaxed);
        note_event();
    }
    interrupt_wakes(targets);
    return true;
}

// The CPU power register's changes (soc.h, CPU_POWER): a VID asked for is done at once; a clock
// ratio takes effect once every thread has stopped, then raises chip source 2's vector, which wakes
// the thread that asked. Called after each SoC write and each thread that stops itself.
void core::cpu_power_settle() {
    if (soc.cpu_vid_changed) {
        soc.cpu_vid_changed = false;
        iic.chip_event(2, false);
    }
    if (!soc.cpu_ratio_pending) return;
    for (const auto &c : threads)
        if (!c.suspended) return;
    soc.cpu_ratio = soc.cpu_ratio_pending;
    soc.cpu_ratio_pending = 0;
    const u32 targets = iic.chip_event(2, true);
    if (!targets)
        report_unmodelled("xbox360 SoC", "CPU power: a clock ratio changed with chip source 2 routed nowhere: no thread wakes");
    interrupt_wakes(targets);
}

void core::interrupt_wakes(u32 targets) {
    if (targets) park_event_sources[2].fetch_add(1, std::memory_order_relaxed), note_event();
    for (u32 t = 0; t < THREADS; ++t) {
        if (!((targets >> t) & 1)) continue;
        if (irq_latency) {
            u64 none = 0;
            irq_raised[t].compare_exchange_strong(none, host_clock.counter() << 1 | (free_bells[t].sleeping.load(std::memory_order_relaxed) ? 1 : 0),
                                                  std::memory_order_relaxed);
        }
        // Free running: a thread parked or between chunks takes it at once (its bell).
        if (free_running.load(std::memory_order_acquire)) free_wake(t);
        if (!threads[t].suspended) continue;
        // Without the machine's lock (the GPU's or the interrupt controller's own paths), a wake's
        // change to the thread waits for the timeline's next step.
        if (threaded && machine_mutex.owner.load(std::memory_order_relaxed) != machine_lock::me()) {
            deferred_wakes.fetch_or(1u << t, std::memory_order_acq_rel);
            if (device_timeline) free_wake(DEVICE);
            continue;
        }
        if (threads[t].shared->tscr & 0x100000u) {
            wake_thread(t, 0b100);
        } else if (!ever_ran[t]) {
            report_unmodelled("xbox360 threads",
                              "an external interrupt starts a thread that has never run (inferred from the hypervisor's IPI wake code)", t);
            wake_thread(t, 0b100);
        }
    }
}

// An I/O-window access the flash window did not take: PCI configuration space, or a device behind a
// BAR. Anything not modelled stops the machine, naming the PCI function and BAR it falls in.
bool core::io_read(u32 io, u32 size, u64 &value) {
    char why[200];
    if (io >= PCI::CONFIG_BASE && io < PCI::CONFIG_END) {
        u32 le{};
        if (size > 4 || !pci.config_read(io - PCI::CONFIG_BASE, size, le, why, sizeof why)) {
            cpu().stop("%s", size > 4 ? "a configuration read wider than a dword" : why);
            return false;
        }
        value = swap_lanes(le, size);
        return true;
    }
    if (bar_access(io, size, false, value)) return true;
    if (cpu().stopped) return false;
    u32 bar{}, offset{};
    if (const PCI::function *f = pci.nearest_bar(io, bar, offset))
        cpu().stop("read of %u bytes at I/O %08x: PCI %s BAR%u +0x%x, not modelled", size, io, f->name, bar, offset);
    else
        cpu().stop("read of %u bytes at I/O %08x: no device there is modelled", size, io);
    return false;
}

bool core::io_write(u32 io, u32 size, u64 value_in) {
    u64 value = value_in;
    char why[200];
    if (io >= PCI::CONFIG_BASE && io < PCI::CONFIG_END) {
        audio_io.store(0, std::memory_order_release); // a BAR may move: found again by a locked access
        xma_io.store(0, std::memory_order_release);
        gpu_io.store(0, std::memory_order_release);
        if (size > 4 ||
            !pci.config_write(io - PCI::CONFIG_BASE, size, static_cast<u32>(swap_lanes(value, size)), why, sizeof why)) {
            cpu().stop("%s", size > 4 ? "a configuration write wider than a dword" : why);
            return false;
        }
        return true;
    }
    if (bar_access(io, size, true, value)) return true;
    if (cpu().stopped) return false;
    u32 bar{}, offset{};
    if (const PCI::function *f = pci.nearest_bar(io, bar, offset))
        cpu().stop("write of %u bytes (%llx) at I/O %08x: PCI %s BAR%u +0x%x, not modelled", size,
                 static_cast<unsigned long long>(value), io, f->name, bar, offset);
    else
        cpu().stop("write of %u bytes (%llx) at I/O %08x: no device there is modelled", size,
                 static_cast<unsigned long long>(value), io);
    return false;
}

// An access translation refused: a storage interrupt (Book III 5.5.3-5.5.6), raised in the middle
// of the instruction; any other refusal stops the machine. SRR0 is the instruction's address (for a
// fetch, the address fetched).
void core::fault(const translation &t, u64 ea, u32 size, const char *what) {
    PPC::core &c = cpu();
    if (t.fault_at_set) ea = t.fault_at; // a page-crossing access's second page
    const bool fetch = what[0] == 'f', store = what[0] == 'w';
    if (mmu_trace)
        std::fprintf(stderr, "[xbox360 mmu] thread %u: %s of %u bytes at %016llx (pc %016llx): %s\n", c.regs.pir, what,
                     size, static_cast<unsigned long long>(ea), static_cast<unsigned long long>(c.cia), t.why);
    switch (t.fault) {
        case translation::cause::segment:
            if (fetch) c.raise(PPC::VEC_ISEG, ea, 0);
            c.regs.dar = ea;
            c.raise(PPC::VEC_DSEG, c.cia, 0);
        case translation::cause::not_found:
            c.tlb_miss_hint(t.physical, ea, t.shift);
            if (fetch) c.raise(PPC::VEC_ISI, ea, PPC::SRR1_NOT_FOUND);
            c.regs.dar = ea;
            c.regs.dsisr = PPC::DSISR_NOT_FOUND | (store ? PPC::DSISR_STORE : 0);
            c.raise(PPC::VEC_DSI, c.cia, 0);
        case translation::cause::protection:
            if (fetch) c.raise(PPC::VEC_ISI, ea, PPC::SRR1_PROTECTION);
            c.regs.dar = ea;
            c.regs.dsisr = PPC::DSISR_PROTECTION | (store ? PPC::DSISR_STORE : 0);
            c.raise(PPC::VEC_DSI, c.cia, 0);
        case translation::cause::no_execute: c.raise(PPC::VEC_ISI, ea, PPC::SRR1_NO_EXECUTE);
        case translation::cause::none: break;
    }
    c.stop("%s of %u bytes at %016llx (VSID %llx): %s, not modelled", what, size, static_cast<unsigned long long>(ea),
           static_cast<unsigned long long>(t.physical), t.why);
}

// Native code's refused access (ci::machine::data_fault), the instruction at c.regs.pc: where its translation refuses
// it, the interrupt fault() would raise taken here with c.interrupt instead, so the CI goes on at the handler. fault()
// raises by a throw, and a throw unwinds through libunwind, whose lookup of each frame (dyld's) reads a register the VM
// traps: ~12 exits to the host a fault, ~460 faults a second in Mirror's Edge. No fault (RAM, a device, a page the GPU
// keeps): false, and the interpreter runs the instruction.
bool core::data_fault(PPC::core &c, u64 ea, bool store) {
    const translation t = translate(ea, store ? access::write : access::read);
    if (t.what != translation::kind::fault) return false;
    c.cia = c.regs.pc;
    // XBOX360_FAULT_COLLIDE_US=n (a debugging aid): two threads' storage interrupts taken at the site on one page within n us,
    // printed (the second thread's, with the first's): a collided page fault, which the interpreter's slower path seldom made.
    static const u64 collide_us = test_env("XBOX360_FAULT_COLLIDE_US") ? std::strtoull(test_env("XBOX360_FAULT_COLLIDE_US"), nullptr, 10) : 0;
    if (collide_us) {
        struct last { std::atomic<u64> page_and_thread{}, at{}, pc{}; };
        static last ring[256];
        const u64 page = (ea & 0xffffffffull) >> 12, now = host_clock.counter();
        last &l = ring[page & 255];
        const u64 was = l.page_and_thread.load(std::memory_order_relaxed), was_at = l.at.load(std::memory_order_relaxed);
        if ((was >> 8) == page && (was & 0xff) != c.regs.pir && now - was_at < collide_us * host_clock.counter_hz / 1'000'000) {
            static std::atomic<u64> n{};
            const u64 k = n.fetch_add(1, std::memory_order_relaxed);
            if (k < 200 || (k & (k - 1)) == 0)
                std::fprintf(stderr, "[xbox360 collide] %llu: page %05llx: thread %u at pc %08llx (ea %08llx, %s) %.1f us after thread %llu at pc %08llx; frame %llu\n",
                             static_cast<unsigned long long>(k + 1), static_cast<unsigned long long>(page), c.regs.pir,
                             static_cast<unsigned long long>(c.regs.pc), static_cast<unsigned long long>(ea), store ? "write" : "read",
                             1e6 * static_cast<double>(now - was_at) / static_cast<double>(host_clock.counter_hz),
                             static_cast<unsigned long long>(was & 0xff), static_cast<unsigned long long>(l.pc.load(std::memory_order_relaxed)),
                             static_cast<unsigned long long>(frames));
        }
        l.page_and_thread.store(page << 8 | c.regs.pir, std::memory_order_relaxed);
        l.at.store(now, std::memory_order_relaxed);
        l.pc.store(c.regs.pc, std::memory_order_relaxed);
    }
    if (mmu_trace)
        std::fprintf(stderr, "[xbox360 mmu] thread %u: %s at %016llx (pc %016llx, native code's): %s\n", c.regs.pir,
                     store ? "write" : "read", static_cast<unsigned long long>(ea), static_cast<unsigned long long>(c.cia), t.why);
    switch (t.fault) {
        case translation::cause::segment:
            c.regs.dar = ea;
            c.interrupt(PPC::VEC_DSEG, c.cia, 0);
            return true;
        case translation::cause::not_found:
            c.tlb_miss_hint(t.physical, ea, t.shift);
            c.regs.dar = ea;
            c.regs.dsisr = PPC::DSISR_NOT_FOUND | (store ? PPC::DSISR_STORE : 0);
            c.interrupt(PPC::VEC_DSI, c.cia, 0);
            return true;
        case translation::cause::protection:
            c.regs.dar = ea;
            c.regs.dsisr = PPC::DSISR_PROTECTION | (store ? PPC::DSISR_STORE : 0);
            c.interrupt(PPC::VEC_DSI, c.cia, 0);
            return true;
        default: return false; // no_execute (a fetch's) or none: the interpreter's, as before
    }
}

// A RAM page's translation goes in the cache (xbox360_bus.h).
void core::xlat_fill(u64 ea, access a, const translation &t) {
    if (!xlat_enabled || t.what != translation::kind::ram) return;
    if (a == access::write && !t.writable) return; // real mode's PP 11 store is reported each time
    const u64 page = t.physical & ~0xfffull;
    if (!ram || page + 0x1000 > RAM_SIZE) return;
    // A page kept on the GPU is not cached: each access goes through bytes_at. (The epoch is the one read before the translation:
    // a change by the core's other thread meanwhile, or mark_kept, which sets its bits first, leaves the entry stale from the start.)
    if (kept_page(static_cast<u32>(page))) return;
    xlat_entry &e = xlat[cpu().regs.pir][static_cast<u32>(a)][(ea >> 12) & (XLAT_ENTRIES - 1)];
    e.vpage = ea >> 12;
    e.msr = cpu().regs.msr & XLAT_MSR;
    e.epoch = t.epoch;
    e.host = ram + page;
}

// Whether RAM at `physical` is still what this thread reaches at `ea`, asked under the host memory layer's lock before a page is
// mapped or a block's entry published there. The two threads of a core share its TLB: the other may have written it and revoked
// what it had held (mapping_changed: the TLB, the step, then the revokes, under that lock) between this thread's translation and
// the mapping, which would then stay. Asked under the lock, either the change is seen here or its revoke comes after.
bool core::translation_stands(u64 ea, access a, u32 physical) {
    const translation t = translate(ea, a);
    if (t.what == translation::kind::ram && t.physical == physical && (a != access::write || t.writable)) return true;
    translations_overtaken.fetch_add(1, std::memory_order_relaxed);
    return false;
}

// A big-endian load or store as one host access, so another host thread never sees half of it.
static inline u64 load_be(const u8 *p, u32 size) {
    switch (size) {
        case 1: return p[0];
        case 2: { u16 v; std::memcpy(&v, p, 2); return std::byteswap(v); }
        case 4: { u32 v; std::memcpy(&v, p, 4); return std::byteswap(v); }
        default: { u64 v; std::memcpy(&v, p, 8); return std::byteswap(v); }
    }
}

static inline void store_be(u8 *p, u32 size, u64 value) {
    switch (size) {
        case 1: p[0] = static_cast<u8>(value); return;
        case 2: { const u16 v = std::byteswap(static_cast<u16>(value)); std::memcpy(p, &v, 2); return; }
        case 4: { const u32 v = std::byteswap(static_cast<u32>(value)); std::memcpy(p, &v, 4); return; }
        default: { const u64 v = std::byteswap(value); std::memcpy(p, &v, 8); return; }
    }
}

u64 core::load(u64 ea, u32 size, access a) {
    u64 v{};
    translation t{};
    if (load_checked(ea, size, a, v, t)) return v;
    fault(t, ea, size, a == access::fetch ? "fetch" : "read");
    return 0;
}

// The load, all of it but raising the interrupt of a translation that faults: false then, with t.
// Nothing after the translation throws, so a cached interpreter can call this from a chain.
bool core::load_checked(u64 ea, u32 size, access a, u64 &out, translation &t) {
    if (const u8 *p = xlat_lookup(ea, size, a)) return out = load_be(p, size), true;
    if ((ea & 0xfff) + size > 0x1000) [[unlikely]] return load_split(ea, size, a, out, t);
    t = translate(ea, a);
    if (t.what == translation::kind::fault) return false;
    out = load_translated(ea, size, a, t);
    return true;
}

std::map<u64, u64> &io_hist();
// XBOX360_IO_HIST=1: the time a device access held the machine's lock (the counter's ticks), by
// physical address, marked with bit 61.
struct io_hist_timer {
    u64 key{}, t0{};
    io_hist_timer(u64 physical, bool write) {
        static const bool on = test_env("XBOX360_IO_HIST") != nullptr;
        if (!on) return;
        key = (physical & ~0xfull) | (write ? 1 : 0) | 1ull << 61;
        t0 = emu_rdtsc();
    }
    ~io_hist_timer() {
        if (!key) return;
        u64 t1;
        t1 = emu_rdtsc();
        static std::mutex m;
        const std::lock_guard held(m);
        io_hist()[key] += t1 - t0;
    }
};
// XBOX360_IO_HIST=1: the device accesses counted by physical address (16-byte granules), printed
// when free running stops.
void io_hist_note(u64 physical, bool write) {
    static const bool on = test_env("XBOX360_IO_HIST") != nullptr;
    if (!on) return;
    static std::mutex m;
    const std::lock_guard held(m);
    ++io_hist()[(physical & ~0xfull) | (write ? 1 : 0)];
}
// XBOX360_IO_HIST=1: for each device address (exact), the effective addresses and access sizes it
// was reached by, the threads, and whether data translation was on (MSR[DR]), printed beside the
// counts.
std::map<u64, std::map<std::string, u64>> &io_hist_eas() {
    static std::map<u64, std::map<std::string, u64>> h;
    return h;
}
void io_hist_where(u64 ea, u64 physical, u32 size, bool write, const PPC::core &c) {
    static const bool on = test_env("XBOX360_IO_HIST") != nullptr;
    if (!on) return;
    char text[96];
    std::snprintf(text, sizeof text, "%s%u ea %llx t%u dr%d", write ? "w" : "r", size, static_cast<unsigned long long>(ea), c.regs.pir,
                  (c.regs.msr & PPC::MSR_DR) ? 1 : 0);
    static std::mutex m;
    const std::lock_guard held(m);
    ++io_hist_eas()[physical][text];
}
std::map<u64, u64> &io_hist() {
    static std::map<u64, u64> h;
    return h;
}

u64 core::load_translated(u64 ea, u32 size, access a, const translation &t) {
    xlat_fill(ea, a, t);
    if (const u8 *p = bytes_at(t, size, false)) {
        if (size == 1 || size == 2 || size == 4 || size == 8) return load_be(p, size);
        u64 v = 0;
        for (u32 i = 0; i < size; ++i) v = (v << 8) | p[i];
        return v;
    }
    io_hist_note(t.physical, false);
    io_hist_where(ea, t.physical, size, false, cpu());
    // The interrupt controller's registers: its own lock, not the machine's (a read wakes nobody).
    if (t.physical >= IIC::BASE && t.physical < IIC::BASE + IIC::END && !iic_machine_locked)
        if (u64 v{}; iic_access(t.physical, size, false, v)) return v;
    // The audio controller's registers: its own lock (a read plays the engines up to now, and the
    // line follows), not the machine's.
    if (u32 io{}; size == 4 && !(t.physical & 3) && io_window(t.physical, 4, io)) {
        if (const u32 base = audio_io.load(std::memory_order_acquire); base && io - base < 0x20) {
            char why[8];
            u32 reg{};
            bool ok;
            {
                const audio_guard held(*this);
                ok = audio.read(io - base, reg, std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire), audio_memory(),
                                why, sizeof why);
                audio_publish();
                // The engines played on: a status they set raises the line now.
                const bool raised = audio_interrupt();
                if (ok && ((io - base) & 0xc) != 0x4) audio_note('r', io - base, reg, raised);
            }
            if (ok) return swap_lanes(reg, 4);
            // Refused: the locked path below stops the machine with its reason.
        }
        // The XMA decoder's: its own lock too.
        if (const u32 base = xma_io.load(std::memory_order_acquire); base && io - base < XMA_REGISTERS) {
            char why[200];
            u64 v{};
            const xma_guard held(*this);
            if (xma_access(io - base, false, v, why, sizeof why)) return v;
        }
        // The GPU's registers: its own lock, not the machine's. The CP's interrupt status and scratch
        // registers without it (XENOS::core::lock_free), and the display block under its own lock
        // only (GPU::core::display_hold): the kernel's graphics interrupt handler reaches them while
        // the device thread holds the GPU's lock through a wait for the renderer.
        if (const u32 base = gpu_io.load(std::memory_order_acquire); base && io >= base && io < gpu_io_end.load(std::memory_order_relaxed)) {
            if (u32 number{}; xenos_gpu.cp.lock_free((io - base) / 4, false, number)) return swap_lanes(std::byteswap(number), 4);
            char why[200];
            u32 reg{};
            bool ok;
            {
                std::optional<gpu_guard> held;
                const u64 asked = machine_lock::ticks();
                if (!GPU::core::is_display(io - base)) held.emplace(*this), note_register_wait(io - base, false, machine_lock::ticks() - asked);
                ok = xenos_gpu.read(io - base, reg, std::atomic_ref<u64>(machine_cycles).load(std::memory_order_acquire), why, sizeof why);
            }
            if (ok) return swap_lanes(reg, 4);
        }
    }
    const machine_guard guard(*this);
    io_hist_note(t.physical | 1ull << 60, false); // XBOX360_IO_HIST: those taking the machine's lock, marked
    const io_hist_timer timed(t.physical, false);
    const u64 physical = t.physical;
    // The stand-in ROM's other bytes read as 0, reported with the first reader: the 17559
    // hypervisor reads all of it 64 bytes at a time into a SHA-1 (HV 0x22BD0, from 0x22CAC), which
    // no stand-in can match; CB and CD read only its keys.
    if (physical >= ROM_BASE && physical + size <= ROM_BASE + ROM_WINDOW && !rom.empty() && rom_image.empty()) {
        static bool told = false;
        if (!told) {
            told = true;
            std::fprintf(stderr, "[xbox360] stand-in boot ROM: bytes it does not know first read at +0x%llx by pc %016llx (lr %016llx)\n",
                         static_cast<unsigned long long>(physical - ROM_BASE), static_cast<unsigned long long>(cpu().cia),
                         static_cast<unsigned long long>(cpu().regs.lr));
        }
        report_unmodelled("xbox360 stand-in boot ROM", "bytes it does not know read: 0 (no 1bl.bin; the real ROM's are not given)");
        u64 v = 0;
        for (u64 i = physical - ROM_BASE; i < physical - ROM_BASE + size; ++i) v = v << 8 | (i < rom.size() ? rom[i] : 0);
        return v;
    }
    if (physical >= ROM_BASE && physical < ROM_BASE + ROM_WINDOW) {
        cpu().stop("read of %u bytes at %016llx: boot ROM +0x%llx, %s", size, static_cast<unsigned long long>(ea),
                 static_cast<unsigned long long>(physical - ROM_BASE),
                 rom.empty()          ? "with neither a boot ROM image (1bl.bin) nor its public key (pubkey_1bl.bin) "
                                        "given: CD reads the ROM's RSA public key there"
                 : rom_image.empty() ? "not among the stand-in boot ROM's known bytes (its keys and their offset)"
                                     : "past the end of the boot ROM image (1bl.bin)");
        return 0;
    }
    // Fuse lines read as whole doublewords.
    if (physical >= FUSE_BASE && physical < FUSE_BASE + FUSE_LINES * 0x200 && size == 8 &&
        ((physical - FUSE_BASE) & 0x1ff) == 0)
        return fuses[(physical - FUSE_BASE) / 0x200];
    if (u64 v{}; iic_access(physical, size, false, v)) return v;
    if (cpu().stopped) return 0;
    if (u64 v{}; fuse_access(physical, size, false, v)) return v;
    if (u64 v{}; physical >= SOC::BASE && physical < SOC::END && soc.read(physical, size, v)) return v;
    if (u32 io{}; io_window(physical, size, io)) {
        u64 v{};
        io_read(io, size, v);
        return v;
    }
    cpu().stop("read of %u bytes at %016llx (physical %011llx): unmodelled", size, static_cast<unsigned long long>(ea),
             static_cast<unsigned long long>(physical));
    return 0;
}

// The fuse block's control doublewords (FUSE_BASE + 0x2000-0x2FFF): kept and read back, reported.
bool core::fuse_access(u64 physical, u32 size, bool writing, u64 &value) {
    if (physical < FUSE_BASE + 0x2000 || physical >= FUSE_BASE + 0x3000) return false;
    if (size != 8 || (physical & 7)) {
        cpu().stop("%s of %u bytes at the fuse block +0x%llx: not a whole doubleword", writing ? "write" : "read", size,
                   static_cast<unsigned long long>(physical - FUSE_BASE));
        return true;
    }
    if (writing) fuse_control[physical] = value;
    else value = fuse_control.contains(physical) ? fuse_control[physical] : 0;
    report_unmodelled("xbox360 fuses", "the fuse block's control doublewords (+0x2000-0x2FFF): kept and read back as written, "
                                       "no fuse burned (no source describes them)", physical - FUSE_BASE);
    static const bool trace = test_env("XBOX360_FUSE_TRACE") != nullptr;
    if (trace) {
        const PPC::core &c = cpu();
        std::fprintf(stderr, "[fuse] thread %u pc %08llx: %s +0x%04llx %s %016llx\n", static_cast<unsigned>(&c - threads.data()),
                     static_cast<unsigned long long>(c.cia), writing ? "write" : "read ", static_cast<unsigned long long>(physical - FUSE_BASE),
                     writing ? "<-" : "->", static_cast<unsigned long long>(value));
    }
    return true;
}

u64 core::read(u64 ea, u32 size) {
    return load(ea, size, access::read);
}

void core::write(u64 ea, u32 size, u64 value) {
    translation t{};
    if (!write_checked(ea, size, value, t)) fault(t, ea, size, "write");
}

// The write, all of it but raising the interrupt of a translation that faults: false then, with t.
// XBOX360_WATCH=physical,length: each CPU write landing in that RAM prints its thread, pc, address
// and value (the plain interpreter's writes all come here: run with XBOX360_NO_CI).
void core::watch_write(const u8 *p, u64 ea, u32 size, u64 value) {
    if (!watch_length || !ram || p + size <= ram + watch_physical || p >= ram + watch_physical + watch_length) return;
    if (watch_printed++ >= 200000) return;
    const PPC::core &c = cpu();
    std::printf("[watch] thread %u pc %08llx: %u bytes at %08llx (physical %08llx) = %0*llx\n",
                static_cast<unsigned>(&c - threads.data()), static_cast<unsigned long long>(c.cia), size,
                static_cast<unsigned long long>(ea), static_cast<unsigned long long>(p - ram), static_cast<int>(2 * size),
                static_cast<unsigned long long>(value));
}

bool core::write_checked(u64 ea, u32 size, u64 value, translation &t) {
    if (u8 *p = xlat_lookup(ea, size, access::write)) {
        watch_write(p, ea, size, value);
        store_be(p, size, value);
        return true;
    }
    if ((ea & 0xfff) + size > 0x1000) [[unlikely]] return write_split(ea, size, value, t);
    t = translate(ea, access::write);
    if (t.what == translation::kind::fault) return false;
    write_translated(ea, size, value, t);
    return true;
}

// An unaligned access across a 4 KB boundary: the pages either side map apart, so each byte is
// translated on its own (reading the bytes after the first page's physical address, as the
// translation of the first byte alone would, reads another page: XAM's XUI parser read an element
// header across 0x9144FFFF this way, got zero and refused the HUD's skin). A fault names the byte
// whose page faulted, so DAR and the miss hint point at that page and the handler fills it.
bool core::load_split(u64 ea, u32 size, access a, u64 &out, translation &t) {
    u64 v = 0;
    for (u32 i = 0; i < size; ++i) {
        u64 b = 0;
        if (!load_checked(ea + i, 1, a, b, t)) {
            t.fault_at = ea + i;
            t.fault_at_set = true;
            return false;
        }
        v = (v << 8) | b;
    }
    out = v;
    return true;
}

// The store's pages are checked first, so a fault on the second leaves memory as it was.
bool core::write_split(u64 ea, u32 size, u64 value, translation &t) {
    for (const u64 at : {ea, (ea + size - 1) & ~u64{0xfff}}) {
        t = translate(at, access::write);
        if (t.what == translation::kind::fault) {
            t.fault_at = at;
            t.fault_at_set = true;
            return false;
        }
    }
    for (u32 i = 0; i < size; ++i)
        if (!write_checked(ea + i, 1, (value >> (8 * (size - 1 - i))) & 0xff, t)) {
            t.fault_at = ea + i;
            t.fault_at_set = true;
            return false;
        }
    return true;
}

void core::write_translated(u64 ea, u32 size, u64 value, const translation &t) {
    xlat_fill(ea, access::write, t);
    if (!t.writable)
        report_unmodelled("xbox360 memory", "a write through a read-only (PP 11) TLB entry in real mode, allowed: "
                                            "whether real mode checks it is not known");
    if (u8 *p = bytes_at(t, size, true)) {
        watch_write(p, ea, size, value);
        store_be(p, size, value);
        return;
    }
    io_hist_note(t.physical, true);
    io_hist_where(ea, t.physical, size, true, cpu());
    // The interrupt controller's registers: its own lock, not the machine's. Its IPI register too
    // free running, where a wake of a suspended thread raised without the machine's lock waits for
    // the timeline's next step (interrupt_wakes); the fixed clock's IPIs keep the machine's lock,
    // their wakes at once, as ever.
    if (t.physical >= IIC::BASE && t.physical < IIC::BASE + IIC::END &&
        (((t.physical - IIC::BASE) % IIC::BLOCK) != 0x10 || free_running.load(std::memory_order_acquire)) && !iic_machine_locked)
    {
        const bool ipi = (t.physical - IIC::BASE) % IIC::BLOCK == 0x10;
        const u64 from = ipi ? machine_lock::ticks() : 0;
        u64 v = value;
        const bool taken = iic_access(t.physical, size, true, v);
        if (ipi) ipi_writes.fetch_add(1, std::memory_order_relaxed), ipi_ticks.fetch_add(machine_lock::ticks() - from, std::memory_order_relaxed);
        if (taken) return;
    }
    // The XMA decoder's: its own lock too (a kick decodes under it). One refused is made again below, which says why.
    if (u32 io{}; size == 4 && !(t.physical & 3) && io_window(t.physical, 4, io))
        if (const u32 base = xma_io.load(std::memory_order_acquire); base && io - base < XMA_REGISTERS) {
            // XBOX360_XMA_BESIDE=1: free running, a kick's frames decoded by a job beside the CPU (xma_decoder::leave_kicked).
            static const bool beside = test_env("XBOX360_XMA_BESIDE") && test_env("XBOX360_XMA_BESIDE")[0] == '1';
            char why[200];
            u64 v = value;
            bool job = false, taken;
            {
                const xma_guard held(*this);
                taken = xma_access(io - base, true, v, why, sizeof why, beside && free_running.load(std::memory_order_acquire) ? &job : nullptr);
            }
            if (job) queue_xma();
            if (taken) return;
        }
    // The GPU's registers: its own lock, not the machine's (a write of the ring's write pointer
    // runs the command processor; its interrupts go to the interrupt controller, its own lock).
    if (u32 io{}; size == 4 && !(t.physical & 3) && io_window(t.physical, 4, io)) {
        if (const u32 base = gpu_io.load(std::memory_order_acquire); base && io >= base && io < gpu_io_end.load(std::memory_order_relaxed)) {
            // Free running with a device thread: the ring's write pointer posted without the GPU's
            // lock and the device thread woken, whose command processor runs the ring; this thread
            // goes on at once (XENOS::core::post_wptr).
            if (io - base == XENOS::REG::CP_RB_WPTR * 4 && device_thread && free_running.load(std::memory_order_acquire)) {
                xenos_gpu.cp.post_wptr(std::byteswap(static_cast<u32>(swap_lanes(value, 4))));
                free_wake(gpu_host());
                return;
            }
            if (u32 number = std::byteswap(static_cast<u32>(swap_lanes(value, 4))); xenos_gpu.cp.lock_free((io - base) / 4, true, number))
                return;
            char why[200];
            bool ok;
            {
                const u64 t0 = machine_lock::ticks();
                std::optional<gpu_guard> held;
                if (!GPU::core::is_display(io - base)) held.emplace(*this);
                const u64 t1 = machine_lock::ticks();
                if (held) note_register_wait(io - base, true, t1 - t0);
                ok = xenos_gpu.write(io - base, static_cast<u32>(swap_lanes(value, 4)), why, sizeof why);
                gpu_write_wait_ticks.fetch_add(t1 - t0, std::memory_order_relaxed);
                gpu_write_ticks.fetch_add(machine_lock::ticks() - t1, std::memory_order_relaxed);
            }
            if (!ok) {
                const machine_guard guard(*this);
                cpu().stop("write at I/O %08x: %s", io, why);
            }
            return;
        }
    }
    const machine_guard guard(*this);
    io_hist_note(t.physical | 1ull << 60, true); // XBOX360_IO_HIST: those taking the machine's lock, marked
    const io_hist_timer timed(t.physical, true);
    const u64 physical = t.physical;
    if (physical >= ROM_BASE && physical < ROM_BASE + ROM_WINDOW) {
        cpu().stop("write of %u bytes (%016llx) at %016llx: boot ROM +0x%llx, which is read-only", size,
                 static_cast<unsigned long long>(value), static_cast<unsigned long long>(ea),
                 static_cast<unsigned long long>(physical - ROM_BASE));
        return;
    }
    if (physical == POST_REG && size == 8) {
        const u8 code = static_cast<u8>(value >> 56);
        // A code from 0x80 up is a fatal one (a panic): where it was written from is printed with it.
        if (code != post && code >= 0x80)
            std::fprintf(stderr, "[xbox360] POST %02x  thread %u pc %016llx lr %016llx\n", code,
                         static_cast<unsigned>(&cpu() - threads.data()), static_cast<unsigned long long>(cpu().cia),
                         static_cast<unsigned long long>(cpu().regs.lr));
        else if (code != post) std::fprintf(stderr, "[xbox360] POST %02x\n", code);
        post = code;
        // 58h: the boot chain done (CD's update slot is 4Eh-52h), the hypervisor next (60h-77h). The
        // guest patches go in at once, here: free running, the device thread's next millisecond can
        // come after the kernel has reached a patched spot (its EDRAM training: fatal error 9Ah).
        if (!chain_done && code >= 0x58 && code < 0x80) {
            chain_done = true;
            apply_guest_patches();
        }
        return;
    }
    if (u64 v = value; iic_access(physical, size, true, v)) return;
    if (cpu().stopped) return;
    if (u64 v = value; fuse_access(physical, size, true, v)) return;
    if (physical >= SOC::BASE && physical < SOC::END && soc.write(physical, size, value)) {
        cpu_power_settle();
        return;
    }
    if (u32 io{}; io_window(physical, size, io)) {
        io_write(io, size, value);
        return;
    }
    cpu().stop("write of %u bytes (%016llx) at %016llx (physical %011llx): unmodelled", size,
             static_cast<unsigned long long>(value), static_cast<unsigned long long>(ea),
             static_cast<unsigned long long>(physical));
}

u32 core::fetch(u64 ea) {
    return static_cast<u32>(load(ea, 4, access::fetch));
}

// stwcx./stdcx. as one atomic step on RAM: the reserved word compared and the new value stored with
// a host compare-and-swap, so a store by another host thread between the reservation and here fails
// it. Anything that is not aligned RAM goes back to the read, compare and write.
bool core::store_conditional(PPC::core &who, u64 ea, u32 size, u64 expected, u64 value, bool &stored) {
    if ((size != 4 && size != 8) || (ea & (size - 1))) return false;
    const translation t = translate(ea, access::write);
    if (t.what != translation::kind::ram || !t.writable) return false;
    u8 *p = bytes_at(t, size, true);
    if (!p) return false;
    xlat_fill(ea, access::write, t);
    if (size == 4) {
        u32 want = std::byteswap(static_cast<u32>(expected));
        stored = std::atomic_ref<u32>(*reinterpret_cast<u32 *>(p)).compare_exchange_strong(
            want, std::byteswap(static_cast<u32>(value)), std::memory_order_acq_rel);
    } else {
        u64 want = std::byteswap(expected);
        stored = std::atomic_ref<u64>(*reinterpret_cast<u64 *>(p)).compare_exchange_strong(
            want, std::byteswap(value), std::memory_order_acq_rel);
    }
    if (stored) watch_write(p, ea, size, value);
    static_cast<void>(who);
    return true;
}

} // namespace XBOX360
