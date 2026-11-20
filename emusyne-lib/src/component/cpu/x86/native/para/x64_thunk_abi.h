// Win64 frames reserve 0..31 as shadow space for their own C calls.
#pragma once

#if defined(_WIN32)
#  define X64_ARG0 %rcx
#  define X64_ARG1 %rdx
#  define X64_PROC(name) .globl name; .seh_proc name; name:
#  define X64_ENDPROC(name) .seh_endproc
#  define X64_PUSH(reg) pushq %reg; .seh_pushreg %reg
#  define X64_ALLOC(bytes) subq $bytes, %rsp; .seh_stackalloc bytes
#  define X64_SAVEREG(reg, offset) movq %reg, offset(%rsp); .seh_savereg %reg, offset
#  define X64_SAVEXMM(reg, offset) .seh_savexmm %reg, offset
#  define X64_ENDPROLOGUE .seh_endprologue
#  define X64_FILE_END
#elif defined(__ELF__)
#  define X64_ARG0 %rdi
#  define X64_ARG1 %rsi
#  define X64_PROC(name) .globl name; .type name, @function; name: .cfi_startproc
#  define X64_ENDPROC(name) .cfi_endproc; .size name, . - name
#  define X64_PUSH(reg) pushq %reg; .cfi_adjust_cfa_offset 8; .cfi_rel_offset %reg, 0
#  define X64_ALLOC(bytes) subq $bytes, %rsp; .cfi_adjust_cfa_offset bytes
#  define X64_SAVEREG(reg, offset) movq %reg, offset(%rsp); .cfi_rel_offset %reg, offset
// SysV XMM registers are all caller-saved, so DWARF needs no record of them.
#  define X64_SAVEXMM(reg, offset)
#  define X64_ENDPROLOGUE
#  define X64_FILE_END .section .note.GNU-stack,"",@progbits
#else
#  error "x64 para thunks need a Win64 (COFF) or SysV (ELF) host"
#endif
