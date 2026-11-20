#if defined(_MSC_VER)
#include <windows.h>
#else
#include <unistd.h>
#include <pwd.h>
#include <dirent.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cassert>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <algorithm>

#include "cpu-test-helpers.h"
#include "m680x0-tests.h"

#include "helpers/debug.h"
#include "helpers/jsm_string.h"
#include "component/cpu/m680x0-fast/m680x0.h"
#include "component/cpu/m680x0-fast/m680x0_disassembler.h"

#include "helpers/multisize_memaccess.h"

#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define MIN(a,b) ((a) < (b) ? (b) : (a))

static u8 *tmem_x{};
static u64 uop_skipped_x{};
static u64 uop_passed_x{};
static std::map<u16, u32> g_fail_histogram_x; // temp diagnostic: opcode -> fail count
static std::map<u32, u32> g_fail_bucket_histogram_x; // family/mode/ea/fail-code -> fail count
static std::map<u16, u32> g_noins_histogram_x;
static u64 g_fail_exc_x{}; // temp diagnostic: failing subtests whose EXPECTED trace touches the vector table (<0x400) -- exception-frame-content family
static u64 g_fail_nonexc_x{};
static std::map<u16, u32> g_fail_nonexc_histogram_x; // opcode -> fail count, excluding exception-flavored fails
static std::map<u16, std::string> g_fail_file_x;        // opcode -> corpus file it failed in
static std::vector<u32> g_touched_x; // every address jocasta actually accessed this test -- a
                                     // DIVERGENT run writes outside the recorded footprint
                                     // (e.g. a frame stacked at the wrong address), and only
                                     // scrubbing the recorded footprint left that dirt for
                                     // later tests (BSR.l idx702 passed alone, failed in file)
static std::map<u32, std::string> g_fail_bucket_file_x; // decoded bucket -> corpus file it failed in
static bool g_quiet_fail_x{};

// Corpus files are one-per-family+size, so a failing opcode/bucket nearly always maps to one
// file; if it somehow spans several, mark it rather than list them all.
template<typename K>
static void note_fail_file_x(std::map<K, std::string> &m, K key, const char *fname)
{
    auto it = m.find(key);
    if (it == m.end()) { m[key] = fname; return; }
    if (it->second != fname && it->second.find(" (+more)") == std::string::npos) it->second += " (+more)";
}

#define TEST_SKIPS_NUM 1
static char test_skips_x[TEST_SKIPS_NUM][50] = {
        "",
};

static u32 m68x_dasm_read(void *obj, u32 addr, u32 UDS, u32 LDS)
{
    u32 val = tmem_x[addr>>1];
    if (!UDS) val &= 0xFF;
    if (!LDS) val &= 0xFF00;
    return val;
}

// 64MB: per-instruction-family corpus files (one file per mnemonic+size, e.g.
// MOVE.l.bin, covering every legal EA-mode variant's tests at once) run much larger
// -- ALINE.l alone is ~20MB.
#define FILE_BUF_SIZE_X (64 * 1024 * 1024)
static char *filebuf_x{};

#define M8 1
#define M16 2
#define M32 4
#define M64 8

#define R8 cR[M8](ptr, 0); ptr += 1
#define R16 cR[M16](ptr, 0); ptr += 2
#define R32 cR[M32](ptr, 0); ptr += 4
#define R64 cR[M64](ptr, 0); ptr += 8

#define MAX_RAM_PAIRS_X 100
#define MAX_TRANSACTIONS_X 100

enum transaction_kind_x {
    tk_x_idle_cycles,
    tk_x_read,
    tk_x_write,
    tk_x_tas,
    tk_x_read_addr_error,
    tk_x_write_addr_error
};

struct transaction_x {
    transaction_kind_x kind;
    u32 len;
    u32 fc;
    u32 addr_bus;
    u32 sz;
    u32 data_bus;
    u32 UDS, LDS;

    u32 visited;

    u32 start_cycle;
};

struct RAM_pair_x {
    u32 addr;
    u16 val;
};

struct m68x_test_transactions {
    u32 num_transactions;
    transaction_x items[MAX_TRANSACTIONS_X];
};

struct m68x_test_state {
    u32 d[8];
    u32 a[7];
    u32 usp, ssp, sr, pc;
    u32 prefetch[2];
    u32 num_RAM;
    RAM_pair_x RAM_pairs[MAX_RAM_PAIRS_X];

    // Extended (68010+) state block -- see read_test_state_x's "ext" note. Only meaningfully
    // populated (has_fp=1) for cpu_type >= M68K_M68010 files, which all use the extended
    // 0x01234568 state-block magic.
    u32 has_fp;
    u16 fp_hi[8]; u64 fp_lo[8];
    u32 fpcr, fpsr, fpiar;
};

struct m68x_test {
    char name[100];
    m68x_test_state initial;
    m68x_test_state final;
    m68x_test_transactions transactions;
    u32 num_cycles;

    u32 current_cycle;
    u32 failed;
    u32 failed_w;
};

i32 my_write_cycle_x(u64 latched_on) {
    return static_cast<i32>(latched_on) - 2;
}

i32 my_read_cycle_x(u64 latched_on) {
    return static_cast<i32>(latched_on) - 2;
}

template<M68x_kinds cpukind = M68K_M68000>
struct m68x_test_struct {
    m68x_test_struct() : cpu(false) {}
    M68x::core<cpukind> cpu;
    m68x_test test{};
    m68x_test_transactions my_transactions{};
    i64 had_group0{};
    i64 had_group1{};
    i64 had_group2{};
    u64 trace_cycles{};
};

template<M68x_kinds cpukind>
static u32 had_ea_with_predec_x(M68x::core<cpukind> *th)
{
    switch (th->ins->operand_mode) {
        case M68x::OM_qimm:
        case M68x::OM_qimm_r:
        case M68x::OM_imm16:
        case M68x::OM_qimm_qimm:
        case M68x::OM_none:
        case M68x::OM_r:
        case M68x::OM_r_r:
            return 0;
        case M68x::OM_ea_r:
        case M68x::OM_ea:
            return th->ins->ea[0].kind == M68x::AM_address_register_indirect_with_predecrement;
        case M68x::OM_qimm_ea:
        case M68x::OM_r_ea:
            return th->ins->ea[1].kind == M68x::AM_address_register_indirect_with_predecrement;
        case M68x::OM_ea_ea:
            return th->ins->ea[0].kind == M68x::AM_address_register_indirect_with_predecrement ||
                   th->ins->ea[1].kind == M68x::AM_address_register_indirect_with_predecrement;
        default:
            assert(1==0);
            return 0;
    }
}

static u8 *read_test_transactions_x(u8 *ptr, m68x_test *test)
{
    u32 sz = R32;
    u32 mn = R32;
    u32 cycle_num = 0;
    assert(mn==0x456789AB);
    test->num_cycles = R32;
    test->transactions.num_transactions = R32;

    for (u32 i = 0; i < test->transactions.num_transactions; i++) {
        transaction_x *t = &test->transactions.items[i];
        u8 k = R8;
        t->len = R32;
        t->start_cycle = cycle_num;
        t->visited = 0;
        cycle_num += t->len;
        switch (k) {
            case 0:
                t->kind = tk_x_idle_cycles;
                continue;
            case 1:
                t->kind = tk_x_write;
                break;
            case 2:
                t->kind = tk_x_read;
                break;
            case 3:
                t->kind = tk_x_tas;
                break;
            case 4:
                t->kind = tk_x_read_addr_error;
                break;
            case 5:
                t->kind = tk_x_write_addr_error;
                break;
            default:
                printf("\nWHAAAT? %d", k);
                return nullptr;
        }
        t->fc = R32;
        t->addr_bus = R32;
        t->data_bus = R32;
        t->UDS = R32;
        t->LDS = R32;
        t->sz = t->UDS + t->LDS;
    }

    return ptr;
}

static u8 *read_test_state_x(u8 *ptr, m68x_test_state *state)
{
    u32 sz = R32;
    u32 mn = R32;
    // 0x01234567 = legacy (68000-only) format. 0x01234568 = extended format used by every
    // other cpu_type (010/020/040) -- identical fields, plus FP0-7/FPCR/FPSR/FPIAR appended
    // (see the generator's write_state_block_ext()).
    // We don't validate FP state (68010 has no real FPU), so just consume-and-discard the
    // extra bytes to stay in sync with the rest of the file.
    assert(mn == 0x01234567 || mn == 0x01234568);
    const bool ext = (mn == 0x01234568);

    for (unsigned int &d : state->d) { d = R32; }
    for (unsigned int &a : state->a) { a = R32; }

    state->usp = R32;
    state->ssp = R32;
    state->sr = R32;
    state->pc = R32;

    state->prefetch[0] = R32;
    state->prefetch[1] = R32;

    state->num_RAM = R32;
    assert(state->num_RAM < MAX_RAM_PAIRS_X);
    for (u32 i = 0; i < state->num_RAM; i++) {
        state->RAM_pairs[i].addr = R32;
        state->RAM_pairs[i].val = R16;
        assert(state->RAM_pairs[i].addr < 0x1000000);
    }

    state->has_fp = ext ? 1 : 0;
    if (ext) {
        for (u32 i = 0; i < 8; i++) { state->fp_hi[i] = R16; state->fp_lo[i] = R64; }
        state->fpcr = R32; state->fpsr = R32; state->fpiar = R32;
    }

    return ptr;
}

static u8 *read_test_name_x(u8 *ptr, m68x_test *test)
{
    u32 sz = R32;
    u32 mn = R32;
    assert(mn == 0x89ABCDEF);

    u32 num_chars = R32;
    u32 l = num_chars;
    if (l > 99) l = 99;
    memcpy(test->name, ptr, l);
    test->name[l] = 0;
    ptr += num_chars;
    return ptr;
}

static u8 *decode_test_x(u8 *ptr, m68x_test *test)
{
    u32 sz = R32;
    u32 mn = R32;
    assert(mn==0xABC12367);

    ptr = read_test_name_x(ptr, test);
    ptr = read_test_state_x(ptr, &test->initial);
    ptr = read_test_state_x(ptr, &test->final);
    ptr = read_test_transactions_x(ptr, test);

    return ptr;
}

static transaction_x *find_last_transaction_x(m68x_test_transactions *ts, u32 addr, transaction_kind_x tk, u32 UDS, u32 LDS)
{
    if (ts->num_transactions < 2) return nullptr;
    for (i32 i = ts->num_transactions-1; i >= 0; i--) {
        transaction_x *t = &ts->items[i];
        if ((t->kind == tk) && ((t->addr_bus & 0xFFFFFE) == (addr & 0xFFFFFE)) && (t->UDS == UDS) && (t->LDS == LDS))
            return t;
    }
    return nullptr;
}

template<M68x_kinds cpukind>
static u32 compare_group12_frame_x(m68x_test_struct<cpukind> *ts, u32 base_addr)
{
    // 68010+ frame gains a 4th word (format/vector) at base+6 -- see enter_group12().
    const u32 frame_end = (ts->cpu.cpu_type >= M68K_M68010) ? 8 : 6;
    transaction_x *t1=nullptr, *t2=nullptr;
    for (u32 i = 0; i < frame_end; i += 2) {
        u32 addr = base_addr+i;
        t1 = find_last_transaction_x(&ts->test.transactions, addr, tk_x_write, 1, 1);
        t2 = find_last_transaction_x(&ts->my_transactions, addr, tk_x_write, 1, 1);
        if ((t1 == nullptr) || (t2 == nullptr)) {
            if (!g_quiet_fail_x) printf("\nnonononononoNONONONONO");
            return 0;
        }
        if (t1->data_bus != t2->data_bus) return 0;
    }
    return 1;
}

template<M68x_kinds cpukind>
static u32 compare_group1_frame_x(m68x_test_struct<cpukind> *ts)
{
    return compare_group12_frame_x(ts, ts->cpu.state.exception.group12.base_addr);
}

template<M68x_kinds cpukind>
static u32 compare_group2_frame_x(m68x_test_struct<cpukind> *ts)
{
    return compare_group12_frame_x(ts, ts->cpu.state.exception.group12.base_addr);
}

template<M68x_kinds cpukind>
static u32 compare_group0_frame_x(m68x_test_struct<cpukind> *ts)
{
    u32 all_passed = 1;
    for (u32 i = 0; i < 14; i += 2) {
        u32 addr = i + ts->cpu.state.exception.group0.base_addr;
        transaction_x *t1 = find_last_transaction_x(&ts->test.transactions, addr, tk_x_write, 1, 1);
        transaction_x *t2 = find_last_transaction_x(&ts->my_transactions, addr, tk_x_write, 1, 1);
        if ((t1 == nullptr) || (t2 == nullptr)) {
            if (!g_quiet_fail_x) printf("\nGROUP0 FRAME: missing write at +%d", i);
            return 0;
        }
        if (t1->data_bus != t2->data_bus) {
            if (!g_quiet_fail_x) printf("\nGROUP0 FRAME MISMATCH at +%d good:%04x ours:%04x", i, t1->data_bus, t2->data_bus);
            all_passed = 0;
        }
    }
    return all_passed;
}

template<M68x_kinds cpukind>
static u32 compare_state_to_ram_x(m68x_test_struct<cpukind> *ts)
{
    m68x_test_state *s = &ts->test.final;
    u32 all_passed = 1;
    u32 g0_passed = 1;
    i64 g0_min = -1, g0_max = -1;
    // 68010+ group1/2 frame gains a 4th word (format/vector) -- see enter_group12().
    const u32 g12_frame_sz = (ts->cpu.cpu_type >= M68K_M68010) ? 8 : 6;
    if (ts->had_group0 != -1) {
        g0_min = ts->cpu.state.exception.group0.base_addr;
        g0_max = ts->cpu.state.exception.group0.base_addr + 14;
    }
    if (ts->had_group1 != -1) {
        g0_min = ts->cpu.state.exception.group12.base_addr;
        g0_max = ts->cpu.state.exception.group12.base_addr + g12_frame_sz;
    }
    if (ts->had_group2 != -1) {
        g0_min = ts->cpu.state.exception.group12.base_addr;
        g0_max = ts->cpu.state.exception.group12.base_addr + g12_frame_sz;
    }
    for (u32 i = 0; i < s->num_RAM; i++) {
        u32 addr = s->RAM_pairs[i].addr;
        u32 val = s->RAM_pairs[i].val;
        u32 mmem = ((static_cast<u32>(tmem_x[addr])) << 8) | (static_cast<u32>(tmem_x[addr+1]));
        if (mmem != val) {
            if ((g0_min != -1) && ((addr >= static_cast<u32>(g0_min)) && (addr < static_cast<u32>(g0_max)))) {
                g0_passed = 0;
            } else {
                if (!g_quiet_fail_x) printf("\nFAIL ADDR #%d ADDR:%06x VAL:%04x MY:%04x", i, addr, val, mmem);
                all_passed = 0;
            }
        }
    }
    if (!g0_passed) {
        if (!g_quiet_fail_x) printf("\nWARNING g0 NOT PASS...");
        if (ts->had_group0 != -1) all_passed &= compare_group0_frame_x(ts);
        if (ts->had_group1 != -1) all_passed &= compare_group1_frame_x(ts);
        if (ts->had_group2 != -1) all_passed &= compare_group2_frame_x(ts);
    }
    return all_passed;
}

static void w16_x(u32 addr, u32 val)
{
    tmem_x[addr] = (val >> 8) & 0xFF;
    tmem_x[addr+1] = val & 0xFF;
}

static void copy_state_to_RAM_x(m68x_test_state *s)
{
    w16_x(s->pc, s->prefetch[0]);
    w16_x(s->pc+2, s->prefetch[1]);
    for (u32 i = 0; i < s->num_RAM; i++) {
        assert(s->RAM_pairs[i].addr < 0x1000000);
        tmem_x[s->RAM_pairs[i].addr] = s->RAM_pairs[i].val >> 8;
        tmem_x[s->RAM_pairs[i].addr+1] = s->RAM_pairs[i].val & 0xFF;
    }
}

// Zero the previous test's whole recorded footprint (initial+final RAM pairs, prefetch
// words, every transaction's word) so tests within one corpus file can't see each other's
// leftovers -- tmem_x is only memset once per FILE, and a test that reads an address its
// own record never seeded must see 0, not whatever a neighbor left there. (A DIVERGENT run
// can still dirty unrecorded addresses, but such a test has already failed; passing tests
// touch only recorded addresses, so their cleanup here is exact.)
static void scrub_test_footprint_x(const m68x_test &t)
{
    auto zero_word = [](u32 addr) {
        addr &= 0xFFFFFE;
        tmem_x[addr] = 0; tmem_x[addr+1] = 0;
    };
    for (const m68x_test_state *s : { &t.initial, &t.final }) {
        zero_word(s->pc); zero_word(s->pc+2);
        for (u32 i = 0; i < s->num_RAM; i++) zero_word(s->RAM_pairs[i].addr);
    }
    for (u32 i = 0; i < t.transactions.num_transactions; i++) {
        zero_word(t.transactions.items[i].addr_bus);
        zero_word(t.transactions.items[i].addr_bus + 2);
    }
    for (u32 addr : g_touched_x) { zero_word(addr); zero_word(addr + 2); }
    g_touched_x.clear();
}

template<M68x_kinds cpukind>
static void copy_state_to_cpu_x(M68x::core<cpukind> &cpu, m68x_test_state &s)
{
    // A previous DIVERGENT test can abort mid-instruction with one-shot core flags still
    // set (redirect/suppress latches consumed within an instruction on a healthy run) --
    // real emulation never abandons an instruction, so the harness resets them per test
    // (BSR.l idx702: passed alone, failed in-file behind a stale bsr_selfloop_pending-class
    // latch left by an earlier diverging test).
    cpu.ea_ext1_need_bd_fetch = cpu.ea_ext1_shift_pending = cpu.ea_ext1_pf_suppress = false;
    cpu.rtd_disp_pf_suppress = cpu.movem_mask_pf_suppress = cpu.branch_pf2_suppress = false;
    cpu.bsr_selfloop_pending = cpu.ea_ext1_need_indirect = cpu.rmw_skip_write = false;
    cpu.ea_ext1_indirect_is_program = cpu.ea_ext1_indirect_pf_suppress = false;
    cpu.ea_ext1_indirect_early_redirect = cpu.branch_long_ready = false;
    cpu.bf_program_read = cpu.ea_ext1_did_full_format = false;
    cpu.set_SR(s.sr, 1);
    for (u32 i = 0; i < 8; i++) {
        cpu.regs.D[i] = s.d[i];
        if (i < 7) cpu.regs.A[i] = s.a[i];
    }
    cpu.regs.PC = s.pc;
    cpu.regs.IRC = s.prefetch[1];
    cpu.regs.IR = s.prefetch[0];
    cpu.regs.IRD = s.prefetch[0];
    if (s.has_fp) {
        for (u32 i = 0; i < 8; i++) { cpu.FP[i].high = s.fp_hi[i]; cpu.FP[i].low = s.fp_lo[i]; }
        cpu.FPCR = s.fpcr; cpu.FPSR = s.fpsr; cpu.FPIAR = s.fpiar;
    }
    if (cpu.regs.SR.S) {
        cpu.regs.A[7] = s.ssp;
        cpu.regs.ASP = s.usp;
    } else {
        cpu.regs.A[7] = s.usp;
        cpu.regs.ASP = s.ssp;
    }
}

static u32 do_test_read_trace_x(void *ptr, u32 addr, u32 UDS, u32 LDS)
{
    assert(addr < 0x01000000);
    u32 v = 0;
    if (UDS) v |= tmem_x[addr] << 8;
    if (LDS) v |= tmem_x[addr|1];
    return v;
}

template<M68x_kinds cpukind>
static transaction_x *find_transaction_x(m68x_test_struct<cpukind> &ts, transaction_kind_x tk, u32 addr, u32 UDS, u32 LDS, u32 sz)
{
    u32 mask = 0xFFFFFE;
    for (i32 i = 0; i < static_cast<i32>(ts.test.transactions.num_transactions); i++) {
        transaction_x *t = &ts.test.transactions.items[i];
        if (((t->addr_bus & mask) == addr) && (t->kind == tk) && (t->visited == 0) && (t->UDS == UDS) && (t->LDS == LDS))
            return t;
        if (((t->addr_bus & mask) == addr) && (t->kind == tk) && (t->visited == 0))
            if (!g_quiet_fail_x) printf("\nWHAT THE HECK myUDS:%d myLDS:%d  theirUDS:%d theirLDS:%d", UDS, LDS, t->UDS, t->LDS);
    }
    return nullptr;
}

// Gates the per-transaction start_cycle checks below, same reason as do_test_x's
// check_cycles param (010/020/040 SST cycle data is a non-authoritative placeholder). A
// file-scope flag rather than threading a param through, since these run as CPU bus
// callbacks, not direct do_test_x call sites.
static bool g_check_cycles_x = true;

template<M68x_kinds cpukind>
static u32 do_test_read_x(m68x_test_struct<cpukind> &ts, u32 addr, u32 UDS, u32 LDS, u32 fc)
{
    // The test rig models a 24-bit-wired bus (the corpus generator logs 24-bit-masked
    // addresses); 020/040 cores emit full 32-bit pins, aliased down here like real
    // hardware with 24 address lines would.
    addr &= 0xFFFFFF;
    // 020+ pins carry bit0 (misaligned data cycles are legal there); the oracle's own
    // memory handlers mask word addresses to even (gen.c: address &= 0xFFFFFE), so
    // canonicalize the same way before matching/applying. Word-at-odd is only an address
    // error on the strict-alignment generations.
    u32 addr_error = (((UDS + LDS) == 2) && (ts.cpu.state.bus_cycle.addr & 1)
                      && cpukind < M68K_M68020);
    if (UDS && LDS) addr &= ~1u;
    g_touched_x.push_back(addr);
    u32 v = 0;
    if (UDS) v |= tmem_x[addr] << 8;
    if (LDS) v |= tmem_x[addr|1];
    ts.cpu.pins.DTACK = 1;
    transaction_x *m = &ts.my_transactions.items[ts.my_transactions.num_transactions++];
    m->kind = addr_error ? tk_x_read_addr_error : tk_x_read;
    m->start_cycle = my_read_cycle_x(ts.trace_cycles);
    m->addr_bus = addr;
    m->data_bus = v;
    m->visited = 1;
    m->UDS = UDS;
    m->LDS = LDS;
    m->sz = UDS + LDS;
    m->fc = fc;

    transaction_x *t = find_transaction_x(ts, m->kind, addr & 0xFFFFFE, UDS, LDS, m->sz);
    if (t == nullptr) {
        if (!g_quiet_fail_x) {
            printf("\nNo read found from address %06x cycle:%lld (mine: U%d L%d kind%d)", addr, (long long)ts.trace_cycles, UDS, LDS, m->kind);
            for (u32 i = 0; i < ts.test.transactions.num_transactions; i++) {
                transaction_x *q = &ts.test.transactions.items[i];
                printf("\n  their[%d]: kind%d addr=%06x U%d L%d sz%d visited%d", i, q->kind, q->addr_bus, q->UDS, q->LDS, q->sz, q->visited);
            }
        }
        ts.test.failed = 5;
        return 0;
    }
    t->visited = 1;

    if (t->fc != fc) {
        if (!g_quiet_fail_x) printf("\nMISMATCH FC THEIRS:%d MINE:%d", t->fc, fc);
        ts.test.failed = 50;
        return v;
    }
    if (g_check_cycles_x && cpukind == M68K_M68000 && (t->start_cycle != my_read_cycle_x(ts.trace_cycles))) {
        ts.test.failed = 6;
    }
    return v;
}

template<M68x_kinds cpukind>
static void do_test_write_x(m68x_test_struct<cpukind> &ts, u32 addr, u32 UDS, u32 LDS, u32 val, u32 fc)
{
    addr &= 0xFFFFFF; // 24-bit test rig, see do_test_read_x
    if (UDS && LDS) addr &= ~1u; // oracle word-address canonicalization, see do_test_read_x
    g_touched_x.push_back(addr);
    assert(addr < 0x01000000);
    u32 addr_error = (((UDS + LDS) == 2) && (ts.cpu.state.bus_cycle.addr & 1)
                      && cpukind < M68K_M68020);
    if (UDS) tmem_x[addr] = (val >> 8) & 0xFF;
    if (LDS) tmem_x[addr|1] = val & 0xFF;
    ts.cpu.pins.DTACK = 1;
    transaction_x *m = &ts.my_transactions.items[ts.my_transactions.num_transactions++];
    m->kind = addr_error ? tk_x_write_addr_error : tk_x_write;
    m->start_cycle = my_write_cycle_x(ts.trace_cycles);
    m->addr_bus = addr;
    m->data_bus = val;
    m->visited = 1;
    m->UDS = UDS;
    m->LDS = LDS;
    m->sz = UDS + LDS;
    m->fc = fc;

    transaction_x *t = find_transaction_x(ts, m->kind, addr & 0xFFFFFE, UDS, LDS, m->sz);
    if (t == nullptr) {
        if (!g_quiet_fail_x) printf("\nWarning bad write not found addr:%06x val:%08x cyc:%lld", addr, val, (long long)ts.trace_cycles);
        ts.test.failed = 1;
        return;
    }
    t->visited = 1;
    if (m->sz != t->sz) {
        if (!g_quiet_fail_x) printf("\nFailed wrong size. Mine: %d  theirs: %d", m->sz, t->sz);
        ts.test.failed = 2;
        return;
    }
    u32 v = 0;
    if (UDS && LDS) v = val;
    else if (LDS) v = val & 0xFF;
    else v = val & 0x00FF;
    if (t->fc != fc) {
        if (!g_quiet_fail_x) printf("\nFC mismatch. theirs:%d mine:%d", t->fc, fc);
        ts.test.failed = 40;
    }
    if (g_check_cycles_x && cpukind == M68K_M68000 && (t->start_cycle != my_write_cycle_x(ts.trace_cycles))) {
        ts.test.failed = 3;
    }
    if (t->data_bus != v) {
        ts.test.failed_w = 1;
    }
}

template<M68x_kinds cpukind>
static u32 cval_SR_x(u64 mine, u64 theirs, u64 initial, const char *display_str, const char *name, u32 had_group0, u32 had_predec, m68x_test_struct<cpukind> *ts) {
    if (mine == theirs) return 1;
    u32 move_l = ts->cpu.ins->family == M68x::FAM_MOVE;
    if (!g_quiet_fail_x) {
        printf("\n%s mine:", name);
        printf(display_str, mine);
        printf(" theirs:");
        printf(display_str, theirs);
        printf(" initial:");
        printf(display_str, initial);
    }
    return 0;
}

static u32 cval_x(u64 mine, u64 theirs, u64 initial, const char *display_str, const char *name, u32 had_group0, u32 had_predec) {
    if (mine == theirs) return 1;
    if (!g_quiet_fail_x) {
        printf("\n%s mine:", name);
        printf(display_str, mine);
        printf(" theirs:");
        printf(display_str, theirs);
        printf(" initial:");
        printf(display_str, initial);
    }
    return 0;
}

static void rpp_x(u16 v)
{
    printf("%04x ---%c%c%c%c%c", v, v & 0x10 ? 'X' : 'x', v & 8 ? 'N' : 'n', v & 4 ? 'Z' : 'z', v & 2 ? 'V' : 'v', v & 1 ? 'C' : 'c');
}

static void pprint_SR_x(u16 SR, u16 initial_SR, u16 final_SR, u32 PC)
{
    printf("\n\nInitial SR:"); rpp_x(initial_SR);
    printf("\n     My SR:"); rpp_x(SR);
    printf("\n  Final SR:"); rpp_x(final_SR);
    printf("\n        PC: %06x", PC);
}

static void pprint_state_x(m68x_test_state *s, const char *r)
{
    printf("\n\nProcessor state %s:", r);
    printf("\nD0:%08x  D1:%08x  D2:%08x  D3:%08x", s->d[0], s->d[1], s->d[2], s->d[3]);
    printf("\nD4:%08x  D5:%08x  D6:%08x  D7:%08x", s->d[4], s->d[5], s->d[6], s->d[7]);
    printf("\nA0:%08x  A1:%08x  A2:%08x  A3:%08x", s->a[0], s->a[1], s->a[2], s->a[3]);
    printf("\nA4:%08x  A5:%08x  A6:%08x", s->a[4], s->a[5], s->a[6]);
    printf("\nPC:%08x USP:%08X SSP:%08x", s->pc, s->usp, s->ssp);
}

template<M68x_kinds cpukind>
static u32 compare_state_to_cpu_x(m68x_test_struct<cpukind> *ts, m68x_test_state *final, m68x_test_state *initial)
{
    u32 all_passed = 1;
    u32 ea = had_ea_with_predec_x(&ts->cpu);
#define CP(rn, rn2, rname) all_passed &= cval_x(ts->cpu.regs. rn, final-> rn2, initial-> rn2, "%08llx", rname, ts->had_group0 != -1, ea)
#define CPA(rn, rn2, rname) do { \
        if (ts->cpu.regs. rn != final-> rn2) { \
            if (!g_quiet_fail_x) printf("\n%s mine:%08x theirs:%08x", rname, ts->cpu.regs. rn, final-> rn2); all_passed = 0; \
        } } while (0)
    M68x::core<cpukind> *cpu = &ts->cpu;
    CP(D[0], d[0], "d0"); CP(D[1], d[1], "d1"); CP(D[2], d[2], "d2"); CP(D[3], d[3], "d3");
    CP(D[4], d[4], "d4"); CP(D[5], d[5], "d5"); CP(D[6], d[6], "d6"); CP(D[7], d[7], "d7");
    CPA(A[0], a[0], "a0"); CPA(A[1], a[1], "a1"); CPA(A[2], a[2], "a2"); CPA(A[3], a[3], "a3");
    CPA(A[4], a[4], "a4"); CPA(A[5], a[5], "a5"); CPA(A[6], a[6], "a6");
    CP(PC, pc, "pc");
    CP(IR, prefetch[0], "ir");
    CP(IRC, prefetch[1], "irc");
    all_passed &= cval_SR_x(cpu->get_SR(), final->sr, initial->sr, "%08llx", "sr", ts->had_group0 != -1, ea, ts);
    if (cpu->regs.SR.S) {
        CP(A[7], ssp, "a7");
        CP(ASP, usp, "asp");
    } else {
        CP(A[7], usp, "a7");
        CP(ASP, ssp, "asp");
    }
#undef CP
#undef CPA
    // 68040 FPU state (see read_test_state_x's "ext" note) -- FP0-7/FPSR/FPIAR should match
    // the reference exactly for any implemented opcode. FPCR is loaded but never written by
    // fpgen_do_exec() (no FPU-control-register-move support yet), so it should equal its own
    // initial value on every subtest regardless -- compared anyway as a canary in case that
    // assumption is ever wrong.
    if (initial->has_fp) {
        for (u32 i = 0; i < 8; i++) {
            if ((cpu->FP[i].high != final->fp_hi[i]) || (cpu->FP[i].low != final->fp_lo[i])) {
                if (!g_quiet_fail_x) {
                    printf("\nfp%u mine:%04x%016llx theirs:%04x%016llx initial:%04x%016llx", i,
                           cpu->FP[i].high, static_cast<unsigned long long>(cpu->FP[i].low),
                           final->fp_hi[i], static_cast<unsigned long long>(final->fp_lo[i]),
                           initial->fp_hi[i], static_cast<unsigned long long>(initial->fp_lo[i]));
                }
                all_passed = 0;
            }
        }
        all_passed &= cval_x(cpu->FPSR, final->fpsr, initial->fpsr, "%08llx", "fpsr", ts->had_group0 != -1, ea);
        all_passed &= cval_x(cpu->FPCR, final->fpcr, initial->fpcr, "%08llx", "fpcr", ts->had_group0 != -1, ea);
        all_passed &= cval_x(cpu->FPIAR, final->fpiar, initial->fpiar, "%08llx", "fpiar", ts->had_group0 != -1, ea);
    }
    return all_passed;
}

template<M68x_kinds cpukind>
static void cycle_cpu_x(m68x_test_struct<cpukind> &ts)
{
    ts.cpu.template cycle<true>();
    ts.trace_cycles++;
    if ((ts.cpu.pins.AS) && (!ts.cpu.pins.DTACK)) {
        if (ts.cpu.pins.RW) {
            do_test_write_x(ts, ts.cpu.pins.Addr, ts.cpu.pins.UDS, ts.cpu.pins.LDS, ts.cpu.pins.D, ts.cpu.pins.FC);
        } else {
            ts.cpu.pins.D = do_test_read_x(ts, ts.cpu.pins.Addr, ts.cpu.pins.UDS, ts.cpu.pins.LDS, ts.cpu.pins.FC);
        }
    }
}

static char kkttr_x[6] = {'I', 'R', 'W', 't', 'r', 'w'};

static u32 dopppt_x(char *ptr, transaction_x *t, size_t sz)
{
    char *m = ptr;
    m += snprintf(ptr, sz, "(%02d) %c.%c %06x:%04x  ", t->start_cycle, kkttr_x[t->kind], t->sz == 1 ? '1' : '2', t->addr_bus, t->data_bus);
    return m - ptr;
}

template<M68x_kinds cpukind>
static void pprint_transactions_x(m68x_test_transactions *ts, m68x_test_transactions *mts, m68x_test_struct<cpukind> *test)
{
    char buf[500];
    printf("\n---Transactions: %d, %d, %d", test->had_group0 != -1, test->had_group1 != -1, test->had_group2 != -1);
    i32 tsi = 0, mtsi = 0;
    while (1) {
        transaction_x *t1 = nullptr, *t2 = nullptr;
        for (i32 i = tsi; i < static_cast<i32>(ts->num_transactions); i++) {
            transaction_x *t = &ts->items[i];
            if ((t->kind == tk_x_write) || (t->kind == tk_x_read) || (t->kind == tk_x_read_addr_error) || (t->kind == tk_x_write_addr_error)) {
                t1 = t; tsi = i+1; break;
            }
        }
        for (i32 i = mtsi; i < static_cast<i32>(mts->num_transactions); i++) {
            transaction_x *t = &mts->items[i];
            if ((t->kind == tk_x_write) || (t->kind == tk_x_read) || (t->kind == tk_x_read_addr_error) || (t->kind == tk_x_write_addr_error)) {
                t2 = t; mtsi = i+1; break;
            }
        }
        char *ptr = buf;
        memset(ptr, 0, 500);
        if ((t1 != nullptr) && (t2 != nullptr)) {
            if (t1->data_bus != t2->data_bus) ptr += snprintf(ptr, 500-(ptr-buf), "!");
            else ptr += snprintf(ptr, 500-(ptr-buf), " ");
            if (t1->addr_bus != t2->addr_bus) ptr += snprintf(ptr, 500-(ptr-buf), "-");
            else ptr += snprintf(ptr, 500-(ptr-buf), " ");
            if (t1->start_cycle != t2->start_cycle) ptr += snprintf(ptr, 500-(ptr-buf), "*");
            else ptr += snprintf(ptr, 500-(ptr-buf), " ");
            if (t1->fc != t2->fc) ptr += snprintf(ptr, 500-(ptr-buf), "F");
            else ptr += snprintf(ptr, 500-(ptr-buf), " ");
        } else {
            ptr += snprintf(ptr, 500-(ptr-buf), "    ");
        }
        if (t1 == nullptr) ptr += snprintf(ptr, 500-(ptr-buf), "                       ");
        else ptr += dopppt_x(ptr, t1, 500-(ptr-buf));
        if (t2 != nullptr) ptr += dopppt_x(ptr, t2, 500-(ptr-buf));
        printf("\n%s", buf);
        if ((t1 == nullptr) && (t2 == nullptr)) break;
    }
}

template<M68x_kinds cpukind>
static u32 do_test_x(m68x_test_struct<cpukind> *ts, const char *file, const char *fname, bool check_cycles = true, bool stop_on_first_fail = true)
{
    g_check_cycles_x = check_cycles;
    g_quiet_fail_x = !stop_on_first_fail;
    memset(tmem_x, 0, 0x1000000);
    FILE *f = fopen(file, "rb");
    if (f == nullptr) {
        printf("\nBAD FILE! %s", file);
        return 0;
    }
    if (!filebuf_x) filebuf_x = static_cast<char *>(malloc(FILE_BUF_SIZE_X));
    fseek(f, 0, SEEK_END);
    u32 len = ftell(f);
    if (len > FILE_BUF_SIZE_X) {
        printf("\nFILE TOO BIG! %s", file);
        fclose(f);
        return 0;
    }
    fseek(f, 0, SEEK_SET);
    fread(filebuf_x, 1, len, f);
    fclose(f);

    u8 *ptr = reinterpret_cast<u8*>(filebuf_x);
    u32 v = R32;
    assert(v == 0x1A3F5D71);
    u32 num_tests = R32;
    const char *only_index_s = getenv("JOC_M68X_ONLY_INDEX");
    const i32 only_index = only_index_s ? atoi(only_index_s) : -1;
    if (only_index >= 0) g_quiet_fail_x = false;

    bool any_failed = false;
    for (u32 i = 0; i < num_tests; i++) {
        if (dbg.do_debug) printf("\nSubtest %d (%s)", i, fname);
        if (i > 0) scrub_test_footprint_x(ts->test);
        ptr = decode_test_x(ptr, &ts->test);
        {
            const char *find_op_s = getenv("JOC_M68X_FIND_OPCODE");
            if (find_op_s && static_cast<u32>(strtol(find_op_s, nullptr, 16)) == static_cast<u32>(ts->test.initial.prefetch[0]))
                printf("\nFOUND opcode %04x at index %u in %s", ts->test.initial.prefetch[0], i, fname);
        }
        if (only_index >= 0 && i != static_cast<u32>(only_index)) continue;

        copy_state_to_cpu_x(ts->cpu, ts->test.initial);
        for (u32 r = 0; r < ts->test.final.num_RAM; r++)
            w16_x(ts->test.final.RAM_pairs[r].addr, 0);
        copy_state_to_RAM_x(&ts->test.initial);
        ts->cpu.in_group0 = ts->cpu.in_group12 = ts->cpu.halted = 0;
        ts->cpu.begin_instruction();
        ts->test.failed = 0;
        ts->test.failed_w = 0;
        ts->trace_cycles = 0;
        ts->cpu.testing = 1;
        ts->my_transactions.num_transactions = 0;
        ts->had_group0 = ts->had_group1 = ts->had_group2 = -1;
        if (dbg.do_debug) printf("\nNUM CYCLES %d", ts->test.num_cycles);
        fflush(stdout);

        for (u32 j = 0; j < 400; j++) {
            cycle_cpu_x(*ts);
            if (j == 0) {
                ts->cpu.ins_decoded = 0;
            } else {
                if (ts->cpu.ins_decoded) break;
                if (ts->cpu.halted) break;
            }
            if (ts->cpu.in_group0 && (ts->had_group0 == -1))
                ts->had_group0 = static_cast<i64>(ts->trace_cycles);
            if (ts->cpu.in_group12 && (ts->had_group2 == -1))
                ts->had_group2 = static_cast<i64>(ts->trace_cycles);
        }

        for (u32 j = 0; j < ts->test.transactions.num_transactions; j++) {
            transaction_x *t = &ts->test.transactions.items[j];
            if (((t->kind == tk_x_read) || (t->kind == tk_x_write)) && (t->visited == 0)) {
                if (!g_quiet_fail_x) {
                    printf("\nWARNING UNVISITED TRANSACTION sz:%c rw:%c addr:%06x val:%08x cyc:%d",
                           t->sz == 1 ? 'b' : 'w', t->kind == tk_x_write ? 'W' : 'R',
                           t->addr_bus, t->data_bus, t->start_cycle);
                }
                ts->test.failed = 4;
            }
        }

        if (only_index >= 0 && getenv("JOC_M68X_FORCE_DUMP")) {
            pprint_transactions_x(&ts->test.transactions, &ts->my_transactions, ts);
            printf("\nFORCE_DUMP done (failed=%d halted=%d g0=%lld g2=%lld PC=%08x IR=%04x)\n",
                   ts->test.failed, ts->cpu.halted, (long long)ts->had_group0, (long long)ts->had_group2,
                   ts->cpu.regs.PC, ts->cpu.regs.IR);
            printf("TEST0: pc=%08x pf0=%04x pf1=%04x sr=%04x ntx=%d finalpc=%08x\n",
                   ts->test.initial.pc, ts->test.initial.prefetch[0], ts->test.initial.prefetch[1],
                   ts->test.initial.sr, ts->test.transactions.num_transactions, ts->test.final.pc);
            return 0;
        }
        if (check_cycles && !getenv("JOC_M68X_NOCYC") && (ts->trace_cycles != ts->test.num_cycles)) {
            ts->test.failed = 9;
            if (!g_quiet_fail_x) printf("\nCYCLES MISMATCH. theirs:%d   mine:%lld op:%04x ext:%04x", ts->test.num_cycles, (long long)ts->trace_cycles, ts->test.initial.prefetch[0], ts->test.initial.prefetch[1]);
        }

        if ((!compare_state_to_cpu_x(ts, &ts->test.final, &ts->test.initial)) || (!compare_state_to_ram_x(ts)) || ts->test.failed) {
            // When tolerating failures (stop_on_first_fail=false), suppress the verbose
            // per-failure dump -- most opcodes aren't implemented yet, so this would be
            // thousands of lines of noise per chunk. Just tally and move on.
            if (!stop_on_first_fail && only_index < 0) {
                uop_skipped_x++;
                any_failed = true;
                g_fail_histogram_x[static_cast<u16>(ts->test.initial.prefetch[0])]++;
                note_fail_file_x(g_fail_file_x, static_cast<u16>(ts->test.initial.prefetch[0]), fname);
                const u32 fail_code = ts->test.failed ? ts->test.failed : 255;
                const u32 bucket = (static_cast<u32>(ts->cpu.ins->family) << 24) |
                                   (static_cast<u32>(ts->cpu.ins->operand_mode) << 16) |
                                   (static_cast<u32>(ts->cpu.ins->ea[0].kind) << 8) |
                                   (fail_code & 0xFF);
                g_fail_bucket_histogram_x[bucket]++;
                note_fail_file_x(g_fail_bucket_file_x, bucket, fname);
                if (ts->cpu.ins->family == M68x::FAM_NOINS)
                    g_noins_histogram_x[static_cast<u16>(ts->test.initial.prefetch[0])]++;
                bool expects_exception = false;
                {
                    for (u32 ti = 0; ti < ts->test.transactions.num_transactions; ti++) {
                        if (ts->test.transactions.items[ti].addr_bus < 0x400) { expects_exception = true; break; }
                    }
                    if (expects_exception) g_fail_exc_x++;
                    else {
                        g_fail_nonexc_x++;
                        g_fail_nonexc_histogram_x[static_cast<u16>(ts->test.initial.prefetch[0])]++;
                    }
                }
                if (getenv("JOC_M68X_DUMP_FAM") && atoi(getenv("JOC_M68X_DUMP_FAM")) == static_cast<int>(ts->cpu.ins->family))
                    printf("\nFAMDUMP file=%s index=%u opcode=%04x ext=%04x fail=%u exc=%d", fname, i, ts->test.initial.prefetch[0], ts->test.initial.prefetch[1], fail_code, expects_exception ? 1 : 0);
                continue;
            }
            pprint_transactions_x(&ts->test.transactions, &ts->my_transactions, ts);
            pprint_SR_x(ts->cpu.regs.SR.u, ts->test.initial.sr, ts->test.final.sr, ts->cpu.regs.PC);
            pprint_state_x(&ts->test.initial, "initial");
            pprint_state_x(&ts->test.final, "final");
            printf("\nTest result for test %d: failed %d", i, ts->test.failed);
            if (ts->test.failed == 0) {
                printf("\nCSTATE: %d", compare_state_to_cpu_x(ts, &ts->test.final, &ts->test.initial));
                printf("\nCRAM: %d", compare_state_to_ram_x(ts));
            }
            return 0;
        }
        uop_passed_x++;
    }
    if (any_failed) return 0;

    return 1;
}

// ---- speed_68000 validation (M68K_SPEED_MODE_DESIGN.md section 8) ----
// Reuses every decode/compare helper above unchanged (they only ever read ts->cpu.regs/state,
// never care HOW that state was reached) -- only the per-step driving loop and the bus glue
// differ from do_test_x/cycle_cpu_x above.

template<M68x_kinds cpukind>
static u16 speed_read16_x(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u32 *out_wait) {
    auto &ts = *static_cast<m68x_test_struct<cpukind> *>(ptr);
    *out_wait = 0;
    return static_cast<u16>(do_test_read_x(ts, addr, uds, lds, fc));
}

template<M68x_kinds cpukind>
static void speed_write16_x(void *ptr, u32 addr, u8 fc, u8 uds, u8 lds, u16 data, u32 *out_wait) {
    auto &ts = *static_cast<m68x_test_struct<cpukind> *>(ptr);
    *out_wait = 0;
    do_test_write_x(ts, addr, uds, lds, data, fc);
}

template<M68x_kinds cpukind>
static u32 do_test_speed_x(m68x_test_struct<cpukind> *ts, const char *file, const char *fname, bool check_cycles = true, bool stop_on_first_fail = true)
{
    g_check_cycles_x = check_cycles;
    g_quiet_fail_x = !stop_on_first_fail;
    memset(tmem_x, 0, 0x1000000);
    FILE *f = fopen(file, "rb");
    if (f == nullptr) {
        printf("\nBAD FILE! %s", file);
        return 0;
    }
    if (!filebuf_x) filebuf_x = static_cast<char *>(malloc(FILE_BUF_SIZE_X));
    fseek(f, 0, SEEK_END);
    u32 len = ftell(f);
    if (len > FILE_BUF_SIZE_X) {
        printf("\nFILE TOO BIG! %s", file);
        fclose(f);
        return 0;
    }
    fseek(f, 0, SEEK_SET);
    fread(filebuf_x, 1, len, f);
    fclose(f);

    u8 *ptr = reinterpret_cast<u8*>(filebuf_x);
    u32 v = R32;
    assert(v == 0x1A3F5D71);
    u32 num_tests = R32;
    const char *only_index_s = getenv("JOC_M68X_ONLY_INDEX");
    const i32 only_index = only_index_s ? atoi(only_index_s) : -1;
    if (only_index >= 0) g_quiet_fail_x = false;

    bool any_failed = false;
    for (u32 i = 0; i < num_tests; i++) {
        if (dbg.do_debug) printf("\nSubtest %d (%s)", i, fname);
        if (i > 0) scrub_test_footprint_x(ts->test);
        ptr = decode_test_x(ptr, &ts->test);
        {
            const char *find_op_s = getenv("JOC_M68X_FIND_OPCODE");
            if (find_op_s && static_cast<u32>(strtol(find_op_s, nullptr, 16)) == static_cast<u32>(ts->test.initial.prefetch[0]))
                printf("\nFOUND opcode %04x at index %u in %s", ts->test.initial.prefetch[0], i, fname);
        }
        if (only_index >= 0 && i != static_cast<u32>(only_index)) continue;

        copy_state_to_cpu_x(ts->cpu, ts->test.initial);
        for (u32 r = 0; r < ts->test.final.num_RAM; r++)
            w16_x(ts->test.final.RAM_pairs[r].addr, 0);
        copy_state_to_RAM_x(&ts->test.initial);
        ts->cpu.in_group0 = ts->cpu.in_group12 = ts->cpu.halted = 0;
        ts->cpu.begin_instruction();
        ts->test.failed = 0;
        ts->test.failed_w = 0;
        ts->trace_cycles = 0;
        ts->cpu.testing = 1;
        ts->my_transactions.num_transactions = 0;
        ts->had_group0 = ts->had_group1 = ts->had_group2 = -1;
        if (dbg.do_debug) printf("\nNUM CYCLES %d", ts->test.num_cycles);
        fflush(stdout);

        // Mirrors do_test_x's loop shape exactly (same in_group0/12 mid-stream polling --
        // decode_uops() clears both flags as the FIRST thing it does when the exception
        // handler's first instruction is decoded, before ins_decoded is set, so they can't be
        // read after the fact; must be sampled every step like cycle_stepped does). Bound must
        // match do_test_x's 160, NOT a smaller value: step_one_uop_speed collapses multi-cycle
        // waits into single calls, so it typically needs far fewer iterations, but "typically
        // fewer" is not "always fewer by enough" -- a long exception sequence with only one
        // small collapsed wait (e.g. BSR-to-odd-address triggering a group-0 frame) can still
        // need within a handful of do_test_x's bound, so a tighter guard here truncates the
        // last uop(s) of legitimate instructions, silently undercounting the cycle total. This
        // is a safety net for a genuine decode/uop-table bug, not a real per-instruction limit.
        ts->cpu.ins_decoded = 0;
        for (u32 j = 0; j < 400; j++) {
            // trace_cycles is bound to the CPU's trace.cycles (setup_tracing), which the speed
            // executor advances per-uop -- so the bus callback sees the right start_cycle and the
            // total below matches num_cycles. Don't add the return value here too (double-count).
            ts->cpu.template step_one_uop_speed<true>();
            if (j == 0) {
                ts->cpu.ins_decoded = 0;
            } else {
                if (ts->cpu.ins_decoded) break;
                if (ts->cpu.halted) break;
            }
            if (ts->cpu.in_group0 && (ts->had_group0 == -1))
                ts->had_group0 = static_cast<i64>(ts->trace_cycles);
            if (ts->cpu.in_group12 && (ts->had_group2 == -1))
                ts->had_group2 = static_cast<i64>(ts->trace_cycles);
        }

        for (u32 j = 0; j < ts->test.transactions.num_transactions; j++) {
            transaction_x *t = &ts->test.transactions.items[j];
            if (((t->kind == tk_x_read) || (t->kind == tk_x_write)) && (t->visited == 0)) {
                if (!g_quiet_fail_x) {
                    printf("\nWARNING UNVISITED TRANSACTION sz:%c rw:%c addr:%06x val:%08x cyc:%d",
                           t->sz == 1 ? 'b' : 'w', t->kind == tk_x_write ? 'W' : 'R',
                           t->addr_bus, t->data_bus, t->start_cycle);
                }
                ts->test.failed = 4;
            }
        }

        if (only_index >= 0 && getenv("JOC_M68X_FORCE_DUMP")) {
            pprint_transactions_x(&ts->test.transactions, &ts->my_transactions, ts);
            printf("\nFORCE_DUMP done (failed=%d halted=%d g0=%lld g2=%lld PC=%08x IR=%04x)\n",
                   ts->test.failed, ts->cpu.halted, (long long)ts->had_group0, (long long)ts->had_group2,
                   ts->cpu.regs.PC, ts->cpu.regs.IR);
            printf("TEST0: pc=%08x pf0=%04x pf1=%04x sr=%04x ntx=%d finalpc=%08x\n",
                   ts->test.initial.pc, ts->test.initial.prefetch[0], ts->test.initial.prefetch[1],
                   ts->test.initial.sr, ts->test.transactions.num_transactions, ts->test.final.pc);
            return 0;
        }
        if (check_cycles && !getenv("JOC_M68X_NOCYC") && (ts->trace_cycles != ts->test.num_cycles)) {
            ts->test.failed = 9;
            if (!g_quiet_fail_x) printf("\nCYCLES MISMATCH. theirs:%d   mine:%lld op:%04x ext:%04x", ts->test.num_cycles, (long long)ts->trace_cycles, ts->test.initial.prefetch[0], ts->test.initial.prefetch[1]);
        }

        if ((!compare_state_to_cpu_x(ts, &ts->test.final, &ts->test.initial)) || (!compare_state_to_ram_x(ts)) || ts->test.failed) {
            if (!stop_on_first_fail && only_index < 0) {
                uop_skipped_x++;
                any_failed = true;
                g_fail_histogram_x[static_cast<u16>(ts->test.initial.prefetch[0])]++;
                note_fail_file_x(g_fail_file_x, static_cast<u16>(ts->test.initial.prefetch[0]), fname);
                const u32 fail_code = ts->test.failed ? ts->test.failed : 255;
                const u32 bucket = (static_cast<u32>(ts->cpu.ins->family) << 24) |
                                   (static_cast<u32>(ts->cpu.ins->operand_mode) << 16) |
                                   (static_cast<u32>(ts->cpu.ins->ea[0].kind) << 8) |
                                   (fail_code & 0xFF);
                g_fail_bucket_histogram_x[bucket]++;
                note_fail_file_x(g_fail_bucket_file_x, bucket, fname);
                if (ts->cpu.ins->family == M68x::FAM_NOINS)
                    g_noins_histogram_x[static_cast<u16>(ts->test.initial.prefetch[0])]++;
                bool expects_exception = false;
                {
                    for (u32 ti = 0; ti < ts->test.transactions.num_transactions; ti++) {
                        if (ts->test.transactions.items[ti].addr_bus < 0x400) { expects_exception = true; break; }
                    }
                    if (expects_exception) g_fail_exc_x++;
                    else {
                        g_fail_nonexc_x++;
                        g_fail_nonexc_histogram_x[static_cast<u16>(ts->test.initial.prefetch[0])]++;
                    }
                }
                if (getenv("JOC_M68X_DUMP_FAM") && atoi(getenv("JOC_M68X_DUMP_FAM")) == static_cast<int>(ts->cpu.ins->family))
                    printf("\nFAMDUMP file=%s index=%u opcode=%04x ext=%04x fail=%u exc=%d", fname, i, ts->test.initial.prefetch[0], ts->test.initial.prefetch[1], fail_code, expects_exception ? 1 : 0);
                continue;
            }
            pprint_transactions_x(&ts->test.transactions, &ts->my_transactions, ts);
            pprint_SR_x(ts->cpu.regs.SR.u, ts->test.initial.sr, ts->test.final.sr, ts->cpu.regs.PC);
            pprint_state_x(&ts->test.initial, "initial");
            pprint_state_x(&ts->test.final, "final");
            printf("\nTest result for test %d: failed %d", i, ts->test.failed);
            if (ts->test.failed == 0) {
                printf("\nCSTATE: %d", compare_state_to_cpu_x(ts, &ts->test.final, &ts->test.initial));
                printf("\nCRAM: %d", compare_state_to_ram_x(ts));
            }
            return 0;
        }
        uop_passed_x++;
    }
    if (any_failed) return 0;

    return 1;
}

void test_m680x0_speed()
{
    jsm_debug_read_trace rt;
    rt.read_trace_m68k = &do_test_read_trace_x;

    m68x_test_struct<M68K_M68000> ts{};
    rt.ptr = static_cast<void *>(&ts);

    ts.cpu.setup_tracing(&rt, &ts.trace_cycles);
    ts.cpu.set_speed_mode(static_cast<void *>(&ts), &speed_read16_x<M68K_M68000>, &speed_read16_x<M68K_M68000>,
                          &speed_write16_x<M68K_M68000>, &speed_write16_x<M68K_M68000>);
    dbg_init();
    dbg_disable_trace();

    dbg.traces.m68000.instruction = 1;
    dbg.traces.m68000.mem = 1;

    char PATH[500];
    construct_cpu_test_path(PATH, "m68000_json", "", sizeof(PATH));

    char mfp[500][500];
    char mfn[500][500];
    int num_files = 0;

#if defined(_MSC_VER)
    WIN32_FIND_DATAA findFileData;
    HANDLE hFind;
    char searchPath[600];
    snprintf(searchPath, sizeof(searchPath), "%s\\*.json.bin", PATH);
    hFind = FindFirstFileA(searchPath, &findFileData);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            snprintf(mfp[num_files], sizeof(mfp[num_files]), "%s\\%s", PATH, findFileData.cFileName);
            snprintf(mfn[num_files], sizeof(mfn[num_files]), "%s", findFileData.cFileName);
            num_files++;
        } while (FindNextFileA(hFind, &findFileData) != 0);
        FindClose(hFind);
    } else {
        printf("\nCouldn't open the directory");
        return;
    }
#else
    DIR *dp;
    dirent *ep;
    dp = opendir(PATH);
    if (dp != nullptr) {
        while ((ep = readdir(dp)) != nullptr) {
            if (strstr(ep->d_name, ".json.bin") != nullptr) {
                snprintf(mfp[num_files], 500, "%s/%s", PATH, ep->d_name);
                snprintf(mfn[num_files], 500, "%s", ep->d_name);
                num_files++;
            }
        }
        closedir(dp);
    } else {
        printf("\nCouldn't open the directory");
        return;
    }
#endif

    printf("\nFound %d tests (speed_68000)!", num_files);
    tmem_x = static_cast<u8 *>(malloc(0x1000000));

    u32 completed_tests = 0;
    u32 skipped_files = 0;
    const char *only_file_dbg = getenv("JOC_M68X_ONLY_FILE");
    for (u32 i = 0; i < static_cast<u32>(num_files); i++) {
        if (only_file_dbg && strcmp(mfn[i], only_file_dbg) != 0) continue;
        u32 skip = 0;
        for (u32 j = 0; j < TEST_SKIPS_NUM; j++) {
            if (strcmp(mfn[i], test_skips_x[j]) == 0) { skip = 1; break; }
        }
        if (skip) {
            printf("\nSkipping test %s", mfn[i]);
            skipped_files++;
            continue;
        }
        printf("\nDoing test %s", mfn[i]);
        if (!do_test_speed_x(&ts, mfp[i], mfn[i])) break;
        completed_tests++;
    }
    dbg_flush();
    printf("\n\nspeed_68000: Completed %d of %d tests successfully! %d skips", completed_tests, num_files - skipped_files, skipped_files);
    free(tmem_x);
    tmem_x = nullptr;
}

void test_m680x0()
{
    jsm_debug_read_trace rt;
    rt.read_trace_m68k = &do_test_read_trace_x;

    m68x_test_struct<M68K_M68000> ts{};
    rt.ptr = static_cast<void *>(&ts);

    ts.cpu.setup_tracing(&rt, &ts.trace_cycles);
    dbg_init();
    dbg_disable_trace();

    dbg.traces.m68000.instruction = 1;
    dbg.traces.m68000.mem = 1;

    char PATH[500];
    construct_cpu_test_path(PATH, "m68000_json", "", sizeof(PATH));

    char mfp[500][500];
    char mfn[500][500];
    int num_files = 0;

#if defined(_MSC_VER)
    WIN32_FIND_DATAA findFileData;
    HANDLE hFind;
    char searchPath[600];
    snprintf(searchPath, sizeof(searchPath), "%s\\*.json.bin", PATH);
    hFind = FindFirstFileA(searchPath, &findFileData);
    if (hFind != INVALID_HANDLE_VALUE) {
        do {
            snprintf(mfp[num_files], sizeof(mfp[num_files]), "%s\\%s", PATH, findFileData.cFileName);
            snprintf(mfn[num_files], sizeof(mfn[num_files]), "%s", findFileData.cFileName);
            num_files++;
        } while (FindNextFileA(hFind, &findFileData) != 0);
        FindClose(hFind);
    } else {
        printf("\nCouldn't open the directory");
        return;
    }
#else
    DIR *dp;
    dirent *ep;
    dp = opendir(PATH);
    if (dp != nullptr) {
        while ((ep = readdir(dp)) != nullptr) {
            if (strstr(ep->d_name, ".json.bin") != nullptr) {
                snprintf(mfp[num_files], 500, "%s/%s", PATH, ep->d_name);
                snprintf(mfn[num_files], 500, "%s", ep->d_name);
                num_files++;
            }
        }
        closedir(dp);
    } else {
        printf("\nCouldn't open the directory");
        return;
    }
#endif

    printf("\nFound %d tests!", num_files);
    tmem_x = static_cast<u8 *>(malloc(0x1000000));

    u32 completed_tests = 0;
    u32 skipped_files = 0;
    const char *only_file_dbg = getenv("JOC_M68X_ONLY_FILE");
    for (u32 i = 0; i < static_cast<u32>(num_files); i++) {
        if (only_file_dbg && strcmp(mfn[i], only_file_dbg) != 0) continue;
        u32 skip = 0;
        for (u32 j = 0; j < TEST_SKIPS_NUM; j++) {
            if (strcmp(mfn[i], test_skips_x[j]) == 0) { skip = 1; break; }
        }
        if (skip) {
            printf("\nSkipping test %s", mfn[i]);
            skipped_files++;
            continue;
        }
        printf("\nDoing test %s", mfn[i]);
        if (!do_test_x(&ts, mfp[i], mfn[i])) break;
        completed_tests++;
    }
    dbg_flush();
    printf("\n\nCompleted %d of %d tests successfully! %d skips", completed_tests, num_files - skipped_files, skipped_files);
    printf("\n(uop core: %llu subtests passed, %llu skipped as not-yet-implemented opcodes)", (unsigned long long)uop_passed_x, (unsigned long long)uop_skipped_x);
    free(tmem_x);
    tmem_x = nullptr;
}

// ---- 68010/020/040 validation: STRICT mode ----
// Opt-in (JOC_M68X_STRICT env var) hard-pass/fail counterpart to test_m68x_generation()'s own
// WIP-tolerant default below -- same corpus, same driving loop (do_test_speed_x), but with
// check_cycles=true and stop_on_first_fail=true on every chunk (matching test_m680x0()'s own
// mature-68000-core discipline: one non-matching subtest -- transactions, cycle count, register
// state, OR RAM state -- fails the whole run, immediately, with a real process exit code a CI
// script can check). No histograms/tallying here -- those are diagnostic-only (see
// test_m68x_generation() below); this mode answers exactly one question, "is this generation
// 100% clean end to end," not "how close is it." To keep CI honest, STRICT rejects
// JOC_M68X_ONLY_FILE/JOC_M68X_ONLY_INDEX unless JOC_M68X_STRICT_ALLOW_FILTERS is also set;
// that opt-in is for local one-chunk rechecks only, never a full-generation gate.
template<M68x_kinds cpukind>
static bool test_m68x_generation_strict(const char *json_dir, const char *label)
{
    jsm_debug_read_trace rt;
    rt.read_trace_m68k = &do_test_read_trace_x;

    m68x_test_struct<cpukind> ts{};
    rt.ptr = static_cast<void *>(&ts);

    ts.cpu.setup_tracing(&rt, &ts.trace_cycles);
    ts.cpu.set_speed_mode(static_cast<void *>(&ts), &speed_read16_x<cpukind>, &speed_read16_x<cpukind>,
                          &speed_write16_x<cpukind>, &speed_write16_x<cpukind>);
    dbg_init();
    dbg_disable_trace();

    dbg.traces.m68000.instruction = 1;
    dbg.traces.m68000.mem = 1;

    char PATH[500];
    construct_cpu_test_path(PATH, json_dir, "", sizeof(PATH));

    char mfp[500][500];
    char mfn[500][500];
    int num_files = 0;

    DIR *dp = opendir(PATH);
    if (dp != nullptr) {
        dirent *ep;
        while ((ep = readdir(dp)) != nullptr) {
            if (strstr(ep->d_name, ".bin") != nullptr) {
                snprintf(mfp[num_files], 500, "%s/%s", PATH, ep->d_name);
                snprintf(mfn[num_files], 500, "%s", ep->d_name);
                num_files++;
            }
        }
        closedir(dp);
    } else {
        printf("\nSTRICT %s: couldn't open directory %s", label, PATH);
        return false;
    }

    const char *only_file = getenv("JOC_M68X_ONLY_FILE");
    const char *only_index = getenv("JOC_M68X_ONLY_INDEX");
    const bool filtered_strict = only_file || only_index;
    if (filtered_strict && !getenv("JOC_M68X_STRICT_ALLOW_FILTERS")) {
        printf("\nSTRICT %s: FAIL -- refusing filtered strict run; unset JOC_M68X_ONLY_FILE/JOC_M68X_ONLY_INDEX or set JOC_M68X_STRICT_ALLOW_FILTERS for local debugging", label);
        return false;
    }

    printf("\nSTRICT %s: found %d chunks", label, num_files);
    tmem_x = static_cast<u8 *>(malloc(0x1000000));

    bool all_passed = true;
    u32 chunks_checked = 0;
    for (u32 i = 0; i < static_cast<u32>(num_files) && all_passed; i++) {
        if (only_file && strcmp(mfn[i], only_file) != 0) continue;
        chunks_checked++;
        if (!do_test_speed_x(&ts, mfp[i], mfn[i], true, true)) {
            printf("\nSTRICT %s: FAIL -- chunk %s did not pass 100%% (transactions/cycles/registers/RAM all required)", label, mfn[i]);
            all_passed = false;
        }
    }
    free(tmem_x);
    tmem_x = nullptr;

    if (chunks_checked == 0) {
        printf("\nSTRICT %s: FAIL -- no chunks were checked", label);
        all_passed = false;
    }

    if (all_passed) {
        printf("\nSTRICT %s: PASS -- %u/%u chunks, every subtest matched on transactions, cycles, registers, and RAM",
               label, chunks_checked, chunks_checked);
    }
    return all_passed;
}

// ---- 68010/020/040 validation, WIP-tolerant (diagnostic, default) ----
// Unlike test_m680x0() (which hard-stops at the first failing chunk -- the 68000 core is
// mature and expected to pass every chunk), these generations only implement a growing
// subset of their new opcodes so far. A chunk mixes ~2000 tests across 256 opcodes, so most
// chunks will legitimately fail until the ISA is more complete -- this tallies pass/fail
// per INDIVIDUAL SUBTEST (not just per chunk, which is all-or-nothing -- always 0 until
// 100% done) so incremental opcode work shows up as an incremental percentage.
// The corpus carries REAL oracle cycle totals (m68k_execute's return) and the core charges
// the oracle's tables under table_timing, so check_cycles is unconditionally ON: every
// subtest enforces total-cycle exactness.
// See test_m68x_generation_strict() above for the hard pass/fail counterpart
// (JOC_M68X_STRICT env var), which this dispatches to before running any of the code below.
template<M68x_kinds cpukind>
static void test_m68x_generation(const char *json_dir, const char *label)
{
    const char *only_label = getenv("JOC_M68X_ONLY_LABEL");
    if (only_label && strcmp(label, only_label) != 0) return;

    if (getenv("JOC_M68X_STRICT")) {
        if (!test_m68x_generation_strict<cpukind>(json_dir, label)) exit(1);
        return;
    }

    jsm_debug_read_trace rt;
    rt.read_trace_m68k = &do_test_read_trace_x;
    g_fail_histogram_x.clear();
    g_fail_bucket_histogram_x.clear();
    g_noins_histogram_x.clear();
    g_fail_exc_x = 0;
    g_fail_nonexc_x = 0;
    g_fail_nonexc_histogram_x.clear();
    g_fail_file_x.clear();
    g_fail_bucket_file_x.clear();

    m68x_test_struct<cpukind> ts{};
    rt.ptr = static_cast<void *>(&ts);

    ts.cpu.setup_tracing(&rt, &ts.trace_cycles);
    ts.cpu.set_speed_mode(static_cast<void *>(&ts), &speed_read16_x<cpukind>, &speed_read16_x<cpukind>,
                          &speed_write16_x<cpukind>, &speed_write16_x<cpukind>);
    dbg_init();
    dbg_disable_trace();

    dbg.traces.m68000.instruction = 1;
    dbg.traces.m68000.mem = 1;

    char PATH[500];
    construct_cpu_test_path(PATH, json_dir, "", sizeof(PATH));

    char mfp[500][500];
    char mfn[500][500];
    int num_files = 0;

    DIR *dp = opendir(PATH);
    if (dp != nullptr) {
        dirent *ep;
        while ((ep = readdir(dp)) != nullptr) {
            if (strstr(ep->d_name, ".bin") != nullptr) {
                snprintf(mfp[num_files], 500, "%s/%s", PATH, ep->d_name);
                snprintf(mfn[num_files], 500, "%s", ep->d_name);
                num_files++;
            }
        }
        closedir(dp);
    } else {
        printf("\nCouldn't open the directory %s", PATH);
        return;
    }

    printf("\nFound %d chunks (%s)!", num_files, label);
    tmem_x = static_cast<u8 *>(malloc(0x1000000));

    u64 passed_before = uop_passed_x;
    u64 skipped_before = uop_skipped_x;
    u32 passed_chunks = 0;
    const char *only_file = getenv("JOC_M68X_ONLY_FILE");
    for (u32 i = 0; i < static_cast<u32>(num_files); i++) {
        if (only_file && strcmp(mfn[i], only_file) != 0) continue;
        if (do_test_speed_x(&ts, mfp[i], mfn[i], true, false)) passed_chunks++;
    }
    dbg_flush();
    u64 passed = uop_passed_x - passed_before;
    u64 skipped = uop_skipped_x - skipped_before;
    u64 total = passed + skipped;
    printf("\n\n%s: %d of %d chunks passed in full", label, passed_chunks, num_files);
    printf("\n%s: %llu of %llu individual subtests passed (%.2f%%)", label,
           static_cast<unsigned long long>(passed), static_cast<unsigned long long>(total),
           total ? (100.0 * static_cast<double>(passed) / static_cast<double>(total)) : 0.0);
    {
        std::vector<std::pair<u16, u32>> sorted_fails(g_fail_histogram_x.begin(), g_fail_histogram_x.end());
        std::sort(sorted_fails.begin(), sorted_fails.end(), [](auto &a, auto &b) { return a.second > b.second; });
        printf("\n%s: %zu distinct failing opcodes, %llu total failing subtests", label,
               sorted_fails.size(), static_cast<unsigned long long>(skipped));
        printf("\n%s: all failing opcodes:", label);
        for (size_t i = 0; i < sorted_fails.size(); i++)
            printf("\n  %04x: %u fails  [%s]", sorted_fails[i].first, sorted_fails[i].second,
                   g_fail_file_x[sorted_fails[i].first].c_str());
    }
    printf("\n%s: EXCEPTION-CLASS split: %llu failing subtests touch the vector table (<0x400) in the expected trace, %llu do NOT",
           label, static_cast<unsigned long long>(g_fail_exc_x), static_cast<unsigned long long>(g_fail_nonexc_x));
    {
        std::vector<std::pair<u16, u32>> sorted_nonexc(g_fail_nonexc_histogram_x.begin(), g_fail_nonexc_histogram_x.end());
        std::sort(sorted_nonexc.begin(), sorted_nonexc.end(), [](auto &a, auto &b) { return a.second > b.second; });
        printf("\n%s: %zu distinct NON-exception failing opcodes:", label, sorted_nonexc.size());
        for (size_t i = 0; i < sorted_nonexc.size(); i++)
            printf("\n  NONEXC %04x: %u fails  [%s]", sorted_nonexc[i].first, sorted_nonexc[i].second,
                   g_fail_file_x[sorted_nonexc[i].first].c_str());
    }
    {
        std::vector<std::pair<u32, u32>> sorted_buckets(g_fail_bucket_histogram_x.begin(), g_fail_bucket_histogram_x.end());
        std::sort(sorted_buckets.begin(), sorted_buckets.end(), [](auto &a, auto &b) { return a.second > b.second; });
        printf("\n%s: top failing decoded buckets:", label);
        for (size_t i = 0; i < sorted_buckets.size() && i < 40; i++) {
            const u32 bucket = sorted_buckets[i].first;
            const u32 family = (bucket >> 24) & 0xFF;
            const u32 mode = (bucket >> 16) & 0xFF;
            const u32 ea0 = (bucket >> 8) & 0xFF;
            const u32 fail_code = bucket & 0xFF;
            printf("\n  family=%u mode=%u ea0=%u fail=%u: %u fails  [%s]",
                   family, mode, ea0, fail_code, sorted_buckets[i].second,
                   g_fail_bucket_file_x[bucket].c_str());
        }
    }
    {
        std::vector<std::pair<u16, u32>> sorted_noins(g_noins_histogram_x.begin(), g_noins_histogram_x.end());
        std::sort(sorted_noins.begin(), sorted_noins.end(), [](auto &a, auto &b) { return a.second > b.second; });
        u64 noins_total = 0;
        for (auto &p : sorted_noins) noins_total += p.second;
        printf("\n%s: NOINS TOTAL: %zu distinct unimplemented opcodes, %llu failing subtests", label,
               sorted_noins.size(), static_cast<unsigned long long>(noins_total));
        printf("\n%s: top FAM_NOINS opcodes:", label);
        for (size_t i = 0; i < sorted_noins.size() && i < 400; i++)
            printf("\n  %04x: %u fails  [%s]", sorted_noins[i].first, sorted_noins[i].second,
                   g_fail_file_x[sorted_noins[i].first].c_str());
    }
    free(tmem_x);
    tmem_x = nullptr;
}

static const char *family_name_x(M68x::ins_family f) {
    using namespace M68x;
    switch (f) {
        case FAM_NOINS: return "NOINS";
        case FAM_ABCD: return "ABCD";
        case FAM_ADD: return "ADD";
        case FAM_ADDA: return "ADDA";
        case FAM_ADDI: return "ADDI";
        case FAM_ADDQ: return "ADDQ";
        case FAM_ADDQ_ar: return "ADDQ_ar";
        case FAM_ADDX: return "ADDX";
        case FAM_ALINE: return "ALINE";
        case FAM_AND: return "AND";
        case FAM_ANDI: return "ANDI";
        case FAM_ANDI_TO_CCR: return "ANDI_TO_CCR";
        case FAM_ANDI_TO_SR: return "ANDI_TO_SR";
        case FAM_ASL_dr_dr: return "ASL_dr_dr";
        case FAM_ASL_ea: return "ASL_ea";
        case FAM_ASL_qimm_dr: return "ASL_qimm_dr";
        case FAM_ASR_dr_dr: return "ASR_dr_dr";
        case FAM_ASR_ea: return "ASR_ea";
        case FAM_ASR_qimm_dr: return "ASR_qimm_dr";
        case FAM_BCC: return "BCC";
        case FAM_BCHG_dr_ea: return "BCHG_dr_ea";
        case FAM_BCHG_ea: return "BCHG_ea";
        case FAM_BCLR_dr_ea: return "BCLR_dr_ea";
        case FAM_BCLR_ea: return "BCLR_ea";
        case FAM_BRA: return "BRA";
        case FAM_BSET_dr_ea: return "BSET_dr_ea";
        case FAM_BSET_ea: return "BSET_ea";
        case FAM_BSR: return "BSR";
        case FAM_BTST_dr_ea: return "BTST_dr_ea";
        case FAM_BTST_ea: return "BTST_ea";
        case FAM_CHK: return "CHK";
        case FAM_CLR: return "CLR";
        case FAM_CMP: return "CMP";
        case FAM_CMPA: return "CMPA";
        case FAM_CMPI: return "CMPI";
        case FAM_CMPM: return "CMPM";
        case FAM_DBCC: return "DBCC";
        case FAM_DIVS: return "DIVS";
        case FAM_DIVU: return "DIVU";
        case FAM_EOR: return "EOR";
        case FAM_EORI: return "EORI";
        case FAM_EORI_TO_CCR: return "EORI_TO_CCR";
        case FAM_EORI_TO_SR: return "EORI_TO_SR";
        case FAM_EXG: return "EXG";
        case FAM_EXT: return "EXT";
        case FAM_FLINE: return "FLINE";
        case FAM_ILLEGAL: return "ILLEGAL";
        case FAM_JMP: return "JMP";
        case FAM_JSR: return "JSR";
        case FAM_LEA: return "LEA";
        case FAM_LINK: return "LINK";
        case FAM_LSL_dr_dr: return "LSL_dr_dr";
        case FAM_LSL_ea: return "LSL_ea";
        case FAM_LSL_qimm_dr: return "LSL_qimm_dr";
        case FAM_LSR_dr_dr: return "LSR_dr_dr";
        case FAM_LSR_ea: return "LSR_ea";
        case FAM_LSR_qimm_dr: return "LSR_qimm_dr";
        case FAM_MOVE: return "MOVE";
        case FAM_MOVEA: return "MOVEA";
        case FAM_MOVEM_TO_MEM: return "MOVEM_TO_MEM";
        case FAM_MOVEM_TO_REG: return "MOVEM_TO_REG";
        case FAM_MOVEP: return "MOVEP";
        case FAM_MOVEQ: return "MOVEQ";
        case FAM_MOVE_FROM_SR: return "MOVE_FROM_SR";
        case FAM_MOVE_FROM_USP: return "MOVE_FROM_USP";
        case FAM_MOVE_TO_CCR: return "MOVE_TO_CCR";
        case FAM_MOVE_TO_SR: return "MOVE_TO_SR";
        case FAM_MOVE_TO_USP: return "MOVE_TO_USP";
        case FAM_MULS: return "MULS";
        case FAM_MULU: return "MULU";
        case FAM_NBCD: return "NBCD";
        case FAM_NEG: return "NEG";
        case FAM_NEGX: return "NEGX";
        case FAM_NOP: return "NOP";
        case FAM_NOT: return "NOT";
        case FAM_OR: return "OR";
        case FAM_ORI: return "ORI";
        case FAM_ORI_TO_CCR: return "ORI_TO_CCR";
        case FAM_ORI_TO_SR: return "ORI_TO_SR";
        case FAM_PEA: return "PEA";
        case FAM_RESET: return "RESET";
        case FAM_ROL_dr_dr: return "ROL_dr_dr";
        case FAM_ROL_ea: return "ROL_ea";
        case FAM_ROL_qimm_dr: return "ROL_qimm_dr";
        case FAM_ROR_dr_dr: return "ROR_dr_dr";
        case FAM_ROR_ea: return "ROR_ea";
        case FAM_ROR_qimm_dr: return "ROR_qimm_dr";
        case FAM_ROXL_dr_dr: return "ROXL_dr_dr";
        case FAM_ROXL_ea: return "ROXL_ea";
        case FAM_ROXL_qimm_dr: return "ROXL_qimm_dr";
        case FAM_ROXR_dr_dr: return "ROXR_dr_dr";
        case FAM_ROXR_ea: return "ROXR_ea";
        case FAM_ROXR_qimm_dr: return "ROXR_qimm_dr";
        case FAM_RTE: return "RTE";
        case FAM_RTR: return "RTR";
        case FAM_RTS: return "RTS";
        case FAM_SBCD: return "SBCD";
        case FAM_SCC: return "SCC";
        case FAM_STOP: return "STOP";
        case FAM_SUB: return "SUB";
        case FAM_SUBA: return "SUBA";
        case FAM_SUBI: return "SUBI";
        case FAM_SUBQ: return "SUBQ";
        case FAM_SUBQ_ar: return "SUBQ_ar";
        case FAM_SUBX: return "SUBX";
        case FAM_SWAP: return "SWAP";
        case FAM_TAS: return "TAS";
        case FAM_TRAP: return "TRAP";
        case FAM_TRAPV: return "TRAPV";
        case FAM_TST: return "TST";
        case FAM_UNLK: return "UNLK";
        case FAM_RTD: return "RTD";
        case FAM_MOVEC: return "MOVEC";
        case FAM_MOVES: return "MOVES";
        case FAM_MOVE_FROM_CCR: return "MOVE_FROM_CCR";
        case FAM_EXTB_L: return "EXTB_L";
        case FAM_TRAPCC: return "TRAPCC";
        case FAM_MUL_L: return "MUL_L";
        case FAM_DIV_L: return "DIV_L";
        case FAM_BITFIELD: return "BITFIELD";
        case FAM_CAS: return "CAS";
        case FAM_PACK: return "PACK";
        case FAM_UNPK: return "UNPK";
        case FAM_CHK2CMP2: return "CHK2CMP2";
        case FAM_RTM: return "RTM";
        case FAM_CALLM: return "CALLM";
        case FAM_LINKL: return "LINKL";
        case FAM_CAS2: return "CAS2";
        case FAM_FPGEN: return "FPGEN";
        case FAM_MOVE16: return "MOVE16";
        case FAM_CACHE040: return "CACHE040";
        case FAM_FBCC: return "FBCC";
        case FAM_FSCC: return "FSCC";
        case FAM_FDBCC: return "FDBCC";
        case FAM_FTRAPCC: return "FTRAPCC";
        default: return "UNKNOWN";
    }
}

template<M68x_kinds cpukind>
static void dump_opcode_family_map_x(const char *label) {
    m68x_test_struct<cpukind> ts{};
    printf("\nFAMMAP_BEGIN %s", label);
    for (u32 opcode = 0; opcode < 65536; opcode++) {
        const M68x::ins_t &d = ts.cpu.decoded[opcode];
        // Emit NOINS too (not skipped) -- the corpus re-bucketing tool needs every legal
        // opcode mapped, including still-unimplemented ones, so their tests land in a
        // dedicated NOINS bucket instead of being silently dropped from the regrouped corpus.
        printf("\n%u,%s,%u", opcode, family_name_x(d.family), d.sz);
    }
    printf("\nFAMMAP_END\n");
}

// ---- Corpus coverage audit ----
// Answers "does the corpus actually exercise every instruction/EA-mode combination jocasta's own
// decode table implements for this generation" -- NOT by hand-parsing opcode bits, but by
// reusing jocasta's OWN decode table (ts.cpu.decoded[opcode], the exact same lookup
// dump_opcode_family_map_x already trusts) as ground truth on BOTH sides: once to enumerate
// every (family, ea0-kind, ea1-kind) combination implemented across the full 64K opcode space,
// and once per corpus subtest (looking up whatever opcode that subtest's own initial.prefetch[0]
// decodes to) to mark it "exercised". Any combo implemented but never exercised by ANY corpus
// subtest is a genuine coverage gap.
template<M68x_kinds cpukind>
static void coverage_audit_x(const char *json_dir, const char *label) {
    m68x_test_struct<cpukind> ts{};

    std::map<std::string, std::set<u32>> implemented;
    std::map<std::string, u32> implemented_opcode_count;
    for (u32 opcode = 0; opcode < 65536; opcode++) {
        const M68x::ins_t &d = ts.cpu.decoded[opcode];
        if (d.family == M68x::FAM_NOINS) continue;
        const char *fam = family_name_x(d.family);
        const u32 key = (static_cast<u32>(d.ea[0].kind) << 8) | static_cast<u32>(d.ea[1].kind);
        implemented[fam].insert(key);
        implemented_opcode_count[fam]++;
    }

    std::map<std::string, std::set<u32>> covered;
    std::map<std::string, u64> covered_subtest_count;

    char PATH[500];
    construct_cpu_test_path(PATH, json_dir, "", sizeof(PATH));
    DIR *dp = opendir(PATH);
    if (dp == nullptr) { printf("\nCOVERAGE %s: couldn't open %s", label, PATH); return; }
    dirent *ep;
    char *localbuf = static_cast<char *>(malloc(FILE_BUF_SIZE_X));
    m68x_test scratch{};
    u64 total_subtests = 0;
    u32 files_scanned = 0;
    while ((ep = readdir(dp)) != nullptr) {
        if (strstr(ep->d_name, ".bin") == nullptr) continue;
        char fp[600];
        snprintf(fp, sizeof(fp), "%s/%s", PATH, ep->d_name);
        FILE *f = fopen(fp, "rb");
        if (!f) continue;
        fseek(f, 0, SEEK_END);
        long len = ftell(f);
        if (len <= 0 || len > FILE_BUF_SIZE_X) { fclose(f); continue; }
        fseek(f, 0, SEEK_SET);
        size_t nread = fread(localbuf, 1, static_cast<size_t>(len), f);
        fclose(f);
        if (nread != static_cast<size_t>(len)) continue;
        files_scanned++;
        u8 *ptr = reinterpret_cast<u8 *>(localbuf);
        u32 magic = R32;
        if (magic != 0x1A3F5D71) continue;
        u32 num_tests = R32;
        for (u32 i = 0; i < num_tests; i++) {
            ptr = decode_test_x(ptr, &scratch);
            const u32 opcode = scratch.initial.prefetch[0];
            const M68x::ins_t &d = ts.cpu.decoded[opcode];
            const char *fam = family_name_x(d.family);
            const u32 key = (static_cast<u32>(d.ea[0].kind) << 8) | static_cast<u32>(d.ea[1].kind);
            covered[fam].insert(key);
            covered_subtest_count[fam]++;
            total_subtests++;
        }
    }
    closedir(dp);
    free(localbuf);

    printf("\nCOVERAGE %s: %u corpus files scanned, %llu total subtests", label, files_scanned,
           static_cast<unsigned long long>(total_subtests));
    printf("\nCOVERAGE %s: instruction/EA-mode combinations implemented but NEVER exercised by any corpus subtest:", label);
    u32 gap_families = 0, gap_combos = 0, zero_test_families = 0;
    for (auto &kv : implemented) {
        const std::string &fam = kv.first;
        auto cit = covered.find(fam);
        if (cit == covered.end()) {
            printf("\n  %s: ZERO corpus subtests at all (%u opcodes implemented)", fam.c_str(), implemented_opcode_count[fam]);
            zero_test_families++;
            gap_combos += static_cast<u32>(kv.second.size());
            continue;
        }
        bool any_gap = false;
        for (u32 combo : kv.second) {
            if (cit->second.count(combo) == 0) {
                if (!any_gap) { printf("\n  %s:", fam.c_str()); any_gap = true; gap_families++; }
                printf(" ea0=%u/ea1=%u", (combo >> 8) & 0xFF, combo & 0xFF);
                gap_combos++;
            }
        }
    }
    printf("\nCOVERAGE %s: %u families with zero corpus subtests, %u families with at least one uncovered EA-combo (%u total uncovered combos)",
           label, zero_test_families, gap_families, gap_combos);
}

void coverage_audit_if_requested() {
    const char *k = getenv("JOC_M68X_COVERAGE_AUDIT");
    if (!k) return;
    if (strcmp(k, "68010") == 0) coverage_audit_x<M68K_M68010>("m68010_json", "68010");
    else if (strcmp(k, "68020") == 0) coverage_audit_x<M68K_M68020>("m68020_json", "68020");
    else if (strcmp(k, "68040") == 0) coverage_audit_x<M68K_M68040>("m68040_json", "68040");
    exit(0);
}

void dump_opcode_family_map_if_requested() {
    const char *k = getenv("JOC_M68X_DUMP_OPCODE_MAP");
    if (!k) return;
    if (strcmp(k, "68010") == 0) dump_opcode_family_map_x<M68K_M68010>("68010");
    else if (strcmp(k, "68020") == 0) dump_opcode_family_map_x<M68K_M68020>("68020");
    else if (strcmp(k, "68040") == 0) dump_opcode_family_map_x<M68K_M68040>("68040");
    exit(0);
}

void test_m68010() { test_m68x_generation<M68K_M68010>("m68010_json", "m68010"); }
void test_m68020() { test_m68x_generation<M68K_M68020>("m68020_json", "m68020"); }
// m68040_json also contains the 21 named FPU op files (FADD.bin etc, not chunk_*.bin) --
// picked up by the same ".bin" directory scan. No special handling needed: until real FPU
// support exists, every F-line opcode in them just traps as illegal instruction and
// contributes correctly-counted failures to the denominator, same as any other
// unimplemented opcode.
void test_m68040() { test_m68x_generation<M68K_M68040>("m68040_json", "m68040"); }

// ---- 68040 MMU unit tests (m680x0_mmu.cpp) ----
// No SST oracle exists for the 040 MMU (Musashi stubs every MMU register and PMMU opcode),
// so these are hand-built table-walk vectors following the 68040 UM walk rules, with
// WinUAE's real-hardware-validated cpummu.cpp as the semantic cross-check. Function-level
// calls into mmu_translate/mmu_op_ptest/mmu_op_pflush plus one end-to-end access-fault
// round-trip through a real instruction in speed mode.
//
// NOTE (32-bit addressing): pins.Addr is masked & 0xFFFFFE core-wide (68000 24-bit
// heritage), so INSTRUCTION-driven accesses can only reach 24-bit logical addresses.
// Function-level tests below use full 32-bit logical addresses (they bypass pins); the
// end-to-end test stays under 16MB.

static u8 mmu_ram_x[0x100000]; // 1MB physical test RAM, big-endian

static u16 mmu_read16_x(void *ptr, u32 addr, u8, u8, u8, u32 *out_wait) {
    *out_wait = 0;
    if (ptr && (addr & 0xFFFFFF) >= 0xF00000) { // unpopulated window: bus error
        static_cast<M68x::core<M68K_M68040> *>(ptr)->bus_fault_pending = true;
        return 0;
    }
    return static_cast<u16>((mmu_ram_x[addr & 0xFFFFF] << 8) | mmu_ram_x[(addr + 1) & 0xFFFFF]);
}
static void mmu_write16_x(void *ptr, u32 addr, u8, u8 uds, u8 lds, u16 data, u32 *out_wait) {
    *out_wait = 0;
    if (ptr && (addr & 0xFFFFFF) >= 0xF00000) {
        static_cast<M68x::core<M68K_M68040> *>(ptr)->bus_fault_pending = true;
        return;
    }
    if (uds) mmu_ram_x[addr & 0xFFFFF] = static_cast<u8>(data >> 8);
    if (lds) mmu_ram_x[(addr + 1) & 0xFFFFF] = static_cast<u8>(data);
}
static u32 mmu_r32_x(u32 a) {
    return (static_cast<u32>(mmu_ram_x[a & 0xFFFFF]) << 24) | (static_cast<u32>(mmu_ram_x[(a + 1) & 0xFFFFF]) << 16) |
           (static_cast<u32>(mmu_ram_x[(a + 2) & 0xFFFFF]) << 8) | mmu_ram_x[(a + 3) & 0xFFFFF];
}
static void mmu_w32_x(u32 a, u32 v) {
    mmu_ram_x[a & 0xFFFFF] = static_cast<u8>(v >> 24); mmu_ram_x[(a + 1) & 0xFFFFF] = static_cast<u8>(v >> 16);
    mmu_ram_x[(a + 2) & 0xFFFFF] = static_cast<u8>(v >> 8); mmu_ram_x[(a + 3) & 0xFFFFF] = static_cast<u8>(v);
}
static void mmu_w16_x(u32 a, u16 v) {
    mmu_ram_x[a & 0xFFFFF] = static_cast<u8>(v >> 8); mmu_ram_x[(a + 1) & 0xFFFFF] = static_cast<u8>(v);
}

void test_m68040_mmu()
{
    using core_t = M68x::core<M68K_M68040>;
    static core_t cpu{false};
    cpu.set_speed_mode(static_cast<void *>(&cpu), &mmu_read16_x, &mmu_read16_x, &mmu_write16_x, &mmu_write16_x);
    u32 fails = 0, checks = 0;
    auto CHECK = [&](bool cond, const char *what) {
        checks++;
        if (!cond) { printf("\nMMU FAIL: %s", what); fails++; }
    };
    u32 pa = 0;

    // --- A. basic 3-level 4K walk: LA 0x00012345 -> RI 0, PI 0, PGI 0x12 -> PA 0x54345 ---
    memset(mmu_ram_x, 0, sizeof(mmu_ram_x));
    cpu.mmu_urp = cpu.mmu_srp = 0x1000;
    cpu.mmu_tc = 0x8000; // E, 4K pages
    cpu.mmu_itt[0] = cpu.mmu_itt[1] = cpu.mmu_dtt[0] = cpu.mmu_dtt[1] = 0;
    cpu.mmu_tlb_flush_all(false);
    mmu_w32_x(0x1000, 0x2000 | 3);
    mmu_w32_x(0x2000, 0x3000 | 3);
    mmu_w32_x(0x3000 + 0x12 * 4, 0x00054000 | 1);
    CHECK(cpu.mmu_translate(0x00012345, 5, false, false, pa), "A: read walk resident");
    CHECK(pa == 0x00054345, "A: read walk PA");
    CHECK((mmu_r32_x(0x1000) & 8) != 0, "A: root U set");
    CHECK((mmu_r32_x(0x2000) & 8) != 0, "A: pointer U set");
    CHECK((mmu_r32_x(0x3048) & 0x18) == 0x08, "A: page U set, M clear after read");
    CHECK(cpu.mmu_translate(0x00012345, 5, true, false, pa), "A: write walk resident");
    CHECK((mmu_r32_x(0x3048) & 0x10) != 0, "A: page M set after write (TLB M-upgrade re-walk)");

    // --- B. write protect at the pointer level: LA 0x02012345 (RI 1) ---
    // (pointer tables live at 512-byte-aligned addresses -- the walk masks their base
    // with 0xFFFFFE00, exactly like real hardware)
    mmu_w32_x(0x1004, 0x2200 | 3 | 4); // WP on the root descriptor
    mmu_w32_x(0x2200, 0x3100 | 3);
    mmu_w32_x(0x3100 + 0x12 * 4, 0x00056000 | 1);
    CHECK(cpu.mmu_translate(0x02012345, 5, false, false, pa) && pa == 0x00056345, "B: WP page readable");
    CHECK(!cpu.mmu_translate(0x02012345, 5, true, false, pa), "B: WP page write faults");
    CHECK((mmu_r32_x(0x3148) & 0x10) == 0, "B: M NOT set by denied write");
    CHECK((mmu_r32_x(0x3148) & 0x08) != 0, "B: U still set by denied write");

    // --- C. supervisor-only page: LA 0x04012345 (RI 2) ---
    mmu_w32_x(0x1008, 0x2400 | 3);
    mmu_w32_x(0x2400, 0x3200 | 3);
    mmu_w32_x(0x3200 + 0x12 * 4, 0x00058000 | 1 | 0x80); // S bit
    CHECK(cpu.mmu_translate(0x04012345, 5, false, false, pa) && pa == 0x00058345, "C: super read ok");
    CHECK(!cpu.mmu_translate(0x04012345, 1, false, false, pa), "C: user read faults");

    // --- D. nonresident + indirect descriptors: RI 3 ---
    mmu_w32_x(0x100C, 0x2600 | 3);
    mmu_w32_x(0x2600, 0x3300 | 3);
    // PGI 0x12 left invalid (0); PGI 0x13 indirect -> real descriptor at 0x4000
    mmu_w32_x(0x3300 + 0x13 * 4, 0x4000 | 2);
    mmu_w32_x(0x4000, 0x0005A000 | 1);
    CHECK(!cpu.mmu_translate(0x06012345, 5, false, false, pa), "D: invalid page desc faults");
    CHECK(cpu.mmu_translate(0x06013345, 5, false, false, pa) && pa == 0x0005A345, "D: indirect descriptor resolves");
    CHECK((mmu_r32_x(0x4000) & 8) != 0, "D: U set on the REAL (indirect target) descriptor");

    // --- E. TLB caching + PFLUSH ---
    // B's page number (0x2012) aliases A's TLB slot (0x12 mod 1024) -- legitimate direct-
    // mapped eviction -- so re-prime A's entry first, then corrupt the descriptor behind
    // the TLB's back.
    CHECK(cpu.mmu_translate(0x00012345, 5, false, false, pa), "E: re-prime");
    mmu_w32_x(0x3048, 0);
    CHECK(cpu.mmu_translate(0x00012345, 5, false, false, pa) && pa == 0x00054345, "E: stale TLB entry still hits");
    cpu.mmu_op_pflush(0xF518, 0); // PFLUSHA
    CHECK(!cpu.mmu_translate(0x00012345, 5, false, false, pa), "E: after PFLUSHA the walk sees the corruption");
    mmu_w32_x(0x3048, 0x00054000 | 1 | 0x18); // restore, U|M preserved (G checks M below)

    // --- F. TTR transparent translation ---
    cpu.mmu_dtt[0] = (0x40u << 24) | (0x00u << 16) | 0x8000 | 0x4000; // base 0x40, exact, E, both spaces
    CHECK(cpu.mmu_translate(0x40123456, 5, true, false, pa) && pa == 0x40123456, "F: DTT0 transparent hit");
    CHECK(!cpu.mmu_translate(0x40123456, 6, false, false, pa), "F: DTT does not cover program space");
    cpu.mmu_dtt[1] = (0x50u << 24) | (0x00u << 16) | 0x8000 | 0x4000 | 0x04; // + write protect
    CHECK(cpu.mmu_translate(0x50000000, 5, false, false, pa), "F: WP TTR readable");
    CHECK(!cpu.mmu_translate(0x50000000, 5, true, false, pa), "F: WP TTR write faults");
    cpu.mmu_dtt[0] = (0x60u << 24) | (0x00u << 16) | 0x8000 | 0x2000; // super-only S-field
    CHECK(cpu.mmu_translate(0x60000000, 5, false, false, pa), "F: super-only TTR, super access");
    CHECK(!cpu.mmu_translate(0x60000000, 1, false, false, pa) || pa != 0x60000000, "F: super-only TTR skipped for user");
    cpu.mmu_dtt[0] = cpu.mmu_dtt[1] = 0;

    // --- G. PTEST / MMUSR ---
    cpu.regs.DFC = 5;
    cpu.mmu_op_ptest(0x00012345, false);
    CHECK((cpu.mmu_sr & 0xFFFFF000) == 0x00054000, "G: PTEST PA field");
    CHECK((cpu.mmu_sr & 1) != 0, "G: PTEST R bit");
    CHECK((cpu.mmu_sr & 0x10) != 0, "G: PTEST M bit (set earlier by the write)");
    cpu.mmu_op_ptest(0x06012345, false);
    CHECK(cpu.mmu_sr == 0, "G: PTEST nonresident -> MMUSR 0");
    cpu.mmu_dtt[0] = (0x40u << 24) | 0x8000 | 0x4000;
    cpu.mmu_op_ptest(0x40000000, false);
    CHECK(cpu.mmu_sr == 3, "G: PTEST TTR hit -> T|R");
    cpu.mmu_dtt[0] = 0;

    // --- H. 8K pages: PGI = LA[17:13], page-table base mask 0xFFFFFF80, PA bits 31-13 ---
    cpu.mmu_tc = 0xC000; // E + 8K
    cpu.mmu_tlb_flush_all(false);
    // LA 0x00013345: RI 0, PI 0, PGI (>>13)&0x1F = 9
    mmu_w32_x(0x2000, 0x3400 | 3); // repoint PI 0 at an 8K page table
    mmu_w32_x(0x3400 + 9 * 4, 0x0005C000 | 1);
    CHECK(cpu.mmu_translate(0x00013345, 5, false, false, pa) && pa == 0x0005D345, "H: 8K walk PA (page 0x5C000 + offset 0x1345)");
    cpu.mmu_tc = 0x8000;
    mmu_w32_x(0x2000, 0x3000 | 3); // restore 4K table
    cpu.mmu_tlb_flush_all(false);

    // --- I. end-to-end access fault through a real instruction (speed mode) ---
    // pins.Addr is 24-bit-masked core-wide, so every instruction-driven address has a 0x00
    // top byte -- a base-0 TTR would cover EVERYTHING. Program space goes through ITT0;
    // data space has NO TTR and table-maps pages 0x0-0xF identity (vector table, stack,
    // frame). The target LA 0x00801234 dies at the pointer level (PI 0x20 invalid).
    // MOVE.L (0x00801234).L,D0 at PC 0x400; vector 2 -> handler NOP at 0x600.
    cpu.mmu_itt[0] = 0x8000 | 0x4000; // base 0, exact: program space 0x00xxxxxx transparent
    cpu.mmu_dtt[0] = cpu.mmu_dtt[1] = 0;
    for (u32 n = 0; n < 16; n++) mmu_w32_x(0x3000 + n * 4, (n << 12) | 1);
    cpu.mmu_tlb_flush_all(false);
    mmu_w16_x(0x400, 0x2039); mmu_w16_x(0x402, 0x0080); mmu_w16_x(0x404, 0x1234);
    mmu_w32_x(8, 0x600); // vector 2
    mmu_w16_x(0x600, 0x4E71); // handler: NOP (the faulting MOVE would just re-fault on RTE)
    cpu.set_SR(0x2700, 1);
    cpu.regs.A[7] = 0x8000;
    cpu.regs.PC = 0x404;
    cpu.regs.IR = cpu.regs.IRD = 0x2039;
    cpu.regs.IRC = 0x0080;
    cpu.in_group0 = cpu.in_group12 = cpu.halted = 0;
    cpu.pins = {}; // stale DTACK/AS from an abandoned prior run would starve the first read
    cpu.begin_instruction();
    for (int i = 0; i < 400 && !cpu.halted; i++) cpu.step_one_uop_speed<false>();
    CHECK(!cpu.halted, "I: no double fault");
    CHECK(cpu.regs.A[7] == 0x8000 - 60, "I: SSP dropped by the 30-word format-$7 frame");
    {
        const u32 fbase = 0x8000 - 60;
        u32 dummy = 0;
        CHECK(mmu_read16_x(nullptr, fbase + 6, 5, 1, 1, &dummy) == 0x7008, "I: format/vector word = $7008");
        CHECK(mmu_r32_x(fbase + 20) == 0x00801234, "I: FA = faulting logical address");
        const u16 ssw = mmu_read16_x(nullptr, fbase + 12, 5, 1, 1, &dummy);
        CHECK((ssw & (1u << 10)) != 0, "I: SSW ATC bit set");
        CHECK((ssw & (1u << 8)) != 0, "I: SSW RW=read");
        // Continuation-model stacked PC = regs.PC-4 at fault time = wherever the stream
        // got to (here 0x404: the 6-byte MOVE faulted before its final lookahead, so this
        // sits 2 short of the true next-instruction boundary). Good enough for the Mac
        // ROM's probe handlers, which overwrite the stacked PC before RTE; refine to exact
        // instruction-length accounting if a real consumer ever RTEs to it blindly.
        CHECK(mmu_r32_x(fbase + 2) == 0x404, "I: stacked PC = continuation (stream position)");
        CHECK(cpu.regs.PC >= 0x600 && cpu.regs.PC <= 0x800, "I: execution continued in the handler");
    }

    // --- J. RTE off a hand-crafted format-$7 frame: pops all 60 bytes, restarts at the
    // stacked PC (real handlers RTE after fixing the mapping; here the frame is synthetic
    // so nothing re-faults). Target PC 0x700 holds a NOP.
    {
        const u32 fb = 0x9000;
        for (u32 z = 0; z < 60; z += 2) mmu_w16_x(fb + z, 0);
        mmu_w16_x(fb + 0, 0x2700);  // SR
        mmu_w32_x(fb + 2, 0x700);   // PC
        mmu_w16_x(fb + 6, 0x7008);  // format 7, vector 2
        mmu_w16_x(0x700, 0x4E71);
        mmu_w16_x(0x500, 0x4E73); // the RTE itself
        cpu.set_SR(0x2700, 1);
        cpu.regs.A[7] = fb;
        cpu.regs.PC = 0x504;
        cpu.regs.IR = cpu.regs.IRD = 0x4E73;
        cpu.regs.IRC = 0x0000;
        cpu.in_group0 = cpu.in_group12 = cpu.halted = 0;
        cpu.pins = {};
        cpu.begin_instruction();
        for (int i = 0; i < 120 && !cpu.halted; i++) cpu.step_one_uop_speed<false>();
        CHECK(cpu.regs.A[7] == fb + 60, "J: RTE popped the whole 60-byte format-$7 frame");
        CHECK(cpu.regs.PC >= 0x700 && cpu.regs.PC <= 0x780, "J: RTE resumed at the stacked PC");
    }

    // --- K. 32-bit logical addressing end to end: MOVE.L (0x40012344).L,D0 -- the pins
    // carry full 32-bit addresses (address_mask lift), the MMU maps the high LA down
    // into the 1MB test rig (RI 0x20 -> PI 0 -> PGI 0x12 -> PA 0x60000 page).
    {
        mmu_w32_x(0x1000 + 0x20 * 4, 0x2800 | 3);
        mmu_w32_x(0x2800, 0x3800 | 3);
        mmu_w32_x(0x3800 + 0x12 * 4, 0x00060000 | 1);
        mmu_w32_x(0x60344, 0xCAFEBABEu);
        cpu.mmu_tlb_flush_all(false);
        mmu_w16_x(0x800, 0x2039); mmu_w16_x(0x802, 0x4001); mmu_w16_x(0x804, 0x2344);
        cpu.set_SR(0x2700, 1);
        cpu.regs.A[7] = 0x8000;
        cpu.regs.D[0] = 0;
        cpu.regs.PC = 0x804;
        cpu.regs.IR = cpu.regs.IRD = 0x2039;
        cpu.regs.IRC = 0x4001;
        cpu.in_group0 = cpu.in_group12 = cpu.halted = 0;
        cpu.pins = {};
        cpu.begin_instruction();
        for (int i = 0; i < 80 && !cpu.halted; i++) cpu.step_one_uop_speed<false>();
        CHECK(!cpu.halted && !cpu.in_group12, "K: no fault on the 32-bit access");
        CHECK(cpu.regs.D[0] == 0xCAFEBABEu, "K: MOVE.L through a >16MB logical address");
    }

    // --- L. system-initiated bus error (MMU off): the callback flags an unpopulated
    // window (>= 0xF00000), which must raise the same format-$7 fault with SSW.ATC CLEAR.
    // This is the Quadra ROM's RAM-sizing mechanism.
    {
        cpu.mmu_tc = 0; // translation off entirely
        cpu.mmu_itt[0] = 0;
        mmu_w16_x(0xA00, 0x2039); mmu_w16_x(0xA02, 0x00F0); mmu_w16_x(0xA04, 0x0000);
        mmu_w32_x(8, 0x600); // vector 2 -> NOP handler from I
        cpu.set_SR(0x2700, 1);
        cpu.regs.A[7] = 0x8000;
        cpu.regs.PC = 0xA04;
        cpu.regs.IR = cpu.regs.IRD = 0x2039;
        cpu.regs.IRC = 0x00F0;
        cpu.in_group0 = cpu.in_group12 = cpu.halted = 0;
        cpu.pins = {};
        cpu.begin_instruction();
        for (int i = 0; i < 400 && !cpu.halted; i++) cpu.step_one_uop_speed<false>();
        CHECK(!cpu.halted, "L: no double fault");
        CHECK(cpu.regs.A[7] == 0x8000 - 60, "L: format-$7 frame pushed for the bus error");
        {
            const u32 fbase = 0x8000 - 60;
            u32 dummy = 0;
            CHECK(mmu_read16_x(nullptr, fbase + 6, 5, 1, 1, &dummy) == 0x7008, "L: format/vector = $7008");
            const u16 ssw = mmu_read16_x(nullptr, fbase + 12, 5, 1, 1, &dummy);
            CHECK((ssw & (1u << 10)) == 0, "L: SSW ATC bit CLEAR (physical fault, not MMU)");
            CHECK(mmu_r32_x(fbase + 20) == 0x00F00000, "L: FA = probed address");
        }
    }

    // --- M. FRESTORE lifecycle: NULL frame resets the FPU and arms fpu_just_reset;
    // the next FSAVE then writes a single NULL longword; a real F2xx op disarms it and
    // FSAVE goes back to the 28-byte IDLE frame. IDLE-frame FRESTORE (An)+ skips +28.
    {
        mmu_w32_x(0x9800, 0); // NULL frame
        mmu_w32_x(0x9900, 0x1F180000); // IDLE frame header
        cpu.FP[0].high = 0x1234; cpu.FP[0].low = 0x5678;
        cpu.FPCR = 0xAA;
        // FRESTORE (A5)+ with A5 -> NULL frame
        mmu_w16_x(0xB00, 0xF35D);
        cpu.set_SR(0x2700, 1);
        cpu.regs.A[5] = 0x9800;
        cpu.regs.A[7] = 0x8000;
        cpu.regs.PC = 0xB04;
        cpu.regs.IR = cpu.regs.IRD = 0xF35D;
        cpu.regs.IRC = 0;
        cpu.in_group0 = cpu.in_group12 = cpu.halted = 0;
        cpu.pins = {};
        cpu.begin_instruction();
        for (int i = 0; i < 60; i++) cpu.step_one_uop_speed<false>();
        CHECK(cpu.regs.A[5] == 0x9804, "M: FRESTORE (An)+ advanced past the NULL longword");
        CHECK(cpu.FP[0].high == 0x7FFF && cpu.FP[0].low == 0xFFFFFFFFFFFFFFFFull, "M: NULL frame reset FP0 to NaN");
        CHECK(cpu.FPCR == 0 && cpu.fpu_just_reset, "M: control regs cleared, just_reset armed");
        // FSAVE -(A6) while just_reset: single NULL longword
        mmu_w16_x(0xB10, 0xF326);
        cpu.regs.A[6] = 0x9C00;
        mmu_w32_x(0x9BFC, 0xDEADBEEFu);
        cpu.regs.PC = 0xB14;
        cpu.regs.IR = cpu.regs.IRD = 0xF326;
        cpu.regs.IRC = 0;
        cpu.pins = {};
        cpu.begin_instruction();
        for (int i = 0; i < 60; i++) cpu.step_one_uop_speed<false>();
        CHECK(cpu.regs.A[6] == 0x9BFC, "M: NULL FSAVE -(An) moved An by 4, not 28");
        CHECK(mmu_r32_x(0x9BFC) == 0, "M: NULL FSAVE wrote a zero longword");
        // FRESTORE (A4)+ of an IDLE frame: +4 for the longword, +24 for the frame body
        mmu_w16_x(0xB20, 0xF35C);
        cpu.regs.A[4] = 0x9900;
        cpu.regs.PC = 0xB24;
        cpu.regs.IR = cpu.regs.IRD = 0xF35C;
        cpu.regs.IRC = 0;
        cpu.pins = {};
        cpu.begin_instruction();
        for (int i = 0; i < 60; i++) cpu.step_one_uop_speed<false>();
        CHECK(cpu.regs.A[4] == 0x9900 + 28, "M: IDLE FRESTORE (An)+ skipped the whole frame");
        CHECK(!cpu.fpu_just_reset, "M: real frame disarmed just_reset");
    }

    printf("\nm68040 MMU: %u of %u checks passed%s\n", checks - fails, checks, fails ? "  *** FAILURES ***" : "");
    if (fails) exit(1);
}
