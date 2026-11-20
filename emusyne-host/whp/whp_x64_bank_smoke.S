.text
.p2align 4
.globl whp_x64_bank_body
.globl whp_x64_bank_fault
.globl whp_x64_bank_body_end
whp_x64_bank_body:
    movl %eax, 0(%r15)
    movl %ecx, 4(%r15)
    movl %edx, 8(%r15)
    movl %ebx, 12(%r15)
    movl %r12d, 16(%r15)
    movl %ebp, 20(%r15)
    movl %esi, 24(%r15)
    movl %edi, 28(%r15)
    movq %rsp, 32(%r15)
    pushfq
    popq %r11
    movq %r11, 40(%r15)
    movq %r13, 48(%r15)
    movq %r14, 56(%r15)
    fxsave64 64(%r15)
    movq 576(%r15), %r8
whp_x64_bank_fault:
    movl (%r8), %r11d
    movl %r11d, 584(%r15)
    adcl $7, %eax
    leal 1(%rcx), %ecx
    leal 2(%rdx), %edx
    leal 3(%rbx), %ebx
    leal 4(%r12), %r12d
    leal 5(%rbp), %ebp
    leal 6(%rsi), %esi
    leal 7(%rdi), %edi
    leaq -11(%r13), %r13
    pxor %xmm0, %xmm0
    fchs
    retq
whp_x64_bank_body_end:

// Independently seed all Windows nonvolatile GPRs around the actual adapter.
.p2align 4
.globl whp_x64_bank_invoke
.seh_proc whp_x64_bank_invoke
whp_x64_bank_invoke:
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
    movq %r8, 32(%rsp)
    movl $0x12340001, %ebp
    movl $0x12340002, %ebx
    movl $0x12340003, %esi
    movl $0x12340004, %edi
    movl $0x12340005, %r12d
    movl $0x12340006, %r13d
    movl $0x12340007, %r14d
    movl $0x12340008, %r15d
    callq emusyne_x64_enter
    movq 32(%rsp), %r8
    movq %rbp, 0(%r8)
    movq %rbx, 8(%r8)
    movq %rsi, 16(%r8)
    movq %rdi, 24(%r8)
    movq %r12, 32(%r8)
    movq %r13, 40(%r8)
    movq %r14, 48(%r8)
    movq %r15, 56(%r8)
    pushfq
    popq %r9
    movq %r9, 64(%r8)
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
