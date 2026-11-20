#include "x64_thunk_abi.h"
.text
.p2align 4
X64_PROC(emusyne_x64_call_mir)
    movq 48(%rsp), %r11
    movl %eax, 0(%r11)
    movl %ecx, 4(%r11)
    movl %edx, 8(%r11)
    movl %ebx, 12(%r11)
    movl %r12d, 16(%r11)
    movl %ebp, 20(%r11)
    movl %esi, 24(%r11)
    movl %edi, 28(%r11)
    movq %r13, 40(%r11)
    fxsave64 64(%r11)
    pushfq
    popq %r8
    andl $0xCD5, %r8d
    andl $-3286, 32(%r11)
    orl %r8d, 32(%r11)
    X64_ALLOC(64)
    X64_SAVEREG(r14, 40)
    X64_SAVEREG(r15, 48)
    X64_ENDPROLOGUE
    movq %r11, 32(%rsp)
    cld
    fxrstor64 144(%rsp)
    movq %r11, X64_ARG0
    callq *%r10
    movq 32(%rsp), %r11
    movq 40(%rsp), %r14
    movq 48(%rsp), %r15
    fxrstor64 64(%r11)
    movq 40(%r11), %r13
    pushfq
    popq %r8
    andq $-3286, %r8
    movl 32(%r11), %r9d
    andl $0xCD5, %r9d
    orq %r9, %r8
    movl 0(%r11), %eax
    movl 4(%r11), %ecx
    movl 8(%r11), %edx
    movl 12(%r11), %ebx
    movl 16(%r11), %r12d
    movl 20(%r11), %ebp
    movl 24(%r11), %esi
    movl 28(%r11), %edi
    pushq %r8
    popfq
    leaq 64(%rsp), %rsp
    retq
X64_ENDPROC(emusyne_x64_call_mir)
X64_FILE_END
