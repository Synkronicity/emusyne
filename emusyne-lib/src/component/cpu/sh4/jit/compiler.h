#pragma once
#include <cassert>
#include <cstdlib>
#include <cstring>
#include "../sh4.h"
#include <cstdio>
#include <functional>
#include "helpers/int.h"
#include "helpers/dc_diag.h"
#include "helpers/mir_code_allocator.h"
#include "mir.h"
#include "mir-gen.h"
#include "../diagnostics/profiler.h"
#include "../timing.h"
#include "../interpreter/decode.h"

#include "abi.h"
#include "emitters.h"

namespace SH4 {
struct sh4_mir_seg { const u16 *ops; u32 nops; u32 pc; u32 off; void *blk; };
// An op that changes the FPSCR SZ/PR: FSCHG, LDS Rm,FPSCR, LDS.L @Rm+,FPSCR.
static inline bool sh4_slice_write(u16 op) { return op == 0xF3FD || (op & 0xF0FF) == 0x406A || (op & 0xF0FF) == 0x4066; }

struct sh4_mir {
    MIR_context_t ctx{};
    i32 seq{};
#if DC_JIT_PROFILE
    i32 dbg{};
#endif

    u64 (*bus_read)(void *cpu, u32 addr, u32 sz){};
    void (*bus_write)(void *cpu, u32 addr, u32 sz, u64 val){};
    void (*mark_dirty)(void *cpu, u32 ram_off){};
    void (*pref)(void *cpu, u32 addr){};
    f32 (*fsqrt_f)(f32){};
    f64 (*fsqrt_d)(f64){};
    const f32 *fsca_table{};
    void (*frchg)(void *cpu){};
    void (*ftrv)(void *cpu, u32 n){};
    void (*ldsfpscr)(void *cpu, u32 val){};
    void (*ldcsr)(void *cpu, u32 val){};
    void (*rte)(void *cpu){};
    void (*ldtlb)(void *cpu){};
    void (*fschg)(void *cpu){}; // FSCHG: ~FPSCR.SZ
    u32 (*xlate_rd)(void *cpu, u32 va, u32 fault_pc, u32 cell){};
    u32 (*xlate_wr)(void *cpu, u32 va, u32 fault_pc, u32 cell){};
    void *ram_ptr{};
    u8 (*bake_state)(u32){};
    bool hardlink{};
    bool hw_fastmem{};
    u8 timing{1};
    u8 icount{0};
    bool div_idioms{true};
    u32 last_div_idioms{};
    u32 clk_inv_q16{65536};
    bool cur_no_fastmem{};
    u8 regpin{};
    bool last_devirt{};
    u32 last_devirt_stub{};
    bool mmu_hostmem{};
    void *vamap_base{};
    u32 vamap_mask{};
    bool vamap_on{};
    bool dxl_on{};
    bool driver_vamap{};
    void *fm_base_v{};
    void *compiled_fi{};
    void *(*link_resolve)(void *cpu){};
    void *epi_native{};
    void *driver_entry{};
    u8 driver_regpin{255};
    u8 driver_rpbase{255};
    uintptr_t code_lo{0}, code_hi{0};

    [[nodiscard]] bool ready() const { return ctx != nullptr; }
    void init() {
        if (!ctx) {
            ctx = MIR_init2(nullptr, jsm::mir_code::sh4_allocator());
            MIR_gen_init(ctx);
            mir_emit_table_init();
            assert_emit_coverage();
        }
    }

    static void assert_emit_coverage() {
        i32 gaps = 0;
        for (i32 s = 0; s < 4; s++)
            for (u32 op = 0; op < 65536; op++)
                if (supported(static_cast<u16>(op), static_cast<u8>(s)) && !mir_emit[op]) {
                    if (gaps < 16) fprintf(stderr, "[sh4-mir] FATAL: op=%04x (slice %d) is supported() but has no mir_emit[] entry\n", op, s);
                    gaps++;
                }
        if (gaps) {
            fprintf(stderr, "[sh4-mir] FATAL: %d supported-but-unbound opcode/slice pairs -> silent miscompile. Aborting.\n", gaps);
            abort();
        }
    }

    void finish() {
        if (ctx) {
            MIR_gen_finish(ctx);
            MIR_finish(ctx);
            ctx = nullptr;
        }
    }

    void reset() {
        finish();
        driver_entry = nullptr;
        compiled_fi = nullptr;
        code_lo = code_hi = 0;
        init();
    }

    static bool supported(u16 op, u8 slice);

#ifndef SH4_EPI_SHARE
#define SH4_EPI_SHARE 1
#endif

    void *build_driver(const sh4_mir_layout &layout, const sh4_mir_dispatch &dispatch);

#if SH4_EPI_SHARE
    void *build_epi_handler(const sh4_mir_layout &layout, const sh4_mir_dispatch &dispatch);
#endif

    mir_block_fn compile_block(const u16 *opcodes, u32 nops, const sh4_mir_layout &layout, u32 end_pc, u8 entry_slice = 0, sh4_mir_link *lk = nullptr, bool mmu = false, bool nofast = false,
                               const sh4_mir_seg *xseg = nullptr, u32 nxseg = 0) {
        if (mmu && nofast) nxseg = 0;
        last_div_idioms = 0;
#ifdef DC_DIAG_JIT
        for (u32 k = 0; k < nops; k++) if (!supported(opcodes[k], entry_slice)) {
            static u16 keys[96]{};
            static u64 cnts[96]{};
            static i32 nk = 0;
            static u64 bails = 0;
            u16 o = opcodes[k], key = ((o & 0xF000) == 0xF000) ? static_cast<u16>(o & ((o & 0xF) == 0xD ? 0xF0FF : 0xF00F)) : static_cast<u16>(o & 0xF000);
            i32 j = 0;
            for (; j < nk; j++) if (keys[j] == key) break;
            if (j == nk && nk < 96) {
                keys[nk] = key;
                nk++;
            }
            if (j < 96) cnts[j]++;
            if (((++bails) & 0xFF) == 0) {
                fprintf(stderr, "[jit] bail-op histogram (slice%u, %llu bails):", entry_slice, static_cast<unsigned long long>(bails));
                for (i32 a = 0; a < nk; a++) fprintf(stderr, " %04x=%llu", keys[a], static_cast<unsigned long long>(cnts[a]));
                fprintf(stderr, "\n");
            }
            return nullptr;
        }
#else
        for (u32 k = 0; k < nops; k++) if (!supported(opcodes[k], entry_slice)) return nullptr;
#endif
        for (u32 q = 0; q < nxseg; q++) for (u32 k = 0; k < xseg[q].nops; k++) if (!supported(xseg[q].ops[k], entry_slice)) return nullptr;
        if (!ctx) init();

        bool cur_sz = (entry_slice >> 1) & 1;
        bool cur_pr = entry_slice & 1;

        auto scan_regs = [](u16 op, bool *rd, bool *wr) {
            u32 n = (op >> 8) & 0xF, m = (op >> 4) & 0xF;
            u16 f9 = op & 0xF00F, fb = op & 0xF0FF, fh = op & 0xFF00;
            if (op == 0x0000 || op == 0x0009 || op == 0x0008 || op == 0x0018 || op == 0x0028 || op == 0x0019 ||
                op == 0x0048 || op == 0x0058 || fb == 0x0093 || fb == 0x00A3 || fb == 0x00B3 ||
                op == 0x001B || (op & 0xFF00) == 0xC300 || op == 0xF3FD || op == 0xFBFD || op == 0x0038) { }
            else if (fh == 0xCC00 || fh == 0xCD00 || fh == 0xCE00 || fh == 0xCF00) { rd[0] = 1; }
            else if (fb == 0x406A) { rd[n] = 1; }
            else if (fb == 0x4066) { rd[n] = wr[n] = 1; }
            else if (fb == 0x00C3) {
                rd[0] = 1;
                rd[n] = 1;
            } else if (fb == 0x401B) { rd[n] = 1; }
            else if ((op & 0xF000) == 0xE000) { wr[n] = 1; }
            else if ((op & 0xF000) == 0xD000 || (op & 0xF000) == 0x9000) { wr[n] = 1; }
            else if ((op & 0xFF00) == 0xC700) { wr[0] = 1; }
            else if ((op & 0xF000) == 0x7000) { rd[n] = wr[n] = 1; }
            else if ((op & 0xF000) == 0x5000) {
                rd[m] = 1;
                wr[n] = 1;
            } else if ((op & 0xF000) == 0x1000) { rd[n] = rd[m] = 1; }
            else if (fh == 0x8800 || fh == 0xC800) { rd[0] = 1; }
            else if (fh == 0xC900 || fh == 0xCA00 || fh == 0xCB00) { rd[0] = wr[0] = 1; }
            else if (fh == 0x8400 || fh == 0x8500) {
                rd[m] = 1;
                wr[0] = 1;
            } else if (fh == 0x8000 || fh == 0x8100) {
                rd[m] = 1;
                rd[0] = 1;
            } else if (f9 == 0x6000 || f9 == 0x6001 || f9 == 0x6002) {
                rd[m] = 1;
                wr[n] = 1;
            } else if (f9 == 0x6004 || f9 == 0x6005 || f9 == 0x6006) {
                rd[m] = 1;
                wr[n] = 1;
                if (n != m) wr[m] = 1;
            } else if (f9 == 0x2000 || f9 == 0x2001 || f9 == 0x2002) { rd[n] = rd[m] = 1; }
            else if (f9 == 0x2004 || f9 == 0x2005 || f9 == 0x2006) {
                rd[n] = rd[m] = 1;
                wr[n] = 1;
            } else if (f9 == 0x000C || f9 == 0x000D || f9 == 0x000E) {
                rd[0] = rd[m] = 1;
                wr[n] = 1;
            } else if (f9 == 0x0004 || f9 == 0x0005 || f9 == 0x0006) { rd[0] = rd[n] = rd[m] = 1; }
            else if (f9 == 0x6003) {
                rd[m] = 1;
                wr[n] = 1;
            } else if (f9 == 0x300C || f9 == 0x3008 || f9 == 0x2009 || f9 == 0x200B || f9 == 0x200A ||
                     f9 == 0x300E || f9 == 0x300F || f9 == 0x300A || f9 == 0x300B ||
                     f9 == 0x400C || f9 == 0x400D || f9 == 0x3004) { rd[m] = rd[n] = wr[n] = 1; }
            else if (f9 == 0x2007) { rd[m] = rd[n] = 1; }
            else if (f9 == 0x2008) { rd[m] = rd[n] = 1; }
            else if (f9 == 0x6007 || f9 == 0x600B || f9 == 0x600A || f9 == 0x600C || f9 == 0x600D || f9 == 0x600E || f9 == 0x600F || f9 == 0x6008 || f9 == 0x6009) {
                rd[m] = 1;
                wr[n] = 1;
            } else if (f9 == 0x3000 || f9 == 0x3002 || f9 == 0x3003 || f9 == 0x3006 || f9 == 0x3007 || f9 == 0x200C) { rd[m] = rd[n] = 1; }
            else if (f9 == 0x0007 || f9 == 0x200F || f9 == 0x200E || f9 == 0x300D || f9 == 0x3005) { rd[m] = rd[n] = 1; }
            else if (f9 == 0x200D) {
                rd[m] = rd[n] = 1;
                wr[n] = 1;
            } else if (f9 == 0x000F || f9 == 0x400F) { rd[m] = rd[n] = wr[m] = wr[n] = 1; }
            else if (fb == 0x4011 || fb == 0x4015) { rd[n] = 1; }
            else if (fb == 0x0029) { wr[n] = 1; }
            else if (fb == 0x000A || fb == 0x001A || fb == 0x002A || fb == 0x005A) { wr[n] = 1; }
            else if (fb == 0x400A || fb == 0x401A || fb == 0x402A || fb == 0x405A) { rd[n] = 1; }
            else if (fb == 0x4002 || fb == 0x4012 || fb == 0x4022 || fb == 0x4052 ||
                     fb == 0x4006 || fb == 0x4016 || fb == 0x4026 || fb == 0x4056) { rd[n] = wr[n] = 1; }
            else if (fb == 0x0012) { wr[n] = 1; }
            else if (fb == 0x401E) { rd[n] = 1; }
            else if (fb == 0x4013 || fb == 0x4017) { rd[n] = wr[n] = 1; }
            else if (fb == 0x0002 || fb == 0x0022 || fb == 0x0032 || fb == 0x003A || fb == 0x0042 ||
                     fb == 0x00FA || fb == 0x006A) { wr[n] = 1; }
            else if (fb == 0x402E || fb == 0x403E || fb == 0x404E || fb == 0x40FA) { rd[n] = 1; }
            else if (fb == 0x4003 || fb == 0x4023 || fb == 0x4033 || fb == 0x4032 || fb == 0x4043 ||
                     fb == 0x40F2 || fb == 0x4062 ||
                     fb == 0x4027 || fb == 0x4037 || fb == 0x4047 || fb == 0x40F6) { rd[n] = wr[n] = 1; }
            else if ((op & 0xF08F) == 0x408E) { rd[n] = 1; }
            else if ((op & 0xF08F) == 0x0082) { wr[n] = 1; }
            else if ((op & 0xF08F) == 0x4087 || (op & 0xF08F) == 0x4083) { rd[n] = wr[n] = 1; }
            else if (fb == 0x400E) { rd[n] = 1; }
            else if (fb == 0x4007) { rd[n] = wr[n] = 1; }
            else if (fh == 0xC400 || fh == 0xC500 || fh == 0xC600) { wr[0] = 1; }
            else if (fh == 0xC000 || fh == 0xC100 || fh == 0xC200) { rd[0] = 1; }
            else if (fh == 0x8900 || fh == 0x8B00) { }
            else if ((op & 0xF000) == 0xA000 || (op & 0xF000) == 0xB000 || fh == 0x8D00 || fh == 0x8F00) { }
            else if (fb == 0x402B || fb == 0x400B || fb == 0x0023 || fb == 0x0003) { rd[n] = 1; }
            else if (fb == 0x0083) { rd[n] = 1; }
            else if (op == 0x000B) { }
            else if (op == 0x002B) { }
            else if (f9 == 0xF000 || f9 == 0xF001 || f9 == 0xF002 || f9 == 0xF003 || f9 == 0xF004 ||
                     f9 == 0xF005 || f9 == 0xF00C || f9 == 0xF00E) { }
            else if (fb == 0xF04D || fb == 0xF05D || fb == 0xF08D || fb == 0xF09D ||
                     fb == 0xF00D || fb == 0xF01D || fb == 0xF02D || fb == 0xF03D || fb == 0xF06D ||
                     fb == 0xF0AD || fb == 0xF0BD ||
                     fb == 0xF07D || fb == 0xF0ED || fb == 0xF0FD) { }
            else if (f9 == 0xF008) { rd[m] = 1; }
            else if (f9 == 0xF00A) { rd[n] = 1; }
            else if (f9 == 0xF009) { rd[m] = wr[m] = 1; }
            else if (f9 == 0xF00B) { rd[n] = wr[n] = 1; }
            else if (f9 == 0xF006) { rd[0] = rd[m] = 1; }
            else if (f9 == 0xF007) { rd[0] = rd[n] = 1; }
            else { rd[n] = wr[n] = 1; }
        };
        bool rd[16] = {}, wr[16] = {};
        for (u32 q = 0; q <= nxseg; q++) {
            const u16 *qo = q ? xseg[q - 1].ops : opcodes;
            const u32 qn = q ? xseg[q - 1].nops : nops;
            for (u32 k = 0; k < qn; k++) {
                bool kr[16] = {}, kw[16] = {};
                scan_regs(qo[k], kr, kw);
                for (i32 i = 0; i < 16; i++) {
                    rd[i] = rd[i] || kr[i];
                    wr[i] = wr[i] || kw[i];
                }
            }
        }

        i32 s = seq++;
        char nm[32], prn[32], pwn[32], pdn[32], bpn[32];
        snprintf(nm, sizeof nm, "sh4blk_%d", s);
        snprintf(prn, sizeof prn, "sh4pr_%d", s);
        snprintf(pwn, sizeof pwn, "sh4pw_%d", s);
        snprintf(pdn, sizeof pdn, "sh4pd_%d", s);
        snprintf(bpn, sizeof bpn, "sh4bp_%d", s);
        MIR_module_t mod = MIR_new_module(ctx, nm);
        MIR_type_t rrt = MIR_T_U64;
        MIR_item_t proto_r = MIR_new_proto(ctx, prn, 1, &rrt, 3, MIR_T_P, "cpu", MIR_T_U32, "a", MIR_T_U32, "s");
        MIR_item_t proto_w = MIR_new_proto(ctx, pwn, 0, nullptr, 4, MIR_T_P, "cpu", MIR_T_U32, "a", MIR_T_U32, "s", MIR_T_U64, "v");
        MIR_item_t proto_d = MIR_new_proto(ctx, pdn, 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_U32, "o");
        char ppn[32];
        snprintf(ppn, sizeof ppn, "sh4pref_%d", s);
        MIR_item_t proto_pref = MIR_new_proto(ctx, ppn, 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_U32, "addr");
        char pfc[32];
        snprintf(pfc, sizeof pfc, "sh4frchg_%d", s);
        MIR_item_t proto_frchg = MIR_new_proto(ctx, pfc, 0, nullptr, 1, MIR_T_P, "cpu");
        char pft[32];
        snprintf(pft, sizeof pft, "sh4ftrv_%d", s);
        MIR_item_t proto_ftrv = MIR_new_proto(ctx, pft, 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_U32, "n");
        char plf[32];
        snprintf(plf, sizeof plf, "sh4ldsf_%d", s);
        MIR_item_t proto_ldsf = MIR_new_proto(ctx, plf, 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_U32, "val");
        char plc[32];
        snprintf(plc, sizeof plc, "sh4ldcsr_%d", s);
        MIR_item_t proto_ldcsr = MIR_new_proto(ctx, plc, 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_U32, "val");
        char prt[32];
        snprintf(prt, sizeof prt, "sh4rte_%d", s);
        MIR_item_t proto_rte = MIR_new_proto(ctx, prt, 0, nullptr, 1, MIR_T_P, "cpu");
        char plt2[32];
        snprintf(plt2, sizeof plt2, "sh4ldtlb_%d", s);
        MIR_item_t proto_ldtlb = MIR_new_proto(ctx, plt2, 0, nullptr, 1, MIR_T_P, "cpu");
        char pfg[32];
        snprintf(pfg, sizeof pfg, "sh4fschg_%d", s);
        MIR_item_t proto_fschg = MIR_new_proto(ctx, pfg, 0, nullptr, 1, MIR_T_P, "cpu");
        char psn[32];
        snprintf(psn, sizeof psn, "sh4psq_%d", s);
        MIR_type_t fft = MIR_T_F;
        MIR_item_t proto_sqrt = MIR_new_proto(ctx, psn, 1, &fft, 1, MIR_T_F, "x");
        char pdsn[32];
        snprintf(pdsn, sizeof pdsn, "sh4pdsq_%d", s);
        MIR_type_t dft = MIR_T_D;
        MIR_item_t proto_sqrt_d = MIR_new_proto(ctx, pdsn, 1, &dft, 1, MIR_T_D, "x");
        char pln[32];
        snprintf(pln, sizeof pln, "sh4plk_%d", s);
        MIR_type_t plt = MIR_T_P;
        MIR_item_t proto_link = MIR_new_proto(ctx, pln, 1, &plt, 1, MIR_T_P, "cpu");
        char pxn[32];
        snprintf(pxn, sizeof pxn, "sh4px_%d", s);
        MIR_type_t xrt = MIR_T_U32;
        MIR_item_t proto_x = MIR_new_proto(ctx, pxn, 1, &xrt, 4, MIR_T_P, "cpu", MIR_T_U32, "va", MIR_T_U32, "fpc", MIR_T_U32, "cell");
        MIR_item_t blk_proto = MIR_new_proto(ctx, bpn, 0, nullptr, 0);
#if SH4_REFINE_STATS
        char prasn[32];
        snprintf(prasn, sizeof prasn, "sh4ras_%d", s);
        MIR_item_t proto_ras = MIR_new_proto(ctx, prasn, 0, nullptr, 2, MIR_T_U32, "kind", MIR_T_U32, "value");
#endif
        MIR_item_t func_item = MIR_new_func(ctx, nm, 0, nullptr, 0);
        MIR_func_t func = func_item->u.func;
        MIR_reg_t cpu = MIR_new_global_func_reg(ctx, func, MIR_T_I64, "gcpu", SH4_JIT_HR_CPU);
        MIR_reg_t gret = MIR_new_global_func_reg(ctx, func, MIR_T_I64, "gret", SH4_JIT_HR_RET);
        MIR_reg_t gnext = MIR_new_global_func_reg(ctx, func, MIR_T_I64, "gnext", SH4_JIT_HR_NEXT);
        MIR_reg_t tmp0 = MIR_new_func_reg(ctx, func, MIR_T_I64, "t0");
        MIR_reg_t tmp1 = MIR_new_func_reg(ctx, func, MIR_T_I64, "t1");
        MIR_reg_t tmp2 = MIR_new_func_reg(ctx, func, MIR_T_I64, "t2");
        MIR_reg_t tmp3 = MIR_new_func_reg(ctx, func, MIR_T_I64, "t3");
        MIR_reg_t taddr = MIR_new_func_reg(ctx, func, MIR_T_I64, "taddr");
        MIR_reg_t tval = MIR_new_func_reg(ctx, func, MIR_T_I64, "tval");
        MIR_reg_t tpa = MIR_new_func_reg(ctx, func, MIR_T_I64, "tpa");
        MIR_reg_t txa = MIR_new_func_reg(ctx, func, MIR_T_I64, "txa");
        MIR_reg_t tptr = MIR_new_func_reg(ctx, func, MIR_T_I64, "tptr");
        MIR_reg_t tmp_const = MIR_new_func_reg(ctx, func, MIR_T_I64, "tc");
        MIR_reg_t tfn = MIR_new_func_reg(ctx, func, MIR_T_I64, "tfn");
        MIR_reg_t tbr = MIR_new_func_reg(ctx, func, MIR_T_I64, "tbr");
        MIR_reg_t tmc = MIR_new_func_reg(ctx, func, MIR_T_I64, "tmc");
        MIR_reg_t tcka = MIR_new_func_reg(ctx, func, MIR_T_I64, "tcka");
        MIR_reg_t tcko = MIR_new_func_reg(ctx, func, MIR_T_I64, "tcko");
        MIR_reg_t tbit = MIR_new_func_reg(ctx, func, MIR_T_I64, "tbit");
        MIR_reg_t ft0 = MIR_new_func_reg(ctx, func, MIR_T_F, "ft0");
        MIR_reg_t ft1 = MIR_new_func_reg(ctx, func, MIR_T_F, "ft1");
        MIR_reg_t ft2 = MIR_new_func_reg(ctx, func, MIR_T_F, "ft2");
        MIR_reg_t fv[4];
        for (i32 i = 0; i < 4; i++) {
            char vn[8];
            snprintf(vn, sizeof vn, "fv%d", i);
            fv[i] = MIR_new_func_reg(ctx, func, MIR_T_F, vn);
        }
        MIR_reg_t dt0 = MIR_new_func_reg(ctx, func, MIR_T_D, "dt0");
        MIR_reg_t dt1 = MIR_new_func_reg(ctx, func, MIR_T_D, "dt1");
        MIR_reg_t dt2 = MIR_new_func_reg(ctx, func, MIR_T_D, "dt2");

        MIR_reg_t gpr_reg[16];
        u32 npin = regpin < sh4_rpin_max ? regpin : sh4_rpin_max;
        for (i32 i = 0; i < 16; i++) {
            char rn[8];
            if (sh4_rpinned(static_cast<u32>(i), npin)) {
                snprintf(rn, sizeof rn, "gR%d", i);
                gpr_reg[i] = MIR_new_global_func_reg(ctx, func, MIR_T_I64, rn, sh4_rpin_hr[static_cast<u32>(i) - sh4_rpin_base]);
            } else {
                snprintf(rn, sizeof rn, "r%d", i);
                gpr_reg[i] = MIR_new_func_reg(ctx, func, MIR_T_I64, rn);
            }
        }

        auto cpu_field = [&](i64 off) { return MIR_new_mem_op(ctx, MIR_T_I32, off, cpu, 0, 1); };
        auto reg_op = [&](MIR_reg_t x) { return MIR_new_reg_op(ctx, x); };
        auto int_op = [&](i64 v) { return MIR_new_int_op(ctx, v); };
        auto emit3 = [&](MIR_insn_code_t c, MIR_op_t d, MIR_op_t a, MIR_op_t b) { MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, c, d, a, b)); };
        auto emit2 = [&](MIR_insn_code_t c, MIR_op_t d, MIR_op_t a) { MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, c, d, a)); };
#if SH4_REFINE_STATS
        MIR_reg_t rst0 = MIR_new_func_reg(ctx, func, MIR_T_I64, "rst0"), rst1 = MIR_new_func_reg(ctx, func, MIR_T_I64, "rst1"),
                  rst2 = MIR_new_func_reg(ctx, func, MIR_T_I64, "rst2");
        auto stat = [&](u64 *counter, i64 n = 1) {
            if (!n) return;
            emit2(MIR_MOV, reg_op(rst0), int_op(reinterpret_cast<i64>(counter)));
            emit2(MIR_MOV, reg_op(rst1), MIR_new_mem_op(ctx, MIR_T_I64, 0, rst0, 0, 1));
            emit3(MIR_ADD, reg_op(rst1), reg_op(rst1), int_op(n));
            emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, rst0, 0, 1), reg_op(rst1));
        };
        g_refine.compiled.fetch_add(1, std::memory_order_relaxed);
        if (cur_no_fastmem) g_refine.compiled_demoted.fetch_add(1, std::memory_order_relaxed);
        if (mmu) g_refine.compiled_mmu.fetch_add(1, std::memory_order_relaxed);
#define SH4_STAT(...) stat(__VA_ARGS__)
#else
#define SH4_STAT(...) ((void)0)
#endif
        auto gpr = [&](u32 i) { return reg_op(gpr_reg[i]); };
        auto pin_csync_pre = [&] {
            for (u32 p2 = SH4_JIT_RPIN_NCALLEE; p2 < npin; p2++) {
                u32 gi = sh4_rpin_base + p2;
                emit2(MIR_MOV, cpu_field(layout.r + static_cast<i64>(gi) * 4), gpr(gi));
            }
        };
        auto pin_csync_post = [&] {
            for (u32 p2 = SH4_JIT_RPIN_NCALLEE; p2 < npin; p2++) {
                u32 gi = sh4_rpin_base + p2;
                emit2(MIR_MOV, gpr(gi), cpu_field(layout.r + static_cast<i64>(gi) * 4));
            }
        };
        auto log_imm = [&](MIR_insn_code_t c, MIR_op_t d, MIR_op_t a, i64 v) {
            emit2(MIR_MOV, reg_op(tmp3), int_op(v));
            emit3(c, d, a, reg_op(tmp3));
        };
        auto store_sr_t = [&](MIR_reg_t tv) {
            emit2(MIR_MOV, reg_op(tmp2), cpu_field(layout.sr));
            emit3(MIR_ANDS, reg_op(tmp2), reg_op(tmp2), int_op(-2));
            emit3(MIR_ORS, reg_op(tmp2), reg_op(tmp2), reg_op(tv));
            emit2(MIR_MOV, cpu_field(layout.sr), reg_op(tmp2));
        };
        auto FRf = [&](u32 i) { return MIR_new_mem_op(ctx, MIR_T_F, layout.fb0 + static_cast<i64>((i ^ 1) * 4), cpu, 0, 1); };
        auto FRu = [&](u32 i) { return MIR_new_mem_op(ctx, MIR_T_U32, layout.fb0 + static_cast<i64>((i ^ 1) * 4), cpu, 0, 1); };
        auto XFf = [&](u32 i) { return MIR_new_mem_op(ctx, MIR_T_F, layout.fb1 + static_cast<i64>((i ^ 1) * 4), cpu, 0, 1); };
        auto DRX = [&](u32 field) { return MIR_new_mem_op(ctx, MIR_T_I64, ((field & 1) ? layout.fb1 : layout.fb0) + static_cast<i64>(field >> 1) * 8, cpu, 0, 1); };
        auto DRf = [&](u32 i) { return MIR_new_mem_op(ctx, MIR_T_D, layout.fb0 + static_cast<i64>(i) * 8, cpu, 0, 1); };
        auto DRu = [&](u32 i) { return MIR_new_mem_op(ctx, MIR_T_I64, layout.fb0 + static_cast<i64>(i) * 8, cpu, 0, 1); };

        const bool blk_fastmem = hw_fastmem && !cur_no_fastmem;
        const bool blk_hostmem = mmu_hostmem && !cur_no_fastmem;
        MIR_reg_t tbase = blk_fastmem ? MIR_new_func_reg(ctx, func, MIR_T_I64, "tbase") : 0;
        bool base_done = false;
        auto host_base = [&](void *v) {
            if (!base_done) {
                emit2(MIR_MOV, reg_op(tbase), int_op(reinterpret_cast<i64>(v)));
                base_done = true;
            }
            return tbase;
        };
        auto mem_ty = [&](i32 sz) { return sz == 1 ? MIR_T_U8 : sz == 2 ? MIR_T_U16 : MIR_T_U32; };
        auto ram_chk = [&](MIR_reg_t addr, MIR_label_t Lram) {
            emit2(MIR_MOV, reg_op(tmp_const), int_op(0x1FFF'FFFF));
            emit3(MIR_AND, reg_op(tpa), reg_op(addr), reg_op(tmp_const));
            emit2(MIR_MOV, reg_op(tmp_const), int_op(0x0C00'0000));
            emit3(MIR_SUB, reg_op(tptr), reg_op(tpa), reg_op(tmp_const));
            emit2(MIR_MOV, reg_op(tmp_const), int_op(0x0200'0000));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_UBLT, MIR_new_label_op(ctx, Lram), reg_op(tptr), reg_op(tmp_const)));
        };
        auto ram_host_ptr = [&] {
            emit2(MIR_MOV, reg_op(tmp_const), int_op(0x00FF'FFFF));
            emit3(MIR_AND, reg_op(tpa), reg_op(tpa), reg_op(tmp_const));
            emit2(MIR_MOV, reg_op(tptr), MIR_new_mem_op(ctx, MIR_T_I64, layout.ram_base, cpu, 0, 1));
            emit3(MIR_ADD, reg_op(tptr), reg_op(tptr), reg_op(tpa));
        };
        u32 cur_cell = 0;
        u32 blk_start = lk ? lk->start_pc : 0;
        u32 cp_kmask = 0;
        u32 cp_kval[16] = {};
        bool cp_avalid = false;
        u32 cp_addr = 0;
        auto cp_is_ram = [](u32 a) {
            return (a >> 29) != 7u && ((a & 0x1FFF'FFFFu) - 0x0C00'0000u) < 0x0200'0000u;
        };
        auto cp_lit_read = [&](u32 addr, i32 szl, u32 &out) -> bool {
            if (mmu || !ram_ptr || !bake_state) return false;
            u32 pa = addr & 0x1FFF'FFFFu;
            if (pa - 0x0C00'0000u >= 0x0200'0000u) return false;
            u32 off = pa & 0x00FF'FFFFu;
            if (bake_state(off) != 1) return false;
            const u8 *pp = static_cast<const u8 *>(ram_ptr) + off;
            out = (szl == 2) ? static_cast<u32>(static_cast<i32>(static_cast<i16>(*reinterpret_cast<const u16 *>(pp))))
                             : *reinterpret_cast<const u32 *>(pp);
            return true;
        };
        auto cp_step = [&](u16 op, u32 pc) {
            auto kn = [&](u32 r) { return (cp_kmask >> r) & 1u; };
            u32 n = (op >> 8) & 0xF, m = (op >> 4) & 0xF;
            u16 hi = op & 0xF000;
            cp_avalid = false;
            auto setA = [&](bool ok, u32 a) {
                if (ok) {
                    cp_avalid = true;
                    cp_addr = a;
                }
            };
            if (hi == 0x9000) setA(true, pc + 4 + ((op & 0xFFu) << 1)); // MOV.W @(disp,PC)
            else if (hi == 0xD000) setA(true, ((pc & ~3u) + 4) + ((op & 0xFFu) << 2)); // MOV.L @(disp,PC)
            else if (hi == 0x6000 && (op & 0xF) <= 2) setA(kn(m), cp_kval[m]); // MOV.x @Rm,Rn
            else if (hi == 0x6000 && (op & 0xF) >= 4 && (op & 0xF) <= 6) setA(kn(m), cp_kval[m]); // @Rm+
            else if (hi == 0x2000 && (op & 0xF) <= 2) setA(kn(n), cp_kval[n]); // MOV.x Rm,@Rn
            else if (hi == 0x2000 && (op & 0xF) >= 4 && (op & 0xF) <= 6) setA(kn(n), cp_kval[n] - (1u << ((op & 0xF) - 4))); // @-Rn
            else if (hi == 0x5000) setA(kn(m), cp_kval[m] + ((op & 0xFu) << 2)); // MOV.L @(disp,Rm),Rn
            else if (hi == 0x1000) setA(kn(n), cp_kval[n] + ((op & 0xFu) << 2)); // MOV.L Rm,@(disp,Rn)
            else if (hi == 0x0000 && (op & 0xF) >= 0xC && (op & 0xF) <= 0xE) setA(kn(m) && kn(0), cp_kval[m] + cp_kval[0]); // @(R0,Rm) ld
            else if (hi == 0x0000 && (op & 0xF) >= 0x4 && (op & 0xF) <= 0x6) setA(kn(n) && kn(0), cp_kval[n] + cp_kval[0]); // @(R0,Rn) st
            else if ((op & 0xFF00) == 0x8400 || (op & 0xFF00) == 0x8500) setA(kn(m), cp_kval[m] + ((op & 0xFu) << ((op >> 8) & 1))); // @(disp,Rm),R0
            else if ((op & 0xFF00) == 0x8000 || (op & 0xFF00) == 0x8100) setA(kn(m), cp_kval[m] + ((op & 0xFu) << ((op >> 8) & 1))); // R0,@(disp,Rn)
            else if (hi == 0xF000 && (op & 0xF) >= 6 && (op & 0xF) <= 0xB) { // FMOV mem forms
                u32 lo = op & 0xF;
                if (lo == 6) setA(kn(m) && kn(0), cp_kval[m] + cp_kval[0]); // FMOV @(R0,Rm),FRn
                else if (lo == 7) setA(kn(n) && kn(0), cp_kval[n] + cp_kval[0]); // FMOV FRm,@(R0,Rn)
                else if (lo == 8 || lo == 9) setA(kn(m), cp_kval[m]); // FMOV @Rm(+),FRn
                else if (lo == 0xA) setA(kn(n), cp_kval[n]); // FMOV FRm,@Rn
                /* FMOV FRm,@-Rn: the pre-decrement is 4 or 8 bytes depending on live FPSCR.SZ */
            }
            u32 old_kmask = cp_kmask;
            u32 old_n = cp_kval[n], old_m = cp_kval[m];
            bool kr[16] = {}, kw[16] = {};
            scan_regs(op, kr, kw);
            for (i32 i = 0; i < 16; i++) if (kw[i]) cp_kmask &= ~(1u << i);
            if (hi == 0xE000) {
                cp_kval[n] = static_cast<u32>(static_cast<i32>(static_cast<i8>(op & 0xFF)));
                cp_kmask |= 1u << n;
            } else if (hi == 0x7000) {
                if (old_kmask & (1u << n)) {
                    cp_kval[n] = old_n + static_cast<u32>(static_cast<i32>(static_cast<i8>(op & 0xFF)));
                    cp_kmask |= 1u << n;
                }
            } else if (hi == 0x6000 && (op & 0xF) == 3) {
                if (old_kmask & (1u << m)) {
                    cp_kval[n] = old_m;
                    cp_kmask |= 1u << n;
                }
            } else if ((op & 0xFF00) == 0xC700) { // MOVA
                cp_kval[0] = (pc & ~3u) + 4 + ((op & 0xFFu) << 2);
                cp_kmask |= 1u;
            } else if (hi == 0x9000) {
                u32 v;
                if (cp_lit_read(pc + 4 + ((op & 0xFFu) << 1), 2, v)) {
                    cp_kval[n] = v;
                    cp_kmask |= 1u << n;
                }
            } else if (hi == 0xD000) {
                u32 v;
                if (cp_lit_read(((pc & ~3u) + 4) + ((op & 0xFFu) << 2), 4, v)) {
                    cp_kval[n] = v;
                    cp_kmask |= 1u << n;
                }
            } else if ((op & 0xF0FF) == 0x4008) {
                if (old_kmask & (1u << n)) {
                    cp_kval[n] = old_n << 2;
                    cp_kmask |= 1u << n;
                }
            } else if ((op & 0xF0FF) == 0x4018) {
                if (old_kmask & (1u << n)) {
                    cp_kval[n] = old_n << 8;
                    cp_kmask |= 1u << n;
                }
            } else if ((op & 0xF0FF) == 0x4028) {
                if (old_kmask & (1u << n)) {
                    cp_kval[n] = old_n << 16;
                    cp_kmask |= 1u << n;
                }
            } else if (hi == 0x6000 && (op & 0xF) >= 4 && (op & 0xF) <= 6) {
                if (old_kmask & (1u << m)) {
                    cp_kval[m] = old_m + (1u << ((op & 0xF) - 4));
                    cp_kmask |= 1u << m;
                }
            } else if (hi == 0x2000 && (op & 0xF) >= 4 && (op & 0xF) <= 6) {
                if (old_kmask & (1u << n)) {
                    cp_kval[n] = old_n - (1u << ((op & 0xF) - 4));
                    cp_kmask |= 1u << n;
                }
            }
        };
        MIR_reg_t tbaseh = MIR_new_func_reg(ctx, func, MIR_T_I64, "tbaseh");
        bool baseh_done = false;
        auto host_base_hi = [&]() {
            if (!baseh_done) {
                emit2(MIR_MOV, reg_op(tbaseh), int_op(reinterpret_cast<i64>(fm_base_v) + 0x1'0000'0000ll));
                baseh_done = true;
            }
            return tbaseh;
        };
        MIR_label_t Lexit = MIR_new_label(ctx);
        MIR_label_t Lfault = MIR_new_label(ctx);
        bool wrote_t = false;
        bool dirty_t = false;
        bool dirty_r[16] = {};
        auto flush_dirty_regs = [&] {
            [[maybe_unused]] i64 spilled = 0;
            for (i32 i = 0; i < 16; i++) if (dirty_r[i]) {
                emit2(MIR_MOV, cpu_field(layout.r + static_cast<i64>(i) * 4), gpr(i));
                dirty_r[i] = false;
                spilled++;
            }
            SH4_STAT(&g_refine.spill_regs, spilled);
        };
        auto flush_dirty_t = [&] {
            if (!dirty_t) return;
            SH4_STAT(&g_refine.spill_t);
            emit2(MIR_MOV, reg_op(tmp2), cpu_field(layout.sr));
            emit3(MIR_ANDS, reg_op(tmp2), reg_op(tmp2), int_op(-2));
            emit3(MIR_ORS, reg_op(tmp2), reg_op(tmp2), reg_op(tbit));
            emit2(MIR_MOV, cpu_field(layout.sr), reg_op(tmp2));
            dirty_t = false;
        };
        auto is_delayed_branch = [](u16 o) {
            return (o & 0xF000) == 0xA000 || (o & 0xF000) == 0xB000 ||
                   (o & 0xFF00) == 0x8D00 || (o & 0xFF00) == 0x8F00 ||
                   (o & 0xF0FF) == 0x402B || (o & 0xF0FF) == 0x400B ||
                   (o & 0xF0FF) == 0x0023 || (o & 0xF0FF) == 0x0003 || o == 0x000B;
        };
        constexpr u32 no_staged_fault_pc = 0xFFFF'FFFFu;
        u32 staged_fault_pc = no_staged_fault_pc;
        auto fault_pc_for_cell = [&] {
            return (nops >= 2 && cur_cell == nops - 1 && is_delayed_branch(opcodes[nops - 2]))
                        ? static_cast<u32>(blk_start + (nops - 2) * 2) : static_cast<u32>(blk_start + cur_cell * 2);
        };
        auto stage_fault_pc = [&] {
            u32 fpc = fault_pc_for_cell();
            if (staged_fault_pc == fpc) return;
            SH4_STAT(&g_refine.fault_pc);
            emit2(MIR_MOV, reg_op(tmp_const), int_op(static_cast<i64>(fpc)));
            emit2(MIR_MOV, cpu_field(layout.mmu_fault_pc), reg_op(tmp_const));
            staged_fault_pc = fpc;
        };
        auto emit_xlate = [&](MIR_reg_t addr, bool is_write) {
            flush_dirty_regs();
            flush_dirty_t();
            MIR_label_t Lxc = MIR_new_label(ctx), Lxd = MIR_new_label(ctx);
            MIR_reg_t va_r = addr;
            SH4_STAT(&g_refine.acc_xlate);
            if (dxl_on) {
                va_r = txa;
                emit2(MIR_MOV, reg_op(txa), reg_op(addr));
                i64 dxl = is_write ? layout.dxl_write : layout.dxl_read;
                emit3(MIR_URSH, reg_op(tmp_const), reg_op(txa), int_op(10));
                emit3(MIR_AND, reg_op(tmp_const), reg_op(tmp_const), int_op(255));
                emit3(MIR_LSH, reg_op(tmp_const), reg_op(tmp_const), int_op(4));
                emit2(MIR_MOV, reg_op(tpa), MIR_new_mem_op(ctx, MIR_T_U32, dxl + 0, cpu, tmp_const, 1));
                emit3(MIR_URSH, reg_op(tptr), reg_op(txa), int_op(10));
                emit3(MIR_AND, reg_op(tptr), reg_op(tptr), int_op(0x3F'FFFF));
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, MIR_T_U32, layout.pteh, cpu, 0, 1));
                emit3(MIR_AND, reg_op(tval), reg_op(tval), int_op(0xFF));
                emit3(MIR_LSH, reg_op(tval), reg_op(tval), int_op(22));
                emit3(MIR_OR, reg_op(tptr), reg_op(tptr), reg_op(tval));
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, MIR_T_U32, layout.sr, cpu, 0, 1));
                emit3(MIR_AND, reg_op(tval), reg_op(tval), int_op(0x4000'0000));
                emit3(MIR_OR, reg_op(tptr), reg_op(tptr), reg_op(tval)); // SR.MD (bit 30)
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lxc), reg_op(tpa), reg_op(tptr)));
                emit2(MIR_MOV, reg_op(tpa), MIR_new_mem_op(ctx, MIR_T_U32, dxl + 4, cpu, tmp_const, 1));
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, MIR_T_U32, layout.tlb_epoch, cpu, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lxc), reg_op(tpa), reg_op(tval)));
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, MIR_T_I32, dxl + 8, cpu, tmp_const, 1));
                emit3(MIR_ADD, reg_op(txa), reg_op(txa), reg_op(tval));
                emit2(MIR_UEXT32, reg_op(txa), reg_op(txa));
                SH4_STAT(&g_refine.acc_xlate_hit);
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lxd)));
            }
            MIR_append_insn(ctx, func_item, Lxc);
            emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(is_write ? xlate_wr : xlate_rd)));
            u32 fpc = fault_pc_for_cell();
            pin_csync_pre();
            MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 7, MIR_new_ref_op(ctx, proto_x), reg_op(tfn), reg_op(txa), reg_op(cpu), reg_op(va_r), int_op(static_cast<i64>(fpc)), int_op(static_cast<i64>(cur_cell))));
            pin_csync_post();
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lfault), reg_op(txa), int_op(0)));
            MIR_append_insn(ctx, func_item, Lxd);
        };
        auto win_ptr = [&](MIR_reg_t addr) {
            flush_dirty_regs();
            flush_dirty_t();
            stage_fault_pc();
            SH4_STAT(&g_refine.acc_window);
            emit2(MIR_UEXT32, reg_op(tpa), reg_op(addr));
            emit2(MIR_MOV, reg_op(tptr), MIR_new_mem_op(ctx, MIR_T_I64, layout.mmu_win_base, cpu, 0, 1));
            emit3(MIR_ADD, reg_op(tptr), reg_op(tptr), reg_op(tpa));
        };
        // 0x7C000000-0x7FFFFFFF is the operand cache in RAM mode: OIX=0 -> ((a&0x2000)>>1)|(a&0xFFF),
        // OIX=1 -> ((a&0x02000000)>>13)|(a&0xFFF).
        auto emit_oc_idx = [&](MIR_reg_t a, MIR_label_t Lmiss) {
            emit3(MIR_AND, reg_op(tmp_const), reg_op(a), int_op(0xFC00'0000));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lmiss), reg_op(tmp_const), int_op(0x7C00'0000)));
            MIR_label_t Loix1 = MIR_new_label(ctx), Lidx = MIR_new_label(ctx);
            emit2(MIR_MOV, reg_op(tmp_const), MIR_new_mem_op(ctx, MIR_T_U32, layout.ccr, cpu, 0, 1));
            emit3(MIR_ANDS, reg_op(tmp_const), reg_op(tmp_const), int_op(0x80)); // CCR.OIX
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Loix1), reg_op(tmp_const), int_op(0)));
            emit3(MIR_AND, reg_op(tmp_const), reg_op(a), int_op(0x2000));
            emit3(MIR_URSH, reg_op(tmp_const), reg_op(tmp_const), int_op(1));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lidx)));
            MIR_append_insn(ctx, func_item, Loix1);
            emit3(MIR_AND, reg_op(tmp_const), reg_op(a), int_op(0x0200'0000));
            emit3(MIR_URSH, reg_op(tmp_const), reg_op(tmp_const), int_op(13));
            MIR_append_insn(ctx, func_item, Lidx);
            emit3(MIR_AND, reg_op(tpa), reg_op(a), int_op(0xFFF));
            emit3(MIR_OR, reg_op(tmp_const), reg_op(tmp_const), reg_op(tpa));
            emit3(MIR_ADD, reg_op(tmp_const), reg_op(tmp_const), reg_op(cpu));
        };
        auto emit_load = [&](MIR_reg_t addr, i32 sz, MIR_reg_t dst) {
            if (blk_hostmem) {
                if (cp_avalid && cp_is_ram(cp_addr)) {
                    u64 xo = cp_addr;
                    if (xo < 0x7FFF'F000ull) {
                        flush_dirty_regs();
                        flush_dirty_t();
                        stage_fault_pc();
                        SH4_STAT(&g_refine.acc_window_cf);
                        emit2(MIR_MOV, reg_op(tptr), MIR_new_mem_op(ctx, MIR_T_I64, layout.mmu_win_base, cpu, 0, 1));
                        emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(sz), static_cast<i64>(xo), tptr, 0, 1));
                        if (sz == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
                        else if (sz == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
                        else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
                        return;
                    }
                }
                win_ptr(addr);
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(sz), 0, tptr, 0, 1));
                if (sz == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
                else if (sz == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
                else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
                return;
            }
            MIR_reg_t a = addr;
            if (mmu) {
                emit_xlate(addr, false);
                a = txa;
            }
            if (nofast) {
                emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(bus_read)));
                pin_csync_pre();
                MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_r), reg_op(tfn), reg_op(tval), reg_op(cpu), reg_op(a), int_op(sz)));
                pin_csync_post();
                if (sz == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
                else if (sz == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
                else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
                return;
            }
            if (blk_fastmem) {
                if (cp_avalid && cp_is_ram(cp_addr)) {
                    MIR_reg_t bb = (cp_addr < 0x8000'0000u) ? host_base(fm_base_v) : host_base_hi();
                    i64 dsp = (cp_addr < 0x8000'0000u) ? static_cast<i64>(cp_addr) : static_cast<i64>(cp_addr) - 0x1'0000'0000ll;
                    SH4_STAT(&g_refine.acc_fastmem_cf);
                    emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(sz), dsp, bb, 0, 1));
                    if (sz == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
                    else if (sz == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
                    else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
                    return;
                }
                SH4_STAT(&g_refine.acc_fastmem);
                emit2(MIR_UEXT32, reg_op(tpa), reg_op(a));
                emit3(MIR_ADD, reg_op(tptr), reg_op(host_base(fm_base_v)), reg_op(tpa));
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(sz), 0, tptr, 0, 1));
                if (sz == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
                else if (sz == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
                else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
                return;
            }
            MIR_label_t Lram = MIR_new_label(ctx), Ldone = MIR_new_label(ctx);
            ram_chk(a, Lram);
            if (!mmu) {
                MIR_label_t Lcall = MIR_new_label(ctx);
                emit_oc_idx(a, Lcall);
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(sz), layout.oc, tmp_const, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldone)));
                MIR_append_insn(ctx, func_item, Lcall);
            }
            SH4_STAT(&g_refine.acc_dem_bus);
            emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(bus_read)));
            pin_csync_pre();
            MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_r), reg_op(tfn), reg_op(tval), reg_op(cpu), reg_op(a), int_op(sz)));
            pin_csync_post();
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldone)));
            MIR_append_insn(ctx, func_item, Lram);
            SH4_STAT(&g_refine.acc_dem_ram);
            ram_host_ptr();
            emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(sz), 0, tptr, 0, 1));
            MIR_append_insn(ctx, func_item, Ldone);
            if (sz == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
            else if (sz == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
            else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
        };
        auto emit_store = [&](MIR_reg_t addr, i32 sz, MIR_reg_t val) {
            if (blk_hostmem) {
                if (cp_avalid && cp_is_ram(cp_addr)) {
                    u64 xo = cp_addr;
                    if (xo < 0x7FFF'F000ull) {
                        flush_dirty_regs();
                        flush_dirty_t();
                        stage_fault_pc();
                        SH4_STAT(&g_refine.acc_window_cf);
                        emit2(MIR_MOV, reg_op(tptr), MIR_new_mem_op(ctx, MIR_T_I64, layout.mmu_win_base, cpu, 0, 1));
                        emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(sz), static_cast<i64>(xo), tptr, 0, 1), reg_op(val));
                        return;
                    }
                }
                MIR_label_t Lsq{}, Lsd{};
                if (sz == 4) {
                    Lsq = MIR_new_label(ctx);
                    Lsd = MIR_new_label(ctx);
                    if (mmu) {
                        flush_dirty_regs();
                        flush_dirty_t();
                    }
                    emit3(MIR_AND, reg_op(tmp_const), reg_op(addr), int_op(0xFC00'0000));
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lsq), reg_op(tmp_const), int_op(0xE000'0000)));
                    staged_fault_pc = no_staged_fault_pc;
                }
                win_ptr(addr);
                emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(sz), 0, tptr, 0, 1), reg_op(val));
                if (sz == 4) {
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lsd)));
                    MIR_append_insn(ctx, func_item, Lsq);
                    // With the MMU on, an SQ store is TLB-checked like any data write: protection, initial page
                    // write, miss.
                    MIR_reg_t sqa = addr;
                    if (mmu && dxl_on) {
                        emit_xlate(addr, true);
                        sqa = txa;
                    }
                    emit3(MIR_AND, reg_op(tpa), reg_op(sqa), int_op(0x20));
                    emit3(MIR_ADD, reg_op(tpa), reg_op(tpa), reg_op(cpu));
                    emit3(MIR_AND, reg_op(tmp_const), reg_op(sqa), int_op(0x1F));
                    emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_U32, layout.sq, tpa, tmp_const, 1), reg_op(val));
                    MIR_append_insn(ctx, func_item, Lsd);
                    staged_fault_pc = no_staged_fault_pc;
                }
                return;
            }
            MIR_reg_t a = addr;
            if (mmu) {
                emit_xlate(addr, true);
                a = txa;
            }
            if (nofast) {
                emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(bus_write)));
                pin_csync_pre();
                MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_w), reg_op(tfn), reg_op(cpu), reg_op(a), int_op(sz), reg_op(val)));
                pin_csync_post();
                return;
            }
            if (blk_fastmem) {
                if (cp_avalid && cp_is_ram(cp_addr)) {
                    MIR_reg_t bb = (cp_addr < 0x8000'0000u) ? host_base(fm_base_v) : host_base_hi();
                    i64 dsp = (cp_addr < 0x8000'0000u) ? static_cast<i64>(cp_addr) : static_cast<i64>(cp_addr) - 0x1'0000'0000ll;
#if DC_CF_VERIFY
                    {
                        emit2(MIR_UEXT32, reg_op(tpa), reg_op(addr));
                        emit3(MIR_ADD, reg_op(tptr), reg_op(host_base(fm_base_v)), reg_op(tpa));
                        emit3(MIR_ADD, reg_op(tmp3), reg_op(bb), int_op(dsp));
                        MIR_label_t Lok = MIR_new_label(ctx);
                        MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lok), reg_op(tptr), reg_op(tmp3)));
                        emit2(MIR_MOV, reg_op(tmp_const), int_op(reinterpret_cast<i64>(&g_cf_mismatch)));
                        emit2(MIR_MOV, reg_op(tmp3), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmp_const, 0, 1));
                        emit3(MIR_ADD, reg_op(tmp3), reg_op(tmp3), int_op(1));
                        emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, tmp_const, 0, 1), reg_op(tmp3));
                        emit2(MIR_MOV, reg_op(tmp_const), int_op(reinterpret_cast<i64>(&g_cf_mm_op)));
                        emit2(MIR_MOV, reg_op(tmp3), int_op(static_cast<i64>(opcodes[cur_cell])));
                        emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_U32, 0, tmp_const, 0, 1), reg_op(tmp3));
                        emit2(MIR_MOV, reg_op(tmp_const), int_op(reinterpret_cast<i64>(&g_cf_mm_blk)));
                        emit2(MIR_MOV, reg_op(tmp3), int_op(static_cast<i64>(blk_start)));
                        emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_U32, 0, tmp_const, 0, 1), reg_op(tmp3));
                        MIR_append_insn(ctx, func_item, Lok);
                        emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(sz), 0, tptr, 0, 1), reg_op(val));
                        return;
                    }
#endif
                    emit3(MIR_ADD, reg_op(tptr), reg_op(bb), int_op(dsp));
                    emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(sz), 0, tptr, 0, 1), reg_op(val));
                    return;
                }
                emit2(MIR_UEXT32, reg_op(tpa), reg_op(a));
                emit3(MIR_ADD, reg_op(tptr), reg_op(host_base(fm_base_v)), reg_op(tpa));
                emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(sz), 0, tptr, 0, 1), reg_op(val));
                return;
            }
            MIR_label_t Lram = MIR_new_label(ctx), Ldone = MIR_new_label(ctx);
            MIR_label_t Lsq = (sz == 4) ? MIR_new_label(ctx) : MIR_label_t{};
            ram_chk(a, Lram);
            if (!mmu) {
                MIR_label_t Lcall = MIR_new_label(ctx);
                emit_oc_idx(a, Lcall);
                emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(sz), layout.oc, tmp_const, 0, 1), reg_op(val));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldone)));
                MIR_append_insn(ctx, func_item, Lcall);
            }
            if (sz == 4) {
                emit3(MIR_AND, reg_op(tmp_const), reg_op(a), int_op(0xFC00'0000));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lsq), reg_op(tmp_const), int_op(0xE000'0000)));
            }
            emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(bus_write)));
            pin_csync_pre();
            MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_w), reg_op(tfn), reg_op(cpu), reg_op(a), int_op(sz), reg_op(val)));
            pin_csync_post();
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldone)));
            MIR_append_insn(ctx, func_item, Lram);
            ram_host_ptr();
            emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(sz), 0, tptr, 0, 1), reg_op(val));
            if (mark_dirty) {
                emit3(MIR_URSH, reg_op(tmp_const), reg_op(tpa), int_op(12));
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, MIR_T_U32, layout.page_ver, cpu, tmp_const, 4));
                emit3(MIR_ADD, reg_op(tval), reg_op(tval), int_op(1));
                emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_U32, layout.page_ver, cpu, tmp_const, 4), reg_op(tval));
            }
            if (sz == 4) {
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldone)));
                MIR_append_insn(ctx, func_item, Lsq);
                emit3(MIR_AND, reg_op(tpa), reg_op(a), int_op(0x20));
                emit3(MIR_ADD, reg_op(tpa), reg_op(tpa), reg_op(cpu));
                emit3(MIR_AND, reg_op(tmp_const), reg_op(a), int_op(0x1F));
                emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_U32, layout.sq, tpa, tmp_const, 1), reg_op(val));
            }
            MIR_append_insn(ctx, func_item, Ldone);
        };
        auto emit_load_pair32 = [&](MIR_reg_t addr, MIR_reg_t dst_lo, MIR_reg_t dst_hi) {
            if (blk_fastmem) {
                emit2(MIR_UEXT32, reg_op(tpa), reg_op(addr));
                emit3(MIR_ADD, reg_op(tptr), reg_op(host_base(fm_base_v)), reg_op(tpa));
                emit2(MIR_MOV, reg_op(dst_lo), MIR_new_mem_op(ctx, mem_ty(4), 0, tptr, 0, 1));
                emit2(MIR_MOV, reg_op(dst_hi), MIR_new_mem_op(ctx, mem_ty(4), 4, tptr, 0, 1));
                return;
            }
            if (!blk_hostmem) {
                emit_load(addr, 4, dst_lo);
                emit3(MIR_ADDS, reg_op(addr), reg_op(addr), int_op(4));
                emit_load(addr, 4, dst_hi);
                return;
            }
            win_ptr(addr);
            emit2(MIR_MOV, reg_op(dst_lo), MIR_new_mem_op(ctx, mem_ty(4), 0, tptr, 0, 1));
            // Legal quadword FMOV is 8-byte aligned: its upper word cannot wrap or cross a page.
            emit2(MIR_MOV, reg_op(dst_hi), MIR_new_mem_op(ctx, mem_ty(4), 4, tptr, 0, 1));
        };
        auto emit_store_pair32 = [&](MIR_reg_t addr, MIR_reg_t val_lo, MIR_reg_t val_hi) {
            if (blk_fastmem) {
                emit2(MIR_UEXT32, reg_op(tpa), reg_op(addr));
                emit3(MIR_ADD, reg_op(tptr), reg_op(host_base(fm_base_v)), reg_op(tpa));
                emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(4), 0, tptr, 0, 1), reg_op(val_lo));
                emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(4), 4, tptr, 0, 1), reg_op(val_hi));
                return;
            }
            emit_store(addr, 4, val_lo);
            emit3(MIR_ADDS, reg_op(addr), reg_op(addr), int_op(4));
            emit_store(addr, 4, val_hi);
        };

        for (i32 i = 0; i < 16; i++) if (!sh4_rpinned(static_cast<u32>(i), npin) && (rd[i] || ((mmu || nxseg) && wr[i]))) emit2(MIR_MOV, gpr(i), cpu_field(layout.r + static_cast<i64>(i) * 4));
#if SH4_RPIN_AUDIT
        {
            i64 k = 0;
            for (i32 i = 0; i < 7; i++) {
                if (rd[i] || (mmu && wr[i])) k++;
                if (wr[i]) k++;
            }
            emit2(MIR_MOV, reg_op(tmp_const), int_op(reinterpret_cast<i64>(&g_rpin_audit[0])));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmp_const, 0, 1));
            emit3(MIR_ADD, reg_op(tmp1), reg_op(tmp1), int_op(k));
            emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, tmp_const, 0, 1), reg_op(tmp1));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, 8, tmp_const, 0, 1));
            emit3(MIR_ADD, reg_op(tmp1), reg_op(tmp1), int_op(1));
            emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 8, tmp_const, 0, 1), reg_op(tmp1));
        }
#endif
        emit2(MIR_MOV, reg_op(tbit), cpu_field(layout.sr));
        emit3(MIR_ANDS, reg_op(tbit), reg_op(tbit), int_op(1));
        if (blk_hostmem) {
            emit2(MIR_LADDR, reg_op(tmp_const), MIR_new_label_op(ctx, Lfault));
            emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, layout.mmu_bail_target, cpu, 0, 1), reg_op(tmp_const));
        }

        auto charge_cycles = [&](i64 amt) {
            if (clk_inv_q16 != 65536u) {
                emit2(MIR_MOV, reg_op(tcka), MIR_new_mem_op(ctx, MIR_T_I64, layout.clk_acc, cpu, 0, 1));
                emit3(MIR_ADD, reg_op(tcka), reg_op(tcka), int_op(amt * static_cast<i64>(clk_inv_q16)));
                emit3(MIR_URSH, reg_op(tcko), reg_op(tcka), int_op(16));
                emit3(MIR_AND, reg_op(tcka), reg_op(tcka), int_op(0xFFFF));
                emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, layout.clk_acc, cpu, 0, 1), reg_op(tcka));
                emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1));
                emit3(MIR_ADD, reg_op(tmp1), reg_op(tmp1), reg_op(tcko));
                emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1), reg_op(tmp1));
                return;
            }
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1));
            emit3(MIR_ADD, reg_op(tmp1), reg_op(tmp1), int_op(amt));
            emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1), reg_op(tmp1));
        };
        auto touches_mem = [](u16 o) {
            u16 f9 = o & 0xF00F, fh = o & 0xFF00, fb = o & 0xF0FF;
            return f9 == 0x6000 || f9 == 0x6001 || f9 == 0x6002 || f9 == 0x6004 || f9 == 0x6005 || f9 == 0x6006
                || f9 == 0x2000 || f9 == 0x2001 || f9 == 0x2002 || f9 == 0x2004 || f9 == 0x2005 || f9 == 0x2006
                || f9 == 0x000C || f9 == 0x000D || f9 == 0x000E || f9 == 0x0004 || f9 == 0x0005 || f9 == 0x0006
                || (o & 0xF000) == 0x5000 || (o & 0xF000) == 0x1000
                || fh == 0x8400 || fh == 0x8500 || fh == 0x8000 || fh == 0x8100
                || fh == 0xC000 || fh == 0xC100 || fh == 0xC200 || fh == 0xC400 || fh == 0xC500 || fh == 0xC600
                || f9 == 0xF006 || f9 == 0xF007 || f9 == 0xF008 || f9 == 0xF009 || f9 == 0xF00A || f9 == 0xF00B
                || f9 == 0x000F || f9 == 0x400F
                || fb == 0x4002 || fb == 0x4012 || fb == 0x4022 || fb == 0x4052
                || fb == 0x4006 || fb == 0x4016 || fb == 0x4026 || fb == 0x4056 || fb == 0x4013 || fb == 0x4017
                || fb == 0x4003 || fb == 0x4023 || fb == 0x4033 || fb == 0x4032 || fb == 0x4043 || fb == 0x40F2 || fb == 0x4062
                || fb == 0x4027 || fb == 0x4037 || fb == 0x4047 || fb == 0x40F6
                || (o & 0xF08F) == 0x4087 || (o & 0xF08F) == 0x4083
                || fb == 0x4066 || fb == 0x4007
                || fh == 0xCC00 || fh == 0xCD00 || fh == 0xCE00 || fh == 0xCF00;
        };
        bool ends_in_branch = false;
        bool have_delayed = false;
        bool is_rte = false;
        sh4_emit_ctx emit_context{};
        emit_context.ctx = ctx;
        emit_context.func_item = func_item;
        emit_context.cpu = cpu;
        emit_context.tmp0 = tmp0;
        emit_context.tmp1 = tmp1;
        emit_context.tmp2 = tmp2;
        emit_context.tmp3 = tmp3;
        emit_context.taddr = taddr;
        emit_context.tval = tval;
        emit_context.tpa = tpa;
        emit_context.txa = txa;
        emit_context.tptr = tptr;
        emit_context.tmp_const = tmp_const;
        emit_context.tfn = tfn;
        emit_context.tbr = tbr;
        emit_context.tmc = tmc;
        emit_context.tbit = tbit;
        emit_context.ft0 = ft0;
        emit_context.ft1 = ft1;
        emit_context.ft2 = ft2;
        for (i32 i = 0; i < 4; i++) emit_context.fv[i] = fv[i];
        emit_context.dt0 = dt0;
        emit_context.dt1 = dt1;
        emit_context.dt2 = dt2;
        for (i32 i = 0; i < 16; i++) emit_context.gpr_reg[i] = gpr_reg[i];
        emit_context.n_pinned = static_cast<u8>(npin);
        emit_context.layout = &layout;
        emit_context.blk_start = blk_start;
        emit_context.blk_off = lk ? lk->blk_off : 0;
        emit_context.end_pc = end_pc;
        emit_context.nops = nops;
        emit_context.cur_pr = cur_pr;
        emit_context.cur_sz = cur_sz;
        emit_context.mmu = mmu;
        emit_context.nofast = nofast;
        emit_context.lit_pg_mask = lk ? lk->lit_pg_mask : 0;
        emit_context.emit_load = emit_load;
        emit_context.emit_store = emit_store;
        emit_context.emit_load_pair32 = emit_load_pair32;
        emit_context.emit_store_pair32 = emit_store_pair32;
        emit_context.ram_ptr = ram_ptr;
        emit_context.bake_state = bake_state;
        emit_context.fsqrt_f = fsqrt_f;
        emit_context.fsqrt_d = fsqrt_d;
        emit_context.proto_sqrt = proto_sqrt;
        emit_context.proto_sqrt_d = proto_sqrt_d;
        emit_context.ldtlb = ldtlb;
        emit_context.fschg = fschg;
        emit_context.frchg = frchg;
        emit_context.ldsfpscr = ldsfpscr;
        emit_context.ldcsr = ldcsr;
        emit_context.pref = pref;
        emit_context.ftrv = ftrv;
        emit_context.proto_ldtlb = proto_ldtlb;
        emit_context.proto_fschg = proto_fschg;
        emit_context.proto_frchg = proto_frchg;
        emit_context.proto_pref = proto_pref;
        emit_context.proto_ftrv = proto_ftrv;
        emit_context.proto_ldsf = proto_ldsf;
        emit_context.proto_ldcsr = proto_ldcsr;
        emit_context.regs_read = rd;
        emit_context.regs_written = wr;
        emit_context.fsca_table = fsca_table;
        emit_context.have_delayed = &have_delayed;
        emit_context.ends_in_branch = &ends_in_branch;
        emit_context.is_rte = &is_rte;
        emit_context.wrote_t = &wrote_t;
        emit_context.dirty_t = &dirty_t;
        emit2(MIR_MOV, reg_op(tmc), MIR_new_mem_op(ctx, MIR_T_I64, layout.mc_ptr, cpu, 0, 1));
        bool use_gnext = hardlink && lk && lk->edge_slot;
        if (use_gnext) emit2(MIR_MOV, reg_op(gnext), reg_op(gret));

        auto absload = [&](MIR_reg_t dst, i64 addr, MIR_type_t ty) {
            if (addr == static_cast<i64>(static_cast<i32>(addr))) {
                emit2(MIR_MOV, reg_op(dst), MIR_new_mem_op(ctx, ty, addr, 0, 0, 1));
            } else {
                emit2(MIR_MOV, reg_op(dst), int_op(addr));
                emit2(MIR_MOV, reg_op(dst), MIR_new_mem_op(ctx, ty, 0, dst, 0, 1));
            }
        };
        auto edge_tail_to = [&](u32 i, u32 va, MIR_label_t Lhl) {
            if (lk->bake_fi[i] && lk->bake_va[i] == va) {
                if (lk->bake_unguarded && !mmu) {
                    emit2(MIR_MOV, reg_op(tmp1), int_op(reinterpret_cast<i64>(lk->bake_block[i])));
                    emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, lk->cur_block_off, cpu, 0, 1), reg_op(tmp1));
                    emit2(MIR_MOV, reg_op(gnext), int_op(reinterpret_cast<i64>(lk->bake_fi[i])));
                    lk->out_baked_mask |= static_cast<u8>(1u << i);
                    return;
                }
                MIR_label_t Lslot = MIR_new_label(ctx);
                absload(tmp1, reinterpret_cast<i64>(reinterpret_cast<char *>(lk->bake_block[i]) + lk->native_gen_off), MIR_T_U32);
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lslot), reg_op(tmp1), int_op(static_cast<i64>(lk->bake_gen[i]))));
                emit2(MIR_MOV, reg_op(tmp1), int_op(reinterpret_cast<i64>(lk->bake_block[i])));
                emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, lk->cur_block_off, cpu, 0, 1), reg_op(tmp1));
                emit2(MIR_MOV, reg_op(gnext), int_op(reinterpret_cast<i64>(lk->bake_fi[i])));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lhl)));
                MIR_append_insn(ctx, func_item, Lslot);
                lk->out_baked_mask |= static_cast<u8>(1u << i);
            }
            absload(tmp1, reinterpret_cast<i64>(lk->edge_slot + i), MIR_T_I64);
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lhl), reg_op(tmp1), int_op(0)));
            if (lk->sens_off) {
                MIR_label_t Lslok = MIR_new_label(ctx);
                emit2(MIR_MOV, reg_op(tmp2), MIR_new_mem_op(ctx, MIR_T_U8, lk->sens_off, tmp1, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lslok), reg_op(tmp2), int_op(0)));
                emit2(MIR_MOV, reg_op(tmp2), MIR_new_mem_op(ctx, MIR_T_U32, layout.fpscr, cpu, 0, 1));
                emit3(MIR_URSH, reg_op(tmp2), reg_op(tmp2), int_op(19));
                emit3(MIR_AND, reg_op(tmp2), reg_op(tmp2), int_op(3));
                emit2(MIR_MOV, reg_op(tmp3), MIR_new_mem_op(ctx, MIR_T_U8, lk->slice_off, tmp1, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lhl), reg_op(tmp3), reg_op(tmp2)));
                MIR_append_insn(ctx, func_item, Lslok);
            }
            emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, lk->cur_block_off, cpu, 0, 1), reg_op(tmp1));
            emit2(MIR_MOV, reg_op(gnext), MIR_new_mem_op(ctx, MIR_T_I64, lk->native_fi_off, tmp1, 0, 1));
        };
        const u32 nseg = 1 + nxseg;
        const u16 *const ops0 = opcodes;
        const u32 nops0 = nops, end0 = end_pc, pc0 = blk_start;
        MIR_label_t Lseg[SH4_RGN_MAX] = {};
        u32 seg_pc[SH4_RGN_MAX] = {};
        bool seg_fpu[SH4_RGN_MAX] = {};
        bool seg_slice[SH4_RGN_MAX] = {};
        for (u32 q = 0; q < nseg; q++) {
            Lseg[q] = MIR_new_label(ctx);
            seg_pc[q] = q ? xseg[q - 1].pc : pc0;
            const u16 *qo = q ? xseg[q - 1].ops : ops0;
            const u32 qn = q ? xseg[q - 1].nops : nops0;
            for (u32 k = 0; k < qn; k++) {
                if (core::is_fpu_opcode(qo[k])) seg_fpu[q] = true;
                if (sh4_slice_write(qo[k])) seg_slice[q] = true;
            }
        }
        u32 cur_seg = 0;
        auto seg_index = [&](u32 va) -> i32 {
            if (seg_slice[cur_seg]) return -1;
            for (u32 q = 0; q < nseg; q++) if (seg_pc[q] == va) return static_cast<i32>(q);
            return -1;
        };
        u32 rext[2] = {}, nrext = 0;
        const u32 rofm = (lk && lk->lit_pg_mask) ? lk->lit_pg_mask : 0x3FFu;
        for (u32 q = 0; q < nseg && nxseg; q++) {
            const u16 *qo = q ? xseg[q - 1].ops : ops0;
            const u32 qn = q ? xseg[q - 1].nops : nops0, qpc = seg_pc[q];
            u32 tg[2] = {}, ntg = 0;
            cur_seg = q;
            if (qn >= 2 && (qo[qn - 2] & 0xE000) == 0xA000) {
                tg[0] = qpc + (qn - 2) * 2 + 4 + static_cast<u32>(sign_extend<12>(qo[qn - 2] & 0xFFF)) * 2;
                ntg = 1;
            } else if (qn >= 2 && (qo[qn - 2] & 0xFD00) == 0x8D00) {
                tg[0] = qpc + (qn - 2) * 2 + 4 + static_cast<u32>(sign_extend<8>(qo[qn - 2] & 0xFF)) * 2;
                tg[1] = qpc + (qn - 2) * 2 + 4;
                ntg = 2;
            } else if (qn >= 1 && (qo[qn - 1] & 0xFD00) == 0x8900) {
                tg[0] = qpc + (qn - 1) * 2 + 4 + static_cast<u32>(sign_extend<8>(qo[qn - 1] & 0xFF)) * 2;
                tg[1] = qpc + (qn - 1) * 2 + 2;
                ntg = 2;
            }
            for (u32 i = 0; i < ntg; i++) {
                if (seg_index(tg[i]) >= 0 || (mmu && ((tg[i] ^ pc0) & ~rofm))) continue;
                if (nrext < 2 && !(nrext && rext[0] == tg[i])) rext[nrext++] = tg[i];
            }
        }
        auto leave_as_segment = [&] {
            if (!cur_seg || !lk || !xseg[cur_seg - 1].blk) return;
            emit2(MIR_MOV, reg_op(tmp1), int_op(reinterpret_cast<i64>(xseg[cur_seg - 1].blk)));
            emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, lk->cur_block_off, cpu, 0, 1), reg_op(tmp1));
        };
        auto region_edge = [&](u32 va) {
            const i32 q = seg_index(va);
            MIR_label_t Lout = MIR_new_label(ctx);
            auto deadline = [&] {
                emit2(MIR_MOV, reg_op(tmp0), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1));
                emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.sched_ptr, cpu, 0, 1));
                emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.net_off, tmp1, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, Lout), reg_op(tmp0), reg_op(tmp1)));
            };
            if (q >= 0) {
                deadline();
                if (seg_fpu[q]) { // FPU code entered with SR.FD set must fault
                    emit2(MIR_MOV, reg_op(tmp0), cpu_field(layout.sr));
                    emit3(MIR_ANDS, reg_op(tmp0), reg_op(tmp0), int_op(0x8000));
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lout), reg_op(tmp0), int_op(0)));
                }
                SH4_STAT(&g_refine.rgn_internal);
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lseg[q])));
                MIR_append_insn(ctx, func_item, Lout);
                emit2(MIR_MOV, reg_op(tmp0), int_op(static_cast<i64>(va)));
                emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tmp0));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lexit)));
                return;
            }
            emit2(MIR_MOV, reg_op(tmp0), int_op(static_cast<i64>(va)));
            emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tmp0));
            SH4_STAT(&g_refine.rgn_external);
            const i32 i = (nrext > 0 && rext[0] == va) ? 0 : (nrext > 1 && rext[1] == va) ? 1 : -1;
            if (i >= 0 && hardlink && lk && lk->edge_slot) {
                if (SH4_EPI_SHARE == 2 || (SH4_EPI_SHARE >= 1 && mmu)) emit2(MIR_MOV, reg_op(gnext), int_op(reinterpret_cast<i64>(epi_native)));
                else {
                    deadline();
                    if (mmu && !lk->fd_omit) {
                        emit2(MIR_MOV, reg_op(tmp0), cpu_field(layout.sr));
                        emit3(MIR_ANDS, reg_op(tmp0), reg_op(tmp0), int_op(0x8000));
                        MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lout), reg_op(tmp0), int_op(0)));
                    }
                    edge_tail_to(static_cast<u32>(i), va, Lout);
                    MIR_append_insn(ctx, func_item, Lout);
                }
            } else leave_as_segment();
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lexit)));
        };
        auto region_terminal = [&] {
            if (mmu) {
                flush_dirty_regs();
                flush_dirty_t();
            }
            u8 kind = 0;
            u32 tk = 0, nt = 0;
            bool bf = false;
            if (have_delayed && nops >= 2) {
                const u16 br = opcodes[nops - 2];
                const u32 bpc = blk_start + (nops - 2) * 2;
                if ((br & 0xE000) == 0xA000) {
                    kind = 1;
                    tk = bpc + 4 + static_cast<u32>(sign_extend<12>(br & 0xFFF)) * 2;
                } else if ((br & 0xFD00) == 0x8D00) {
                    kind = 2;
                    tk = bpc + 4 + static_cast<u32>(sign_extend<8>(br & 0xFF)) * 2;
                    nt = bpc + 4;
                }
            } else if (!have_delayed && ends_in_branch && nops >= 1 && (opcodes[nops - 1] & 0xFD00) == 0x8900) {
                const u16 br = opcodes[nops - 1];
                const u32 bpc = blk_start + (nops - 1) * 2;
                kind = 3;
                tk = bpc + 4 + static_cast<u32>(sign_extend<8>(br & 0xFF)) * 2;
                nt = bpc + 2;
                bf = (br & 0xFF00) == 0x8B00;
            }
            if (!kind) {
                SH4_STAT(&g_refine.rgn_external);
                leave_as_segment();
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lexit)));
                return;
            }
            if (kind == 1) {
                region_edge(tk);
                return;
            }
            MIR_label_t Ltk = MIR_new_label(ctx);
            if (kind == 2) { // BT/S, BF/S: the delay slot may have changed T
                emit2(MIR_UEXT32, reg_op(tmp0), reg_op(tbr));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Ltk), reg_op(tmp0), int_op(static_cast<i64>(tk))));
            } else
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, bf ? MIR_BEQ : MIR_BNE, MIR_new_label_op(ctx, Ltk), reg_op(tbit), int_op(0)));
            region_edge(nt);
            MIR_append_insn(ctx, func_item, Ltk);
            region_edge(tk);
        };
        if (nxseg) {
#if SH4_REFINE_STATS
            g_refine.rgn_compiled.fetch_add(1, std::memory_order_relaxed);
            g_refine.rgn_segs.fetch_add(nseg, std::memory_order_relaxed);
#endif
        }
        for (u32 sg = 0; sg < nseg; sg++) {
        cur_seg = sg;
        if (sg) {
            const sh4_mir_seg &xs = xseg[sg - 1];
            opcodes = xs.ops;
            nops = xs.nops;
            blk_start = xs.pc;
            end_pc = xs.pc + xs.nops * 2;
            emit_context.blk_start = blk_start;
            emit_context.end_pc = end_pc;
            emit_context.nops = nops;
            emit_context.blk_off = xs.off;
            emit_context.cur_pr = cur_pr;
            emit_context.cur_sz = cur_sz;
            cp_kmask = 0;
            cp_avalid = false;
            staged_fault_pc = no_staged_fault_pc;
            base_done = baseh_done = false;
            for (bool &d : dirty_r) d = false;
            dirty_t = false;
            have_delayed = ends_in_branch = is_rte = false;
        }

        bool delayed_blk = (nops >= 2) && is_delayed_branch(opcodes[nops - 2]);

        i64 devirt_E = -1;
        last_devirt = false;
        i32 dvg = 0;
        // compile-time JSR@Rn -> RTS;NOP collapse: mode 3 (per-exec re-verify) or mode 8 (ICI re-verify).
        // MMU exact mode (nofast/lockstep): no collapse -- the cached tier has no such fold, so it DISPATCHES
        // the stub block; folding would elide two ifetch translations' ixlate/ITLB/lrui/urc side effects,
        // drifting the MMU state from the reference. Production keeps the fold.
        const bool en_collapse = !(mmu && nofast) && sg == 0;
        if (en_collapse && lk && ram_ptr && delayed_blk && (opcodes[nops - 2] & 0xF0FF) == 0x400B) {
            dvg = 1;
            u32 want = (opcodes[nops - 2] >> 8) & 0xF;
            i32 indir = 0;
            i64 layout = -1;
            auto is_ram = [](u32 va) { return static_cast<u32>((va & 0x1FFFFFFFu) - 0x0C000000u) < 0x02000000u; };
            for (i32 k = static_cast<i32>(nops) - 3; k >= 0; k--) {
                u16 o = opcodes[k];
                if (((o >> 8) & 0xF) != want) continue;
                if ((o & 0xF000) == 0xD000) {
                    u32 cur_pc = static_cast<u32>(end_pc - (nops - static_cast<u32>(k)) * 2);
                    u32 pa = ((cur_pc & ~3u) + static_cast<u32>(o & 0xFF) * 4 + 4) & 0x1FFFFFFFu;
                    if (is_ram(pa)) layout = static_cast<i64>(*reinterpret_cast<u32 *>(static_cast<u8 *>(ram_ptr) + (pa & 0x00FFFFFFu)));
                    break;
                }
                if ((o & 0xF00F) == 0x6003) {
                    want = (o >> 4) & 0xF;
                    continue;
                }
                if ((o & 0xF00F) == 0x6002 && indir == 0) {
                    want = (o >> 4) & 0xF;
                    indir = 1;
                    continue;
                }
                break;
            }
            if (layout >= 0) {
                dvg = 2;
                i64 E = (indir == 0) ? layout : (is_ram(static_cast<u32>(layout)) ? static_cast<i64>(*reinterpret_cast<u32 *>(static_cast<u8 *>(ram_ptr) + (static_cast<u32>(layout) & 0x00FFFFFFu))) : -1);
                if (E >= 0 && is_ram(static_cast<u32>(E))) {
                    dvg = 3;
                    u32 eo = static_cast<u32>(E) & 0x00FFFFFFu;
                    u16 e0 = *reinterpret_cast<const u16 *>(static_cast<u8 *>(ram_ptr) + (eo));
                    u16 e1 = *reinterpret_cast<const u16 *>(static_cast<u8 *>(ram_ptr) + (eo + 2));
                    if (e0 == 0x000B && e1 == 0x0009) {
                        dvg = 5;
                        devirt_E = static_cast<i64>(static_cast<u32>(E));
                    }
                }
            }
        }
#ifdef DC_DIAG_JIT
        if (dvg) {
            static u64 g[6] = {};
            g[dvg]++;
            if ((g[1] & 0x3F) == 0 || dvg >= 4) fprintf(stderr, "[devirt] JSR=%llu traced=%llu eRAM=%llu RTSNOP=%llu fire(+samepage)=%llu%s\n",
                static_cast<unsigned long long>(g[1]), static_cast<unsigned long long>(g[2] + g[3] + g[4] + g[5]), static_cast<unsigned long long>(g[3] + g[4] + g[5]),
                static_cast<unsigned long long>(g[4] + g[5]), static_cast<unsigned long long>(g[5]), dvg == 4 ? "  <-RTSNOP-but-OTHER-PAGE" : (dvg == 5 ? "  <-FIRE" : ""));
        }
#endif
        const bool devirt_runtime = lk && ram_ptr && !mmu && delayed_blk
                                    && (opcodes[nops - 2] & 0xF0FF) == 0x400B && devirt_E < 0;

        bool merge_charge = delayed_blk;
        if (merge_charge) for (u32 k = 0; k + 1 < nops; k++) if (touches_mem(opcodes[k])) {
            merge_charge = false;
            break;
        }

        MIR_label_t Lhead = Lseg[sg];
        MIR_append_insn(ctx, func_item, Lhead);
        i64 blk_charge = timing ? static_cast<i64>(sh4_timing_block_cycles(opcodes, nops, entry_slice, mmu))
                                : static_cast<i64>(nops);
        charge_cycles(blk_charge - ((delayed_blk && !merge_charge) ? 1 : 0));

        if (icount) {
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.retired_instr, cpu, 0, 1));
            emit3(MIR_ADD, reg_op(tmp1), reg_op(tmp1), int_op(static_cast<i64>(nops)));
            emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, layout.retired_instr, cpu, 0, 1), reg_op(tmp1));
        }

        for (u32 k = 0; k < nops; k++) {
            cur_cell = k;
            u16 op = opcodes[k];
            if (div_idioms) {
                const auto div = match_div32(opcodes + k, nops - k, cp_kmask, cp_kval);
                if (div.count) {
                    for (u32 j = 0; j < div.count; j++) {
                        const u16 o = opcodes[k + j];
                        cp_step(o, blk_start + (k + j) * 2);
                        if (mmu) {
                            bool kr[16] = {}, kw[16] = {};
                            scan_regs(o, kr, kw);
                            for (u32 i = 0; i < 16; i++) if (kw[i]) dirty_r[i] = true;
                        }
                        if (j < div.prefix) {
                            emit_context.op = o;
                            emit_context.cur_cell = k + j;
                            mir_emit[o](emit_context);
                        }
                    }
                    emit_context.cur_cell = k + div.prefix;
                    emit_div32(emit_context, div);
                    last_div_idioms++;
                    k += div.count - 1;
                    continue;
                }
            }
            if (delayed_blk && !merge_charge && k == nops - 1) charge_cycles(1);
            // PC for PC-relative forms: a slot instruction uses the BRANCH's pc.
            cp_step(op, (nops >= 2 && k == nops - 1 && is_delayed_branch(opcodes[nops - 2]))
                            ? blk_start + (nops - 2) * 2 : blk_start + k * 2);
            if (mir_emit[op]) {
                emit_context.op = op;
                emit_context.cur_cell = k;
                mir_emit[op](emit_context);
                if (mmu) {
                    bool kr[16] = {}, kw[16] = {};
                    scan_regs(op, kr, kw);
                    for (i32 i = 0; i < 16; i++) if (kw[i]) dirty_r[i] = true;
                }
                continue;
            }
        }
        if (have_delayed && devirt_E >= 0) {
            last_devirt = true;
            last_devirt_stub = static_cast<u32>(devirt_E) & 0x00FF'FFFFu;
            MIR_label_t Lmiss = MIR_new_label(ctx), Lgd = MIR_new_label(ctx);
            emit2(MIR_UEXT32, reg_op(tmp0), reg_op(tbr));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lmiss), reg_op(tmp0), int_op(static_cast<i64>(static_cast<u32>(devirt_E)))));
            emit2(MIR_MOV, reg_op(tmp0), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.sched_ptr, cpu, 0, 1));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.net_off, tmp1, 0, 1));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, Lmiss), reg_op(tmp0), reg_op(tmp1)));
            charge_cycles(2);
            emit2(MIR_MOV, reg_op(tmp0), int_op(static_cast<i64>(end_pc)));
            emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tmp0));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lgd)));
            MIR_append_insn(ctx, func_item, Lmiss);
            emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tbr));
            MIR_append_insn(ctx, func_item, Lgd);
        }
        else if (have_delayed && devirt_runtime) {
            MIR_label_t Lmiss = MIR_new_label(ctx), Lgd = MIR_new_label(ctx);
            emit2(MIR_UEXT32, reg_op(tmp0), reg_op(tbr));
            emit2(MIR_MOV, reg_op(tmp1), int_op(0x1FFF'FFFF));
            emit3(MIR_AND, reg_op(tmp1), reg_op(tmp0), reg_op(tmp1));
            emit2(MIR_MOV, reg_op(tmp2), int_op(0x0C00'0000));
            emit3(MIR_SUB, reg_op(tmp2), reg_op(tmp1), reg_op(tmp2));
            emit2(MIR_MOV, reg_op(tmp3), int_op(0x0200'0000));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_UBGE, MIR_new_label_op(ctx, Lmiss), reg_op(tmp2), reg_op(tmp3)));
            emit2(MIR_MOV, reg_op(tmp2), int_op(0x00FF'FFFF));
            emit3(MIR_AND, reg_op(tmp1), reg_op(tmp1), reg_op(tmp2));
            emit2(MIR_MOV, reg_op(tmp0), MIR_new_mem_op(ctx, MIR_T_I64, layout.ram_base, cpu, 0, 1));
            emit3(MIR_ADD, reg_op(tmp0), reg_op(tmp0), reg_op(tmp1));
            emit2(MIR_MOV, reg_op(tmp0), MIR_new_mem_op(ctx, MIR_T_U32, 0, tmp0, 0, 1));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lmiss), reg_op(tmp0), int_op(static_cast<i64>(0x0009000B))));
            emit2(MIR_MOV, reg_op(tmp0), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.sched_ptr, cpu, 0, 1));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.net_off, tmp1, 0, 1));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, Lmiss), reg_op(tmp0), reg_op(tmp1)));
            charge_cycles(2);
            emit2(MIR_MOV, reg_op(tmp0), int_op(static_cast<i64>(end_pc)));
            emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tmp0));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lgd)));
            MIR_append_insn(ctx, func_item, Lmiss);
            emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tbr));
            MIR_append_insn(ctx, func_item, Lgd);
#ifdef DC_DIAG_JIT
            {
                static u64 rt = 0;
                if (((++rt) & 0x3FF) == 1) fprintf(stderr, "[devirt-rt] JSR blocks with runtime RTS;NOP check emitted=%llu\n", static_cast<unsigned long long>(rt));
            }
#endif
        }
        else if (have_delayed) {
            if (is_rte) {
                for (i32 i = 0; i < 8; i++) if (rd[i] || wr[i] || sh4_rpinned(static_cast<u32>(i), npin)) emit2(MIR_MOV, cpu_field(layout.r + static_cast<i64>(i) * 4), gpr(i));
                emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(rte)));
                pin_csync_pre();
                MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 3, MIR_new_ref_op(ctx, proto_rte), reg_op(tfn), reg_op(cpu)));
                pin_csync_post();
                for (i32 i = 0; i < 8; i++) if (rd[i] || wr[i] || sh4_rpinned(static_cast<u32>(i), npin)) emit2(MIR_MOV, gpr(i), cpu_field(layout.r + static_cast<i64>(i) * 4));
                emit2(MIR_MOV, reg_op(tbit), cpu_field(layout.sr));
                emit3(MIR_ANDS, reg_op(tbit), reg_op(tbit), int_op(1));
            }
            emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tbr));
        }
        else if (!ends_in_branch) {
            emit2(MIR_MOV, reg_op(tmp0), int_op(static_cast<i64>(end_pc)));
            emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tmp0));
        }
        if (nxseg) {
            region_terminal();
            continue;
        }
#if SH4_REFINE_STATS
        {
            const u32 page = blk_start & ~0xFFFu;
            const auto in_page = [&](u32 target) { return (target & ~0xFFFu) == page; };
            if (have_delayed && nops >= 2) {
                const u16 bo = opcodes[nops - 2];
                if ((bo & 0xE000) == 0xA000) { // BRA / BSR
                    const u32 target = end_pc + static_cast<u32>(sign_extend<12>(bo & 0xFFF) << 1);
                    stat(&g_refine.exit_static);
                    if (in_page(target)) stat(&g_refine.exit_static_page);
                    if ((bo & 0xF000) == 0xB000) {
                        MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, proto_ras),
                            MIR_new_int_op(ctx, reinterpret_cast<i64>(&sh4_refine_ras)), int_op(0), int_op(static_cast<i64>(end_pc))));
                    }
                } else if ((bo & 0xFD00) == 0x8D00) { // BT/S, BF/S
                    const u32 target = end_pc + static_cast<u32>(sign_extend<8>(bo & 0xFF) << 1);
                    stat(&g_refine.exit_cond);
                    if (in_page(target) && in_page(end_pc)) stat(&g_refine.exit_cond_page);
                    stat(&g_refine.exit_cond_delayed);
                    emit2(MIR_MOV, reg_op(rst0), int_op(reinterpret_cast<i64>(&g_refine.exit_cond_delayed_taken)));
                    emit2(MIR_MOV, reg_op(rst1), int_op(static_cast<i64>(end_pc)));
                    emit3(MIR_NES, reg_op(rst1), reg_op(tbr), reg_op(rst1));
                    emit2(MIR_MOV, reg_op(rst2), MIR_new_mem_op(ctx, MIR_T_I64, 0, rst0, 0, 1));
                    emit3(MIR_ADD, reg_op(rst1), reg_op(rst1), reg_op(rst2));
                    emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, rst0, 0, 1), reg_op(rst1));
                } else if (bo == 0x000B) {
                    stat(&g_refine.exit_rts);
                    MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, proto_ras),
                        MIR_new_int_op(ctx, reinterpret_cast<i64>(&sh4_refine_ras)), int_op(1), reg_op(tbr)));
                } else if (bo == 0x002B) stat(&g_refine.exit_rte);
                else {
                    stat(&g_refine.exit_indirect);
                    if ((bo & 0xF0FF) == 0x400B || (bo & 0xF0FF) == 0x0003) // JSR, BSRF
                        MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, proto_ras),
                            MIR_new_int_op(ctx, reinterpret_cast<i64>(&sh4_refine_ras)), int_op(0), int_op(static_cast<i64>(end_pc))));
                }
            } else if (ends_in_branch && nops >= 1 && ((opcodes[nops - 1] & 0xFD00) == 0x8900)) { // BT, BF
                const u16 bo = opcodes[nops - 1];
                const u32 target = end_pc + 2 + static_cast<u32>(sign_extend<8>(bo & 0xFF) << 1);
                stat(&g_refine.exit_cond);
                if (in_page(target) && in_page(end_pc)) stat(&g_refine.exit_cond_page);
                if (target <= blk_start && target >= blk_start - 0x1000u) stat(&g_refine.exit_cond_back);
                // taken: BT when T is set, BF when it is clear
                emit2(MIR_MOV, reg_op(rst0), int_op(reinterpret_cast<i64>(&g_refine.exit_cond_taken)));
                emit2(MIR_MOV, reg_op(rst1), MIR_new_mem_op(ctx, MIR_T_I64, 0, rst0, 0, 1));
                if ((bo & 0xFF00) == 0x8900) emit3(MIR_ADD, reg_op(rst1), reg_op(rst1), reg_op(tbit));
                else {
                    emit3(MIR_ADD, reg_op(rst1), reg_op(rst1), int_op(1));
                    emit3(MIR_SUB, reg_op(rst1), reg_op(rst1), reg_op(tbit));
                }
                emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, rst0, 0, 1), reg_op(rst1));
            } else if (!ends_in_branch) {
                if (mmu && !(end_pc & 0x3FFu)) stat(&g_refine.exit_cut1k);
                else if (nops >= SH4_CACHED_CAP) stat(&g_refine.exit_cap);
                else stat(&g_refine.exit_fall);
            }
        }
#endif

        bool self_targets = false;
        if (lk && (ends_in_branch || have_delayed) && nops >= 1) {
            u32 sp = lk->start_pc;
            u16 lo = opcodes[nops - 1];
            if ((lo & 0xFF00) == 0x8900 || (lo & 0xFF00) == 0x8B00)
                self_targets = ((sp + (nops - 1) * 2 + 4 + static_cast<u32>(sign_extend<8>(lo & 0xFF)) * 2) == sp);
            if (!self_targets && nops >= 2) {
                u16 br = opcodes[nops - 2];
                u32 bpc = sp + (nops - 2) * 2;
                if ((br & 0xF000) == 0xA000)
                    self_targets = ((bpc + 4 + static_cast<u32>(sign_extend<12>(br & 0xFFF)) * 2) == sp);
                else if ((br & 0xFF00) == 0x8D00 || (br & 0xFF00) == 0x8F00)
                    self_targets = ((bpc + 4 + static_cast<u32>(sign_extend<8>(br & 0xFF)) * 2) == sp);
            }
        }
#ifdef DC_DIAG_JIT
        {
            static u64 cand = 0, tot = 0;
            tot++;
            if (self_targets) cand++;
            if ((tot & 0xFF) == 0) fprintf(stderr, "[jit] self-loop candidates: %llu / %llu blocks\n", static_cast<unsigned long long>(cand), static_cast<unsigned long long>(tot));
        }
#endif
        // MMU exact mode (nofast/lockstep): NO internal self-loop -- the cached interp re-dispatches every
        // iteration, running the ifetch translation (ixlate/ITLB walks that mutate MMUCR.lrui/urc after any
        // tlb_epoch bump). Looping natively skips those walks and drifts the MMU state from the reference.
        // Production (window) keeps the internal loop: the URC/lrui deviation is a bounded model difference,
        // and an in-page loop cannot outlive its own mapping.
        if (self_targets && mmu && nofast) self_targets = false;
        if (self_targets) {
            emit2(MIR_MOV, reg_op(tmp0), cpu_field(layout.pc));
            // PC has bit 31 set in P1/P2
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lexit), reg_op(tmp0), int_op(static_cast<i64>(static_cast<i32>(lk->start_pc)))));
            emit2(MIR_MOV, reg_op(tmp0), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.sched_ptr, cpu, 0, 1));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.net_off, tmp1, 0, 1));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, Lexit), reg_op(tmp0), reg_op(tmp1)));
            for (u32 i = 0; i < lk->npages; i++) {
                emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_U32, layout.page_ver + (static_cast<i64>(lk->blk_off >> 12) + i) * 4, cpu, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lexit), reg_op(tmp1), int_op(static_cast<i64>(lk->ver[i]))));
            }
            flush_dirty_regs();
            flush_dirty_t();
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lhead)));
        }
        if (hardlink && lk && lk->edge_slot && !self_targets) {
            u8 kind = 0;
            u32 tk = 0, nt = 0;
            if (have_delayed && nops >= 2) {
                u16 br = opcodes[nops - 2];
                u32 bpc = lk->start_pc + (nops - 2) * 2;
                if (((br & 0xF000) == 0xA000) || ((br & 0xF000) == 0xB000)) { // BRA / BSR
                    kind = 1;
                    tk = bpc + 4 + static_cast<u32>(sign_extend<12>(br & 0xFFF)) * 2;
                } else if (((br & 0xFF00) == 0x8D00) || ((br & 0xFF00) == 0x8F00)) { // BT/S / BF/S
                    kind = 2;
                    tk = bpc + 4 + static_cast<u32>(sign_extend<8>(br & 0xFF)) * 2;
                    nt = bpc + 4;
                }
            } else if (!have_delayed && ends_in_branch && nops >= 1) {
                u16 br = opcodes[nops - 1];
                u32 bpc = lk->start_pc + (nops - 1) * 2;
                if (((br & 0xFF00) == 0x8900) || ((br & 0xFF00) == 0x8B00)) { // BT / BF
                    kind = 2;
                    tk = bpc + 4 + static_cast<u32>(sign_extend<8>(br & 0xFF)) * 2;
                    nt = bpc + 2;
                }
            }
            if (mmu && nofast && kind) kind = 0;
            // MMU EXACT mode (nofast/lockstep): NO hardlink. Every MMU block transition must run the ifetch
            // translation (it mutates ixlate/ITLB/MMUCR.lrui/urc); a direct native->native jump skips it,
            // drifting MMU state from the cached-interp reference. Production keeps the same-page link below
            // (the mapping-validity invariant holds; the lrui/urc deviation is a bounded model difference).
            if (mmu && kind) {
                u32 ofm = lk->lit_pg_mask ? lk->lit_pg_mask : 0x3FFu;
                bool same = ((tk & ~ofm) == (lk->start_pc & ~ofm)) &&
                            (kind != 2 || (nt & ~ofm) == (lk->start_pc & ~ofm));
                if (!same) kind = 0;
            }
            if (kind && tk != lk->start_pc && (kind == 1 || nt != lk->start_pc)) {
                if (SH4_EPI_SHARE == 2 || (SH4_EPI_SHARE >= 1 && mmu)) {
                    emit2(MIR_MOV, reg_op(gnext), int_op(reinterpret_cast<i64>(epi_native)));
                } else {
                MIR_label_t Lhl = MIR_new_label(ctx);
                emit2(MIR_MOV, reg_op(tmp0), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1));
                emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.sched_ptr, cpu, 0, 1));
                emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.net_off, tmp1, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, Lhl), reg_op(tmp0), reg_op(tmp1)));
                if (mmu && !lk->fd_omit) {
                    emit2(MIR_MOV, reg_op(tmp0), cpu_field(layout.sr));
                    emit3(MIR_ANDS, reg_op(tmp0), reg_op(tmp0), int_op(0x8000));
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lhl), reg_op(tmp0), int_op(0)));
                }
                auto edge_tail = [&](u32 i, u32 va) { edge_tail_to(i, va, Lhl); };
                // P1/P2 PCs have bit 31 set
                emit2(MIR_MOV, reg_op(tmp0), cpu_field(layout.pc));
                if (kind == 1) {
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lhl), reg_op(tmp0), int_op(static_cast<i64>(static_cast<i32>(tk)))));
                    edge_tail(0, tk);
                } else {
                    MIR_label_t Le0 = MIR_new_label(ctx);
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Le0), reg_op(tmp0), int_op(static_cast<i64>(static_cast<i32>(tk)))));
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lhl), reg_op(tmp0), int_op(static_cast<i64>(static_cast<i32>(nt)))));
                    edge_tail(1, nt);
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lhl)));
                    MIR_append_insn(ctx, func_item, Le0);
                    edge_tail(0, tk);
                }
                MIR_append_insn(ctx, func_item, Lhl);
                }
                lk->out_edge_kind = kind;
                lk->out_edge_va[0] = tk;
                lk->out_edge_va[1] = (kind == 2) ? nt : 0;
            }
        }
        } // ---- segments
        opcodes = ops0;
        nops = nops0;
        end_pc = end0;
        blk_start = pc0;
        if (nxseg && lk) {
            lk->out_edge_kind = static_cast<u8>(nrext);
            lk->out_edge_va[0] = rext[0];
            lk->out_edge_va[1] = rext[1];
        }
        MIR_append_insn(ctx, func_item, Lexit);
        for (i32 i = 0; i < 16; i++) if (!sh4_rpinned(static_cast<u32>(i), npin) && wr[i]) emit2(MIR_MOV, cpu_field(layout.r + static_cast<i64>(i) * 4), gpr(i));
        if (wrote_t) {
            emit2(MIR_MOV, reg_op(tmp2), cpu_field(layout.sr));
            emit3(MIR_ANDS, reg_op(tmp2), reg_op(tmp2), int_op(-2));
            emit3(MIR_ORS, reg_op(tmp2), reg_op(tmp2), reg_op(tbit));
            emit2(MIR_MOV, cpu_field(layout.sr), reg_op(tmp2));
        }
        MIR_label_t Ltail = MIR_new_label(ctx);
        MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ltail)));
        MIR_append_insn(ctx, func_item, Lfault);
        if (use_gnext) emit2(MIR_MOV, reg_op(gnext), reg_op(gret));
        MIR_append_insn(ctx, func_item, Ltail);
        MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, use_gnext ? gnext : gret)));
        MIR_finish_func(ctx);

        char enm[32];
        snprintf(enm, sizeof enm, "sh4ent_%d", s);
        MIR_item_t entry_item = MIR_new_func(ctx, enm, 0, nullptr, 1, MIR_T_I64, "cpu");
        MIR_func_t entry_func = entry_item->u.func;
        MIR_reg_t e_arg = MIR_reg(ctx, "cpu", entry_func);
        MIR_reg_t e_cpu = MIR_new_global_func_reg(ctx, entry_func, MIR_T_I64, "gcpu", SH4_JIT_HR_CPU);
        MIR_reg_t e_ret = MIR_new_global_func_reg(ctx, entry_func, MIR_T_I64, "gret", SH4_JIT_HR_RET);
        MIR_reg_t e_t = MIR_new_func_reg(ctx, entry_func, MIR_T_I64, "t");
        MIR_label_t Lret = MIR_new_label(ctx);
        MIR_append_insn(ctx, entry_item, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, e_cpu), MIR_new_reg_op(ctx, e_arg)));
        MIR_append_insn(ctx, entry_item, MIR_new_insn(ctx, MIR_LADDR, MIR_new_reg_op(ctx, e_t), MIR_new_label_op(ctx, Lret)));
        MIR_append_insn(ctx, entry_item, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, e_ret), MIR_new_reg_op(ctx, e_t)));
        MIR_append_insn(ctx, entry_item, MIR_new_jcall_insn(ctx, 2, MIR_new_ref_op(ctx, blk_proto), MIR_new_ref_op(ctx, func_item)));
        MIR_append_insn(ctx, entry_item, Lret);
        MIR_append_insn(ctx, entry_item, MIR_new_ret_insn(ctx, 0));
        MIR_finish_func(ctx);

        MIR_finish_module(ctx);
        MIR_load_module(ctx, mod);
#if DC_JIT_PROFILE
        if (sh4_jitprof::want_ir_dump(blk_start)) {
            extern char mnemonic[4][65536][30];
            char irp[64];
            snprintf(irp, sizeof irp, "jitir_%08x.mir", blk_start);
            if (FILE *irf = fopen(irp, "wb")) {
                fprintf(irf, "# ==== SH4 block @ 0x%08x : %u opcodes ====\n", blk_start, static_cast<u32>(nops));
                for (u32 k = 0; k < nops; k++)
                    fprintf(irf, "#   [%2u] 0x%08x  %04x  %s\n", k, blk_start + k * 2, opcodes[k], mnemonic[0][opcodes[k]]);
                fprintf(irf, "# ================================================\n");
                MIR_output_module(ctx, irf, mod);
                fclose(irf);
            }
        }
#endif
#if DC_JIT_PROFILE
        bool d = dbg > 0;
        if (d) {
            dbg--;
            MIR_gen_set_debug_file(ctx, stderr);
            MIR_gen_set_debug_level(ctx, 2);
        }
#endif
        MIR_link(ctx, MIR_set_gen_interface, nullptr);
        compiled_fi = MIR_gen(ctx, func_item);
#if DC_JIT_PROFILE
        sh4_jitprof::register_block(compiled_fi, blk_start, static_cast<uint16_t>(nops));
#endif
        mir_block_fn rfn = reinterpret_cast<mir_block_fn>(MIR_gen(ctx, entry_item));
#if DC_JIT_PROFILE
        if (d) {
            MIR_gen_set_debug_level(ctx, 0);
            MIR_gen_set_debug_file(ctx, nullptr);
        }
#endif
        bool owns_runtime_data = false;
        for (MIR_item_t item = DLIST_HEAD(MIR_item_t, mod->items); item; item = DLIST_NEXT(MIR_item_t, item)) {
            if (item->item_type == MIR_data_item || item->item_type == MIR_bss_item ||
                item->item_type == MIR_ref_data_item || item->item_type == MIR_lref_data_item ||
                item->item_type == MIR_expr_data_item) {
                owns_runtime_data = true;
            }
        }
        if (!owns_runtime_data) MIR_remove_module(ctx, mod);
        return rfn;
    }
};

void wire_mir_trampolines(sh4_mir *jit);

}

#include "supported.h"
#include "driver.h"
