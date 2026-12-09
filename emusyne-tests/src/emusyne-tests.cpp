//
// Created on 1/25/2024.
//

#include <cstdio>
#include <cstring>

//#include "z80_drag_race.h"
#include "emusyne-tests.h"
#include "cpu-tests/spc700_tests.h"
#include "cpu-tests/cdp1802_tests.h"
//#include "cpu-tests/huc6280_tests.h"
#include "cpu-tests/sm83-tests.h"
#include "cpu-tests/z80-tests.h"
#include "cpu-tests/x86_tests.h"
#include "cpu-tests/x86_486_tests.h"
#include "cpu-tests/x86_fastmem_tests.h"
#include "cpu-tests/x86_native_tests.h"
//#include "cpu-test-generators/sh4_test_generator.h"
#include "cpu-tests/sh4-tests.h"
#include "cpu-tests/m6502_tests.h"
#include "cpu-tests/m680x0-tests.h"
/*#include "helper-tests/dasm-range-tests.h"
#include "cpu-tests/wdc65816_tests.h"
#include "helper-tests/scheduler-tests.h"*/
#include "cpu-tests/arm7tdmi_tests.h"
#include "cpu-tests/arm7tdmi_cached_tests.h"
#include "helpers/debug.h"
#include "cpu-tests/r3000_tests.h"
#include "cpu-tests/tlcs900h_tests.h"
//#include "helpers/bitbuffer.h"

#if 0 // unresolved external symbol bitbuf_read_bits referenced in function test_bitbuf
void test_bitbuf()
{
    struct bitbuf bb;
    bitbuf_init(&bb, 500, 1); // We're only going to test LSB-first

    bitbuf_write_bits(&bb, 10, 4);
    return;
    // Test writing to this thing
    char test_str[50] = "hello,world";
    u32 *p = (u32 *)test_str;
    bitbuf_write_bits(&bb, 32, *p);
    p++;
    bitbuf_write_bits(&bb, 32, *p);
    p++;
    bitbuf_write_bits(&bb, 32, *p);
    p++;
    printf("\nShould be 'hello,world': '%s'", (char *)bb.buf.data);

    bitbuf_clear(&bb);
    memset(&bb.buf.data, 0, bb.buf.len);

    char test_str2[50] = "0123456789ABCDE";
    p = (u32 *)test_str2;
    u32 shifts3[4][3] = { { 10, 3, 19}, {1, 1, 30}, {8, 10, 14}, {1, 30, 1}};
    for (u32 i = 0; i < 4; i++) {
        u32 a = *p;
        p++;
        u32 snum = 0;
        for (u32 j = 0; j < 3; j++) {
            bitbuf_write_bits(&bb, shifts3[i][j], a >> snum);
            snum += shifts3[i][j];
        }
    }

    printf("\nString should be '0123456789ABCDE': '%s'", (char *)bb.buf.data);


    char out_str[50] = {};
    // Now read back from that buffer strange numbers of bits
    //u32 strange_nums[10] = { 1, 10, 30, 5, 24, 7, 8, 2 };
    u32 strange_nums[10] = { 8, 8, 8, 8, 8, 8, 8, 8, 8, 8 };
    u32 bits_left = 128;
    struct bitbuf out;
    bitbuf_init(&out, bits_left, 1);
    u32 pos = 0;
    u32 bitpos = 0;
    while (bits_left > 0) {
        u32 todo = strange_nums[pos];
        pos = (pos + 1) % 10;
        if (todo > bits_left) todo = bits_left;
        u32 a = bitbuf_read_bits(&bb, bitpos, todo);
        bitbuf_write_bits(&out, todo, a);
        bitpos += todo;
        bits_left -= todo;
    }

    printf("\nShould be: '0123456789ABCDE', is: '%s'", (char *)out.buf.data);

    bitbuf_delete(&bb);
    bitbuf_delete(&out);
}
#endif

int main()
{
    dump_opcode_family_map_if_requested();
    coverage_audit_if_requested();
    dbg_init();
    dbg.do_debug = 1;
#if EMUSYNE_TESTS_X86
    if (getenv("PC_X86_DIRECTED_ONLY")) {
        test_x86_486();
        return 0;
    }
#if !defined(__APPLE__)
    if (getenv("PC_NATIVE_ONLY")) {
        return test_x86_native();
    }
#endif
    if (getenv("PC_X86_SST_ONLY")) { // 8088/80286/80386 SingleStepTests corpora only
        test_x86();
        return 0;
    }
    if (getenv("PC_FASTMEM_ONLY")) {
        test_x86_fastmem();
        return 0;
    }
#endif
    //test_cdp1802();
    // Left disabled; if it should run again, run it gated on !JOC_M68X_ONLY_GEN rather than
    // calling it unconditionally.
    //test_spc700();
    //test_wdc65816();
    //test_huc6280();
    //z80_drag_race();
    //test_scheduler();
    test_sm83();
    //test_z80();
    //generate_sh4();
    //generate_sh4_tests(); // NOTE: reicast tests superceded these
#if EMUSYNE_TESTS_X86
    test_x86_486();
    test_x86_fastmem();
#if defined(__APPLE__)
    const int native_status = 0; // el1-x86-native-tests
#else
    const int native_status = test_x86_native();
#endif
    test_x86();
#else
    const int native_status = 0; // no x86 CPUs in this build
#endif
    //test_sh4();   // enable + re-add sh4-tests.cpp to emusyne-tests/CMakeLists.txt to run the SH4 SST suite
    //test_m68000();
    // JOC_M68X_ONLY_GEN=68000|68010|68020|68040 (comma list ok) runs just those m68k suites
    // and skips spc700 -- with JOC_M68X_ONLY_FILE this iterates on one family in seconds.
    {
        const char *only_gen = getenv("JOC_M68X_ONLY_GEN");
        auto want = [only_gen](const char *g) { return !only_gen || strstr(only_gen, g); };
        if (want("68000")) { test_m680x0(); test_m680x0_speed(); }
        if (want("68010")) test_m68010();
        if (want("68020")) test_m68020();
        //if (want("68040")) { if (!getenv("JOC_SKIP_MMU_TEST")) test_m68040_mmu(); test_m68040(); }
    }
    //test_r3000();
    //test_bitbuf();
    //test_dasm_ranges();
    //test_nesm6502();
    //test_regular6502();
    //test_arm7tdmi();
    //test_arm7tdmi_cached();
    return native_status;
}
