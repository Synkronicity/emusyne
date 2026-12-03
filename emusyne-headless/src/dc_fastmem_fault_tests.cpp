// The Dreamcast's memory window end to end, before any of it moves onto the shared layer: guest code
// run by the core's own run loop and JIT on a bare machine (no BIOS image, no disc), through the host
// fault paths the window has here. One mode per process, as one core owns the window per process:
//   process  the in-process window (signals), where this host has one
//   el1      the resident window under HVF (macOS on AArch64)
// In order, as a machine only ever turns its MMU on:
// - Flat window, MMU off: a block compiled while its pointer named RAM is then run against AICA wave
//   RAM (0x0080'0000, never mapped: every store must reach the bus handler, which is what tells the
//   ARM7 its code changed). Its byte, word, long and quadword accesses fault, are emulated and resumed,
//   and the block is demoted. A RAM mirror (0x0D) reads what the 0x0C image wrote, natively.
// - Baked literals (flat, in process): a literal folded into a compiled block is written by the guest;
//   the write faults on the protected page and drops the block cache, so the next pass reads the new
//   value.
// - MMU pool (where this host has one): a 4 KiB page mapped on demand from native code, a guest TLB
//   miss taken in native code every turn (bail to the guest's handler), a 1 KiB page that demotes its
//   block, and a store into a protected code page dropping the cache (where code protection exists).
#include "system/dreamcast/dc_bus.h"
#include "system/dreamcast/fastmem/dc_fastmem.h"
#include "helpers/debugger/debugger.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <atomic>
#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#ifdef interface
#undef interface
#endif
#else
#include <signal.h>
#endif
#if defined(__APPLE__) && defined(__aarch64__)
#include "dc_el1.h"
#include "el1_host.h"
#endif

namespace {
int checks{}, failures{};
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); } } while (0)

constexpr u32 p1 = 0x8C00'0000;
constexpr u32 turns = 3000; // a pass: the cached tier offers a block to the JIT only at a slice's top

u32 ram_word(DREAMCAST::core &dc, u32 offset) {
    u32 value;
    std::memcpy(&value, dc.cpu.ram_base + offset, sizeof value);
    return value;
}

template<size_t N> void place(DREAMCAST::core &dc, u32 offset, const u16 (&code)[N]) {
    std::memcpy(dc.cpu.ram_base + offset, code, sizeof code);
}

// Faults taken in guest memory, counted in front of the window's own handler (process mode), or the
// resident VM's count (EL1). What a test asserts on is the difference across one run.
std::atomic<u64> process_faults{0};
bool counting_resident = false;
#if defined(_WIN32)
// Vectored handlers run newest first when added at the front: this one, then the window's.
LONG CALLBACK count_fault(EXCEPTION_POINTERS *exception) {
    if (exception->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION)
        process_faults.fetch_add(1, std::memory_order_relaxed);
    return EXCEPTION_CONTINUE_SEARCH;
}
void count_faults_in_front() { AddVectoredExceptionHandler(1, count_fault); }
#else
struct sigaction window_segv{}, window_bus{};
void count_fault(int sig, siginfo_t *info, void *context) {
    process_faults.fetch_add(1, std::memory_order_relaxed);
    const struct sigaction &next = sig == SIGBUS ? window_bus : window_segv;
    if (next.sa_flags & SA_SIGINFO) next.sa_sigaction(sig, info, context);
    else { signal(sig, SIG_DFL); raise(sig); }
}
// The window's own handler stays behind this one until an MMU relayout installs it again in front.
void count_faults_in_front() {
    struct sigaction action{};
    action.sa_sigaction = count_fault;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaction(SIGSEGV, &action, &window_segv);
    sigaction(SIGBUS, &action, &window_bus);
}
#endif
u64 window_faults() {
#if defined(__APPLE__) && defined(__aarch64__)
    if (counting_resident) return el1::get_resident_memory_stats().faults;
#endif
    return process_faults.load(std::memory_order_relaxed);
}

// As finish_frame runs the machine, without the debug variants: step_master's default runs the
// interpreter's debug path, which never reaches the cached tier or the JIT.
using runner = void (*)(DREAMCAST::core &);
void step(DREAMCAST::core &dc) {
    dc.cpu.select_debug_handlers(false);
    dc.scheduler.run_for_cycles<false>(2'000'000);
}

#if defined(__APPLE__) && defined(__aarch64__)
int step_in_vm(void *opaque) {
    step(*static_cast<DREAMCAST::core *>(opaque));
    return 0;
}
void step_el1(DREAMCAST::core &dc) {
    if (el1::enter(step_in_vm, &dc) != 0) {
        std::printf("FAIL the VM did not run the slice\n");
        std::exit(1);
    }
}
#endif

void say_block(DREAMCAST::core &dc, const char *what, u32 offset) {
    const SH4::sh4_block_t *b = dc.cpu.block_store.peek(offset);
    if (!b) std::printf("  %s: no block at %05x\n", what, offset);
    else std::printf("  %s: block %05x native=%u jit_state=%u no_fastmem=%u\n", what, offset, b->native ? 1u : 0u,
                     b->jit_state, b->no_fastmem);
}

bool native_and_kept(DREAMCAST::core &dc, u32 offset) {
    const SH4::sh4_block_t *b = dc.cpu.block_store.peek(offset);
    return b && b->native && !b->no_fastmem;
}

bool demoted(DREAMCAST::core &dc, u32 offset) {
    const SH4::sh4_block_t *b = dc.cpu.block_store.peek(offset);
    return b && b->no_fastmem;
}

// ---- Flat window ----

namespace flat {
constexpr u32 results = 0x2'0000, mirror = 0x3'0000, scratch = 0x4'0000;
// Where the program is: the first case's, then a second copy compiled fresh for the cached entry.
u32 code = 0x1'0000;
u32 body() { return code + 8; }
constexpr u32 aica = 0xA080'0100; // P2: physical 0x0080'0100, AICA wave RAM
u32 loop_end() { return p1 + code + 72; }
constexpr u64 quad = 0x0123'4567'89AB'CDEFull;

// Two passes over one loop body: R1 = R11 for R15 turns, then R1 = R12 for as many; then
// results[4] = 1 and a branch to itself. FPSCR.SZ is set: FMOV moves 64 bits.
constexpr u16 program[] = {
    0x61B3,         //  0: MOV R11,R1
    0x65F3,         //  1: MOV R15,R5       (turns)
    0xA000,         //  2: BRA body         (the body a block of its own)
    0x0009,         //  3: NOP
    0x6063,         //  4: body: MOV R6,R0
    0x2100,         //  5: MOV.B R0,@R1
    0x8111,         //  6: MOV.W R0,@(2,R1)
    0x1161,         //  7: MOV.L R6,@(4,R1)
    0x6E13,         //  8: MOV R1,R14
    0x7E08,         //  9: ADD #8,R14
    0xFE2A,         // 10: FMOV DR2,@R14
    0x6710,         // 11: MOV.B @R1,R7
    0x8511,         // 12: MOV.W @(2,R1),R0
    0x6803,         // 13: MOV R0,R8
    0x5911,         // 14: MOV.L @(4,R1),R9
    0xF4E8,         // 15: FMOV @R14,DR4
    0x1270,         // 16: MOV.L R7,@(0,R2)
    0x1281,         // 17: MOV.L R8,@(4,R2)
    0x1292,         // 18: MOV.L R9,@(8,R2)
    0x2462,         // 19: MOV.L R6,@R4        (0x0C image)
    0x6A32,         // 20: MOV.L @R3,R10       (0x0D mirror)
    0x12A3,         // 21: MOV.L R10,@(12,R2)
    0xA001,         // 22: BRA tail         (a self-looping block runs in place, never compiled)
    0x0009,         // 23: NOP
    0x0009,         // 24: NOP              (not run)
    0x4510,         // 25: tail: DT R5
    0x8BE8,         // 26: BF body
    0x2DD8,         // 27: TST R13,R13
    0x8B04,         // 28: BF end
    0x61C3,         // 29: MOV R12,R1
    0x65F3,         // 30: MOV R15,R5
    0xED01,         // 31: MOV #1,R13
    0xAFE2,         // 32: BRA body
    0x0009,         // 33: NOP
    0xE001,         // 34: end: MOV #1,R0
    0x1204,         // 35: MOV.L R0,@(16,R2)
    0xAFFE,         // 36: BRA end+4 (itself)
    0x0009,         // 37: NOP
};

// From the start, two passes (R1 = first, then second); or straight into the compiled body for one
// pass with R1 = first, so that the body's first access runs natively. A pass is `passes` turns.
void run(DREAMCAST::core &dc, runner step_machine, u32 first, u32 second, bool at_body = false, u32 passes = turns) {
    auto &cpu = dc.cpu;
    std::memset(cpu.ram_base + results, 0, 32);
    cpu.regs.R[1] = first;
    cpu.regs.R[5] = passes;
    cpu.regs.R[2] = p1 + results;
    cpu.regs.R[3] = 0x8D00'0000 + mirror;
    cpu.regs.R[4] = p1 + mirror;
    cpu.regs.R[6] = 0x1234'5678;
    cpu.regs.R[11] = first;
    cpu.regs.R[12] = second;
    cpu.regs.R[13] = at_body ? 1 : 0;
    cpu.regs.R[15] = passes;
    cpu.regs.fb[0].U64[1] = quad;
    cpu.regs.fb[0].U64[2] = 0;
    cpu.regs.PC = p1 + (at_body ? body() : code);
    step_machine(dc);
}

void check_results(DREAMCAST::core &dc, const char *pass) {
    const bool done = ram_word(dc, results + 16) == 1;
    std::printf("flat, %s: results %08x %08x %08x %08x done=%u pc=%08x dr4=%016llx\n", pass, ram_word(dc, results),
                ram_word(dc, results + 4), ram_word(dc, results + 8), ram_word(dc, results + 12), done ? 1u : 0u,
                dc.cpu.regs.PC, static_cast<unsigned long long>(dc.cpu.regs.fb[0].U64[2]));
    CHECK(done);
    CHECK(dc.cpu.regs.PC - loop_end() <= 2);
    CHECK(ram_word(dc, results) == 0x78);            // MOV.B, sign-extended
    CHECK(ram_word(dc, results + 4) == 0x5678);      // MOV.W
    CHECK(ram_word(dc, results + 8) == 0x1234'5678);  // MOV.L
    CHECK(ram_word(dc, results + 12) == 0x1234'5678); // the 0x0D mirror
    CHECK(dc.cpu.regs.fb[0].U64[2] == quad);          // FMOV, 64 bits
}

void test(DREAMCAST::core &dc, runner step_machine) {
    auto &cpu = dc.cpu;
    place(dc, code, program);
    cpu.regs.FPSCR_set(0x0010'0000); // SZ
    cpu.update_decode_slice();
    // RAM only: the loop body is compiled while R1 names RAM, and nothing faults.
    const u64 before_ram = window_faults();
    run(dc, step_machine, p1 + scratch, p1 + scratch);
    const u64 ram_faults = window_faults() - before_ram;
    check_results(dc, "RAM");
    say_block(dc, "body", body());
    CHECK(native_and_kept(dc, body()));
    u8 written[16];
    std::memcpy(written, cpu.ram_base + scratch, sizeof written);
    // AICA wave RAM: the native body faults at every access until it is demoted. Entered at the
    // compiled body, so that its first access runs natively (cached_entry below goes through the
    // cached tier). One turn: every value checked is one the fault handler loaded into a register or
    // stored.
    const u64 before_aica = window_faults();
    run(dc, step_machine, aica, aica, true, 1);
    const u64 aica_faults = window_faults() - before_aica;
    check_results(dc, "AICA");
    say_block(dc, "body", body());
    std::printf("flat: window faults %llu over RAM (first touches only), %llu over AICA\n",
                static_cast<unsigned long long>(ram_faults), static_cast<unsigned long long>(aica_faults));
    CHECK(ram_faults <= 2);
    // The native body faulted, and its first fault demoted it: the fault was reported to the core,
    // which recompiled the body to go through the bus. Its other accesses that turn fault too.
    CHECK(aica_faults > 0 && aica_faults <= 16);
    CHECK(demoted(dc, body()));
    const auto *wave = static_cast<const u8 *>(dc.aica.RAM) + (aica & 0x1F'FFFF);
    CHECK(std::memcmp(wave, written, sizeof written) == 0);
    cpu.regs.FPSCR_set(0);
    cpu.update_decode_slice();
}
// The same, entered through the cached tier, as a game does: its warm-up probe runs the body's cells
// on the way in and marks the block when an access leaves RAM. The mark drops the native code
// compiled over RAM; before, it was left, the fault notice found the block marked and returned, and
// the native code faulted at every access from then on (51309 faults over the two passes).
void cached_entry(DREAMCAST::core &dc, runner step_machine) {
    auto &cpu = dc.cpu;
    code = 0x1'C000;
    place(dc, code, program);
    cpu.regs.FPSCR_set(0x0010'0000); // SZ
    cpu.update_decode_slice();
    run(dc, step_machine, p1 + scratch, p1 + scratch);
    check_results(dc, "RAM, second copy");
    CHECK(native_and_kept(dc, body()));
    const u64 before = window_faults();
    run(dc, step_machine, aica, aica);
    const u64 faults = window_faults() - before;
    check_results(dc, "AICA through the cached tier");
    say_block(dc, "body", body());
    std::printf("flat: window faults %llu over AICA entered through the cached tier\n", static_cast<unsigned long long>(faults));
    CHECK(faults <= 16);
    CHECK(demoted(dc, body()));
    cpu.regs.FPSCR_set(0);
    cpu.update_decode_slice();
    code = 0x1'0000;
}
} // namespace flat

// ---- Baked literals ----

namespace baked {
// A host page of its own (16 KiB on the Mac): the literal shares it with the code, as literal pools do.
constexpr u32 code = 0x1'4000, body = code + 6, results = 0x2'1000, literal = code + 40;
constexpr u32 loop_end = p1 + code + 36;
constexpr u32 old_value = 0x1111'2222, new_value = 0x3333'4444;

// R15 turns reading the literal; then, unless R13 is set, the guest writes R12 over it and does it
// again; then results[1] = 1 and a branch to itself.
constexpr u16 program[] = {
    0x65F3,         //  0: MOV R15,R5
    0xA000,         //  1: BRA body
    0x0009,         //  2: NOP
    0xD008,         //  3: body: MOV.L @(literal,PC),R0
    0x1200,         //  4: MOV.L R0,@(0,R2)
    0xA000,         //  5: BRA tail
    0x0009,         //  6: NOP
    0x4510,         //  7: tail: DT R5
    0x8BF9,         //  8: BF body
    0x2DD8,         //  9: TST R13,R13
    0x8B04,         // 10: BF end
    0x2BC2,         // 11: MOV.L R12,@R11   (the literal)
    0x65F3,         // 12: MOV R15,R5
    0xED01,         // 13: MOV #1,R13
    0xAFF3,         // 14: BRA body
    0x0009,         // 15: NOP
    0xE001,         // 16: end: MOV #1,R0
    0x1201,         // 17: MOV.L R0,@(4,R2)
    0xAFFE,         // 18: BRA end+4 (itself)
    0x0009,         // 19: NOP
    0x2222, 0x1111, // 20: literal (old_value)
};

void run(DREAMCAST::core &dc, runner step_machine, bool write) {
    auto &cpu = dc.cpu;
    std::memset(cpu.ram_base + results, 0, 8);
    cpu.regs.R[2] = p1 + results;
    cpu.regs.R[11] = p1 + literal;
    cpu.regs.R[12] = new_value;
    cpu.regs.R[13] = write ? 0 : 1;
    cpu.regs.R[15] = turns;
    cpu.regs.PC = p1 + code;
    step_machine(dc);
    std::printf("baked literal, %s: read %08x done=%u pc=%08x literal page %u\n", write ? "written" : "kept",
                ram_word(dc, results), ram_word(dc, results + 4), cpu.regs.PC,
                dc_fastmem::bake_page_state(literal));
    CHECK(ram_word(dc, results + 4) == 1);
    CHECK(cpu.regs.PC - loop_end <= 2);
}

void test(DREAMCAST::core &dc, runner step_machine) {
    place(dc, code, program);
    run(dc, step_machine, false);
    CHECK(ram_word(dc, results) == old_value);
    say_block(dc, "literal reader", body);
    CHECK(native_and_kept(dc, body));
    CHECK(dc_fastmem::bake_page_state(literal) == 1); // folded, and its page write-protected
    // The write faults on the protected page; the cache is dropped, so the reader is built again and
    // reads RAM. Without the drop, its native code would go on returning the folded old value.
    run(dc, step_machine, true);
    CHECK(ram_word(dc, results) == new_value);
    CHECK(ram_word(dc, literal) == new_value);
    CHECK(dc_fastmem::bake_page_state(literal) == 2); // written: never folded again
}
} // namespace baked

// ---- MMU pool ----

namespace mmu {
constexpr u32 code = 0x1'8000, body = code + 6, tail = code + 18, results = 0x2'2000;
constexpr u32 page4k = 0x1000'0000, page4k_ram = 0x5'0000; // VA 4 KiB page -> RAM
constexpr u32 page1k = 0x3000'0000, page1k_ram = 0x7'0000; // VA 1 KiB page -> RAM
constexpr u32 unmapped = 0x2000'0000;                       // no UTLB entry
constexpr u32 vbr = 0x6'0000;                               // its handler at VBR + 0x400
constexpr u32 loop_end = p1 + code + 34;
constexpr u32 value = 0xCAFE'F00D;

// R15 turns: the 4 KiB page stored and loaded, a load from an address no entry translates (a TLB miss:
// the handler counts it in R13 and returns past it), the 1 KiB page stored and loaded; then
// results[2] = 1, a store into the body's own code page (its padding) and a branch to itself.
constexpr u16 program[] = {
    0x65F3,         //  0: MOV R15,R5
    0xA000,         //  1: BRA body
    0x0009,         //  2: NOP
    0x2162,         //  3: body: MOV.L R6,@R1   (4 KiB page, mapped on demand)
    0x6712,         //  4: MOV.L @R1,R7
    0x1270,         //  5: MOV.L R7,@(0,R2)
    0x6942,         //  6: MOV.L @R4,R9      (TLB miss)
    0xA000,         //  7: BRA tail
    0x0009,         //  8: NOP
    0x2362,         //  9: tail: MOV.L R6,@R3   (1 KiB page: demotes the tail)
    0x6832,         // 10: MOV.L @R3,R8
    0x1281,         // 11: MOV.L R8,@(4,R2)
    0x4510,         // 12: DT R5
    0x8BF4,         // 13: BF body
    0xE001,         // 14: MOV #1,R0
    0x1202,         // 15: MOV.L R0,@(8,R2)
    0x2B62,         // 16: MOV.L R6,@R11     (the code page's padding)
    0xAFFE,         // 17: BRA itself
    0x0009,         // 18: NOP
    0x0009, 0x0009, // 19: padding
};
constexpr u16 handler[] = {
    0x0C42,         // STC SPC,R12
    0x7C02,         // ADD #2,R12       (past the load)
    0x4C4E,         // LDC R12,SPC
    0x7D01,         // ADD #1,R13
    0x002B,         // RTE
    0x0009,         // NOP
};

void load_entry(SH4::core &cpu, u32 slot, u32 va, u32 pa, bool one_k) {
    cpu.regs.PTEH.u = va; // ASID 0
    cpu.regs.PTEL.u = (pa & 0x1FFF'FC00u) | 0x100u /* V */ | 0x60u /* PR RW */ | (one_k ? 0u : 0x10u) /* SZ */ |
                      0x8u /* C */ | 0x4u /* D */ | 0x2u /* SH */;
    cpu.regs.MMUCR.urc = slot;
    cpu.jit_ldtlb();
}

void test(DREAMCAST::core &dc, runner step_machine) {
    auto &cpu = dc.cpu;
    place(dc, code, program);
    place(dc, vbr + 0x400, handler);
    load_entry(cpu, 0, page4k, 0x0C00'0000 + page4k_ram, false);
    load_entry(cpu, 1, page1k, 0x0C00'0000 + page1k_ram, true);
    cpu.regs.MMUCR.urc = 2;
    cpu.regs.MMUCR.at = 1;
    cpu.enable_mmu_runtime(); // as the first fetch from P0 does; the run loop relays memory out
    // The loop's last store goes to plain RAM first, so the blocks are still there to read; where code
    // protection runs, a second run sends it into the code page.
    const auto go = [&](u32 last_store) {
        std::memset(cpu.ram_base + results, 0, 12);
        cpu.regs.SR_set(0x6000'00F0); // privileged, exceptions taken (BL clear), interrupts masked
        cpu.regs.VBR = p1 + vbr;
        cpu.regs.R[1] = page4k;
        cpu.regs.R[2] = p1 + results;
        cpu.regs.R[3] = page1k + 0x100;
        cpu.regs.R[4] = unmapped;
        cpu.regs.R[6] = value;
        cpu.regs.R[11] = last_store;
        cpu.regs.R[13] = 0;
        cpu.regs.R[15] = turns;
        cpu.regs.PC = p1 + code;
        step_machine(dc);
    };
    go(p1 + results + 16);
    // RAM moved at the relayout (a new backing): read it through the core's pointer only now.
    const bool pool = cpu.mmu_hostmem && cpu.jit_mmu;
    std::printf("mmu: pool=%u results %08x %08x done=%u misses=%u pc=%08x\n", pool ? 1u : 0u,
                ram_word(dc, results), ram_word(dc, results + 4), ram_word(dc, results + 8), cpu.regs.R[13],
                cpu.regs.PC);
    CHECK(ram_word(dc, results + 8) == 1);
    CHECK(cpu.regs.PC - loop_end <= 2);
    CHECK(ram_word(dc, results) == value);
    CHECK(ram_word(dc, page4k_ram) == value);
    CHECK(ram_word(dc, results + 4) == value);
    CHECK(ram_word(dc, page1k_ram + 0x100) == value);
    CHECK(cpu.regs.R[13] == turns); // every miss reached the guest's handler, natively or not
    if (!pool) {
        std::printf("mmu: no host MMU pool here (software MMU); the native cases are not run\n");
        return;
    }
    say_block(dc, "body", body);
    say_block(dc, "tail", tail);
    CHECK(native_and_kept(dc, body)); // mapped on demand, and bailed at its miss, without demotion
    CHECK(demoted(dc, tail));         // the 1 KiB page
    if (cpu.codeprot_protect_cb) {
        // The store into the protected code page sets the flush flag: the cache goes at the loop's top.
        go(p1 + code + 38);
        std::printf("mmu: code protection here; the store into the code page dropped the cache\n");
        CHECK(ram_word(dc, results + 8) == 1);
        CHECK(!native_and_kept(dc, body));
    }
}
} // namespace mmu

std::unique_ptr<DREAMCAST::core> bare_machine() {
    auto dc = std::make_unique<DREAMCAST::core>();
    dc->BIOS.allocate(0x20'0000);
    dc->bios_ok = true;
    dc->describe_io(); // as a frontend's new_system does, before the first reset
    static debugger_interface debugger; // the core keeps its log views here; reset writes to them
    dc->setup_debugger_interface(debugger);
    dc->reset();
    dc->option_changed("sh4_interp_mode", 2); // the JIT, and the window
    dc->option_changed("sh4_jit_async", 0);
    return dc;
}
} // namespace

int main(int argc, char **argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const char *mode = argc > 1 ? argv[1] : "process";
    runner step_machine = &step;
#if defined(__APPLE__) && defined(__aarch64__)
    const bool el1_mode = !std::strcmp(mode, "el1");
    if (el1_mode) {
        if (!el1::prepare_dc_memory()) {
            std::printf("FAIL cannot prepare the resident Dreamcast window\n");
            return 1;
        }
        step_machine = &step_el1;
    }
#else
    const bool el1_mode = false;
#endif
    if (!el1_mode && std::strcmp(mode, "process")) {
        std::fprintf(stderr, "usage: %s [process | el1]\n", argv[0]);
        return 2;
    }
    auto dc = bare_machine();
    if (!dc->cpu.hw_fastmem || !dc->cpu.fastmem_base) {
        std::printf("dc-fastmem-faults %s: no window on this host; nothing to test\n", mode);
        return 0;
    }
#if defined(__APPLE__) && defined(__aarch64__)
    if (el1_mode && !el1::install_dc_memory(*dc)) {
        std::printf("FAIL cannot install the resident Dreamcast backend\n");
        return 1;
    }
#endif
    if (el1_mode) counting_resident = true;
    else count_faults_in_front();
    flat::test(*dc, step_machine);
    flat::cached_entry(*dc, step_machine);
    if (!el1_mode) baked::test(*dc, step_machine); // literals are not folded under EL1
    mmu::test(*dc, step_machine);
#if defined(__APPLE__) && defined(__aarch64__)
    if (el1_mode) el1::remove_dc_memory();
#endif
    std::printf("dc-fastmem-faults %s: %d checks, %d failures: %s\n", mode, checks, failures,
                failures ? "FAIL" : "PASS");
    return failures ? 1 : 0;
}
