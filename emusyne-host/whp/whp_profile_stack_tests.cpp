#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <cstdio>
#include <cstring>
#include "whp_profile_stack.h"
extern "C" void whp_host_call();
extern "C" void whp_service_return_flush();
extern "C" void whp_service_return();
namespace {
std::array<uint64_t,17> captured{};
volatile unsigned consumed{};
[[gnu::noinline]] whp::profile_stack capture() {
    CONTEXT c{};RtlCaptureContext(&c);
    captured={c.Rax,c.Rcx,c.Rdx,c.Rbx,c.Rsp,c.Rbp,c.Rsi,c.Rdi,c.R8,c.R9,c.R10,c.R11,c.R12,c.R13,c.R14,c.R15,c.Rip};
    return whp::capture_profile_stack(captured);
}

[[gnu::noinline]] whp::profile_stack middle() {auto r=capture();consumed=consumed+1;return r;}
[[gnu::noinline]] whp::profile_stack outer() {auto r=middle();consumed=consumed+1;return r;}

bool inside(uint64_t pc,const void *fn) {
    DWORD64 base{};auto *entry=RtlLookupFunctionEntry(reinterpret_cast<uint64_t>(fn),&base,nullptr);
    return entry && pc>=base+entry->BeginAddress && pc<base+entry->EndAddress;
}
}

int main() {
    unsigned checks=0,failed=0;
    const auto check=[&](bool ok,const char *name){++checks;if(!ok){++failed;std::printf("FAIL %s\n",name);}};
    const auto trace=outer();
    bool saw_capture=false,saw_middle=false,saw_outer=false;
    for(unsigned n=0;n<trace.count;++n) {
        saw_capture|=inside(trace.pcs[n],reinterpret_cast<void *>(&capture));
        saw_middle|=inside(trace.pcs[n],reinterpret_cast<void *>(&middle));
        saw_outer|=inside(trace.pcs[n],reinterpret_cast<void *>(&outer));
    }
    check(saw_capture && saw_middle && saw_outer,"actual nested caller frames");
    // These resident-only instructions are never executed by the host test. A
    // stopped VP at any service boundary has exactly a normal leaf return slot.
    // Require actual PE unwind metadata so sampling can identify its C caller.
    for (auto boundary : {&whp_host_call, &whp_service_return_flush, &whp_service_return}) {
        alignas(16) uint64_t leaf_stack[]{0};
        auto leaf = captured;
        leaf[4] = reinterpret_cast<uint64_t>(leaf_stack);
        leaf[16] = reinterpret_cast<uint64_t>(boundary);
        const auto service_trace = whp::capture_profile_stack(leaf);
        check(service_trace.count == 1 && !std::strcmp(service_trace.stop, "root"),
              "service boundary unwinds its documented leaf frame");
    }
    auto invalid=captured;invalid[4]=1;
    check(std::strcmp(whp::capture_profile_stack(invalid).stop,"invalid-stack")==0,"unaligned stack");
    invalid[4]=0;
    check(std::strcmp(whp::capture_profile_stack(invalid).stop,"unreadable-stack")==0,"unmapped stack");
    auto *generated=VirtualAlloc(nullptr,4096,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
    check(generated!=nullptr,"generated code fixture");
    if(generated) {
        invalid=captured;invalid[4]=reinterpret_cast<uint64_t>(&invalid)&~uint64_t{7};invalid[16]=reinterpret_cast<uint64_t>(generated);
        const auto unknown=whp::capture_profile_stack(invalid);
        check(unknown.count==1 && std::strcmp(unknown.stop,"generated-or-unknown-code")==0,"generated boundary is explicit");
        VirtualFree(generated,0,MEM_RELEASE);
    }
    invalid=captured;invalid[4]=reinterpret_cast<uint64_t>(&invalid)&~uint64_t{7};
    const auto limited=whp::capture_profile_stack(invalid,0);
    check(limited.count==0 && std::strcmp(limited.stop,"depth-limit")==0,"depth bound");
    std::printf("stack profiler: %u checks, %u failed; nested depth=%u stop=%s\n",checks,failed,trace.count,trace.stop);
    return failed?1:0;
}
