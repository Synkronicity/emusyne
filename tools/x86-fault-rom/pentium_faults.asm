; Pentium fault/recovery conformance BIOS.
;
; This is deliberately a guest-visible test rather than an emulator unit test.  It boots as the
; 64 KiB legacy BIOS, enters flat 32-bit protected mode with paging, places one operand across a
; present/not-present 4 KiB boundary, and inspects the state exposed to the #PF handler.  The same
; binary can be run by Jocasta, Bochs/86Box, or a suitably controlled real Pentium.

BITS 16
ORG 0

ROM_BASE        equ 0x000f0000
CODE_SEL        equ 0x08
DATA_SEL        equ 0x10
USER_CODE_SEL   equ 0x1b
USER_DATA_SEL   equ 0x23
TSS_SEL         equ 0x28
TEST_DATA_SEL   equ 0x30
TSS2_SEL        equ 0x38
TSS_OUT_SEL     equ 0x40
PD              equ 0x00001000
PT              equ 0x00002000
IDT             equ 0x00003000
STATE           equ 0x00004000
TSS             equ 0x00005000
RAM_GDT         equ 0x00006000
TASK_GDT        equ 0x0000e000       ; isolated GDT for implicit Busy-write faults
TASK_GDT_PTE    equ PT + ((TASK_GDT >> 12) * 4)
STACK_TOP       equ 0x00007000
KSTACK_TOP      equ 0x00007800
WALK_PT         equ 0x00008000
WALK_BACKING    equ 0x00009000
TSS2            equ 0x0000aff0       ; fixed image crosses into TASK_GUARD_PAGE
TASK_GUARD_PAGE equ 0x0000b000
TSS_OUT         equ 0x0000cfc0       ; outgoing save +20h..+5dh crosses the next page
TASK_OUT_GUARD  equ 0x0000d000
WALK_LINEAR     equ 0x00400000
WALK_PDE        equ PD + ((WALK_LINEAR >> 22) * 4)
WALK_PTE        equ WALK_PT + (((WALK_LINEAR >> 12) & 0x3ff) * 4)
BOUNDARY        equ 0x00020ffe       ; a dword here occupies two bytes in each page
GUARD_PAGE      equ 0x00021000
LOW_PAGE        equ 0x00020000
SAFE_SOURCE     equ 0x00022000
SAFE_SOURCE_PTE equ PT + ((SAFE_SOURCE >> 12) * 4)
TEST_GDT        equ 0x00023000
TEST_GDT_PTE    equ PT + ((TEST_GDT >> 12) * 4)
ENV_BEFORE      equ SAFE_SOURCE + 0x100
ENV_AFTER       equ SAFE_SOURCE + 0x140
X87_VALUE_BEFORE equ SAFE_SOURCE + 0x180
X87_VALUE_AFTER  equ SAFE_SOURCE + 0x188
GUARD_PTE       equ PT + ((GUARD_PAGE >> 12) * 4)
LOW_PTE         equ PT + ((LOW_PAGE >> 12) * 4)
TASK_GUARD_PTE  equ PT + ((TASK_GUARD_PAGE >> 12) * 4)
TASK_BACKLINK_PTE equ PT + ((TSS2 >> 12) * 4)
TASK_OUT_PTE    equ PT + ((TASK_OUT_GUARD >> 12) * 4)

fault_count     equ STATE + 0
fault_cr2       equ STATE + 4
resume_eip      equ STATE + 8
pass_count      equ STATE + 12
fail_count      equ STATE + 16
case_name       equ STATE + 20
saved_value     equ STATE + 24
saved_flags     equ STATE + 28
saved_x87       equ STATE + 32
user_entry      equ STATE + 36
user_stack      equ STATE + 40
ring0_resume    equ STATE + 44
observed_sp     equ STATE + 48
observed_bp     equ STATE + 52
observed_eax    equ STATE + 56
observed_ecx    equ STATE + 60
observed_edx    equ STATE + 64
observed_ebx    equ STATE + 68
observed_esi    equ STATE + 72
observed_edi    equ STATE + 76
x87_store_start equ STATE + 80
x87_store_len   equ STATE + 84
x87_saved_cw    equ STATE + 88
x87_post_cw     equ STATE + 90
fault_vector    equ STATE + 92
expected_vector equ STATE + 96
observed_tr     equ STATE + 100
observed_cr3    equ STATE + 104
observed_eip    equ STATE + 108

%macro LOAD_USER_SEGMENTS 0
    mov ax, USER_DATA_SEL
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
%endmacro

%macro COMPLETE_X87_CASE 0
    call finish_x87_case
    test eax, eax
    jz %%fail
    finit
    call pass_case
    jmp %%done
%%fail:
    finit
    call fail_case
%%done:
%endmacro

%macro OBSERVE_X87_CASE 0
    call observe_x87_case
    finit
%endmacro

start:
    cli
    xor ax, ax
    mov ss, ax
    mov sp, 0x7000
    mov ax, 0xf000
    mov ds, ax
    lgdt [gdt_ptr]
    mov eax, cr0
    or eax, 1
    mov cr0, eax
    db 0x66, 0xea
    dd ROM_BASE + pm_entry
    dw CODE_SEL

align 8
gdt:
    dq 0
    dq 0x00cf9a000000ffff             ; flat ring-0 code
    dq 0x00cf92000000ffff             ; flat ring-0 data
    dq 0x00cffa000000ffff             ; flat ring-3 code
    dq 0x00cff2000000ffff             ; flat ring-3 data
    dw 0x0067                         ; 32-bit available TSS at 0x5000
    dw TSS & 0xffff
    db (TSS >> 16) & 0xff
    db 0x89
    db 0x00
    db (TSS >> 24) & 0xff
    dq 0                                ; TEST_DATA_SEL is populated only in the isolated test GDT
    dw 0x0067                         ; second available 32-bit TSS, deliberately page-straddling
    dw TSS2 & 0xffff
    db (TSS2 >> 16) & 0xff
    db 0x89
    db 0x00
    db (TSS2 >> 24) & 0xff
    dw 0x0067                         ; alternate current TSS for an outgoing-save page fault
    dw TSS_OUT & 0xffff
    db (TSS_OUT >> 16) & 0xff
    db 0x89
    db 0x00
    db (TSS_OUT >> 24) & 0xff
gdt_end:
gdt_ptr:
    dw gdt_end - gdt - 1
    dd ROM_BASE + gdt
ram_gdt_ptr:
    dw gdt_end - gdt - 1
    dd RAM_GDT
test_gdt_ptr:
    dw 7 * 8 - 1
    dd TEST_GDT
task_gdt_ptr:
    dw gdt_end - gdt - 1
    dd TASK_GDT

idtr:
    dw 256 * 8 - 1
    dd IDT

BITS 32
pm_entry:
    mov ax, DATA_SEL
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov ss, ax
    mov esp, STACK_TOP
    cld

    ; LTR sets the descriptor Busy bit, so the working GDT must be writable RAM rather than the
    ; bootstrap copy in ROM.  The already-loaded flat segment caches remain valid across LGDT.
    mov esi, ROM_BASE + gdt
    mov edi, RAM_GDT
    mov ecx, gdt_end - gdt
    rep movsb
    lgdt [ROM_BASE + ram_gdt_ptr]
    mov edi, TSS
    xor eax, eax
    mov ecx, 0x68 / 4
    rep stosd
    mov dword [TSS + 4], KSTACK_TOP
    mov word [TSS + 8], DATA_SEL
    mov word [TSS + 0x66], 0x68
    mov ax, TSS_SEL
    ltr ax

    ; Build the second TSS while both of its pages are resident. The test later removes the page
    ; containing CR3 and the rest of the fixed image, after the descriptor itself has qualified.
    mov edi, TSS2
    xor eax, eax
    mov ecx, 0x68 / 4
    rep stosd
    mov dword [TSS2 + 0x1c], PD
    mov dword [TSS2 + 0x20], ROM_BASE + .task_unreached
    mov dword [TSS2 + 0x24], 0x00000002
    mov dword [TSS2 + 0x38], STACK_TOP
    mov word [TSS2 + 0x48], DATA_SEL
    mov word [TSS2 + 0x4c], CODE_SEL
    mov word [TSS2 + 0x50], DATA_SEL
    mov word [TSS2 + 0x54], DATA_SEL
    mov edi, TSS_OUT
    xor eax, eax
    mov ecx, 0x68 / 4
    rep stosd

    ; A second GDT lives alone on its page so descriptor-Accessed writes can fault without making
    ; the active handler code, TSS, or working GDT unavailable.
    mov esi, RAM_GDT
    mov edi, TEST_GDT
    mov ecx, gdt_end - gdt
    rep movsb
    or byte [TEST_GDT + CODE_SEL + 5], 1
    or byte [TEST_GDT + DATA_SEL + 5], 1
    or byte [TEST_GDT + USER_CODE_SEL + 5], 1
    or byte [TEST_GDT + USER_DATA_SEL + 5], 1
    mov dword [TEST_GDT + TEST_DATA_SEL + 0], 0x0000ffff
    mov dword [TEST_GDT + TEST_DATA_SEL + 4], 0x00cf9200 ; flat writable data, A=0
    mov esi, RAM_GDT
    mov edi, TASK_GDT
    mov ecx, gdt_end - gdt
    rep movsb
    or byte [TASK_GDT + CODE_SEL + 5], 1
    or byte [TASK_GDT + DATA_SEL + 5], 1
    or byte [TASK_GDT + USER_CODE_SEL + 5], 1
    or byte [TASK_GDT + USER_DATA_SEL + 5], 1

    ; One identity-mapped 4 MiB address space.  Individual cases toggle GUARD_PTE.P and INVLPG.
    mov edi, PT
    mov eax, 7                       ; writable + user: ring-3 test code/data share this harness map
    mov ecx, 1024
.pte_loop:
    stosd
    add eax, 0x1000
    loop .pte_loop
    mov dword [PD], PT | 7
    mov edi, PD + 4
    xor eax, eax
    mov ecx, 1023
    rep stosd

    ; A separate page table makes page-walk side effects observable without changing the PDE0
    ; mapping used by the ROM, handlers, stacks, or page-table inspection itself.
    mov edi, WALK_PT
    xor eax, eax
    mov ecx, 1024
    rep stosd
    mov dword [WALK_PDE], WALK_PT | 7
    mov dword [WALK_PTE], WALK_BACKING | 7

    ; Point every vector at a diagnostic stop first.  A broken test harness must say that it took
    ; an unexpected exception instead of silently triple-faulting for the rest of the run.
    mov eax, ROM_BASE + fatal_handler
    mov ebx, eax
    and eax, 0x0000ffff
    or eax, CODE_SEL << 16
    shr ebx, 16
    shl ebx, 16
    or ebx, 0x00008e00
    mov edi, IDT
    mov ecx, 256
.idt_loop:
    stosd
    mov [edi], ebx
    add edi, 4
    loop .idt_loop
    mov eax, ROM_BASE + pf_handler
    mov word [IDT + 14 * 8 + 0], ax
    mov word [IDT + 14 * 8 + 2], CODE_SEL
    mov byte [IDT + 14 * 8 + 4], 0
    mov byte [IDT + 14 * 8 + 5], 0x8e
    shr eax, 16
    mov word [IDT + 14 * 8 + 6], ax
    mov eax, ROM_BASE + ud_handler
    mov word [IDT + 6 * 8 + 0], ax
    mov word [IDT + 6 * 8 + 2], CODE_SEL
    mov byte [IDT + 6 * 8 + 4], 0
    mov byte [IDT + 6 * 8 + 5], 0x8e
    shr eax, 16
    mov word [IDT + 6 * 8 + 6], ax
    mov eax, ROM_BASE + ring0_return_handler
    mov word [IDT + 0x80 * 8 + 0], ax
    mov word [IDT + 0x80 * 8 + 2], CODE_SEL
    mov byte [IDT + 0x80 * 8 + 4], 0
    mov byte [IDT + 0x80 * 8 + 5], 0xee ; present 32-bit interrupt gate, callable from CPL3
    shr eax, 16
    mov word [IDT + 0x80 * 8 + 6], ax
    mov eax, ROM_BASE + user_int81_target
    mov word [IDT + 0x81 * 8 + 0], ax
    mov word [IDT + 0x81 * 8 + 2], USER_CODE_SEL
    mov byte [IDT + 0x81 * 8 + 4], 0
    mov byte [IDT + 0x81 * 8 + 5], 0xee ; same-CPL user interrupt target
    shr eax, 16
    mov word [IDT + 0x81 * 8 + 6], ax
    mov eax, ROM_BASE + user_gp_target
    mov word [IDT + 13 * 8 + 0], ax
    mov word [IDT + 13 * 8 + 2], USER_CODE_SEL
    mov byte [IDT + 13 * 8 + 4], 0
    mov byte [IDT + 13 * 8 + 5], 0x8e ; exception ignores gate DPL; handler remains at CPL3
    shr eax, 16
    mov word [IDT + 13 * 8 + 6], ax
    lidt [ROM_BASE + idtr]

    mov eax, PD
    mov cr3, eax
    mov eax, cr0
    or eax, 0x80010000                ; PG + WP (future read-only-page cases need supervisor WP)
    mov cr0, eax
    jmp short .paging_on
.paging_on:
    ; Configure COM1 as 115200 8N1.  Jocasta's I/O ring sees raw OUTs without this, but Bochs and
    ; a real 16550 do not; the portable oracle must drive the actual UART rather than depend on
    ; emulator-only port tracing.
    mov dx, 0x3f9
    xor al, al
    out dx, al                        ; disable UART interrupts
    mov dx, 0x3fb
    mov al, 0x80
    out dx, al                        ; DLAB
    mov dx, 0x3f8
    mov al, 1
    out dx, al                        ; divisor 1 = 115200 baud
    mov dx, 0x3f9
    xor al, al
    out dx, al
    mov dx, 0x3fb
    mov al, 0x03
    out dx, al                        ; 8 data bits, no parity, one stop
    mov dx, 0x3fa
    mov al, 0xc7
    out dx, al                        ; FIFO on, clear both FIFOs, 14-byte threshold
    mov dx, 0x3fc
    mov al, 0x0b
    out dx, al                        ; DTR + RTS + OUT2

    mov dword [pass_count], 0
    mov dword [fail_count], 0
    mov esi, ROM_BASE + banner
    call puts

    ; One indivisible straddling store: no low-page bytes may leak out before #PF.
    mov esi, ROM_BASE + n_mov_imm
    call begin_case
    mov dword [resume_eip], ROM_BASE + .mov_imm_after
    call guard
.mov_imm_fault:
    mov dword [BOUNDARY], 0x11223344
.mov_imm_after:
    call unguard
    call check_common_unchanged
    test eax, eax
    jz .mov_imm_fail
    call pass_case
    jmp .mov_imm_done
.mov_imm_fail:
    call fail_case
.mov_imm_done:

    ; SGDT is externally a word store followed by a dword store in both Bochs Pentium and 86Box:
    ; the limit remains visible when the base faults on the following page. Their agreement is the
    ; accepted Pentium model policy, so this is a gating split-retirement case rather than OBS.
    mov esi, ROM_BASE + n_sgdt
    call begin_case
    mov dword [resume_eip], ROM_BASE + .sgdt_after
    call guard
.sgdt_fault:
    sgdt [BOUNDARY]
.sgdt_after:
    call unguard
    cmp dword [fault_count], 1
    jne .sgdt_fail
    cmp dword [fault_cr2], GUARD_PAGE
    jne .sgdt_fail
    cmp word [BOUNDARY], gdt_end - gdt - 1
    jne .sgdt_fail
    cmp word [BOUNDARY - 2], 0xa5a5
    jne .sgdt_fail
    cmp dword [BOUNDARY + 2], 0xa5a5a5a5
    jne .sgdt_fail
    call pass_case
    jmp .sgdt_done
.sgdt_fail:
    call fail_case
.sgdt_done:

    ; Zero-count memory access intent is disputed. Bochs/QEMU claim paging write intent. 86Box's
    ; faster model gives ordinary shifts read intent and makes SHLD/SHRD skip the page access.
    ; Jocasta intentionally uses the faster model; keep these OBS for later investigation.
    mov esi, ROM_BASE + n_shift0_np
    call begin_case
    mov dword [resume_eip], ROM_BASE + .shift0_np_after
    xor ecx, ecx
    call guard
.shift0_np_fault:
    shl dword [GUARD_PAGE], cl
.shift0_np_after:
    call observe_fault_case

    mov esi, ROM_BASE + n_shift0_ro
    call begin_case
    mov dword [resume_eip], ROM_BASE + .shift0_ro_after
    xor ecx, ecx
    and dword [GUARD_PTE], 0xfffffffd
    invlpg [GUARD_PAGE]
.shift0_ro_fault:
    shl dword [GUARD_PAGE], cl
.shift0_ro_after:
    call observe_fault_case

    mov esi, ROM_BASE + n_shld0_np
    call begin_case
    mov dword [resume_eip], ROM_BASE + .shld0_np_after
    mov eax, 0x11223344
    xor ecx, ecx
    call guard
.shld0_np_fault:
    shld dword [GUARD_PAGE], eax, cl
.shld0_np_after:
    call observe_fault_case

    ; An INS destination fault must happen before the irreversible port read. Ask the 8042 to
    ; self-test, fault INSB on an absent destination, then prove its queued 55h response remains.
    mov esi, ROM_BASE + n_ins_order
    call begin_case
    mov dx, 0x64
    mov ecx, 0x100000
.ins_wait_ibf_clear:
    in al, dx
    test al, 2
    jz .ins_send_selftest
    loop .ins_wait_ibf_clear
    jmp .ins_setup_fail
.ins_send_selftest:
    mov al, 0xaa
    out dx, al
    mov ecx, 0x100000
.ins_wait_obf:
    in al, dx
    test al, 1
    jnz .ins_response_ready
    loop .ins_wait_obf
    jmp .ins_setup_fail
.ins_response_ready:
    mov edi, GUARD_PAGE
    mov dx, 0x60
    mov dword [resume_eip], ROM_BASE + .ins_after
    call guard
.ins_fault:
    insb
.ins_after:
    mov [observed_edi], edi
    mov dx, 0x64
    in al, dx
    movzx ecx, al
    mov [observed_ecx], ecx
    mov dx, 0x60
    in al, dx
    movzx eax, al
    mov [saved_value], eax
    call unguard
    cmp dword [fault_count], 1
    jne .ins_fail
    cmp dword [fault_cr2], GUARD_PAGE
    jne .ins_fail
    cmp dword [observed_edi], GUARD_PAGE
    jne .ins_fail
    test dword [observed_ecx], 1       ; output-buffer-full remained asserted
    jz .ins_fail
    cmp dword [saved_value], 0x55
    jne .ins_fail
    call pass_case
    jmp .ins_done
.ins_setup_fail:
    call unguard
.ins_fail:
    call fail_case
.ins_done:

    ; RMW is one operand too: neither memory nor the register half may retire.
    mov esi, ROM_BASE + n_xchg
    call begin_case
    mov eax, 0x11223344
    mov dword [saved_value], eax
    mov dword [resume_eip], ROM_BASE + .xchg_after
    call guard
.xchg_fault:
    xchg dword [BOUNDARY], eax
.xchg_after:
    call unguard
    cmp eax, [saved_value]
    jne .xchg_fail
    call check_common_unchanged
    test eax, eax
    jz .xchg_fail
    call pass_case
    jmp .xchg_done
.xchg_fail:
    call fail_case
.xchg_done:

    ; CMPXCHG8B must not publish ZF or half of its eight-byte transaction.
    mov esi, ROM_BASE + n_cmpxchg8b
    call begin_case
    mov eax, 0xa5a5a5a5
    mov edx, 0xa5a5a5a5
    mov ebx, 0x11223344
    mov ecx, 0x55667788
    mov dword [resume_eip], ROM_BASE + .cmpxchg8b_after
    call guard
    ; Establish the test flags after guard's PTE AND, which legitimately changes arithmetic flags.
    push dword 2
    popfd
.cmpxchg8b_fault:
    cmpxchg8b [BOUNDARY - 2]          ; four bytes in each page
.cmpxchg8b_after:
    pushfd
    pop edi
    mov [observed_eax], eax
    mov [observed_edx], edx
    mov [observed_ebx], ebx
    mov [observed_ecx], ecx
    mov [saved_flags], edi
    call unguard
    cmp dword [observed_eax], 0xa5a5a5a5
    jne .cmpxchg8b_fail
    cmp dword [observed_edx], 0xa5a5a5a5
    jne .cmpxchg8b_fail
    cmp dword [observed_ebx], 0x11223344
    jne .cmpxchg8b_fail
    cmp dword [observed_ecx], 0x55667788
    jne .cmpxchg8b_fail
    test dword [saved_flags], 0x000008d5 ; arithmetic status flags must remain clear
    jnz .cmpxchg8b_fail
    call check_common_unchanged
    test eax, eax
    jz .cmpxchg8b_fail
    call pass_case
    jmp .cmpxchg8b_done
.cmpxchg8b_fail:
    mov esi, ROM_BASE + cmp_regs_text
    call puts
    mov eax, [observed_eax]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [observed_edx]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [observed_ebx]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [observed_ecx]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [saved_flags]
    call puthex32
    mov al, 10
    call putc
    call fail_case
.cmpxchg8b_done:

    ; A single MOVSD iteration is restartable as a whole, including ESI/EDI publication.
    mov esi, ROM_BASE + n_movsd
    call begin_case
    mov dword [SAFE_SOURCE], 0x12345678
    mov esi, SAFE_SOURCE
    mov edi, BOUNDARY
    mov dword [resume_eip], ROM_BASE + .movsd_after
    call guard
.movsd_fault:
    movsd
.movsd_after:
    call unguard
    cmp esi, SAFE_SOURCE
    jne .movsd_fail
    cmp edi, BOUNDARY
    jne .movsd_fail
    call check_common_unchanged
    test eax, eax
    jz .movsd_fail
    call pass_case
    jmp .movsd_done
.movsd_fail:
    call fail_case
.movsd_done:

    ; CMPS reads DS:ESI before ES:EDI.  A destination #PF must therefore retain the source
    ; mapping's Accessed transition, while indices and flags remain at the faulting iteration's
    ; entry image.  This is externally observable even though neither memory operand is written.
    mov esi, ROM_BASE + n_cmps_source_first
    call begin_case
    mov dword [SAFE_SOURCE], 0x44332211
    call guard
    and dword [SAFE_SOURCE_PTE], 0xffffffdf
    invlpg [SAFE_SOURCE]
    mov esi, SAFE_SOURCE
    mov edi, GUARD_PAGE
    mov dword [resume_eip], ROM_BASE + .cmps_source_first_after
    pushfd
    pop eax
    mov [saved_flags], eax
.cmps_source_first_fault:
    cmpsd
.cmps_source_first_after:
    pushfd
    pop eax
    mov [saved_value], eax
    mov [observed_esi], esi
    mov [observed_edi], edi
    call unguard
    cmp dword [fault_count], 1
    jne .cmps_source_first_fail
    cmp dword [fault_cr2], GUARD_PAGE
    jne .cmps_source_first_fail
    test dword [SAFE_SOURCE_PTE], 0x20
    jz .cmps_source_first_fail
    cmp dword [observed_esi], SAFE_SOURCE
    jne .cmps_source_first_fail
    cmp dword [observed_edi], GUARD_PAGE
    jne .cmps_source_first_fail
    mov eax, [saved_value]
    cmp eax, [saved_flags]
    jne .cmps_source_first_fail
    call pass_case
    jmp .cmps_source_first_done
.cmps_source_first_fail:
    call fail_case
.cmps_source_first_done:

    ; REP is intentionally *not* instruction-atomic: completed iterations and their index/count
    ; updates stand.  Only the faulting third dword is absent.
    mov esi, ROM_BASE + n_rep_stosd
    call begin_case
    mov eax, 0x11223344
    mov edi, BOUNDARY - 6             ; 0x20ff8: two complete aligned dwords before the guard
    mov ecx, 4
    mov dword [resume_eip], ROM_BASE + .rep_stosd_after
    call guard
.rep_stosd_fault:
    rep stosd
.rep_stosd_after:
    call unguard
    cmp dword [fault_count], 1
    jne .rep_stosd_fail
    cmp dword [fault_cr2], GUARD_PAGE
    jne .rep_stosd_fail
    cmp edi, GUARD_PAGE
    jne .rep_stosd_fail
    cmp ecx, 2
    jne .rep_stosd_fail
    cmp dword [BOUNDARY - 6], 0x11223344
    jne .rep_stosd_fail
    cmp dword [BOUNDARY - 2], 0x11223344
    jne .rep_stosd_fail
    cmp dword [GUARD_PAGE], 0xa5a5a5a5
    jne .rep_stosd_fail
    call pass_case
    jmp .rep_stosd_done
.rep_stosd_fail:
    call fail_case
.rep_stosd_done:

    ; POP m32 is a two-access instruction.  A destination fault must not publish its stack pop.
    mov esi, ROM_BASE + n_pop_mem
    call begin_case
    push dword 0x55667788
    mov [saved_value], esp
    mov dword [resume_eip], ROM_BASE + .pop_mem_after
    call guard
.pop_mem_fault:
    pop dword [BOUNDARY]
.pop_mem_after:
    call unguard
    cmp esp, [saved_value]
    jne .pop_mem_fail
    cmp dword [esp], 0x55667788
    jne .pop_mem_fail
    call check_common_unchanged
    test eax, eax
    jz .pop_mem_fail
    add esp, 4
    call pass_case
    jmp .pop_mem_done
.pop_mem_fail:
    mov esp, [saved_value]
    add esp, 4
    call fail_case
.pop_mem_done:

    ; LEAVE's temporary ESP=EBP must not become the exception stack when its implicit pop faults.
    mov esi, ROM_BASE + n_leave
    call begin_case
    mov [saved_value], esp
    mov ebp, GUARD_PAGE
    mov dword [resume_eip], ROM_BASE + .leave_after
    call guard
.leave_fault:
    leave
.leave_after:
    call unguard
    cmp esp, [saved_value]
    jne .leave_fail
    cmp ebp, GUARD_PAGE
    jne .leave_fail
    call check_common_unchanged
    test eax, eax
    jz .leave_fail
    xor ebp, ebp
    call pass_case
    jmp .leave_done
.leave_fail:
    mov esp, [saved_value]
    xor ebp, ebp
    call fail_case
.leave_done:

    ; Pentium x87 stores may expose an earlier part of a split operand before a later part faults.
    mov esi, ROM_BASE + n_fstp64
    call begin_case
    fninit
.fstp64_baseline:
    fld1
    fnstenv [ENV_BEFORE]
    fnstsw [saved_x87]
    mov dword [resume_eip], ROM_BASE + .fstp64_after
    call guard
.fstp64_fault:
    fstp qword [BOUNDARY - 2]         ; four bytes in each page
.fstp64_after:
    mov dword [x87_store_start], BOUNDARY - 2
    mov dword [x87_store_len], 8
    OBSERVE_X87_CASE
    jmp .fstp64_done
    fnstsw ax
    movzx eax, ax
    mov [saved_flags], eax
    fnstenv [ENV_AFTER]
    call unguard
    mov ax, [saved_flags]
    cmp ax, [saved_x87]
    jne .fstp64_fail
    mov eax, [ENV_BEFORE + 12]
    cmp eax, [ENV_AFTER + 12]
    jne .fstp64_fail
    mov eax, [ENV_BEFORE + 16]
    cmp eax, [ENV_AFTER + 16]
    jne .fstp64_fail
    mov eax, [ENV_BEFORE + 20]
    cmp eax, [ENV_AFTER + 20]
    jne .fstp64_fail
    mov eax, [ENV_BEFORE + 24]
    cmp eax, [ENV_AFTER + 24]
    jne .fstp64_fail
    call check_common_unchanged
    test eax, eax
    jz .fstp64_fail
    ffree st0
    finit
    call pass_case
    jmp .fstp64_done
.fstp64_fail:
    mov esi, ROM_BASE + x87_pre_text
    call puts
    movzx eax, word [saved_x87]
    call puthex32
    mov esi, ROM_BASE + x87_post_text
    call puts
    mov eax, [saved_flags]
    call puthex32
    mov esi, ROM_BASE + mem_text
    call puts
    mov eax, [BOUNDARY - 6]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [BOUNDARY - 2]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [BOUNDARY + 2]
    call puthex32
    mov esi, ROM_BASE + ptr_text
    call puts
    mov eax, [ENV_BEFORE + 12]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [ENV_AFTER + 12]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [ENV_BEFORE + 20]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [ENV_AFTER + 20]
    call puthex32
    mov al, 10
    call putc
    finit
    call fail_case
.fstp64_done:

    mov esi, ROM_BASE + n_fstp32
    call begin_x87_case
    mov dword [x87_store_start], BOUNDARY
    mov dword [x87_store_len], 4
    mov dword [resume_eip], ROM_BASE + .fstp32_after
    call guard
.fstp32_fault:
    fstp dword [BOUNDARY]
.fstp32_after:
    OBSERVE_X87_CASE

    mov esi, ROM_BASE + n_fistp32
    call begin_x87_case
    mov dword [x87_store_start], BOUNDARY
    mov dword [x87_store_len], 4
    mov dword [resume_eip], ROM_BASE + .fistp32_after
    call guard
.fistp32_fault:
    fistp dword [BOUNDARY]
.fistp32_after:
    OBSERVE_X87_CASE

    mov esi, ROM_BASE + n_fstp80
    call begin_x87_case
    mov dword [x87_store_start], LOW_PAGE + 0xff8
    mov dword [x87_store_len], 10
    mov dword [resume_eip], ROM_BASE + .fstp80_after
    call guard
.fstp80_fault:
    fstp tword [LOW_PAGE + 0xff8]
.fstp80_after:
    OBSERVE_X87_CASE

    mov esi, ROM_BASE + n_fistp16
    call begin_x87_case
    mov dword [x87_store_start], LOW_PAGE + 0xfff
    mov dword [x87_store_len], 2
    mov dword [resume_eip], ROM_BASE + .fistp16_after
    call guard
.fistp16_fault:
    fistp word [LOW_PAGE + 0xfff]
.fistp16_after:
    OBSERVE_X87_CASE

    mov esi, ROM_BASE + n_fbstp
    call begin_x87_case
    mov dword [x87_store_start], LOW_PAGE + 0xff8
    mov dword [x87_store_len], 10
    mov dword [resume_eip], ROM_BASE + .fbstp_after
    call guard
.fbstp_fault:
    fbstp tword [LOW_PAGE + 0xff8]
.fbstp_after:
    OBSERVE_X87_CASE

    mov esi, ROM_BASE + n_fistp64
    call begin_x87_case
    mov dword [x87_store_start], LOW_PAGE + 0xffc
    mov dword [x87_store_len], 8
    mov dword [resume_eip], ROM_BASE + .fistp64_after
    call guard
.fistp64_fault:
    fistp qword [LOW_PAGE + 0xffc]
.fistp64_after:
    OBSERVE_X87_CASE

    mov esi, ROM_BASE + n_fnstenv
    call begin_x87_case
    mov dword [x87_store_start], LOW_PAGE + 0xff0
    mov dword [x87_store_len], 28
    mov dword [resume_eip], ROM_BASE + .fnstenv_after
    call guard
.fnstenv_fault:
    fnstenv [LOW_PAGE + 0xff0]
.fnstenv_after:
    OBSERVE_X87_CASE

    mov esi, ROM_BASE + n_fnsave
    call begin_x87_case
    mov dword [x87_store_start], LOW_PAGE + 0xfc0
    mov dword [x87_store_len], 108
    mov dword [resume_eip], ROM_BASE + .fnsave_after
    call guard
.fnsave_fault:
    fnsave [LOW_PAGE + 0xfc0]
.fnsave_after:
    OBSERVE_X87_CASE

    mov esi, ROM_BASE + n_fld64
    call begin_x87_case
    mov dword [x87_store_start], 0
    mov dword [x87_store_len], 0
    mov dword [resume_eip], ROM_BASE + .fld64_after
    call guard
.fld64_fault:
    fld qword [LOW_PAGE + 0xffc]
.fld64_after:
    COMPLETE_X87_CASE

    mov esi, ROM_BASE + n_fild64
    call begin_x87_case
    mov dword [x87_store_start], 0
    mov dword [x87_store_len], 0
    mov dword [resume_eip], ROM_BASE + .fild64_after
    call guard
.fild64_fault:
    fild qword [LOW_PAGE + 0xffc]
.fild64_after:
    COMPLETE_X87_CASE

    mov esi, ROM_BASE + n_fbld
    call begin_x87_case
    mov dword [x87_store_start], 0
    mov dword [x87_store_len], 0
    mov dword [resume_eip], ROM_BASE + .fbld_after
    call guard
.fbld_fault:
    fbld tword [LOW_PAGE + 0xff8]
.fbld_after:
    COMPLETE_X87_CASE

    ; The first nine BCD bytes are present and only the sign byte faults. Conversion must not
    ; begin publishing x87 state before that final input byte has been acquired.
    mov esi, ROM_BASE + n_fbld_sign
    call begin_x87_case
    mov dword [x87_store_start], 0
    mov dword [x87_store_len], 0
    mov dword [resume_eip], ROM_BASE + .fbld_sign_after
    call guard
.fbld_sign_fault:
    fbld tword [LOW_PAGE + 0xff7]
.fbld_sign_after:
    COMPLETE_X87_CASE

    mov esi, ROM_BASE + n_fldenv
    call begin_x87_case
    mov dword [x87_store_start], 0
    mov dword [x87_store_len], 0
    mov dword [resume_eip], ROM_BASE + .fldenv_after
    call guard
.fldenv_fault:
    fldenv [LOW_PAGE + 0xff0]
.fldenv_after:
    COMPLETE_X87_CASE

    mov esi, ROM_BASE + n_frstor
    call begin_x87_case
    mov dword [x87_store_start], 0
    mov dword [x87_store_len], 0
    mov dword [resume_eip], ROM_BASE + .frstor_after
    call guard
.frstor_fault:
    frstor [LOW_PAGE + 0xfc0]
.frstor_after:
    COMPLETE_X87_CASE

    mov esi, ROM_BASE + n_fadd64
    call begin_x87_case
    mov dword [x87_store_start], 0
    mov dword [x87_store_len], 0
    mov dword [resume_eip], ROM_BASE + .fadd64_after
    call guard
.fadd64_fault:
    fadd qword [LOW_PAGE + 0xffc]
.fadd64_after:
    COMPLETE_X87_CASE

    mov esi, ROM_BASE + n_x87_ud_mem
    call begin_x87_case
    mov dword [expected_vector], 6
    mov dword [x87_store_start], 0
    mov dword [x87_store_len], 0
    mov dword [resume_eip], ROM_BASE + .x87_ud_mem_after
.x87_ud_mem_fault:
    db 0xd9, 0x0d                    ; reserved D9 /1 memory form
    dd SAFE_SOURCE
.x87_ud_mem_after:
    COMPLETE_X87_CASE

    mov esi, ROM_BASE + n_x87_ud_reg
    call begin_x87_case
    mov dword [expected_vector], 6
    mov dword [x87_store_start], 0
    mov dword [x87_store_len], 0
    mov dword [resume_eip], ROM_BASE + .x87_ud_reg_after
.x87_ud_reg_fault:
    db 0xd9, 0xd1                    ; reserved register encoding
.x87_ud_reg_after:
    COMPLETE_X87_CASE

    ; From here on the faulting instruction runs at CPL3. #PF changes privilege and uses ESP0/SS0
    ; from the TSS, leaving the user stack untouched for inspection.
    mov esi, ROM_BASE + n_pushad
    call begin_stack_case
    mov dword [user_stack], GUARD_PAGE + 0x10
    mov dword [user_entry], ROM_BASE + user_pushad
    mov dword [resume_eip], ROM_BASE + user_pushad_after
    mov dword [ring0_resume], ROM_BASE + .pushad_ring0
    call guard_low
    jmp enter_user
.pushad_ring0:
    call unguard_low
    call observe_stack_case
    jmp .pushad_done
    cmp dword [fault_count], 1
    jne .pushad_fail
    cmp dword [fault_cr2], LOW_PAGE + 0xff0
    jne .pushad_fail
    cmp dword [observed_sp], GUARD_PAGE + 0x10
    jne .pushad_fail
    cmp dword [observed_eax], 0x11111111
    jne .pushad_fail
    cmp dword [observed_ecx], 0x22222222
    jne .pushad_fail
    cmp dword [observed_edx], 0x33333333
    jne .pushad_fail
    cmp dword [observed_ebx], 0x44444444
    jne .pushad_fail
    cmp dword [observed_bp], 0x55555555
    jne .pushad_fail
    cmp dword [observed_esi], 0x66666666
    jne .pushad_fail
    cmp dword [observed_edi], 0x77777777
    jne .pushad_fail
    ; 386-family PUSHA microcode traverses the completed frame bottom-up. The first access is the
    ; EDI slot at 0x20ff0, so this placement faults before any of the nominal pushes become visible.
    cmp dword [GUARD_PAGE + 0x0c], 0xa5a5a5a5
    jne .pushad_fail
    cmp dword [GUARD_PAGE + 0x08], 0xa5a5a5a5
    jne .pushad_fail
    cmp dword [GUARD_PAGE + 0x04], 0xa5a5a5a5
    jne .pushad_fail
    cmp dword [GUARD_PAGE + 0x00], 0xa5a5a5a5
    jne .pushad_fail
    cmp dword [LOW_PAGE + 0xffc], 0xa5a5a5a5
    jne .pushad_fail
    call pass_case
    jmp .pushad_done
.pushad_fail:
    call fail_case
.pushad_done:

    ; Same-privilege far CALL pushes CS first and return EIP second. The second push faults; the
    ; restored user ESP coexists with the already-written CS image below it.
    mov esi, ROM_BASE + n_far_call
    call begin_stack_case
    mov dword [user_stack], GUARD_PAGE + 4
    mov dword [user_entry], ROM_BASE + user_far_call
    mov dword [resume_eip], ROM_BASE + user_far_call_after
    mov dword [ring0_resume], ROM_BASE + .far_call_ring0
    call guard_low
    jmp enter_user
.far_call_ring0:
    call unguard_low
    cmp dword [fault_count], 1
    jne .far_call_fail
    cmp dword [fault_cr2], LOW_PAGE + 0xffc
    jne .far_call_fail
    cmp dword [observed_sp], GUARD_PAGE + 4
    jne .far_call_fail
    cmp word [GUARD_PAGE], USER_CODE_SEL
    jne .far_call_fail
    cmp dword [LOW_PAGE + 0xffc], 0xa5a5a5a5
    jne .far_call_fail
    call pass_case
    jmp .far_call_done
.far_call_fail:
    call fail_case
.far_call_done:

    ; ENTER is the counterexample to "sequential until fault": Pentium specifies a validation of
    ; the final allocated SP. That validation faults before any of the otherwise-earlier pushes.
    mov esi, ROM_BASE + n_enter
    call begin_stack_case
    mov dword [SAFE_SOURCE], 0x12345678
    mov dword [user_stack], GUARD_PAGE + 0x0c
    mov dword [user_entry], ROM_BASE + user_enter
    mov dword [resume_eip], ROM_BASE + user_enter_after
    mov dword [ring0_resume], ROM_BASE + .enter_ring0
    call guard_low
    jmp enter_user
.enter_ring0:
    call unguard_low
    call observe_stack_case
    jmp .enter_done
    cmp dword [fault_count], 1
    jne .enter_fail
    cmp dword [fault_cr2], LOW_PAGE + 0xff8
    jne .enter_fail
    cmp dword [observed_sp], GUARD_PAGE + 0x0c
    jne .enter_fail
    cmp dword [observed_bp], SAFE_SOURCE + 4
    jne .enter_fail
    cmp dword [GUARD_PAGE + 0x00], 0xa5a5a5a5
    jne .enter_fail
    cmp dword [GUARD_PAGE + 0x04], 0xa5a5a5a5
    jne .enter_fail
    cmp dword [GUARD_PAGE + 0x08], 0xa5a5a5a5
    jne .enter_fail
    call pass_case
    jmp .enter_done
.enter_fail:
    call fail_case
.enter_done:

    ; A same-CPL interrupt frame is a sequence of architectural writes. The third push faults;
    ; EFLAGS and CS already written below the restored user ESP must remain visible.
    mov esi, ROM_BASE + n_int_frame
    call begin_stack_case
    mov dword [user_stack], GUARD_PAGE + 8
    mov dword [user_entry], ROM_BASE + user_int81
    mov dword [resume_eip], ROM_BASE + user_int81_after
    mov dword [ring0_resume], ROM_BASE + .int_frame_ring0
    call guard_low
    jmp enter_user
.int_frame_ring0:
    call unguard_low
    cmp dword [fault_count], 1
    jne .int_frame_fail
    cmp dword [fault_vector], 14
    jne .int_frame_fail
    cmp dword [fault_cr2], LOW_PAGE + 0xffc
    jne .int_frame_fail
    cmp dword [observed_sp], GUARD_PAGE + 8
    jne .int_frame_fail
    cmp dword [GUARD_PAGE + 4], 2
    jne .int_frame_fail
    cmp word [GUARD_PAGE], USER_CODE_SEL
    jne .int_frame_fail
    cmp dword [LOW_PAGE + 0xffc], 0xa5a5a5a5
    jne .int_frame_fail
    call pass_case
    jmp .int_frame_done
.int_frame_fail:
    call fail_case
.int_frame_done:

    ; A contributory #GP adds an error-code push after EFLAGS/CS/EIP. Make that fourth write fault;
    ; nested #PF delivery must retain the three completed frame writes and restart the original MOV.
    mov esi, ROM_BASE + n_gp_frame
    call begin_stack_case
    mov dword [user_stack], GUARD_PAGE + 0x0c
    mov dword [user_entry], ROM_BASE + user_gp
    mov dword [resume_eip], ROM_BASE + user_gp_after
    mov dword [ring0_resume], ROM_BASE + .gp_frame_ring0
    call guard_low
    jmp enter_user
.gp_frame_ring0:
    call unguard_low
    cmp dword [fault_count], 1
    jne .gp_frame_fail
    cmp dword [fault_vector], 14
    jne .gp_frame_fail
    cmp dword [fault_cr2], LOW_PAGE + 0xffc
    jne .gp_frame_fail
    cmp dword [observed_sp], GUARD_PAGE + 0x0c
    jne .gp_frame_fail
    cmp dword [GUARD_PAGE + 8], 0x00010002 ; fault-class exception frames set RF
    jne .gp_frame_fail
    cmp word [GUARD_PAGE + 4], USER_CODE_SEL
    jne .gp_frame_fail
    cmp dword [GUARD_PAGE], ROM_BASE + user_gp_fault
    jne .gp_frame_fail
    cmp dword [LOW_PAGE + 0xffc], 0xa5a5a5a5
    jne .gp_frame_fail
    call pass_case
    jmp .gp_frame_done
.gp_frame_fail:
    mov esi, ROM_BASE + frame_text
    call puts
    mov eax, [observed_sp]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [GUARD_PAGE]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [GUARD_PAGE + 4]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [GUARD_PAGE + 8]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [LOW_PAGE + 0xffc]
    call puthex32
    mov al, 10
    call putc
    call fail_case
.gp_frame_done:

    ; Same-level IRETD reads EIP and CS successfully, then faults fetching EFLAGS. Architectural
    ; CS:EIP/ESP must still be the instruction-entry image when #PF is delivered.
    mov esi, ROM_BASE + n_iret_read
    call begin_stack_case
    mov dword [LOW_PAGE + 0xff8], ROM_BASE + user_iret_target
    mov dword [LOW_PAGE + 0xffc], USER_CODE_SEL
    mov dword [user_stack], LOW_PAGE + 0xff8
    mov dword [user_entry], ROM_BASE + user_iret
    mov dword [resume_eip], ROM_BASE + user_iret_after
    mov dword [ring0_resume], ROM_BASE + .iret_read_ring0
    call guard
    jmp enter_user
.iret_read_ring0:
    call unguard
    cmp dword [fault_count], 1
    jne .iret_read_fail
    cmp dword [fault_vector], 14
    jne .iret_read_fail
    cmp dword [fault_cr2], GUARD_PAGE
    jne .iret_read_fail
    cmp dword [observed_sp], LOW_PAGE + 0xff8
    jne .iret_read_fail
    call pass_case
    jmp .iret_read_done
.iret_read_fail:
    call fail_case
.iret_read_done:

    ; RETF is the two-field analogue: EIP is readable, CS faults in the upper page, and neither
    ; the temporary pop nor control transfer may become architectural.
    mov esi, ROM_BASE + n_retf_read
    call begin_stack_case
    mov dword [LOW_PAGE + 0xffc], ROM_BASE + user_retf_target
    mov dword [user_stack], LOW_PAGE + 0xffc
    mov dword [user_entry], ROM_BASE + user_retf
    mov dword [resume_eip], ROM_BASE + user_retf_after
    mov dword [ring0_resume], ROM_BASE + .retf_read_ring0
    call guard
    jmp enter_user
.retf_read_ring0:
    call unguard
    cmp dword [fault_count], 1
    jne .retf_read_fail
    cmp dword [fault_vector], 14
    jne .retf_read_fail
    cmp dword [fault_cr2], GUARD_PAGE
    jne .retf_read_fail
    cmp dword [observed_sp], LOW_PAGE + 0xffc
    jne .retf_read_fail
    call pass_case
    jmp .retf_read_done
.retf_read_fail:
    call fail_case
.retf_read_done:

    ; A successful read uses both paging levels: both Accessed bits set, while the leaf Dirty bit
    ; remains clear.  PDE.D is ignored in legacy 4 KiB paging and must not be synthesized.
    mov esi, ROM_BASE + n_ad_read
    call begin_case
    call reset_walk_map
    mov dword [WALK_BACKING], 0x13579bdf
    mov eax, [WALK_LINEAR]
    cmp eax, 0x13579bdf
    jne .ad_read_fail
    cmp dword [fault_count], 0
    jne .ad_read_fail
    mov eax, [WALK_PDE]
    and eax, 0x60
    cmp eax, 0x20
    jne .ad_read_fail
    mov eax, [WALK_PTE]
    and eax, 0x60
    cmp eax, 0x20
    jne .ad_read_fail
    call pass_case
    jmp .ad_read_done
.ad_read_fail:
    call print_ad_state
    call fail_case
.ad_read_done:

    ; A successful write sets Accessed at both levels and Dirty only in the final PTE.
    mov esi, ROM_BASE + n_ad_write
    call begin_case
    call reset_walk_map
    mov dword [WALK_LINEAR], 0x2468ace0
    cmp dword [WALK_BACKING], 0x2468ace0
    jne .ad_write_fail
    cmp dword [fault_count], 0
    jne .ad_write_fail
    mov eax, [WALK_PDE]
    and eax, 0x60
    cmp eax, 0x20
    jne .ad_write_fail
    mov eax, [WALK_PTE]
    and eax, 0x60
    cmp eax, 0x60
    jne .ad_write_fail
    call pass_case
    jmp .ad_write_done
.ad_write_fail:
    call print_ad_state
    call fail_case
.ad_write_done:

    ; Bochs' Pentium model leaves both A bits clear here while QEMU's sets PDE.A. Preserve the
    ; disagreement as a characterization record while Jocasta keeps the cheaper leave-clear path.
    mov esi, ROM_BASE + n_ad_np_pte
    call begin_case
    call reset_walk_map
    and dword [WALK_PTE], 0xfffffffe
    invlpg [WALK_LINEAR]
    mov dword [resume_eip], ROM_BASE + .ad_np_pte_after
.ad_np_pte_fault:
    mov eax, [WALK_LINEAR]
.ad_np_pte_after:
    mov esi, ROM_BASE + n_ad_np_pte
    call puts
    mov esi, ROM_BASE + observe_text
    call puts
    call print_ad_state
.ad_np_pte_done:

    ; Intel explicitly makes A-bit state on a protection #PF model-specific.  Keep this as a
    ; characterization record rather than silently blessing Jocasta's current ordering.  A real
    ; Pentium run can promote the observed PDE/PTE state into a conformance assertion.
    mov esi, ROM_BASE + n_ad_wp_char
    call begin_case
    call reset_walk_map
    and dword [WALK_PTE], 0xfffffffd ; present but read-only; CR0.WP makes ring-0 writes fault
    invlpg [WALK_LINEAR]
    mov dword [resume_eip], ROM_BASE + .ad_wp_char_after
.ad_wp_char_fault:
    mov dword [WALK_LINEAR], 0xdeadbeef
.ad_wp_char_after:
    mov esi, ROM_BASE + n_ad_wp_char
    call puts
    mov esi, ROM_BASE + observe_text
    call puts
    call print_ad_state
    call reset_walk_map

    ; Loading a valid data descriptor sets its Accessed bit after all qualification succeeds.
    mov esi, ROM_BASE + n_desc_a_success
    call begin_case
    mov byte [TEST_GDT + TEST_DATA_SEL + 5], 0x92
    lgdt [ROM_BASE + test_gdt_ptr]
    mov ax, TEST_DATA_SEL
    mov ds, ax
    cmp dword [fault_count], 0
    jne .desc_a_success_fail
    mov ax, ds
    cmp ax, TEST_DATA_SEL
    jne .desc_a_success_fail
    cmp byte [TEST_GDT + TEST_DATA_SEL + 5], 0x93
    jne .desc_a_success_fail
    mov ax, DATA_SEL
    mov ds, ax
    lgdt [ROM_BASE + ram_gdt_ptr]
    call pass_case
    jmp .desc_a_success_done
.desc_a_success_fail:
    or dword [TEST_GDT_PTE], 2
    invlpg [TEST_GDT]
    mov ax, DATA_SEL
    mov ds, ax
    lgdt [ROM_BASE + ram_gdt_ptr]
    call print_desc_state
    call fail_case
.desc_a_success_done:

    ; If the implicit locked write of descriptor.A faults, the selector/cache load has not
    ; committed. The prior DS remains visible and the descriptor byte remains unmodified.
    mov esi, ROM_BASE + n_desc_a_fault
    call begin_case
    mov byte [TEST_GDT + TEST_DATA_SEL + 5], 0x92
    lgdt [ROM_BASE + test_gdt_ptr]
    and dword [TEST_GDT_PTE], 0xfffffffd
    invlpg [TEST_GDT]
    mov dword [resume_eip], ROM_BASE + .desc_a_fault_after
    mov ax, TEST_DATA_SEL
.desc_a_fault_insn:
    mov ds, ax
.desc_a_fault_after:
    or dword [TEST_GDT_PTE], 2
    invlpg [TEST_GDT]
    lgdt [ROM_BASE + ram_gdt_ptr]
    cmp dword [fault_count], 1
    jne .desc_a_fault_fail
    cmp dword [fault_cr2], TEST_GDT + TEST_DATA_SEL + 5
    jne .desc_a_fault_fail
    mov ax, ds
    cmp ax, DATA_SEL
    jne .desc_a_fault_fail
    cmp byte [TEST_GDT + TEST_DATA_SEL + 5], 0x92
    jne .desc_a_fault_fail
    call pass_case
    jmp .desc_a_fault_done
.desc_a_fault_fail:
    call print_desc_state
    call fail_case
.desc_a_fault_done:

    ; Put the first incoming state field on a missing second page and record whether the outgoing
    ; TSS save retired before the incoming read fault. Emulator models disagree about a whole-span
    ; preflight; unlike a same-core unit test, this binary records that seam portably.
    mov esi, ROM_BASE + n_task_tss_preflight
    call begin_case
    mov edi, TSS + 0x20
    mov eax, 0xcccccccc
    mov ecx, (0x60 - 0x20) / 4
    rep stosd
    mov dword [resume_eip], ROM_BASE + .task_tss_preflight_after
    and dword [TASK_GUARD_PTE], 0xfffffffe
    invlpg [TASK_GUARD_PAGE]
    mov eax, 0x11223344
.task_tss_preflight_fault:
    jmp TSS2_SEL:0
.task_tss_preflight_after:
    or dword [TASK_GUARD_PTE], 1
    invlpg [TASK_GUARD_PAGE]
    mov esi, ROM_BASE + n_task_tss_preflight
    call puts
    mov esi, ROM_BASE + observe_text
    call puts
    call print_task_state
    jmp .task_tss_preflight_done
.task_unreached:
    mov esi, ROM_BASE + task_unreached_text
    call puts
    jmp .finish_fail
.task_tss_preflight_done:

    ; Install an alternate current TSS whose save image straddles a page, remove its last page, and
    ; observe which earlier outgoing fields retire before the fault.
    mov esi, ROM_BASE + n_task_out_preflight
    call begin_case
    mov byte [RAM_GDT + TSS_OUT_SEL + 5], 0x89
    mov ax, TSS_OUT_SEL
    ltr ax
    mov edi, TSS_OUT + 0x20
    mov eax, 0xcccccccc
    mov ecx, 0x3e / 4
    rep stosd
    mov word [TSS_OUT + 0x20 + 0x3c], 0xcccc
    mov dword [resume_eip], ROM_BASE + .task_out_preflight_after
    and dword [TASK_OUT_PTE], 0xfffffffe
    invlpg [TASK_OUT_GUARD]
    mov eax, 0x11223344
.task_out_preflight_fault:
    jmp TSS2_SEL:0
.task_out_preflight_after:
    or dword [TASK_OUT_PTE], 1
    invlpg [TASK_OUT_GUARD]
    mov esi, ROM_BASE + n_task_out_preflight
    call puts
    mov esi, ROM_BASE + observe_text
    call puts
    call print_task_out_state
    ; LTR does not release the prior descriptor. Restore the harness TR explicitly now that the
    ; observation is complete, leaving both descriptors in their normal available/busy states.
    and byte [RAM_GDT + TSS_SEL + 5], 0xfd
    mov ax, TSS_SEL
    ltr ax
    and byte [RAM_GDT + TSS_OUT_SEL + 5], 0xfd
.task_out_preflight_done:

    ; Busy-bit changes are implicit supervisor writes. Make the working GDT read-only and record
    ; which descriptor byte is claimed first, plus whether any outgoing-TSS or Busy mutation
    ; escaped before the #PF.
    mov esi, ROM_BASE + n_task_busy_preflight
    call begin_case
    mov byte [TASK_GDT + TSS_SEL + 5], 0x8b
    mov byte [TASK_GDT + TSS2_SEL + 5], 0x89
    lgdt [ROM_BASE + task_gdt_ptr]
    mov edi, TSS + 0x20
    mov eax, 0xcccccccc
    mov ecx, 0x3e / 4
    rep stosd
    mov word [TSS + 0x20 + 0x3c], 0xcccc
    mov dword [resume_eip], ROM_BASE + .task_busy_preflight_after
    and dword [TASK_GDT_PTE], 0xfffffffd
    invlpg [TASK_GDT]
    mov eax, 0x11223344
.task_busy_preflight_fault:
    jmp TSS2_SEL:0
.task_busy_preflight_after:
    or dword [TASK_GDT_PTE], 2
    invlpg [TASK_GDT]
    lgdt [ROM_BASE + ram_gdt_ptr]
    mov esi, ROM_BASE + n_task_busy_preflight
    call puts
    mov esi, ROM_BASE + observe_text
    call puts
    call print_task_busy_state
.task_busy_preflight_done:

    ; CALL/INT task switches also write the old TR selector into the incoming TSS backlink. Make
    ; that page read-only while leaving the fixed image readable and characterize its write-intent
    ; access relative to the outgoing save and Busy transition.
    mov esi, ROM_BASE + n_task_backlink_preflight
    call begin_case
    mov byte [RAM_GDT + TSS_SEL + 5], 0x8b
    mov byte [RAM_GDT + TSS2_SEL + 5], 0x89
    mov word [TSS2], 0
    mov edi, TSS + 0x20
    mov eax, 0xcccccccc
    mov ecx, 0x3e / 4
    rep stosd
    mov word [TSS + 0x20 + 0x3c], 0xcccc
    mov dword [resume_eip], ROM_BASE + .task_backlink_preflight_after
    and dword [TASK_BACKLINK_PTE], 0xfffffffd
    invlpg [TSS2]
    mov eax, 0x11223344
.task_backlink_preflight_fault:
    call TSS2_SEL:0
.task_backlink_preflight_after:
    or dword [TASK_BACKLINK_PTE], 2
    invlpg [TSS2]
    mov esi, ROM_BASE + n_task_backlink_preflight
    call puts
    mov esi, ROM_BASE + observe_text
    call puts
    call print_task_backlink_state
.task_backlink_preflight_done:

    mov esi, ROM_BASE + summary
    call puts
    mov eax, [pass_count]
    call puthex32
    mov esi, ROM_BASE + failed
    call puts
    mov eax, [fail_count]
    call puthex32
    mov al, 10
    call putc
    cmp dword [fail_count], 0
    jne .finish_fail
    mov al, 0xff
    jmp .finish_status
.finish_fail:
    mov al, 0xfe
.finish_status:
    mov dx, 0x190
    out dx, al
.halt:
    cli
    hlt
    jmp .halt

; Build an outer-privilege IRET frame. Each test supplies its entry and initial ESP in STATE; the
; ring-0 return continuation is reached by the DPL3 INT 80h gate rather than by returning here.
enter_user:
    push dword USER_DATA_SEL
    push dword [user_stack]
    pushfd
    and dword [esp], 0xfffffdff       ; keep maskable IRQs disabled in the isolated test guest
    push dword USER_CODE_SEL
    push dword [user_entry]
    iretd

user_pushad:
    LOAD_USER_SEGMENTS
    mov eax, 0x11111111
    mov ecx, 0x22222222
    mov edx, 0x33333333
    mov ebx, 0x44444444
    mov ebp, 0x55555555
    mov esi, 0x66666666
    mov edi, 0x77777777
    pushad
user_pushad_after:
    mov [observed_sp], esp
    mov [observed_eax], eax
    mov [observed_ecx], ecx
    mov [observed_edx], edx
    mov [observed_ebx], ebx
    mov [observed_bp], ebp
    mov [observed_esi], esi
    mov [observed_edi], edi
    int 0x80
    ud2

user_far_call:
    LOAD_USER_SEGMENTS
    call USER_CODE_SEL:(ROM_BASE + user_far_target)
user_far_call_after:
    mov [observed_sp], esp
    int 0x80
    ud2
user_far_target:
    ud2

user_enter:
    LOAD_USER_SEGMENTS
    mov ebp, SAFE_SOURCE + 4
    enter 8, 2
user_enter_after:
    mov [observed_sp], esp
    mov [observed_bp], ebp
    int 0x80
    ud2

user_int81:
    LOAD_USER_SEGMENTS
    push dword 2
    popfd
    int 0x81
user_int81_after:
    mov [observed_sp], esp
    int 0x80
    ud2
user_int81_target:
    ud2

user_gp:
    LOAD_USER_SEGMENTS
    push dword 2
    popfd
    mov ax, 0x30                    ; just beyond the writable GDT: #GP(selector)
user_gp_fault:
    mov ds, ax
user_gp_after:
    mov [observed_sp], esp
    int 0x80
    ud2
user_gp_target:
    ud2

user_iret:
    LOAD_USER_SEGMENTS
    iretd
user_iret_after:
    mov [observed_sp], esp
    int 0x80
    ud2
user_iret_target:
    ud2

user_retf:
    LOAD_USER_SEGMENTS
    retf
user_retf_after:
    mov [observed_sp], esp
    int 0x80
    ud2
user_retf_target:
    ud2

; #PF stack on entry: error, EIP, CS, EFLAGS.  Preserve every GPR so the case can inspect the exact
; interrupted state, replace only the saved EIP with the per-case continuation, then discard the
; error code.  No repair/retry is performed: this ROM characterizes the first fault boundary.
pf_handler:
    pushad
    mov dword [fault_vector], 14
    str ax
    mov [observed_tr], ax
    mov eax, cr3
    mov [observed_cr3], eax
    mov eax, [esp + 36]
    mov [observed_eip], eax
    cmp dword [fault_count], 0
    jne .no_trace
    mov esi, ROM_BASE + pf_trace
    call puts
    mov eax, [esp + 36]
    call puthex32
    mov al, '>'
    call putc
    mov eax, [resume_eip]
    call puthex32
    mov al, 10
    call putc
.no_trace:
    mov eax, cr2
    mov [fault_cr2], eax
    inc dword [fault_count]
    mov eax, [resume_eip]
    mov [esp + 36], eax
    popad
    add esp, 4
    iretd

; #UD has no error code, so after PUSHAD its saved EIP is four bytes earlier than #PF's. This
; handler supports mutation-order tests for reserved encodings without conflating them with #PF.
ud_handler:
    pushad
    mov dword [fault_vector], 6
    inc dword [fault_count]
    mov eax, [resume_eip]
    mov [esp + 32], eax
    popad
    iretd

; INT 80h has already switched to ESP0. Abandon its outer-privilege return frame and resume the
; ring-0 harness at the case-selected continuation.
ring0_return_handler:
    mov ax, DATA_SEL
    mov ds, ax
    mov es, ax
    mov fs, ax
    mov gs, ax
    mov esp, STACK_TOP
    jmp dword [ring0_resume]

fatal_handler:
    mov esi, ROM_BASE + unexpected
    call puts
.fatal_halt:
    cli
    hlt
    jmp .fatal_halt

guard:
    and dword [GUARD_PTE], 0xfffffffe
    invlpg [GUARD_PAGE]
    ret

unguard:
    or dword [GUARD_PTE], 1
    invlpg [GUARD_PAGE]
    ret

guard_low:
    and dword [LOW_PTE], 0xfffffffe
    invlpg [LOW_PAGE]
    ret

unguard_low:
    or dword [LOW_PTE], 1
    invlpg [LOW_PAGE]
    ret

; Restore an uncached, writable, user mapping with all observed A/D bits clear.  Inspection and
; setup occur through PDE0, so they cannot themselves touch WALK_PDE/WALK_PTE architecturally.
reset_walk_map:
    mov dword [WALK_PDE], WALK_PT | 7
    mov dword [WALK_PTE], WALK_BACKING | 7
    invlpg [WALK_LINEAR]
    ret

print_ad_state:
    mov esi, ROM_BASE + ad_text
    call puts
    mov eax, [WALK_PDE]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [WALK_PTE]
    call puthex32
    mov al, 10
    call putc
    ret

print_desc_state:
    mov esi, ROM_BASE + desc_text
    call puts
    xor eax, eax
    mov ax, ds
    call puthex32
    mov al, ':'
    call putc
    movzx eax, byte [TEST_GDT + TEST_DATA_SEL + 5]
    call puthex32
    mov al, 10
    call putc
    ret

print_task_state:
    mov esi, ROM_BASE + task_text
    call puts
    mov eax, [fault_count]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [fault_cr2]
    call puthex32
    mov al, ':'
    call putc
    movzx eax, word [observed_tr]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [observed_cr3]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [observed_eip]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [TSS + 0x20]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [TSS + 0x28]
    call puthex32
    mov al, 10
    call putc
    ret

print_task_out_state:
    mov esi, ROM_BASE + task_text
    call puts
    mov eax, [fault_count]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [fault_cr2]
    call puthex32
    mov al, ':'
    call putc
    movzx eax, word [observed_tr]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [observed_cr3]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [observed_eip]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [TSS_OUT + 0x20]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [TSS_OUT + 0x28]
    call puthex32
    mov al, 10
    call putc
    ret

print_task_busy_state:
    call print_task_state
    mov esi, ROM_BASE + busy_text
    call puts
    movzx eax, byte [TASK_GDT + TSS_SEL + 5]
    call puthex32
    mov al, ':'
    call putc
    movzx eax, byte [TASK_GDT + TSS2_SEL + 5]
    call puthex32
    mov al, 10
    call putc
    ret

print_task_backlink_state:
    call print_task_state
    mov esi, ROM_BASE + backlink_text
    call puts
    movzx eax, byte [RAM_GDT + TSS_SEL + 5]
    call puthex32
    mov al, ':'
    call putc
    movzx eax, byte [RAM_GDT + TSS2_SEL + 5]
    call puthex32
    mov al, ':'
    call putc
    movzx eax, word [TSS2]
    call puthex32
    mov al, 10
    call putc
    ret

; Set a wide region around the boundary to a recognizable value while both pages are present.
; FSAVE is the largest current operand (108 bytes); 128 bytes on either side leaves room for it.
fill_boundary:
    call unguard
    mov edi, LOW_PAGE + 0xf80
    mov ecx, 0x100
    mov al, 0xa5
    rep stosb
    ret

begin_case:
    mov [case_name], esi
    call puts
    mov esi, ROM_BASE + run_text
    call puts
    mov dword [fault_count], 0
    mov dword [fault_cr2], 0
    mov dword [fault_vector], 0
    call fill_boundary
    ret

; Establish a nontrivial x87 recovery image. FNSTENV records the pointer baseline but masks the
; control word, so restore a deliberately non-default CW afterward; a faulting FSTENV/FSAVE must
; not leave that mask/init side effect behind.
begin_x87_case:
    call begin_case
    mov dword [expected_vector], 14
    fninit
.baseline:
    fld1
    mov word [x87_saved_cw], 0x037e
    fldcw [x87_saved_cw]
    fst qword [X87_VALUE_BEFORE]
    fnstenv [ENV_BEFORE]
    fldcw [x87_saved_cw]             ; FNSTENV masks exceptions; restore the test image
    fnstsw [saved_x87]
    ret

; EAX=1 iff a restartable scalar x87 load or reserved encoding faulted without changing the x87
; image. Split stores and environment transfers use observe_x87_case instead: Pentium permits
; partial retirement there and the unresolved model differences remain recorded.
finish_x87_case:
    fnstsw ax
    movzx eax, ax
    mov [saved_flags], eax
    fnstcw [x87_post_cw]
    fnstenv [ENV_AFTER]
    fst qword [X87_VALUE_AFTER]
    call unguard
    xor eax, eax
    cmp dword [fault_count], 1
    jne .done
    mov edx, [fault_vector]
    cmp edx, [expected_vector]
    jne .done
    cmp edx, 14
    jne .not_pf
    cmp dword [fault_cr2], GUARD_PAGE
    jne .done
.not_pf:
    mov dx, [saved_flags]
    cmp dx, [saved_x87]
    jne .done
    mov dx, [x87_post_cw]
    cmp dx, [x87_saved_cw]
    jne .done
    mov edx, [ENV_BEFORE + 12]
    cmp edx, [ENV_AFTER + 12]
    jne .done
    mov edx, [ENV_BEFORE + 16]
    cmp edx, [ENV_AFTER + 16]
    jne .done
    mov edx, [ENV_BEFORE + 20]
    cmp edx, [ENV_AFTER + 20]
    jne .done
    mov edx, [ENV_BEFORE + 24]
    cmp edx, [ENV_AFTER + 24]
    jne .done
    mov edx, [X87_VALUE_BEFORE]
    cmp edx, [X87_VALUE_AFTER]
    jne .done
    mov edx, [X87_VALUE_BEFORE + 4]
    cmp edx, [X87_VALUE_AFTER + 4]
    jne .done
    mov esi, [x87_store_start]
    mov ecx, [x87_store_len]
    test ecx, ecx
    jz .passed
.byte:
    cmp byte [esi], 0xa5
    jne .done
    inc esi
    loop .byte
.passed:
    mov eax, 1
.done:
    ret

; Intel documents that Pentium x87 operands split across pages can expose completed earlier
; memory pieces, but does not define one universal split/update sequence. Bochs and QEMU also
; disagree about pointer and environment publication. Capture the entire seam without turning an
; emulator's current answer into a false conformance assertion.
observe_x87_case:
    fnstsw ax
    movzx eax, ax
    mov [saved_flags], eax
    fnstcw [x87_post_cw]
    fnstenv [ENV_AFTER]
    call unguard
    mov esi, [case_name]
    call puts
    mov esi, ROM_BASE + observe_text
    call puts
    mov esi, ROM_BASE + fault_text
    call puts
    mov eax, [fault_count]
    call puthex32
    mov esi, ROM_BASE + cr2_text
    call puts
    mov eax, [fault_cr2]
    call puthex32
    mov esi, ROM_BASE + x87_post_text
    call puts
    mov eax, [saved_flags]
    call puthex32
    mov al, ':'
    call putc
    movzx eax, word [x87_post_cw]
    call puthex32
    mov esi, ROM_BASE + ptr_text
    call puts
    mov eax, [ENV_AFTER + 12]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [ENV_AFTER + 20]
    call puthex32
    mov esi, [x87_store_start]
    test esi, esi
    jz .newline
    mov esi, ROM_BASE + mem_text
    call puts
    mov esi, [x87_store_start]
    mov eax, [esi]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [esi + 4]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [esi + 8]
    call puthex32
.newline:
    mov al, 10
    call putc
    ret

observe_stack_case:
    mov esi, [case_name]
    call puts
    mov esi, ROM_BASE + observe_text
    call puts
    mov esi, ROM_BASE + fault_text
    call puts
    mov eax, [fault_count]
    call puthex32
    mov esi, ROM_BASE + cr2_text
    call puts
    mov eax, [fault_cr2]
    call puthex32
    mov esi, ROM_BASE + stack_obs_text
    call puts
    mov eax, [observed_sp]
    call puthex32
    mov al, ':'
    call putc
    mov eax, [observed_bp]
    call puthex32
    mov esi, LOW_PAGE + 0xff0
    mov ecx, 8
.dword:
    mov al, ':'
    call putc
    mov eax, [esi]
    call puthex32
    add esi, 4
    loop .dword
    mov al, 10
    call putc
    ret

observe_fault_case:
    or dword [GUARD_PTE], 3
    invlpg [GUARD_PAGE]
    mov esi, [case_name]
    call puts
    mov esi, ROM_BASE + observe_text
    call puts
    mov esi, ROM_BASE + fault_text
    call puts
    mov eax, [fault_count]
    call puthex32
    mov esi, ROM_BASE + cr2_text
    call puts
    mov eax, [fault_cr2]
    call puthex32
    mov al, 10
    call putc
    ret

begin_stack_case:
    mov [case_name], esi
    call puts
    mov esi, ROM_BASE + run_text
    call puts
    mov dword [fault_count], 0
    mov dword [fault_cr2], 0
    call unguard_low
    call unguard
    mov edi, LOW_PAGE + 0xfe0
    mov ecx, 0x40
    mov al, 0xa5
    rep stosb
    ret

; EAX=1 iff the case raised exactly one #PF at the guard page and did not mutate any of the 16
; bytes surrounding the straddling operand.
check_common_unchanged:
    xor eax, eax
    cmp dword [fault_count], 1
    jne .done
    cmp dword [fault_cr2], GUARD_PAGE
    jne .done
    mov esi, BOUNDARY - 8
    mov ecx, 16
.byte:
    cmp byte [esi], 0xa5
    jne .done
    inc esi
    loop .byte
    mov eax, 1
.done:
    ret

pass_case:
    inc dword [pass_count]
    mov esi, [case_name]
    call puts
    mov esi, ROM_BASE + pass_text
    call puts
    ret

fail_case:
    inc dword [fail_count]
    mov esi, [case_name]
    call puts
    mov esi, ROM_BASE + fail_text
    call puts
    mov esi, ROM_BASE + fault_text
    call puts
    mov eax, [fault_count]
    call puthex32
    mov esi, ROM_BASE + cr2_text
    call puts
    mov eax, [fault_cr2]
    call puthex32
    mov al, 10
    call putc
    ret

puts:
    lodsb
    test al, al
    jz .done
    call putc
    jmp puts
.done:
    ret

putc:
    push eax
    mov dx, 0x3fd
.wait_thr:
    in al, dx
    test al, 0x20                     ; transmitter-holding register empty
    jz .wait_thr
    pop eax
    mov dx, 0x3f8
    out dx, al
    ret

puthex32:
    push eax
    push ebx
    push ecx
    mov ebx, eax
    mov ecx, 8
.digit:
    rol ebx, 4
    mov al, bl
    and al, 0x0f
    cmp al, 10
    jb .numeric
    add al, 'a' - 10
    jmp .emit
.numeric:
    add al, '0'
.emit:
    call putc
    loop .digit
    pop ecx
    pop ebx
    pop eax
    ret

banner:         db 'pentium-faults v2', 10, 0
n_mov_imm:      db 'mov-m32-straddle', 0
n_sgdt:         db 'sgdt-m48-straddle', 0
n_shift0_np:    db 'shift-count0-nonpresent', 0
n_shift0_ro:    db 'shift-count0-readonly', 0
n_shld0_np:     db 'shld-count0-nonpresent', 0
n_ins_order:    db 'insb-destination-before-port-read', 0
n_xchg:         db 'xchg-m32-straddle', 0
n_cmpxchg8b:    db 'cmpxchg8b-straddle', 0
n_movsd:        db 'movsd-straddle', 0
n_cmps_source_first: db 'cmpsd-source-first-fault', 0
n_rep_stosd:    db 'rep-stosd-partial', 0
n_pop_mem:      db 'pop-m32-dst-fault', 0
n_leave:        db 'leave-src-fault', 0
n_fstp64:       db 'fstp-m64-straddle', 0
n_fstp32:       db 'fstp-m32-straddle', 0
n_fistp32:      db 'fistp-m32-straddle', 0
n_fstp80:       db 'fstp-m80-straddle', 0
n_fistp16:      db 'fistp-m16-straddle', 0
n_fbstp:        db 'fbstp-m80-straddle', 0
n_fistp64:      db 'fistp-m64-straddle', 0
n_fnstenv:      db 'fnstenv-straddle', 0
n_fnsave:       db 'fnsave-straddle', 0
n_fld64:        db 'fld-m64-straddle', 0
n_fild64:       db 'fild-m64-straddle', 0
n_fbld:         db 'fbld-m80-straddle', 0
n_fbld_sign:    db 'fbld-m80-sign-fault', 0
n_fldenv:       db 'fldenv-straddle', 0
n_frstor:       db 'frstor-straddle', 0
n_fadd64:       db 'fadd-m64-straddle', 0
n_x87_ud_mem:   db 'x87-ud-memory-no-mutate', 0
n_x87_ud_reg:   db 'x87-ud-register-no-mutate', 0
n_pushad:       db 'pushad-bottomup-cpl3', 0
n_far_call:     db 'far-call-partial-cpl3', 0
n_enter:        db 'enter-final-sp-cpl3', 0
n_int_frame:    db 'int-frame-partial-cpl3', 0
n_gp_frame:     db 'gp-frame-partial-cpl3', 0
n_iret_read:    db 'iret-partial-read-cpl3', 0
n_retf_read:    db 'retf-partial-read-cpl3', 0
n_ad_read:      db 'paging-ad-read', 0
n_ad_write:     db 'paging-ad-write', 0
n_ad_np_pte:    db 'paging-a-on-np-pte', 0
n_ad_wp_char:   db 'paging-a-on-wp-fault', 0
n_desc_a_success: db 'descriptor-a-success', 0
n_desc_a_fault: db 'descriptor-a-write-fault', 0
n_task_tss_preflight: db 'task-incoming-tss-fault', 0
n_task_out_preflight: db 'task-outgoing-tss-fault', 0
n_task_busy_preflight: db 'task-busy-write-fault', 0
n_task_backlink_preflight: db 'task-backlink-write-fault', 0
pass_text:      db ' PASS', 10, 0
fail_text:      db ' FAIL', 0
fault_text:     db ' faults=', 0
cr2_text:       db ' cr2=', 0
summary:        db 'summary pass=', 0
failed:         db ' fail=', 0
run_text:       db ' RUN', 10, 0
unexpected:     db 'UNEXPECTED EXCEPTION', 10, 0
pf_trace:       db 'PF eip=', 0
x87_pre_text:   db '  x87 pre=', 0
x87_post_text:  db ' post=', 0
mem_text:       db ' mem=', 0
ptr_text:       db ' ptr=', 0
cmp_regs_text:  db '  cmp8 a:d:b:c:f=', 0
frame_text:     db '  frame sp:eip:cs:fl:low=', 0
ad_text:        db '  pde:pte=', 0
observe_text:   db ' OBS', 0
stack_obs_text: db ' sp:bp:frame=', 0
desc_text:      db '  ds:access=', 0
task_text:      db '  faults:cr2:tr:cr3:eip:old-eip:old-eax=', 0
busy_text:      db '  busy old:new=', 0
backlink_text:  db '  busy old:new:backlink=', 0
task_unreached_text: db 'task fault unexpectedly entered new task', 10, 0

; The x86 reset vector is the final 16 bytes of the 64 KiB legacy image.
BITS 16
times 0xfff0 - ($ - $$) db 0xff
reset_vector:
    jmp 0xf000:0x0000
    times 16 - ($ - reset_vector) db 0xff
