/* Windows x64 ABI. This code executes only inside the resident VM. */
.intel_syntax noprefix
.text
.global whp_guest_entry
whp_guest_entry:
    # Host-side mapping changes become visible at every payload boundary.
    mov rax, cr3
    mov cr3, rax
    mov rax, rcx
    mov rcx, rdx
    sub rsp, 40
    call rax
    add rsp, 40
.global whp_payload_return
whp_payload_return:
    /* Host calls are I/O-port exits: with the local APIC emulated, HLT halts inside the
       hypervisor instead of exiting. 0xE8 payload return, 0xE9 host service, 0xEA fatal. */
    out 0xE8, al
    ud2

.global whp_host_call
.seh_proc whp_host_call
whp_host_call:
    # No stack or nonvolatile-register changes at any service continuation.
    # Describe the leaf frame so stopped-VP profiles can reach the C caller.
    .seh_endprologue
.global whp_service_exit
whp_service_exit:
    out 0xE9, al
    # The host selects this continuation only after a stage-1 mapping change.
    # Preserve RAX (service result) and flags; R11 is Win64 volatile.
.global whp_service_return_flush
whp_service_return_flush:
    mov r11, cr3
    mov cr3, r11
.global whp_service_return
whp_service_return:
    ret
.seh_endproc

.global whp_unhandled
whp_unhandled:
    out 0xEA, al
    ud2

/* The context at RSP: the general registers, the hardware's frame, CR2, FXSAVE's state and, where the CPU has AVX
   (\avx), the YMM upper halves; a CPU without it has no YMM state and takes none of its instructions. */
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
    /* CR0.TS as found goes in FXSAVE's software bytes; the way out restores it, unless the guest
       no longer wants it. C's floating point runs clear. */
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

.macro C_STATE avx
    /* C runs with C's floating-point environment. The interrupted one (the guest's own x87
       control word and MXCSR, unmasked exceptions and a pending x87 error included) is in the
       saved image, which every return restores. */
    fninit
    ldmxcsr [rip + whp_c_mxcsr]
.if \avx
    vzeroupper
.endif
    cld
.endm

/* A context's FXSAVE state and, with AVX, its YMM upper halves back, from the context at \base. */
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

.global whp_timer_interrupt
whp_timer_interrupt:
    /* The local APIC's service timer, on its own IST stack (a fault inside its handler takes
       IST1 without disturbing it). No error word: a sentinel, then the shared path, whose C
       side dispatches it (whp_resident_page_fault). */
    push -4
    jmp whp_page_fault
.global whp_wake_interrupt
whp_wake_interrupt:
    /* Another host thread's wake (request_resident_wake), on the timer's IST stack: an interrupt
       too, so it returns in place as the timer's does. */
    push -5
    jmp whp_page_fault

.global whp_spurious_interrupt
whp_spurious_interrupt:
    iretq

/* Another VP edited the tables (whp_runtime.cpp's remote_invalidate, the flush vector): this VP's TLB flushed and the generation
   it now has noted in its line of whp_flush_lines, without leaving the VM or keeping more than three registers. The generation is
   read before the flush: an edit after the read asks again. */
.global whp_flush_interrupt
whp_flush_interrupt:
    push rax
    push rcx
    push rdx
    str eax
    movzx eax, ax
    lea eax, [rax*4 - 0x60]     /* the TSS selector, 0x18 + 16 * VP: its 64-byte line */
    lea rdx, [rip + whp_flush_lines]
    add rdx, rax
    mov rcx, qword ptr [rip + whp_tables_generation]
    mov rcx, qword ptr [rcx]
    mov rax, cr3
    mov cr3, rax
    mov qword ptr [rdx], rcx
    mov rdx, qword ptr [rip + whp_apic_page]
    test rdx, rdx
    jz 1f
    mov dword ptr [rdx + 0xB0], 0   /* the end of the interrupt: xAPIC's by the page, x2APIC's by its MSR */
    jmp 2f
1:  mov ecx, 0x80B
    xor eax, eax
    xor edx, edx
    wrmsr
2:  pop rdx
    pop rcx
    pop rax
    iretq

.global whp_tlb_flush
whp_tlb_flush:
    /* Entered only because the host redirected a stopped VP whose TLB predates another VP's (or the
       host's) edit of a present entry: the host pushed where it was. Its TLB flushed here, inside
       (a CR3 write through the register interface is not one that need flush), every register and
       flag preserved, two qwords below RSP borrowed (Win64 has no red zone). A redirect stopping it
       here again pushes this place and comes back through it. */
    push rax
    mov rax, cr3
    mov cr3, rax
    pop rax
    ret

.global whp_checkpoint_flush
whp_checkpoint_flush:
    /* Entered only because the host's dynamic timer handler redirected a VP stopped in
       generated code: whp_checkpoint_return holds where it was. Invalidate the now read-only
       leaves of the guard pages in whp_guard_flush (0: none; four, guard_pages) and resume
       exactly there. Every register and flag is preserved (JRCXZ sets none); one qword below
       RSP is borrowed (Win64 has no red zone). */
    push rcx
    mov rcx, qword ptr [rip + whp_guard_flush]
    jrcxz 1f
    invlpg byte ptr [rcx]
1:  mov rcx, qword ptr [rip + whp_guard_flush + 8]
    jrcxz 2f
    invlpg byte ptr [rcx]
2:  mov rcx, qword ptr [rip + whp_guard_flush + 16]
    jrcxz 3f
    invlpg byte ptr [rcx]
3:  mov rcx, qword ptr [rip + whp_guard_flush + 24]
    jrcxz 4f
    invlpg byte ptr [rcx]
4:
    pop rcx
    jmp qword ptr [rip + whp_checkpoint_return]
.global whp_checkpoint_flush_end
whp_checkpoint_flush_end:

.global whp_divide_error
whp_divide_error:
    /* #DE has a five-qword IST frame. Match the #PF frame with a sentinel
       error word; the shared cold path preserves the exact register/FP bank. */
    push -1
    jmp whp_page_fault

.global whp_debug_trap
whp_debug_trap:
    /* #DB has no error word either. An execute breakpoint is a fault: the frame's RIP is the
       breakpoint instruction, which has not run. */
    push -3
    jmp whp_page_fault

.global whp_x87_error
whp_x87_error:
    /* #MF: guest x87 runs under its own control word, and an unmasked exception it raised is
       reported at the next waiting x87/MMX instruction or FWAIT, which has not run. No error word. */
    push -6
    jmp whp_page_fault

.global whp_device_not_available
whp_device_not_available:
    /* #NM: real CR0.TS (x86_backend_policy.h). No error word. */
    push -8
    jmp whp_page_fault

.global whp_simd_error
whp_simd_error:
    /* #XM: an unmasked SIMD exception under the guest's own MXCSR, at the instruction, whose
       destination is unchanged. No error word. */
    push -7
    jmp whp_page_fault

/* The entries for a CPU without AVX: the same, on to whp_page_fault_sse. */
.global whp_timer_interrupt_sse
whp_timer_interrupt_sse:
    push -4
    jmp whp_page_fault_sse
.global whp_wake_interrupt_sse
whp_wake_interrupt_sse:
    push -5
    jmp whp_page_fault_sse
.global whp_divide_error_sse
whp_divide_error_sse:
    push -1
    jmp whp_page_fault_sse
.global whp_debug_trap_sse
whp_debug_trap_sse:
    push -3
    jmp whp_page_fault_sse
.global whp_x87_error_sse
whp_x87_error_sse:
    push -6
    jmp whp_page_fault_sse
.global whp_device_not_available_sse
whp_device_not_available_sse:
    push -8
    jmp whp_page_fault_sse
.global whp_simd_error_sse
whp_simd_error_sse:
    push -7
    jmp whp_page_fault_sse
.global whp_general_protection_sse
whp_general_protection_sse:
    cmp qword ptr [rsp], 0
    jne whp_unhandled
    mov qword ptr [rsp], -2
    jmp whp_page_fault_sse

.global whp_page_fault
.global whp_general_protection
whp_general_protection:
    /* Only #GP(0) can belong to an aligned guest SSE operand. Selector faults
       stay fatal. RFLAGS in the hardware frame precedes this comparison. */
    cmp qword ptr [rsp], 0
    jne whp_unhandled
    mov qword ptr [rsp], -2
    jmp whp_page_fault

whp_page_fault:
    /* IST stack is 16-byte aligned before its six-qword hardware frame. */
    SAVE_CONTEXT 1
    C_STATE 1
    mov rcx, rsp
    sub rsp, 32
    call whp_resident_page_fault
    add rsp, 32
    test al, al
    jz whp_unhandled
    cmp qword ptr [rsp+928], -4
    je whp_resume_in_place
    cmp qword ptr [rsp+928], -5
    je whp_resume_in_place
    mov rcx, rsp
    jmp whp_resume_fault_context

/* The same for a CPU without AVX (whp_runtime.cpp gates these instead): no YMM state to keep. */
.global whp_page_fault_sse
whp_page_fault_sse:
    /* IST stack is 16-byte aligned before its six-qword hardware frame. */
    SAVE_CONTEXT 0
    C_STATE 0
    mov rcx, rsp
    sub rsp, 32
    call whp_resident_page_fault
    add rsp, 32
    test al, al
    jz whp_unhandled
    cmp qword ptr [rsp+928], -4
    je whp_resume_in_place_sse
    cmp qword ptr [rsp+928], -5
    je whp_resume_in_place_sse
    mov rcx, rsp
    jmp whp_resume_fault_context_sse

/* A timer interrupt returns in place: the context and the hardware frame stay on its IST stack,
   and nothing is written below the interrupted RSP. An interrupt lands anywhere, also where code
   keeps data below RSP (generated code may), which whp_resume_fault_context's IRET frame below
   the restored stack would overwrite. */
whp_resume_in_place:
    mov rax, [rsp+128]
    mov [rsp+936], rax
    mov rax, [rsp+136]
    mov [rsp+952], rax
    /* RSP too: the handler may redirect the return into a continuation below it. */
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

whp_resume_in_place_sse:
    mov rax, [rsp+128]
    mov [rsp+936], rax
    mov rax, [rsp+136]
    mov [rsp+952], rax
    /* RSP too: the handler may redirect the return into a continuation below it. */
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

.global whp_resume_fault_context
whp_resume_fault_context:
    mov r11, rcx
    RESTORE_VECTORS r11, 1
    test byte ptr [r11+624], 8
    jz 2f
    cmp byte ptr [rip + x86_guest_ts], 0
    je 2f
    mov rax, cr0
    or rax, 8
    mov cr0, rax
2:
    mov r10, [r11+32]
    mov rsp, r10
    /* Win64 has no red zone. Build an IRET frame below the restored stack. */
    push 0x10
    push r10
    push qword ptr [r11+136]
    push 8
    push qword ptr [r11+128]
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

.global whp_resume_fault_context_sse
whp_resume_fault_context_sse:
    mov r11, rcx
    RESTORE_VECTORS r11, 0
    test byte ptr [r11+624], 8
    jz 2f
    cmp byte ptr [rip + x86_guest_ts], 0
    je 2f
    mov rax, cr0
    or rax, 8
    mov cr0, rax
2:
    mov r10, [r11+32]
    mov rsp, r10
    /* Win64 has no red zone. Build an IRET frame below the restored stack. */
    push 0x10
    push r10
    push qword ptr [r11+136]
    push 8
    push qword ptr [r11+128]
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


/* Restore the Windows _JUMP_BUFFER written by the real CRT _setjmp.
   The resident CPU uses nonlocal C fault escapes, with no SEH unwind. */
.global whp_raw_longjmp
whp_raw_longjmp:
    mov eax, edx
    test eax, eax
    jnz 1f
    inc eax
1:
    ldmxcsr [rcx+88]
    fldcw [rcx+92]
    movdqu xmm6, [rcx+96]
    movdqu xmm7, [rcx+112]
    movdqu xmm8, [rcx+128]
    movdqu xmm9, [rcx+144]
    movdqu xmm10, [rcx+160]
    movdqu xmm11, [rcx+176]
    movdqu xmm12, [rcx+192]
    movdqu xmm13, [rcx+208]
    movdqu xmm14, [rcx+224]
    movdqu xmm15, [rcx+240]
    mov rbx, [rcx+8]
    mov rsp, [rcx+16]
    mov rbp, [rcx+24]
    mov rsi, [rcx+32]
    mov rdi, [rcx+40]
    mov r12, [rcx+48]
    mov r13, [rcx+56]
    mov r14, [rcx+64]
    mov r15, [rcx+72]
    jmp qword ptr [rcx+80]
