// 386+ #DE delivers the pre-instruction flags.
asm(R"A64(
.text
.p2align 4

.macro DIV_U name, bits, top, signbit
.globl \name
\name:
    sub sp,sp,#64
    stp x13,x14,[sp]
    stp x16,x30,[sp,#16]
    stp x6,x12,[sp,#48]
    mov w13,w9
    lsl w14,w13,#\bits
    cmp w10,w14
    cset w16,hs
    mov w11,#\bits
    mov w30,#0
L_u_loop_\@:
    ubfx w12,w10,#\bits,#\bits
    cmp w10,w14
    b.hs L_u_sub_\@
    cbz w30,L_u_skip_\@
L_u_sub_\@:
    sub w10,w10,w14
    orr w10,w10,#1
L_u_skip_\@:
    and w30,w10,#\top
    lsr w30,w30,#(2*\bits-1)
    lsl w10,w10,#1
.if \bits == 8
    uxth w10,w10
.endif
    subs w11,w11,#1
    b.ne L_u_loop_\@
    cbnz w16,L_u_fault_\@
    ubfx w12,w10,#\bits,#\bits
    cmp w12,w13
    cset w6,lo
    lsl w6,w6,#28
    orr w6,w6,w6,lsl #1
    cmp w10,w14
    b.hs L_u_final_sub_\@
    cbz w30,L_u_final_skip_\@
L_u_final_sub_\@:
    sub w10,w10,w14
    orr w10,w10,#1
L_u_final_skip_\@:
    ubfx w9,w10,#\bits,#\bits
    ubfx w10,w10,#0,#\bits
    tst w9,#\signbit
    cset w11,ne
    orr w6,w6,w11,lsl #31
    cmp w9,#0
    cset w11,eq
    orr w6,w6,w11,lsl #30
    and w12,w9,#0xff
    orr w12,w12,#0x100
    mov w11,#0
    b L_u_ret_\@
L_u_fault_\@:
    ldp x6,x12,[sp,#48]
    mov w11,#1
L_u_ret_\@:
    ldp x16,x30,[sp,#16]
    ldp x13,x14,[sp]
    add sp,sp,#64
    ret
.endm

.macro DIV_S name, bits, top, signbit, p6
.globl \name
\name:
    sub sp,sp,#64
    stp x13,x14,[sp]
    stp x16,x30,[sp,#16]
    stp x6,x12,[sp,#48]
    ubfx w13,w9,#(\bits-1),#1
    ubfx w14,w10,#(2*\bits-1),#1
    mov w16,w9
    cbz w13,L_s_divpos_\@
    neg w9,w9
    ubfx w9,w9,#0,#\bits
L_s_divpos_\@:
    cbz w14,L_s_axpos_\@
    mvn w10,w10
    ubfx w10,w10,#0,#(2*\bits)
L_s_axpos_\@:
    lsl w11,w9,#\bits
    sub w11,w11,#1
.if \p6 == 1
    eor w12,w14,w13
    mul w12,w12,w9
    lsl w30,w9,#(\bits-1)
    add w30,w30,w12
    add w12,w10,w14
    cmp w12,w30
    cset w30,hs
.else
    lsl w30,w9,#(\bits-1)
    cmp w10,w30
    cset w30,hs
.endif
    str w30,[sp,#40]
    mov w6,#\bits
L_s_loop_\@:
    lsl w10,w10,#1
.if \bits == 8
    uxth w10,w10
.endif
    cmp w10,w11
    b.ls L_s_skip_\@
    sub w10,w10,w11
L_s_skip_\@:
    subs w6,w6,#1
    b.ne L_s_loop_\@
    ubfx w11,w10,#0,#\bits
    ubfx w12,w10,#\bits,#\bits
    mov w10,w12
    cbz w14,L_s_rb_\@
    mvn w10,w10
    ubfx w10,w10,#0,#\bits
L_s_rb_\@:
    mov w6,#0
    tst w10,#\signbit
    cset w30,ne
    orr w6,w6,w30,lsl #31
    cmp w10,#0
    cset w30,eq
    orr w6,w6,w30,lsl #30
    and w30,w10,#0xff
    orr w30,w30,#0x100
    str w30,[sp,#32]
    mov w10,w12
    cbz w13,L_s_rb2_\@
    mvn w10,w10
    ubfx w10,w10,#0,#\bits
L_s_rb2_\@:
    cmp w10,w16
    cset w30,lo
    orr w6,w6,w30,lsl #29
    orr w6,w6,w30,lsl #28
    cbz w14,L_s_rem_plus_\@
    add w12,w12,#1
    ubfx w12,w12,#0,#\bits
L_s_rem_plus_\@:
    cmp w12,w9
    b.ne L_s_rem_normal_\@
    mov w12,#0
    add w11,w11,#1
    ubfx w11,w11,#0,#\bits
    mov w30,#0x100
    str w30,[sp,#32]
    bic w6,w6,#0x80000000
    orr w6,w6,#0x40000000
L_s_rem_normal_\@:
    cbz w14,L_s_rem_sign_done_\@
    neg w12,w12
    ubfx w12,w12,#0,#\bits
L_s_rem_sign_done_\@:
    eor w30,w14,w13
    cbz w30,L_s_quot_sign_done_\@
    neg w11,w11
    ubfx w11,w11,#0,#\bits
.if \p6 == 0
    cmp w11,#\signbit
    b.ne L_s_quot_sign_done_\@
    mov w30,#0
    str w30,[sp,#40]
.endif
L_s_quot_sign_done_\@:
    ldr w30,[sp,#40]
    ldr w9,[sp,#32]
    mov w10,w11
    mov w11,w30
    mov w30,w12
    mov w12,w9
    mov w9,w30
    cbz w11,L_s_ret_\@
    ldp x6,x12,[sp,#48]
L_s_ret_\@:
    ldp x16,x30,[sp,#16]
    ldp x13,x14,[sp]
    add sp,sp,#64
    ret
.endm

)A64"
// The C names: Mach-O's carry a leading underscore, ELF's none.
#if defined(__APPLE__)
#define X86_A64_DIV(form) "DIV_" #form " _"
#else
#define X86_A64_DIV(form) "DIV_" #form " "
#endif
X86_A64_DIV(U) "x86_native_div8u, 8, 0x8000, 0x80\n"
X86_A64_DIV(U) "x86_native_div16u, 16, 0x80000000, 0x8000\n"
X86_A64_DIV(S) "x86_native_div8s_p5, 8, 0x8000, 0x80, 0\n"
X86_A64_DIV(S) "x86_native_div16s_p5, 16, 0x80000000, 0x8000, 0\n"
X86_A64_DIV(S) "x86_native_div8s_p6, 8, 0x8000, 0x80, 1\n"
X86_A64_DIV(S) "x86_native_div16s_p6, 16, 0x80000000, 0x8000, 1\n");
#undef X86_A64_DIV
