#include "x64_thunk_abi.h"
.text
.p2align 4
X64_PROC(emusyne_x64_enter)
    X64_PUSH(rbp)
    X64_PUSH(rbx)
    X64_PUSH(rsi)
    X64_PUSH(rdi)
    X64_PUSH(r12)
    X64_PUSH(r13)
    X64_PUSH(r14)
    X64_PUSH(r15)
    X64_ALLOC(584)
    // 0..31: Win64 shadow space
    fxsave64 64(%rsp)
    X64_SAVEXMM(xmm6, 320)
    X64_SAVEXMM(xmm7, 336)
    X64_SAVEXMM(xmm8, 352)
    X64_SAVEXMM(xmm9, 368)
    X64_SAVEXMM(xmm10, 384)
    X64_SAVEXMM(xmm11, 400)
    X64_SAVEXMM(xmm12, 416)
    X64_SAVEXMM(xmm13, 432)
    X64_SAVEXMM(xmm14, 448)
    X64_SAVEXMM(xmm15, 464)
    X64_ENDPROLOGUE
    movq X64_ARG0, 32(%rsp)
    movq X64_ARG1, 40(%rsp)
    movq X64_ARG0, %r11
    fxrstor64 64(%r11)
    movq 48(%r11), %r15
    movq X64_ARG1, %r14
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
    callq *%r14
    pushfq
    popq %r11
    movq 32(%rsp), %r10
    movl %eax, 0(%r10)
    movl %ecx, 4(%r10)
    movl %edx, 8(%r10)
    movl %ebx, 12(%r10)
    movl %r12d, 16(%r10)
    movl %ebp, 20(%r10)
    movl %esi, 24(%r10)
    movl %edi, 28(%r10)
    movq %r13, 40(%r10)
    andl $0xCD5, %r11d
    andl $-3286, 32(%r10)
    orl %r11d, 32(%r10)
    fxsave64 64(%r10)
    cld
    fxrstor64 64(%rsp)
    addq $584, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rdi
    popq %rsi
    popq %rbx
    popq %rbp
    retq
X64_ENDPROC(emusyne_x64_enter)
X64_FILE_END
