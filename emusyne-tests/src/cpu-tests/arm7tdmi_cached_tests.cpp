//
// Created by . on 12/4/24.
//

#if defined(_MSC_VER)
#include <windows.h>
#else
#include <unistd.h>
#include <pwd.h>
#include <dirent.h>
#endif

#include <cstring>
#include <cassert>
#include <stdlib.h>
#include <stdio.h>

#include "arm7tdmi_tests.h"
#include "cpu-test-helpers.h"

#include "helpers/multisize_memaccess.h"
#include "component/cpu/arm32/arm32.h"
#include "component/cpu/arm32/disassemblers/disassemblers.h"

#define MAX(a,b) ((a) > (b) ? (a) : (b))
#define MIN(a,b) ((a) < (b) ? (b) : (a))

#define FILE_BUF_SIZE 25 * 1024 * 1024
static char *filebuf = 0;
#define M8 1
#define M16 2
#define M32 4
#define M64 8
#define R8 cR[M8](ptr, 0); ptr += 1
#define R16 cR[M16](ptr, 0); ptr += 2
#define R32 cR[M32](ptr, 0); ptr += 4
#define R64 cR[M64](ptr, 0); ptr += 8

#define MAX_TRANSACTIONS 30

#define TEST_SKIPS_NUM 3
static char test_skips[TEST_SKIPS_NUM][100] = {
        "arm_mcr_mrc.json.bin",
        "arm_stc_ldc.json.bin",
        "arm_cdp.json.bin",
};

static const u32 maskalign[5] = {0, 0xFFFFFFFF, 0xFFFFFFFE, 0, 0xFFFFFFFC};

#define C_SKIPS_NUM 2
static char c_skips[C_SKIPS_NUM][100] = {
        "arm_mul_mla.json.bin",
        "arm_mull_mlal.json.bin",
};

enum transaction_kind {
    IK_read_ins,
    IK_read,
    IK_write
};

struct transaction {
    transaction_kind kind;
    u32 size;
    u32 addr;
    u32 data;
    u32 cycle;
    u32 access;

    u32 visited;
};

struct arm7_test_transactions {
    u32 num;
    transaction items[MAX_TRANSACTIONS];
};

struct arm7_test_state {
    // R0-15
    u32 R[16];
    u32 R_fiq[7];
    u32 R_svc[2];
    u32 R_abt[2];
    u32 R_irq[2];
    u32 R_und[2];

    u32 SPSR_fiq, SPSR_svc, SPSR_abt, SPSR_irq, SPSR_und;
    u32 CPSR;
    u32 pipeline[2];
    u32 access;
};

struct arm7_test {
    char name[100];
    arm7_test_state initial;
    arm7_test_state final;
    arm7_test_transactions transactions;
    u32 num_cycles;
    u32 opcode;
    u32 base_addr;

    u32 failed;
    u32 current_cycle;
};

struct arm7_test_struct {
    explicit arm7_test_struct(u64 *waitstates) : cpu(nullptr, &cycles_executing, waitstates) {

    }
    ARM32::core<ARM32::AT_ARM7TDMI, scheduler_t> cpu;
    arm7_test test;
    arm7_test_transactions my_transactions;
    u64 cycles_executing;
    u64 trace_cycles;
};

static u8* load_state(arm7_test_state *state, u8 *ptr, u32 initial)
{
    u8 *start = ptr;
    u32 state_sz = R32;
    u32 kind = R32;
    if (initial) {
        assert(kind == 1);
    }
    else {
        assert(kind == 2);
    }
    u32 i;
    for (i = 0; i < 16; i++) {
        state->R[i] = R32;
    }

    for (i = 0; i < 7; i++) {
        state->R_fiq[i] = R32;
    }
    for (i = 0; i < 2; i++) {
        state->R_svc[i] = R32;
    }
    for (i = 0; i < 2; i++) {
        state->R_abt[i] = R32;
    }
    for (i = 0; i < 2; i++) {
        state->R_irq[i] = R32;
    }
    for (i = 0; i < 2; i++) {
        state->R_und[i] = R32;
    }

    state->CPSR = R32;
    //  fiq, svc, abt, irq, und
    state->SPSR_fiq = R32;
    state->SPSR_svc = R32;
    state->SPSR_abt = R32;
    state->SPSR_irq = R32;
    state->SPSR_und = R32;
    state->pipeline[0] = R32;
    state->pipeline[1] = R32;
    state->access = R32;
    assert((start+state_sz)==ptr);
    return ptr;
}

static u8* load_transactions(arm7_test_transactions *trs, u8 *ptr)
{
    u8 *start = ptr;
    u32 full_sz = R32;
    u32 mn = R32;
    u32 num_transactions = R32;
    assert(mn == 3);
    trs->num = 0;
    for(u32 i = 0; i < num_transactions; i++) {
        transaction *t = &trs->items[trs->num];
        trs->num++;
        u32 a = R32;
        assert(a < 4);
        t->kind = static_cast<transaction_kind>(a);
        t->size = R32;
        t->addr = R32;
        t->data = R32;
        t->cycle = R32;
        t->access = R32;
        t->visited = 0;
    }
    assert((start+full_sz)==ptr);
    return ptr;
}

static u8* load_opcodes(struct arm7_test *ts, u8 *ptr)
{
    u8 *start = ptr;
    u32 full_sz = R32;

    u32 mn = R32;
    assert(mn == 4);

    ts->opcode = R32;
    ts->base_addr = R32;

    assert((start+full_sz)==ptr);
    return ptr;
}

static u8* decode_test(struct arm7_test *test, u8 *ptr)
{
    u8 *start = ptr;
    u32 test_size = R32;
    ptr = load_state(&test->initial, ptr, 1);
    ptr = load_state(&test->final, ptr, 0);
    ptr = load_transactions(&test->transactions, ptr);
    ptr = load_opcodes(test, ptr);

    assert((start+test_size)==ptr);
    return ptr;
}


template<u8 sz, bool do_debug>
static u32 fetchins_test_cpu(void *ptr, u32 addr, u8 access)
{
    addr &= maskalign[sz];
    auto *ts = static_cast<arm7_test_struct *>(ptr);
    u32 v = 0;
    u32 mask = 0;
    switch(sz) {
        case 1: mask = 0xFF; break;
        case 2: mask = 0xFFFF; break;
        case 4: mask = 0xFFFFFFFF; break;
        default:
            NOGOHERE;
    }
    if (addr != ts->test.base_addr) {
        v = addr & mask;
    }
    else {
        v = ts->test.opcode;
    }

    transaction *myt = &ts->my_transactions.items[ts->my_transactions.num++];
    myt->kind = static_cast<transaction_kind>(0);
    myt->cycle = ts->trace_cycles;
    myt->addr = addr;
    myt->data = (u32)v;
    myt->size = sz;
    myt->access = access;
    myt->visited = 0;

    transaction *theirt = nullptr;
    for (u32 i = 0; i < ts->test.transactions.num; i++) {
        transaction *t = &ts->test.transactions.items[i];
        if ((t->addr == addr) && (t->kind == 0) && (t->visited == 0) && (t->size == sz)) {
            theirt = t;
        }
    }
    if (theirt) theirt->visited = 1;
    else {
        printf("\nCOULDNT FIND TRANSACTION!");
    }
    ts->cycles_executing++;
    return (u32)v & mask;
}

template<u8 sz, bool do_debug, bool is_peek>
static u32 read_test_cpu(void *ptr, u32 addr, u8 access)
{
    //addr &= maskalign[sz];
    transaction *theirt = nullptr;

    if constexpr (!is_peek) {
        auto *ts = static_cast<arm7_test_struct *>(ptr);
        transaction *myt = &ts->my_transactions.items[ts->my_transactions.num++];
        myt->kind = static_cast<transaction_kind>(1);
        myt->cycle = ts->trace_cycles;
        myt->addr = addr;
        myt->size = sz;
        myt->access = access;
        myt->visited = 0;

        for (u32 i = 0; i < ts->test.transactions.num; i++) {
            transaction *t = &ts->test.transactions.items[i];
            if ((t->addr == addr) && (t->kind == myt->kind) && (t->size == myt->size)) {
                if (theirt) printf("\nOOPS2 MULTIPLE TRANSACTIONS FOUND!");
                //printf("\nR VISIT KIND %d:%d", t->kind, i);
                theirt = t;
            }
        }
        if (theirt == nullptr) {
            ts->test.failed = 1;
            printf("\nUH OH! CANT FIND TRANSACTION TO READ FROM!");
            ts->cycles_executing++;
            return addr;
        }
        myt->data = theirt->data;
        theirt->visited = 1;
        ts->cycles_executing++;
    }
    if (theirt != nullptr) {
        return theirt->data;
    }
    printf("\nBAD READ NOT FOUND! %08x", addr);
    return 0;
}

template<u8 sz, bool do_debug>
static void write_test_cpu(void *ptr, u32 addr, u8 access, u32 val)
{
    //printf("\nWRITE %08x", addr);
    auto *ts = static_cast<arm7_test_struct *>(ptr);
    transaction *myt = &ts->my_transactions.items[ts->my_transactions.num++];
    //printf("\nWRITE ADDR:%08x VAL:%08x", addr, val);
    myt->kind = static_cast<transaction_kind>(2);
    myt->cycle = ts->trace_cycles;
    myt->addr = addr;
    myt->data = val;
    myt->size = sz;
    myt->access = access;
    myt->visited = 0;

    transaction *theirt=nullptr;
    for (u32 i = 0; i < ts->test.transactions.num; i++) {
        transaction *t = &ts->test.transactions.items[i];
        if ((t->addr == addr) && (t->kind == myt->kind)) {
            if (theirt) printf("\nOOPS3 MULTIPLE TRANSACTIONS FOUND!");
            theirt = t;
            //printf("\nW VISIT KIND %d:%d", t->kind, i);
        }
    }
    if (theirt == nullptr) {
        ts->test.failed = 1;
        printf("\nUH OH4! CANT FIND TRANSACTION TO READ FROM!");
        ts->cycles_executing++;
        return;
    }
    theirt->visited = 1;
    ts->cycles_executing++;
}

static u32 do_test_read_trace(void *ptr, u32 addr, u8 sz) {
    switch (sz) {
        case 1: return read_test_cpu<1, false, true>(ptr, addr, 0);
        case 2: return read_test_cpu<2, false, true>(ptr, addr, 0);
        case 4: return read_test_cpu<4, false, true>(ptr, addr, 0);
    }
    NOGOHERE;
}

#define NUMTESTS 20000

static void copy_state_to_cpu(ARM32::core<ARM32::AT_ARM7TDMI, scheduler_t>* cpu, arm7_test_state *ts)
{
    for (u32 i = 0; i < 16; i++) {
        cpu->regs.R[i] = ts->R[i];
        if (i < 7) cpu->regs.R_fiq[i] = ts->R_fiq[i];
        if (i < 2) {
            cpu->regs.R_abt[i] = ts->R_abt[i];
            cpu->regs.R_irq[i] = ts->R_irq[i];
            cpu->regs.R_svc[i] = ts->R_svc[i];
            cpu->regs.R_und[i] = ts->R_und[i];
            cpu->pipeline.opcode[i] = ts->pipeline[i];
        }
    }
    cpu->regs.SPSR_abt = ts->SPSR_abt;
    cpu->regs.SPSR_fiq = ts->SPSR_fiq;
    cpu->regs.SPSR_irq = ts->SPSR_irq;
    cpu->regs.SPSR_svc = ts->SPSR_svc;
    cpu->regs.SPSR_und = ts->SPSR_und;
    cpu->regs.cpsr_set(ts->CPSR);
    cpu->regs.active_bank_mode = ARM32::M_user; // test states use user-storage layout
    cpu->fill_regmap();
    cpu->pipeline.access = ts->access;
}

static void pprint_CPSR(const char *str, u32 v)
{
    printf("%s %08x/%c %c %c %c", str, v, ((v >> 31) & 1) ? 'N' : 'n', ((v >> 30) & 1) ? 'Z' : 'z', ((v >> 29) & 1) ? 'C' : 'c', ((v >> 28) & 1) ? 'V' : 'v');
    printf("/%c %c %c/", ((v >> 5) & 1) ? 'T' : 't', ((v >> 6) & 1) ? 'F' : 'f', ((v >> 7) & 1) ? 'I' : 'i');

    switch(v & 31) {
        case 16:
            printf("user");
            break;
        case 17:
            printf("FIQ");
            break;
        case 18:
            printf("IRQ");
            break;
        case 19:
            printf("svc/Supervisor");
            break;
        case 23:
            printf("abt/Abort");
            break;
        case 27:
            printf("und/Undefined");
            break;
        case 31:
            printf("SYSTEM!?");
            break;
        default:
            printf("\nunknown %d", v & 31);
            break;
    }
}

static u32 cval_cpsr(u64 mine, u32 theirs, u32 initial, u32 c_skip, u32 is_thumb, u32 opcode)
{
    if (mine == theirs) return 1;
    u32 compare_no_C = (mine & 0b11011111111111111111111111111111) == (theirs & 0b11011111111111111111111111111111);
    if ((c_skip) && (compare_no_C)) return 1;
    if (is_thumb) {
        if ((opcode & 0b1111110000000000) == 0b0100000000000000) {
            if (((opcode >> 6) & 15) == 13) {
                if (compare_no_C) {
                    return 1;
                }
            }
        }
    }
    printf("\n\nCPSR mismatch!");
    return 0;

}

static u32 cval(u64 mine, u64 theirs, u64 initial, const char* display_str, const char *name) {
    if (mine == theirs) return 1;
    printf("\n%s mine:", name);
    printf(display_str, mine);
    printf(" theirs:");
    printf(display_str, theirs);
    printf(" initial:");
    printf(display_str, initial);

    return 0;
}

static u32 cval_access(u64 mine, u64 theirs, u64 initial, const char* display_str, const char *name) {
    if (mine == theirs) return 1;
    printf("\n%s mine:", name);
    printf(display_str, mine);
    printf(" theirs:");
    printf(display_str, theirs);
    printf(" initial:");
    printf(display_str, initial);

    return 0;
}

static u32 compare_transactions(arm7_test_struct *ts)
{
    if (ts->my_transactions.num != ts->test.transactions.num) {
        printf("\nTRANSACTION NUMBER MISMATCH");
        return 0;
    }
    u32 passed = 1;
    for (u32 i = 0; i < ts->my_transactions.num; i++) {
        transaction *my = &ts->my_transactions.items[i];
        transaction *their = &ts->test.transactions.items[i];
#define CMP(m, s) { if (my-> m != their-> m) { passed = 0; printf("\nFAILED %s of TRANSACTION %d:", s, i); }}
        CMP(kind, "kind");
        CMP(addr, "addr");
        CMP(data, "data");
        CMP(access, "access");

        if (my->size != their->size) {
            if ((their->size == 1) && (my->size == 2) && (their->data == my->data)) {

            }
            else {
                passed = 0;
                printf("\nFailed size! %d", i);
            }
        }
        //if (my->cycle != their->cycle) printf("\nWARNING cycle mismatch!");
#undef CMP
    }
    return passed;
}


static u32 compare_state_to_cpu(arm7_test_struct *ts, arm7_test_state *final, arm7_test_state *initial, u32 c_skip)
{
    u32 all_passed = 1;
    ts->cpu.regs.bank_set_active(ARM32::M_user); // back to user-storage layout for comparison
#define CP(rn, rn2, rname) all_passed &= cval(ts->cpu.regs. rn, final-> rn2, initial-> rn2, "%08llx", rname);
    CP(R[0], R[0], "r0");
    CP(R[1], R[1], "r1");
    CP(R[2], R[2], "r2");
    CP(R[3], R[3], "r3");
    CP(R[4], R[4], "r4");
    CP(R[5], R[5], "r5");
    CP(R[6], R[6], "r6");
    CP(R[7], R[7], "r7");
    CP(R[8], R[8], "r8");
    CP(R[9], R[9], "r9");
    CP(R[10], R[10], "r10");
    CP(R[11], R[11], "r11");
    CP(R[12], R[12], "r12");
    CP(R[13], R[13], "r13");
    CP(R[14], R[14], "r14");
    CP(R[15], R[15], "r15");
    CP(R_fiq[0], R_fiq[0], "r_fiq8");
    CP(R_fiq[1], R_fiq[1], "r_fiq9");
    CP(R_fiq[2], R_fiq[2], "r_fiq10");
    CP(R_fiq[3], R_fiq[3], "r_fiq11");
    CP(R_fiq[4], R_fiq[4], "r_fiq12");
    CP(R_fiq[5], R_fiq[5], "r_fiq13");
    CP(R_fiq[6], R_fiq[6], "r_fiq14");
    CP(R_svc[0], R_svc[0], "r_svc13");
    CP(R_svc[1], R_svc[1], "r_svc14");
    CP(R_abt[0], R_abt[0], "r_abt13");
    CP(R_abt[1], R_abt[1], "r_abt14");
    CP(R_irq[0], R_irq[0], "r_irq13");
    CP(R_irq[1], R_irq[1], "r_irq14");
    CP(R_und[0], R_und[0], "r_und13");
    CP(R_und[1], R_und[1], "r_und14");
    all_passed &= cval_cpsr(ts->cpu.regs.cpsr_get(), ts->test.final.CPSR, ts->test.initial.CPSR, c_skip, (ts->test.initial.CPSR >> 4) & 1, ts->test.opcode);
    CP(SPSR_fiq, SPSR_fiq, "SPSR_fiq");
    CP(SPSR_svc, SPSR_svc, "SPSR_svc");
    CP(SPSR_abt, SPSR_abt, "SPSR_abt");
    CP(SPSR_irq, SPSR_irq, "SPSR_irq");
    CP(SPSR_und, SPSR_und, "SPSR_und");
    all_passed &= cval(ts->cpu.pipeline.opcode[0], final->pipeline[0], initial->pipeline[0], "%08llx", "pipeline0");
    all_passed &= cval(ts->cpu.pipeline.opcode[1], final->pipeline[1], initial->pipeline[1], "%08llx", "pipeline1");
    all_passed &= cval_access(ts->cpu.pipeline.access, final->access, initial->access, "%d", "access");
#undef CP
    return all_passed;
}

static char kkttr[3] = {'I', 'R', 'W'};
static u32 dopppt(char *ptr, size_t sz, transaction *t)
{
    char *m = ptr;

    m += snprintf(ptr, sz, "(%02d) %c.%c %06x:%08x/%d  ", t->cycle, kkttr[t->kind], t->size == 1 ? '1' : t->size == 2 ? '2' : '4', t->addr, t->data, t->access);
    return m - ptr;
}

static void pprint_transactions(arm7_test_transactions *ts, arm7_test_transactions *mts, arm7_test_struct *test)
{
    char buf[500];
    printf("\n---Transactions");
    printf("\n    Theirs (%02d)                             Mine (%02d)", ts->num, mts->num);
    //u32 bigger = MAX(ts->num, mts->num);
    i32 tsi = 0, mtsi = 0;
    while(1) {
        // Search for next tk_read or tk_write
        transaction *t1 = nullptr, *t2 = nullptr;
        for (i32 i = tsi; i < ts->num; i++) {
            transaction *t = &ts->items[i];
            if ((t->kind == IK_write) || (t->kind == IK_read) || (t->kind == IK_read_ins)) {
                t1 = t;
                tsi = i+1;
                break;
            }
        }
        for (i32 i = mtsi; i < mts->num; i++) {
            transaction *t = &mts->items[i];
            if ((t->kind == IK_write) || (t->kind == IK_read) || (t->kind == IK_read_ins)) {
                t2 = t;
                mtsi = i+1;
                break;
            }
        }
        char *ptr = buf;
        memset(ptr, 0, 200);
        if ((t1 != nullptr) && (t2 != nullptr)) {
            u32 c = t2->data;
            if (t1->data != t2->data) ptr += snprintf(ptr, sizeof(buf) - (ptr - buf),"!");
            else ptr += snprintf(ptr, sizeof(buf) - (ptr - buf), " ");
            if (t1->addr != t2->addr) ptr += snprintf(ptr, sizeof(buf) - (ptr - buf), "-");
            else ptr += snprintf(ptr, sizeof(buf) - (ptr - buf), " ");
        }
        else ptr += snprintf(ptr, sizeof(buf) - (ptr - buf), "  ");
        if (t1 == nullptr) {
            ptr += snprintf(ptr, sizeof(buf) - (ptr - buf), "                              ");
        }
        else {
            ptr += dopppt(ptr, sizeof(buf) - (ptr - buf), t1);
        }
        if (t2 != nullptr) {
            ptr += dopppt(ptr, sizeof(buf) - (ptr - buf), t2);
        }
        printf("\n%s", buf);
        if ((t1 == nullptr) && (t2 == nullptr)) break;
    }
}

static u32 do_test(arm7_test_struct *ts, const char*file, const char *fname, u32 c_skip) {
    FILE *f = fopen(file, "rb");
    if (f == nullptr) {
        printf("\nBAD FILE! %s", file);
        return 0;
    }
    fseek(f, 0, SEEK_END);
    u32 len = ftell(f);
    if (len > FILE_BUF_SIZE) {
        printf("\nFILE TOO BIG! %s", file);
        fclose(f);
        return 0;
    }

    fseek(f, 0, SEEK_SET);
    fread(filebuf, 1, len, f);
    fclose(f);

    u8 *ptr = (u8*)filebuf;
    u32 mn, numtests;
    mn = R32;
    numtests = R32;
    assert(mn == 0xD33DBAE0);

    for (u32 i = 0; i < numtests; i++) {
        ptr = decode_test(&ts->test, ptr);

        copy_state_to_cpu(&ts->cpu, &ts->test.initial);
        //printf("\n\nTEST NUM %d BASE ADDR:%08x  OPCODE:%08X", i, ts->test.base_addr, ts->test.opcodes[0]);
        ts->test.failed = 0;
        ts->trace_cycles = 0;
        ts->my_transactions.num = 0;
        ts->cycles_executing++;


        u32 topcode = ts->test.opcode;
        if (ts->cpu.regs.CPSR.T)
            ts->cpu.run_instruction<false>();
        else {
            //u32 opcode = ts->cpu.pipeline.opcode[0];
            u32 opcode_addr = ts->cpu.pipeline.addr[0];
            ts->cpu.pipeline.opcode[0] = ts->cpu.pipeline.opcode[1];
            ts->cpu.pipeline.addr[0] = ts->cpu.pipeline.addr[1];
            ts->cpu.regs.R[15] &= 0xFFFFFFFE;

            ts->cpu.pipeline.opcode[1] = ts->cpu.fetch_ins<4, true>();
            ts->cpu.pipeline.addr[1] = ts->cpu.regs.R[15];

            ARM32::arm32_cached_ins<ARM32::AT_ARM7TDMI, scheduler_t> ci;
            ts->cpu.cached_decode_arm32<false>(topcode, ci);
            if (ts->cpu.condition_passes(ci.cc))
                (ts->cpu.*ci.exec_debug)(ci);
            else {
                ts->cpu.regs.R[15] += 4;
                ts->cpu.pipeline.access = ARM32P_code | ARM32P_sequential;
            }
        }

        for (u32 j = 0; j < ts->test.transactions.num; j++) {
            transaction *t = &ts->test.transactions.items[j];
            if (t->visited == 0) {
                printf("\nWARNING UNVISITED TRANSACTION kind:%c addr:%08x sz:%d val:%08x", t->kind == 0 ? 'i' : (t->kind == 1 ? 'r' : 'w'), t->addr, t->size, t->data);
                ts->test.failed = 4;
            }
        }

        if ((!compare_state_to_cpu(ts, &ts->test.final, &ts->test.initial, c_skip)) || !compare_transactions(ts) || ts->test.failed) {
            printf("\n\nTest %d failed! %s opcode:%08x", i, fname, ts->test.opcode);
            jsm_string out{100};
            if (ts->test.initial.CPSR & 0x20) {
                ARM32::THUMBv4_disassemble(ts->test.opcode, &out, -1, nullptr);
            }
            else {
                ARM32::ARMv4_disassemble(ts->test.opcode, &out, -1, nullptr);
            }
            printf("\nDISASSEMBLY: %s", out.ptr);
            pprint_transactions(&ts->test.transactions, &ts->my_transactions, ts);
            pprint_CPSR("\nmine   :", ts->cpu.regs.cpsr_get());
            pprint_CPSR("\ntheirs :", ts->test.final.CPSR);
            pprint_CPSR("\ninitial:", ts->test.initial.CPSR);
            printf("\nTest failed...");
            printf("\n0 nonsequential");
            printf("\n1 sequential");
            printf("\n2 nonsequential code");
            printf("\n3 sequential code");
            return 0;
        }
    }

    return 1;
}

void test_arm7tdmi_cached()
{
    jsm_string yo{50};
    u64 blah;
    jsm_debug_read_trace rt;
    rt.read_trace_arm = &do_test_read_trace;

    arm7_test_struct ts(&blah);
    rt.ptr = &ts;

    ts.cpu.setup_tracing(&rt, &ts.trace_cycles, 0);
    ts.cpu.read_func8 = &read_test_cpu<1, false, false>;
    ts.cpu.read_func16 = &read_test_cpu<2, false, false>;
    ts.cpu.read_func32 = &read_test_cpu<4, false, false>;
    ts.cpu.write_func8 = &write_test_cpu<1, false>;
    ts.cpu.write_func16 = &write_test_cpu<2, false>;
    ts.cpu.write_func32 = &write_test_cpu<4, false>;
    ts.cpu.fetch_ins_func16 = &fetchins_test_cpu<2, false>;
    ts.cpu.fetch_ins_func32 = &fetchins_test_cpu<4, false>;

    ts.cpu.read_func8_debug = &read_test_cpu<1, true, false>;
    ts.cpu.read_func16_debug = &read_test_cpu<2, true, false>;
    ts.cpu.read_func32_debug = &read_test_cpu<4, true, false>;
    ts.cpu.write_func8_debug = &write_test_cpu<1, true>;
    ts.cpu.write_func16_debug = &write_test_cpu<2, true>;
    ts.cpu.write_func32_debug = &write_test_cpu<4, true>;
    ts.cpu.fetch_ins_func16_debug = &fetchins_test_cpu<2, true>;
    ts.cpu.fetch_ins_func32_debug = &fetchins_test_cpu<4, true>;

    ts.cpu.read_ptr = ts.cpu.write_ptr = ts.cpu.fetch_ptr = &ts;

    ts.cpu.setup_tracing(&rt, &ts.trace_cycles, 0);

    dbg_init();
    dbg_disable_trace();

    char PATH[500];
    construct_cpu_test_path(PATH, "ARM7TDMI", "", sizeof(PATH));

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
    }
    else {
        printf("\nCouldn't open the directory");
        return;
    }
#else
    DIR *dp;
    struct dirent *ep;
    dp = opendir(PATH);
    if (dp != nullptr) {
        while ((ep = readdir (dp)) != nullptr) {
            if (strstr(ep->d_name, ".json.bin") != nullptr) {
                snprintf(mfp[num_files], sizeof(mfp[num_files]), "%s/%s", PATH, ep->d_name);
                snprintf(mfn[num_files], sizeof(mfn[num_files]), "%s", ep->d_name);
                num_files++;
            }
        }
        closedir(dp);
    }
    else {
        printf("\nCouldn't open the directory");
        return;
    }
#endif
    printf("\nFound %d tests!", num_files);

    u32 completed_tests = 0;
    u32 nn = 45;
    u32 test_start = 0;
    filebuf = static_cast<char *>(malloc(FILE_BUF_SIZE));
    for (u32 i = test_start; i < num_files; i++) {
        u32 skip = 0;
        for (u32 j = 0; j < TEST_SKIPS_NUM; j++) {
            if (strcmp(mfn[i], test_skips[j]) == 0) {
                skip = 1;
                break;
            }
        }
        u32 c_skip = 0;
        for (u32 j = 0; j < C_SKIPS_NUM; j++) {
            if (strcmp(mfn[i], c_skips[j]) == 0) {
                c_skip = 1;
                break;
            }
        }
        if (skip) {
            printf("\nSkipping test %s", mfn[i]);
            continue;
        }

        printf("\nDoing test %s", mfn[i]);
        if (!do_test(&ts, mfp[i], mfn[i], c_skip)) break;
        if (completed_tests > nn) break;
        if (completed_tests >= nn) dbg_enable_trace();
        completed_tests++;
    }
    dbg_flush();
    printf("\n\nCompleted %d out of %d test succesfully! %d skips", completed_tests, num_files - TEST_SKIPS_NUM, TEST_SKIPS_NUM);
    printf("\nNUMBER FILES: %d", num_files);

   free(filebuf);
}