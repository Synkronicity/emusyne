.intel_syntax noprefix
.section .text
.global probe_header
probe_header:
    .quad 0x45594e5355504857
    .quad entry, page_fault, fatal
    .quad bench_fault, bench_remap, bench_cr3, bench_exit, bench_empty
.equ RES, 0x5000
.equ PT, 0x4000
.equ LAZY, 0x102000
.equ READONLY, 0x103000

entry:
    mov qword ptr [RES], 1
    mov eax, dword ptr [0x100000]
    cmp eax, 0x12345678
    jne fail_alias
    mov dword ptr [0x101000], 0x23456789
    cmp dword ptr [0x100000], 0x23456789
    jne fail_alias

    mov ebx, 100
    mov ecx, 0x33445566
    mov edx, 0x44556677
    mov esi, 0x55667788
    mov edi, 0x66778899
    mov ebp, 0x778899aa
    mov r12d, 0x170000
    fninit
    fld1
    pcmpeqd xmm0, xmm0
    stc
    mov eax, dword ptr [LAZY]
    adc ebx, 0
    cmp eax, 0xabcdef01
    jne fail_pins
    cmp ebx, 101
    jne fail_pins
    cmp ecx, 0x33445566
    jne fail_pins
    cmp edx, 0x44556677
    jne fail_pins
    cmp esi, 0x55667788
    jne fail_pins
    cmp edi, 0x66778899
    jne fail_pins
    cmp ebp, 0x778899aa
    jne fail_pins
    cmp r12d, 0x170000
    jne fail_pins
    fstp qword ptr [RES+64]
    movq rax, xmm0
    cmp rax, -1
    jne fail_pins

    lea r12d, [r12d-4]
    mov dword ptr [r12], ebx
    cmp dword ptr [r12], 101
    jne fail_stack
    lea r12d, [r12d+4]

    /* CR0.WP ensures supervisor writes fault on this read-only mapping. */
    mov dword ptr [READONLY], 0xface1234
    cmp dword ptr [READONLY], 0xface1234
    jne fail_permission

    mov dword ptr [0x101ffc], 0x11223344
    mov qword ptr [PT+258*8], 0
    invlpg [LAZY]
    mov rax, qword ptr [0x101ffc]
    mov rdx, 0xabcdef0111223344
    cmp rax, rdx
    jne fail_crossing

    mov dword ptr [0x102ffc], 0xfffffffe
    mov dword ptr [READONLY], 1
    mov qword ptr [PT+259*8], 0x182001
    invlpg [READONLY]
cross_rmw:
    add qword ptr [0x102ffc], 1
    mov rax, qword ptr [0x102ffc]
    mov rdx, 0x1ffffffff
    cmp rax, rdx
    jne fail_crossing
    cmp dword ptr [RES+72], 0xfffffffe
    jne fail_crossing
    mov dword ptr [READONLY], 0xface1234

    /* A faulting second page must leave the destination unchanged. */
    mov eax, 0xfffffffc
    mov edx, 0x11223344
edge_load:
    mov rdx, qword ptr [rax]
edge_resume:
    cmp rdx, 0x11223344
    jne fail_edge
    mov dword ptr [0x183ffc], 0x76543210
    mov rdx, 0xaabbccddeeff0011
edge_store:
    mov qword ptr [rax], rdx
edge_store_resume:
    cmp dword ptr [0x183ffc], 0x76543210
    jne fail_edge
    cmp qword ptr [RES+8], 6
    jne fail_faults
    cmp qword ptr [RES+56], 2
    jne fail_edge
    cmp qword ptr [RES+16], 0
    jne fail_faults
    mov qword ptr [RES], 0x600d
    hlt

fail_alias:      mov qword ptr [RES+40], 1; jmp failed
fail_pins:       mov qword ptr [RES+40], 2; jmp failed
fail_stack:      mov qword ptr [RES+40], 3; jmp failed
fail_permission: mov qword ptr [RES+40], 4; jmp failed
fail_edge:       mov qword ptr [RES+40], 5; jmp failed
fail_crossing:   mov qword ptr [RES+40], 7; jmp failed
fail_faults:     mov qword ptr [RES+40], 6; jmp failed
failed:
    mov qword ptr [RES], 0xbad
    hlt
fatal:
    mov qword ptr [RES], 0xdead
    hlt

/* IST1 selects a dedicated exception stack. Error code precedes saved RIP.
 * IRETQ restores arithmetic flags.
 */
page_fault:
    push rax
    push rcx
    push rdx
    inc qword ptr [RES+8]
    mov rax, cr2
    mov qword ptr [RES+24], rax
    mov rcx, qword ptr [rsp+24]
    mov qword ptr [RES+32], rcx
    cmp rax, LAZY
    je fill_lazy
    cmp rax, READONLY
    je permit_write
    mov rdx, 0x100000000
    cmp rax, rdx
    jne unknown_fault
    lea rdx, [rip+edge_load]
    cmp qword ptr [rsp+32], rdx
    jne check_edge_store
    test rcx, rcx
    jne unknown_fault
    lea rdx, [rip+edge_resume]
    mov qword ptr [rsp+32], rdx
    inc qword ptr [RES+56]
    jmp fault_return
check_edge_store:
    lea rdx, [rip+edge_store]
    cmp qword ptr [rsp+32], rdx
    jne unknown_fault
    cmp rcx, 2
    jne unknown_fault
    lea rdx, [rip+edge_store_resume]
    mov qword ptr [rsp+32], rdx
    inc qword ptr [RES+56]
    jmp fault_return
fill_lazy:
    test rcx, rcx
    jne unknown_fault
    mov qword ptr [PT+258*8], 0x181003
    invlpg [rax]
    jmp fault_return
permit_write:
    cmp rcx, 3
    jne unknown_fault
    lea rdx, [rip+cross_rmw]
    cmp qword ptr [rsp+32], rdx
    jne permit_write_update
    mov edx, dword ptr [0x102ffc]
    mov dword ptr [RES+72], edx
permit_write_update:
    mov qword ptr [PT+259*8], 0x182003
    invlpg [rax]
    jmp fault_return
unknown_fault:
    inc qword ptr [RES+16]
    jmp fatal
fault_return:
    pop rdx
    pop rcx
    pop rax
    add rsp, 8
    iretq

bench_fault:
    mov qword ptr [PT+258*8], 0
    invlpg [LAZY]
    mov eax, dword ptr [LAZY]
    cmp eax, 0xabcdef01
    jne fail_alias
    dec rcx
    jnz bench_fault
    hlt

bench_remap:
    mov qword ptr [PT+260*8], 0x181003
    invlpg [0x104000]
    cmp dword ptr [0x104000], 0xabcdef01
    jne fail_alias
    mov qword ptr [PT+260*8], 0x182003
    invlpg [0x104000]
    cmp dword ptr [0x104000], 0xface1234
    jne fail_alias
    dec rcx
    jnz bench_remap
    hlt

bench_cr3:
    mov rax, cr3
    mov cr3, rax
    dec rcx
    jnz bench_cr3
    hlt
bench_exit:
    hlt
bench_empty:
    dec rcx
    jnz bench_empty
    hlt
