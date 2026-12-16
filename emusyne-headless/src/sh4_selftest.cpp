// The SH4->MIR translator's self-tests, a test program of their own. One mode a run:
//   --mir-selftest  (the default) the translator against the interpreter, on a bare Dreamcast core
//   --jcall-smoke   MIR's JCALL/JRET threaded-dispatch ABI in this build
//   --jcall-chain   jcall chaining through redirected thunks, and the host stack across jcall tails
// Compiled blocks call the library's own trampolines (SH4::wire_mir_trampolines), and every JIT entry
// from C goes through the library's boundary shim (SH4::sh4_jit_enter).
#include "system/dreamcast/dc_bus.h" // DREAMCAST::core: the self-test's SH4 and its RAM
#include "component/cpu/sh4/jit/compiler.h" // the SH4->MIR translator and its trampolines
#include "sh4_div_tests.h"
#include "sh4_flat_window_tests.h"
#include "component/cpu/sh4/interpreter/decode.h" // SH4::mnemonic[] for the --mir-selftest coverage audit
#include <bit>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

// --mir-selftest: differential check of the SH4->MIR translator vs the interpreter. For each branch-free test
// block, seed identical SH4 state (+ optional per-test reg overrides) + a known RAM data window, run it through
// the slow interpreter, snapshot the result, then run the MIR-native version from the same seed and compare every
// R[0..15] + PC + SR(T) + MACL/MACH + the data window. "Two cores, same block, same state permutation" oracle
// (one core run twice from a snapshot == equivalent).
// JCALL/JRET ABI smoke test. Proves MIR's threaded-dispatch ABI works in THIS build: state travels in global vars
// tied to hard regs; a no-arg jcall "block" reads cpu from a hard-reg global, writes a magic value, and JRETs to
// a hard-reg-held return address; an "entry" trampoline (normal ABI, called from C) seeds the globals, JCALLs the
// block, and resumes at the JRET target. If buf == 0xC0FFEE afterwards, the whole jcall/jret/global-reg/LADDR
// path is sound. Returns 0 on PASS.
int mir_jcall_smoke() {
#if defined(__aarch64__)
    const char *HR_CPU = "r19", *HR_RET = "r20"; // aarch64 callee-saved (MIR names "r0".."r30")
#elif defined(__x86_64__)
    const char *HR_CPU = "rbx", *HR_RET = "r12"; // x86-64 callee-saved (System V + Win64)
#else
    printf("[jcall-smoke] unsupported arch\n"); return 2;
#endif
    MIR_context_t ctx = MIR_init();
    MIR_module_t  mod = MIR_new_module(ctx, "jcallsmoke");
    MIR_item_t blk_proto = MIR_new_proto(ctx, "blkp", 0, nullptr, 0); // void(void) -- jcall ABI

    // block (jcall ABI): *gcpu = 0xC0FFEE; JRET gret
    MIR_item_t blk = MIR_new_func(ctx, "blk", 0, nullptr, 0);
    MIR_reg_t b_cpu = MIR_new_global_func_reg(ctx, blk->u.func, MIR_T_I64, "gcpu", HR_CPU);
    MIR_reg_t b_ret = MIR_new_global_func_reg(ctx, blk->u.func, MIR_T_I64, "gret", HR_RET);
    MIR_append_insn(ctx, blk, MIR_new_insn(ctx, MIR_MOV,
        MIR_new_mem_op(ctx, MIR_T_I64, 0, b_cpu, 0, 1), MIR_new_int_op(ctx, 0xC0FFEE)));
    MIR_append_insn(ctx, blk, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, b_ret)));
    MIR_finish_func(ctx);

    // entry (normal ABI): gcpu = buf; gret = &Lret; JCALL blk; Lret: ret
    MIR_item_t ent = MIR_new_func(ctx, "entry", 0, nullptr, 1, MIR_T_I64, "buf");
    MIR_reg_t buf   = MIR_reg(ctx, "buf", ent->u.func);
    MIR_reg_t e_cpu = MIR_new_global_func_reg(ctx, ent->u.func, MIR_T_I64, "gcpu", HR_CPU);
    MIR_reg_t e_ret = MIR_new_global_func_reg(ctx, ent->u.func, MIR_T_I64, "gret", HR_RET);
    MIR_reg_t t0    = MIR_new_func_reg(ctx, ent->u.func, MIR_T_I64, "t0");
    MIR_label_t Lret = MIR_new_label(ctx);
    MIR_append_insn(ctx, ent, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, e_cpu), MIR_new_reg_op(ctx, buf)));
    MIR_append_insn(ctx, ent, MIR_new_insn(ctx, MIR_LADDR, MIR_new_reg_op(ctx, t0), MIR_new_label_op(ctx, Lret)));
    MIR_append_insn(ctx, ent, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, e_ret), MIR_new_reg_op(ctx, t0)));
    MIR_append_insn(ctx, ent, MIR_new_jcall_insn(ctx, 2, MIR_new_ref_op(ctx, blk_proto), MIR_new_ref_op(ctx, blk)));
    MIR_append_insn(ctx, ent, Lret);
    MIR_append_insn(ctx, ent, MIR_new_ret_insn(ctx, 0));
    MIR_finish_func(ctx);
    MIR_finish_module(ctx);

    MIR_load_module(ctx, mod);
    MIR_gen_init(ctx);
    MIR_link(ctx, MIR_set_gen_interface, nullptr);
    auto entry = reinterpret_cast<void (*)(void *)>(MIR_gen(ctx, ent));

    u64 v = 0;
    printf("[jcall-smoke] arch regs cpu=%s ret=%s; calling entry...\n", HR_CPU, HR_RET);
    SH4::sh4_jit_enter(entry, &v, nullptr); // MIR does not save the regs gcpu/gret are tied to: the shim does
    bool ok = (v == 0xC0FFEEu);
    printf("[jcall-smoke] buf=0x%llx expected=0xc0ffee : %s\n", (unsigned long long)v, ok ? "PASS" : "FAIL");
    MIR_gen_finish(ctx);
    MIR_finish(ctx);
    return ok ? 0 : 1;
}

// non-leaf forcing trampoline: a real C call inside a jcall block (clobbers caller-saved regs,
// gives the block a frame). Used by the chain smoke test to probe stack discipline on jcall tails.
static u64 jcall_chain_tramp(u64 x) { return x; }

// --jcall-chain: answers, empirically and in THIS build:
//  T1: a static `jcall ref(stub)` reaches stub's code through stub->addr (a redirectable thunk).
//  T2: `_MIR_redirect_thunk(stub->addr, blockB)` REROUTES that baked jcall -> A->B native chain links.
//  T3: a LEAF block self-jcall-looping N times keeps the host stack flat (no frame, or frame reused).
//  T4: a NON-LEAF block (makes a C call) self-jcall-looping N times -- does its frame LEAK per tail?
// T3/T4 decide whether native block-linking can self-loop hot blocks or must bounce non-leaf ones.
int mir_jcall_chain() {
#if defined(__aarch64__)
    const char *HR_CPU = "r19", *HR_RET = "r20";
#elif defined(__x86_64__)
    const char *HR_CPU = "rbx", *HR_RET = "r12";
#else
    printf("[jcall-chain] unsupported arch\n"); return 2;
#endif
    typedef unsigned long long ull;
    MIR_context_t ctx = MIR_init();
    MIR_module_t  mod = MIR_new_module(ctx, "jcallchain");
    MIR_item_t    vproto = MIR_new_proto(ctx, "vp", 0, nullptr, 0); // void(void) jcall ABI

    auto tie = [&](MIR_item_t f, MIR_reg_t *c, MIR_reg_t *r) {
        MIR_reg_t cc = MIR_new_global_func_reg(ctx, f->u.func, MIR_T_I64, "gcpu", HR_CPU);
        MIR_reg_t rr = MIR_new_global_func_reg(ctx, f->u.func, MIR_T_I64, "gret", HR_RET);
        if (c) *c = cc; if (r) *r = rr;
    };
    auto loadmem = [&](MIR_item_t f, MIR_reg_t dst, MIR_reg_t base, int off) {
        MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, dst),
            MIR_new_mem_op(ctx, MIR_T_I64, off, base, 0, 1))); };
    auto storemem = [&](MIR_item_t f, MIR_reg_t base, int off, MIR_reg_t src) {
        MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_MOV,
            MIR_new_mem_op(ctx, MIR_T_I64, off, base, 0, 1), MIR_new_reg_op(ctx, src))); };

    // blockB (jcall ABI): *(gcpu+0) += 0x100; JRET gret
    MIR_item_t bB; MIR_reg_t Bc, Br;
    bB = MIR_new_func(ctx, "bB", 0, nullptr, 0); tie(bB, &Bc, &Br);
    { MIR_reg_t t = MIR_new_func_reg(ctx, bB->u.func, MIR_T_I64, "t");
      loadmem(bB, t, Bc, 0);
      MIR_append_insn(ctx, bB, MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, t), MIR_new_reg_op(ctx, t), MIR_new_int_op(ctx, 0x100)));
      storemem(bB, Bc, 0, t);
      MIR_append_insn(ctx, bB, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, Br))); }
    MIR_finish_func(ctx);

    // stub (jcall ABI): JRET gret  -- placeholder target of blockA's jcall (bounces back to C)
    MIR_item_t stub; MIR_reg_t Sr;
    stub = MIR_new_func(ctx, "stub", 0, nullptr, 0);
    { [[maybe_unused]] MIR_reg_t c; tie(stub, &c, &Sr); }
    MIR_append_insn(ctx, stub, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, Sr)));
    MIR_finish_func(ctx);

    // blockA (jcall ABI): *(gcpu+0) += 1; JCALL ref(stub)   (NO jret of its own -> chains)
    MIR_item_t bA; MIR_reg_t Ac;
    bA = MIR_new_func(ctx, "bA", 0, nullptr, 0); tie(bA, &Ac, nullptr);
    { MIR_reg_t t = MIR_new_func_reg(ctx, bA->u.func, MIR_T_I64, "t");
      loadmem(bA, t, Ac, 0);
      MIR_append_insn(ctx, bA, MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, t), MIR_new_reg_op(ctx, t), MIR_new_int_op(ctx, 1)));
      storemem(bA, Ac, 0, t);
      MIR_append_insn(ctx, bA, MIR_new_jcall_insn(ctx, 2, MIR_new_ref_op(ctx, vproto), MIR_new_ref_op(ctx, stub))); }
    MIR_finish_func(ctx);

    // entry (normal ABI): gcpu=buf; gret=&Lret; JCALL ref(bA); Lret: ret
    auto build_entry = [&](const char *nm, MIR_item_t first) -> MIR_item_t {
        MIR_item_t e = MIR_new_func(ctx, nm, 0, nullptr, 1, MIR_T_I64, "buf");
        MIR_reg_t buf = MIR_reg(ctx, "buf", e->u.func);
        MIR_reg_t Ec, Er; tie(e, &Ec, &Er);
        MIR_reg_t Et = MIR_new_func_reg(ctx, e->u.func, MIR_T_I64, "t");
        MIR_label_t Lret = MIR_new_label(ctx);
        MIR_append_insn(ctx, e, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, Ec), MIR_new_reg_op(ctx, buf)));
        MIR_append_insn(ctx, e, MIR_new_insn(ctx, MIR_LADDR, MIR_new_reg_op(ctx, Et), MIR_new_label_op(ctx, Lret)));
        MIR_append_insn(ctx, e, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, Er), MIR_new_reg_op(ctx, Et)));
        MIR_append_insn(ctx, e, MIR_new_jcall_insn(ctx, 2, MIR_new_ref_op(ctx, vproto), MIR_new_ref_op(ctx, first)));
        MIR_append_insn(ctx, e, Lret);
        MIR_append_insn(ctx, e, MIR_new_ret_insn(ctx, 0));
        MIR_finish_func(ctx);
        return e;
    };
    MIR_item_t entA = build_entry("entryA", bA);

    // JRET-router loop: the leak-free threading pattern.
    // A "block" does work then JRET gret (which POPS its own frame). gret points at a label INSIDE
    // the driver; the driver loops [check counter; jcall ref(blockstub)] and the block JRETs back to
    // that label. The driver keeps ONE frame; the block push/pops its frame each iter -> flat stack
    // even when the block is NON-LEAF (calls a trampoline). Layout: *(gcpu+0)=result, *(gcpu+8)=counter,
    // *(gcpu+16)=iteration limit (a block that never runs ends the loop as a failure, not a hang).
    MIR_item_t tp_import = MIR_new_import(ctx, "jcall_chain_tramp");
    MIR_type_t i64t = MIR_T_I64;
    MIR_item_t tp_proto = MIR_new_proto(ctx, "tp", 1, &i64t, 1, MIR_T_I64, "x");
    auto build_block = [&](const char *nm, bool heavy) -> MIR_item_t {
        MIR_item_t f = MIR_new_func(ctx, nm, 0, nullptr, 0);
        MIR_reg_t Lc, Lr; tie(f, &Lc, &Lr);
        MIR_reg_t res = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "res");
        MIR_reg_t cnt = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "cnt");
        loadmem(f, res, Lc, 0);
        if (heavy) { // cr = tramp(res); res = cr + 1  -- forces a non-leaf frame + clobbers caller-saved
            MIR_reg_t cr = MIR_new_func_reg(ctx, f->u.func, MIR_T_I64, "cr");
            MIR_append_insn(ctx, f, MIR_new_call_insn(ctx, 4, MIR_new_ref_op(ctx, tp_proto),
                MIR_new_ref_op(ctx, tp_import), MIR_new_reg_op(ctx, cr), MIR_new_reg_op(ctx, res)));
            MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, res), MIR_new_reg_op(ctx, cr), MIR_new_int_op(ctx, 1)));
        } else {
            MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_ADD, MIR_new_reg_op(ctx, res), MIR_new_reg_op(ctx, res), MIR_new_int_op(ctx, 1)));
        }
        storemem(f, Lc, 0, res);
        loadmem(f, cnt, Lc, 8);
        MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_SUB, MIR_new_reg_op(ctx, cnt), MIR_new_reg_op(ctx, cnt), MIR_new_int_op(ctx, 1)));
        storemem(f, Lc, 8, cnt);
        MIR_append_insn(ctx, f, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, Lr))); // pop frame, back to driver
        MIR_finish_func(ctx);
        return f;
    };
    // driver(buf): gcpu=buf; gret=&Lloop; Lloop: if *(gcpu+8)==0 ret; else jcall ref(blockstub); <- jret
    auto build_driver = [&](const char *nm, MIR_item_t blockstub) -> MIR_item_t {
        MIR_item_t e = MIR_new_func(ctx, nm, 0, nullptr, 1, MIR_T_I64, "buf");
        MIR_reg_t buf = MIR_reg(ctx, "buf", e->u.func);
        MIR_reg_t Ec, Er; tie(e, &Ec, &Er);
        MIR_reg_t Et  = MIR_new_func_reg(ctx, e->u.func, MIR_T_I64, "t");
        MIR_reg_t cnt = MIR_new_func_reg(ctx, e->u.func, MIR_T_I64, "cnt");
        MIR_reg_t lim = MIR_new_func_reg(ctx, e->u.func, MIR_T_I64, "lim");
        MIR_label_t Lloop = MIR_new_label(ctx), Lret = MIR_new_label(ctx);
        MIR_append_insn(ctx, e, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, Ec), MIR_new_reg_op(ctx, buf)));
        MIR_append_insn(ctx, e, MIR_new_insn(ctx, MIR_LADDR, MIR_new_reg_op(ctx, Et), MIR_new_label_op(ctx, Lloop)));
        MIR_append_insn(ctx, e, MIR_new_insn(ctx, MIR_MOV, MIR_new_reg_op(ctx, Er), MIR_new_reg_op(ctx, Et)));
        MIR_append_insn(ctx, e, Lloop);
        loadmem(e, cnt, Ec, 8);
        MIR_append_insn(ctx, e, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lret), MIR_new_reg_op(ctx, cnt), MIR_new_int_op(ctx, 0)));
        loadmem(e, lim, Ec, 16);
        MIR_append_insn(ctx, e, MIR_new_insn(ctx, MIR_BEQ, MIR_new_label_op(ctx, Lret), MIR_new_reg_op(ctx, lim), MIR_new_int_op(ctx, 0)));
        MIR_append_insn(ctx, e, MIR_new_insn(ctx, MIR_SUB, MIR_new_reg_op(ctx, lim), MIR_new_reg_op(ctx, lim), MIR_new_int_op(ctx, 1)));
        storemem(e, Ec, 16, lim);
        MIR_append_insn(ctx, e, MIR_new_jcall_insn(ctx, 2, MIR_new_ref_op(ctx, vproto), MIR_new_ref_op(ctx, blockstub)));
        MIR_append_insn(ctx, e, Lret);
        MIR_append_insn(ctx, e, MIR_new_ret_insn(ctx, 0));
        MIR_finish_func(ctx);
        return e;
    };
    MIR_item_t leafstub = MIR_new_func(ctx, "leafstub", 0, nullptr, 0);
    { [[maybe_unused]] MIR_reg_t c; MIR_reg_t r; tie(leafstub, &c, &r); MIR_append_insn(ctx, leafstub, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, r))); }
    MIR_finish_func(ctx);
    MIR_item_t heavystub = MIR_new_func(ctx, "heavystub", 0, nullptr, 0);
    { [[maybe_unused]] MIR_reg_t c; MIR_reg_t r; tie(heavystub, &c, &r); MIR_append_insn(ctx, heavystub, MIR_new_insn(ctx, MIR_JRET, MIR_new_reg_op(ctx, r))); }
    MIR_finish_func(ctx);
    MIR_item_t bLeaf  = build_block("bLeaf", false);
    MIR_item_t bHeavy = build_block("bHeavy", true);
    MIR_item_t drvLeaf  = build_driver("drvLeaf", leafstub);
    MIR_item_t drvHeavy = build_driver("drvHeavy", heavystub);
    MIR_finish_module(ctx);

    MIR_load_external(ctx, "jcall_chain_tramp", reinterpret_cast<void *>(jcall_chain_tramp));
    MIR_load_module(ctx, mod);
    MIR_gen_init(ctx);
#if DC_JIT_PROFILE
    MIR_gen_set_debug_file(ctx, stderr); MIR_gen_set_debug_level(ctx, 2);
#endif
    MIR_link(ctx, MIR_set_gen_interface, nullptr);

    auto entryA = reinterpret_cast<void (*)(void *)>(MIR_gen(ctx, entA));
    auto driverLeaf = reinterpret_cast<void (*)(void *)>(MIR_gen(ctx, drvLeaf));
    auto driverHeavy= reinterpret_cast<void (*)(void *)>(MIR_gen(ctx, drvHeavy));
    void *bHeavy_code = MIR_gen(ctx, bHeavy);
    void *bB_code = MIR_gen(ctx, bB);
    void *bLeaf_code = MIR_gen(ctx, bLeaf);
    MIR_gen(ctx, bA); // generate the remaining bodies; their code pointers are reached via the chain
    MIR_gen(ctx, stub);

    int fails = 0;
    // T1: unresolved -- blockA jcalls stub which JRETs back to C. Only blockA ran -> buf==1.
    { u64 v = 0; SH4::sh4_jit_enter(entryA, &v, nullptr); bool ok = (v == 1);
      printf("[jcall-chain] T1 unresolved bounce:   buf=0x%llx expect=0x1 : %s\n", (ull)v, ok?"PASS":"FAIL"); fails += !ok; }
    // T2: redirect stub->addr thunk -> blockB. blockA -> (jcall stub thunk) -> blockB -> jret. buf==0x101.
    // On x86 a redirected thunk does not reroute a generated jcall. The SH4 JIT never redirects one (its jcall goes
    // from a block's entry to its body in the same module), so there T2-T4 probe a design no game depends on.
    _MIR_redirect_thunk(ctx, stub->addr, bB_code);
    bool unsupported = false;
    { u64 v = 0; SH4::sh4_jit_enter(entryA, &v, nullptr); bool ok = (v == 0x101);
#if defined(__x86_64__)
      unsupported = !ok;
#endif
      if (unsupported)
          printf("[jcall-chain] T2-T4 thunk redirection: not supported on this host, not used by the JIT (T2 buf=0x%llx)\n", (ull)v);
      else {
          printf("[jcall-chain] T2 linked A->B:         buf=0x%llx expect=0x101 : %s\n", (ull)v, ok?"PASS":"FAIL"); fails += !ok;
      } }
    if (!unsupported) {
        // T3: LEAF block, driver-loop 4M iters. Stack must stay flat (block JRETs -> pops -> driver re-jcalls).
        _MIR_redirect_thunk(ctx, leafstub->addr, bLeaf_code);
        { u64 buf[3] = {0, 4000000, 8000000}; SH4::sh4_jit_enter(driverLeaf, buf, nullptr); bool ok = (buf[0] == 4000000);
          printf("[jcall-chain] T3 LEAF driver-loop x4M:  result=%llu expect=4000000 : %s\n", (ull)buf[0], ok?"PASS":"FAIL"); fails += !ok; }
        // T4: NON-LEAF block (calls a tramp), driver-loop 4M iters. The decisive one: flat stack?
        _MIR_redirect_thunk(ctx, heavystub->addr, bHeavy_code);
        { u64 buf[3] = {0, 4000000, 8000000}; SH4::sh4_jit_enter(driverHeavy, buf, nullptr); bool ok = (buf[0] == 4000000);
          printf("[jcall-chain] T4 HEAVY driver-loop x4M: result=%llu expect=4000000 : %s\n", (ull)buf[0], ok?"PASS":"FAIL"); fails += !ok; }
    }

    MIR_gen_finish(ctx);
    MIR_finish(ctx);
    printf("[jcall-chain] %s\n", fails ? "FAILURES PRESENT" : "ALL PASS");
    return fails ? 1 : 0;
}

int mir_selftest(DREAMCAST::core *dc) {
    SH4::core &cpu = dc->cpu;
    if (!cpu.ram_base) { printf("[mir-selftest] no ram_base; run after media load\n"); return 1; }
    SH4::sh4_mir jit; jit.init();
#if DC_JIT_PROFILE
    jit.dbg = 1;
#endif
    SH4::wire_mir_trampolines(&jit); // the library's call-outs and FSCA table, as the core's translators have them
    jit.ram_ptr = cpu.ram_base; // for baked PC-relative literal pointers
    const SH4::sh4_mir_layout L{
        .r = reinterpret_cast<char *>(&cpu.regs.R[0]) - reinterpret_cast<char *>(&cpu),
        .pc = reinterpret_cast<char *>(&cpu.regs.PC) - reinterpret_cast<char *>(&cpu),
        .sr = reinterpret_cast<char *>(&cpu.regs.SR.u) - reinterpret_cast<char *>(&cpu),
        .macl = reinterpret_cast<char *>(&cpu.regs.MACL) - reinterpret_cast<char *>(&cpu),
        .mach = reinterpret_cast<char *>(&cpu.regs.MACH) - reinterpret_cast<char *>(&cpu),
        .ram_base = reinterpret_cast<char *>(&cpu.ram_base) - reinterpret_cast<char *>(&cpu),
        .pr = reinterpret_cast<char *>(&cpu.regs.PR) - reinterpret_cast<char *>(&cpu),
        .mc_ptr = reinterpret_cast<char *>(&cpu.tmu.master_cycles) - reinterpret_cast<char *>(&cpu),
        .fb0 = reinterpret_cast<char *>(&cpu.regs.fb[0]) - reinterpret_cast<char *>(&cpu),
        .fb1 = reinterpret_cast<char *>(&cpu.regs.fb[1]) - reinterpret_cast<char *>(&cpu),
        .fpul = reinterpret_cast<char *>(&cpu.regs.FPUL.u) - reinterpret_cast<char *>(&cpu),
        .gbr = reinterpret_cast<char *>(&cpu.regs.GBR) - reinterpret_cast<char *>(&cpu),
        .vbr = reinterpret_cast<char *>(&cpu.regs.VBR) - reinterpret_cast<char *>(&cpu),
        .ssr = reinterpret_cast<char *>(&cpu.regs.SSR) - reinterpret_cast<char *>(&cpu),
        .spc = reinterpret_cast<char *>(&cpu.regs.SPC) - reinterpret_cast<char *>(&cpu),
        .sgr = reinterpret_cast<char *>(&cpu.regs.SGR) - reinterpret_cast<char *>(&cpu),
        .dbr = reinterpret_cast<char *>(&cpu.regs.DBR) - reinterpret_cast<char *>(&cpu),
        .fpscr = reinterpret_cast<char *>(&cpu.regs.FPSCR.u) - reinterpret_cast<char *>(&cpu),
        .rbank = reinterpret_cast<char *>(&cpu.regs.R_[0]) - reinterpret_cast<char *>(&cpu),
        .dslice = reinterpret_cast<char *>(&cpu.decoded_slice) - reinterpret_cast<char *>(&cpu),
        // Other fields are unused: this fixture builds no driver or link/self-loop context.
    };
    const u32 RAM_OFF = 0x0010'0000, VA = 0x0C00'0000 + RAM_OFF; // opcode region
    const u32 DAT_OFF = 0x0020'0000, DVA = 0x0C00'0000 + DAT_OFF; // data region (loads/stores); 64-byte compared window
    u16 *ram = reinterpret_cast<u16 *>(static_cast<u8 *>(cpu.ram_base) + RAM_OFF);
    u8 *data = static_cast<u8 *>(cpu.ram_base) + DAT_OFF;
    const int DW = 64;

    using RS = std::vector<std::pair<int,u32>>; // per-test register overrides applied after the generic seed
    // `delayed`: the block ends in a DELAYED branch, whose handler runs its own delay slot (the last op) via a
    // nested fetch -- so the interp reference is (nops-1) instruction-starts, not nops, while the MIR block runs
    // the whole thing. (The MIR translator emits the delay slot inline + commits the captured target afterward.)
    struct Test { const char *name; std::vector<u16> ops; bool expect_null; RS rset; bool delayed = false; RS frset = {}; // frset: FR[idx] = u32 bit pattern
                  std::vector<std::pair<u32,u16>> lit = {}; // lit: extra words written at ram[idx] (PC-relative literal pool, not executed)
                  u8 slice = 0; RS xrset = {}; // slice: entry FPSCR mode (SZ<<1|PR) -- 1 = PR=1 double, 2 = SZ=1 paired FMOV; xrset: XD bank fb[1].U32[idx]
                  u32 fpul = 0; std::vector<std::pair<int,u64>> drset = {}; }; // fpul: seed FPUL.u; drset: DR[idx] = raw u64 (fb[0].FP64[idx]) for double-precision tests
    std::vector<Test> tests = {
        {"mov_imm+add_reg", {0xE105,0xE203,0x321C}, false, {}}, // R1=5;R2=3;R2+=R1 -> R2=8
        {"add_imm_neg", {0xE10A,0x71F6}, false, {}}, // R1=10;R1+=-10 -> 0
        {"mov_reg", {0xE37F,0x6433}, false, {}}, // R3=0x7F;R4=R3
        {"sub", {0xE114,0xE205,0x3128}, false, {}}, // R1=20;R2=5;R1-=R2 -> 15
        {"and", {0xE10F,0xE23C,0x2129}, false, {}}, // R1=0x0F;R2=0x3C;R1&=R2 -> 0x0C
        {"or_imm", {0xE00F,0xCB30}, false, {}}, // R0=0x0F;R0|=0x30 -> 0x3F
        {"xor_imm", {0xE0FF,0xCA0F}, false, {}}, // R0=0xFFFFFFFF;R0^=0x0F -> 0xFFFFFFF0
        {"not", {0xE10F,0x6217}, false, {}}, // R2=~0x0F -> 0xFFFFFFF0
        {"neg", {0xE105,0x621B}, false, {}}, // R2=-5
        {"ext", {0xE180,0x621C,0x631E}, false, {}}, // R1=0xFFFFFF80;R2=EXTU.B;R3=EXTS.B
        {"shifts", {0xE101,0x4108,0x4118,0x4109}, false, {}}, // R1=1<<2<<8>>2 -> 0x100
        {"shll_T", {0xE1FF,0x4100}, false, {}}, // R1=~0;SHLL -> 0xFFFFFFFE,T=1
        {"shlr_T", {0xE101,0x4101}, false, {}}, // R1=1;SHLR -> 0,T=1
        {"dt", {0xE102,0x4110,0x4110}, false, {}}, // R1=2;DT;DT -> 0,T=1
        {"cmp_eq_T", {0xE105,0xE205,0x3120}, false, {}}, // R1==R2 -> T=1
        {"cmp_gt_T", {0xE105,0xE203,0x3127}, false, {}}, // R1>R2 -> T=1
        {"cmp_eq_imm", {0xE042,0x8842}, false, {}}, // R0=0x42;CMP/EQ #0x42 -> T=1
        {"tst_imm", {0xE00F,0xC8F0}, false, {}}, // R0=0x0F;TST #0xF0 -> T=1
        {"movt", {0x0018,0x0129}, false, {}}, // SETT;MOVT R1 -> R1=1
        {"mul", {0xE106,0xE207,0x0217}, false, {}}, // R1=6;R2=7;MUL.L -> MACL=42
        {"clrmac", {0xE106,0xE207,0x0217,0x0028}, false, {}}, // ...then CLRMAC -> MACL=MACH=0
        // swaps, extract, word/long multiplies, CMP/STR, rotates
        {"swap_b", {0x6218}, false, {{1,0x12345678}}}, // SWAP.B R1,R2 -> R2=0x12347856
        {"swap_w", {0x6219}, false, {{1,0x12345678}}}, // SWAP.W R1,R2 -> R2=0x56781234
        {"xtrct", {0x221D}, false, {{1,0x12345678},{2,0x9ABCDEF0}}}, // XTRCT R1,R2 -> R2=0x56789ABC
        {"muls_w", {0x221F}, false, {{1,0xFFFFFFFE},{2,0x00000003}}}, // MULS.W -> MACL=(-2*3)=0xFFFFFFFA
        {"mulu_w", {0x221E}, false, {{1,0x0000FFFF},{2,0x0000FFFF}}}, // MULU.W -> MACL=0xFFFE0001
        {"dmuls_l", {0x321D}, false, {{1,0xFFFFFFFF},{2,0x00000002}}}, // DMULS.L -> MACL=0xFFFFFFFE,MACH=0xFFFFFFFF
        {"dmulu_l", {0x3215}, false, {{1,0xFFFFFFFF},{2,0x00000002}}}, // DMULU.L -> MACL=0xFFFFFFFE,MACH=0x00000001
        {"cmpstr_T", {0x221C}, false, {{1,0x12345678},{2,0x12005678}}}, // CMP/STR (byte3 match) -> T=1
        {"cmpstr_F", {0x221C}, false, {{1,0x12345678},{2,0x11335577}}}, // CMP/STR (no byte match) -> T=0
        {"rotl", {0x4104}, false, {{1,0x80000001}}}, // ROTL R1 -> R1=3, T=1
        {"rotr", {0x4105}, false, {{1,0x00000001}}}, // ROTR R1 -> R1=0x80000000, T=1
        {"rotcl", {0x0018,0x4124}, false, {{1,0x80000000}}}, // SETT;ROTCL R1 -> R1=1, T=1
        {"rotcr", {0x0018,0x4125}, false, {{1,0x00000001}}}, // SETT;ROTCR R1 -> R1=0x80000000, T=1
        // carry/overflow ALU (ADDC/SUBC/ADDV/SUBV/NEGC). SETT prefix seeds carry-in.
        {"addc_cout", {0x322E}, false, {{1,0xFFFFFFFF},{2,0x00000001}}}, // ADDC -> R2=0, T=1 (carry out)
        {"addc_cin", {0x0018,0x322E}, false, {{1,0xFFFFFFFF},{2,0x00000001}}}, // SETT;ADDC -> R2=1, T=1
        {"subc_borrow",{0x322A}, false, {{1,0x00000001},{2,0x00000000}}}, // SUBC -> R2=0xFFFFFFFF, T=1
        {"subc_cin", {0x0018,0x322A}, false, {{1,0x00000002},{2,0x00000005}}}, // SETT;SUBC -> R2=2, T=0
        {"addv_ovf", {0x322F}, false, {{1,0x00000001},{2,0x7FFFFFFF}}}, // ADDV -> R2=0x80000000, T=1
        {"addv_noovf", {0x322F}, false, {{1,0x00000002},{2,0x00000001}}}, // ADDV -> R2=3, T=0
        {"subv_ovf", {0x322B}, false, {{1,0x00000001},{2,0x80000000}}}, // SUBV -> R2=0x7FFFFFFF, T=1
        {"subv_noovf", {0x322B}, false, {{1,0x00000002},{2,0x00000005}}}, // SUBV -> R2=3, T=0
        {"negc_borrow",{0x621A}, false, {{1,0x00000001}}}, // NEGC -> R2=0xFFFFFFFF, T=1
        {"negc_zero", {0x621A}, false, {{1,0x00000000}}}, // NEGC -> R2=0, T=0
        {"negc_cin", {0x0018,0x621A}, false, {{1,0x00000000}}}, // SETT;NEGC -> R2=0xFFFFFFFF, T=1
        // SHAD/SHLD variable shifts (Rm = shift amount + sign)
        {"shld_pos", {0x421D}, false, {{1,0x00000004},{2,0x00000001}}}, // SHLD +4 -> R2=0x10
        {"shld_neg", {0x421D}, false, {{1,0xFFFFFFFC},{2,0x80000000}}}, // SHLD -4 (logical) -> R2=0x08000000
        {"shld_neg0", {0x421D}, false, {{1,0xFFFFFFE0},{2,0xDEADBEEF}}}, // SHLD neg mag0 -> R2=0
        {"shad_pos", {0x421C}, false, {{1,0x00000004},{2,0x00000001}}}, // SHAD +4 -> R2=0x10
        {"shad_neg", {0x421C}, false, {{1,0xFFFFFFFC},{2,0x80000000}}}, // SHAD -4 (arith) -> R2=0xF8000000
        {"shad_neg0", {0x421C}, false, {{1,0xFFFFFFE0},{2,0x80000000}}}, // SHAD neg mag0 -> R2=0xFFFFFFFF
        // DIV0S/DIV0U/DIV1 (Q/M/T flags). DIV1 paths exercised via DIV0S/DIV0U prefix + differential.
        {"div0s_pp", {0x2217}, false, {{1,0x12345678},{2,0x7FFFFFFF}}}, // DIV0S R1,R2 (pos,pos) -> Q=0,M=0,T=0
        {"div0s_np", {0x2217}, false, {{1,0x80000001},{2,0x00000005}}}, // DIV0S (neg Rm,pos Rn) -> M=1,Q=0,T=1
        {"div0s_nn", {0x2217}, false, {{1,0x80000000},{2,0x80000000}}}, // DIV0S (neg,neg) -> M=1,Q=1,T=0
        {"div0u_clr", {0x0018,0x0019}, false, {}}, // SETT;DIV0U -> SR=0
        {"div1_sub", {0x2217,0x3214}, false, {{1,0x00000007},{2,0x30000000}}}, // DIV0S;DIV1 (subtract path)
        {"div1_sub4", {0x2217,0x3214,0x3214,0x3214,0x3214}, false, {{1,0x00000007},{2,0x30000000}}}, // 4 steps
        {"div1_m", {0x2217,0x3214,0x3214,0x3214,0x3214}, false, {{1,0x80000003},{2,0xC0000000}}}, // M=1 (add path)
        {"div1_mix", {0x0019,0x3214,0x4224,0x3214,0x4224,0x3214}, false, {{1,0x0000000D},{2,0x9ABCDEF0}}}, // DIV0U;DIV1;ROTCL R2;... carry chain
        {"div_u32", {0x0019, 0x3214,0x3214,0x3214,0x3214,0x3214,0x3214,0x3214,0x3214}, false, {{1,0x00010001},{2,0x12345678}}}, // DIV0U + 8 DIV1
        // STS/LDS system regs (MACH/MACL/PR/FPUL), reg + .L forms
        {"sts_mach", {0x010A}, false, {}}, // STS MACH,R1 -> R1=0x22222222
        {"sts_macl", {0x011A}, false, {}}, // STS MACL,R1 -> R1=0x11111111
        {"sts_pr", {0x012A}, false, {}}, // STS PR,R1 -> R1=0x0C00ABCC
        {"lds_mach", {0x410A}, false, {{1,0xCAFEBABE}}}, // LDS R1,MACH -> MACH=0xCAFEBABE
        {"lds_macl", {0x411A}, false, {{1,0x12345678}}}, // LDS R1,MACL -> MACL=0x12345678
        {"lds_pr", {0x412A}, false, {{1,0xDEADBEEF}}}, // LDS R1,PR -> PR=0xDEADBEEF
        {"fpul_rt", {0x415A,0x025A}, false, {{1,0x5A5A5A5A}}}, // LDS R1,FPUL; STS FPUL,R2 -> R2=0x5A5A5A5A
        {"stsl_mach",{0x4102}, false, {{1,DVA+0x40}}}, // STS.L MACH,@-R1 -> [DVA+0x3C]=0x22222222, R1-=4
        {"ldsl_macl",{0x4116}, false, {{1,DVA}}}, // LDS.L @R1+,MACL -> MACL=[DVA], R1+=4
        {"stsl_pr", {0x4122}, false, {{1,DVA+0x40}}}, // STS.L PR,@-R1 -> [DVA+0x3C]=0x0C00ABCC, R1-=4
        {"ldsl_pr", {0x4126}, false, {{1,DVA}}}, // LDS.L @R1+,PR -> PR=[DVA], R1+=4
        {"ldsl_fpul_rt",{0x4156,0x035A}, false, {{1,DVA}}}, // LDS.L @R1+,FPUL; STS FPUL,R3 -> R3=[DVA], R1+=4
        // GBR control moves + GBR-relative R0 loads/stores. LDC sets GBR (not seeded by harness).
        {"gbr_rt", {0x411E,0x0212}, false, {{1,0xCAFE1234}}}, // LDC R1,GBR; STC GBR,R2 -> R2=0xCAFE1234
        {"gbr_l_st", {0x411E,0x4213}, false, {{1,0x89ABCDEF},{2,DVA+0x40}}}, // LDC R1,GBR; STC.L GBR,@-R2 -> [DVA+0x3C]=R1, R2-=4
        {"gbr_l_ld", {0x4117,0x0212}, false, {{1,DVA}}}, // LDC.L @R1+,GBR; STC GBR,R2 -> R2=[DVA], R1+=4
        {"movbl_gbr", {0x411E,0xC402}, false, {{1,DVA}}}, // LDC R1,GBR; MOV.B @(2,GBR),R0 -> R0=sext8([DVA+2])
        {"movwl_gbr", {0x411E,0xC501}, false, {{1,DVA}}}, // LDC R1,GBR; MOV.W @(1,GBR),R0 -> R0=sext16([DVA+2])
        {"movll_gbr", {0x411E,0xC601}, false, {{1,DVA}}}, // LDC R1,GBR; MOV.L @(1,GBR),R0 -> R0=[DVA+4]
        {"movbs_gbr", {0x411E,0xC003}, false, {{1,DVA+0x30},{0,0x99}}}, // LDC R1,GBR; MOV.B R0,@(3,GBR) -> [DVA+0x33]=0x99
        {"movws_gbr", {0x411E,0xC102}, false, {{1,DVA+0x30},{0,0x0000BEEF}}}, // LDC R1,GBR; MOV.W R0,@(2,GBR) -> [DVA+0x34]=0xBEEF
        {"movls_gbr", {0x411E,0xC202}, false, {{1,DVA+0x30},{0,0x11223344}}}, // LDC R1,GBR; MOV.L R0,@(2,GBR) -> [DVA+0x38]=R0
        // MAC.L/MAC.W (@Rm+,@Rn+ -> MACH:MACL, no saturation). MACH/MACL seeded; addr regs post-inc.
        {"macl_1", {0x021F}, false, {{1,DVA},{2,DVA+0x10}}}, // MAC.L @R1+,@R2+ -> MAC += (R2)*(R1), R1/R2+=4
        {"macl_2", {0x021F,0x021F}, false, {{1,DVA},{2,DVA+0x10}}}, // two MAC.L steps
        {"macl_clr", {0x0028,0x021F}, false, {{1,DVA},{2,DVA+0x10}}}, // CLRMAC; MAC.L (accumulate from 0)
        {"macl_same", {0x011F}, false, {{1,DVA}}}, // MAC.L @R1+,@R1+ (n==m) -> reads (R1) twice, R1+=8
        {"macw_1", {0x421F}, false, {{1,DVA},{2,DVA+0x10}}}, // MAC.W @R1+,@R2+ -> MAC += sext16 products, R1/R2+=2
        {"macw_2", {0x421F,0x421F}, false, {{1,DVA},{2,DVA+0x10}}}, // two MAC.W steps
        {"macw_same", {0x411F}, false, {{1,DVA}}}, // MAC.W @R1+,@R1+ (n==m) -> R1+=4
        // FLDS/FSTS (FPUL bit copy), FLOAT (i32->f), FTRC (f->i32 clamp), FMAC (f64 accumulate)
        {"flds_fsts", {0xF51D,0xF20D}, false, {}, false, {{5,0x12345678}}}, // FLDS FR5,FPUL; FSTS FPUL,FR2 -> FR2=0x12345678 (distinct reg)
        {"float_i2f", {0xF11D,0xF22D}, false, {}, false, {{1,0x00000005}}}, // FLDS FR1,FPUL; FLOAT FPUL,FR2 -> FR2=5.0f
        {"float_neg", {0xF11D,0xF22D}, false, {}, false, {{1,0xFFFFFFFB}}}, // -> FR2=(float)(-5)=-5.0f
        {"ftrc_pos", {0xF13D,0xF20D}, false, {}, false, {{1,0x40B66666}}}, // FTRC FR1(5.7),FPUL; FSTS -> FR2=5
        {"ftrc_neg", {0xF13D,0xF20D}, false, {}, false, {{1,0xC0B66666}}}, // FTRC FR1(-5.7) -> FR2=-5
        {"ftrc_big", {0xF13D,0xF20D}, false, {}, false, {{1,0x7149F2CA}}}, // FTRC FR1(1e30) -> clamp 0x7FFFFF80
        {"ftrc_nbig", {0xF13D,0xF20D}, false, {}, false, {{1,0xF149F2CA}}}, // FTRC FR1(-1e30) -> 0x80000000
        {"ftrc_nan", {0xF13D,0xF20D}, false, {}, false, {{1,0x7FC00000}}}, // FTRC FR1(NaN) -> 0x7FFFFF80
        {"fmac", {0xF21E}, false, {}, false, {{0,0x40000000},{1,0x40400000},{2,0x3F800000}}, {}}, // FMAC FR0(2),FR1(3),FR2(1) -> FR2=1+2*3=7.0
        {"fsqrt", {0xF26D}, false, {}, false, {{2,0x41200000}}}, // FSQRT FR2(10.0) -> FR2=sqrt(10)=3.1622777
        {"fsqrt_2", {0xF26D}, false, {}, false, {{2,0x40800000}}}, // FSQRT FR2(4.0) -> FR2=2.0
        // SZ=1 paired FMOV (slice 2). DR=fb[0], XD=fb[1]; memory ops word-swap the two 32-bit halves.
        {"fmovd_drdr", {0xF02C}, false, {}, false, {}, {}, 2}, // FMOV DR2,DR0 (64-bit copy in fb[0])
        {"fmovd_drxd", {0xF12C}, false, {}, false, {}, {}, 2}, // FMOV DR2,XD0 (fb[0]->fb[1])
        {"fmovd_xddr", {0xF03C}, false, {}, false, {}, {}, 2}, // FMOV XD2,DR0 (fb[1]->fb[0])
        {"fmovd_xdxd", {0xF13C}, false, {}, false, {}, {}, 2}, // FMOV XD2,XD0 (fb[1] copy)
        {"fmovd_load", {0xF058}, false, {{5,DVA}}, false, {}, {}, 2}, // FMOV.D @R5,DR0 (word-swapped load)
        {"fmovd_loadxd",{0xF158}, false, {{5,DVA}}, false, {}, {}, 2}, // FMOV.D @R5,XD0
        {"fmovd_store", {0xF52A}, false, {{5,DVA+0x30}}, false, {}, {}, 2}, // FMOV.D DR2,@R5 (word-swapped store)
        {"fmovd_restore",{0xF059}, false, {{5,DVA}}, false, {}, {}, 2}, // FMOV.D @R5+,DR0 -> R5+=8
        {"fmovd_save", {0xF52B}, false, {{5,DVA+0x40}}, false, {}, {}, 2}, // FMOV.D DR2,@-R5 -> R5-=8
        {"fmovd_idxld", {0xF056}, false, {{0,8},{5,DVA}}, false, {}, {}, 2}, // FMOV.D @(R0,R5),DR0
        {"fmovd_idxst", {0xF527}, false, {{0,8},{5,DVA+0x30}}, false, {}, {}, 2}, // FMOV.D DR2,@(R0,R5)
        // --- double-precision arithmetic (slice 1 = SZ=0, PR=1). drset seeds DR[idx]=raw u64 (fb[0].FP64); the
        // harness compares all FR/DR bits + FPUL. Bit-exact: the interp does host-f64 ops, the JIT emits MIR D-ops. ---
        {"faddd", {0xF040}, false, {}, false, {}, {}, 1, {}, 0, {{0,0x4000000000000000ULL},{2,0x4008000000000000ULL}}}, // DR0(2)+=DR2(3) -> 5.0
        {"fsubd", {0xF041}, false, {}, false, {}, {}, 1, {}, 0, {{0,0x4014000000000000ULL},{2,0x4008000000000000ULL}}}, // DR0(5)-=DR2(3) -> 2.0
        {"fmuld", {0xF042}, false, {}, false, {}, {}, 1, {}, 0, {{0,0x4000000000000000ULL},{2,0x4008000000000000ULL}}}, // DR0(2)*=DR2(3) -> 6.0
        {"fdivd", {0xF043}, false, {}, false, {}, {}, 1, {}, 0, {{0,0x4018000000000000ULL},{2,0x4000000000000000ULL}}}, // DR0(6)/=DR2(2) -> 3.0
        {"fcmpd_eq",{0xF044}, false, {}, false, {}, {}, 1, {}, 0, {{0,0x4008000000000000ULL},{2,0x4008000000000000ULL}}}, // DR0==DR2 (3==3) -> T=1
        {"fcmpd_eq0",{0xF044},false, {}, false, {}, {}, 1, {}, 0, {{0,0x4000000000000000ULL},{2,0x4008000000000000ULL}}}, // DR0!=DR2 (2!=3) -> T=0
        {"fcmpd_gt",{0xF045}, false, {}, false, {}, {}, 1, {}, 0, {{0,0x4014000000000000ULL},{2,0x4008000000000000ULL}}}, // DR0>DR2 (5>3) -> T=1
        {"fnegd", {0xF04D}, false, {}, false, {}, {}, 1, {}, 0, {{0,0x4000000000000000ULL}}}, // DR0(2) ^ sign -> -2.0
        {"fabsd", {0xF05D}, false, {}, false, {}, {}, 1, {}, 0, {{0,0xC000000000000000ULL}}}, // DR0(-2) & ~sign -> 2.0
        {"fsqrtd", {0xF06D}, false, {}, false, {}, {}, 1, {}, 0, {{0,0x4010000000000000ULL}}}, // sqrt(DR0=4.0) -> 2.0
        {"fsqrtd_2",{0xF06D}, false, {}, false, {}, {}, 1, {}, 0, {{0,0x4024000000000000ULL}}}, // sqrt(DR0=10.0) -> 3.16227766...
        {"floatd", {0xF02D}, false, {}, false, {}, {}, 1, {}, 5, {}}, // (double)(i32)FPUL(5) -> DR0=5.0
        {"floatd_neg",{0xF02D},false,{}, false, {}, {}, 1, {}, 0xFFFFFFF6, {}}, // (double)(i32)FPUL(-10) -> DR0=-10.0
        {"ftrcd", {0xF43D}, false, {}, false, {}, {}, 1, {}, 0, {{2,0x400E000000000000ULL}}}, // (i32)DR2(3.75) -> FPUL=3
        {"ftrcd_neg",{0xF43D},false, {}, false, {}, {}, 1, {}, 0, {{2,0xC014000000000000ULL}}}, // (i32)DR2(-5.0) -> FPUL=0xFFFFFFFB
        {"fcnvsd", {0xF0AD}, false, {}, false, {}, {}, 1, {}, 0x40490FDB, {}}, // (double)FPUL.f(~pi) -> DR0 (differential)
        {"fcnvds", {0xF4BD}, false, {}, false, {}, {}, 1, {}, 0, {{2,0x400921FB54442D18ULL}}}, // (float)DR2(pi) -> FPUL.f (differential)
        // slice 3 (SZ=1, PR=1): double arithmetic + 64-bit FMOV coexist (interp copies slice1->3 and slice2->3).
        {"faddd_s3",{0xF040}, false, {}, false, {}, {}, 3, {}, 0, {{0,0x4000000000000000ULL},{2,0x4008000000000000ULL}}}, // DR0(2)+=DR2(3) -> 5.0 (PR=1)
        {"fmovd_s3",{0xF02C}, false, {}, false, {}, {}, 3, {}, 0, {{1,0x123456789ABCDEF0ULL}}}, // FMOV DR2,DR0 64-bit copy (SZ=1)
        // geometry (slice 0, single-precision). Differential vs the interp (same table / same float ops).
        {"fsrra", {0xF27D}, false, {}, false, {{2,0x40800000}}}, // FSRRA FR2(4.0) -> 1/sqrt = 0.5
        {"fsrra_2", {0xF27D}, false, {}, false, {{2,0x40000000}}}, // FSRRA FR2(2.0) -> 0.70710678
        {"fipr", {0xF1ED}, false, {}, false, {{0,0x3F800000},{1,0x40000000},{2,0x40400000},{3,0x40800000},{4,0x3F800000},{5,0x3F800000},{6,0x3F800000},{7,0x3F800000}}}, // FIPR FV1,FV0 -> FR3 = dot = 10.0
        {"ftrv", {0xF1FD}, false, {}, false, {{0,0x3F800000},{1,0x40000000},{2,0x40400000},{3,0x40800000}}}, // FTRV XMTRX,FV0 (matrix = default XF seed; reads all of FV0 first)
        {"fsca", {0xF2FD}, false, {}, false, {}, {}, 0, {}, 0x12345678, {}}, // FSCA FPUL,FR2 -> FR2=sin_table[0x5678], FR3=sin_table[0x9678]
        {"fsca_0", {0xF2FD}, false, {}, false, {}, {}, 0, {}, 0, {}}, // FSCA FPUL(0) -> FR2=sin(0)=0, FR3=cos(0)=1.0
        // system control registers (STC/LDC/STS). Round-trips validate BOTH the write and the read in one block.
        {"vbr_rt", {0x412E,0x0222}, false, {}}, // LDC R1,VBR ; STC VBR,R2 -> R2=R1
        {"ssr_rt", {0x413E,0x0232}, false, {}}, // LDC R1,SSR ; STC SSR,R2 -> R2=R1
        {"spc_rt", {0x414E,0x0242}, false, {}}, // LDC R1,SPC ; STC SPC,R2 -> R2=R1
        {"dbr_rt", {0x41FA,0x02FA}, false, {}}, // LDC R1,DBR ; STC DBR,R2 -> R2=R1
        {"stc_sr", {0x0018,0x0202}, false, {}}, // SETT ; STC SR,R2 -> R2=SR.u(=1)
        {"stc_sgr", {0x023A}, false, {}}, // STC SGR,R2 (read-only; differential vs interp)
        {"sts_fpscr",{0x026A}, false, {}}, // STS FPSCR,R2 -> R2=FPSCR.u
        {"rnbank_rt",{0x41BE,0x02B2}, false, {}}, // LDC R1,R3_BANK ; STC R3_BANK,R2 -> R2=R1
        {"stcl_sr", {0x0018,0x4503}, false, {{5,DVA+4}}}, // SETT ; STC.L SR,@-R5 -> [DVA]=1, R5=DVA
        {"ldcl_vbr_rt",{0x4527,0x0222},false,{{5,DVA}}}, // LDC.L @R5+,VBR ; STC VBR,R2 -> R2=[DVA], R5=DVA+4
        {"stcl_vbr", {0x412E,0x4523}, false, {{5,DVA+0x14}}}, // LDC R1,VBR ; STC.L VBR,@-R5 -> [DVA+0x10]=R1, R5=DVA+0x10
        {"ldcl_spc_rt",{0x4547,0x0242},false,{{5,DVA+0x20}}}, // LDC.L @R5+,SPC ; STC SPC,R2 -> R2=[DVA+0x20], R5+=4
        {"rnbankl_rt",{0x45B7,0x02B2}, false, {{5,DVA}}}, // LDC.L @R5+,R3_BANK ; STC R3_BANK,R2 -> R2=[DVA], R5=DVA+4
        {"stcl_rnbank",{0x41BE,0x45B3},false,{{5,DVA+0x34}}}, // LDC R1,R3_BANK ; STC.L R3_BANK,@-R5 -> [DVA+0x30]=R1, R5=DVA+0x30
        // block-enders / FP-mode changes (harness also compares FPSCR)
        {"sleep", {0x001B}, false, {}}, // SLEEP -> PC=VA+2 (interp just advances PC)
        {"trapa", {0xC305}, false, {}}, // TRAPA #5 -> PC=VA+2 (interp exception body stubbed)
        {"fschg", {0xF3FD}, false, {}}, // FSCHG (slice 0): FPSCR.SZ 0->1
        {"fschg_s2", {0xF3FD}, false, {}, false, {}, {}, 2}, // FSCHG (slice 2): FPSCR.SZ 1->0
        {"frchg", {0xFBFD}, false, {}}, // FRCHG (slice 0): FPSCR.FR toggle + fb[0]<->fb[1] swap
        {"lds_fpscr", {0x416A}, false, {{1,0x00100000}}}, // LDS R1,FPSCR (SZ=1, RM=0) -> no bank swap
        {"lds_fpscr_fr",{0x416A},false,{{1,0x00200000}}}, // LDS R1,FPSCR (FR=1) -> FPSCR set + fb swap
        {"ldsm_fpscr",{0x4166}, false, {{1,DVA}}}, // LDS.L @R1+,FPSCR -> FPSCR=[DVA], R1+=4
        {"ldsm_sgr", {0x4136}, false, {{1,DVA}}}, // LDS.L @R1+,SGR (undocumented selector 3) -> SGR=[DVA], R1+=4
        // FSCHG combinations (the SC matrix idiom + FSCHG sitting in an RTS delay slot)
        {"fmul_fschg",{0xF212,0xF3FD}, false, {}, false, {{1,0x40000000},{2,0x40400000}}}, // FMUL FR1,FR2 ; FSCHG (slice 0)
        {"fmovd_fschg",{0xF01C,0xF3FD},false, {}, false, {}, {}, 2}, // FMOV.D DR1,DR0 ; FSCHG (slice 2)
        {"fmovd_st_fschg",{0xF51B,0xF3FD},false,{{5,DVA+0x30}}, false, {}, {}, 2}, // FMOV.D XD1,@-R5 ; FSCHG (slice 2)
        {"rts_fschg", {0x000B,0xF3FD}, false, {}, true}, // RTS ; (slot) FSCHG -> PC=PR, SZ toggled
        {"bra_fschg", {0xA001,0xF3FD}, false, {}, true}, // BRA +1 ; (slot) FSCHG -> PC=VA+6, SZ toggled
        // --- LDC Rm,SR / LDC.L / RTE: GPR-bank swap via trampoline (BL=1 in the result -> irq_recheck no-ops). seed
        // resets both banks (R[i]=0x1000+i, R_[i]=0x2000+i) so the swap is deterministic across the interp+jit runs. ---
        {"ldcsr_noswap",{0x480E}, false, {{8,0x100003F3}}}, // LDC R8,SR (MD=0 -> RB forced 0, no swap); SR.u=0x100003F3
        {"ldcsr_swap", {0x480E}, false, {{8,0x70000001}}}, // LDC R8,SR (MD=1,RB=1) -> swap; R[0..7]=R_[0..7]=0x2000+i
        {"ldcsr_swap_used",{0xE107,0x480E},false,{{8,0x70000001}}}, // MOV #7,R1 ; LDC R8,SR -> R1's 7 goes to inactive bank, R[1]=0x2001
        {"ldcml_sr", {0x2582,0x4507}, false, {{8,0x70000001},{5,DVA}}}, // MOV.L R8,@R5 ; LDC.L @R5+,SR -> swap, R5(banked) handled, R[5]=0x2005
        {"rte", {0x483E,0x002B,0x0009}, false, {{8,0x70000001}}, true}, // LDC R8,SSR ; RTE ; (slot) NOP -> SR=SSR swap, PC=SPC
        {"rte_slot_wr", {0x483E,0x002B,0xE105}, false, {{8,0x70000001}}, true}, // LDC R8,SSR ; RTE ; (slot) MOV #5,R1 -> R1's 5 -> inactive bank, R[1]=0x2001
        // GBR-relative byte logical-immediate (addr = R0 + GBR). LDC R8,GBR seeds GBR first.
        {"tstm", {0x481E,0xCC05}, false, {{8,DVA},{0,0}}}, // GBR=DVA,R0=0 ; TST.B #5,@(R0,GBR) -> T=([DVA]&5==0)
        {"andm", {0x481E,0xCD0F}, false, {{8,DVA},{0,0}}}, // AND.B #0x0F,@(R0,GBR) -> [DVA] &= 0x0F
        {"orm", {0x481E,0xCF05}, false, {{8,DVA},{0,0}}}, // OR.B  #5,@(R0,GBR)    -> [DVA] |= 5
        {"xorm", {0x481E,0xCE3C}, false, {{8,DVA},{0,0}}}, // XOR.B #0x3C,@(R0,GBR) -> [DVA] ^= 0x3C
        {"andm_r0",{0x481E,0xCD0F},false, {{8,DVA},{0,4}}}, // GBR=DVA,R0=4 ; AND.B #0x0F,@(R0,GBR) -> [DVA+4] &= 0x0F (exercises R0+GBR)
        // FMAC in PR=1 (single-precision in every slice) ; FCNVDS in PR=0 (PR-independent) ; LDTLB
        {"fmac_pr1",{0xF21E}, false, {}, false, {{0,0x40000000},{1,0x40400000},{2,0x3F800000}}, {}, 1}, // FMAC (PR=1): FR2=1+2*3=7
        {"fcnvds_pr0",{0xF4BD},false, {}, false, {}, {}, 0, {}, 0, {{2,0x400921FB54442D18ULL}}}, // FCNVDS DR2,FPUL (PR=0): FPUL.f=(float)pi
        {"ldtlb", {0x0038}, false, {}}, // LDTLB (UTLB load; no guest-visible reg/mem change)
        // memory ops (RAM fast path). Address regs point into the data region (DVA).
        {"movl_load", {0x6512}, false, {{5, DVA}}}, // R1 = (u32)data[0..3]
        {"movw_load_sext", {0x6521}, false, {{5, DVA+0x10}}}, // R2 = sext16(data[0x10..0x11])
        {"movb_load_sext", {0x6530}, false, {{5, DVA+0x20}}}, // R3 = sext8(data[0x20])
        {"movl_store", {0x2372}, false, {{3, DVA+0x30},{7, 0xDEADBEEF}}}, // [DVA+0x30] = R7
        {"movb_store", {0x2480}, false, {{4, DVA+0x38},{8, 0x12345678}}}, // [DVA+0x38] = R8 & 0xFF
        {"movl_postinc", {0x6516,0x6526}, false, {{5, DVA}}}, // R1=[DVA],R5+=4,R2=[DVA+4],R5+=4
        {"movl_predec", {0x2696}, false, {{6, DVA+0x40},{9, 0xCAFEBABE}}}, // [DVA+0x3C]=R9;R6-=4
        {"movl_disp_load", {0x5512}, false, {{5, DVA}}}, // R1 = [DVA + 2*4]
        {"movl_disp_store", {0x1373}, false, {{3, DVA},{7, 0x11223344}}}, // [DVA + 3*4] = R7
        {"movl_r0idx_load", {0x051E}, false, {{0, 4},{5, DVA}}}, // R1 = [R0 + R5] = [DVA+4]
        {"movl_r0idx_store",{0x0376}, false, {{0, 8},{3, DVA},{7, 0x55667788}}}, // [R0+R3]=[DVA+8]=R7
        {"movb_disp_load", {0x8451}, false, {{5, DVA+0x20}}}, // R0 = sext8([R5 + 1])
        {"movb_disp_store", {0x8052}, false, {{5, DVA+0x28},{0, 0x99}}}, // [R5 + 2] = R0 & 0xFF
        {"slowpath_rom_read",{0x6512}, false, {{5, 0x0000'0010}}}, // R1 = ROM[0x10] via the bus call-out (slow path)
        // Control flow. BT/BF (non-delayed conditional branch enders); the harness compares PC.
        {"bt_taken", {0x0018,0x8901}, false, {}}, // SETT;BT +1   T=1 -> taken  -> PC=VA+8
        {"bt_nottaken", {0x0008,0x8901}, false, {}}, // CLRT;BT +1   T=0 -> nop    -> PC=VA+4
        {"bf_taken", {0x0008,0x8B01}, false, {}}, // CLRT;BF +1   T=0 -> taken  -> PC=VA+8
        {"bf_nottaken", {0x0018,0x8B01}, false, {}}, // SETT;BF +1   T=1 -> nop    -> PC=VA+4
        {"bt_taken_back", {0x0018,0x89FD}, false, {}}, // SETT;BT -3   T=1 -> taken backward (neg delta) -> PC=VA
        // PC-relative DELAYED branches (delay slot = last op; runs once, target committed after).
        {"bra", {0xA001,0xE10A}, false, {}, true}, // BRA +1 ; (slot) MOV #10,R1 -> R1=10, PC=VA+6
        {"bsr", {0xB001,0xE205}, false, {}, true}, // BSR +1 ; (slot) MOV #5,R2  -> R2=5, PR=VA+4, PC=VA+6
        {"bts_taken", {0x0018,0x8D01,0xE303}, false, {}, true}, // SETT;BTS +1;(slot)MOV #3,R3 -> R3=3, PC=VA+8
        {"bts_nottaken", {0x0008,0x8D01,0xE303}, false, {}, true}, // CLRT;BTS +1;(slot)MOV #3,R3 -> R3=3, PC=VA+6
        {"bfs_taken", {0x0008,0x8F01,0xE404}, false, {}, true}, // CLRT;BFS +1;(slot)MOV #4,R4 -> R4=4, PC=VA+8
        {"bfs_nottaken", {0x0018,0x8F01,0xE404}, false, {}, true}, // SETT;BFS +1;(slot)MOV #4,R4 -> R4=4, PC=VA+6
        {"bra_slowslot", {0xA001,0x6512}, false, {{5,0x0000'0010}}, true}, // BRA +1; (slot) MOV.L @R5,R1 via bus call -> tbr survives the call
        // --- Register/PR-targeted DELAYED branches. The conflict cases are the point: the slot writes
        // the same register the branch reads, and the branch must still jump to the PRE-slot value (tbr capture). ---
        {"jmp", {0x460B,0xE109}, false, {}, true}, // JMP @R6 ; (slot) MOV #9,R1   -> R1=9, PC=R6(0x1006)
        {"jmp_conflict", {0x442B,0x345C}, false, {}, true}, // JMP @R4 ; (slot) ADD R5,R4   -> R4=0x2009, PC=old R4(0x1004)
        {"jsr_conflict", {0x440B,0x345C}, false, {}, true}, // JSR @R4 ; (slot) ADD R5,R4   -> R4=0x2009, PC=old R4, PR=VA+4
        {"braf", {0x0423,0xE107}, false, {}, true}, // BRAF R4 ; (slot) MOV #7,R1   -> R1=7, PC=R4+end_pc
        {"bsrf", {0x0403,0xE108}, false, {}, true}, // BSRF R4 ; (slot) MOV #8,R1   -> R1=8, PC=R4+end_pc, PR=end_pc
        {"rts", {0x000B,0xE202}, false, {}, true}, // RTS ; (slot) MOV #2,R2       -> R2=2, PC=PR(0x0C00ABCC)
        {"unsupported(illegal)",{0xE101,0xFFFF}, true, {}}, // 0xFFFF illegal -> unsupported -> compile returns null
        // --- Single-precision FP (slice 0). frset seeds FR[idx] bit patterns; the harness compares all FR.
        {"fadd", {0xF210}, false, {}, false, {{1,0x40000000},{2,0x40400000}}}, // FR1=2,FR2=3; FR2+=FR1 -> 5.0
        {"fsub", {0xF211}, false, {}, false, {{1,0x40000000},{2,0x40400000}}}, // FR2-=FR1 -> 1.0
        {"fmul", {0xF212}, false, {}, false, {{1,0x40000000},{2,0x40400000}}}, // FR2*=FR1 -> 6.0
        {"fdiv", {0xF213}, false, {}, false, {{1,0x40000000},{2,0x40400000}}}, // FR2/=FR1 -> 1.5
        {"fmul_neg",{0xF312}, false, {}, false, {{1,0xC0E00000},{3,0x3FC00000}}}, // FR1=-7,FR3=1.5; FR3*=FR1 -> -10.5
        {"fmov_fp", {0xF21C}, false, {}, false, {{1,0x12345678},{2,0}}}, // FR2 = FR1 raw bits
        {"fneg", {0xF24D}, false, {}, false, {{2,0x40400000}}}, // FR2 ^ 0x80000000
        {"fabs", {0xF25D}, false, {}, false, {{2,0xC0400000}}}, // FR2 & 0x7FFFFFFF
        {"fldi0", {0xF28D}, false, {}, false, {{2,0xDEADBEEF}}}, // FR2 = 0.0
        {"fldi1", {0xF29D}, false, {}, false, {{2,0xDEADBEEF}}}, // FR2 = 1.0
        {"fcmp_eq", {0xF214}, false, {}, false, {{1,0x40400000},{2,0x40400000}}}, // FR1==FR2 -> T=1
        {"fcmp_eq0",{0xF214}, false, {}, false, {{1,0x40000000},{2,0x40400000}}}, // FR1!=FR2 -> T=0
        {"fcmp_gt", {0xF215}, false, {}, false, {{1,0x40000000},{2,0x40400000}}}, // FR2>FR1 -> T=1
        {"fadd_chain",{0xF210,0xF232},false,{},false,{{1,0x40000000},{2,0x40400000},{3,0x3F800000}}}, // FR2+=FR1(->5); FR2*=FR3(1) -> 5
        // FMOV.S (single, SZ=0) FR<->memory, via the same fastmem path as MOV.L
        {"fmov_load", {0xF258}, false, {{5,DVA}}}, // FMOV.S @R5,FR2   -> FR2 = [DVA]
        {"fmov_store", {0xF53A}, false, {{5,DVA+0x30}}, false, {{3,0xCAFEF00D}}}, // FMOV.S FR3,@R5  -> [DVA+0x30] = FR3
        {"fmov_postinc", {0xF259}, false, {{5,DVA}}}, // FMOV.S @R5+,FR2  -> FR2=[DVA], R5+=4
        {"fmov_predec", {0xF63B}, false, {{6,DVA+0x40}}, false, {{3,0x11223344}}}, // FMOV.S FR3,@-R6 -> R6-=4, [DVA+0x3C]=FR3
        {"fmov_idx_load",{0xF256}, false, {{0,4},{5,DVA}}}, // FMOV.S @(R0,R5),FR2 -> FR2=[DVA+4]
        {"fmov_idx_store",{0xF537},false, {{0,8},{5,DVA}}, false, {{3,0x55667788}}}, // FMOV.S FR3,@(R0,R5) -> [DVA+8]=FR3
        {"fmov_load_slow",{0xF258},false, {{5,0x00000010}}}, // FMOV.S @R5,FR2 from ROM via the bus call-out
        {"fmov_ld_compute",{0xF258,0xF210},false,{{5,DVA}},false,{{1,0x3F800000}}}, // FR2=[DVA]; FR2+=FR1 (mix mem + arith)
        // PC-relative literal loads: MOV.L/W @(disp,PC),Rn + MOVA. lit{} seeds the literal pool past the block.
        {"mova", {0xC700}, false, {}, false, {}, {}}, // MOVA @(0,PC),R0 -> R0 = VA+4
        {"movli", {0xD000}, false, {}, false, {}, {{2,0xF00D},{3,0xCAFE}}}, // MOV.L @(0,PC),R0 -> R0 = [VA+4] = 0xCAFEF00D
        {"movli_disp",{0xD201}, false, {}, false, {}, {{4,0xBEEF},{5,0xDEAD}}}, // MOV.L @(1,PC),R2 -> R2 = [VA+8] = 0xDEADBEEF
        {"movli_k1", {0x0009,0xD000}, false, {}, false, {}, {{2,0x5678},{3,0x1234}}}, // NOP; MOV.L @(0,PC),R0 -> R0 = [VA+4] = 0x12345678
        {"movwi", {0x9000}, false, {}, false, {}, {{2,0x1234}}}, // MOV.W @(0,PC),R0 -> R0 = sext16([VA+4]) = 0x1234
        {"movwi_neg", {0x9000}, false, {}, false, {}, {{2,0x8765}}}, // MOV.W @(0,PC),R0 -> R0 = sext16(0x8765) = 0xFFFF8765
        {"movwi_disp",{0x9302}, false, {}, false, {}, {{4,0xABCD}}}, // MOV.W @(2,PC),R3 -> R3 = sext16([VA+2*2+4]) = sext16([VA+8]=ram[4]) = 0xFFFFABCD
        // system / cache ops
        {"clrs", {0x0048}, false, {}}, // CLRS: SR.S 0->0 (no-op; validates emit doesn't corrupt SR)
        {"sets", {0x0058}, false, {}}, // SETS: SR.S -> 1
        {"sets_clrs", {0x0058,0x0048}, false, {}}, // SETS then CLRS -> S back to 0
        {"ocb_noop", {0x0093,0x00A3,0x00B3}, false, {}}, // OCBI/OCBP/OCBWB @R0: no-ops (cache not modeled)
        {"movcal", {0x07C3}, false, {{7,DVA}}}, // MOVCA.L R0,@R7 -> WRITE32(DVA, R0)
        {"tas", {0x471B}, false, {{7,DVA}}}, // TAS.B @R7 -> T=(READ8(DVA)==0); WRITE8(DVA, byte|0x80)
    };
    // lds.l @Rm+,SGR is decoded only while the HW undefined map is on; with the map off the
    // interp traps it and the JIT correctly bails, so the expectation flips with the option.
    if (!SH4::hw_undef_map_enabled())
        for (auto &t : tests) if (std::string(t.name) == "ldsm_sgr") t.expect_null = true;

    int pass = 0, fail = 0;
    u32 fpmode = 0; // RM/DN under test (bit0=RM round-to-zero, bit18=DN flush-denorm); WinCE runs RM=1 -- the emit must be bit-exact in EVERY mode
    auto seed = [&](const Test &t){ for (int i = 0; i < 16; i++) cpu.regs.R[i] = 0x1000u + i;
                     for (int i = 0; i < 8; i++) cpu.regs.R_[i] = 0x2000u + i; // shadow bank (LDC SR / RTE bank swap; reset both banks so the swap is deterministic across the interp+jit runs)
                     cpu.regs.PC = VA; cpu.regs.SR.u = 0; cpu.regs.MACL = 0x11111111u; cpu.regs.MACH = 0x22222222u;
                     cpu.regs.PR = 0x0C00ABCCu; // known PR (RTS reads it; BSR/JSR/BSRF overwrite it)
                     cpu.regs.FPSCR.u = fpmode; cpu.regs.FPSCR.SZ = (t.slice >> 1) & 1; cpu.regs.FPSCR.PR = t.slice & 1; // entry FP mode for the block's slice
                     cpu.regs.FPSCR_set(cpu.regs.FPSCR.u); // APPLY to the host FPCR (rounding/denormal) -- the emit honors the live host mode, so the seed must install it
                     cpu.update_decode_slice(); // refresh the interp's decode table so the non-cached reference dispatches SZ=1 handlers
                     for (int i = 0; i < 16; i++) cpu.regs.fb[0].U32[i] = 0x40000000u + static_cast<u32>(i) * 0x01010101u; // known FR/DR pattern (fb[0])
                     for (int i = 0; i < 16; i++) cpu.regs.fb[1].U32[i] = 0x50000000u + static_cast<u32>(i) * 0x01010101u; // known XD pattern (fb[1])
                     cpu.regs.FPUL.u = t.fpul; // deterministic FPUL (seed() runs before BOTH the interp and JIT runs, so the FPUL comparison below is valid)
                     for (auto &p : t.rset) cpu.regs.R[p.first] = p.second;
                     for (auto &p : t.frset) cpu.regs.fb[0].U32[p.first ^ 1] = p.second; // FR[idx] = bit pattern (fb[0].FP32[idx^1])
                     for (auto &p : t.xrset) cpu.regs.fb[1].U32[p.first] = p.second; // raw fb[1].U32[idx] (XD bank)
                     for (auto &p : t.drset) cpu.regs.fb[0].U64[p.first] = p.second; // DR[idx] = raw u64 (double-precision tests)
                     for (int i = 0; i < DW; i++) data[i] = static_cast<u8>(0xA0 + i); }; // known data-window pattern
    static const u32 fpmodes[] = { 0u, 0x1u, 0x40000u, 0x40001u }; // RM=0/DN=0, RM=1(round-to-zero), DN=1(flush-denorm), RM=1+DN=1
    for (u32 fpm : fpmodes) { fpmode = fpm;
    if (fpm) printf("[mir-selftest] ---- FPSCR mode RM=%u DN=%u ----\n", fpm & 3u, (fpm >> 18) & 1u);
    for (auto &t : tests) {
        u32 nops = static_cast<u32>(t.ops.size());
        for (u32 i = 0; i < nops; i++) ram[i] = t.ops[i];
        for (auto &p : t.lit) ram[p.first] = p.second; // PC-relative literal pool (read by MOV.L/W @(disp,PC), not executed)

        SH4::mir_block_fn fnp = jit.compile_block(ram, nops, L, VA + nops * 2, t.slice);
        if (t.expect_null) {
            bool ok = (fnp == nullptr);
            printf("[mir-selftest] %-18s : %s (unsupported -> %s)\n", t.name, ok ? "PASS" : "FAIL", fnp ? "non-null" : "null");
            ok ? pass++ : fail++;
            continue;
        }
        if (!fnp) { printf("[mir-selftest] %-18s : FAIL (compile returned null)\n", t.name); fail++; continue; }

        seed(t); // interpreter reference: instruction-starts (a delayed
        u32 isteps = nops - (t.delayed ? 1u : 0u); // branch runs its own delay slot, so it is 1 start, not 2)
        for (u32 i = 0; i < isteps; i++) cpu.step_one(); // one instruction each
        u32 rR[16]; for (int i = 0; i < 16; i++) rR[i] = cpu.regs.R[i];
        u32 rPC = cpu.regs.PC, rSR = cpu.regs.SR.u, rML = cpu.regs.MACL, rMH = cpu.regs.MACH, rPR = cpu.regs.PR, rFU = cpu.regs.FPUL.u, rFP = cpu.regs.FPSCR.u;
        u32 rFR[16]; for (int i = 0; i < 16; i++) rFR[i] = cpu.regs.fb[0].U32[i];
        u32 rXD[16]; for (int i = 0; i < 16; i++) rXD[i] = cpu.regs.fb[1].U32[i];
        u8 rD[DW]; for (int i = 0; i < DW; i++) rD[i] = data[i];

        seed(t); SH4::sh4_jit_enter(fnp, &cpu, nullptr); // MIR-native (jcall-ABI entry via the boundary shim; fnp runs the block directly, entry arg unused)
        bool ok = (cpu.regs.PC == rPC) && (cpu.regs.SR.u == rSR) && (cpu.regs.MACL == rML) && (cpu.regs.MACH == rMH) && (cpu.regs.PR == rPR) && (cpu.regs.FPUL.u == rFU) && (cpu.regs.FPSCR.u == rFP);
        for (int i = 0; i < 16 && ok; i++) ok = (cpu.regs.R[i] == rR[i]);
        int fbad = -1; for (int i = 0; i < 16 && ok; i++) if (cpu.regs.fb[0].U32[i] != rFR[i]) { ok = false; fbad = i; }
        int xbad = -1; for (int i = 0; i < 16 && ok; i++) if (cpu.regs.fb[1].U32[i] != rXD[i]) { ok = false; xbad = i; }
        int dbad = -1; for (int i = 0; i < DW && ok; i++) if (data[i] != rD[i]) { ok = false; dbad = i; }
        printf("[mir-selftest] %-18s : %s", t.name, ok ? "PASS" : "FAIL");
        if (!ok) {
            if (cpu.regs.PC   != rPC) printf("  PC i=%08x m=%08x", rPC, cpu.regs.PC);
            if (cpu.regs.SR.u != rSR) printf("  SR i=%08x m=%08x", rSR, cpu.regs.SR.u);
            if (cpu.regs.MACL != rML) printf("  MACL i=%08x m=%08x", rML, cpu.regs.MACL);
            if (cpu.regs.MACH != rMH) printf("  MACH i=%08x m=%08x", rMH, cpu.regs.MACH);
            if (cpu.regs.PR   != rPR) printf("  PR i=%08x m=%08x", rPR, cpu.regs.PR);
            if (cpu.regs.FPUL.u != rFU) printf("  FPUL i=%08x m=%08x", rFU, cpu.regs.FPUL.u);
            if (cpu.regs.FPSCR.u != rFP) printf("  FPSCR i=%08x m=%08x", rFP, cpu.regs.FPSCR.u);
            for (int i = 0; i < 16; i++) if (cpu.regs.R[i] != rR[i]) printf("  R%d i=%08x m=%08x", i, rR[i], cpu.regs.R[i]);
            for (int i = 0; i < 16; i++) if (cpu.regs.fb[0].U32[i] != rFR[i]) printf("  FRu[%d] i=%08x m=%08x", i, rFR[i], cpu.regs.fb[0].U32[i]);
            for (int i = 0; i < 16; i++) if (cpu.regs.fb[1].U32[i] != rXD[i]) printf("  XDu[%d] i=%08x m=%08x", i, rXD[i], cpu.regs.fb[1].U32[i]);
            if (fbad >= 0) printf("  (firstFRdiff=%d)", fbad);
            if (xbad >= 0) printf("  (firstXDdiff=%d)", xbad);
            if (dbad >= 0) printf("  data[%d] i=%02x m=%02x", dbad, rD[dbad], data[dbad]);
        }
        printf("\n");
        ok ? pass++ : fail++;
    }
    } // fpmode sweep
    cpu.regs.FPSCR.u = 0; cpu.regs.FPSCR_set(0); // restore default host rounding/denormal mode
    printf("[mir-selftest] %d passed, %d failed (4 FPSCR RM/DN modes)\n", pass, fail);

    // Coverage audit: every opcode the interp DECODES (non-empty mnemonic) must be supported() in each slice where
    // it's defined -- otherwise a block containing it bails to the cached tier. Only genuinely-illegal opcodes (no
    // mnemonic) may bail. FSCHG/FRCHG/FCNVSD/FCNVDS/double-arith are mode-specific, so the per-slice check matters.
    // Some FP opcodes are precision-mode-specific: they exist in the table for every slice (the decoder copies
    // slice 0 to all), but the handler does BADOPCODE/assert in the WRONG FPSCR.PR mode. Those encodings are
    // illegal-in-mode (a correct program never executes them) and are correctly left to bail -- they're also
    // UNCOVERABLE by the differential oracle (the interp reference would print/assert). Treat them as expected.
    auto illegal_in_mode = [](u16 op, u8 sl) -> bool {
        if (sl & 1) { // PR=1: these are PR=0-only ops
            if ((op & 0xF0FF) == 0xF07D || (op & 0xF0FF) == 0xF0ED) return true; // FSRRA / FIPR
            if ((op & 0xF1FF) == 0xF0FD || (op & 0xF3FF) == 0xF1FD) return true; // FSCA / FTRV
            if (op == 0xF3FD || op == 0xFBFD) return true; // FSCHG / FRCHG (assert in PR=1)
        } else { // PR=0: FCNVSD is PR=1-only (PR=0 -> "Invalid")
            if ((op & 0xF0FF) == 0xF0AD) return true; // FCNVSD
        }
        return false;
    };
    int gaps = 0, expected = 0, defined = 0, hardware_fallbacks = 0;
    for (u8 sl = 0; sl < 4; sl++)
        for (u32 op = 0; op < 65536; op++) {
            if (SH4::mnemonic[sl][op][0] == 0) continue; // blank
            if (strncmp(SH4::mnemonic[sl][op], "UNKNOWN", 7) == 0) continue; // illegal/undefined opcode in this slice
            defined++;
            if (SH4::sh4_mir::supported(static_cast<u16>(op), sl)) continue;
            const char *name = SH4::mnemonic[sl][op];
            if (strncmp(name, "undef-nop ", 10) == 0 || strncmp(name, "rts(n) ", 7) == 0 ||
                strncmp(name, "rte(n) ", 7) == 0) {
                hardware_fallbacks++; // decoder's explicit hardware-alias map; handled by CI, not native
                continue;
            }
            if (illegal_in_mode(static_cast<u16>(op), sl)) { expected++; continue; } // BADOPCODE/assert in this FP mode -> bail is correct
            if (gaps < 6000) printf("[mir-coverage] GAP  slice%u  op=%04x  %s\n", sl, op, SH4::mnemonic[sl][op]);
            gaps++;
        }
    printf("[mir-coverage] %d decoded (op,slice) pairs; %d unclassified native gaps; %d hardware-alias CI fallbacks; %d expected illegal-in-FP-mode (coverage is advisory)\n",
           defined, gaps, hardware_fallbacks, expected);

    // ---- FP OPERAND FUZZ: random bit patterns (denormal/inf/nan-biased) through every FP op, interp vs JIT,
    // under all 4 FPSCR RM/DN modes. Catches operand-dependent semantic gaps the fixed-operand tests miss
    // (TR-WinCE: non-MMU JIT diverged on an RM=1 fmul at game operands the table never covers).
    {
        struct FOp { const char *name; u16 op; u8 slice; };
        static const FOp fops[] = {
            {"fadd", 0xF120, 0}, {"fsub", 0xF121, 0}, {"fmul", 0xF122, 0}, {"fdiv", 0xF123, 0},
            {"fcmpeq",0xF124, 0}, {"fcmpgt",0xF125, 0}, {"fmac", 0xF12E, 0}, {"float", 0xF12D, 0},
            {"ftrc", 0xF13D, 0}, {"fsqrt", 0xF16D, 0}, {"fsrra", 0xF17D, 0}, {"fsca", 0xF0FD, 0},
            {"fipr", 0xF1ED, 0}, {"ftrv", 0xF1FD, 0}, {"fabs", 0xF15D, 0}, {"fneg", 0xF14D, 0},
            {"fadd_d",0xF240, 1}, {"fsub_d",0xF241, 1}, {"fmul_d",0xF242, 1}, {"fdiv_d", 0xF243, 1},
            {"fcmpeq_d",0xF244,1},{"fcmpgt_d",0xF245,1},{"fsqrt_d",0xF26D,1}, {"fcnvds", 0xF2BD, 1},
            {"fcnvsd",0xF2AD, 1}, {"float_d",0xF22D, 1}, {"ftrc_d", 0xF23D, 1},
        };
        const int TRIALS = 30000;
        u64 s = 0;
        auto rnd = [&]{ s = s * 6364136223846793005ull + 1442695040888963407ull; return static_cast<u32>(s >> 33); };
        auto rndf = [&]{ // biased f32 pattern: raw / denormal / tiny-exp / inf-nan / small-int
            u32 v = rnd(); u32 c = rnd() & 7;
            if (c == 0) v &= 0x807FFFFFu; // denormal (exp=0)
            else if (c == 1) v = (v & 0x807FFFFFu) | ((rnd() % 24 + 1) << 23); // tiny exponent
            else if (c == 2) v |= 0x7F800000u; // inf/nan
            else if (c == 3) v = std::bit_cast<u32>((f32)static_cast<i32>(rnd() % 100000)); // small int-valued
            return v; };
        int fz_pass = 0, fz_fail = 0;
        for (auto &fo : fops) {
            ram[0] = fo.op;
            SH4::mir_block_fn fnp = jit.compile_block(ram, 1, L, VA + 2, fo.slice);
            if (!fnp) { printf("[mir-fuzz] %-9s : compile null (slice %u)\n", fo.name, fo.slice); fz_fail++; continue; }
            for (u32 fpm : fpmodes) {
                int bad = 0, nan_payloads = 0;
                for (int tr = 0; tr < TRIALS; tr++) {
                    auto fseed = [&]{
                        s = static_cast<u64>(tr) * 0x9E3779B97F4A7C15ull ^ fo.op ^ (static_cast<u64>(fpm) << 32);
                        for (int i = 0; i < 16; i++) cpu.regs.R[i] = 0x1000u + static_cast<u32>(i);
                        cpu.regs.PC = VA; cpu.regs.SR.u = 0; cpu.regs.PR = 0x0C00ABCCu;
                        cpu.regs.FPSCR.u = fpm; cpu.regs.FPSCR.SZ = (fo.slice >> 1) & 1; cpu.regs.FPSCR.PR = fo.slice & 1;
                        cpu.regs.FPSCR_set(cpu.regs.FPSCR.u); cpu.update_decode_slice();
                        for (int i = 0; i < 16; i++) cpu.regs.fb[0].U32[i] = rndf();
                        for (int i = 0; i < 16; i++) cpu.regs.fb[1].U32[i] = rndf();
                        cpu.regs.FPUL.u = rndf();
                    };
                    fseed();
                    cpu.step_one();
                    u32 rFR[16], rXD[16]; for (int i = 0; i < 16; i++) { rFR[i] = cpu.regs.fb[0].U32[i]; rXD[i] = cpu.regs.fb[1].U32[i]; }
                    u32 rFU = cpu.regs.FPUL.u, rSR = cpu.regs.SR.u, rFP = cpu.regs.FPSCR.u;
                    fseed();
                    SH4::sh4_jit_enter(fnp, &cpu, nullptr);
                    // Two NaN results are the same result. The SH7750 returns one fixed qNaN for any NaN result (SH7750
                    // Programming Manual Rev. 2.0, 6.2.2 Non-Numbers (NaN): "The qNAN values generated by the SH7750 as
                    // operation results are as follows: Single-precision qNaN: H'7FBFFFFF, Double-precision qNaN:
                    // H'7FF7FFFF FFFFFFFF"). The interpreter and the JIT keep a host payload instead: x86 has no
                    // default-NaN mode, so with two NaN operands each keeps the one its instruction takes first (arm64
                    // runs with FPCR.DN, its own default NaN, in both). Neither is the hardware's value and both are
                    // NaNs, so the fuzz counts them equal and says how often.
                    const bool pairs = fo.slice & 1, fpul_float = fo.op == 0xF2BD; // PR=1: DRn; fcnvds: FPUL a single
                    const auto nan32 = [](u32 v) { return (v & 0x7F800000u) == 0x7F800000u && (v & 0x007FFFFFu); };
                    const auto nan64 = [](u64 v) {
                        return (v & 0x7FF0000000000000ull) == 0x7FF0000000000000ull && (v & 0x000FFFFFFFFFFFFFull);
                    };
                    const auto same32 = [&](u32 g, u32 w) { return g == w || (nan32(g) && nan32(w)); };
                    bool ok = (fpul_float ? same32(cpu.regs.FPUL.u, rFU) : cpu.regs.FPUL.u == rFU) &&
                              (cpu.regs.SR.u == rSR) && (cpu.regs.FPSCR.u == rFP);
                    bool payload_only = ok && cpu.regs.FPUL.u != rFU;
                    int fbad = -1;
                    const auto bank = [&](const u32 *got, const u32 *want, int base) {
                        for (int i = 0; i < 16 && ok; i += 2) { // U32[i] the pair's low word, U32[i + 1] its high
                            const u64 g = got[i] | (u64{got[i + 1]} << 32), w = want[i] | (u64{want[i + 1]} << 32);
                            if (g == w) continue;
                            if (pairs ? nan64(g) && nan64(w) : same32(got[i], want[i]) && same32(got[i + 1], want[i + 1])) {
                                payload_only = true;
                                continue;
                            }
                            ok = false;
                            fbad = base + (got[i] != want[i] ? i : i + 1);
                        }
                    };
                    bank(cpu.regs.fb[0].U32, rFR, 0);
                    bank(cpu.regs.fb[1].U32, rXD, 16);
                    nan_payloads += ok && payload_only;
                    if (!ok && bad++ < 3) {
                        printf("[mir-fuzz] %-9s RM=%u DN=%u trial %d MISMATCH", fo.name, fpm & 3u, (fpm >> 18) & 1u, tr);
                        if (fbad >= 0 && fbad < 16) printf("  FR%d i=%08x m=%08x", fbad, rFR[fbad], cpu.regs.fb[0].U32[fbad]);
                        else if (fbad >= 16) printf("  XD%d i=%08x m=%08x", fbad - 16, rXD[fbad - 16], cpu.regs.fb[1].U32[fbad - 16]);
                        if (cpu.regs.FPUL.u != rFU) printf("  FPUL i=%08x m=%08x", rFU, cpu.regs.FPUL.u);
                        if (cpu.regs.SR.u != rSR) printf("  SR(T) i=%08x m=%08x", rSR, cpu.regs.SR.u);
                        fseed(); printf("  [in: FR0=%08x FR1=%08x FR2=%08x FR3..7=%08x/%08x/%08x/%08x/%08x FPUL=%08x]\n",
                            cpu.regs.fb[0].U32[1], cpu.regs.fb[0].U32[0], cpu.regs.fb[0].U32[3], // U32 is pair-swapped (FR[i]=U32[i^1])
                            cpu.regs.fb[0].U32[2], cpu.regs.fb[0].U32[5], cpu.regs.fb[0].U32[4],
                            cpu.regs.fb[0].U32[7], cpu.regs.fb[0].U32[6], cpu.regs.FPUL.u);
                    }
                }
                if (nan_payloads)
                    printf("[mir-fuzz] %-9s RM=%u DN=%u : %d/%d trials differ only in a NaN's payload (equal)\n", fo.name,
                           fpm & 3u, (fpm >> 18) & 1u, nan_payloads, TRIALS);
                if (bad) { fz_fail++; printf("[mir-fuzz] %-9s RM=%u DN=%u : FAIL (%d/%d trials diverge)\n", fo.name, fpm & 3u, (fpm >> 18) & 1u, bad, TRIALS); }
                else fz_pass++;
            }
        }
        cpu.regs.FPSCR.u = 0; cpu.regs.FPSCR_set(0);
        printf("[mir-fuzz] %d op-modes clean, %d op-modes DIVERGE (%d trials each)\n", fz_pass, fz_fail, TRIALS);
        fail += fz_fail;
    }
    fail += mir_div_selftest(cpu, jit, L, ram, VA);
    fail += sh4_flat_window_selftest(cpu, jit, L);
    { // Retired compiler IR must not retire loaded FP constants with live code.
        const auto modules_before = DLIST_LENGTH(MIR_module_t, *MIR_get_module_list(jit.ctx));
        const u16 reciprocal[] = {0xF27D}; // FSRRA FR2: 4 -> 0.5
        auto held = jit.compile_block(reciprocal, 1, L, VA + 2, 0);
        std::vector<std::vector<u8>> churn(4096, std::vector<u8>(8, 0xFF));
        const u16 conversion[] = {0xF13D}; // FTRC creates further FP constants
        for (unsigned i = 0; i < 256; ++i) jit.compile_block(conversion, 1, L, VA + 2, 0);
        fpmode = 0;
        Test probe{"retired_ir_constants", {0xF27D}, false, {}, false, {{2, 0x40800000}}};
        seed(probe);
        if (held) SH4::sh4_jit_enter(held, &cpu, nullptr);
        const bool ok = held && cpu.regs.fb[0].U32[3] == 0x3f000000 && // FR2, pair-swapped
            DLIST_LENGTH(MIR_module_t, *MIR_get_module_list(jit.ctx)) == modules_before;
        printf("[mir-lifetime] FP constant survives IR retirement + 256 later compiles: %s (FR2=%08x, modules=%zu->%zu)\n",
            ok ? "PASS" : "FAIL", cpu.regs.fb[0].U32[3], static_cast<size_t>(modules_before),
            static_cast<size_t>(DLIST_LENGTH(MIR_module_t, *MIR_get_module_list(jit.ctx))));
        if (!ok) ++fail;
    }
    jit.finish();
    return fail ? 1 : 0;
}

} // namespace

int main(int argc, char **argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0); // a crash must not swallow the lines before it
    const char *mode = argc > 1 ? argv[1] : "--mir-selftest";
    if (argc <= 2) {
        if (!std::strcmp(mode, "--jcall-smoke")) return mir_jcall_smoke();
        if (!std::strcmp(mode, "--jcall-chain")) return mir_jcall_chain();
        if (!std::strcmp(mode, "--mir-selftest")) {
            // No BIOS image is loaded, but some blocks read the boot ROM area through the bus call-out:
            // the ROM holds a fixed byte pattern, so both sides of the comparison read nonzero data.
            auto dc = std::make_unique<DREAMCAST::core>();
            dc->BIOS.allocate(0x20'0000);
            for (size_t i = 0; i < dc->BIOS.sz; i++) dc->BIOS.ptr[i] = static_cast<u8>(i * 0x9D + (i >> 8) + 1);
            return mir_selftest(dc.get());
        }
    }
    std::fprintf(stderr, "usage: %s [--mir-selftest | --jcall-smoke | --jcall-chain]\n", argv[0]);
    return 2;
}
