#pragma once
// The process host's half of the one fault handler signature (services.h): the operating system's
// context at a fault (a POSIX signal's, a Windows exception's) as the host's fault_context, and back.
// Only what a guest's handler reads or changes: the general registers, sp, pc and flags, and the
// vector registers where the context holds them in place (macOS). A Linux arm64 signal keeps its
// vector registers and syndrome in records of the context's reserved area, which these do not read:
// there the vectors are absent and a fault's direction unknown (as the Dreamcast's entry always had it).
#include "services.h"
#include <cstring>
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#if defined(__APPLE__)
#include <sys/ucontext.h>
#else
#include <ucontext.h>
#endif
#endif

namespace host_memory::process_context {
#if defined(_WIN32) && (defined(__x86_64__) || defined(_M_X64))
constexpr bool vectors = false;

inline void load(const CONTEXT &os, x86_64_fault_context &context) {
    const DWORD64 *const registers[16] = {&os.Rax, &os.Rcx, &os.Rdx, &os.Rbx, &os.Rsp, &os.Rbp, &os.Rsi, &os.Rdi,
                                          &os.R8,  &os.R9,  &os.R10, &os.R11, &os.R12, &os.R13, &os.R14, &os.R15};
    for (size_t n = 0; n < 16; n++) context.gpr[n] = *registers[n];
    context.pc = os.Rip;
    context.flags = os.EFlags;
}

inline void store(const x86_64_fault_context &context, CONTEXT &os) {
    DWORD64 *const registers[16] = {&os.Rax, &os.Rcx, &os.Rdx, &os.Rbx, &os.Rsp, &os.Rbp, &os.Rsi, &os.Rdi,
                                    &os.R8,  &os.R9,  &os.R10, &os.R11, &os.R12, &os.R13, &os.R14, &os.R15};
    for (size_t n = 0; n < 16; n++) *registers[n] = context.gpr[n];
    os.Rip = context.pc;
    os.EFlags = static_cast<DWORD>(context.flags);
}

// An access violation's first parameter: 1 a write (8, an execute, counts as a read).
inline fault_access access(const EXCEPTION_RECORD &record) {
    return record.ExceptionInformation[0] == 1 ? fault_access::write : fault_access::read;
}
#elif !defined(_WIN32) && defined(__x86_64__) && defined(__linux__)
constexpr bool vectors = false;
inline constexpr int registers[16] = {REG_RAX, REG_RCX, REG_RDX, REG_RBX, REG_RSP, REG_RBP, REG_RSI, REG_RDI,
                                      REG_R8,  REG_R9,  REG_R10, REG_R11, REG_R12, REG_R13, REG_R14, REG_R15};

inline void load(const void *os, x86_64_fault_context &context) {
    const auto &g = static_cast<const ucontext_t *>(os)->uc_mcontext.gregs;
    for (size_t n = 0; n < 16; n++) context.gpr[n] = static_cast<uint64_t>(g[registers[n]]);
    context.pc = static_cast<uint64_t>(g[REG_RIP]);
    context.flags = static_cast<uint64_t>(g[REG_EFL]);
    context.error = static_cast<uint64_t>(g[REG_ERR]);
    context.address = static_cast<uint64_t>(g[REG_CR2]);
}

inline void store(const x86_64_fault_context &context, void *os) {
    auto &g = static_cast<ucontext_t *>(os)->uc_mcontext.gregs;
    for (size_t n = 0; n < 16; n++) g[registers[n]] = static_cast<greg_t>(context.gpr[n]);
    g[REG_RIP] = static_cast<greg_t>(context.pc);
    g[REG_EFL] = static_cast<greg_t>(context.flags);
}

// The page fault's error code: bit 1, a write.
inline fault_access access(const void *os) {
    return static_cast<const ucontext_t *>(os)->uc_mcontext.gregs[REG_ERR] & 2 ? fault_access::write
                                                                                  : fault_access::read;
}
#elif !defined(_WIN32) && defined(__aarch64__) && defined(__APPLE__)
constexpr bool vectors = true;

inline void load(const void *os, aarch64_fault_context &context) {
    const auto &machine = *static_cast<const ucontext_t *>(os)->uc_mcontext;
    for (size_t n = 0; n < 29; n++) context.gpr[n] = machine.__ss.__x[n];
    context.gpr[29] = machine.__ss.__fp;
    context.gpr[30] = machine.__ss.__lr;
    context.sp = machine.__ss.__sp;
    context.pc = machine.__ss.__pc;
    context.pstate = machine.__ss.__cpsr;
    for (size_t n = 0; n < 32; n++) {
        std::memcpy(&context.simd_low[n], &machine.__ns.__v[n], 8);
        std::memcpy(&context.simd_high[n], reinterpret_cast<const unsigned char *>(&machine.__ns.__v[n]) + 8, 8);
    }
    context.fpsr = machine.__ns.__fpsr;
    context.fpcr = machine.__ns.__fpcr;
}

inline void store(const aarch64_fault_context &context, void *os) {
    auto &machine = *static_cast<ucontext_t *>(os)->uc_mcontext;
    for (size_t n = 0; n < 29; n++) machine.__ss.__x[n] = context.gpr[n];
    machine.__ss.__fp = context.gpr[29];
    machine.__ss.__lr = context.gpr[30];
    machine.__ss.__sp = context.sp;
    machine.__ss.__pc = context.pc;
    machine.__ss.__cpsr = static_cast<uint32_t>(context.pstate);
    for (size_t n = 0; n < 32; n++) {
        std::memcpy(&machine.__ns.__v[n], &context.simd_low[n], 8);
        std::memcpy(reinterpret_cast<unsigned char *>(&machine.__ns.__v[n]) + 8, &context.simd_high[n], 8);
    }
    machine.__ns.__fpsr = static_cast<uint32_t>(context.fpsr);
    machine.__ns.__fpcr = static_cast<uint32_t>(context.fpcr);
}

// A data abort's syndrome: WnR (bit 6), a write.
inline fault_access access(const void *os) {
    return (static_cast<const ucontext_t *>(os)->uc_mcontext->__es.__esr >> 6) & 1 ? fault_access::write
                                                                                    : fault_access::read;
}
#elif !defined(_WIN32) && defined(__aarch64__)
constexpr bool vectors = false;

inline void load(const void *os, aarch64_fault_context &context) {
    const auto &machine = static_cast<const ucontext_t *>(os)->uc_mcontext;
    for (size_t n = 0; n < 31; n++) context.gpr[n] = machine.regs[n];
    context.sp = machine.sp;
    context.pc = machine.pc;
    context.pstate = machine.pstate;
}

inline void store(const aarch64_fault_context &context, void *os) {
    auto &machine = static_cast<ucontext_t *>(os)->uc_mcontext;
    for (size_t n = 0; n < 31; n++) machine.regs[n] = context.gpr[n];
    machine.sp = context.sp;
    machine.pc = context.pc;
    machine.pstate = context.pstate;
}

inline fault_access access(const void *) { return fault_access::unknown; }
#endif
} // namespace host_memory::process_context
