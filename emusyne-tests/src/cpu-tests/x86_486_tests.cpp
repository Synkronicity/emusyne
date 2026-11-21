#include "x86_execution_config.h"
#include "helpers/page_aligned_ram.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <initializer_list>

#include "helpers/int.h"
#include "component/cpu/x86/x86.h"

#include "x86_486_tests.h"

// Directed tests for the 80486 additions to the 386 core.
//
// The SingleStepTests corpora stop at the 386, so unlike every other x86 generation here there is
// no captured-silicon reference to diff against. These cases therefore encode two things: the
// architectural definition from the Intel manual, and the specific edge cases the Bochs
// implementation makes explicit -- the same-register XADD ordering, the CMPXCHG write-back that
// happens on the mismatch path as well as the match path, and the undefined 16-bit BSWAP.
//
// Every case runs one instruction in real mode at 0000:0100 with flat segment caches. Faults are
// observed rather than caught: the real-mode IVT is primed so each vector lands on a recognisable
// offset, and the test asserts on where CS:IP ended up.

namespace x86test486 {

static constexpr u32 FAULT_IP_BASE = 0xE000; // vector n parks at 0000:(E000 + n*0x100)

template<X86::variants V>
struct bench {
    X86::core<V> cpu{x86_test::execution};
    u8 *mem{};
    u32 wlog[256]{};
    u32 wlog_n{};

    static u8 rd8(void *ptr, u32 addr) { return static_cast<bench *>(ptr)->mem[addr & 0xFFFFFF]; }
    static void wr8(void *ptr, u32 addr, u8 val) {
        auto *th = static_cast<bench *>(ptr);
        th->mem[addr & 0xFFFFFF] = val;
        if (th->wlog_n < 256) th->wlog[th->wlog_n++] = addr & 0xFFFFFF;
    }

    static u8 in8(void *, u16) { return 0xFF; }
    static void out8(void *, u16, u8) {}

    bench() {
        mem = static_cast<u8 *>(page_aligned_ram::allocate(0x1000000));
        cpu.bus_ptr = this;
        cpu.read8 = &bench::rd8;
        cpu.write8 = &bench::wr8;
        cpu.in8 = &bench::in8;
        cpu.out8 = &bench::out8;
    }

    ~bench() { page_aligned_ram::release(mem); }

    void prime(std::initializer_list<u8> code) { prime(code.begin(), static_cast<u8>(code.size())); }

    // Reset to a clean real-mode state and lay the instruction down at 0000:0100.
    void prime(const u8 *code, u8 len) {
        cpu.reset();
        cpu.regs = X86::REGS{};
        cpu.regs.F.unpack(0x0002);
        cpu.regs.EIP = 0x100;
        cpu.regs.ESP = 0x2000;
        for (u32 i = 0; i < 6; i++) cpu.segd[i] = {0, 0xFFFF, false};
        memset(mem, 0, 0x10000);
        wlog_n = 0;
        for (u8 i = 0; i < len; i++) mem[0x100 + i] = code[i];
        for (u32 v = 0; v < 32; v++) { // IVT: vector v -> 0000:(E000 + v*0x100)
            u32 off = FAULT_IP_BASE + v * 0x100;
            mem[v * 4 + 0] = static_cast<u8>(off & 0xFF);
            mem[v * 4 + 1] = static_cast<u8>(off >> 8);
            mem[v * 4 + 2] = 0;
            mem[v * 4 + 3] = 0;
        }
    }

    [[nodiscard]] u32 rd32(u32 a) const {
        return mem[a] | (mem[a + 1] << 8) | (mem[a + 2] << 16) | (static_cast<u32>(mem[a + 3]) << 24);
    }

    [[nodiscard]] u16 rd16(u32 a) const { return mem[a] | (mem[a + 1] << 8); }
    [[nodiscard]] u64 rd64(u32 a) const {
        return rd32(a) | (static_cast<u64>(rd32(a + 4)) << 32);
    }

    void wr32(u32 a, u32 v) {
        mem[a] = v & 0xFF; mem[a + 1] = (v >> 8) & 0xFF;
        mem[a + 2] = (v >> 16) & 0xFF; mem[a + 3] = v >> 24;
    }

    // true when the last step ended in the handler for `vector`
    [[nodiscard]] bool faulted(u8 vector) const {
        return cpu.regs.CS == 0 && cpu.regs.EIP == FAULT_IP_BASE + vector * 0x100u;
    }

    [[nodiscard]] bool no_fault() const { return cpu.regs.EIP < FAULT_IP_BASE; }
    [[nodiscard]] bool wrote(u32 addr) const {
        for (u32 i = 0; i < wlog_n; i++) if (wlog[i] == addr) return true;
        return false;
    }
};

static u32 g_pass = 0, g_fail = 0;

static void check(bool ok, const char *what) {
    if (ok) { g_pass++; return; }
    g_fail++;
    printf("\n  FAIL  %s", what);
}

static void check_eq(u32 got, u32 want, const char *what) {
    if (got == want) { g_pass++; return; }
    g_fail++;
    printf("\n  FAIL  %-44s got %08X want %08X", what, got, want);
}

template<X86::variants V>
static void test_byte_shift_carry_policy(bench<V> &b, bool recirculates,
                                         const char *model) {
    char what[96];
    b.prime({0xC0, 0xE0, 0x10}); // SHL AL,16
    b.cpu.regs.AL = 1;
    b.cpu.step();
    snprintf(what, sizeof what, "%s byte SHL count-16 carry policy", model);
    check_eq(b.cpu.regs.F.CF, recirculates, what);

    b.prime({0xC0, 0xE8, 0x10}); // SHR AL,16
    b.cpu.regs.AL = 0x80;
    b.cpu.step();
    snprintf(what, sizeof what, "%s byte SHR count-16 carry policy", model);
    check_eq(b.cpu.regs.F.CF, recirculates, what);
}

template<X86::variants V>
static void test_dshift16_generation_policy(bench<V> &b, bool p6_wrap,
                                             const char *model) {
    char what[96];
    // Real mode: the word forms take no operand-size prefix (66 would make these EAX,EDX).
    b.prime({0x0F, 0xA4, 0xD0, 0x11}); // SHLD AX,DX,17
    b.cpu.regs.EAX = 0x8000;
    b.cpu.regs.EDX = 0x4003;
    b.cpu.step();
    snprintf(what, sizeof what, "%s word SHLD count-17 generation policy", model);
    check_eq(b.cpu.regs.AX, p6_wrap ? 0x8007 : 0x8006, what);

    b.prime({0x0F, 0xAC, 0xD0, 0x11}); // SHRD AX,DX,17
    b.cpu.regs.EAX = 0x8000;
    b.cpu.regs.EDX = 0x4003;
    b.cpu.step();
    snprintf(what, sizeof what, "%s word SHRD count-17 generation policy", model);
    check_eq(b.cpu.regs.AX, p6_wrap ? 0x2001 : 0xA001, what);
}

template<X86::variants V>
static u32 run_virtual(bench<V> &b, u32 max_instructions) {
    u64 master_cycles = 0;
    const i64 next_event = -1;
    b.cpu.set_fast_ram(b.mem, 0x1000000);
    b.cpu.begin_virtual_block();
    const u32 retired =
        b.cpu.run_virtual_block(&master_cycles, &next_event, ~u64{}, max_instructions);
    b.cpu.end_virtual_block();
    return retired;
}

// What run_virtual returns for a block that retired `cells`: only the diagnostic builds count
// retirement; a normal build returns 0, and the state the block leaves is the proof.
static constexpr u32 retired(u32 cells) {
#if defined(PC_CI_RUNTIME_PROFILES) || (defined(PC_LOCKSTEP_DIAG) && PC_LOCKSTEP_DIAG)
    return cells;
#else
    (void)cells;
    return 0;
#endif
}

// --------------------------------------------------------- cached interpreter

static void test_cached_interpreter(bench<X86::v80486> &b) {
    // A cold virtual-block miss must decode the complete basic block before executing cell zero.
    // Include both an accumulator immediate and a ModR/M immediate (opcode 83: classifier bug).
    b.prime({
        0xB8, 0x34, 0x12,       // MOV AX,1234h
        0x40,                   // INC AX
        0x83, 0xC0, 0x02,       // ADD AX,+2
        0xEB, 0xFE,             // JMP $
    });
    check_eq(run_virtual(b, 3), retired(3), "cached cold miss retires requested cells");
    check_eq(b.cpu.regs.AX, 0x1237, "cached cold miss executes decoded immediates");
    check_eq(b.cpu.regs.EIP, 0x107, "cached cold miss advances to block terminator");

    // Ahead decode is deliberately confined to the one fetch page validated by the precise
    // instruction prologue. An instruction which straddles the edge must execute through the
    // ordinary fetch path rather than disappearing or using an unchecked byte.
    b.prime({});
    b.cpu.regs.EIP = 0x0FFF;
    b.mem[0x0FFF] = 0xB8; // MOV AX,5678h
    b.mem[0x1000] = 0x78;
    b.mem[0x1001] = 0x56;
    check_eq(run_virtual(b, 1), retired(1), "page-split cold instruction retires");
    check_eq(b.cpu.regs.AX, 0x5678, "page-split cold instruction falls back correctly");
    check_eq(b.cpu.regs.EIP, 0x1002, "page-split cold instruction advances correctly");

    // Warm a decoded target, modify its immediate through guest code on the same physical page,
    // then revisit it. The write must invalidate the old target even though the modifying block
    // itself was decoded ahead of execution.
    b.prime({});
    const u8 target[] = {
        0xB8, 0x11, 0x11,       // 0110: MOV AX,1111h
        0xEB, 0x0B,             // 0113: JMP 0120h
    };
    const u8 modifier[] = {
        0xC7, 0x06, 0x11, 0x01, 0x22, 0x22, // 0120: MOV word [0111h],2222h
        0xEB, 0xE8,                         // 0126: JMP 0110h
    };
    memcpy(b.mem + 0x110, target, sizeof target);
    memcpy(b.mem + 0x120, modifier, sizeof modifier);
    b.cpu.regs.EIP = 0x110;
    check_eq(run_virtual(b, 2), retired(2), "cached target warms");
    check_eq(b.cpu.regs.AX, 0x1111, "cached target executes original immediate");
    check_eq(b.cpu.regs.EIP, 0x120, "cached target branches to modifier");
    check_eq(run_virtual(b, 2), retired(2), "cached modifier retires");
    check_eq(b.cpu.regs.EIP, 0x110, "cached modifier branches back to target");
    check_eq(run_virtual(b, 1), retired(1), "modified cached target retires");
    check_eq(b.cpu.regs.AX, 0x2222, "guest write invalidates decoded target");
}

static void test_rep_scheduler_budget() {
    // A legacy-timed REP stops after the first iteration which reaches or crosses the event,
    // preserves the committed iterations, and rewinds EIP to the REP prefix for the next slice.
    bench<X86::v80486> b486;
    b486.prime({0xF3, 0x67, 0xA4}); // REP MOVSB with ECX/ESI/EDI
    b486.cpu.regs.ECX = 10;
    b486.cpu.regs.ESI = 0x300;
    b486.cpu.regs.EDI = 0x400;
    b486.cpu.segd[X86::SEG_DS].flat = true;
    b486.cpu.segd[X86::SEG_ES].flat_write = true;
    for (u32 n = 0; n < 10; n++) b486.mem[0x300 + n] = static_cast<u8>(0x80 + n);
    b486.cpu.set_fast_ram(b486.mem, 0x1000000);

    u64 master_cycles = 0;
    i64 next_event = 40;
    b486.cpu.begin_virtual_block();
    check_eq(b486.cpu.run_virtual_block(&master_cycles, &next_event, ~u64{}, 1), 1,
             "REP budget slice retires one restartable instruction");
    b486.cpu.end_virtual_block();
    check_eq(b486.cpu.regs.ECX, 7, "REP budget executes first deadline-crossing iteration");
    check_eq(b486.cpu.regs.ESI, 0x303, "REP budget commits source index");
    check_eq(b486.cpu.regs.EDI, 0x403, "REP budget commits destination index");
    check_eq(b486.cpu.regs.EIP, 0x100, "REP budget rewinds EIP to prefix");
    check(master_cycles >= static_cast<u64>(next_event), "REP budget reaches scheduler deadline");
    check(memcmp(b486.mem + 0x300, b486.mem + 0x400, 3) == 0,
          "REP budget commits only completed MOVS elements");
    check_eq(b486.mem[0x403], 0, "REP budget leaves next MOVS element untouched");

    next_event = -1;
    b486.cpu.begin_virtual_block();
    b486.cpu.run_virtual_block(&master_cycles, &next_event, ~u64{}, 1);
    b486.cpu.end_virtual_block();
    check_eq(b486.cpu.regs.ECX, 0, "REP resumes and completes remaining iterations");
    check_eq(b486.cpu.regs.EIP, 0x103, "completed REP advances past instruction");
    check(memcmp(b486.mem + 0x300, b486.mem + 0x400, 10) == 0,
          "resumed REP preserves complete copy");

    // Plain-interpreter and diagnostic execution enter through step_unchecked rather than
    // run_virtual_block. They receive the same scheduler context explicitly.
    b486.prime({0xF3, 0x67, 0xA4});
    b486.cpu.regs.ECX = 10;
    b486.cpu.regs.ESI = 0x300;
    b486.cpu.regs.EDI = 0x400;
    for (u32 n = 0; n < 10; n++) {
        b486.mem[0x300 + n] = static_cast<u8>(0x40 + n);
        b486.mem[0x400 + n] = 0;
    }
    master_cycles = 0;
    next_event = 40;
    b486.cpu.begin_scheduler_slice(&master_cycles, &next_event, ~u64{});
    const u32 direct_cycles = b486.cpu.step();
    b486.cpu.end_scheduler_slice();
    master_cycles += direct_cycles;
    check_eq(b486.cpu.regs.ECX, 7, "direct-step REP honors scheduler budget");
    check_eq(b486.cpu.regs.ESI, 0x303, "direct-step REP commits source index");
    check_eq(b486.cpu.regs.EDI, 0x403, "direct-step REP commits destination index");
    check_eq(b486.cpu.regs.EIP, 0x100, "direct-step REP remains restartable");
    check(master_cycles >= static_cast<u64>(next_event),
          "direct-step REP reaches scheduler deadline");

    // Pentium cells contain one iteration's static cost. A sliced REP must use it dynamically
    // instead of collapsing all iterations to the single-cycle total.
    bench<X86::v80586> b586;
    b586.prime({0xF3, 0x67, 0xAA}); // REP STOSB with ECX/EDI
    b586.cpu.regs.ECX = 10;
    b586.cpu.regs.EDI = 0x500;
    b586.cpu.regs.AL = 0x5A;
    b586.cpu.set_fast_ram(b586.mem, 0x1000000);
    master_cycles = 0;
    next_event = 4;
    b586.cpu.begin_virtual_block();
    b586.cpu.run_virtual_block(&master_cycles, &next_event, ~u64{}, 1);
    b586.cpu.end_virtual_block();
    check_eq(b586.cpu.regs.ECX, 6, "P5 REP budget uses modeled per-iteration cost");
    check_eq(static_cast<u32>(master_cycles), 4, "P5 REP slice charges executed iterations");
    check_eq(b586.cpu.regs.EIP, 0x100, "P5 REP slice remains restartable");
    check(b586.mem[0x500] == 0x5A && b586.mem[0x503] == 0x5A &&
              b586.mem[0x504] == 0,
          "P5 REP slice writes exactly its budget");

    // Natural completion on the deadline must schedule immediately without rewinding EIP.
    b586.prime({0xF3, 0x67, 0xAA});
    b586.cpu.regs.ECX = 4;
    b586.cpu.regs.EDI = 0x500;
    b586.cpu.regs.AL = 0xA5;
    b586.cpu.set_fast_ram(b586.mem, 0x1000000);
    master_cycles = 0;
    next_event = 4;
    b586.cpu.begin_virtual_block();
    b586.cpu.run_virtual_block(&master_cycles, &next_event, ~u64{}, 1);
    b586.cpu.end_virtual_block();
    check_eq(b586.cpu.regs.ECX, 0, "deadline-ending REP completes CX");
    check_eq(b586.cpu.regs.EIP, 0x103, "deadline-ending REP keeps advanced EIP");
    check_eq(static_cast<u32>(master_cycles), 4, "deadline-ending REP schedules immediately");

    // The same rule applies when REPE/REPNE completes because its condition changes.
    b586.prime({0xF3, 0xAE}); // REPE SCASB
    b586.cpu.regs.CX = 10;
    b586.cpu.regs.DI = 0x600;
    b586.cpu.regs.AL = 0x11;
    b586.mem[0x600] = 0x22;
    master_cycles = 0;
    next_event = 4;
    b586.cpu.begin_virtual_block();
    b586.cpu.run_virtual_block(&master_cycles, &next_event, ~u64{}, 1);
    b586.cpu.end_virtual_block();
    check_eq(b586.cpu.regs.CX, 9, "deadline-ending REPE commits one comparison");
    check_eq(b586.cpu.regs.DI, 0x601, "deadline-ending REPE advances index");
    check_eq(b586.cpu.regs.EIP, 0x102, "condition-ending REPE keeps advanced EIP");
    check_eq(static_cast<u32>(master_cycles), 4, "condition-ending REPE schedules immediately");
}

// ---------------------------------------------------------------- BSWAP

static void test_bswap(bench<X86::v80486> &b) {
    b.prime({0x66, 0x0F, 0xC8}); // BSWAP EAX
    b.cpu.regs.EAX = 0x12345678;
    b.cpu.step();
    check_eq(b.cpu.regs.EAX, 0x78563412, "BSWAP EAX 12345678");

    b.prime({0x66, 0x0F, 0xC9}); // BSWAP ECX
    b.cpu.regs.ECX = 0x000000FF;
    b.cpu.step();
    check_eq(b.cpu.regs.ECX, 0xFF000000, "BSWAP ECX 000000FF");

    b.prime({0x66, 0x0F, 0xCF}); // BSWAP EDI -- highest register encoding
    b.cpu.regs.EDI = 0xAABBCCDD;
    b.cpu.step();
    check_eq(b.cpu.regs.EDI, 0xDDCCBBAA, "BSWAP EDI AABBCCDD");

    // BSWAP is its own inverse.
    b.prime({0x66, 0x0F, 0xC8, 0x66, 0x0F, 0xC8});
    b.cpu.regs.EAX = 0xDEADBEEF;
    b.cpu.step();
    b.cpu.step();
    check_eq(b.cpu.regs.EAX, 0xDEADBEEF, "BSWAP EAX twice is identity");

    // BSWAP must not touch flags.
    b.prime({0x66, 0x0F, 0xC8});
    b.cpu.regs.EAX = 0x00000001;
    b.cpu.regs.F.CF = 1; b.cpu.regs.F.ZF = 1; b.cpu.regs.F.SF = 1; b.cpu.regs.F.OF = 1;
    b.cpu.step();
    check(b.cpu.regs.F.CF && b.cpu.regs.F.ZF && b.cpu.regs.F.SF && b.cpu.regs.F.OF,
          "BSWAP preserves flags");

    // 16-bit operand size is architecturally undefined; the part zeroes the register.
    b.prime({0x0F, 0xC8}); // no 66 prefix -> 16-bit in real mode
    b.cpu.regs.EAX = 0x11223344;
    b.cpu.step();
    check_eq(b.cpu.regs.AX, 0x0000, "BSWAP AX (undefined 16-bit form) zeroes");
}

// ---------------------------------------------------------------- CMPXCHG

static void test_cmpxchg(bench<X86::v80486> &b) {
    // Register form, accumulator matches: destination takes the source, ZF set, EAX unchanged.
    b.prime({0x66, 0x0F, 0xB1, 0xCB}); // CMPXCHG EBX, ECX
    b.cpu.regs.EAX = 5; b.cpu.regs.EBX = 5; b.cpu.regs.ECX = 0x99;
    b.cpu.step();
    check_eq(b.cpu.regs.EBX, 0x99, "CMPXCHG match: dest <- src");
    check_eq(b.cpu.regs.EAX, 5, "CMPXCHG match: acc unchanged");
    check(b.cpu.regs.F.ZF == 1, "CMPXCHG match: ZF set");

    // Register form, mismatch: accumulator takes the destination, ZF clear, dest unchanged.
    b.prime({0x66, 0x0F, 0xB1, 0xCB});
    b.cpu.regs.EAX = 5; b.cpu.regs.EBX = 7; b.cpu.regs.ECX = 0x99;
    b.cpu.step();
    check_eq(b.cpu.regs.EAX, 7, "CMPXCHG mismatch: acc <- dest");
    check_eq(b.cpu.regs.EBX, 7, "CMPXCHG mismatch: dest unchanged");
    check(b.cpu.regs.F.ZF == 0, "CMPXCHG mismatch: ZF clear");

    // Flags are the full result of the comparison, not just ZF.
    b.prime({0x66, 0x0F, 0xB1, 0xCB});
    b.cpu.regs.EAX = 1; b.cpu.regs.EBX = 2; b.cpu.regs.ECX = 0;
    b.cpu.step();
    check(b.cpu.regs.F.CF == 1, "CMPXCHG 1-2 borrows: CF set");
    check(b.cpu.regs.F.SF == 1, "CMPXCHG 1-2 negative: SF set");

    // Memory form, match.
    b.prime({0x66, 0x0F, 0xB1, 0x0E, 0x00, 0x30}); // CMPXCHG [3000], ECX
    b.wr32(0x3000, 0x4444);
    b.cpu.regs.EAX = 0x4444; b.cpu.regs.ECX = 0xCAFE;
    b.cpu.step();
    check_eq(b.rd32(0x3000), 0xCAFE, "CMPXCHG mem match: dest <- src");
    check(b.cpu.regs.F.ZF == 1, "CMPXCHG mem match: ZF set");

    // Memory form, mismatch. The destination is still written -- the bus cycle is a locked
    // read-modify-write on both paths, which is what makes this a usable spinlock primitive.
    b.prime({0x66, 0x0F, 0xB1, 0x0E, 0x00, 0x30});
    b.wr32(0x3000, 0x1111);
    b.wlog_n = 0; // prime() already cleared it; reset again so wr32 above is not counted
    b.cpu.regs.EAX = 0x2222; b.cpu.regs.ECX = 0xCAFE;
    b.cpu.step();
    check_eq(b.rd32(0x3000), 0x1111, "CMPXCHG mem mismatch: memory keeps its value");
    check_eq(b.cpu.regs.EAX, 0x1111, "CMPXCHG mem mismatch: acc <- dest");
    check(b.wrote(0x3000), "CMPXCHG mem mismatch still performs the write-back");

    // 8-bit form.
    b.prime({0x0F, 0xB0, 0xCB}); // CMPXCHG BL, CL
    b.cpu.regs.EAX = 0x33; b.cpu.regs.EBX = 0x33; b.cpu.regs.ECX = 0x77;
    b.cpu.step();
    check_eq(b.cpu.regs.BL, 0x77, "CMPXCHG r/m8 match: dest <- src");
    check(b.cpu.regs.F.ZF == 1, "CMPXCHG r/m8 match: ZF set");

    b.prime({0x0F, 0xB0, 0xCB});
    b.cpu.regs.EAX = 0x33; b.cpu.regs.EBX = 0x44; b.cpu.regs.ECX = 0x77;
    b.cpu.step();
    check_eq(b.cpu.regs.AL, 0x44, "CMPXCHG r/m8 mismatch: acc <- dest");
    check_eq(b.cpu.regs.BL, 0x44, "CMPXCHG r/m8 mismatch: dest unchanged");

    // 16-bit form (no 66 prefix in real mode).
    b.prime({0x0F, 0xB1, 0xCB}); // CMPXCHG BX, CX
    b.cpu.regs.EAX = 0x1234; b.cpu.regs.EBX = 0x1234; b.cpu.regs.ECX = 0x5678;
    b.cpu.step();
    check_eq(b.cpu.regs.BX, 0x5678, "CMPXCHG r/m16 match: dest <- src");
}

// ---------------------------------------------------------------- XADD

static void test_xadd(bench<X86::v80486> &b) {
    b.prime({0x66, 0x0F, 0xC1, 0xCB}); // XADD EBX, ECX
    b.cpu.regs.EBX = 10; b.cpu.regs.ECX = 3;
    b.cpu.step();
    check_eq(b.cpu.regs.EBX, 13, "XADD: dest <- sum");
    check_eq(b.cpu.regs.ECX, 10, "XADD: src <- old dest");

    // Source and destination naming the same register: the sum must be what survives.
    b.prime({0x66, 0x0F, 0xC1, 0xC0}); // XADD EAX, EAX
    b.cpu.regs.EAX = 5;
    b.cpu.step();
    check_eq(b.cpu.regs.EAX, 10, "XADD EAX, EAX: sum wins over the exchange");

    // Flags come from the addition.
    b.prime({0x66, 0x0F, 0xC1, 0xCB});
    b.cpu.regs.EBX = 0xFFFFFFFF; b.cpu.regs.ECX = 1;
    b.cpu.step();
    check_eq(b.cpu.regs.EBX, 0, "XADD carry-out: dest wraps to 0");
    check(b.cpu.regs.F.CF == 1, "XADD carry-out: CF set");
    check(b.cpu.regs.F.ZF == 1, "XADD carry-out: ZF set");

    b.prime({0x66, 0x0F, 0xC1, 0xCB});
    b.cpu.regs.EBX = 0x7FFFFFFF; b.cpu.regs.ECX = 1;
    b.cpu.step();
    check(b.cpu.regs.F.OF == 1, "XADD signed overflow: OF set");
    check(b.cpu.regs.F.SF == 1, "XADD signed overflow: SF set");

    // Memory form.
    b.prime({0x66, 0x0F, 0xC1, 0x0E, 0x00, 0x30}); // XADD [3000], ECX
    b.wr32(0x3000, 100);
    b.cpu.regs.ECX = 23;
    b.cpu.step();
    check_eq(b.rd32(0x3000), 123, "XADD mem: dest <- sum");
    check_eq(b.cpu.regs.ECX, 100, "XADD mem: src <- old dest");

    // 8-bit form.
    b.prime({0x0F, 0xC0, 0xCB}); // XADD BL, CL
    b.cpu.regs.EBX = 0x20; b.cpu.regs.ECX = 0x05;
    b.cpu.step();
    check_eq(b.cpu.regs.BL, 0x25, "XADD r/m8: dest <- sum");
    check_eq(b.cpu.regs.CL, 0x20, "XADD r/m8: src <- old dest");

    // 16-bit form.
    b.prime({0x0F, 0xC1, 0xCB}); // XADD BX, CX
    b.cpu.regs.EBX = 0x1000; b.cpu.regs.ECX = 0x0234;
    b.cpu.step();
    check_eq(b.cpu.regs.BX, 0x1234, "XADD r/m16: dest <- sum");
    check_eq(b.cpu.regs.CX, 0x1000, "XADD r/m16: src <- old dest");
}

// ---------------------------------------------------------------- CPUID

static void test_cpuid(bench<X86::v80486> &b) {
    b.prime({0x0F, 0xA2});
    b.cpu.regs.EAX = 0;
    b.cpu.step();
    check_eq(b.cpu.regs.EAX, 1, "CPUID.0 highest leaf");
    check_eq(b.cpu.regs.EBX, 0x756E6547, "CPUID.0 EBX 'Genu'");
    check_eq(b.cpu.regs.EDX, 0x49656E69, "CPUID.0 EDX 'ineI'");
    check_eq(b.cpu.regs.ECX, 0x6C65746E, "CPUID.0 ECX 'ntel'");

    b.prime({0x0F, 0xA2});
    b.cpu.regs.EAX = 1;
    b.cpu.step();
    check_eq(b.cpu.regs.EAX & 0xF00, 0x400, "CPUID.1 family 4");
    check_eq((b.cpu.regs.EAX >> 4) & 0xF, 8, "CPUID.1 model 8 (DX4)");
    check_eq(b.cpu.regs.EDX & 1, 1, "CPUID.1 FPU present");
    check_eq((b.cpu.regs.EDX >> 4) & 1, 0, "CPUID.1 no TSC (that is a Pentium feature)");
    check_eq((b.cpu.regs.EDX >> 8) & 1, 0, "CPUID.1 no CMPXCHG8B");
    // CPUID may only claim what the core actually implements. QEMU's 486 model advertises VME and
    // PSE; both are Pentium features, and we have neither (no CR4, and xlate() has no 4 MB page
    // path). A guest that believed us would take a path that then fails.
    check_eq((b.cpu.regs.EDX >> 1) & 1, 0, "CPUID.1 no VME -- unimplemented, must not be claimed");
    check_eq((b.cpu.regs.EDX >> 3) & 1, 0, "CPUID.1 no PSE -- unimplemented, must not be claimed");

    // An input above the highest supported leaf returns the highest leaf's data.
    b.prime({0x0F, 0xA2});
    b.cpu.regs.EAX = 99;
    b.cpu.step();
    check_eq(b.cpu.regs.EAX & 0xF00, 0x400, "CPUID out-of-range leaf returns leaf 1");
}

// ---------------------------------------------------------------- system instructions

static void test_system(bench<X86::v80486> &b) {
    // WBINVD and INVD are permitted in real mode (CPL is always 0 there).
    b.prime({0x0F, 0x09});
    b.cpu.step();
    check(b.no_fault() && b.cpu.regs.EIP == 0x102, "WBINVD executes in real mode");

    b.prime({0x0F, 0x08});
    b.cpu.step();
    check(b.no_fault() && b.cpu.regs.EIP == 0x102, "INVD executes in real mode");

    // INVLPG takes a memory operand; the register form is #UD.
    b.prime({0x0F, 0x01, 0x3E, 0x00, 0x30}); // INVLPG [3000]
    b.cpu.step();
    check(b.no_fault() && b.cpu.regs.EIP == 0x105, "INVLPG m executes in real mode");

    b.prime({0x0F, 0x01, 0xFF}); // INVLPG with mod=11
    b.cpu.step();
    check(b.faulted(6), "INVLPG with a register operand is #UD");

    // CR0 bits the 486 adds must stick. A 386 masks NE/WP/AM/NW/CD away.
    b.prime({0x0F, 0x22, 0xC0}); // MOV CR0, EAX
    b.cpu.regs.EAX = 0x00050020u; // NE (5) | WP (16) | AM (18)
    b.cpu.step();
    check_eq(b.cpu.regs.CR0 & 0x00050020u, 0x00050020u, "486 CR0 keeps NE, WP and AM");

    // The ID flag must be toggleable -- that toggle IS how software probes for CPUID.
    b.prime({0x66, 0x9D}); // POPFD
    b.wr32(0x2000, 0x00200002u); // ID set
    b.cpu.step();
    check(b.cpu.regs.F.ID == 1, "486 POPFD can set the ID flag");

    // AC likewise, and PUSHFD must report it back.
    b.prime({0x66, 0x9D, 0x66, 0x9C}); // POPFD ; PUSHFD
    b.wr32(0x2000, 0x00040002u); // AC set
    b.cpu.step();
    check(b.cpu.regs.F.AC == 1, "486 POPFD can set the AC flag");
    b.cpu.step();
    check_eq(b.rd32(b.cpu.regs.ESP) & 0x00040000u, 0x00040000u, "486 PUSHFD reports AC");
}

// ---------------------------------------------------------------- #AC alignment check

static void test_alignment_check(bench<X86::v80486> &b) {
    // #AC only fires at CPL 3 with both CR0.AM and EFLAGS.AC set. Real mode is CPL 0, so the
    // check must stay dormant there no matter how the flags are set.
    b.prime({0x66, 0x8B, 0x1E, 0x01, 0x30}); // MOV EBX, [3001] -- misaligned
    b.cpu.regs.CR0 |= 0x00040000u; // AM
    b.cpu.regs.F.AC = 1;
    b.cpu.step();
    check(b.no_fault(), "#AC stays dormant at CPL 0 even with AM and AC set");

    // With AM clear the check is off regardless of EFLAGS.AC.
    b.prime({0x66, 0x8B, 0x1E, 0x01, 0x30});
    b.cpu.regs.F.AC = 1;
    b.cpu.step();
    check(b.no_fault(), "#AC stays dormant with CR0.AM clear");
}

// ---------------------------------------------------------------- generation gating

// Every encoding above must remain #UD on the 386, or the traits gating is not actually gating.
static void test_386_rejects(bench<X86::v80386> &b386) {
    // Plain arrays, not initializer_lists: an initializer_list stored in an aggregate does not
    // keep its backing array alive past the initialising full-expression.
    struct { const char *name; u8 len; u8 code[6]; } cases[] = {
        {"BSWAP",   3, {0x66, 0x0F, 0xC8}},
        {"CMPXCHG", 4, {0x66, 0x0F, 0xB1, 0xCB}},
        {"XADD",    4, {0x66, 0x0F, 0xC1, 0xCB}},
        {"CPUID",   2, {0x0F, 0xA2}},
        {"WBINVD",  2, {0x0F, 0x09}},
        {"INVD",    2, {0x0F, 0x08}},
        {"INVLPG",  5, {0x0F, 0x01, 0x3E, 0x00, 0x30}},
    };
    for (auto &c : cases) {
        b386.prime(c.code, c.len);
        b386.cpu.step();
        char msg[96];
        snprintf(msg, sizeof(msg), "386 rejects %s as #UD", c.name);
        check(b386.faulted(6), msg);
    }

    // The 386 must also refuse to hold the 486's EFLAGS and CR0 bits.
    b386.prime({0x66, 0x9D}); // POPFD
    b386.wr32(0x2000, 0x00240002u); // AC | ID
    b386.cpu.step();
    check(b386.cpu.regs.F.AC == 0 && b386.cpu.regs.F.ID == 0, "386 POPFD ignores AC and ID");

    b386.prime({0x0F, 0x22, 0xC0}); // MOV CR0, EAX
    b386.cpu.regs.EAX = 0x00050020u;
    b386.cpu.step();
    check_eq(b386.cpu.regs.CR0 & 0x00050020u, 0, "386 CR0 masks off NE, WP and AM");
}

// ---------------------------------------------------------------- 586 additions

static void test_586(bench<X86::v80586> &b) {
    // CPUID now answers as a P54C, and claims exactly the four features that are implemented.
    b.prime({0x0F, 0xA2});
    b.cpu.regs.EAX = 1;
    b.cpu.step();
    check_eq(b.cpu.regs.EAX & 0xF00, 0x500, "586 CPUID.1 family 5");
    check_eq((b.cpu.regs.EAX >> 4) & 0xF, 2, "586 CPUID.1 model 2 (P54C)");
    check_eq(b.cpu.regs.EDX & 1, 1, "586 CPUID.1 FPU");
    check_eq((b.cpu.regs.EDX >> 3) & 1, 1, "586 CPUID.1 PSE present (4 MiB pages)");
    check_eq((b.cpu.regs.EDX >> 4) & 1, 1, "586 CPUID.1 TSC present");
    check_eq((b.cpu.regs.EDX >> 8) & 1, 1, "586 CPUID.1 CMPXCHG8B present");
    // Same rule as the 486: never advertise what is not implemented.
    check_eq((b.cpu.regs.EDX >> 1) & 1, 0, "586 CPUID.1 no VME -- unimplemented");
    check_eq((b.cpu.regs.EDX >> 5) & 1, 0, "586 CPUID.1 no MSR -- unimplemented");
    check_eq((b.cpu.regs.EDX >> 23) & 1, 0, "586 CPUID.1 no MMX -- unimplemented");

    // RDTSC returns the core's cycle count, and must advance between two reads.
    b.prime({0x0F, 0x31, 0x90, 0x90, 0x0F, 0x31}); // RDTSC ; NOP ; NOP ; RDTSC
    b.cpu.step();
    const u32 first = b.cpu.regs.EAX;
    b.cpu.step(); b.cpu.step(); b.cpu.step();
    check(b.cpu.regs.EAX > first, "RDTSC advances between reads");
    check(b.no_fault(), "RDTSC is permitted at CPL 0");

    // CR4.TSD gates RDTSC to CPL 0. Real mode is CPL 0, so it must still be allowed there.
    b.prime({0x0F, 0x31});
    b.cpu.regs.CR4 = 4; // TSD
    b.cpu.step();
    check(b.no_fault(), "RDTSC with TSD set is still allowed at CPL 0");

    // CMPXCHG8B, match: memory takes ECX:EBX and ZF sets.
    b.prime({0x0F, 0xC7, 0x0E, 0x00, 0x30}); // CMPXCHG8B [3000]
    b.wr32(0x3000, 0x11112222); b.wr32(0x3004, 0x33334444);
    b.cpu.regs.EAX = 0x11112222; b.cpu.regs.EDX = 0x33334444;
    b.cpu.regs.EBX = 0xAAAABBBB; b.cpu.regs.ECX = 0xCCCCDDDD;
    b.cpu.step();
    check_eq(b.rd32(0x3000), 0xAAAABBBB, "CMPXCHG8B match: low <- EBX");
    check_eq(b.rd32(0x3004), 0xCCCCDDDD, "CMPXCHG8B match: high <- ECX");
    check(b.cpu.regs.F.ZF == 1, "CMPXCHG8B match: ZF set");

    // Mismatch: EDX:EAX takes the memory value, memory is untouched.
    b.prime({0x0F, 0xC7, 0x0E, 0x00, 0x30});
    b.wr32(0x3000, 0x55556666); b.wr32(0x3004, 0x77778888);
    b.cpu.regs.EAX = 0x11112222; b.cpu.regs.EDX = 0x33334444;
    b.cpu.regs.EBX = 0xAAAABBBB; b.cpu.regs.ECX = 0xCCCCDDDD;
    b.cpu.step();
    check_eq(b.cpu.regs.EAX, 0x55556666, "CMPXCHG8B mismatch: EAX <- memory low");
    check_eq(b.cpu.regs.EDX, 0x77778888, "CMPXCHG8B mismatch: EDX <- memory high");
    check_eq(b.rd32(0x3000), 0x55556666, "CMPXCHG8B mismatch: memory unchanged");
    check(b.cpu.regs.F.ZF == 0, "CMPXCHG8B mismatch: ZF clear");

    // A high half that differs alone is still a mismatch -- the compare is the full 64 bits.
    b.prime({0x0F, 0xC7, 0x0E, 0x00, 0x30});
    b.wr32(0x3000, 0x11112222); b.wr32(0x3004, 0xDEADBEEF);
    b.cpu.regs.EAX = 0x11112222; b.cpu.regs.EDX = 0x33334444;
    b.cpu.step();
    check(b.cpu.regs.F.ZF == 0, "CMPXCHG8B compares all 64 bits, not just the low half");

    // Register form is #UD -- this instruction only takes memory.
    b.prime({0x0F, 0xC7, 0xC9});
    b.cpu.step();
    check(b.faulted(6), "CMPXCHG8B with a register operand is #UD");

    // CR4 is addressable on a Pentium.
    b.prime({0x0F, 0x22, 0xE0}); // MOV CR4, EAX
    b.cpu.regs.EAX = 4;
    b.cpu.step();
    check_eq(b.cpu.regs.CR4, 4, "586 MOV CR4, r32 stores TSD");

    b.prime({0x01, 0x06, 0x00, 0x30}); // ADD [3000], AX
    check_eq(b.cpu.step(), 3, "P5 timing: memory-destination ADD is 3 clocks");

    b.prime({0xD8, 0xC1}); // FADD ST(0), ST(1)
    check_eq(b.cpu.step(), 3, "P5 timing: FADD is 3 clocks");

    b.prime({0xD8, 0xF1}); // FDIV ST(0), ST(1)
    b.cpu.fpu.set_cw(0x007F); // 24-bit precision, all exceptions masked
    check_eq(b.cpu.step(), 19, "P5 timing: 24-bit FDIV is 19 clocks");
    b.prime({0xD8, 0xF1});
    b.cpu.fpu.set_cw(0x037F); // 64-bit precision
    check_eq(b.cpu.step(), 19, "P5 timing: FDIV uses near-best throughput");
}

template<X86::variants V>
static void test_p6(bench<V> &b, u32 model, const char *name) {
    b.prime({0x0F, 0xA2});
    b.cpu.regs.EAX = 1;
    b.cpu.step();
    char what[96];
    snprintf(what, sizeof(what), "%s CPUID.1 family 6", name);
    check_eq(b.cpu.regs.EAX & 0xF00, 0x600, what);
    snprintf(what, sizeof(what), "%s CPUID.1 model", name);
    check_eq((b.cpu.regs.EAX >> 4) & 0xF, model, what);
    snprintf(what, sizeof(what), "%s advertises CMOV and MMX", name);
    check_eq(b.cpu.regs.EDX & ((1u << 15) | (1u << 23)),
             (1u << 15) | (1u << 23), what);
    snprintf(what, sizeof(what), "%s advertises implemented MSR and SYSENTER", name);
    check_eq(b.cpu.regs.EDX & ((1u << 5) | (1u << 11)),
             (1u << 5) | (1u << 11), what);
    snprintf(what, sizeof(what), "%s SSE feature bit matches the model", name);
    check_eq(b.cpu.regs.EDX & (1u << 25), V == X86::v80686_p3 ? (1u << 25) : 0, what);
    snprintf(what, sizeof(what), "%s advertises Pentium II FXSR", name);
    check_eq(b.cpu.regs.EDX & (1u << 24), 1u << 24, what);
    snprintf(what, sizeof(what), "%s CPUID feature mask has no unimplemented promises", name);
    check(b.cpu.regs.EDX == (V == X86::v80686_p3 ? 0x03819939u : 0x01809939u) &&
          b.cpu.regs.EBX == (V == X86::v80686_p3 ? 2u : 0u) && b.cpu.regs.ECX == 0, what);

    b.prime({0x0F, 0x22, 0xE0}); // MOV CR4,EAX
    b.cpu.regs.EAX = (1u << 9) | (1u << 10);
    b.cpu.step();
    snprintf(what, sizeof(what), "%s CR4 implements the advertised FX controls", name);
    check_eq(b.cpu.regs.CR4, V == X86::v80686_p3 ? 0x600u : 0x200u, what);

    b.prime({0x01, 0x06, 0x00, 0x30}); // ADD [3000], AX
    snprintf(what, sizeof(what), "%s P6 throughput: memory ADD", name);
    check_eq(b.cpu.step(), 1, what);

    b.prime({0xD8, 0xC1}); // FADD ST(0), ST(1)
    snprintf(what, sizeof(what), "%s P6 throughput: FADD", name);
    check_eq(b.cpu.step(), 1, what);

    b.prime({0xD8, 0xF1}); // FDIV ST(0), ST(1)
    b.cpu.fpu.set_cw(0x007F);
    snprintf(what, sizeof(what), "%s timing: 24-bit FDIV", name);
    check_eq(b.cpu.step(), 19, what);
    b.prime({0xD8, 0xF1});
    b.cpu.fpu.set_cw(0x037F);
    snprintf(what, sizeof(what), "%s timing: FDIV uses near-best throughput", name);
    check_eq(b.cpu.step(), 19, what);
}

static bool p6_cc_taken(u8 cc, u32 flags) {
    const bool cf = flags & 0x001;
    const bool pf = flags & 0x004;
    const bool zf = flags & 0x040;
    const bool sf = flags & 0x080;
    const bool of = flags & 0x800;
    switch (cc) {
        case 0x0: return of;
        case 0x1: return !of;
        case 0x2: return cf;
        case 0x3: return !cf;
        case 0x4: return zf;
        case 0x5: return !zf;
        case 0x6: return cf || zf;
        case 0x7: return !cf && !zf;
        case 0x8: return sf;
        case 0x9: return !sf;
        case 0xA: return pf;
        case 0xB: return !pf;
        case 0xC: return sf != of;
        case 0xD: return sf == of;
        case 0xE: return zf || sf != of;
        default:  return !zf && sf == of;
    }
}

static u32 p6_flags_for(u8 cc, bool taken) {
    static constexpr u32 candidates[] = {
        0x002, 0x003, 0x006, 0x042, 0x082, 0x802, 0x882, 0x843, 0x886,
    };
    for (u32 flags : candidates)
        if (p6_cc_taken(cc, flags) == taken) return flags;
    return 0x002; // every architectural condition has both polarities above
}

// 0F 19-0F 1F: NOP Ev from the P6 on (compilers' multi-byte padding), #UD before it. The operand
// is decoded for its length and never accessed, so an address past the segment cannot fault.
template<X86::variants V>
static void test_hint_nops(bench<V> &b, bool p6, const char *name) {
    struct form { std::initializer_list<u8> code; u8 length; const char *what; };
    const form forms[] = {
        {{0x0F, 0x1F, 0x00}, 3, "NOP [BX+SI]"},
        {{0x0F, 0x1F, 0x40, 0x00}, 4, "NOP [BX+SI+d8]"},
        {{0x0F, 0x1F, 0x80, 0x00, 0x00}, 5, "NOP [BX+SI+d16]"},
        {{0x0F, 0x19, 0xC8}, 3, "reserved NOP 0F 19 on a register"},
        {{0xF3, 0x0F, 0x1E, 0xFB}, 4, "F3 0F 1E FB (a later ENDBR32)"},
        {{0x67, 0x66, 0x2E, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00}, 11,
         "compiler padding NOP CS:[EAX+EAX*1+d32]"},
        {{0x67, 0x0F, 0x1F, 0x00}, 4, "NOP [EAX] past the segment limit"},
    };
    char what[160];
    for (const auto &f : forms) {
        b.prime(f.code);
        b.cpu.regs.EAX = 0x12345678;
        const u32 clocks = b.cpu.step();
        if (p6) {
            snprintf(what, sizeof(what), "%s executes %s as a NOP", name, f.what);
            check(b.no_fault() && b.cpu.regs.EIP == 0x100u + f.length && b.cpu.regs.EAX == 0x12345678 &&
                  b.wlog_n == 0 && (f.length != 3 || clocks == 1), what);
        } else {
            snprintf(what, sizeof(what), "%s rejects %s as #UD", name, f.what);
            check(b.faulted(6), what);
        }
    }
    b.prime({0xF0, 0x0F, 0x1F, 0x00});
    b.cpu.step();
    snprintf(what, sizeof(what), "%s rejects LOCK NOP as #UD", name);
    check(b.faulted(6), what);
}

template<X86::variants V>
static void test_p6_condition_matrix(bench<V> &b, const char *name) {
    char what[128];
    for (u8 cc = 0; cc < 16; cc++) {
        for (u32 want = 0; want < 2; want++) {
            const u8 code[] = {0x0F, static_cast<u8>(0x40 + cc), 0xC1};
            b.prime(code, sizeof code); // CMOVcc AX,CX
            b.cpu.regs.AX = 0x1111;
            b.cpu.regs.CX = 0x2222;
            b.cpu.regs.F.unpack(p6_flags_for(cc, want != 0));
            const u32 clocks = b.cpu.step();
            snprintf(what, sizeof(what), "%s CMOV condition %X %s path",
                     name, cc, want ? "taken" : "untaken");
            check(X86::p6_integer_0f(static_cast<u8>(0x40 + cc)) && b.no_fault() &&
                  b.cpu.regs.AX == (want ? 0x2222 : 0x1111) && clocks == 1,
                  what);
        }
    }

    b.prime({0x0F, 0x45, 0x06, 0xFF, 0xFF}); // CMOVNE AX,[FFFF], false condition
    b.cpu.regs.AX = 0x1111;
    b.cpu.regs.F.ZF = true;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s untaken memory CMOV still reads and faults", name);
    check(b.faulted(13), what);

    // The eight x87 moves use the same flag predicates in paired positive/negative groups.
    struct fcmov_case { u8 primary, modrm, cc; const char *mnemonic; } forms[] = {
        {0xDA, 0xC1, 0x2, "FCMOVB"},   {0xDA, 0xC9, 0x4, "FCMOVE"},
        {0xDA, 0xD1, 0x6, "FCMOVBE"},  {0xDA, 0xD9, 0xA, "FCMOVU"},
        {0xDB, 0xC1, 0x3, "FCMOVNB"},  {0xDB, 0xC9, 0x5, "FCMOVNE"},
        {0xDB, 0xD1, 0x7, "FCMOVNBE"}, {0xDB, 0xD9, 0xB, "FCMOVNU"},
    };
    for (const auto &f : forms) {
        for (u32 want = 0; want < 2; want++) {
            const u8 code[] = {f.primary, f.modrm};
            b.prime(code, sizeof code);
            b.cpu.fpu.push(X87::core::dv(2.0));
            b.cpu.fpu.push(X87::core::dv(1.0));
            b.cpu.regs.F.unpack(p6_flags_for(f.cc, want != 0));
            b.cpu.step();
            snprintf(what, sizeof(what), "%s %s %s path", name, f.mnemonic,
                     want ? "taken" : "untaken");
            check(X86::p6_x87_register(f.primary, f.modrm) && b.no_fault() &&
                  b.cpu.fpu.get(0).d == (want ? 2.0 : 1.0), what);
        }
    }

    b.prime({0xDA, 0xC1}); // FCMOVB with empty ST(0), valid ST(1), masked #IS
    b.cpu.fpu.set(1, X87::core::dv(2.0));
    b.cpu.regs.F.CF = true;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s taken FCMOV diagnoses empty destination", name);
    check((b.cpu.fpu.sw & (X87::SW_IE | X87::SW_SF)) == (X87::SW_IE | X87::SW_SF) &&
          b.cpu.fpu.tag[b.cpu.fpu.top] == X87::TAG_special, what);

    b.prime({0xDA, 0xC1}); // an untaken conditional move performs no x87 stack access
    b.cpu.fpu.set(1, X87::core::dv(2.0));
    b.cpu.regs.F.CF = false;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s untaken FCMOV ignores empty operands", name);
    check(!(b.cpu.fpu.sw & (X87::SW_IE | X87::SW_SF)) && b.cpu.fpu.empty(0), what);

    b.prime({0xDA, 0xC1}); // unmasked stack underflow suppresses destination publication
    b.cpu.fpu.set(1, X87::core::dv(2.0));
    b.cpu.fpu.set_cw(0x037E);
    b.cpu.regs.F.CF = true;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s unmasked FCMOV underflow preserves empty destination", name);
    check((b.cpu.fpu.sw & (X87::SW_IE | X87::SW_SF | X87::SW_ES)) ==
              (X87::SW_IE | X87::SW_SF | X87::SW_ES) && b.cpu.fpu.empty(0), what);
}

template<X86::variants V>
static void test_p6_integer_mmx(bench<V> &b, const char *name) {
    char what[112];
    b.prime({0x66, 0x0F, 0x6E, 0xC0}); // SSE2 MOVD xmm0,eax / reserved MMX prefix
    b.cpu.step();
    snprintf(what, sizeof(what), "%s rejects 66-prefixed MMX/SSE2 encoding", name);
    check(b.faulted(6), what);

    b.prime({0x0F, 0x44, 0xC1}); // CMOVE AX,CX
    b.cpu.regs.AX = 0x1111; b.cpu.regs.CX = 0x2222; b.cpu.regs.F.ZF = 1;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s CMOVcc executes", name);
    check_eq(b.cpu.regs.AX, 0x2222, what);

    b.prime({0x0F, 0x44, 0xC1});
    b.cpu.regs.AX = 0x1111; b.cpu.regs.CX = 0x2222; b.cpu.regs.F.ZF = 0;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s CMOVcc preserves false destination", name);
    check_eq(b.cpu.regs.AX, 0x1111, what);

    b.prime({0x0F, 0x6E, 0xC0}); // MOVD mm0,EAX
    b.cpu.regs.EAX = 0x807F01FF;
    b.cpu.fpu.top = 5;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s MOVD enters exact MMX alias state", name);
    check(b.cpu.fpu.top == 0 && b.cpu.fpu.mmx_raw_mask == 0xFF &&
          b.cpu.fpu.mmx[0] == 0x807F01FFu, what);
    for (u32 p = 0; p < 8; p++) {
        snprintf(what, sizeof(what), "%s MMX marks physical R%u valid", name, p);
        check_eq(b.cpu.fpu.tag[p], X87::TAG_valid, what);
    }

    b.prime({0x0F, 0xFC, 0xC1}); // PADDB mm0,mm1
    b.cpu.fpu.mmx_set(0, 0x7FFF00FE01020304ull);
    b.cpu.fpu.mmx_set(1, 0x0102010304050607ull);
    const u32 paddb_clocks = b.cpu.step();
    snprintf(what, sizeof(what), "%s PADDB wraps independent lanes", name);
    check(b.cpu.fpu.mmx[0] == 0x800101010507090Bull && paddb_clocks == 1, what);

    b.prime({0x0F, 0xFC, 0x06, 0x00, 0x30}); // PADDB mm0,[3000]
    b.cpu.fpu.mmx_set(0, 0x0101010101010101ull);
    snprintf(what, sizeof(what), "%s memory MMX throughput", name);
    check_eq(b.cpu.step(), 2, what);

    b.prime({0x0F, 0xD5, 0xC1}); // PMULLW mm0,mm1
    b.cpu.fpu.mmx_set(0, 0x0002000200020002ull);
    b.cpu.fpu.mmx_set(1, 0x0003000300030003ull);
    snprintf(what, sizeof(what), "%s multiply MMX throughput", name);
    check_eq(b.cpu.step(), 3, what);

    struct packed_gt { u8 op; u64 a, source, expected; const char *width; } greater[] = {
        {0x64, 0x0202020202020202ull, 0x0101010101010101ull, ~0ull, "byte"},
        {0x65, 0x0002000200020002ull, 0x0001000100010001ull, ~0ull, "word"},
        {0x66, 0x0000000200000002ull, 0x0000000100000001ull, ~0ull, "dword"},
    };
    for (const auto &g : greater) {
        const u8 code[] = {0x0F, g.op, 0xC1};
        b.prime(code, sizeof code);
        b.cpu.fpu.mmx_set(0, g.a); b.cpu.fpu.mmx_set(1, g.source);
        b.cpu.step();
        snprintf(what, sizeof(what), "%s PCMPGT%s true lanes are all ones", name, g.width);
        check(b.cpu.fpu.mmx[0] == g.expected, what);
    }

    b.prime({0x0F, 0x77}); // EMMS
    b.cpu.fpu.mmx_set(0, 0x0123456789ABCDEFull);
    b.cpu.fpu.top = 5; // A preceding MMX instruction would otherwise hide the missing reset.
    b.cpu.step();
    bool empty = true; for (u32 p = 0; p < 8; p++) empty &= b.cpu.fpu.tag[p] == X87::TAG_empty;
    snprintf(what, sizeof(what), "%s EMMS resets TOP and empties tags without scrubbing payload", name);
    check(X86::original_mmx_0f(0x77) && empty && b.cpu.fpu.top == 0 &&
          b.cpu.fpu.mmx[0] == 0x0123456789ABCDEFull, what);

    // FXSAVE/FXRSTOR originated on Pentium II. With CR4.OSFXSR clear the common contract is
    // x87/MMX-only: the SSE expansion fields remain reserved and do not alter MXCSR/XMM state.
    b.prime({0x0F, 0xAE, 0x06, 0x00, 0x30}); // FXSAVE [3000]
    b.cpu.fpu.mmx_set(2, 0x0123456789ABCDEFull);
    b.cpu.mxcsr = 0x1F80;
    b.cpu.xmm[3].lane[2] = 0xDEADBEEF;
    b.wr32(0x3000 + 464, 0xA55A3CC3); // software-owned FXSAVE tail
    const u32 fxsave_clocks = b.cpu.step();
    // A Pentium III charges FXSAVE from its SIMD table (Agner Fog's 62 clocks); a Pentium II, 20.
    const u32 fxsave_cost = X86::cpu_traits<V>::isa_sse ? 62 : 20;
    snprintf(what, sizeof(what), "%s FXSAVE executes with FXSR and saves MMX", name);
    check(b.no_fault() && fxsave_clocks == fxsave_cost &&
          b.rd64(0x3000 + 32 + 2 * 16) == 0x0123456789ABCDEFull &&
          b.rd32(0x3000 + 24) == 0 && b.rd32(0x3000 + 28) == 0 &&
          b.rd32(0x3000 + 464) == 0xA55A3CC3, what);
    b.mem[0x105] = 0x0F; b.mem[0x106] = 0xAE; b.mem[0x107] = 0x0E; // FXRSTOR [3000]
    b.mem[0x108] = 0x00; b.mem[0x109] = 0x30;
    b.cpu.fpu.mmx_set(2, 0);
    b.cpu.mxcsr = 0x1234;
    b.cpu.xmm[3].lane[2] = 0xCAFEBABE;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s FXRSTOR restores MMX without SSE expansion", name);
    check(b.no_fault() && b.cpu.fpu.mmx[2] == 0x0123456789ABCDEFull &&
          b.cpu.mxcsr == 0x1234 && b.cpu.xmm[3].lane[2] == 0xCAFEBABE, what);

    // FSAVE/FRSTOR must round-trip an MMX NaN payload exactly even in host-native x87 mode.
    b.prime({0xDD, 0x36, 0x00, 0x30}); // FSAVE [3000]
    b.cpu.fpu.mmx_set(0, 0xFEDCBA9876543210ull);
    b.cpu.step();
    snprintf(what, sizeof(what), "%s FSAVE stores MMX significand", name);
    check(b.rd64(0x3000 + 14) == 0xFEDCBA9876543210ull &&
          b.rd16(0x3000 + 22) == 0xFFFF, what);
    b.mem[0x104] = 0xDD; b.mem[0x105] = 0x26; // FRSTOR [3000]
    b.mem[0x106] = 0x00; b.mem[0x107] = 0x30;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s FRSTOR recovers exact MMX alias", name);
    check((b.cpu.fpu.mmx_raw_mask & 1) && b.cpu.fpu.mmx[0] == 0xFEDCBA9876543210ull, what);

    b.prime({0xDD, 0x36, 0x00, 0x30}); // FSAVE after EMMS
    b.cpu.fpu.mmx_set(0, 0x89ABCDEF01234567ull);
    b.cpu.fpu.emms();
    b.cpu.step();
    b.mem[0x104] = 0xDD; b.mem[0x105] = 0x26; // FRSTOR [3000]
    b.mem[0x106] = 0x00; b.mem[0x107] = 0x30;
    b.cpu.fpu.reset();
    b.cpu.step();
    snprintf(what, sizeof(what), "%s empty-tag FSAVE/FRSTOR preserves MMX payload", name);
    check(b.cpu.fpu.tag[0] == X87::TAG_empty &&
          (b.cpu.fpu.mmx_raw_mask & 1) &&
          b.cpu.fpu.mmx_get(0) == 0x89ABCDEF01234567ull, what);

    b.prime({0xDB, 0xF1}); // FCOMI ST(0),ST(1)
    b.cpu.fpu.push(X87::core::dv(2.0));
    b.cpu.fpu.push(X87::core::dv(1.0));
    b.cpu.fpu.sw |= X87::SW_C0 | X87::SW_C1 | X87::SW_C2 | X87::SW_C3;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s FCOMI publishes x86 flags", name);
    check(b.cpu.regs.F.CF && !b.cpu.regs.F.ZF && !b.cpu.regs.F.get_PF(), what);
    snprintf(what, sizeof(what), "%s FCOMI preserves x87 C0/C2/C3 and clears C1", name);
    check((b.cpu.fpu.sw & (X87::SW_C0 | X87::SW_C1 | X87::SW_C2 | X87::SW_C3)) ==
          (X87::SW_C0 | X87::SW_C2 | X87::SW_C3), what);

    b.prime({0xDB, 0xF1}); // FCOMI ST(0),ST(1), empty stack and invalid unmasked
    b.cpu.fpu.set_cw(0x037E);
    b.cpu.regs.F.CF = true; b.cpu.regs.F.PF = 0; b.cpu.regs.F.ZF = false;
    b.cpu.regs.F.OF = b.cpu.regs.F.SF = b.cpu.regs.F.AF = true;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s unmasked FCOMI clears OF/SF/AF only", name);
    check(b.cpu.regs.F.CF && b.cpu.regs.F.get_PF() && !b.cpu.regs.F.ZF &&
          !b.cpu.regs.F.OF && !b.cpu.regs.F.SF && !b.cpu.regs.F.AF, what);

    // FUCOMI/FCOMI and their popping forms are four distinct architectural encodings. A masked
    // invalid operation publishes unordered flags; only the P forms retire the x87 pop.
    struct fcomi_form { u8 primary, modrm; bool pop, quiet; const char *mnemonic; } compares[] = {
        {0xDB, 0xE9, false, true,  "FUCOMI"},  {0xDB, 0xF1, false, false, "FCOMI"},
        {0xDF, 0xE9, true,  true,  "FUCOMIP"}, {0xDF, 0xF1, true,  false, "FCOMIP"},
    };
    for (const auto &f : compares) {
        const u8 code[] = {f.primary, f.modrm};
        b.prime(code, sizeof code);
        b.cpu.fpu.push(X87::core::dv(2.0));
        b.cpu.fpu.push(X87::core::dv(1.0));
        const u8 old_top = b.cpu.fpu.top;
        b.cpu.step();
        snprintf(what, sizeof(what), "%s %s ordered compare and pop contract", name, f.mnemonic);
        check(b.no_fault() && b.cpu.regs.F.CF && !b.cpu.regs.F.get_PF() &&
              !b.cpu.regs.F.ZF && b.cpu.fpu.top == ((old_top + (f.pop ? 1 : 0)) & 7), what);

        b.prime(code, sizeof code);
        b.cpu.fpu.push(X87::core::dv(2.0));
        b.cpu.fpu.push(X87::core::dv(std::numeric_limits<double>::quiet_NaN()));
        const u8 nan_top = b.cpu.fpu.top;
        b.cpu.step();
        snprintf(what, sizeof(what), "%s %s quiet-NaN invalid/pop contract", name, f.mnemonic);
        check(b.no_fault() && b.cpu.regs.F.CF && b.cpu.regs.F.get_PF() &&
              b.cpu.regs.F.ZF && ((b.cpu.fpu.sw & X87::SW_IE) != 0) == !f.quiet &&
              b.cpu.fpu.top == ((nan_top + (f.pop ? 1 : 0)) & 7), what);
    }

    b.prime({0x0F, 0x0B}); // UD2
    b.cpu.step();
    snprintf(what, sizeof(what), "%s UD2 raises the stable #UD exception", name);
    check(b.faulted(6), what);

    b.prime({0x0F, 0x33}); // RDPMC counter 0: modeled retired-cycle counter
    b.cpu.regs.ECX = 0;
    const u64 pmc_before = b.cpu.cycles;
    const u32 pmc_clocks = b.cpu.step();
    snprintf(what, sizeof(what), "%s RDPMC counter 0 value and timing", name);
    check(b.no_fault() && b.cpu.regs.EAX == static_cast<u32>(pmc_before) &&
          b.cpu.regs.EDX == static_cast<u32>(pmc_before >> 32) && pmc_clocks == 6, what);

    b.prime({0x0F, 0x33}); // the second architectural counter is present but unmodeled
    b.cpu.regs.ECX = 1;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s RDPMC counter 1 is deterministic", name);
    check(b.no_fault() && b.cpu.regs.EAX == 0 && b.cpu.regs.EDX == 0, what);

    b.prime({0x0F, 0x33}); // CR4.PCE permits user-mode counter reads
    b.cpu.regs.CR0 = 1; b.cpu.regs.CR4 = 1u << 8;
    b.cpu.segd[X86::SEG_CS].pl = 3;
    b.cpu.regs.ECX = 0;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s RDPMC honors CR4.PCE at CPL3", name);
    check(b.no_fault() && b.cpu.regs.EIP == 0x102, what);

    b.prime({0x0F, 0x33});
    b.cpu.regs.ECX = 2;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s RDPMC rejects an unsupported counter", name);
    check(b.faulted(13), what);

    b.prime({0x0F, 0x32}); // RDMSR with an unimplemented index
    b.cpu.regs.ECX = 0xDEADBEEF;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s RDMSR rejects an unsupported index", name);
    check(b.faulted(13), what);

    // Intel P6 Hardware Developer's Manual, Table 5-10: ratio code 0110 is
    // 9/2. The BX6's 100 MHz bus and 450 MHz Pentium II must expose that
    // reset strap at EBL_CR_POWERON[25:22], bus code 10 at [19:18], and
    // standby bit 26 initially set.
    b.prime({0x0F, 0x32}); // RDMSR EBL_CR_POWERON
    const bool ratio_configured = b.cpu.p6_poweron.configure(450, 100);
    const bool impossible_rejected = !b.cpu.p6_poweron.configure(433, 100);
    b.cpu.regs.ECX = 0x2A;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s EBL_CR_POWERON reports 450/100 reset strap", name);
    check(ratio_configured && impossible_rejected && b.no_fault() &&
          b.cpu.regs.EAX == 0x05880000u && b.cpu.regs.EDX == 0, what);

    b.prime({0x0F, 0x30, 0x0F, 0x32}); // WRMSR then RDMSR
    b.cpu.regs.ECX = 0x2A; b.cpu.regs.EAX = 0x05880002u; b.cpu.regs.EDX = 0;
    b.cpu.step();
    b.cpu.regs.EAX = 0;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s EBL_CR_POWERON writable control round-trips", name);
    check(b.no_fault() && b.cpu.regs.EAX == 0x05880002u && b.cpu.regs.EDX == 0,
          what);

    b.prime({0x0F, 0x32}); // RESET clears controls, preserves board straps
    b.cpu.regs.ECX = 0x2A;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s EBL_CR_POWERON RESET preserves clock pins", name);
    check(b.no_fault() && b.cpu.regs.EAX == 0x05880000u, what);

    b.prime({0x0F, 0x30, 0x0F, 0x32}); // ratio pins are read-only
    b.cpu.regs.ECX = 0x2A; b.cpu.regs.EAX = 0x05C00000u; b.cpu.regs.EDX = 0;
    b.cpu.step();
    b.cpu.regs.EAX = 0;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s EBL_CR_POWERON ignores clock-strap write", name);
    check(b.no_fault() && b.cpu.regs.EAX == 0x05880000u, what);

    b.prime({0x0F, 0x30}); // bit 0 is reserved
    b.cpu.regs.ECX = 0x2A; b.cpu.regs.EAX = 0x05880001u; b.cpu.regs.EDX = 0;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s EBL_CR_POWERON rejects reserved bit", name);
    check(b.faulted(13), what);

    b.prime({0x0F, 0x30}); // upper 32 bits are reserved
    b.cpu.regs.ECX = 0x2A; b.cpu.regs.EAX = 0x05880000u; b.cpu.regs.EDX = 1;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s EBL_CR_POWERON rejects upper bits", name);
    check(b.faulted(13), what);

    b.prime({0x0F, 0x32}); // IA32_PLATFORM_ID: required by Win98 CONFIGMG on family 6
    b.cpu.regs.ECX = 0x17;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s IA32_PLATFORM_ID is readable and deterministic", name);
    check(b.no_fault() && b.cpu.regs.EAX == 0 && b.cpu.regs.EDX == 0, what);

    b.prime({0x0F, 0x30}); // IA32_PLATFORM_ID is read-only
    b.cpu.regs.ECX = 0x17; b.cpu.regs.EAX = b.cpu.regs.EDX = 0;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s IA32_PLATFORM_ID rejects WRMSR", name);
    check(b.faulted(13), what);

    b.prime({0x0F, 0x30, 0x0F, 0xA2, 0x0F, 0x32}); // clear signature; CPUID; read signature
    b.cpu.regs.ECX = 0x8B; b.cpu.regs.EAX = b.cpu.regs.EDX = 0;
    b.cpu.step();
    b.cpu.regs.EAX = 1;
    b.cpu.step();
    b.cpu.regs.ECX = 0x8B;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s IA32_BIOS_SIGN_ID clear/CPUID/read sequence", name);
    check(b.no_fault() && b.cpu.regs.EAX == 0 && b.cpu.regs.EDX == 0, what);

    b.prime({0x0F, 0x30}); // PII aliases 8B to its fourth L2 data chunk
    b.cpu.regs.ECX = 0x8B; b.cpu.regs.EAX = 1; b.cpu.regs.EDX = 0;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s MSR 8B follows PII L2 / PIII BIOS signature", name);
    if constexpr (V == X86::v80686_p2) {
        check(b.no_fault(), what);
    } else {
        check(b.faulted(13), what);
    }

    b.prime({0x0F, 0x30}); // IA32_BIOS_UPDT_TRIG: unmatched update is accepted and ignored
    b.cpu.regs.ECX = 0x79; b.cpu.regs.EAX = 0xFF006140; b.cpu.regs.EDX = 0;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s IA32_BIOS_UPDT_TRIG accepts an update payload pointer", name);
    check(b.no_fault(), what);

    b.prime({0x0F, 0x32}); // the update trigger is write-only
    b.cpu.regs.ECX = 0x79;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s IA32_BIOS_UPDT_TRIG rejects RDMSR", name);
    check(b.faulted(13), what);

    b.prime({0x0F, 0x30, 0x0F, 0x32}); // WRMSR; RDMSR
    b.cpu.regs.ECX = 0x174; b.cpu.regs.EAX = 0x28; b.cpu.regs.EDX = 0;
    b.cpu.step();
    b.cpu.regs.EAX = b.cpu.regs.EDX = 0;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s SYSENTER MSR round-trips", name);
    check(b.cpu.regs.EAX == 0x28 && b.cpu.regs.EDX == 0, what);

    b.prime({0x0F, 0x30, 0x0F, 0x32}); // write/read architectural TSC MSR
    b.cpu.regs.ECX = 0x10; b.cpu.regs.EAX = 0x89ABCDEF; b.cpu.regs.EDX = 0x01234567;
    check_eq(b.cpu.step(), 8, "P6 WRMSR modeled timing");
    b.cpu.regs.EAX = b.cpu.regs.EDX = 0;
    check_eq(b.cpu.step(), 8, "P6 RDMSR modeled timing");
    snprintf(what, sizeof(what), "%s TSC MSR advances from the written value", name);
    check(b.cpu.regs.EAX == 0x89ABCDF7 && b.cpu.regs.EDX == 0x01234567, what);

    b.prime({0x0F, 0x34}); // SYSENTER
    b.cpu.regs.CR0 = 1; b.cpu.segd[X86::SEG_CS].pl = 3;
    b.cpu.msr_sysenter_cs = 0x28;
    b.cpu.msr_sysenter_eip = 0x4000;
    b.cpu.msr_sysenter_esp = 0x5000;
    b.cpu.regs.F.CF = true; b.cpu.regs.F.ZF = true; b.cpu.regs.F.IF = true;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s SYSENTER installs flat ring-0 target", name);
    check(b.cpu.regs.CS == 0x28 && b.cpu.regs.SS == 0x30 &&
          b.cpu.regs.EIP == 0x4000 && b.cpu.regs.ESP == 0x5000 &&
          b.cpu.segd[X86::SEG_CS].pl == 0 && b.cpu.regs.F.CF && b.cpu.regs.F.ZF &&
          !b.cpu.regs.F.IF, what);

    b.mem[0x4000] = 0x0F; b.mem[0x4001] = 0x35; // SYSEXIT
    b.cpu.regs.EDX = 0x6000; b.cpu.regs.ECX = 0x7000;
    b.cpu.regs.F.IF = true;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s SYSEXIT installs flat ring-3 return", name);
    check(b.cpu.regs.CS == 0x3B && b.cpu.regs.SS == 0x43 &&
          b.cpu.regs.EIP == 0x6000 && b.cpu.regs.ESP == 0x7000 &&
          b.cpu.segd[X86::SEG_CS].pl == 3 && b.cpu.regs.F.CF && b.cpu.regs.F.ZF &&
          b.cpu.regs.F.IF, what);

    b.prime({0x0F, 0x34}); // SYSENTER is also the architected escape from virtual-8086 mode
    b.cpu.regs.CR0 = 1; b.cpu.regs.F.VM = true; b.cpu.regs.F.IF = true;
    b.cpu.segd[X86::SEG_CS].pl = 3;
    b.cpu.msr_sysenter_cs = 0x28;
    b.cpu.msr_sysenter_eip = 0x4100;
    b.cpu.msr_sysenter_esp = 0x5100;
    b.cpu.step();
    snprintf(what, sizeof(what), "%s SYSENTER exits virtual-8086 mode", name);
    check(b.no_fault() && !b.cpu.regs.F.VM && !b.cpu.regs.F.IF &&
          b.cpu.regs.CS == 0x28 && b.cpu.regs.EIP == 0x4100 &&
          b.cpu.segd[X86::SEG_CS].pl == 0, what);

    for (u8 op : {u8{0x34}, u8{0x35}}) {
        const u8 code[] = {0x0F, op};
        b.prime(code, sizeof code); // reset returns to real-address mode
        b.cpu.msr_sysenter_cs = 0x28;
        b.cpu.step();
        snprintf(what, sizeof(what), "%s %s rejects real-address mode", name,
                 op == 0x34 ? "SYSENTER" : "SYSEXIT");
        check(b.faulted(13), what);
    }
}

template<X86::variants V>
static void test_mmx_opcode_census(bench<V> &b, const char *name) {
    static const u8 binary[] = {
        0x60, 0x61, 0x62, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x6B,
        0x6E, 0x6F, 0x74, 0x75, 0x76, 0x7E, 0x7F,
        0xD1, 0xD2, 0xD3, 0xD5, 0xD8, 0xD9, 0xDB, 0xDC, 0xDD, 0xDF,
        0xE1, 0xE2, 0xE5, 0xE8, 0xE9, 0xEB, 0xEC, 0xED, 0xEF,
        0xF1, 0xF2, 0xF3, 0xF5, 0xF8, 0xF9, 0xFA, 0xFC, 0xFD, 0xFE,
    };
    char what[112];
    for (u8 op : binary) {
        const u8 code[] = {0x0F, op, 0xC1};
        b.prime(code, sizeof code);
        b.cpu.fpu.mmx_set(0, 0x80017FFF01020304ull);
        b.cpu.fpu.mmx_set(1, 0x0002000304050607ull);
        b.cpu.step();
        snprintf(what, sizeof(what), "%s MMX opcode 0F %02X executes", name, op);
        check(X86::original_mmx_modrm_0f(op) && b.no_fault() &&
              b.cpu.regs.EIP == 0x103, what);
    }
    struct shift { u8 op, modrm; } shifts[] = {
        {0x71, 0xD0}, {0x71, 0xE0}, {0x71, 0xF0},
        {0x72, 0xD0}, {0x72, 0xE0}, {0x72, 0xF0},
        {0x73, 0xD0}, {0x73, 0xF0},
    };
    for (const auto &s : shifts) {
        const u8 code[] = {0x0F, s.op, s.modrm, 3};
        b.prime(code, sizeof code);
        b.cpu.fpu.mmx_set(0, 0x80017FFF01020304ull);
        b.cpu.step();
        snprintf(what, sizeof(what), "%s MMX immediate shift 0F %02X /%u executes",
                 name, s.op, (s.modrm >> 3) & 7);
        check(X86::original_mmx_modrm_0f(s.op) && b.no_fault() &&
              b.cpu.regs.EIP == 0x104, what);
    }
}

static void test_p3_opcode_census(bench<X86::v80686_p3> &b) {
    static const u8 p3_mmx[] = {
        0xDA, 0xDE, 0xE0, 0xE3, 0xE4, 0xEA, 0xEE, 0xF6,
    };
    char what[112];
    for (u8 op : p3_mmx) {
        const u8 code[] = {0x0F, op, 0xC1};
        b.prime(code, sizeof code);
        b.cpu.fpu.mmx_set(0, 0x80017FFF01020304ull);
        b.cpu.fpu.mmx_set(1, 0x0002000304050607ull);
        b.cpu.step();
        snprintf(what, sizeof(what), "Pentium III MMX extension 0F %02X executes", op);
        check(X86::katmai_mmx_0f(op) && b.no_fault() && b.cpu.regs.EIP == 0x103, what);
    }
    b.prime({0x0F, 0xF6, 0xC1}); // PSADBW mm0,mm1
    b.cpu.fpu.mmx_set(0, 0x0706050403020100ull);
    b.cpu.fpu.mmx_set(1, 0);
    b.cpu.step();
    check(b.cpu.fpu.mmx[0] == 28,
          "Pentium III PSADBW sums all eight MMX byte pairs into one low word");
    struct encoded { u8 op, modrm, imm; } p3_encoded[] = {
        {0x70, 0xC1, 0x1B}, // PSHUFW
        {0xC4, 0xC0, 0x02}, // PINSRW
        {0xC5, 0xC1, 0x02}, // PEXTRW
        {0xD7, 0xC1, 0x00}, // PMOVMSKB (no immediate)
        {0xF7, 0xC1, 0x00}, // MASKMOVQ (no immediate)
    };
    for (const auto &e : p3_encoded) {
        u8 code[] = {0x0F, e.op, e.modrm, e.imm};
        const u8 len = (e.op == 0x70 || e.op == 0xC4 || e.op == 0xC5) ? 4 : 3;
        b.prime(code, len);
        b.cpu.fpu.mmx_set(0, 0x80017FFF01020304ull);
        b.cpu.fpu.mmx_set(1, 0x0002000304050607ull);
        b.cpu.step();
        snprintf(what, sizeof(what), "Pentium III MMX extension 0F %02X form executes", e.op);
        check(X86::katmai_mmx_0f(e.op) && b.no_fault() &&
              b.cpu.regs.EIP == 0x100 + len, what);
    }

    static const u8 packed_sse[] = {
        0x10, 0x11, 0x12, 0x14, 0x15, 0x16, 0x28, 0x29,
        0x2A, 0x2C, 0x2D, 0x2E, 0x2F, 0x50,
        0x51, 0x52, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
        0x5C, 0x5D, 0x5E, 0x5F,
    };
    for (u8 op : packed_sse) {
        const u8 code[] = {0x0F, op, 0xC1};
        b.prime(code, sizeof code);
        b.cpu.regs.CR4 = 1u << 9;
        for (u32 lane = 0; lane < 4; lane++) {
            b.cpu.xmm[0].lane[lane] = 0x3F800000;
            b.cpu.xmm[1].lane[lane] = 0x40000000;
        }
        b.cpu.fpu.mmx_set(1, 0x0000000200000001ull);
        b.cpu.step();
        snprintf(what, sizeof(what), "Pentium III SSE opcode 0F %02X executes", op);
        check(X86::katmai_xmm_0f(op) && b.no_fault() && b.cpu.regs.EIP == 0x103, what);
    }
    static const u8 scalar_sse[] = {
        0x10, 0x11, 0x2A, 0x2C, 0x2D, 0x51, 0x52, 0x53,
        0x58, 0x59, 0x5C, 0x5D, 0x5E, 0x5F,
    };
    for (u8 op : scalar_sse) {
        const u8 code[] = {0xF3, 0x0F, op, 0xC1};
        b.prime(code, sizeof code);
        b.cpu.regs.CR4 = 1u << 9;
        b.cpu.xmm[0].lane[0] = 0x3F800000;
        b.cpu.xmm[1].lane[0] = 0x40000000;
        b.cpu.step();
        snprintf(what, sizeof(what), "Pentium III scalar SSE opcode F3 0F %02X executes", op);
        check(X86::katmai_xmm_0f(op) && b.no_fault() && b.cpu.regs.EIP == 0x104, what);
    }
    struct immediate_sse { u8 prefix, op; } immediate[] = {
        {0x00, 0xC2}, {0xF3, 0xC2}, {0x00, 0xC6},
    };
    for (const auto &e : immediate) {
        u8 code[5]{}; u8 n = 0;
        if (e.prefix) code[n++] = e.prefix;
        code[n++] = 0x0F; code[n++] = e.op; code[n++] = 0xC1; code[n++] = 0;
        b.prime(code, n);
        b.cpu.regs.CR4 = 1u << 9;
        b.cpu.xmm[0].lane[0] = b.cpu.xmm[1].lane[0] = 0x3F800000;
        b.cpu.step();
        snprintf(what, sizeof(what), "Pentium III SSE immediate opcode 0F %02X executes", e.op);
        check(X86::katmai_xmm_0f(e.op) && b.no_fault() &&
              b.cpu.regs.EIP == 0x100 + n, what);
    }

    struct memory_form { u8 op, modrm; } memory[] = {
        {0x13, 0x06}, {0x17, 0x06}, {0x18, 0x06}, {0x2B, 0x06},
        {0xAE, 0x16}, {0xAE, 0x1E}, // LDMXCSR/STMXCSR [3000]
        {0xE7, 0x06},               // MOVNTQ [3000],mm0
    };
    for (const auto &e : memory) {
        const u8 code[] = {0x0F, e.op, e.modrm, 0x00, 0x30};
        b.prime(code, sizeof code);
        b.cpu.regs.CR4 = 1u << 9;
        b.cpu.mxcsr = 0x1F80;
        b.cpu.fpu.mmx_set(0, 0x1122334455667788ull);
        b.cpu.step();
        snprintf(what, sizeof(what), "Pentium III memory SIMD opcode 0F %02X executes", e.op);
        check(X86::katmai_simd_0f(e.op) && b.no_fault() &&
              b.cpu.regs.EIP == 0x105, what);
    }
    b.prime({0x0F, 0xAE, 0xF8}); // SFENCE
    b.cpu.regs.CR0 |= 0x0C; // SFENCE is exempt from EM/TS and OSFXSR gating.
    b.cpu.step();
    check(b.no_fault(), "Pentium III SFENCE executes without SIMD-state enablement");

    b.prime({0x0F, 0xC5, 0xC1, 0x02, 0x40, 0xEB, 0xFE}); // PEXTRW EAX,mm1,2; INC AX
    b.cpu.fpu.mmx_set(1, 0x7788556633441122ull);
    check_eq(run_virtual(b, 2), retired(2), "cached PEXTRW stream retires two cells");
    check(b.cpu.regs.EIP == 0x105 && b.cpu.regs.EAX == 0x5567,
          "cached PEXTRW consumes imm8 before the following opcode");
}

static void test_p3_sse(bench<X86::v80686_p3> &b) {
    // The clocks are reciprocal throughputs from Agner Fog's Pentium III column: MOVUPS
    // xmm,m128 4, ADDPS 2, SQRTPS 56.
    b.prime({0x0F, 0x10, 0x06, 0x00, 0x30}); // MOVUPS xmm0,[3000]
    b.cpu.regs.CR4 = 1u << 9;
    b.wr32(0x3000, 0x3F800000); b.wr32(0x3004, 0x40000000);
    b.wr32(0x3008, 0x40400000); b.wr32(0x300C, 0x40800000);
    const u32 movups_clocks = b.cpu.step();
    check(b.cpu.xmm[0].lane[0] == 0x3F800000 && b.cpu.xmm[0].lane[3] == 0x40800000,
          "Pentium III MOVUPS loads all four lanes");
    check_eq(movups_clocks, 4, "Pentium III memory SSE throughput");

    b.prime({0x0F, 0x58, 0xC1}); // ADDPS xmm0,xmm1
    b.cpu.regs.CR4 = 1u << 9;
    for (u32 i = 0; i < 4; i++) {
        b.cpu.xmm[0].lane[i] = 0x3F800000;
        b.cpu.xmm[1].lane[i] = 0x40000000;
    }
    const u32 addps_clocks = b.cpu.step();
    check(b.cpu.xmm[0].lane[0] == 0x40400000 && b.cpu.xmm[0].lane[3] == 0x40400000 &&
          addps_clocks == 2,
          "Pentium III ADDPS computes every lane");

    b.prime({0x0F, 0x51, 0xC1}); // SQRTPS xmm0,xmm1
    b.cpu.regs.CR4 = 1u << 9;
    for (u32 i = 0; i < 4; i++) b.cpu.xmm[1].lane[i] = 0x40800000;
    check_eq(b.cpu.step(), 56, "Pentium III SQRTPS modeled throughput");

    b.prime({0xF3, 0x0F, 0x10, 0xC1}); // MOVSS xmm0,xmm1
    b.cpu.regs.CR4 = 1u << 9;
    b.cpu.xmm[0].lane[0] = 1; b.cpu.xmm[0].lane[1] = 2;
    b.cpu.xmm[1].lane[0] = 9; b.cpu.xmm[1].lane[1] = 10;
    b.cpu.step();
    check(b.cpu.xmm[0].lane[0] == 9 && b.cpu.xmm[0].lane[1] == 2,
          "Pentium III register MOVSS preserves upper lanes");

    b.prime({0x0F, 0x2E, 0xC1}); // UCOMISS xmm0,xmm1
    b.cpu.regs.CR4 = 1u << 9;
    b.cpu.xmm[0].lane[0] = 0x3F800000; b.cpu.xmm[1].lane[0] = 0x40000000;
    b.cpu.step();
    check(b.cpu.regs.F.CF && !b.cpu.regs.F.ZF && !b.cpu.regs.F.get_PF(),
          "Pentium III UCOMISS publishes ordered-less flags");

    b.prime({0x0F, 0xC2, 0xC1, 0xF8}); // CMPPS xmm0,xmm1,EQ with ignored high imm bits
    b.cpu.regs.CR4 = 1u << 9;
    for (u32 i = 0; i < 4; i++)
        b.cpu.xmm[0].lane[i] = b.cpu.xmm[1].lane[i] = 0x3F800000;
    b.cpu.step();
    check(b.no_fault() && b.cpu.xmm[0].lane[0] == 0xFFFFFFFFu &&
          b.cpu.xmm[0].lane[3] == 0xFFFFFFFFu,
          "Pentium III CMPPS ignores imm8 bits 7:3");

    b.prime({0x0F, 0xAE, 0x06, 0x00, 0x30}); // FXSAVE [3000]
    b.cpu.regs.CR4 = 1u << 9; b.cpu.mxcsr = 0x1F80; b.cpu.xmm[3].lane[2] = 0xDEADBEEF;
    b.cpu.fpu.mmx_set(2, 0x1122334455667788ull);
    b.cpu.step();
    check(b.rd32(0x3000 + 24) == 0x1F80 && b.rd32(0x3000 + 160 + 3 * 16 + 8) == 0xDEADBEEF,
          "Pentium III FXSAVE includes MXCSR and XMM state");
    b.mem[0x105] = 0x0F; b.mem[0x106] = 0xAE; b.mem[0x107] = 0x0E; // FXRSTOR [3000]
    b.mem[0x108] = 0x00; b.mem[0x109] = 0x30;
    b.cpu.xmm[3].lane[2] = 0; b.cpu.mxcsr = 0; b.cpu.fpu.mmx_set(2, 0);
    b.cpu.step();
    check(b.cpu.mxcsr == 0x1F80 && b.cpu.xmm[3].lane[2] == 0xDEADBEEF &&
          b.cpu.fpu.mmx[2] == 0x1122334455667788ull,
          "Pentium III FXRSTOR restores SSE and MMX alias state");

    b.prime({0x0F, 0xAE, 0x06, 0x00, 0x30}); // FXSAVE x87 infinity and zero
    b.cpu.fpu.push(X87::core::dv(0.0));
    b.cpu.fpu.push(X87::core::dv(std::numeric_limits<double>::infinity()));
    b.cpu.step();
    b.mem[0x105] = 0x0F; b.mem[0x106] = 0xAE; b.mem[0x107] = 0x0E; // FXRSTOR [3000]
    b.mem[0x108] = 0x00; b.mem[0x109] = 0x30;
    b.cpu.fpu.reset();
    b.cpu.step();
    check(b.cpu.fpu.tag[b.cpu.fpu.top] == X87::TAG_special &&
          b.cpu.fpu.tag[(b.cpu.fpu.top + 1) & 7] == X87::TAG_zero,
          "Pentium III FXRSTOR reconstructs special and zero x87 tags");

    b.prime({0x0F, 0xAE, 0x06, 0x00, 0x30}); // FXSAVE [3000] with CR0.EM
    b.cpu.regs.CR0 |= 0x04;
    b.cpu.step();
    check(b.faulted(7), "Pentium III FXSAVE with CR0.EM raises #NM");

    b.prime({0x0F, 0x28, 0x06, 0x04, 0x30}); // MOVAPS xmm0,[3004]
    b.cpu.regs.CR4 = 1u << 9; b.cpu.step();
    check(b.faulted(13), "Pentium III MOVAPS rejects unaligned memory");

    b.prime({0xF3, 0x0F, 0x53, 0xC1}); // RCPSS xmm0,xmm1
    b.cpu.regs.CR4 = (1u << 9) | (1u << 10);
    b.cpu.mxcsr = 0;                    // all numeric exceptions unmasked
    b.cpu.xmm[1].lane[0] = 0;           // reciprocal of +0 is +infinity, without #Z
    b.cpu.step();
    check(b.no_fault() && b.cpu.xmm[0].lane[0] == 0x7F800000u &&
          (b.cpu.mxcsr & 0x3F) == 0,
          "Pentium III RCPSS never raises or records SIMD FP exceptions");

    b.prime({0xF3, 0x0F, 0x52, 0xC1}); // RSQRTSS xmm0,xmm1
    b.cpu.regs.CR4 = (1u << 9) | (1u << 10);
    b.cpu.mxcsr = 0;
    b.cpu.xmm[1].lane[0] = 0xBF800000; // negative normal -> indefinite quiet NaN, no #I
    b.cpu.step();
    check(b.no_fault() && b.cpu.xmm[0].lane[0] == 0xFFC00000u &&
          (b.cpu.mxcsr & 0x3F) == 0,
          "Pentium III RSQRTSS negative input is non-trapping indefinite NaN");

    b.prime({0xF3, 0x0F, 0x58, 0xC1}); // ADDSS xmm0,xmm1
    b.cpu.regs.CR4 = (1u << 9) | (1u << 10);
    b.cpu.mxcsr = 0;                    // denormal exception unmasked
    b.cpu.xmm[0].lane[0] = 0x3F800000;
    b.cpu.xmm[1].lane[0] = 1;           // smallest positive denormal
    b.cpu.step();
    check(b.faulted(19) && (b.cpu.mxcsr & X87::SW_DE) &&
          b.cpu.xmm[0].lane[0] == 0x3F800000,
          "Pentium III ADDSS denormal input sets DE and faults before destination commit");

    b.prime({0x0F, 0x58, 0xC1}); // ADDPS without CR4.OSFXSR
    b.cpu.step();
    check(b.faulted(6), "Pentium III rejects SSE while CR4.OSFXSR is clear");

    b.prime({0xF2, 0x0F, 0xFC, 0xC1}); // illegal F2 PADDB
    b.cpu.regs.CR0 |= 0x8;              // #UD has priority over lazy-FPU #NM
    b.cpu.step();
    check(b.faulted(6), "illegal MMX prefix raises #UD before CR0.TS #NM");

    b.prime({0x0F, 0xFC, 0xC1}); // PADDB with CR0.EM
    b.cpu.regs.CR0 |= 0x0C;       // EM wins over TS for MMX
    b.cpu.step();
    check(b.faulted(6), "MMX with CR0.EM raises #UD even when TS is also set");

    b.prime({0x0F, 0xFC, 0xC1}); // PADDB with CR0.TS alone
    b.cpu.regs.CR0 |= 0x08;
    b.cpu.step();
    check(b.faulted(7), "MMX with CR0.TS raises #NM");
}

static void test_p2_native_ci_parity(bool async) {
    static const u8 loop[] = {
        0xB8, 0x01, 0x00, 0x00, 0x00,             // mov eax,1
        0x0F, 0xA2,                               // cpuid
        0x89, 0xC6,                               // mov esi,eax (retain identity leaf)
        0x89, 0xD7,                               // mov edi,edx (retain feature leaf)
        0xB9, 0x17, 0x00, 0x00, 0x00,             // mov ecx,IA32_PLATFORM_ID
        0x0F, 0x32,                               // rdmsr (Win98 CONFIGMG boot probe)
        0xB9, 0x8B, 0x00, 0x00, 0x00,             // mov ecx,IA32_BIOS_SIGN_ID
        0x0F, 0x30,                               // wrmsr: clear microcode signature
        0x0F, 0x32,                               // rdmsr: deterministic zero signature
        0xB9, 0x79, 0x00, 0x00, 0x00,             // mov ecx,IA32_BIOS_UPDT_TRIG
        0x0F, 0x30,                               // wrmsr: accept unmatched update as a no-op
        0x0F, 0x6F, 0x05, 0x00, 0x28, 0x00, 0x00, // movq mm0,[00002800h]
        0x0F, 0x6F, 0x0D, 0x08, 0x28, 0x00, 0x00, // movq mm1,[00002808h]
        0x0F, 0xFD, 0xC1,                         // paddw mm0,mm1
        0x0F, 0xFE, 0xC1,                         // paddd mm0,mm1
        0x0F, 0xDD, 0xC1,                         // paddusw mm0,mm1
        0x0F, 0xED, 0xC1,                         // paddssw mm0,mm1
        0x0F, 0xE5, 0xC1,                         // pmulhw mm0,mm1
        0x0F, 0xF5, 0xC1,                         // pmaddwd mm0,mm1
        0x0F, 0x61, 0xC1,                         // punpcklwd mm0,mm1
        0x0F, 0x62, 0xC1,                         // punpckldq mm0,mm1
        0x0F, 0xDB, 0xC1,                         // pand mm0,mm1
        0x0F, 0x6B, 0xC1,                         // packssdw mm0,mm1
        0x0F, 0x6F, 0xC8,                         // movq mm1,mm0
        0x0F, 0x6F, 0xD0,                         // movq mm2,mm0
        0x0F, 0x6F, 0xD8,                         // movq mm3,mm0
        0x0F, 0x6F, 0xE0,                         // movq mm4,mm0
        0x0F, 0x6F, 0xE8,                         // movq mm5,mm0
        0x0F, 0x6F, 0xF0,                         // movq mm6,mm0
        0x0F, 0x6F, 0xF8,                         // movq mm7,mm0
        0x0F, 0x71, 0xD0, 0x03,                   // psrlw mm0,3
        0x0F, 0x71, 0xE1, 0x14,                   // psraw mm1,20 (sign-fill)
        0x0F, 0x71, 0xF2, 0x04,                   // psllw mm2,4
        0x0F, 0x72, 0xD3, 0x05,                   // psrld mm3,5
        0x0F, 0x72, 0xE4, 0x28,                   // psrad mm4,40 (sign-fill)
        0x0F, 0x72, 0xF5, 0x06,                   // pslld mm5,6
        0x0F, 0x73, 0xD6, 0x07,                   // psrlq mm6,7
        0x0F, 0x73, 0xF7, 0x46,                   // psllq mm7,70 (zero)
        0x0F, 0x7F, 0x0D, 0x08, 0x30, 0x00, 0x00, // movq [00003008h],mm1
        0x0F, 0xAE, 0x05, 0x00, 0x30, 0x00, 0x00, // fxsave [00003000h]
        0x0F, 0x7E, 0xC2,                         // movd edx,mm0
        0x40,                                     // inc eax
        0xE9, 0x63, 0xFF, 0xFF, 0xFF,             // jmp 0100h
    };

    x86_test::execution.native = false;
    bench<X86::v80686_p2> ci;
    x86_test::execution.native = true;
    x86_test::execution.hot_threshold = 1u;
    x86_test::execution.asynchronous = async;
    bench<X86::v80686_p2> jit;
    x86_test::execution.native = false;
    x86_test::execution.hot_threshold = 256;
    x86_test::execution.asynchronous = true;

    ci.prime(loop, sizeof loop);
    jit.prime(loop, sizeof loop);
    const u64 seed[2] = {0x80017FFF01020304ull, 0x0002000304050607ull};
    for (auto *b : {&ci, &jit}) memcpy(b->mem + 0x2800, seed, sizeof seed);
    for (auto *cpu : {&ci.cpu, &jit.cpu}) {
        cpu->segd[X86::SEG_CS].db = true;
        cpu->segd[X86::SEG_CS].limit = 0xFFFFFFFFu;
        cpu->segd[X86::SEG_CS].flat = true;
        cpu->regs.CR0 = 1;
        cpu->regs.EAX = 0x10203040;
    }
    ci.cpu.set_native_enabled(false);
    jit.cpu.set_native_async(async);
    jit.cpu.set_native_enabled(true);
    jit.cpu.native_mask_refresh();

    const auto run_slice = [](auto &b, u64 &master) {
        static const i64 no_event = -1;
        b.cpu.set_fast_ram(b.mem, 0x1000000);
        b.cpu.begin_virtual_block();
        const u32 retired =
            b.cpu.run_virtual_block(&master, &no_event, master + 100000, 64);
        b.cpu.end_virtual_block();
        return retired;
    };
    u64 ci_master = 0, jit_master = 0;
    u32 ci_retired = 0, jit_retired = 0;
    for (u32 round = 0; round < (async ? 500u : 6u); round++) {
        ci_retired += run_slice(ci, ci_master);
        jit_retired += run_slice(jit, jit_master);
        if (round >= 5 && jit.cpu.native_debug().entries_native != 0) break;
    }
    const auto native = jit.cpu.native_debug();
    char mode_what[128];
    snprintf(mode_what, sizeof(mode_what),
             "Pentium II %s MMX/FXSR block compiles and enters native code",
             async ? "async" : "sync");
    check(native.compiles != 0 && native.entries_native != 0,
          mode_what);
    check(native.p6simd_cells >= 7,
          "Pentium II admits the CONFIGMG MSRs plus every MMX/FXSR cell into native code");
    check_eq(jit_retired, ci_retired, "Pentium II native and CI retire identical cells");
    check(jit.cpu.regs.ESI == 0x00000650 && jit.cpu.regs.EDI == 0x01809939,
          "Pentium II generated CPUID identifies model-5 Deschutes with MMX/FXSR");
    check(jit.cpu.regs.EAX == ci.cpu.regs.EAX && jit.cpu.regs.EDX == ci.cpu.regs.EDX &&
          jit.cpu.regs.ESI == ci.cpu.regs.ESI && jit.cpu.regs.EDI == ci.cpu.regs.EDI &&
          jit.cpu.regs.EIP == ci.cpu.regs.EIP &&
          jit.cpu.fpu.mmx_raw_mask == ci.cpu.fpu.mmx_raw_mask &&
          memcmp(jit.cpu.fpu.mmx, ci.cpu.fpu.mmx, sizeof jit.cpu.fpu.mmx) == 0,
          "Pentium II native and CI publish identical integer/MMX state");
    check(memcmp(jit.mem + 0x3000, ci.mem + 0x3000, 512) == 0,
          "Pentium II native and CI produce identical pre-SSE FX images");
    check(jit.cpu.cycles == ci.cpu.cycles && jit_master == ci_master,
          "Pentium II native and CI use identical modeled and scheduler time");
}

static void test_p3_native_ci_parity(bool async) {
    static const u8 loop[] = {
        0xB8, 0x11, 0x11, 0x11, 0x11,       // mov eax,11111111h
        0xBB, 0x22, 0x22, 0x22, 0x22,       // mov ebx,22222222h
        0xDA, 0xC1,                         // fcmovb st(0),st(1)
        0xDB, 0xF1,                         // fcomi st(0),st(1)
        0x0F, 0x6E, 0xC0,                   // movd mm0,eax
        0x0F, 0x6E, 0xCB,                   // movd mm1,ebx
        0x0F, 0xFC, 0xC1,                   // paddb mm0,mm1
        0x0F, 0x7E, 0xC2,                   // movd edx,mm0
        0x0F, 0x58, 0xC1,                   // addps xmm0,xmm1
        0x0F, 0x56, 0xC1,                   // orps xmm0,xmm1
        0x0F, 0xC6, 0xC1, 0xE4,             // shufps xmm0,xmm1,E4h
        0x0F, 0xAE, 0x05, 0x00, 0x30, 0x00, 0x00, // fxsave [00003000h]
        0x0F, 0x44, 0xC3,                   // cmove eax,ebx
        0x66, 0x2E, 0x0F, 0x1F, 0x84, 0x00, 0x00, 0x00, 0x00, 0x00, // nop cs:[eax+eax*1+0]
        0x0F, 0x19, 0xC8,                   // reserved nop eax
        0x40,                               // inc eax
        0xEB, 0xC2,                         // jmp 0100h
    };

    x86_test::execution.native = false;
    bench<X86::v80686_p3> ci;
    x86_test::execution.native = true;
    x86_test::execution.hot_threshold = 1u;
    x86_test::execution.asynchronous = async;
    bench<X86::v80686_p3> jit;
    x86_test::execution.native = false;
    x86_test::execution.hot_threshold = 256;
    x86_test::execution.asynchronous = true;

    ci.prime(loop, sizeof loop);
    jit.prime(loop, sizeof loop);
    ci.cpu.segd[X86::SEG_CS].db = true;
    jit.cpu.segd[X86::SEG_CS].db = true;
    ci.cpu.segd[X86::SEG_CS].limit = 0xFFFFFFFFu;
    jit.cpu.segd[X86::SEG_CS].limit = 0xFFFFFFFFu;
    ci.cpu.segd[X86::SEG_CS].flat = true;
    jit.cpu.segd[X86::SEG_CS].flat = true;
    ci.cpu.regs.CR0 = 1;
    jit.cpu.regs.CR0 = 1;
    ci.cpu.set_native_enabled(false);
    jit.cpu.set_native_async(async);
    jit.cpu.set_native_enabled(true);
    jit.cpu.native_mask_refresh();
    for (auto *cpu : {&ci.cpu, &jit.cpu}) {
        cpu->regs.CR4 = 1u << 9;
        cpu->regs.F.ZF = true;
        cpu->fpu.push(X87::core::dv(2.0));
        cpu->fpu.push(X87::core::dv(1.0));
        for (u32 lane = 0; lane < 4; lane++) {
            cpu->xmm[0].lane[lane] = 0x3F000000u + (lane << 20);
            cpu->xmm[1].lane[lane] = 0x3E800000u + (lane << 19);
        }
    }

    const auto run_slice = [](auto &b, u64 &master) {
        static const i64 no_event = -1;
        b.cpu.set_fast_ram(b.mem, 0x1000000);
        b.cpu.begin_virtual_block();
        const u32 retired =
            b.cpu.run_virtual_block(&master, &no_event, master + 100000, 64);
        b.cpu.end_virtual_block();
        return retired;
    };
    u64 ci_master = 0, jit_master = 0;
    u32 ci_retired = 0, jit_retired = 0;
    for (u32 round = 0; round < (async ? 500u : 8u); round++) {
        ci_retired += run_slice(ci, ci_master);
        jit_retired += run_slice(jit, jit_master);
        if (round >= 7 && jit.cpu.native_debug().entries_native != 0) break;
    }
    const auto native = jit.cpu.native_debug();
    if (!native.compiles || !native.entries_native)
        fprintf(stderr,
                "[p3-native] submitted=%llu completed=%llu adopted=%llu compiles=%llu "
                "native=%llu ci=%llu\n",
                static_cast<unsigned long long>(native.submitted),
                static_cast<unsigned long long>(native.completed),
                static_cast<unsigned long long>(native.adopted),
                static_cast<unsigned long long>(native.compiles),
                static_cast<unsigned long long>(native.entries_native),
                static_cast<unsigned long long>(native.entries_ci));
    char mode_what[128];
    snprintf(mode_what, sizeof(mode_what),
             "Pentium III %s mixed P6/MMX/SSE block compiles and enters native code",
             async ? "async" : "sync");
    check(native.compiles != 0 && native.entries_native != 0, mode_what);
    check(native.p6simd_cells >= 11,
          "Pentium III admits every mixed P6/MMX/SSE cell into a generated native artifact");
    check_eq(jit_retired, ci_retired, "Pentium III native and CI retire identical cells");
    check(jit.cpu.regs.EAX == ci.cpu.regs.EAX && jit.cpu.regs.EBX == ci.cpu.regs.EBX &&
          jit.cpu.regs.ECX == ci.cpu.regs.ECX && jit.cpu.regs.EDX == ci.cpu.regs.EDX &&
          jit.cpu.regs.EIP == ci.cpu.regs.EIP &&
          jit.cpu.regs.F.pack() == ci.cpu.regs.F.pack(),
          "Pentium III native and CI publish identical integer state");
    check(jit.cpu.mxcsr == ci.cpu.mxcsr &&
          memcmp(jit.cpu.xmm, ci.cpu.xmm, sizeof jit.cpu.xmm) == 0 &&
          jit.cpu.fpu.mmx_raw_mask == ci.cpu.fpu.mmx_raw_mask &&
          memcmp(jit.cpu.fpu.mmx, ci.cpu.fpu.mmx, sizeof jit.cpu.fpu.mmx) == 0,
          "Pentium III native and CI publish identical SIMD state");
    check(memcmp(jit.mem + 0x3000, ci.mem + 0x3000, 512) == 0,
          "Pentium III native and CI produce identical FX state images");
    check(jit.cpu.cycles == ci.cpu.cycles,
          "Pentium III native and CI use identical modeled timing");
    check(jit_master == ci_master,
          "Pentium III native and CI settle identical scheduler time");
}

static void test_p2_rejects_sse(bench<X86::v80686_p2> &b) {
    b.prime({0x0F, 0x70, 0xC1, 0x00}); // PSHUFW is Katmai, not original MMX
    b.cpu.step();
    check(b.faulted(6), "Pentium II rejects Katmai PSHUFW as #UD");

    b.prime({0x0F, 0x58, 0xC1});
    b.cpu.step();
    check(b.faulted(6), "Pentium II rejects ADDPS as #UD");

    b.prime({0x0F, 0xAE, 0x16, 0x00, 0x30}); // LDMXCSR [3000]
    b.cpu.step();
    check(b.faulted(6), "Pentium II FXSR profile still rejects LDMXCSR as #UD");

    b.prime({0x0F, 0xAE, 0xF8}); // SFENCE
    b.cpu.step();
    check(b.faulted(6), "Pentium II rejects Katmai SFENCE as #UD");
}

static void test_p3_rejects_post_katmai(bench<X86::v80686_p3> &b) {
    for (u8 op : {u8{0x5A}, u8{0x5B}}) { // CVTPS2PD/CVTDQ2PS arrive after original SSE
        const u8 code[] = {0x0F, op, 0xC1};
        b.prime(code, sizeof code);
        b.cpu.regs.CR4 = 1u << 9;
        b.cpu.step();
        char what[96];
        snprintf(what, sizeof(what), "Pentium III rejects post-Katmai opcode 0F %02X", op);
        check(b.faulted(6), what);
    }
}

// The 486 must still reject everything the Pentium added.
static void test_486_rejects_586(bench<X86::v80486> &b) {
    struct { const char *name; u8 len; u8 code[6]; } cases[] = {
        {"RDTSC",      2, {0x0F, 0x31}},
        {"CMPXCHG8B",  5, {0x0F, 0xC7, 0x0E, 0x00, 0x30}},
        {"MOV CR4",    3, {0x0F, 0x22, 0xE0}},
    };
    for (auto &c : cases) {
        b.prime(c.code, c.len);
        b.cpu.step();
        char msg[96];
        snprintf(msg, sizeof(msg), "486 rejects %s as #UD", c.name);
        check(b.faulted(6), msg);
    }
    // And CPUID must still say family 4 there.
    b.prime({0x0F, 0xA2});
    b.cpu.regs.EAX = 1;
    b.cpu.step();
    check_eq(b.cpu.regs.EAX & 0xF00, 0x400, "486 CPUID still reports family 4");
    check_eq((b.cpu.regs.EDX >> 4) & 1, 0, "486 CPUID still reports no TSC");
}

} // namespace x86test486

void test_x86_486() {
    using namespace x86test486;
    g_pass = g_fail = 0;
    printf("\nx86 80486 directed tests");

    {
        bench<X86::v80486> b;
        test_bswap(b);
        test_cmpxchg(b);
        test_xadd(b);
        test_cpuid(b);
        test_system(b);
        test_alignment_check(b);
        test_cached_interpreter(b);
        test_rep_scheduler_budget();
        test_byte_shift_carry_policy(b, false, "486");
        test_dshift16_generation_policy(b, false, "486");
    }
    {
        bench<X86::v80386> b386;
        test_386_rejects(b386);
        test_byte_shift_carry_policy(b386, true, "386");
        test_dshift16_generation_policy(b386, false, "386");
    }
    {
        bench<X86::v80586> b586;
        test_586(b586);
        test_hint_nops(b586, false, "Pentium");
        test_byte_shift_carry_policy(b586, false, "Pentium");
        test_dshift16_generation_policy(b586, false, "Pentium");
    }
    {
        bench<X86::v80686_p2> p2;
        test_p6(p2, 5, "Pentium II");
        test_p6_condition_matrix(p2, "Pentium II");
        test_hint_nops(p2, true, "Pentium II");
        test_p6_integer_mmx(p2, "Pentium II");
        test_mmx_opcode_census(p2, "Pentium II");
        test_p2_rejects_sse(p2);
        test_p2_native_ci_parity(false);
        test_p2_native_ci_parity(true);
        test_byte_shift_carry_policy(p2, false, "Pentium II");
        test_dshift16_generation_policy(p2, true, "Pentium II");
        bench<X86::v80686_p3> p3;
        test_p6(p3, 8, "Pentium III");
        test_p6_condition_matrix(p3, "Pentium III");
        test_hint_nops(p3, true, "Pentium III");
        test_p6_integer_mmx(p3, "Pentium III");
        test_mmx_opcode_census(p3, "Pentium III");
        test_p3_opcode_census(p3);
        test_p3_sse(p3);
        test_p3_rejects_post_katmai(p3);
        test_byte_shift_carry_policy(p3, false, "Pentium III");
        test_dshift16_generation_policy(p3, true, "Pentium III");
        test_p3_native_ci_parity(false);
        test_p3_native_ci_parity(true);
    }
    {
        bench<X86::v80486> b486;
        test_486_rejects_586(b486);
    }

    printf("\nx86 80486 directed tests: %u passed, %u failed\n", g_pass, g_fail);
}
