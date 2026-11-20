#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdio>
#include <cstring>
#include "whp_runtime.h"
#include "whp_code_memory.h"
#include "mir-code-alloc.h"
#include "component/cpu/x86/native/para/x64_state.h"

extern "C" unsigned char whp_x64_bank_body[], whp_x64_bank_fault[], whp_x64_bank_body_end[];
extern "C" void whp_x64_bank_invoke(X86::x64::state *, void *, uint64_t *);
namespace {
constexpr uint64_t alias = 0x900000000ull;
struct alignas(16) observed {
    uint32_t gpr[8];
    uint64_t rsp, flags, budget, entry;
    alignas(16) unsigned char fp[512];
    uint64_t address;
    uint32_t loaded;
};
static_assert(offsetof(observed, address) == 576 && offsetof(observed, loaded) == 584);
struct shared {
    X86::x64::state bank;
    observed incoming;
    uint64_t host[9];
    alignas(16) unsigned char host_before[512], host_after[512];
    uint32_t expected_gpr[8], expected_flags;
    unsigned faults, checks;
    unsigned char *entry;
    bool bad;
    alignas(4096) unsigned char backing[4096];
};
bool fault(void *opaque, whp::fault_context &c) {
    auto &s = *static_cast<shared *>(opaque);
    constexpr unsigned pins[]{whp::rax,whp::rcx,whp::rdx,whp::rbx,whp::r12,whp::rbp,whp::rsi,whp::rdi};
    bool ok = c.pc == reinterpret_cast<uintptr_t>(s.entry) + (whp_x64_bank_fault-whp_x64_bank_body) &&
        c.address == alias && !(c.error & 2) && c.gpr[whp::r15] == reinterpret_cast<uintptr_t>(&s.incoming) &&
        c.gpr[whp::r14] == reinterpret_cast<uintptr_t>(s.entry) && c.gpr[whp::r13] == 900 &&
        c.gpr[whp::rsp] == s.incoming.rsp && c.gpr[whp::rsp] != s.expected_gpr[4] &&
        (c.flags & X86::x64::live_flags) == (s.expected_flags & X86::x64::live_flags);
    for (unsigned n = 0; n < 8; ++n) ok &= c.gpr[pins[n]] == s.expected_gpr[n];
    // The fault seam must retain the incoming native x87/MMX/XMM image too.
    ok &= !std::memcmp(c.fxsave.data() + 32, s.incoming.fp + 32, 128) &&
          !std::memcmp(c.fxsave.data() + 160, s.incoming.fp + 160, 256);
    if (!ok) { s.bad = true; return false; }
    ++s.faults;
    return whp::map_memory(alias, s.backing, 4096, false);
}

int execute(void *opaque) {
    auto &s = *static_cast<shared *>(opaque);
    if (!whp::unmap_memory(alias, 4096)) return 1;
    asm volatile("fxsave64 %0" : "=m"(s.host_before) : : "memory");
    whp_x64_bank_invoke(&s.bank, s.entry, s.host);
    asm volatile("fxsave64 %0" : "=m"(s.host_after) : : "memory");
    return 0;
}
}

int main() {
    auto *s = static_cast<shared *>(VirtualAlloc(nullptr, sizeof(shared), MEM_RESERVE|MEM_COMMIT, PAGE_READWRITE));
    if (!s) return 1;
    bool pass = whp::initialize() && whp::add_runtime_modules() &&
        whp::add_memory(s, sizeof(shared), true) && whp::code_memory::initialize(65536) &&
        whp::set_fault_handler(s, fault);
    auto *allocator = whp::code_memory::allocator();
    auto *code = pass ? static_cast<unsigned char *>(allocator->mem_map(4096, nullptr)) : nullptr;
    if (!code) pass = false;
    if (pass) {
        // Same P-16/P-8 allocation shape as production linked entries.
        void *prefix[2]{&s->bank, nullptr};
        std::memcpy(code, prefix, sizeof(prefix));
        std::memcpy(code + 16, whp_x64_bank_body, whp_x64_bank_body_end-whp_x64_bank_body);
        s->entry = code + 16;
        pass = allocator->mem_protect(code, 4096, PROT_READ_EXEC, nullptr) == 0;
    }
    for (unsigned seed = 0; pass && seed < 64; ++seed) {
        std::memset(&s->incoming, 0, sizeof(s->incoming));
        for (unsigned n = 0; n < 8; ++n)
            s->bank.gpr[n] = s->expected_gpr[n] = 0x10203040u + n * 0x1010101u + seed;
        s->bank.gpr[4] = s->expected_gpr[4] = 0xFFF00000u + seed * 16;
        s->bank.flags = s->expected_flags = 0x202u | ((seed & 1) ? 0xCD5u : 0);
        s->bank.eip = 0x12345678;
        s->bank.remaining = 900;
        s->bank.cpu = &s->incoming;
        s->incoming.address = alias;
        const uint32_t value = 0xC001C0DE;
        std::memcpy(s->backing, &value, sizeof(value));
        // Make a valid x87 stack with +1 on top, preserving the host image.
        alignas(16) unsigned char saved[512];
        asm volatile("fxsave64 %0; fninit; fld1; fxsave64 %1; fxrstor64 %0"
            : "=m"(saved), "=m"(s->bank.fp) : : "memory");
        for (unsigned n = 160; n < 416; ++n) s->bank.fp[n] = static_cast<unsigned char>(n + seed);
        const unsigned before = s->faults;
        pass = whp::enter(execute, s) == 0 && !s->bad && s->faults == before + 1;
        for (unsigned n = 0; n < 8; ++n) {
            pass &= s->incoming.gpr[n] == s->expected_gpr[n];
            pass &= s->bank.gpr[n] == s->expected_gpr[n] + (n ? n : 7 + (seed & 1));
            pass &= s->host[n] == 0x12340001u + n;
        }
        pass &= !(s->host[8] & 0x400) && s->bank.remaining == 889 && s->bank.eip == 0x12345678 &&
            s->incoming.loaded == value && s->incoming.budget == 900 &&
            s->incoming.entry == reinterpret_cast<uintptr_t>(s->entry) &&
            (s->bank.flags & ~X86::x64::live_flags) == (s->expected_flags & ~X86::x64::live_flags) &&
            (s->bank.flags & 0x400) == (s->expected_flags & 0x400) &&
            s->bank.fp[40] == 0xFF && s->bank.fp[41] == 0xBF; // ST0 = -1 (80-bit)
        for (unsigned n = 160; n < 176; ++n) pass &= s->bank.fp[n] == 0;
        for (unsigned n = 176; n < 416; ++n) pass &= s->bank.fp[n] == static_cast<unsigned char>(n + seed);
        pass &= !std::memcmp(s->host_before, s->host_after, 2) &&
            !std::memcmp(s->host_before + 24, s->host_after + 24, 4) &&
            !std::memcmp(s->host_before + 256, s->host_after + 256, 160);
        if (pass) ++s->checks;
        else std::fprintf(stderr,"x64 bank failed seed=%u faults=%u bad=%u\n",seed,s->faults,s->bad);
    }
    if (code) pass = allocator->mem_unmap(code,4096,nullptr) == 0 && pass;
    std::printf("WHP direct x86 bank: checks=%u exact-faults=%u %s; guest ESP=R12D, host RSP separate\n",
                s->checks,s->faults,pass ? "PASS" : "FAIL");
    bool stopped = whp::shutdown();
    if (stopped) VirtualFree(s,0,MEM_RELEASE);
    return pass && stopped ? 0 : 1;
}
