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

    u64 (*bus_read)(void *cpu, u32 addr, u32 size){};
    void (*bus_write)(void *cpu, u32 addr, u32 size, u64 val){};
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

    mir_block_fn compile_block(const u16 *opcodes, u32 nops, const sh4_mir_layout &layout, u32 end_pc, u8 entry_slice = 0, sh4_mir_link *link = nullptr, bool mmu = false, bool nofast = false,
                               const sh4_mir_seg *xseg = nullptr, u32 nxseg = 0) {
        if (mmu && nofast) nxseg = 0;
        last_div_idioms = 0;
#ifdef DC_DIAG_JIT
        for (u32 k = 0; k < nops; k++) if (!supported(opcodes[k], entry_slice)) {
            static u16 keys[96]{};
            static u64 cnts[96]{};
            static i32 key_count = 0;
            static u64 bails = 0;
            u16 bail_op = opcodes[k], key = ((bail_op & 0xF000) == 0xF000) ? static_cast<u16>(bail_op & ((bail_op & 0xF) == 0xD ? 0xF0FF : 0xF00F)) : static_cast<u16>(bail_op & 0xF000);
            i32 key_slot = 0;
            for (; key_slot < key_count; key_slot++) if (keys[key_slot] == key) break;
            if (key_slot == key_count && key_count < 96) {
                keys[key_count] = key;
                key_count++;
            }
            if (key_slot < 96) cnts[key_slot]++;
            if (((++bails) & 0xFF) == 0) {
                fprintf(stderr, "[jit] bail-op histogram (slice%u, %llu bails):", entry_slice, static_cast<unsigned long long>(bails));
                for (i32 a = 0; a < key_count; a++) fprintf(stderr, " %04x=%llu", keys[a], static_cast<unsigned long long>(cnts[a]));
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

        auto scan_regs = [](u16 op, bool *regs_read, bool *regs_written) {
            u32 n = (op >> 8) & 0xF, m = (op >> 4) & 0xF;
            u16 op_without_nm = op & 0xF00F, op_without_n = op & 0xF0FF, op_high_byte = op & 0xFF00;
            if (op == 0x0000 || op == 0x0009 || op == 0x0008 || op == 0x0018 || op == 0x0028 || op == 0x0019 ||
                op == 0x0048 || op == 0x0058 || op_without_n == 0x0093 || op_without_n == 0x00A3 || op_without_n == 0x00B3 ||
                op == 0x001B || (op & 0xFF00) == 0xC300 || op == 0xF3FD || op == 0xFBFD || op == 0x0038) { }
            else if (op_high_byte == 0xCC00 || op_high_byte == 0xCD00 || op_high_byte == 0xCE00 || op_high_byte == 0xCF00) { regs_read[0] = 1; }
            else if (op_without_n == 0x406A) { regs_read[n] = 1; }
            else if (op_without_n == 0x4066) { regs_read[n] = regs_written[n] = 1; }
            else if (op_without_n == 0x00C3) {
                regs_read[0] = 1;
                regs_read[n] = 1;
            } else if (op_without_n == 0x401B) { regs_read[n] = 1; }
            else if ((op & 0xF000) == 0xE000) { regs_written[n] = 1; }
            else if ((op & 0xF000) == 0xD000 || (op & 0xF000) == 0x9000) { regs_written[n] = 1; }
            else if ((op & 0xFF00) == 0xC700) { regs_written[0] = 1; }
            else if ((op & 0xF000) == 0x7000) { regs_read[n] = regs_written[n] = 1; }
            else if ((op & 0xF000) == 0x5000) {
                regs_read[m] = 1;
                regs_written[n] = 1;
            } else if ((op & 0xF000) == 0x1000) { regs_read[n] = regs_read[m] = 1; }
            else if (op_high_byte == 0x8800 || op_high_byte == 0xC800) { regs_read[0] = 1; }
            else if (op_high_byte == 0xC900 || op_high_byte == 0xCA00 || op_high_byte == 0xCB00) { regs_read[0] = regs_written[0] = 1; }
            else if (op_high_byte == 0x8400 || op_high_byte == 0x8500) {
                regs_read[m] = 1;
                regs_written[0] = 1;
            } else if (op_high_byte == 0x8000 || op_high_byte == 0x8100) {
                regs_read[m] = 1;
                regs_read[0] = 1;
            } else if (op_without_nm == 0x6000 || op_without_nm == 0x6001 || op_without_nm == 0x6002) {
                regs_read[m] = 1;
                regs_written[n] = 1;
            } else if (op_without_nm == 0x6004 || op_without_nm == 0x6005 || op_without_nm == 0x6006) {
                regs_read[m] = 1;
                regs_written[n] = 1;
                if (n != m) regs_written[m] = 1;
            } else if (op_without_nm == 0x2000 || op_without_nm == 0x2001 || op_without_nm == 0x2002) { regs_read[n] = regs_read[m] = 1; }
            else if (op_without_nm == 0x2004 || op_without_nm == 0x2005 || op_without_nm == 0x2006) {
                regs_read[n] = regs_read[m] = 1;
                regs_written[n] = 1;
            } else if (op_without_nm == 0x000C || op_without_nm == 0x000D || op_without_nm == 0x000E) {
                regs_read[0] = regs_read[m] = 1;
                regs_written[n] = 1;
            } else if (op_without_nm == 0x0004 || op_without_nm == 0x0005 || op_without_nm == 0x0006) { regs_read[0] = regs_read[n] = regs_read[m] = 1; }
            else if (op_without_nm == 0x6003) {
                regs_read[m] = 1;
                regs_written[n] = 1;
            } else if (op_without_nm == 0x300C || op_without_nm == 0x3008 || op_without_nm == 0x2009 || op_without_nm == 0x200B || op_without_nm == 0x200A ||
                     op_without_nm == 0x300E || op_without_nm == 0x300F || op_without_nm == 0x300A || op_without_nm == 0x300B ||
                     op_without_nm == 0x400C || op_without_nm == 0x400D || op_without_nm == 0x3004) { regs_read[m] = regs_read[n] = regs_written[n] = 1; }
            else if (op_without_nm == 0x2007) { regs_read[m] = regs_read[n] = 1; }
            else if (op_without_nm == 0x2008) { regs_read[m] = regs_read[n] = 1; }
            else if (op_without_nm == 0x6007 || op_without_nm == 0x600B || op_without_nm == 0x600A || op_without_nm == 0x600C || op_without_nm == 0x600D || op_without_nm == 0x600E || op_without_nm == 0x600F || op_without_nm == 0x6008 || op_without_nm == 0x6009) {
                regs_read[m] = 1;
                regs_written[n] = 1;
            } else if (op_without_nm == 0x3000 || op_without_nm == 0x3002 || op_without_nm == 0x3003 || op_without_nm == 0x3006 || op_without_nm == 0x3007 || op_without_nm == 0x200C) { regs_read[m] = regs_read[n] = 1; }
            else if (op_without_nm == 0x0007 || op_without_nm == 0x200F || op_without_nm == 0x200E || op_without_nm == 0x300D || op_without_nm == 0x3005) { regs_read[m] = regs_read[n] = 1; }
            else if (op_without_nm == 0x200D) {
                regs_read[m] = regs_read[n] = 1;
                regs_written[n] = 1;
            } else if (op_without_nm == 0x000F || op_without_nm == 0x400F) { regs_read[m] = regs_read[n] = regs_written[m] = regs_written[n] = 1; }
            else if (op_without_n == 0x4011 || op_without_n == 0x4015) { regs_read[n] = 1; }
            else if (op_without_n == 0x0029) { regs_written[n] = 1; }
            else if (op_without_n == 0x000A || op_without_n == 0x001A || op_without_n == 0x002A || op_without_n == 0x005A) { regs_written[n] = 1; }
            else if (op_without_n == 0x400A || op_without_n == 0x401A || op_without_n == 0x402A || op_without_n == 0x405A) { regs_read[n] = 1; }
            else if (op_without_n == 0x4002 || op_without_n == 0x4012 || op_without_n == 0x4022 || op_without_n == 0x4052 ||
                     op_without_n == 0x4006 || op_without_n == 0x4016 || op_without_n == 0x4026 || op_without_n == 0x4056) { regs_read[n] = regs_written[n] = 1; }
            else if (op_without_n == 0x0012) { regs_written[n] = 1; }
            else if (op_without_n == 0x401E) { regs_read[n] = 1; }
            else if (op_without_n == 0x4013 || op_without_n == 0x4017) { regs_read[n] = regs_written[n] = 1; }
            else if (op_without_n == 0x0002 || op_without_n == 0x0022 || op_without_n == 0x0032 || op_without_n == 0x003A || op_without_n == 0x0042 ||
                     op_without_n == 0x00FA || op_without_n == 0x006A) { regs_written[n] = 1; }
            else if (op_without_n == 0x402E || op_without_n == 0x403E || op_without_n == 0x404E || op_without_n == 0x40FA) { regs_read[n] = 1; }
            else if (op_without_n == 0x4003 || op_without_n == 0x4023 || op_without_n == 0x4033 || op_without_n == 0x4032 || op_without_n == 0x4043 ||
                     op_without_n == 0x40F2 || op_without_n == 0x4062 ||
                     op_without_n == 0x4027 || op_without_n == 0x4037 || op_without_n == 0x4047 || op_without_n == 0x40F6) { regs_read[n] = regs_written[n] = 1; }
            else if ((op & 0xF08F) == 0x408E) { regs_read[n] = 1; }
            else if ((op & 0xF08F) == 0x0082) { regs_written[n] = 1; }
            else if ((op & 0xF08F) == 0x4087 || (op & 0xF08F) == 0x4083) { regs_read[n] = regs_written[n] = 1; }
            else if (op_without_n == 0x400E) { regs_read[n] = 1; }
            else if (op_without_n == 0x4007) { regs_read[n] = regs_written[n] = 1; }
            else if (op_high_byte == 0xC400 || op_high_byte == 0xC500 || op_high_byte == 0xC600) { regs_written[0] = 1; }
            else if (op_high_byte == 0xC000 || op_high_byte == 0xC100 || op_high_byte == 0xC200) { regs_read[0] = 1; }
            else if (op_high_byte == 0x8900 || op_high_byte == 0x8B00) { }
            else if ((op & 0xF000) == 0xA000 || (op & 0xF000) == 0xB000 || op_high_byte == 0x8D00 || op_high_byte == 0x8F00) { }
            else if (op_without_n == 0x402B || op_without_n == 0x400B || op_without_n == 0x0023 || op_without_n == 0x0003) { regs_read[n] = 1; }
            else if (op_without_n == 0x0083) { regs_read[n] = 1; }
            else if (op == 0x000B) { }
            else if (op == 0x002B) { }
            else if (op_without_nm == 0xF000 || op_without_nm == 0xF001 || op_without_nm == 0xF002 || op_without_nm == 0xF003 || op_without_nm == 0xF004 ||
                     op_without_nm == 0xF005 || op_without_nm == 0xF00C || op_without_nm == 0xF00E) { }
            else if (op_without_n == 0xF04D || op_without_n == 0xF05D || op_without_n == 0xF08D || op_without_n == 0xF09D ||
                     op_without_n == 0xF00D || op_without_n == 0xF01D || op_without_n == 0xF02D || op_without_n == 0xF03D || op_without_n == 0xF06D ||
                     op_without_n == 0xF0AD || op_without_n == 0xF0BD ||
                     op_without_n == 0xF07D || op_without_n == 0xF0ED || op_without_n == 0xF0FD) { }
            else if (op_without_nm == 0xF008) { regs_read[m] = 1; }
            else if (op_without_nm == 0xF00A) { regs_read[n] = 1; }
            else if (op_without_nm == 0xF009) { regs_read[m] = regs_written[m] = 1; }
            else if (op_without_nm == 0xF00B) { regs_read[n] = regs_written[n] = 1; }
            else if (op_without_nm == 0xF006) { regs_read[0] = regs_read[m] = 1; }
            else if (op_without_nm == 0xF007) { regs_read[0] = regs_read[n] = 1; }
            else { regs_read[n] = regs_written[n] = 1; }
        };
        bool regs_read[16] = {}, regs_written[16] = {};
        for (u32 q = 0; q <= nxseg; q++) {
            const u16 *seg_ops = q ? xseg[q - 1].ops : opcodes;
            const u32 seg_nops = q ? xseg[q - 1].nops : nops;
            for (u32 k = 0; k < seg_nops; k++) {
                bool op_regs_read[16] = {}, op_regs_written[16] = {};
                scan_regs(seg_ops[k], op_regs_read, op_regs_written);
                for (i32 i = 0; i < 16; i++) {
                    regs_read[i] = regs_read[i] || op_regs_read[i];
                    regs_written[i] = regs_written[i] || op_regs_written[i];
                }
            }
        }

        i32 block_seq = seq++;
        char block_name[32], proto_r_name[32], proto_w_name[32], proto_d_name[32], blk_proto_name[32];
        snprintf(block_name, sizeof block_name, "sh4blk_%d", block_seq);
        snprintf(proto_r_name, sizeof proto_r_name, "sh4pr_%d", block_seq);
        snprintf(proto_w_name, sizeof proto_w_name, "sh4pw_%d", block_seq);
        snprintf(proto_d_name, sizeof proto_d_name, "sh4pd_%d", block_seq);
        snprintf(blk_proto_name, sizeof blk_proto_name, "sh4bp_%d", block_seq);
        MIR_module_t mod = MIR_new_module(ctx, block_name);
        MIR_type_t proto_r_ret_type = MIR_T_U64;
        MIR_item_t proto_r = MIR_new_proto(ctx, proto_r_name, 1, &proto_r_ret_type, 3, MIR_T_P, "cpu", MIR_T_U32, "a", MIR_T_U32, "s");
        MIR_item_t proto_w = MIR_new_proto(ctx, proto_w_name, 0, nullptr, 4, MIR_T_P, "cpu", MIR_T_U32, "a", MIR_T_U32, "s", MIR_T_U64, "v");
        MIR_item_t proto_d = MIR_new_proto(ctx, proto_d_name, 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_U32, "o");
        char proto_pref_name[32];
        snprintf(proto_pref_name, sizeof proto_pref_name, "sh4pref_%d", block_seq);
        MIR_item_t proto_pref = MIR_new_proto(ctx, proto_pref_name, 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_U32, "addr");
        char proto_frchg_name[32];
        snprintf(proto_frchg_name, sizeof proto_frchg_name, "sh4frchg_%d", block_seq);
        MIR_item_t proto_frchg = MIR_new_proto(ctx, proto_frchg_name, 0, nullptr, 1, MIR_T_P, "cpu");
        char proto_ftrv_name[32];
        snprintf(proto_ftrv_name, sizeof proto_ftrv_name, "sh4ftrv_%d", block_seq);
        MIR_item_t proto_ftrv = MIR_new_proto(ctx, proto_ftrv_name, 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_U32, "n");
        char proto_ldsf_name[32];
        snprintf(proto_ldsf_name, sizeof proto_ldsf_name, "sh4ldsf_%d", block_seq);
        MIR_item_t proto_ldsf = MIR_new_proto(ctx, proto_ldsf_name, 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_U32, "val");
        char proto_ldcsr_name[32];
        snprintf(proto_ldcsr_name, sizeof proto_ldcsr_name, "sh4ldcsr_%d", block_seq);
        MIR_item_t proto_ldcsr = MIR_new_proto(ctx, proto_ldcsr_name, 0, nullptr, 2, MIR_T_P, "cpu", MIR_T_U32, "val");
        char proto_rte_name[32];
        snprintf(proto_rte_name, sizeof proto_rte_name, "sh4rte_%d", block_seq);
        MIR_item_t proto_rte = MIR_new_proto(ctx, proto_rte_name, 0, nullptr, 1, MIR_T_P, "cpu");
        char proto_ldtlb_name[32];
        snprintf(proto_ldtlb_name, sizeof proto_ldtlb_name, "sh4ldtlb_%d", block_seq);
        MIR_item_t proto_ldtlb = MIR_new_proto(ctx, proto_ldtlb_name, 0, nullptr, 1, MIR_T_P, "cpu");
        char proto_fschg_name[32];
        snprintf(proto_fschg_name, sizeof proto_fschg_name, "sh4fschg_%d", block_seq);
        MIR_item_t proto_fschg = MIR_new_proto(ctx, proto_fschg_name, 0, nullptr, 1, MIR_T_P, "cpu");
        char proto_sqrt_name[32];
        snprintf(proto_sqrt_name, sizeof proto_sqrt_name, "sh4psq_%d", block_seq);
        MIR_type_t proto_sqrt_ret_type = MIR_T_F;
        MIR_item_t proto_sqrt = MIR_new_proto(ctx, proto_sqrt_name, 1, &proto_sqrt_ret_type, 1, MIR_T_F, "x");
        char proto_sqrt_d_name[32];
        snprintf(proto_sqrt_d_name, sizeof proto_sqrt_d_name, "sh4pdsq_%d", block_seq);
        MIR_type_t proto_sqrt_d_ret_type = MIR_T_D;
        MIR_item_t proto_sqrt_d = MIR_new_proto(ctx, proto_sqrt_d_name, 1, &proto_sqrt_d_ret_type, 1, MIR_T_D, "x");
        char proto_link_name[32];
        snprintf(proto_link_name, sizeof proto_link_name, "sh4plk_%d", block_seq);
        MIR_type_t proto_link_ret_type = MIR_T_P;
        MIR_item_t proto_link = MIR_new_proto(ctx, proto_link_name, 1, &proto_link_ret_type, 1, MIR_T_P, "cpu");
        char proto_x_name[32];
        snprintf(proto_x_name, sizeof proto_x_name, "sh4px_%d", block_seq);
        MIR_type_t proto_x_ret_type = MIR_T_U32;
        MIR_item_t proto_x = MIR_new_proto(ctx, proto_x_name, 1, &proto_x_ret_type, 4, MIR_T_P, "cpu", MIR_T_U32, "va", MIR_T_U32, "fpc", MIR_T_U32, "cell");
        MIR_item_t blk_proto = MIR_new_proto(ctx, blk_proto_name, 0, nullptr, 0);
#if SH4_REFINE_STATS
        char proto_ras_name[32];
        snprintf(proto_ras_name, sizeof proto_ras_name, "sh4ras_%d", block_seq);
        MIR_item_t proto_ras = MIR_new_proto(ctx, proto_ras_name, 0, nullptr, 2, MIR_T_U32, "kind", MIR_T_U32, "value");
#endif
        MIR_item_t func_item = MIR_new_func(ctx, block_name, 0, nullptr, 0);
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
            char reg_name[8];
            snprintf(reg_name, sizeof reg_name, "fv%d", i);
            fv[i] = MIR_new_func_reg(ctx, func, MIR_T_F, reg_name);
        }
        MIR_reg_t dt0 = MIR_new_func_reg(ctx, func, MIR_T_D, "dt0");
        MIR_reg_t dt1 = MIR_new_func_reg(ctx, func, MIR_T_D, "dt1");
        MIR_reg_t dt2 = MIR_new_func_reg(ctx, func, MIR_T_D, "dt2");

        MIR_reg_t gpr_reg[16];
        u32 npin = regpin < sh4_rpin_max ? regpin : sh4_rpin_max;
        for (i32 i = 0; i < 16; i++) {
            char reg_name[8];
            if (sh4_rpinned(static_cast<u32>(i), npin)) {
                snprintf(reg_name, sizeof reg_name, "gR%d", i);
                gpr_reg[i] = MIR_new_global_func_reg(ctx, func, MIR_T_I64, reg_name, sh4_rpin_hr[static_cast<u32>(i) - sh4_rpin_base]);
            } else {
                snprintf(reg_name, sizeof reg_name, "r%d", i);
                gpr_reg[i] = MIR_new_func_reg(ctx, func, MIR_T_I64, reg_name);
            }
        }

        auto cpu_field = [&](i64 off) { return MIR_new_mem_op(ctx, MIR_T_I32, off, cpu, 0, 1); };
        auto reg_op = [&](MIR_reg_t reg) { return MIR_new_reg_op(ctx, reg); };
        auto int_op = [&](i64 value) { return MIR_new_int_op(ctx, value); };
        auto emit3 = [&](MIR_insn_code_t insn_code, MIR_op_t dst, MIR_op_t src1, MIR_op_t src2) { MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, insn_code, dst, src1, src2)); };
        auto emit2 = [&](MIR_insn_code_t insn_code, MIR_op_t dst, MIR_op_t src) { MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, insn_code, dst, src)); };
#if SH4_REFINE_STATS
        MIR_reg_t rst0 = MIR_new_func_reg(ctx, func, MIR_T_I64, "rst0"), rst1 = MIR_new_func_reg(ctx, func, MIR_T_I64, "rst1"),
                  rst2 = MIR_new_func_reg(ctx, func, MIR_T_I64, "rst2");
        auto stat = [&](u64 *counter, i64 amount = 1) {
            if (!amount) return;
            emit2(MIR_MOV, reg_op(rst0), int_op(reinterpret_cast<i64>(counter)));
            emit2(MIR_MOV, reg_op(rst1), MIR_new_mem_op(ctx, MIR_T_I64, 0, rst0, 0, 1));
            emit3(MIR_ADD, reg_op(rst1), reg_op(rst1), int_op(amount));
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
                u32 gpr_index = sh4_rpin_base + p2;
                emit2(MIR_MOV, cpu_field(layout.r + static_cast<i64>(gpr_index) * 4), gpr(gpr_index));
            }
        };
        auto pin_csync_post = [&] {
            for (u32 p2 = SH4_JIT_RPIN_NCALLEE; p2 < npin; p2++) {
                u32 gpr_index = sh4_rpin_base + p2;
                emit2(MIR_MOV, gpr(gpr_index), cpu_field(layout.r + static_cast<i64>(gpr_index) * 4));
            }
        };
        auto log_imm = [&](MIR_insn_code_t insn_code, MIR_op_t dst, MIR_op_t src, i64 imm) {
            emit2(MIR_MOV, reg_op(tmp3), int_op(imm));
            emit3(insn_code, dst, src, reg_op(tmp3));
        };
        auto store_sr_t = [&](MIR_reg_t tbit_value) {
            emit2(MIR_MOV, reg_op(tmp2), cpu_field(layout.sr));
            emit3(MIR_ANDS, reg_op(tmp2), reg_op(tmp2), int_op(-2));
            emit3(MIR_ORS, reg_op(tmp2), reg_op(tmp2), reg_op(tbit_value));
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
        auto host_base = [&](void *base) {
            if (!base_done) {
                emit2(MIR_MOV, reg_op(tbase), int_op(reinterpret_cast<i64>(base)));
                base_done = true;
            }
            return tbase;
        };
        auto mem_ty = [&](i32 size) { return size == 1 ? MIR_T_U8 : size == 2 ? MIR_T_U16 : MIR_T_U32; };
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
        u32 blk_start = link ? link->start_pc : 0;
        u32 cp_kmask = 0;
        u32 cp_kval[16] = {};
        bool cp_avalid = false;
        u32 cp_addr = 0;
        auto cp_is_ram = [](u32 addr) {
            return (addr >> 29) != 7u && ((addr & 0x1FFF'FFFFu) - 0x0C00'0000u) < 0x0200'0000u;
        };
        auto cp_lit_read = [&](u32 addr, i32 size, u32 &out) -> bool {
            if (mmu || !ram_ptr || !bake_state) return false;
            u32 pa = addr & 0x1FFF'FFFFu;
            if (pa - 0x0C00'0000u >= 0x0200'0000u) return false;
            u32 off = pa & 0x00FF'FFFFu;
            if (bake_state(off) != 1) return false;
            const u8 *lit_ptr = static_cast<const u8 *>(ram_ptr) + off;
            out = (size == 2) ? static_cast<u32>(static_cast<i32>(static_cast<i16>(*reinterpret_cast<const u16 *>(lit_ptr))))
                             : *reinterpret_cast<const u32 *>(lit_ptr);
            return true;
        };
        auto cp_step = [&](u16 op, u32 pc) {
            auto is_known = [&](u32 reg) { return (cp_kmask >> reg) & 1u; };
            u32 n = (op >> 8) & 0xF, m = (op >> 4) & 0xF;
            u16 op_high_nibble = op & 0xF000;
            cp_avalid = false;
            auto set_known_addr = [&](bool known, u32 addr) {
                if (known) {
                    cp_avalid = true;
                    cp_addr = addr;
                }
            };
            if (op_high_nibble == 0x9000) set_known_addr(true, pc + 4 + ((op & 0xFFu) << 1)); // MOV.W @(disp,PC)
            else if (op_high_nibble == 0xD000) set_known_addr(true, ((pc & ~3u) + 4) + ((op & 0xFFu) << 2)); // MOV.L @(disp,PC)
            else if (op_high_nibble == 0x6000 && (op & 0xF) <= 2) set_known_addr(is_known(m), cp_kval[m]); // MOV.x @Rm,Rn
            else if (op_high_nibble == 0x6000 && (op & 0xF) >= 4 && (op & 0xF) <= 6) set_known_addr(is_known(m), cp_kval[m]); // @Rm+
            else if (op_high_nibble == 0x2000 && (op & 0xF) <= 2) set_known_addr(is_known(n), cp_kval[n]); // MOV.x Rm,@Rn
            else if (op_high_nibble == 0x2000 && (op & 0xF) >= 4 && (op & 0xF) <= 6) set_known_addr(is_known(n), cp_kval[n] - (1u << ((op & 0xF) - 4))); // @-Rn
            else if (op_high_nibble == 0x5000) set_known_addr(is_known(m), cp_kval[m] + ((op & 0xFu) << 2)); // MOV.L @(disp,Rm),Rn
            else if (op_high_nibble == 0x1000) set_known_addr(is_known(n), cp_kval[n] + ((op & 0xFu) << 2)); // MOV.L Rm,@(disp,Rn)
            else if (op_high_nibble == 0x0000 && (op & 0xF) >= 0xC && (op & 0xF) <= 0xE) set_known_addr(is_known(m) && is_known(0), cp_kval[m] + cp_kval[0]); // @(R0,Rm) ld
            else if (op_high_nibble == 0x0000 && (op & 0xF) >= 0x4 && (op & 0xF) <= 0x6) set_known_addr(is_known(n) && is_known(0), cp_kval[n] + cp_kval[0]); // @(R0,Rn) st
            else if ((op & 0xFF00) == 0x8400 || (op & 0xFF00) == 0x8500) set_known_addr(is_known(m), cp_kval[m] + ((op & 0xFu) << ((op >> 8) & 1))); // @(disp,Rm),R0
            else if ((op & 0xFF00) == 0x8000 || (op & 0xFF00) == 0x8100) set_known_addr(is_known(m), cp_kval[m] + ((op & 0xFu) << ((op >> 8) & 1))); // R0,@(disp,Rn)
            else if (op_high_nibble == 0xF000 && (op & 0xF) >= 6 && (op & 0xF) <= 0xB) { // FMOV mem forms
                u32 op_low_nibble = op & 0xF;
                if (op_low_nibble == 6) set_known_addr(is_known(m) && is_known(0), cp_kval[m] + cp_kval[0]); // FMOV @(R0,Rm),FRn
                else if (op_low_nibble == 7) set_known_addr(is_known(n) && is_known(0), cp_kval[n] + cp_kval[0]); // FMOV FRm,@(R0,Rn)
                else if (op_low_nibble == 8 || op_low_nibble == 9) set_known_addr(is_known(m), cp_kval[m]); // FMOV @Rm(+),FRn
                else if (op_low_nibble == 0xA) set_known_addr(is_known(n), cp_kval[n]); // FMOV FRm,@Rn
                /* FMOV FRm,@-Rn: the pre-decrement is 4 or 8 bytes depending on live FPSCR.SZ */
            }
            u32 old_kmask = cp_kmask;
            u32 old_n = cp_kval[n], old_m = cp_kval[m];
            bool op_regs_read[16] = {}, op_regs_written[16] = {};
            scan_regs(op, op_regs_read, op_regs_written);
            for (i32 i = 0; i < 16; i++) if (op_regs_written[i]) cp_kmask &= ~(1u << i);
            if (op_high_nibble == 0xE000) {
                cp_kval[n] = static_cast<u32>(static_cast<i32>(static_cast<i8>(op & 0xFF)));
                cp_kmask |= 1u << n;
            } else if (op_high_nibble == 0x7000) {
                if (old_kmask & (1u << n)) {
                    cp_kval[n] = old_n + static_cast<u32>(static_cast<i32>(static_cast<i8>(op & 0xFF)));
                    cp_kmask |= 1u << n;
                }
            } else if (op_high_nibble == 0x6000 && (op & 0xF) == 3) {
                if (old_kmask & (1u << m)) {
                    cp_kval[n] = old_m;
                    cp_kmask |= 1u << n;
                }
            } else if ((op & 0xFF00) == 0xC700) { // MOVA
                cp_kval[0] = (pc & ~3u) + 4 + ((op & 0xFFu) << 2);
                cp_kmask |= 1u;
            } else if (op_high_nibble == 0x9000) {
                u32 literal;
                if (cp_lit_read(pc + 4 + ((op & 0xFFu) << 1), 2, literal)) {
                    cp_kval[n] = literal;
                    cp_kmask |= 1u << n;
                }
            } else if (op_high_nibble == 0xD000) {
                u32 literal;
                if (cp_lit_read(((pc & ~3u) + 4) + ((op & 0xFFu) << 2), 4, literal)) {
                    cp_kval[n] = literal;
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
            } else if (op_high_nibble == 0x6000 && (op & 0xF) >= 4 && (op & 0xF) <= 6) {
                if (old_kmask & (1u << m)) {
                    cp_kval[m] = old_m + (1u << ((op & 0xF) - 4));
                    cp_kmask |= 1u << m;
                }
            } else if (op_high_nibble == 0x2000 && (op & 0xF) >= 4 && (op & 0xF) <= 6) {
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
        auto is_delayed_branch = [](u16 op) {
            return (op & 0xF000) == 0xA000 || (op & 0xF000) == 0xB000 ||
                   (op & 0xFF00) == 0x8D00 || (op & 0xFF00) == 0x8F00 ||
                   (op & 0xF0FF) == 0x402B || (op & 0xF0FF) == 0x400B ||
                   (op & 0xF0FF) == 0x0023 || (op & 0xF0FF) == 0x0003 || op == 0x000B;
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
            MIR_label_t Lxlate_call = MIR_new_label(ctx), Lxlate_done = MIR_new_label(ctx);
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
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lxlate_call), reg_op(tpa), reg_op(tptr)));
                emit2(MIR_MOV, reg_op(tpa), MIR_new_mem_op(ctx, MIR_T_U32, dxl + 4, cpu, tmp_const, 1));
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, MIR_T_U32, layout.tlb_epoch, cpu, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lxlate_call), reg_op(tpa), reg_op(tval)));
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, MIR_T_I32, dxl + 8, cpu, tmp_const, 1));
                emit3(MIR_ADD, reg_op(txa), reg_op(txa), reg_op(tval));
                emit2(MIR_UEXT32, reg_op(txa), reg_op(txa));
                SH4_STAT(&g_refine.acc_xlate_hit);
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lxlate_done)));
            }
            MIR_append_insn(ctx, func_item, Lxlate_call);
            emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(is_write ? xlate_wr : xlate_rd)));
            u32 fpc = fault_pc_for_cell();
            pin_csync_pre();
            MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 7, MIR_new_ref_op(ctx, proto_x), reg_op(tfn), reg_op(txa), reg_op(cpu), reg_op(va_r), int_op(static_cast<i64>(fpc)), int_op(static_cast<i64>(cur_cell))));
            pin_csync_post();
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lfault), reg_op(txa), int_op(0)));
            MIR_append_insn(ctx, func_item, Lxlate_done);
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
        auto emit_oc_idx = [&](MIR_reg_t addr, MIR_label_t Lmiss) {
            emit3(MIR_AND, reg_op(tmp_const), reg_op(addr), int_op(0xFC00'0000));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lmiss), reg_op(tmp_const), int_op(0x7C00'0000)));
            MIR_label_t Loix1 = MIR_new_label(ctx), Lidx = MIR_new_label(ctx);
            emit2(MIR_MOV, reg_op(tmp_const), MIR_new_mem_op(ctx, MIR_T_U32, layout.ccr, cpu, 0, 1));
            emit3(MIR_ANDS, reg_op(tmp_const), reg_op(tmp_const), int_op(0x80)); // CCR.OIX
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Loix1), reg_op(tmp_const), int_op(0)));
            emit3(MIR_AND, reg_op(tmp_const), reg_op(addr), int_op(0x2000));
            emit3(MIR_URSH, reg_op(tmp_const), reg_op(tmp_const), int_op(1));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lidx)));
            MIR_append_insn(ctx, func_item, Loix1);
            emit3(MIR_AND, reg_op(tmp_const), reg_op(addr), int_op(0x0200'0000));
            emit3(MIR_URSH, reg_op(tmp_const), reg_op(tmp_const), int_op(13));
            MIR_append_insn(ctx, func_item, Lidx);
            emit3(MIR_AND, reg_op(tpa), reg_op(addr), int_op(0xFFF));
            emit3(MIR_OR, reg_op(tmp_const), reg_op(tmp_const), reg_op(tpa));
            emit3(MIR_ADD, reg_op(tmp_const), reg_op(tmp_const), reg_op(cpu));
        };
        auto emit_load = [&](MIR_reg_t addr, i32 size, MIR_reg_t dst) {
            if (blk_hostmem) {
                if (cp_avalid && cp_is_ram(cp_addr)) {
                    u64 window_off = cp_addr;
                    if (window_off < 0x7FFF'F000ull) {
                        flush_dirty_regs();
                        flush_dirty_t();
                        stage_fault_pc();
                        SH4_STAT(&g_refine.acc_window_cf);
                        emit2(MIR_MOV, reg_op(tptr), MIR_new_mem_op(ctx, MIR_T_I64, layout.mmu_win_base, cpu, 0, 1));
                        emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(size), static_cast<i64>(window_off), tptr, 0, 1));
                        if (size == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
                        else if (size == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
                        else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
                        return;
                    }
                }
                win_ptr(addr);
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(size), 0, tptr, 0, 1));
                if (size == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
                else if (size == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
                else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
                return;
            }
            MIR_reg_t bus_addr = addr;
            if (mmu) {
                emit_xlate(addr, false);
                bus_addr = txa;
            }
            if (nofast) {
                emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(bus_read)));
                pin_csync_pre();
                MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_r), reg_op(tfn), reg_op(tval), reg_op(cpu), reg_op(bus_addr), int_op(size)));
                pin_csync_post();
                if (size == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
                else if (size == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
                else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
                return;
            }
            if (blk_fastmem) {
                if (cp_avalid && cp_is_ram(cp_addr)) {
                    MIR_reg_t fastmem_base = (cp_addr < 0x8000'0000u) ? host_base(fm_base_v) : host_base_hi();
                    i64 fastmem_disp = (cp_addr < 0x8000'0000u) ? static_cast<i64>(cp_addr) : static_cast<i64>(cp_addr) - 0x1'0000'0000ll;
                    SH4_STAT(&g_refine.acc_fastmem_cf);
                    emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(size), fastmem_disp, fastmem_base, 0, 1));
                    if (size == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
                    else if (size == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
                    else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
                    return;
                }
                SH4_STAT(&g_refine.acc_fastmem);
                emit2(MIR_UEXT32, reg_op(tpa), reg_op(bus_addr));
                emit3(MIR_ADD, reg_op(tptr), reg_op(host_base(fm_base_v)), reg_op(tpa));
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(size), 0, tptr, 0, 1));
                if (size == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
                else if (size == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
                else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
                return;
            }
            MIR_label_t Lram = MIR_new_label(ctx), Ldone = MIR_new_label(ctx);
            ram_chk(bus_addr, Lram);
            if (!mmu) {
                MIR_label_t Lcall = MIR_new_label(ctx);
                emit_oc_idx(bus_addr, Lcall);
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(size), layout.oc, tmp_const, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldone)));
                MIR_append_insn(ctx, func_item, Lcall);
            }
            SH4_STAT(&g_refine.acc_dem_bus);
            emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(bus_read)));
            pin_csync_pre();
            MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_r), reg_op(tfn), reg_op(tval), reg_op(cpu), reg_op(bus_addr), int_op(size)));
            pin_csync_post();
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldone)));
            MIR_append_insn(ctx, func_item, Lram);
            SH4_STAT(&g_refine.acc_dem_ram);
            ram_host_ptr();
            emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, mem_ty(size), 0, tptr, 0, 1));
            MIR_append_insn(ctx, func_item, Ldone);
            if (size == 1) emit2(MIR_EXT8, reg_op(dst), reg_op(tval));
            else if (size == 2) emit2(MIR_EXT16, reg_op(dst), reg_op(tval));
            else emit2(MIR_MOV, reg_op(dst), reg_op(tval));
        };
        auto emit_store = [&](MIR_reg_t addr, i32 size, MIR_reg_t val) {
            if (blk_hostmem) {
                if (cp_avalid && cp_is_ram(cp_addr)) {
                    u64 window_off = cp_addr;
                    if (window_off < 0x7FFF'F000ull) {
                        flush_dirty_regs();
                        flush_dirty_t();
                        stage_fault_pc();
                        SH4_STAT(&g_refine.acc_window_cf);
                        emit2(MIR_MOV, reg_op(tptr), MIR_new_mem_op(ctx, MIR_T_I64, layout.mmu_win_base, cpu, 0, 1));
                        emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(size), static_cast<i64>(window_off), tptr, 0, 1), reg_op(val));
                        return;
                    }
                }
                MIR_label_t Lsq{}, Lsq_done{};
                if (size == 4) {
                    Lsq = MIR_new_label(ctx);
                    Lsq_done = MIR_new_label(ctx);
                    if (mmu) {
                        flush_dirty_regs();
                        flush_dirty_t();
                    }
                    emit3(MIR_AND, reg_op(tmp_const), reg_op(addr), int_op(0xFC00'0000));
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lsq), reg_op(tmp_const), int_op(0xE000'0000)));
                    staged_fault_pc = no_staged_fault_pc;
                }
                win_ptr(addr);
                emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(size), 0, tptr, 0, 1), reg_op(val));
                if (size == 4) {
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lsq_done)));
                    MIR_append_insn(ctx, func_item, Lsq);
                    // With the MMU on, an SQ store is TLB-checked like any data write: protection, initial page
                    // write, miss.
                    MIR_reg_t sq_addr = addr;
                    if (mmu && dxl_on) {
                        emit_xlate(addr, true);
                        sq_addr = txa;
                    }
                    emit3(MIR_AND, reg_op(tpa), reg_op(sq_addr), int_op(0x20));
                    emit3(MIR_ADD, reg_op(tpa), reg_op(tpa), reg_op(cpu));
                    emit3(MIR_AND, reg_op(tmp_const), reg_op(sq_addr), int_op(0x1F));
                    emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_U32, layout.sq, tpa, tmp_const, 1), reg_op(val));
                    MIR_append_insn(ctx, func_item, Lsq_done);
                    staged_fault_pc = no_staged_fault_pc;
                }
                return;
            }
            MIR_reg_t bus_addr = addr;
            if (mmu) {
                emit_xlate(addr, true);
                bus_addr = txa;
            }
            if (nofast) {
                emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(bus_write)));
                pin_csync_pre();
                MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_w), reg_op(tfn), reg_op(cpu), reg_op(bus_addr), int_op(size), reg_op(val)));
                pin_csync_post();
                return;
            }
            if (blk_fastmem) {
                if (cp_avalid && cp_is_ram(cp_addr)) {
                    MIR_reg_t fastmem_base = (cp_addr < 0x8000'0000u) ? host_base(fm_base_v) : host_base_hi();
                    i64 fastmem_disp = (cp_addr < 0x8000'0000u) ? static_cast<i64>(cp_addr) : static_cast<i64>(cp_addr) - 0x1'0000'0000ll;
#if DC_CF_VERIFY
                    {
                        emit2(MIR_UEXT32, reg_op(tpa), reg_op(addr));
                        emit3(MIR_ADD, reg_op(tptr), reg_op(host_base(fm_base_v)), reg_op(tpa));
                        emit3(MIR_ADD, reg_op(tmp3), reg_op(fastmem_base), int_op(fastmem_disp));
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
                        emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(size), 0, tptr, 0, 1), reg_op(val));
                        return;
                    }
#endif
                    emit3(MIR_ADD, reg_op(tptr), reg_op(fastmem_base), int_op(fastmem_disp));
                    emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(size), 0, tptr, 0, 1), reg_op(val));
                    return;
                }
                emit2(MIR_UEXT32, reg_op(tpa), reg_op(bus_addr));
                emit3(MIR_ADD, reg_op(tptr), reg_op(host_base(fm_base_v)), reg_op(tpa));
                emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(size), 0, tptr, 0, 1), reg_op(val));
                return;
            }
            MIR_label_t Lram = MIR_new_label(ctx), Ldone = MIR_new_label(ctx);
            MIR_label_t Lsq = (size == 4) ? MIR_new_label(ctx) : MIR_label_t{};
            ram_chk(bus_addr, Lram);
            if (!mmu) {
                MIR_label_t Lcall = MIR_new_label(ctx);
                emit_oc_idx(bus_addr, Lcall);
                emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(size), layout.oc, tmp_const, 0, 1), reg_op(val));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldone)));
                MIR_append_insn(ctx, func_item, Lcall);
            }
            if (size == 4) {
                emit3(MIR_AND, reg_op(tmp_const), reg_op(bus_addr), int_op(0xFC00'0000));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lsq), reg_op(tmp_const), int_op(0xE000'0000)));
            }
            emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(bus_write)));
            pin_csync_pre();
            MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 6, MIR_new_ref_op(ctx, proto_w), reg_op(tfn), reg_op(cpu), reg_op(bus_addr), int_op(size), reg_op(val)));
            pin_csync_post();
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldone)));
            MIR_append_insn(ctx, func_item, Lram);
            ram_host_ptr();
            emit2(MIR_MOV, MIR_new_mem_op(ctx, mem_ty(size), 0, tptr, 0, 1), reg_op(val));
            if (mark_dirty) {
                emit3(MIR_URSH, reg_op(tmp_const), reg_op(tpa), int_op(12));
                emit2(MIR_MOV, reg_op(tval), MIR_new_mem_op(ctx, MIR_T_U32, layout.page_ver, cpu, tmp_const, 4));
                emit3(MIR_ADD, reg_op(tval), reg_op(tval), int_op(1));
                emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_U32, layout.page_ver, cpu, tmp_const, 4), reg_op(tval));
            }
            if (size == 4) {
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldone)));
                MIR_append_insn(ctx, func_item, Lsq);
                emit3(MIR_AND, reg_op(tpa), reg_op(bus_addr), int_op(0x20));
                emit3(MIR_ADD, reg_op(tpa), reg_op(tpa), reg_op(cpu));
                emit3(MIR_AND, reg_op(tmp_const), reg_op(bus_addr), int_op(0x1F));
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

        for (i32 i = 0; i < 16; i++) if (!sh4_rpinned(static_cast<u32>(i), npin) && (regs_read[i] || ((mmu || nxseg) && regs_written[i]))) emit2(MIR_MOV, gpr(i), cpu_field(layout.r + static_cast<i64>(i) * 4));
#if SH4_RPIN_AUDIT
        {
            i64 reg_moves = 0;
            for (i32 i = 0; i < 7; i++) {
                if (regs_read[i] || (mmu && regs_written[i])) reg_moves++;
                if (regs_written[i]) reg_moves++;
            }
            emit2(MIR_MOV, reg_op(tmp_const), int_op(reinterpret_cast<i64>(&g_rpin_audit[0])));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmp_const, 0, 1));
            emit3(MIR_ADD, reg_op(tmp1), reg_op(tmp1), int_op(reg_moves));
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
        auto touches_mem = [](u16 op) {
            u16 op_without_nm = op & 0xF00F, op_high_byte = op & 0xFF00, op_without_n = op & 0xF0FF;
            return op_without_nm == 0x6000 || op_without_nm == 0x6001 || op_without_nm == 0x6002 || op_without_nm == 0x6004 || op_without_nm == 0x6005 || op_without_nm == 0x6006
                || op_without_nm == 0x2000 || op_without_nm == 0x2001 || op_without_nm == 0x2002 || op_without_nm == 0x2004 || op_without_nm == 0x2005 || op_without_nm == 0x2006
                || op_without_nm == 0x000C || op_without_nm == 0x000D || op_without_nm == 0x000E || op_without_nm == 0x0004 || op_without_nm == 0x0005 || op_without_nm == 0x0006
                || (op & 0xF000) == 0x5000 || (op & 0xF000) == 0x1000
                || op_high_byte == 0x8400 || op_high_byte == 0x8500 || op_high_byte == 0x8000 || op_high_byte == 0x8100
                || op_high_byte == 0xC000 || op_high_byte == 0xC100 || op_high_byte == 0xC200 || op_high_byte == 0xC400 || op_high_byte == 0xC500 || op_high_byte == 0xC600
                || op_without_nm == 0xF006 || op_without_nm == 0xF007 || op_without_nm == 0xF008 || op_without_nm == 0xF009 || op_without_nm == 0xF00A || op_without_nm == 0xF00B
                || op_without_nm == 0x000F || op_without_nm == 0x400F
                || op_without_n == 0x4002 || op_without_n == 0x4012 || op_without_n == 0x4022 || op_without_n == 0x4052
                || op_without_n == 0x4006 || op_without_n == 0x4016 || op_without_n == 0x4026 || op_without_n == 0x4056 || op_without_n == 0x4013 || op_without_n == 0x4017
                || op_without_n == 0x4003 || op_without_n == 0x4023 || op_without_n == 0x4033 || op_without_n == 0x4032 || op_without_n == 0x4043 || op_without_n == 0x40F2 || op_without_n == 0x4062
                || op_without_n == 0x4027 || op_without_n == 0x4037 || op_without_n == 0x4047 || op_without_n == 0x40F6
                || (op & 0xF08F) == 0x4087 || (op & 0xF08F) == 0x4083
                || op_without_n == 0x4066 || op_without_n == 0x4007
                || op_high_byte == 0xCC00 || op_high_byte == 0xCD00 || op_high_byte == 0xCE00 || op_high_byte == 0xCF00;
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
        emit_context.blk_off = link ? link->blk_off : 0;
        emit_context.end_pc = end_pc;
        emit_context.nops = nops;
        emit_context.cur_pr = cur_pr;
        emit_context.cur_sz = cur_sz;
        emit_context.mmu = mmu;
        emit_context.nofast = nofast;
        emit_context.lit_pg_mask = link ? link->lit_pg_mask : 0;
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
        emit_context.regs_read = regs_read;
        emit_context.regs_written = regs_written;
        emit_context.fsca_table = fsca_table;
        emit_context.have_delayed = &have_delayed;
        emit_context.ends_in_branch = &ends_in_branch;
        emit_context.is_rte = &is_rte;
        emit_context.wrote_t = &wrote_t;
        emit_context.dirty_t = &dirty_t;
        emit2(MIR_MOV, reg_op(tmc), MIR_new_mem_op(ctx, MIR_T_I64, layout.mc_ptr, cpu, 0, 1));
        bool use_gnext = hardlink && link && link->edge_slot;
        if (use_gnext) emit2(MIR_MOV, reg_op(gnext), reg_op(gret));

        auto absload = [&](MIR_reg_t dst, i64 addr, MIR_type_t type) {
            if (addr == static_cast<i64>(static_cast<i32>(addr))) {
                emit2(MIR_MOV, reg_op(dst), MIR_new_mem_op(ctx, type, addr, 0, 0, 1));
            } else {
                emit2(MIR_MOV, reg_op(dst), int_op(addr));
                emit2(MIR_MOV, reg_op(dst), MIR_new_mem_op(ctx, type, 0, dst, 0, 1));
            }
        };
        auto edge_tail_to = [&](u32 edge_index, u32 va, MIR_label_t Lno_link) {
            if (link->bake_fi[edge_index] && link->bake_va[edge_index] == va) {
                if (link->bake_unguarded && !mmu) {
                    emit2(MIR_MOV, reg_op(tmp1), int_op(reinterpret_cast<i64>(link->bake_block[edge_index])));
                    emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, link->cur_block_off, cpu, 0, 1), reg_op(tmp1));
                    emit2(MIR_MOV, reg_op(gnext), int_op(reinterpret_cast<i64>(link->bake_fi[edge_index])));
                    link->out_baked_mask |= static_cast<u8>(1u << edge_index);
                    return;
                }
                MIR_label_t Lslot = MIR_new_label(ctx);
                absload(tmp1, reinterpret_cast<i64>(reinterpret_cast<char *>(link->bake_block[edge_index]) + link->native_gen_off), MIR_T_U32);
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lslot), reg_op(tmp1), int_op(static_cast<i64>(link->bake_gen[edge_index]))));
                emit2(MIR_MOV, reg_op(tmp1), int_op(reinterpret_cast<i64>(link->bake_block[edge_index])));
                emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, link->cur_block_off, cpu, 0, 1), reg_op(tmp1));
                emit2(MIR_MOV, reg_op(gnext), int_op(reinterpret_cast<i64>(link->bake_fi[edge_index])));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lno_link)));
                MIR_append_insn(ctx, func_item, Lslot);
                link->out_baked_mask |= static_cast<u8>(1u << edge_index);
            }
            absload(tmp1, reinterpret_cast<i64>(link->edge_slot + edge_index), MIR_T_I64);
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lno_link), reg_op(tmp1), int_op(0)));
            if (link->sens_off) {
                MIR_label_t Lslice_ok = MIR_new_label(ctx);
                emit2(MIR_MOV, reg_op(tmp2), MIR_new_mem_op(ctx, MIR_T_U8, link->sens_off, tmp1, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lslice_ok), reg_op(tmp2), int_op(0)));
                emit2(MIR_MOV, reg_op(tmp2), MIR_new_mem_op(ctx, MIR_T_U32, layout.fpscr, cpu, 0, 1));
                emit3(MIR_URSH, reg_op(tmp2), reg_op(tmp2), int_op(19));
                emit3(MIR_AND, reg_op(tmp2), reg_op(tmp2), int_op(3));
                emit2(MIR_MOV, reg_op(tmp3), MIR_new_mem_op(ctx, MIR_T_U8, link->slice_off, tmp1, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lno_link), reg_op(tmp3), reg_op(tmp2)));
                MIR_append_insn(ctx, func_item, Lslice_ok);
            }
            emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, link->cur_block_off, cpu, 0, 1), reg_op(tmp1));
            emit2(MIR_MOV, reg_op(gnext), MIR_new_mem_op(ctx, MIR_T_I64, link->native_fi_off, tmp1, 0, 1));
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
            const u16 *seg_ops = q ? xseg[q - 1].ops : ops0;
            const u32 seg_nops = q ? xseg[q - 1].nops : nops0;
            for (u32 k = 0; k < seg_nops; k++) {
                if (core::is_fpu_opcode(seg_ops[k])) seg_fpu[q] = true;
                if (sh4_slice_write(seg_ops[k])) seg_slice[q] = true;
            }
        }
        u32 cur_seg = 0;
        auto seg_index = [&](u32 va) -> i32 {
            if (seg_slice[cur_seg]) return -1;
            for (u32 q = 0; q < nseg; q++) if (seg_pc[q] == va) return static_cast<i32>(q);
            return -1;
        };
        u32 ext_targets[2] = {}, n_ext_targets = 0;
        const u32 region_page_mask = (link && link->lit_pg_mask) ? link->lit_pg_mask : 0x3FFu;
        for (u32 q = 0; q < nseg && nxseg; q++) {
            const u16 *seg_ops = q ? xseg[q - 1].ops : ops0;
            const u32 seg_nops = q ? xseg[q - 1].nops : nops0, seg_start_pc = seg_pc[q];
            u32 targets[2] = {}, n_targets = 0;
            cur_seg = q;
            if (seg_nops >= 2 && (seg_ops[seg_nops - 2] & 0xE000) == 0xA000) {
                targets[0] = seg_start_pc + (seg_nops - 2) * 2 + 4 + static_cast<u32>(sign_extend<12>(seg_ops[seg_nops - 2] & 0xFFF)) * 2;
                n_targets = 1;
            } else if (seg_nops >= 2 && (seg_ops[seg_nops - 2] & 0xFD00) == 0x8D00) {
                targets[0] = seg_start_pc + (seg_nops - 2) * 2 + 4 + static_cast<u32>(sign_extend<8>(seg_ops[seg_nops - 2] & 0xFF)) * 2;
                targets[1] = seg_start_pc + (seg_nops - 2) * 2 + 4;
                n_targets = 2;
            } else if (seg_nops >= 1 && (seg_ops[seg_nops - 1] & 0xFD00) == 0x8900) {
                targets[0] = seg_start_pc + (seg_nops - 1) * 2 + 4 + static_cast<u32>(sign_extend<8>(seg_ops[seg_nops - 1] & 0xFF)) * 2;
                targets[1] = seg_start_pc + (seg_nops - 1) * 2 + 2;
                n_targets = 2;
            }
            for (u32 i = 0; i < n_targets; i++) {
                if (seg_index(targets[i]) >= 0 || (mmu && ((targets[i] ^ pc0) & ~region_page_mask))) continue;
                if (n_ext_targets < 2 && !(n_ext_targets && ext_targets[0] == targets[i])) ext_targets[n_ext_targets++] = targets[i];
            }
        }
        auto leave_as_segment = [&] {
            if (!cur_seg || !link || !xseg[cur_seg - 1].blk) return;
            emit2(MIR_MOV, reg_op(tmp1), int_op(reinterpret_cast<i64>(xseg[cur_seg - 1].blk)));
            emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, link->cur_block_off, cpu, 0, 1), reg_op(tmp1));
        };
        auto region_edge = [&](u32 va) {
            const i32 target_seg = seg_index(va);
            MIR_label_t Lout = MIR_new_label(ctx);
            auto deadline = [&] {
                emit2(MIR_MOV, reg_op(tmp0), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1));
                emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.sched_ptr, cpu, 0, 1));
                emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.net_off, tmp1, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, Lout), reg_op(tmp0), reg_op(tmp1)));
            };
            if (target_seg >= 0) {
                deadline();
                if (seg_fpu[target_seg]) { // FPU code entered with SR.FD set must fault
                    emit2(MIR_MOV, reg_op(tmp0), cpu_field(layout.sr));
                    emit3(MIR_ANDS, reg_op(tmp0), reg_op(tmp0), int_op(0x8000));
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lout), reg_op(tmp0), int_op(0)));
                }
                SH4_STAT(&g_refine.rgn_internal);
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lseg[target_seg])));
                MIR_append_insn(ctx, func_item, Lout);
                emit2(MIR_MOV, reg_op(tmp0), int_op(static_cast<i64>(va)));
                emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tmp0));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lexit)));
                return;
            }
            emit2(MIR_MOV, reg_op(tmp0), int_op(static_cast<i64>(va)));
            emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tmp0));
            SH4_STAT(&g_refine.rgn_external);
            const i32 edge_index = (n_ext_targets > 0 && ext_targets[0] == va) ? 0 : (n_ext_targets > 1 && ext_targets[1] == va) ? 1 : -1;
            if (edge_index >= 0 && hardlink && link && link->edge_slot) {
                if (SH4_EPI_SHARE == 2 || (SH4_EPI_SHARE >= 1 && mmu)) emit2(MIR_MOV, reg_op(gnext), int_op(reinterpret_cast<i64>(epi_native)));
                else {
                    deadline();
                    if (mmu && !link->fd_omit) {
                        emit2(MIR_MOV, reg_op(tmp0), cpu_field(layout.sr));
                        emit3(MIR_ANDS, reg_op(tmp0), reg_op(tmp0), int_op(0x8000));
                        MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lout), reg_op(tmp0), int_op(0)));
                    }
                    edge_tail_to(static_cast<u32>(edge_index), va, Lout);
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
            u32 taken_pc = 0, not_taken_pc = 0;
            bool is_bf = false;
            if (have_delayed && nops >= 2) {
                const u16 branch_op = opcodes[nops - 2];
                const u32 branch_pc = blk_start + (nops - 2) * 2;
                if ((branch_op & 0xE000) == 0xA000) {
                    kind = 1;
                    taken_pc = branch_pc + 4 + static_cast<u32>(sign_extend<12>(branch_op & 0xFFF)) * 2;
                } else if ((branch_op & 0xFD00) == 0x8D00) {
                    kind = 2;
                    taken_pc = branch_pc + 4 + static_cast<u32>(sign_extend<8>(branch_op & 0xFF)) * 2;
                    not_taken_pc = branch_pc + 4;
                }
            } else if (!have_delayed && ends_in_branch && nops >= 1 && (opcodes[nops - 1] & 0xFD00) == 0x8900) {
                const u16 branch_op = opcodes[nops - 1];
                const u32 branch_pc = blk_start + (nops - 1) * 2;
                kind = 3;
                taken_pc = branch_pc + 4 + static_cast<u32>(sign_extend<8>(branch_op & 0xFF)) * 2;
                not_taken_pc = branch_pc + 2;
                is_bf = (branch_op & 0xFF00) == 0x8B00;
            }
            if (!kind) {
                SH4_STAT(&g_refine.rgn_external);
                leave_as_segment();
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lexit)));
                return;
            }
            if (kind == 1) {
                region_edge(taken_pc);
                return;
            }
            MIR_label_t Ltaken = MIR_new_label(ctx);
            if (kind == 2) { // BT/S, BF/S: the delay slot may have changed T
                emit2(MIR_UEXT32, reg_op(tmp0), reg_op(tbr));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Ltaken), reg_op(tmp0), int_op(static_cast<i64>(taken_pc))));
            } else
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, is_bf ? MIR_BEQ : MIR_BNE, MIR_new_label_op(ctx, Ltaken), reg_op(tbit), int_op(0)));
            region_edge(not_taken_pc);
            MIR_append_insn(ctx, func_item, Ltaken);
            region_edge(taken_pc);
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
            const sh4_mir_seg &segment = xseg[sg - 1];
            opcodes = segment.ops;
            nops = segment.nops;
            blk_start = segment.pc;
            end_pc = segment.pc + segment.nops * 2;
            emit_context.blk_start = blk_start;
            emit_context.end_pc = end_pc;
            emit_context.nops = nops;
            emit_context.blk_off = segment.off;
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

        i64 devirt_stub_va = -1;
        last_devirt = false;
        i32 devirt_stage = 0;
        // compile-time JSR@Rn -> RTS;NOP collapse: mode 3 (per-exec re-verify) or mode 8 (ICI re-verify).
        // MMU exact mode (nofast/lockstep): no collapse -- the cached tier has no such fold, so it DISPATCHES
        // the stub block; folding would elide two ifetch translations' ixlate/ITLB/lrui/urc side effects,
        // drifting the MMU state from the reference. Production keeps the fold.
        const bool en_collapse = !(mmu && nofast) && sg == 0;
        if (en_collapse && link && ram_ptr && delayed_blk && (opcodes[nops - 2] & 0xF0FF) == 0x400B) {
            devirt_stage = 1;
            u32 want = (opcodes[nops - 2] >> 8) & 0xF;
            i32 indir = 0;
            i64 literal = -1;
            auto is_ram = [](u32 va) { return static_cast<u32>((va & 0x1FFFFFFFu) - 0x0C000000u) < 0x02000000u; };
            for (i32 k = static_cast<i32>(nops) - 3; k >= 0; k--) {
                u16 op = opcodes[k];
                if (((op >> 8) & 0xF) != want) continue;
                if ((op & 0xF000) == 0xD000) {
                    u32 cur_pc = static_cast<u32>(end_pc - (nops - static_cast<u32>(k)) * 2);
                    u32 pa = ((cur_pc & ~3u) + static_cast<u32>(op & 0xFF) * 4 + 4) & 0x1FFFFFFFu;
                    if (is_ram(pa)) literal = static_cast<i64>(*reinterpret_cast<u32 *>(static_cast<u8 *>(ram_ptr) + (pa & 0x00FFFFFFu)));
                    break;
                }
                if ((op & 0xF00F) == 0x6003) {
                    want = (op >> 4) & 0xF;
                    continue;
                }
                if ((op & 0xF00F) == 0x6002 && indir == 0) {
                    want = (op >> 4) & 0xF;
                    indir = 1;
                    continue;
                }
                break;
            }
            if (literal >= 0) {
                devirt_stage = 2;
                i64 jsr_target = (indir == 0) ? literal : (is_ram(static_cast<u32>(literal)) ? static_cast<i64>(*reinterpret_cast<u32 *>(static_cast<u8 *>(ram_ptr) + (static_cast<u32>(literal) & 0x00FFFFFFu))) : -1);
                if (jsr_target >= 0 && is_ram(static_cast<u32>(jsr_target))) {
                    devirt_stage = 3;
                    u32 stub_off = static_cast<u32>(jsr_target) & 0x00FFFFFFu;
                    u16 stub_first_op = *reinterpret_cast<const u16 *>(static_cast<u8 *>(ram_ptr) + (stub_off));
                    u16 stub_second_op = *reinterpret_cast<const u16 *>(static_cast<u8 *>(ram_ptr) + (stub_off + 2));
                    if (stub_first_op == 0x000B && stub_second_op == 0x0009) {
                        devirt_stage = 5;
                        devirt_stub_va = static_cast<i64>(static_cast<u32>(jsr_target));
                    }
                }
            }
        }
#ifdef DC_DIAG_JIT
        if (devirt_stage) {
            static u64 stage_counts[6] = {};
            stage_counts[devirt_stage]++;
            if ((stage_counts[1] & 0x3F) == 0 || devirt_stage >= 4) fprintf(stderr, "[devirt] JSR=%llu traced=%llu eRAM=%llu RTSNOP=%llu fire(+samepage)=%llu%s\n",
                static_cast<unsigned long long>(stage_counts[1]), static_cast<unsigned long long>(stage_counts[2] + stage_counts[3] + stage_counts[4] + stage_counts[5]), static_cast<unsigned long long>(stage_counts[3] + stage_counts[4] + stage_counts[5]),
                static_cast<unsigned long long>(stage_counts[4] + stage_counts[5]), static_cast<unsigned long long>(stage_counts[5]), devirt_stage == 4 ? "  <-RTSNOP-but-OTHER-PAGE" : (devirt_stage == 5 ? "  <-FIRE" : ""));
        }
#endif
        const bool devirt_runtime = link && ram_ptr && !mmu && delayed_blk
                                    && (opcodes[nops - 2] & 0xF0FF) == 0x400B && devirt_stub_va < 0;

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
                        const u16 div_op = opcodes[k + j];
                        cp_step(div_op, blk_start + (k + j) * 2);
                        if (mmu) {
                            bool op_regs_read[16] = {}, op_regs_written[16] = {};
                            scan_regs(div_op, op_regs_read, op_regs_written);
                            for (u32 i = 0; i < 16; i++) if (op_regs_written[i]) dirty_r[i] = true;
                        }
                        if (j < div.prefix) {
                            emit_context.op = div_op;
                            emit_context.cur_cell = k + j;
                            mir_emit[div_op](emit_context);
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
                    bool op_regs_read[16] = {}, op_regs_written[16] = {};
                    scan_regs(op, op_regs_read, op_regs_written);
                    for (i32 i = 0; i < 16; i++) if (op_regs_written[i]) dirty_r[i] = true;
                }
                continue;
            }
        }
        if (have_delayed && devirt_stub_va >= 0) {
            last_devirt = true;
            last_devirt_stub = static_cast<u32>(devirt_stub_va) & 0x00FF'FFFFu;
            MIR_label_t Lmiss = MIR_new_label(ctx), Ldevirt_done = MIR_new_label(ctx);
            emit2(MIR_UEXT32, reg_op(tmp0), reg_op(tbr));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lmiss), reg_op(tmp0), int_op(static_cast<i64>(static_cast<u32>(devirt_stub_va)))));
            emit2(MIR_MOV, reg_op(tmp0), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.sched_ptr, cpu, 0, 1));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.net_off, tmp1, 0, 1));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, Lmiss), reg_op(tmp0), reg_op(tmp1)));
            charge_cycles(2);
            emit2(MIR_MOV, reg_op(tmp0), int_op(static_cast<i64>(end_pc)));
            emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tmp0));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldevirt_done)));
            MIR_append_insn(ctx, func_item, Lmiss);
            emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tbr));
            MIR_append_insn(ctx, func_item, Ldevirt_done);
        }
        else if (have_delayed && devirt_runtime) {
            MIR_label_t Lmiss = MIR_new_label(ctx), Ldevirt_done = MIR_new_label(ctx);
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
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Ldevirt_done)));
            MIR_append_insn(ctx, func_item, Lmiss);
            emit2(MIR_MOV, cpu_field(layout.pc), reg_op(tbr));
            MIR_append_insn(ctx, func_item, Ldevirt_done);
#ifdef DC_DIAG_JIT
            {
                static u64 runtime_checks = 0;
                if (((++runtime_checks) & 0x3FF) == 1) fprintf(stderr, "[devirt-rt] JSR blocks with runtime RTS;NOP check emitted=%llu\n", static_cast<unsigned long long>(runtime_checks));
            }
#endif
        }
        else if (have_delayed) {
            if (is_rte) {
                for (i32 i = 0; i < 8; i++) if (regs_read[i] || regs_written[i] || sh4_rpinned(static_cast<u32>(i), npin)) emit2(MIR_MOV, cpu_field(layout.r + static_cast<i64>(i) * 4), gpr(i));
                emit2(MIR_MOV, reg_op(tfn), int_op(reinterpret_cast<i64>(rte)));
                pin_csync_pre();
                MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 3, MIR_new_ref_op(ctx, proto_rte), reg_op(tfn), reg_op(cpu)));
                pin_csync_post();
                for (i32 i = 0; i < 8; i++) if (regs_read[i] || regs_written[i] || sh4_rpinned(static_cast<u32>(i), npin)) emit2(MIR_MOV, gpr(i), cpu_field(layout.r + static_cast<i64>(i) * 4));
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
                const u16 branch_op = opcodes[nops - 2];
                if ((branch_op & 0xE000) == 0xA000) { // BRA / BSR
                    const u32 target = end_pc + static_cast<u32>(sign_extend<12>(branch_op & 0xFFF) << 1);
                    stat(&g_refine.exit_static);
                    if (in_page(target)) stat(&g_refine.exit_static_page);
                    if ((branch_op & 0xF000) == 0xB000) {
                        MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, proto_ras),
                            MIR_new_int_op(ctx, reinterpret_cast<i64>(&sh4_refine_ras)), int_op(0), int_op(static_cast<i64>(end_pc))));
                    }
                } else if ((branch_op & 0xFD00) == 0x8D00) { // BT/S, BF/S
                    const u32 target = end_pc + static_cast<u32>(sign_extend<8>(branch_op & 0xFF) << 1);
                    stat(&g_refine.exit_cond);
                    if (in_page(target) && in_page(end_pc)) stat(&g_refine.exit_cond_page);
                    stat(&g_refine.exit_cond_delayed);
                    emit2(MIR_MOV, reg_op(rst0), int_op(reinterpret_cast<i64>(&g_refine.exit_cond_delayed_taken)));
                    emit2(MIR_MOV, reg_op(rst1), int_op(static_cast<i64>(end_pc)));
                    emit3(MIR_NES, reg_op(rst1), reg_op(tbr), reg_op(rst1));
                    emit2(MIR_MOV, reg_op(rst2), MIR_new_mem_op(ctx, MIR_T_I64, 0, rst0, 0, 1));
                    emit3(MIR_ADD, reg_op(rst1), reg_op(rst1), reg_op(rst2));
                    emit2(MIR_MOV, MIR_new_mem_op(ctx, MIR_T_I64, 0, rst0, 0, 1), reg_op(rst1));
                } else if (branch_op == 0x000B) {
                    stat(&g_refine.exit_rts);
                    MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, proto_ras),
                        MIR_new_int_op(ctx, reinterpret_cast<i64>(&sh4_refine_ras)), int_op(1), reg_op(tbr)));
                } else if (branch_op == 0x002B) stat(&g_refine.exit_rte);
                else {
                    stat(&g_refine.exit_indirect);
                    if ((branch_op & 0xF0FF) == 0x400B || (branch_op & 0xF0FF) == 0x0003) // JSR, BSRF
                        MIR_append_insn(ctx, func_item, MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, proto_ras),
                            MIR_new_int_op(ctx, reinterpret_cast<i64>(&sh4_refine_ras)), int_op(0), int_op(static_cast<i64>(end_pc))));
                }
            } else if (ends_in_branch && nops >= 1 && ((opcodes[nops - 1] & 0xFD00) == 0x8900)) { // BT, BF
                const u16 branch_op = opcodes[nops - 1];
                const u32 target = end_pc + 2 + static_cast<u32>(sign_extend<8>(branch_op & 0xFF) << 1);
                stat(&g_refine.exit_cond);
                if (in_page(target) && in_page(end_pc)) stat(&g_refine.exit_cond_page);
                if (target <= blk_start && target >= blk_start - 0x1000u) stat(&g_refine.exit_cond_back);
                // taken: BT when T is set, BF when it is clear
                emit2(MIR_MOV, reg_op(rst0), int_op(reinterpret_cast<i64>(&g_refine.exit_cond_taken)));
                emit2(MIR_MOV, reg_op(rst1), MIR_new_mem_op(ctx, MIR_T_I64, 0, rst0, 0, 1));
                if ((branch_op & 0xFF00) == 0x8900) emit3(MIR_ADD, reg_op(rst1), reg_op(rst1), reg_op(tbit));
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
        if (link && (ends_in_branch || have_delayed) && nops >= 1) {
            u32 block_pc = link->start_pc;
            u16 last_op = opcodes[nops - 1];
            if ((last_op & 0xFF00) == 0x8900 || (last_op & 0xFF00) == 0x8B00)
                self_targets = ((block_pc + (nops - 1) * 2 + 4 + static_cast<u32>(sign_extend<8>(last_op & 0xFF)) * 2) == block_pc);
            if (!self_targets && nops >= 2) {
                u16 branch_op = opcodes[nops - 2];
                u32 branch_pc = block_pc + (nops - 2) * 2;
                if ((branch_op & 0xF000) == 0xA000)
                    self_targets = ((branch_pc + 4 + static_cast<u32>(sign_extend<12>(branch_op & 0xFFF)) * 2) == block_pc);
                else if ((branch_op & 0xFF00) == 0x8D00 || (branch_op & 0xFF00) == 0x8F00)
                    self_targets = ((branch_pc + 4 + static_cast<u32>(sign_extend<8>(branch_op & 0xFF)) * 2) == block_pc);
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
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lexit), reg_op(tmp0), int_op(static_cast<i64>(static_cast<i32>(link->start_pc)))));
            emit2(MIR_MOV, reg_op(tmp0), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.sched_ptr, cpu, 0, 1));
            emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.net_off, tmp1, 0, 1));
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, Lexit), reg_op(tmp0), reg_op(tmp1)));
            for (u32 i = 0; i < link->npages; i++) {
                emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_U32, layout.page_ver + (static_cast<i64>(link->blk_off >> 12) + i) * 4, cpu, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lexit), reg_op(tmp1), int_op(static_cast<i64>(link->ver[i]))));
            }
            flush_dirty_regs();
            flush_dirty_t();
            MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lhead)));
        }
        if (hardlink && link && link->edge_slot && !self_targets) {
            u8 kind = 0;
            u32 taken_pc = 0, not_taken_pc = 0;
            if (have_delayed && nops >= 2) {
                u16 branch_op = opcodes[nops - 2];
                u32 branch_pc = link->start_pc + (nops - 2) * 2;
                if (((branch_op & 0xF000) == 0xA000) || ((branch_op & 0xF000) == 0xB000)) { // BRA / BSR
                    kind = 1;
                    taken_pc = branch_pc + 4 + static_cast<u32>(sign_extend<12>(branch_op & 0xFFF)) * 2;
                } else if (((branch_op & 0xFF00) == 0x8D00) || ((branch_op & 0xFF00) == 0x8F00)) { // BT/S / BF/S
                    kind = 2;
                    taken_pc = branch_pc + 4 + static_cast<u32>(sign_extend<8>(branch_op & 0xFF)) * 2;
                    not_taken_pc = branch_pc + 4;
                }
            } else if (!have_delayed && ends_in_branch && nops >= 1) {
                u16 branch_op = opcodes[nops - 1];
                u32 branch_pc = link->start_pc + (nops - 1) * 2;
                if (((branch_op & 0xFF00) == 0x8900) || ((branch_op & 0xFF00) == 0x8B00)) { // BT / BF
                    kind = 2;
                    taken_pc = branch_pc + 4 + static_cast<u32>(sign_extend<8>(branch_op & 0xFF)) * 2;
                    not_taken_pc = branch_pc + 2;
                }
            }
            if (mmu && nofast && kind) kind = 0;
            // MMU EXACT mode (nofast/lockstep): NO hardlink. Every MMU block transition must run the ifetch
            // translation (it mutates ixlate/ITLB/MMUCR.lrui/urc); a direct native->native jump skips it,
            // drifting MMU state from the cached-interp reference. Production keeps the same-page link below
            // (the mapping-validity invariant holds; the lrui/urc deviation is a bounded model difference).
            if (mmu && kind) {
                u32 page_mask = link->lit_pg_mask ? link->lit_pg_mask : 0x3FFu;
                bool same = ((taken_pc & ~page_mask) == (link->start_pc & ~page_mask)) &&
                            (kind != 2 || (not_taken_pc & ~page_mask) == (link->start_pc & ~page_mask));
                if (!same) kind = 0;
            }
            if (kind && taken_pc != link->start_pc && (kind == 1 || not_taken_pc != link->start_pc)) {
                if (SH4_EPI_SHARE == 2 || (SH4_EPI_SHARE >= 1 && mmu)) {
                    emit2(MIR_MOV, reg_op(gnext), int_op(reinterpret_cast<i64>(epi_native)));
                } else {
                MIR_label_t Lno_link = MIR_new_label(ctx);
                emit2(MIR_MOV, reg_op(tmp0), MIR_new_mem_op(ctx, MIR_T_I64, 0, tmc, 0, 1));
                emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.sched_ptr, cpu, 0, 1));
                emit2(MIR_MOV, reg_op(tmp1), MIR_new_mem_op(ctx, MIR_T_I64, layout.net_off, tmp1, 0, 1));
                MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BGE, MIR_new_label_op(ctx, Lno_link), reg_op(tmp0), reg_op(tmp1)));
                if (mmu && !link->fd_omit) {
                    emit2(MIR_MOV, reg_op(tmp0), cpu_field(layout.sr));
                    emit3(MIR_ANDS, reg_op(tmp0), reg_op(tmp0), int_op(0x8000));
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lno_link), reg_op(tmp0), int_op(0)));
                }
                auto edge_tail = [&](u32 edge_index, u32 va) { edge_tail_to(edge_index, va, Lno_link); };
                // P1/P2 PCs have bit 31 set
                emit2(MIR_MOV, reg_op(tmp0), cpu_field(layout.pc));
                if (kind == 1) {
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lno_link), reg_op(tmp0), int_op(static_cast<i64>(static_cast<i32>(taken_pc)))));
                    edge_tail(0, taken_pc);
                } else {
                    MIR_label_t Ltaken = MIR_new_label(ctx);
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Ltaken), reg_op(tmp0), int_op(static_cast<i64>(static_cast<i32>(taken_pc)))));
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_BNE, MIR_new_label_op(ctx, Lno_link), reg_op(tmp0), int_op(static_cast<i64>(static_cast<i32>(not_taken_pc)))));
                    edge_tail(1, not_taken_pc);
                    MIR_append_insn(ctx, func_item, MIR_new_insn(ctx, MIR_JMP, MIR_new_label_op(ctx, Lno_link)));
                    MIR_append_insn(ctx, func_item, Ltaken);
                    edge_tail(0, taken_pc);
                }
                MIR_append_insn(ctx, func_item, Lno_link);
                }
                link->out_edge_kind = kind;
                link->out_edge_va[0] = taken_pc;
                link->out_edge_va[1] = (kind == 2) ? not_taken_pc : 0;
            }
        }
        } // ---- segments
        opcodes = ops0;
        nops = nops0;
        end_pc = end0;
        blk_start = pc0;
        if (nxseg && link) {
            link->out_edge_kind = static_cast<u8>(n_ext_targets);
            link->out_edge_va[0] = ext_targets[0];
            link->out_edge_va[1] = ext_targets[1];
        }
        MIR_append_insn(ctx, func_item, Lexit);
        for (i32 i = 0; i < 16; i++) if (!sh4_rpinned(static_cast<u32>(i), npin) && regs_written[i]) emit2(MIR_MOV, cpu_field(layout.r + static_cast<i64>(i) * 4), gpr(i));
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

        char entry_name[32];
        snprintf(entry_name, sizeof entry_name, "sh4ent_%d", block_seq);
        MIR_item_t entry_item = MIR_new_func(ctx, entry_name, 0, nullptr, 1, MIR_T_I64, "cpu");
        MIR_func_t entry_func = entry_item->u.func;
        MIR_reg_t entry_arg = MIR_reg(ctx, "cpu", entry_func);
        MIR_reg_t entry_cpu = MIR_new_global_func_reg(ctx, entry_func, MIR_T_I64, "gcpu", SH4_JIT_HR_CPU);
        MIR_reg_t entry_ret = MIR_new_global_func_reg(ctx, entry_func, MIR_T_I64, "gret", SH4_JIT_HR_RET);
        MIR_reg_t ret_addr = MIR_new_func_reg(ctx, entry_func, MIR_T_I64, "t");
        MIR_label_t Lret = MIR_new_label(ctx);
        MIR_append_insn(ctx, entry_item, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, entry_cpu), MIR_new_reg_op(ctx, entry_arg)));
        MIR_append_insn(ctx, entry_item, MIR_new_insn(ctx, MIR_LADDR, MIR_new_reg_op(ctx, ret_addr), MIR_new_label_op(ctx, Lret)));
        MIR_append_insn(ctx, entry_item, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, entry_ret), MIR_new_reg_op(ctx, ret_addr)));
        MIR_append_insn(ctx, entry_item, MIR_new_jcall_insn(ctx, 2, MIR_new_ref_op(ctx, blk_proto), MIR_new_ref_op(ctx, func_item)));
        MIR_append_insn(ctx, entry_item, Lret);
        MIR_append_insn(ctx, entry_item, MIR_new_ret_insn(ctx, 0));
        MIR_finish_func(ctx);

        MIR_finish_module(ctx);
        MIR_load_module(ctx, mod);
#if DC_JIT_PROFILE
        if (sh4_jitprof::want_ir_dump(blk_start)) {
            extern char mnemonic[4][65536][30];
            char ir_path[64];
            snprintf(ir_path, sizeof ir_path, "jitir_%08x.mir", blk_start);
            if (FILE *ir_file = fopen(ir_path, "wb")) {
                fprintf(ir_file, "# ==== SH4 block @ 0x%08x : %u opcodes ====\n", blk_start, static_cast<u32>(nops));
                for (u32 k = 0; k < nops; k++)
                    fprintf(ir_file, "#   [%2u] 0x%08x  %04x  %s\n", k, blk_start + k * 2, opcodes[k], mnemonic[0][opcodes[k]]);
                fprintf(ir_file, "# ================================================\n");
                MIR_output_module(ctx, ir_file, mod);
                fclose(ir_file);
            }
        }
#endif
#if DC_JIT_PROFILE
        bool debug_dump = dbg > 0;
        if (debug_dump) {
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
        mir_block_fn entry_fn = reinterpret_cast<mir_block_fn>(MIR_gen(ctx, entry_item));
#if DC_JIT_PROFILE
        if (debug_dump) {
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
        return entry_fn;
    }
};

void wire_mir_trampolines(sh4_mir *jit);

}

#include "supported.h"
#include "driver.h"
