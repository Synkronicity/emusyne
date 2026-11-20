#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "whp_runtime.h"
#include <cstdio>
#include <cstdint>
#include <cstdlib>

namespace {
constexpr uint64_t alias = 0x800000000ull;
struct shared {
    alignas(4096) uint64_t backing[512];
    alignas(4096) uint64_t second[512];
    unsigned faults{}, service_count{};
    int input{}, output{};
};
bool fault(void *opaque, whp::fault_context &c) {
    auto &s = *static_cast<shared *>(opaque);
    if ((c.address & ~4095ull) != alias || (c.error != 0 && c.error != 3)) return false;
    asm volatile("vpxor %ymm0, %ymm0, %ymm0");
    ++s.faults;
    return whp::map_memory(alias, s.backing, 4096, true);
}

int host_service(void *opaque, void *request) noexcept {
    auto &s = *static_cast<shared *>(opaque);
    if (request != &s || whp::resident()) return -1;
    ++s.service_count;
    s.output = s.input * 3;
    const bool changed = s.input == 20 ?
        (whp::protect_memory(alias,4096,false,false) &&
         whp::map_memory(alias+4096,s.second,4096,true)) :
        s.input == 16 ? whp::protect_memory(alias,4096,false,false) :
        s.input == 17 ? whp::protect_memory(alias,4096,true,false) :
        whp::map_memory(alias, s.input == 18 ? s.second : s.backing, 4096, true);
    if (!changed) return -2;
    return s.input == 18 ? -77 : 77; // A failed service may already have changed mappings.
}

int payload(void *opaque) {
    auto &s = *static_cast<shared *>(opaque);
    if (!whp::resident()) return 1;
    uint64_t value{};
    unsigned carry = 100;
    auto *p = reinterpret_cast<volatile uint64_t *>(alias);
    alignas(32) unsigned char vector[32]{};
    asm volatile("vpcmpeqd %%ymm0, %%ymm0, %%ymm0\n\tstc\n\tmov (%2), %0\n\tadc $0, %1\n\tvmovdqu %%ymm0, (%3)\n\tvzeroupper"
        : "=&r"(value), "+r"(carry) : "r"(p), "r"(vector) : "cc", "memory", "ymm0");
    for (unsigned char byte : vector) if (byte != 0xff) return 7;
    if (value != 0x1122334455667788ull || carry != 101 || s.faults != 1) return 2;
    if (!whp::protect_memory(alias, 4096, true, false)) return 3;
    *p = 0x8877665544332211ull;
    if (s.faults != 2 || s.backing[0] != *p) return 4;
    if (!whp::map_memory(alias, s.second, 4096, true) || *p != 0xabcdef0123456789ull) return 5;
    s.input = 14;
    if (whp::call_host_service(0, &s) != 77 || s.output != 42 || *p != s.backing[0]) return 6;
    if(whp::get_memory_stats().service_flushes!=1)return 11;
    s.input=15; // Identical mapping: return straight to resident code without CR3.
    if(whp::call_host_service(0,&s)!=77 || *p!=s.backing[0] ||
       whp::get_memory_stats().service_flushes!=1 || s.faults!=2)return 12;
    s.input=16; // A host revoke must remove the already-warm resident translation.
    if(whp::call_host_service(0,&s)!=77 || *p!=s.backing[0] ||
       whp::get_memory_stats().service_flushes!=2 || s.faults!=3)return 13;
    s.input=17;
    if(whp::call_host_service(0,&s)!=77)return 14;
    *p=0x123456789abcdef0ull;
    if(whp::get_memory_stats().service_flushes!=3 || s.faults!=4 ||
       s.backing[0]!=0x123456789abcdef0ull)return 15;
    s.input=18;
    if(whp::call_host_service(0,&s)!=-77 || *p!=s.second[0] ||
       whp::get_memory_stats().service_flushes!=4)return 16;
    if(!whp::map_memory(alias,s.backing,4096,true) || *p!=s.backing[0])return 17;
    // The resident unmap already revoked the cached translation. A host refill
    // needs no CR3 reload, even though execution touched this address before.
    if(!whp::unmap_memory(alias,4096))return 18;
    s.input=19;
    if(whp::call_host_service(0,&s)!=77 || *p!=s.backing[0] ||
       whp::get_memory_stats().service_flushes!=4 || s.faults!=4)return 19;
    // Conversely, a new fill in the same host service cannot erase the pending
    // invalidation of a warm alias. Its next read must reach the fault handler.
    s.input=20;
    if(whp::call_host_service(0,&s)!=77 || *p!=s.backing[0] ||
       *reinterpret_cast<volatile uint64_t *>(alias+4096)!=s.second[0] ||
       whp::get_memory_stats().service_flushes!=5 || s.faults!=5)return 20;
    if(!whp::protect_memory(alias,4096,false,false))return 21;
    s.input=21;
    if(whp::call_host_service(0,&s)!=77 || *p!=s.backing[0] ||
       whp::get_memory_stats().service_flushes!=5 || s.faults!=5)return 22;
    return 0;
}

int sampling_payload(void *) {
    // Cancellation/resumption must preserve arithmetic flags, GPRs and YMM
    // even when the sample lands inside a long uninterrupted resident loop.
    uint64_t count = 500000000, sum = 0, carry = 0;
    alignas(32) unsigned char vector[32]{};
    asm volatile("vpcmpeqd %%ymm0, %%ymm0, %%ymm0\n\tstc\n"
                 "1: lea 3(%1), %1\n\tdec %0\n\tjnz 1b\n\t"
                 "adc $0, %2\n\tvmovdqu %%ymm0, (%3)\n\tvzeroupper"
        : "+r"(count), "+r"(sum), "+r"(carry) : "r"(vector) : "cc", "memory", "ymm0");
    for (unsigned char byte : vector) if (byte != 0xff) return 9;
    return count == 0 && sum == 1500000000 && carry == 1 ? 0 : 10;
}

int reentry(void *) {
    return *reinterpret_cast<volatile uint64_t *>(alias) == 0xabcdef0123456789ull ? 0 : 8;
}
}

int main() {
    auto *s = static_cast<shared *>(VirtualAlloc(nullptr, 16384, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!s) return 1;
    s->backing[0] = 0x1122334455667788ull;
    s->second[0] = 0xabcdef0123456789ull;
    bool initialized = whp::initialize();
    if (!initialized || !whp::add_memory(s, 16384, true) ||
        !whp::set_fault_handler(s, fault) ||
        !whp::set_host_service(0, {s, sizeof(*s), host_service})) {
        std::fprintf(stderr, "WHP runtime setup failed\n");
        whp::shutdown(); VirtualFree(s, 0, MEM_RELEASE); return 1;
    }
    const int result = whp::enter(payload, s);
    std::printf("WHP C++ payload result=%d faults=%u host-services=%u output=%d\n",
                result, s->faults, s->service_count, s->output);
    const bool remapped = whp::map_memory(alias, s->second, 4096, true);
    const int reentry_result = remapped ? whp::enter(reentry, s) : -1;
    std::printf("WHP host remap reentry result=%d\n", reentry_result);
    const int sample_result = std::getenv("WHP_PROFILE_CSV") ? whp::enter(sampling_payload, s) : 0;
    std::printf("WHP cancellation state preservation result=%d\n", sample_result);
    const bool passed = sample_result == 0 && reentry_result == 0 && result == 0 && s->faults == 5 && s->service_count == 8 && s->output == 63;
    const bool stopped = whp::shutdown();
    if (stopped) VirtualFree(s, 0, MEM_RELEASE);
    return passed && stopped ? 0 : 1;
}
