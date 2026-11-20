.text
.p2align 4
.globl windows_mir_jret_invoke
.seh_proc windows_mir_jret_invoke
windows_mir_jret_invoke:
    pushq %rbp
    .seh_pushreg %rbp
    pushq %rbx
    .seh_pushreg %rbx
    pushq %rsi
    .seh_pushreg %rsi
    pushq %rdi
    .seh_pushreg %rdi
    pushq %r12
    .seh_pushreg %r12
    pushq %r13
    .seh_pushreg %r13
    pushq %r14
    .seh_pushreg %r14
    pushq %r15
    .seh_pushreg %r15
    subq $40, %rsp
    .seh_stackalloc 40
    .seh_endprologue
    movabsq $0x1122334455667788, %rbp
    movq %rbp, 32(%rsp)
    movq %rdx, %r12
    movq %r8, %r13
    movq %r9, %r14
    leaq 1f(%rip), %rbx
    leaq 2f(%rip), %rsi
    jmpq *%rcx
1:
    movl $1, %eax
    jmp 3f
2:
    movl $2, %eax
3:
    cmpq 32(%rsp), %rbp
    je 4f
    orl $0x100, %eax
4:
    addq $40, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rdi
    popq %rsi
    popq %rbx
    popq %rbp
    retq
.seh_endproc

// A legal Win64 callee may overwrite any of its four argument home slots.
.globl windows_mir_jret_shadow_clobber
windows_mir_jret_shadow_clobber:
    movq $16, 32(%rsp)
    retq
