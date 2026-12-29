/* SysV x86-64: C calls take RDI and reserve no shadow space; the red zone, 128 bytes below an
   interrupted RSP. HLT halts inside the kernel with the in-kernel local APIC. */
.intel_syntax noprefix
.text

.global kvm_guest_entry
kvm_guest_entry:
    /* RSP is 16-byte aligned, so the CALL leaves the callee the SysV entry alignment. */
    mov rax, cr3
    mov cr3, rax
    mov rax, rdi
    mov rdi, rsi
    call rax
.global kvm_payload_return
kvm_payload_return:
    out 0xE8, al
    ud2

.global kvm_host_call
.type kvm_host_call, @function
kvm_host_call:
    .cfi_startproc
    out 0xE9, al
.global kvm_service_return
kvm_service_return:
    ret
.global kvm_service_return_flush
kvm_service_return_flush:
    mov r11, cr3            /* R11 is SysV volatile */
    mov cr3, r11
    ret
    .cfi_endproc
    .size kvm_host_call, . - kvm_host_call

.global kvm_syscall
kvm_syscall:
    /* LSTAR. SYSCALL from CPL0: RCX = return RIP, R11 = RFLAGS, no stack switch. LEA leaves
       the flags alone. */
    out 0xE0, al
    lea rsp, [rsp - 136]
    mov [rsp], r11
    popfq
    lea rsp, [rsp + 128]
    jmp rcx

.global kvm_unhandled
kvm_unhandled:
    out 0xEA, al
    ud2
.global kvm_unhandled_context
kvm_unhandled_context:
    out 0xEB, al
    ud2

/* The context at RSP, host_memory::x86_64_fault_context: the general registers, the hardware's frame, CR2,
   FXSAVE's state (CR0.TS as found in its software bytes) and, where the CPU has AVX (\avx), the YMM upper halves;
   a CPU without it has no YMM state and takes none of its instructions. */
.macro SAVE_CONTEXT avx
    sub rsp, 928
    mov [rsp+0], rax
    mov [rsp+8], rcx
    mov [rsp+16], rdx
    mov [rsp+24], rbx
    mov [rsp+40], rbp
    mov [rsp+48], rsi
    mov [rsp+56], rdi
    mov [rsp+64], r8
    mov [rsp+72], r9
    mov [rsp+80], r10
    mov [rsp+88], r11
    mov [rsp+96], r12
    mov [rsp+104], r13
    mov [rsp+112], r14
    mov [rsp+120], r15
    mov rax, [rsp+960]
    mov [rsp+32], rax
    mov rax, [rsp+936]
    mov [rsp+128], rax
    mov rax, [rsp+952]
    mov [rsp+136], rax
    mov rax, [rsp+928]
    mov [rsp+144], rax
    mov rax, cr2
    mov [rsp+152], rax
    /* CR0.TS as found goes in FXSAVE's software bytes. */
    mov rax, cr0
    mov [rsp+624], al
    clts
    fxsave64 [rsp+160]
.if \avx
    vextractf128 [rsp+672], ymm0, 1
    vextractf128 [rsp+688], ymm1, 1
    vextractf128 [rsp+704], ymm2, 1
    vextractf128 [rsp+720], ymm3, 1
    vextractf128 [rsp+736], ymm4, 1
    vextractf128 [rsp+752], ymm5, 1
    vextractf128 [rsp+768], ymm6, 1
    vextractf128 [rsp+784], ymm7, 1
    vextractf128 [rsp+800], ymm8, 1
    vextractf128 [rsp+816], ymm9, 1
    vextractf128 [rsp+832], ymm10, 1
    vextractf128 [rsp+848], ymm11, 1
    vextractf128 [rsp+864], ymm12, 1
    vextractf128 [rsp+880], ymm13, 1
    vextractf128 [rsp+896], ymm14, 1
    vextractf128 [rsp+912], ymm15, 1
.endif
.endm

/* C's floating point and direction flag. */
.macro C_STATE avx
    fninit
    ldmxcsr [rip + kvm_c_mxcsr]
.if \avx
    vzeroupper
.endif
    cld
.endm

/* A context's FXSAVE state and YMM upper halves back, from the context at \base. */
.macro RESTORE_VECTORS base, avx
.if \avx
    /* Upper halves all zero, as they nearly always are, are not written but cleared: written, even with zeros, they are in
       use, and SSE code among AVX code then pays for every change between the two (some 70 cycles on AMD's Zen) until the
       next VZEROUPPER. */
    vmovdqa xmm0, [\base+672]
    vpor xmm0, xmm0, [\base+688]
    vpor xmm0, xmm0, [\base+704]
    vpor xmm0, xmm0, [\base+720]
    vpor xmm0, xmm0, [\base+736]
    vpor xmm0, xmm0, [\base+752]
    vpor xmm0, xmm0, [\base+768]
    vpor xmm0, xmm0, [\base+784]
    vpor xmm0, xmm0, [\base+800]
    vpor xmm0, xmm0, [\base+816]
    vpor xmm0, xmm0, [\base+832]
    vpor xmm0, xmm0, [\base+848]
    vpor xmm0, xmm0, [\base+864]
    vpor xmm0, xmm0, [\base+880]
    vpor xmm0, xmm0, [\base+896]
    vpor xmm0, xmm0, [\base+912]
    vptest xmm0, xmm0
    vzeroupper
    fxrstor64 [\base+160]
    jz .Lvectors_back\@
    vinsertf128 ymm0, ymm0, [\base+672], 1
    vinsertf128 ymm1, ymm1, [\base+688], 1
    vinsertf128 ymm2, ymm2, [\base+704], 1
    vinsertf128 ymm3, ymm3, [\base+720], 1
    vinsertf128 ymm4, ymm4, [\base+736], 1
    vinsertf128 ymm5, ymm5, [\base+752], 1
    vinsertf128 ymm6, ymm6, [\base+768], 1
    vinsertf128 ymm7, ymm7, [\base+784], 1
    vinsertf128 ymm8, ymm8, [\base+800], 1
    vinsertf128 ymm9, ymm9, [\base+816], 1
    vinsertf128 ymm10, ymm10, [\base+832], 1
    vinsertf128 ymm11, ymm11, [\base+848], 1
    vinsertf128 ymm12, ymm12, [\base+864], 1
    vinsertf128 ymm13, ymm13, [\base+880], 1
    vinsertf128 ymm14, ymm14, [\base+896], 1
    vinsertf128 ymm15, ymm15, [\base+912], 1
.Lvectors_back\@:
.else
    fxrstor64 [\base+160]
.endif
.endm

/* On a host with AVX-512's state (kvm_extended_state): components 5-7, XSAVEC's compacted form, in the 64-byte
   aligned area 2240 bytes under the context at \base (kvm_fault_context). XSAVEC writes the header's first 16
   bytes; the rest is zeroed for XRSTOR. RAX, RCX and RDX are the context's, saved already or restored later.
   The restore comes after the VEX inserts, which clear bits 511:256 of ZMM0-15. */
.macro SAVE_EXTENDED base
    lea rcx, [\base-2240]
    xor eax, eax
    mov [rcx+528], rax
    mov [rcx+536], rax
    mov [rcx+544], rax
    mov [rcx+552], rax
    mov [rcx+560], rax
    mov [rcx+568], rax
    mov eax, 0xE0
    xor edx, edx
    xsavec64 [rcx]
.endm

.macro RESTORE_EXTENDED base
    lea rcx, [\base-2240]
    mov eax, 0xE0
    xor edx, edx
    xrstor64 [rcx]
.endm

.global kvm_timer_interrupt
kvm_timer_interrupt:
    push -4
    jmp kvm_page_fault
.global kvm_wake_interrupt
kvm_wake_interrupt:
    push -5
    jmp kvm_page_fault

.global kvm_spurious_interrupt
kvm_spurious_interrupt:
    iretq

.global kvm_checkpoint_flush
kvm_checkpoint_flush:
    /* Invalidates the guard pages in kvm_guard_flush (0: none; four, guard_pages), then resumes
       at kvm_checkpoint_return. Every register and flag is kept (JRCXZ sets none); the red zone
       is stepped over. */
    lea rsp, [rsp - 128]
    push rcx
    mov rcx, qword ptr [rip + kvm_guard_flush]
    jrcxz 1f
    invlpg byte ptr [rcx]
1:  mov rcx, qword ptr [rip + kvm_guard_flush + 8]
    jrcxz 2f
    invlpg byte ptr [rcx]
2:  mov rcx, qword ptr [rip + kvm_guard_flush + 16]
    jrcxz 3f
    invlpg byte ptr [rcx]
3:  mov rcx, qword ptr [rip + kvm_guard_flush + 24]
    jrcxz 4f
    invlpg byte ptr [rcx]
4:
    pop rcx
    lea rsp, [rsp + 128]
    jmp qword ptr [rip + kvm_checkpoint_return]
.global kvm_checkpoint_flush_end
kvm_checkpoint_flush_end:

.global kvm_divide_error
kvm_divide_error:
    push -1
    jmp kvm_page_fault

.global kvm_debug_trap
kvm_debug_trap:
    push -3
    jmp kvm_page_fault

.global kvm_x87_error
kvm_x87_error:
    push -6
    jmp kvm_page_fault

.global kvm_device_not_available
kvm_device_not_available:
    /* #NM: real CR0.TS. No error word. */
    push -8
    jmp kvm_page_fault

.global kvm_simd_error
kvm_simd_error:
    push -7
    jmp kvm_page_fault

/* The entries for a CPU without AVX: the same, on to kvm_page_fault_sse. */
.global kvm_timer_interrupt_sse
kvm_timer_interrupt_sse:
    push -4
    jmp kvm_page_fault_sse
.global kvm_wake_interrupt_sse
kvm_wake_interrupt_sse:
    push -5
    jmp kvm_page_fault_sse
.global kvm_divide_error_sse
kvm_divide_error_sse:
    push -1
    jmp kvm_page_fault_sse
.global kvm_debug_trap_sse
kvm_debug_trap_sse:
    push -3
    jmp kvm_page_fault_sse
.global kvm_x87_error_sse
kvm_x87_error_sse:
    push -6
    jmp kvm_page_fault_sse
.global kvm_device_not_available_sse
kvm_device_not_available_sse:
    push -8
    jmp kvm_page_fault_sse
.global kvm_simd_error_sse
kvm_simd_error_sse:
    push -7
    jmp kvm_page_fault_sse
.global kvm_general_protection_sse
kvm_general_protection_sse:
    cmp qword ptr [rsp], 0
    jne kvm_unhandled
    mov qword ptr [rsp], -2
    jmp kvm_page_fault_sse

/* The same entries for a host with AVX-512's state: kvm_runtime.cpp gates these instead. */
.global kvm_timer_interrupt_extended
kvm_timer_interrupt_extended:
    push -4
    jmp kvm_page_fault_extended
.global kvm_wake_interrupt_extended
kvm_wake_interrupt_extended:
    push -5
    jmp kvm_page_fault_extended
.global kvm_divide_error_extended
kvm_divide_error_extended:
    push -1
    jmp kvm_page_fault_extended
.global kvm_debug_trap_extended
kvm_debug_trap_extended:
    push -3
    jmp kvm_page_fault_extended
.global kvm_x87_error_extended
kvm_x87_error_extended:
    push -6
    jmp kvm_page_fault_extended
.global kvm_device_not_available_extended
kvm_device_not_available_extended:
    push -8
    jmp kvm_page_fault_extended
.global kvm_simd_error_extended
kvm_simd_error_extended:
    push -7
    jmp kvm_page_fault_extended
.global kvm_general_protection_extended
kvm_general_protection_extended:
    cmp qword ptr [rsp], 0
    jne kvm_unhandled
    mov qword ptr [rsp], -2
    jmp kvm_page_fault_extended

.global kvm_page_fault
.global kvm_general_protection
kvm_general_protection:
    /* Only #GP(0) can belong to an aligned guest SSE operand. */
    cmp qword ptr [rsp], 0
    jne kvm_unhandled
    mov qword ptr [rsp], -2
    jmp kvm_page_fault

kvm_page_fault:
    /* IST stack is 16-byte aligned before its six-qword hardware frame. */
    SAVE_CONTEXT 1
    C_STATE 1
    mov rdi, rsp
    call kvm_resident_page_fault
    test al, al
    jz kvm_unhandled_context
    cmp qword ptr [rsp+928], -4
    je kvm_resume_in_place
    cmp qword ptr [rsp+928], -5
    je kvm_resume_in_place
    mov rdi, rsp
    jmp kvm_resume_fault_context

/* The same for a CPU without AVX (kvm_runtime.cpp gates these instead): no YMM state to keep. */
.global kvm_page_fault_sse
kvm_page_fault_sse:
    /* IST stack is 16-byte aligned before its six-qword hardware frame. */
    SAVE_CONTEXT 0
    C_STATE 0
    mov rdi, rsp
    call kvm_resident_page_fault
    test al, al
    jz kvm_unhandled_context
    cmp qword ptr [rsp+928], -4
    je kvm_resume_in_place_sse
    cmp qword ptr [rsp+928], -5
    je kvm_resume_in_place_sse
    mov rdi, rsp
    jmp kvm_resume_fault_context_sse

.global kvm_page_fault_extended
kvm_page_fault_extended:
    /* IST stack is 16-byte aligned before its six-qword hardware frame. */
    /* The IST tops are lifted 48 bytes for these entries: the context starts on 64 bytes, its area under it. */
    SAVE_CONTEXT 1
    SAVE_EXTENDED rsp
    C_STATE 1
    mov rdi, rsp
    sub rsp, 2240
    call kvm_resident_page_fault
    add rsp, 2240
    test al, al
    jz kvm_unhandled_context
    cmp qword ptr [rsp+928], -4
    je kvm_resume_in_place_extended
    cmp qword ptr [rsp+928], -5
    je kvm_resume_in_place_extended
    mov rdi, rsp
    jmp kvm_resume_fault_context_extended

kvm_resume_in_place:
    mov rax, [rsp+128]
    mov [rsp+936], rax
    mov rax, [rsp+136]
    mov [rsp+952], rax
    mov rax, [rsp+32]
    mov [rsp+960], rax
    RESTORE_VECTORS rsp, 1
    test byte ptr [rsp+624], 8
    jz 1f
    cmp byte ptr [rip + x86_guest_ts], 0
    je 1f
    mov rax, cr0
    or rax, 8
    mov cr0, rax
1:
    mov rax, [rsp+0]
    mov rcx, [rsp+8]
    mov rdx, [rsp+16]
    mov rbx, [rsp+24]
    mov rbp, [rsp+40]
    mov rsi, [rsp+48]
    mov rdi, [rsp+56]
    mov r8, [rsp+64]
    mov r9, [rsp+72]
    mov r10, [rsp+80]
    mov r11, [rsp+88]
    mov r12, [rsp+96]
    mov r13, [rsp+104]
    mov r14, [rsp+112]
    mov r15, [rsp+120]
    add rsp, 936
    iretq

kvm_resume_in_place_sse:
    mov rax, [rsp+128]
    mov [rsp+936], rax
    mov rax, [rsp+136]
    mov [rsp+952], rax
    mov rax, [rsp+32]
    mov [rsp+960], rax
    RESTORE_VECTORS rsp, 0
    test byte ptr [rsp+624], 8
    jz 1f
    cmp byte ptr [rip + x86_guest_ts], 0
    je 1f
    mov rax, cr0
    or rax, 8
    mov cr0, rax
1:
    mov rax, [rsp+0]
    mov rcx, [rsp+8]
    mov rdx, [rsp+16]
    mov rbx, [rsp+24]
    mov rbp, [rsp+40]
    mov rsi, [rsp+48]
    mov rdi, [rsp+56]
    mov r8, [rsp+64]
    mov r9, [rsp+72]
    mov r10, [rsp+80]
    mov r11, [rsp+88]
    mov r12, [rsp+96]
    mov r13, [rsp+104]
    mov r14, [rsp+112]
    mov r15, [rsp+120]
    add rsp, 936
    iretq

kvm_resume_in_place_extended:
    mov rax, [rsp+128]
    mov [rsp+936], rax
    mov rax, [rsp+136]
    mov [rsp+952], rax
    mov rax, [rsp+32]
    mov [rsp+960], rax
    RESTORE_VECTORS rsp, 1
    RESTORE_EXTENDED rsp
    test byte ptr [rsp+624], 8
    jz 1f
    cmp byte ptr [rip + x86_guest_ts], 0
    je 1f
    mov rax, cr0
    or rax, 8
    mov cr0, rax
1:
    mov rax, [rsp+0]
    mov rcx, [rsp+8]
    mov rdx, [rsp+16]
    mov rbx, [rsp+24]
    mov rbp, [rsp+40]
    mov rsi, [rsp+48]
    mov rdi, [rsp+56]
    mov r8, [rsp+64]
    mov r9, [rsp+72]
    mov r10, [rsp+80]
    mov r11, [rsp+88]
    mov r12, [rsp+96]
    mov r13, [rsp+104]
    mov r14, [rsp+112]
    mov r15, [rsp+120]
    add rsp, 936
    iretq

.global kvm_resume_fault_context
kvm_resume_fault_context:
    /* The resumed code may keep live data in its red zone. IRETQ restores the context's IF. */
    cli
    mov r11, rdi
    RESTORE_VECTORS r11, 1
    test byte ptr [r11+624], 8
    jz 2f
    cmp byte ptr [rip + x86_guest_ts], 0
    je 2f
    mov rax, cr0
    or rax, 8
    mov cr0, rax
2:
    /* This VP's frame: its TSS selector, 0x18 + 16 * VP, picks a 64-byte slot (IRETQ takes the flags from the frame). */
    str r10d
    movzx r10d, r10w
    lea r10, [r10*4 - 0x60]
    lea rax, [rip + kvm_iret_frames]
    add r10, rax
    mov rax, [r11+128]
    mov [r10+0], rax            /* RIP */
    mov qword ptr [r10+8], 8    /* CS */
    mov rax, [r11+136]
    mov [r10+16], rax           /* RFLAGS */
    mov rax, [r11+32]
    mov [r10+24], rax           /* RSP */
    mov qword ptr [r10+32], 0x10 /* SS */
    mov rsp, r10
    mov rax, [r11+0]
    mov rcx, [r11+8]
    mov rdx, [r11+16]
    mov rbx, [r11+24]
    mov rbp, [r11+40]
    mov rsi, [r11+48]
    mov rdi, [r11+56]
    mov r8, [r11+64]
    mov r9, [r11+72]
    mov r10, [r11+80]
    mov r12, [r11+96]
    mov r13, [r11+104]
    mov r14, [r11+112]
    mov r15, [r11+120]
    mov r11, [r11+88]
    iretq

.global kvm_resume_fault_context_sse
kvm_resume_fault_context_sse:
    /* The resumed code may keep live data in its red zone. IRETQ restores the context's IF. */
    cli
    mov r11, rdi
    RESTORE_VECTORS r11, 0
    test byte ptr [r11+624], 8
    jz 2f
    cmp byte ptr [rip + x86_guest_ts], 0
    je 2f
    mov rax, cr0
    or rax, 8
    mov cr0, rax
2:
    /* This VP's frame: its TSS selector, 0x18 + 16 * VP, picks a 64-byte slot (IRETQ takes the flags from the frame). */
    str r10d
    movzx r10d, r10w
    lea r10, [r10*4 - 0x60]
    lea rax, [rip + kvm_iret_frames]
    add r10, rax
    mov rax, [r11+128]
    mov [r10+0], rax            /* RIP */
    mov qword ptr [r10+8], 8    /* CS */
    mov rax, [r11+136]
    mov [r10+16], rax           /* RFLAGS */
    mov rax, [r11+32]
    mov [r10+24], rax           /* RSP */
    mov qword ptr [r10+32], 0x10 /* SS */
    mov rsp, r10
    mov rax, [r11+0]
    mov rcx, [r11+8]
    mov rdx, [r11+16]
    mov rbx, [r11+24]
    mov rbp, [r11+40]
    mov rsi, [r11+48]
    mov rdi, [r11+56]
    mov r8, [r11+64]
    mov r9, [r11+72]
    mov r10, [r11+80]
    mov r12, [r11+96]
    mov r13, [r11+104]
    mov r14, [r11+112]
    mov r15, [r11+120]
    mov r11, [r11+88]
    iretq

.global kvm_resume_fault_context_extended
kvm_resume_fault_context_extended:
    /* The resumed code may keep live data in its red zone. IRETQ restores the context's IF. */
    cli
    mov r11, rdi
    RESTORE_VECTORS r11, 1
    RESTORE_EXTENDED r11
    test byte ptr [r11+624], 8
    jz 2f
    cmp byte ptr [rip + x86_guest_ts], 0
    je 2f
    mov rax, cr0
    or rax, 8
    mov cr0, rax
2:
    /* This VP's frame: its TSS selector, 0x18 + 16 * VP, picks a 64-byte slot (IRETQ takes the flags from the frame). */
    str r10d
    movzx r10d, r10w
    lea r10, [r10*4 - 0x60]
    lea rax, [rip + kvm_iret_frames]
    add r10, rax
    mov rax, [r11+128]
    mov [r10+0], rax            /* RIP */
    mov qword ptr [r10+8], 8    /* CS */
    mov rax, [r11+136]
    mov [r10+16], rax           /* RFLAGS */
    mov rax, [r11+32]
    mov [r10+24], rax           /* RSP */
    mov qword ptr [r10+32], 0x10 /* SS */
    mov rsp, r10
    mov rax, [r11+0]
    mov rcx, [r11+8]
    mov rdx, [r11+16]
    mov rbx, [r11+24]
    mov rbp, [r11+40]
    mov rsi, [r11+48]
    mov rdi, [r11+56]
    mov r8, [r11+64]
    mov r9, [r11+72]
    mov r10, [r11+80]
    mov r12, [r11+96]
    mov r13, [r11+104]
    mov r14, [r11+112]
    mov r15, [r11+120]
    mov r11, [r11+88]
    iretq

/* A VP sent here by its run loop (kvm_runtime.cpp's redirect_through_flush): its TLB flushed, then on where it was
   through the IRETQ frame its run loop put in the VP's own slot of kvm_flush_frames (RIP, CS, RFLAGS, RSP, SS), RSP at it,
   interrupts off till then. Nothing of the interrupted stack is touched: it may be no stack (a resume exit's RSP is at its
   VP's IRETQ frame, the other VPs' beside it). */
.global kvm_flush_resume
.global kvm_flush_resume_saved
.global kvm_flush_resume_done
kvm_flush_resume:
    push rax
kvm_flush_resume_saved:
    mov rax, cr3
    mov cr3, rax
kvm_flush_resume_done:
    pop rax
    iretq
.global kvm_flush_resume_end
kvm_flush_resume_end:

/* Another VP edited the tables (kvm_runtime.cpp's remote_invalidate, the flush vector): this VP's TLB flushed and the
   generation it now has noted in its line of kvm_flush_lines (seen at 0, its paravirtual EOI flag at 8), without leaving the VM
   or keeping more than three registers. The generation is read before the flush: an edit after the read asks again. */
.global kvm_flush_interrupt
kvm_flush_interrupt:
    push rax
    push rcx
    push rdx
    str eax
    movzx eax, ax
    lea eax, [rax*4 - 0x60]     /* the TSS selector, 0x18 + 16 * VP: its 64-byte line */
    lea rdx, [rip + kvm_flush_lines]
    add rdx, rax
    mov rcx, qword ptr [rip + kvm_tables_generation]
    mov rax, cr3
    mov cr3, rax
    mov qword ptr [rdx], rcx
    btr dword ptr [rdx + 8], 0  /* set: KVM takes the end of the interrupt without the MSR */
    jc 1f
    mov ecx, 0x80B
    xor eax, eax
    xor edx, edx
    wrmsr
1:  pop rdx
    pop rcx
    pop rax
    iretq

.section .bss
.p2align 6
/* Each VP's IRETQ frame for the resume exits (kvm::max_vps of them). */
.global kvm_iret_frames
kvm_iret_frames:
    .zero 64 * 16
/* Each VP's slot for kvm_flush_resume, 128 bytes: the frame at 64, the pushes below it. */
.global kvm_flush_frames
kvm_flush_frames:
    .zero 128 * 16

.section .note.GNU-stack,"",@progbits
