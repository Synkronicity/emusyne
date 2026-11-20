// mir2asm -- read a MIR text module (a jitir_<pc>.mir dumped by the SH4 JIT profiler, with the SH4
// opcodes listed in a header comment) and run MIR-gen on it with debug output, so you see the host
// codegen (register allocation + final instructions) for that block. Per-host: build it for x86-64 on
// the Windows box and for aarch64 on the Mac, run each on ITS OWN dumped .mir, and diff the two outputs
// to compare what each backend does per SH4 op.
//
// Why per-host (not "dump once, gen twice"): the block pins gcpu/gret/gnext to host registers and the
// jcall/jret block-chaining ABI *depends* on those pins, so they can't be stripped to make the IR
// ISA-neutral (MIR also validates hard-reg names per target on scan). Each host dumps its own IR with
// its own valid pins; this tool only (a) strips CR (Windows CRLF crashes MIR_scan_string) and
// (b) renames the module (the dump gives module and func the same name, which crashes the scanner).
//
// Build (x86, from repo root):
//   llvm-mingw/bin/x86_64-w64-mingw32-clang tools/mir2asm/mir2asm.c \
//       -I emusyne-lib/src/vendor/mir <build>/emusyne-lib/libemusyne-mir.a -O2 -o mir2asm
// Build (arm64/macOS): clang tools/mir2asm/mir2asm.c -I emusyne-lib/src/vendor/mir <build>/libemusyne-mir.a -O2 -o mir2asm
//
// Run:  ./mir2asm jitir_8c2247f8.mir  [debug_level=1..2]   (1 = terser; -1 = just print the preprocessed IR)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "mir.h"
#include "mir-gen.h"

// Preprocess the dumped MIR text so MIR_scan_string accepts it: strip CR (done in main) and rename the
// module so its name differs from the block func's (the dump reuses the same name -> scanner crash).
// Host-register pins are kept intact (jcall/jret need them). Returns a malloc'd string.
static char *strip_pins(const char *in) {
    size_t n = strlen(in);
    char *out = (char *)malloc(n + 64), *o = out;
    const char *p = in;
    int modcount = 0;
    while (*p) {
        const char *eol = strchr(p, '\n'); if (!eol) eol = p + strlen(p);
        const char *s = p; while (s < eol && (*s == ' ' || *s == '\t')) s++;
        const char *colon = 0; for (const char *q = s; q < eol; q++) if (*q == ':') { colon = q; break; }
        const char *ac = 0; if (colon) { ac = colon + 1; while (ac < eol && (*ac == ' ' || *ac == '\t')) ac++; }
        if (colon && eol - ac >= 6 && strncmp(ac, "module", 6) == 0) {
            // "<ident>: module" -> "jitmodN: module". The module and the block func share a name in the
            // dump, and MIR_scan_string crashes when the module name CONTAINS a func name as a substring.
            // Nothing references a module by name, so replace it with an unrelated token entirely.
            for (const char *q = p; q < s; q++) *o++ = *q; // leading whitespace
            o += sprintf(o, "jitmod%d", modcount++);
            for (const char *q = colon; q < eol; q++) *o++ = *q; // ": module"
        } else {
            // Copy verbatim, pins included. The gret/gnext global pins are integral to jcall/jret block
            // chaining, so we can NOT strip them (that breaks the tail-call ABI). Instead each host dumps
            // its own IR with its own valid pins (rbx/r12/r13 on x86, r19/r20/r21 on arm64) and runs the
            // tool locally; you diff the two hosts' asm.
            for (const char *q = p; q < eol; q++) *o++ = *q;
        }
        if (*eol == '\n') { *o++ = '\n'; p = eol + 1; } else p = eol;
    }
    *o = 0;
    return out;
}

int main(int argc, char **argv) {
    if (argc < 2) { fprintf(stderr, "usage: %s <file.mir> [debug_level=2]\n", argv[0]); return 1; }
    int dbg = argc >= 3 ? atoi(argv[2]) : 2;
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("open"); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc(sz + 1); if (fread(buf, 1, sz, f) != (size_t)sz) { /* best effort */ } buf[sz] = 0; fclose(f);
    { char *w = buf; for (char *r = buf; *r; r++) if (*r != '\r') *w++ = *r; *w = 0; } // strip CR (CRLF -> LF)
    char *ir = strip_pins(buf);
    if (dbg < 0) { fputs(ir, stdout); return 0; } // -1: just print the ISA-neutral IR and exit
#define CK(msg) do { fprintf(stderr, "[mir2asm] " msg "\n"); fflush(stderr); } while (0)

    CK("MIR_init");
    MIR_context_t ctx = MIR_init();
    CK("MIR_scan_string");
    MIR_scan_string(ctx, ir);
    CK("load modules");
    for (MIR_module_t m = DLIST_HEAD(MIR_module_t, *MIR_get_module_list(ctx)); m; m = DLIST_NEXT(MIR_module_t, m))
        MIR_load_module(ctx, m);
    CK("MIR_gen_init");
    MIR_gen_init(ctx);
    MIR_gen_set_debug_file(ctx, stdout);
    MIR_gen_set_debug_level(ctx, dbg);
    CK("MIR_link");
    MIR_link(ctx, MIR_set_gen_interface, NULL);
    CK("MIR_gen funcs");
    for (MIR_module_t m = DLIST_HEAD(MIR_module_t, *MIR_get_module_list(ctx)); m; m = DLIST_NEXT(MIR_module_t, m))
        for (MIR_item_t it = DLIST_HEAD(MIR_item_t, m->items); it; it = DLIST_NEXT(MIR_item_t, it))
            if (it->item_type == MIR_func_item) { fprintf(stderr, "[mir2asm] gen %s\n", it->u.func->name); fflush(stderr); MIR_gen(ctx, it); }
    CK("done");
    MIR_finish(ctx);
    return 0;
}
