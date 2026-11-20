.text
.p2align 4
.globl whp_capture_unwind_context
whp_capture_unwind_context:
    movq %rax, 0(%rcx)
    movq %rcx, 8(%rcx)
    movq %rdx, 16(%rcx)
    movq %rbx, 24(%rcx)
    leaq 8(%rsp), %rax
    movq %rax, 32(%rcx)
    movq %rbp, 40(%rcx)
    movq %rsi, 48(%rcx)
    movq %rdi, 56(%rcx)
    movq %r8, 64(%rcx)
    movq %r9, 72(%rcx)
    movq %r10, 80(%rcx)
    movq %r11, 88(%rcx)
    movq %r12, 96(%rcx)
    movq %r13, 104(%rcx)
    movq %r14, 112(%rcx)
    movq %r15, 120(%rcx)
    movq (%rsp), %rax
    movq %rax, 128(%rcx)
    retq
