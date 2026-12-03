// The PPE's software-loaded TLB and its SLB on the Xbox 360's CPU core, loaded the way the second
// boot stage (CD) loads them: the entries below are its own (TLB_Index, TLB_RPN, TLB_VPN), with
// HID6's large page sizes 64 KB (LP=0) and 16 MB (LP=1).
#include <cstdio>

#include "component/cpu/ppc/ppc.h"

using namespace PPC;

namespace {

int failures = 0;

void check(bool ok, const char *what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

void load_entry(PPC::core &c, u64 index, u64 rpn, u64 vpn) {
    c.write_spr(947, index);
    c.write_spr(949, rpn);
    c.write_spr(948, vpn);
}

void fresh(PPC::core &c) {
    c.reset();
    c.shared->hid[6] = 0b1000ull << 44; // LB: LP=0 64 KB, LP=1 16 MB
}

} // namespace

int main() {
    PPC::core c{};
    PPC::core::tlb_hit hit;

    // CD's 16 MB page for segment 1: EA 0x10000000 under VSID 1 to the SoC at 0x200_0000_0000.
    fresh(c);
    load_entry(c, 0x102, (0x200ull << 32) | 0x11be, 0x1005);
    check(!c.stopped, "a 16 MB entry at its hashed class is accepted");
    check(c.tlb_translate(1, 0x100000fc, 24, false, hit), "the 16 MB page is found");
    check(hit.physical == 0x200000000fcull && hit.page_bytes == 16u << 20, "the 16 MB page's real address");
    check(!c.tlb_translate(1, 0x100000fc, 16, false, hit), "a 64 KB lookup does not match a 16 MB page");
    check(!c.tlb_translate(2, 0x100000fc, 24, false, hit), "another VSID does not match");

    // CD's first 64 KB page of segment 0: EA 0x280000 under VSID 0 to a protected view of RAM.
    load_entry(c, (0x4000ull << 32) | 0x284, (0x150ull << 32) | 0x280196, 0x5);
    check(!c.stopped, "a 64 KB entry at its hashed class is accepted");
    check(c.tlb_translate(0, 0x28abcd, 16, true, hit), "the 64 KB page is found");
    check(hit.physical == 0x1500028abcdull && hit.page_bytes == 0x10000, "the 64 KB page's real address");
    check(c.tlb_translate(0, 0x28abcd, 0, false, hit), "a lookup of any size finds the 64 KB page");
    check(!c.tlb_translate(0, 0x29abcd, 0, false, hit), "the next 64 KB page is not mapped");

    // CD's segment 1 entry: ESID 1 to VSID 1, 16 MB pages, no-execute.
    c.regs.slb[1] = {0x18000000ull, 0x1310ull};
    PPC::core::segment seg;
    check(c.segment_lookup(0x100000fc, false, seg), "segment 1 is found");
    check(seg.vsid == 1 && seg.shift == 24 && seg.no_execute && !seg.ks && !seg.kp, "segment 1's VSID, size and keys");
    check(!c.segment_lookup(0x20000000, false, seg), "segment 2 has no entry");
    c.regs.slb[0] = {0x08000000ull, 0x100ull};
    check(c.segment_lookup(0x280000, true, seg) && seg.vsid == 0 && seg.shift == 16, "segment 0 in 64 KB pages");

    // tlbiel of the 16 MB page (RB: the EA, LP in bit 12) drops it and leaves the 64 KB one.
    c.tlb_invalidate(0x10000000ull | 0x1000, true, true);
    check(!c.tlb_translate(1, 0x100000fc, 24, false, hit), "tlbiel drops the 16 MB page");
    check(c.tlb_translate(0, 0x280000, 16, false, hit), "tlbiel leaves the 64 KB page");

    // tlbiel with IS = 11 drops the whole class RB 44:51 (the hypervisor clears the TLB with 256 of
    // these: RB = 0xC00 + class << 12). The 64 KB page is at class 0x28.
    c.tlb_invalidate(0xC00 | (0x27ull << 12), false, true);
    check(c.tlb_translate(0, 0x280000, 16, false, hit), "a class invalidate leaves other classes");
    c.tlb_invalidate(0xC00 | (0x28ull << 12), false, true);
    check(!c.tlb_translate(0, 0x280000, 16, false, hit), "a class invalidate drops its class");

    // A miss's index hint: the class by the hash and the lowest invalid way, else the pseudo-LRU's.
    fresh(c);
    load_entry(c, (0x4000ull << 32) | 0x284, (0x150ull << 32) | 0x280196, 0x5); // class 0x28, way 1
    c.tlb_miss_hint(0, 0x280000, 16);
    check(c.regs.tlb_access[0] == ((0x28u << 4) | 8), "the hint names class 0x28 and its free way 0");
    for (u32 way = 0; way < 4; ++way) // fill the class: ways 0, 1, 2, 3 in that order
        load_entry(c, (0x4000ull << 32) | 0x280 | (8u >> way), (0x150ull << 32) | 0x280196, 0x5);
    c.tlb_miss_hint(0, 0x280000, 16);
    check((c.regs.tlb_access[0] & 0xf) == 8, "with every way used, the least recently used (way 0) is replaced");
    check(c.tlb_translate(0, 0x280000, 16, false, hit), "the class's entry translates");

    // An interrupt (Book III Figure 35): SRR0/SRR1, relocation and EE off, 64-bit, HV with LPES1 0.
    fresh(c);
    c.regs.msr = MSR_EE | MSR_IR | MSR_DR | MSR_PR | MSR_ME | (1ull << 25);
    c.regs.pc = 0x80001234;
    c.interrupt(VEC_ISI, 0x80001230, SRR1_NOT_FOUND);
    check(c.regs.pc == VEC_ISI && c.regs.srr0 == 0x80001230, "the vector and SRR0");
    check(c.regs.srr1 == (SRR1_NOT_FOUND | MSR_EE | MSR_IR | MSR_DR | MSR_PR | MSR_ME | (1ull << 25)),
          "SRR1: the cause and the MSR's bits");
    check(c.regs.msr == (MSR_SF | MSR_HV | MSR_ME), "the MSR the interrupt sets (VEC, bit 25, cleared as FP is)");

    // An entry written at a class other than its hash's stops the core: the page sizes are wrong.
    fresh(c);
    load_entry(c, 0x112, (0x200ull << 32) | 0x11be, 0x1005);
    check(c.stopped, "an entry at the wrong class stops the core");

    std::printf("ppc-tlb-tests: %s (%d failed)\n", failures ? "FAILED" : "passed", failures);
    return failures ? 1 : 0;
}
