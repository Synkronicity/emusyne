// The guest's addresses made the machine's: real mode, the translations kept, what a changed mapping takes with it.
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>

#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "helpers/report_unmodelled.h"
#include "helpers/test_env.h"
#include "xbox360_bus.h"
#include "xbox360_internal.h"

namespace XBOX360 {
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
} // namespace XBOX360
