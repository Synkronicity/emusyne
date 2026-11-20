#include "x64_thunk_abi.h"
.text
.p2align 4
X64_PROC(emusyne_x64_enter_integer)
    X64_PUSH(rbp)
    X64_PUSH(rbx)
    X64_PUSH(rsi)
    X64_PUSH(rdi)
    X64_PUSH(r12)
    X64_PUSH(r13)
    X64_PUSH(r14)
    X64_PUSH(r15)
    X64_ALLOC(56)
    // 0..31: Win64 shadow space
    X64_ENDPROLOGUE
    movq X64_ARG0, 32(%rsp)
    movq X64_ARG1, 40(%rsp)
    movq X64_ARG0, %r11
    movq 48(%r11), %r15
    movq 56(%r11), %r14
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
    callq *40(%rsp)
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
    cld
    addq $56, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rdi
    popq %rsi
    popq %rbx
    popq %rbp
    retq
X64_ENDPROC(emusyne_x64_enter_integer)
X64_FILE_END
