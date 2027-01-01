// What a stopped or watched machine prints: the guest's threads and stacks, watchpoints; a page's translation looked up.
#include <algorithm>
#include <cstdio>

#include "component/cpu/ppc/host_mmu/ppc_host_mmu.h"
#include "component/cpu/ppc/jit/ppc_jit.h"
#include "helpers/host_call.h"
#include "helpers/report_unmodelled.h"
#include "helpers/sha1.h"
#include "gpu/xenos_tiling.h"
#include "xbox360_bus.h"
#include "xbox360_internal.h"
#include "xbox360_patches.h"

namespace XBOX360 {
// A page's translation the TLB does not hold (a memory dump's): the hypervisor's own miss handler
// run for it on a scratch thread, a copy of `with`'s registers and its core's settings with an empty
// TLB, RAM read as real mode's (the address's view and key bits dropped), its stores dropped, until
// it commits a TLB entry (the page's real address and size: true) or returns to the guest without
// one (no mapping: false).
bool core::probe_page(const PPC::core &with, u64 ea, u64 &real, u32 &shift) {
    static PPC::core *probe = new PPC::core;
    PPC::core &p = *probe;
    p.own_shared.reset();
    for (u32 i = 0; i < 7; ++i) p.own_shared.hid[i] = with.shared->hid[i];
    p.own_shared.lpcr = with.shared->lpcr;
    p.own_shared.lpidr = with.shared->lpidr;
    p.own_shared.hrmor = with.shared->hrmor;
    p.own_shared.ctrl = with.shared->ctrl;
    p.shared = &p.own_shared;
    p.regs = with.regs;
    p.second_thread = with.second_thread;
    p.own_time = false;
    p.stopped = p.suspended = false;
    p.trace = 0;
    p.hit_count = 0;
    p.census = nullptr;
    p.mem = {};
    p.mem.ctx = this;
    p.mem.read = [](void *ctx, u64 a, u32 size) -> u64 {
        const core &m = *static_cast<core *>(ctx);
        const u64 at = a & 0x1fffffffull;
        u64 v = 0;
        for (u32 i = 0; i < size && at + i < RAM_SIZE; ++i) v = (v << 8) | m.ram[at + i];
        return v;
    };
    p.mem.write = [](void *, u64, u32, u64) {};
    p.mem.fetch = [](void *ctx, u64 a) -> u32 {
        const core &m = *static_cast<core *>(ctx);
        const u64 at = a & 0x1fffffffull;
        return at + 4 <= RAM_SIZE ? u32{m.ram[at]} << 24 | u32{m.ram[at + 1]} << 16 | u32{m.ram[at + 2]} << 8 | m.ram[at + 3] : 0;
    };
    p.mem.mapping_changed = [](void *, const PPC::mapping_change &) {};
    p.mem.time_base = [](void *, PPC::core &) -> u64 { return 0; };
    p.mem.dec_written = [](void *, PPC::core &) {};
    p.mem.code_invalidated = [](void *, u64) {};
    p.mem.external_check = [](void *, PPC::core &) {};
    p.mem.ctrl_written = [](void *, PPC::core &, u32) {};
    p.mem.store_conditional = [](void *, PPC::core &, u64, u32, u64, u64, bool &stored) {
        stored = true;
        return true;
    };
    p.mem.host_call = [](void *, PPC::core &, u32, u64 &) { return false; };
    PPC::core::segment seg;
    if (!p.segment_lookup(ea, false, seg)) return false;
    p.regs.dar = ea;
    p.regs.dsisr = PPC::DSISR_NOT_FOUND;
    p.tlb_miss_hint(seg.vsid, ea, seg.shift);
    p.interrupt(PPC::VEC_DSI, p.regs.pc, 0);
    for (u32 n = 0; n < 4096 && !p.stopped; ++n) {
        p.run(1);
        if (p.own_shared.tlb_valid_count) {
            for (const PPC::tlb_entry &e : p.own_shared.tlb)
                if (e.valid()) {
                    shift = e.shift;
                    real = e.rpn & 0x3fffffff000ull & ~((u64{1} << e.shift) - 1);
                    return true;
                }
            return false;
        }
        if (!(p.regs.msr & PPC::MSR_HV)) return false; // back to the guest: its own page fault
    }
    return false;
}

void core::hw_watch_report() {
    const std::lock_guard held(hw_watch.lock);
    if (!hw_watch.bytes) return;
    std::vector<std::pair<u64, std::array<u64, 2>>> rows(hw_watch.by_pc.begin(), hw_watch.by_pc.end());
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.second[0] + a.second[1] > b.second[0] + b.second[1]; });
    std::fprintf(stderr, "[xbox360] XBOX360_HW_WATCH: %llu hits by %zu guest pcs (%llu with no guest thread; %llu views found no watchpoint)%s\n",
                 static_cast<unsigned long long>(hw_watch.hits), rows.size(), static_cast<unsigned long long>(hw_watch.own),
                 static_cast<unsigned long long>(hw_watch.unplaced), hw_watch.off ? ", cleared at the budget" : "");
    for (size_t k = 0; k < rows.size() && k < 60; ++k)
        std::fprintf(stderr, "[xbox360]   pc %08llx: %llu reads, %llu writes\n", static_cast<unsigned long long>(rows[k].first),
                     static_cast<unsigned long long>(rows[k].second[0]), static_cast<unsigned long long>(rows[k].second[1]));
}

void core::print_census() const {
    std::vector<std::pair<u64, const PPC::op_entry *>> rows;
    u64 total = 0;
    for (const auto &[e, n] : census) {
        rows.push_back({n, e});
        total += n;
    }
    std::sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
    std::fprintf(stderr, "[xbox360 census] %llu instructions, %zu kinds\n", static_cast<unsigned long long>(total),
                 rows.size());
    u64 running = 0;
    for (const auto &[n, e] : rows) {
        running += n;
        std::fprintf(stderr, "[xbox360 census] %-10s %12llu %6.2f%% %6.2f%%\n", e->name, static_cast<unsigned long long>(n),
                     100.0 * static_cast<double>(n) / static_cast<double>(total),
                     100.0 * static_cast<double>(running) / static_cast<double>(total));
    }
}

// The guest kernel's threads, by its own lists: each hardware thread's KPCR (r13) names its current KTHREAD (+0x100), a
// KTHREAD its process (+0x84), a process its threads' list (+4), which runs through each KTHREAD at the offset found here.
// (The layouts as Xenia's kernel headers have them.)
void core::print_guest_threads() {
    const auto word = [&](u32 ea) -> u32 {
        translation t = translate(ea, access::read);
        if (t.what == translation::kind::fault) {
            // Not in this thread's translations now (another thread's stack, where its wait blocks lie): the page walk.
            PPC::core::segment seg;
            PPC::core::tlb_hit hit;
            if (!cpu().segment_lookup(ea, false, seg) || !cpu().tlb_translate(seg.vsid, ea, seg.shift, false, hit) || hit.physical + 4 > RAM_SIZE) return 0;
            const u8 *p = ram + hit.physical;
            return (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        }
        const u8 *p = bytes_at(t, 4, false);
        return p ? (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3] : 0;
    };
    std::vector<u32> seen;
    const auto was = tls_cpu;
    for (u32 t = 0; t < THREADS; ++t) {
        tls_cpu = &threads[t];
        const u32 current = word(static_cast<u32>(threads[t].regs.gpr[13]) + 0x100), process = word(current + 0x84);
        std::fprintf(stderr, "[xbox360 guest thread] hardware thread %u runs %08x of process %08x\n", t, current, process);
        const u32 head = process + 4, first = word(head);
        if (!process || !first || first == head) continue;
        u32 offset = 0;
        for (u32 o = 0x60; o < 0x120 && !offset; o += 4)
            if ((word(first - o) >> 24) == 6 && word(first - o + 0x84) == process) offset = o;
        if (!offset) continue;
        for (u32 e = first, n = 0; e && e != head && n < 300; e = word(e), ++n) {
            const u32 k = e - offset;
            if (std::find(seen.begin(), seen.end(), k) != seen.end()) continue;
            seen.push_back(k);
            std::fprintf(stderr, "[xbox360 guest thread] %08x id %x state %u priority %u start %08x on %u, waits:", k, word(k + 0x14c), word(k + 0x6c) >> 24,
                         word(k + 0x70) >> 24, word(k + 0x150), word(k + 0x8c) >> 24);
            // Its stack (where its wait blocks lie) as the hardware thread it last ran on translates it.
            const u32 its = word(k + 0xbc);
            if (its < THREADS) tls_cpu = &threads[its];
            for (u32 b = word(k + 0xa8), i = 0; b && i < 8; ++i) {
                const u32 object = word(b + 0xc);
                std::fprintf(stderr, " %08x (type %x signal %x)", object, word(object) >> 24, word(object + 4));
                const u32 next = word(b + 0x10);
                if (next == word(k + 0xa8) || next == b) break;
                b = next;
            }
            std::fprintf(stderr, "\n[xbox360 guest thread]   words:");
            for (u32 o = 0; o < 0x180; o += 4) std::fprintf(stderr, " %x", word(k + o));
            std::fprintf(stderr, "\n");
            print_back_chain(word(k + 0x64));
            tls_cpu = &threads[t];
        }
    }
    tls_cpu = was;
}

// The stack's back chain: each frame's first word is the caller's r1, and the 360's compiler saves
// the return address 8 bytes below that (stw r12,-8(r1) before stwu). Read through the running
// thread's translation.
void core::print_back_chain(u64 frame) {
    auto word = [&](u64 ea, u32 &value) {
        const translation t = translate(ea, access::read);
        const u8 *p = nullptr;
        if (t.what == translation::kind::fault) {
            // (Another thread's stack, not in this one's translations now: the page walk.)
            PPC::core::segment seg;
            PPC::core::tlb_hit hit;
            if (!cpu().segment_lookup(ea, false, seg) || !cpu().tlb_translate(seg.vsid, ea, seg.shift, false, hit) || hit.physical + 4 > RAM_SIZE) return false;
            p = ram + hit.physical;
        } else {
            p = bytes_at(t, 4, false);
        }
        if (!p) return false;
        value = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        return true;
    };
    std::fprintf(stderr, "[xbox360]   back chain from %08llx:", static_cast<unsigned long long>(frame));
    for (int depth = 0; depth < 24; ++depth) {
        u32 caller = 0, saved_lr = 0;
        if (!word(frame, caller)) {
            std::fprintf(stderr, " (%08llx does not translate)", static_cast<unsigned long long>(frame));
            break;
        }
        if (!caller || caller <= frame || caller - frame > 0x10000) {
            std::fprintf(stderr, " (ends: %08x)", caller);
            break;
        }
        if (!word(caller - 8, saved_lr)) break;
        std::fprintf(stderr, " %08x", saved_lr);
        frame = caller;
    }
    std::fprintf(stderr, "\n");
}

// The 4 KB above a stack pointer, each word that looks like code (the kernel's 0x80000000-0x801FFFFF,
// a title's 0x82000000-0x8FFFFFFF) with its offset: the saved LRs and the saved context of an
// exception (SRR0, LR, CTR) a back chain does not walk through. Dishonored's bug check 1Eh (an
// instruction fetch at a garbage address, 1 run in 4 or so) is what it was added for.
void core::print_stack_code_words(u64 sp) {
    std::fprintf(stderr, "[xbox360]   code-like words above %08llx:", static_cast<unsigned long long>(sp));
    u32 shown = 0;
    for (u64 at = sp & ~3ull; at < (sp & ~3ull) + 0x1000 && shown < 96; at += 4) {
        const translation t = translate(at, access::read);
        if (t.what == translation::kind::fault) break;
        const u8 *p = bytes_at(t, 4, false);
        if (!p) break;
        const u32 v = (u32(p[0]) << 24) | (u32(p[1]) << 16) | (u32(p[2]) << 8) | p[3];
        if ((v >= 0x80000000u && v < 0x80200000u) || (v >= 0x82000000u && v < 0x90000000u)) {
            std::fprintf(stderr, "%s+%llx:%08x", shown % 8 ? " " : "\n[xbox360]     ", static_cast<unsigned long long>(at - sp), v);
            ++shown;
        }
    }
    std::fprintf(stderr, "\n");
}

// New translation generations by cause (generation_causes): since `from` a second over `secs`, or
// in all where `from` is null.
void core::print_generation_causes(const std::array<u64, GEN_CAUSES> *from, double secs) {
    static constexpr const char *names[GEN_CAUSES] = {"",           "a segment",          "every segment",    "HRMOR",
                                                      "the context", "TLB, no host layer", "TLB, VSID-0 count to or from 0",      "TLB, past its segment",
                                                      "TLB, a VSID many EAs reach",              "TLB, across 4 GB"};
    char line[600];
    int n = std::snprintf(line, sizeof line, "%s", from ? "[xbox360 profile]   new generations a second by cause:" : "[xbox360] new translation generations by cause:");
    bool any = false;
    for (u32 k = 1; k < GEN_CAUSES; ++k) {
        const u64 count = generation_causes[k] - (from ? (*from)[k] : 0);
        if (!count || n >= static_cast<int>(sizeof line)) continue;
        any = true;
        n += from ? std::snprintf(line + n, sizeof line - n, " %s %.0f;", names[k], count / secs)
                  : std::snprintf(line + n, sizeof line - n, " %s %llu;", names[k], static_cast<unsigned long long>(count));
    }
    if (any) std::fprintf(stderr, "%s\n", line);
    if (!from) {
        std::fprintf(stderr, "[xbox360] TLB entry changes taken page by page: %llu; %llu mappings refused as the core's other thread had changed their translation\n",
                     static_cast<unsigned long long>(precise_tlb_changes.load()), static_cast<unsigned long long>(translations_overtaken.load()));
        static constexpr const char *regs[3] = {"LPCR", "LPIDR", "HID6"};
        for (u32 r = 0; r < 3; ++r)
            if (const u64 same = context_writes[r][0].load(), changed = context_writes[r][1].load(); same || changed)
                std::fprintf(stderr, "[xbox360]   %s written %llu times: %llu changed what translations depend on (a new generation each)\n", regs[r],
                             static_cast<unsigned long long>(same + changed), static_cast<unsigned long long>(changed));
        std::vector<std::pair<u64, u64>> pcs(context_change_pcs.begin(), context_change_pcs.end());
        std::sort(pcs.begin(), pcs.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
        for (size_t i = 0; i < pcs.size() && i < 6; ++i)
            std::fprintf(stderr, "[xbox360]     changed at %016llx: %llu\n", static_cast<unsigned long long>(pcs[i].first),
                         static_cast<unsigned long long>(pcs[i].second));
    }
}
} // namespace XBOX360
