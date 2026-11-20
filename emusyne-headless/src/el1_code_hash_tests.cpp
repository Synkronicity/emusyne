// Code-identity streams and the actual native validator leaves under EL1.
#include "el1_host.h"
#include "pc_el1.h"
#include "el1_code_memory.h"
#include "el1_identity_memory.h"
#include "helpers/int.h"
#include "component/cpu/x86/x86_native_span_hash.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#undef MAP_FAILED // MIR code allocator has a private sentinel with this name
#include <sys/mman.h>
#include <unistd.h>

namespace {
using namespace X86;
struct context {
    u8 *window{};
    u32 eip{};
    u8 *guards{};
    size_t page{};
    native_span_hash_code spans{}, many{}, region[2]{};
    u32 checks{}, failures{};
    void check(bool ok) { ++checks; if (!ok) { ++failures; std::printf("hash check %u FAIL\n",checks); } }
};
u64 reference(u64 state, const u8 *p, size_t n) {
    while (n--) {
        u32 a=u32(state)^*p,b=u32(state>>32)^*p++;
        for(u32 bit=0;bit<8;++bit) {
            a=(a>>1)^((a&1)?0xedb88320u:0);
            b=(b>>1)^((b&1)?0x82f63b78u:0);
        }
        state=u64(a)|(u64(b)<<32);
    }
    return state;
}

u64 invoke(const native_span_hash_code &leaf, context &cpu,
           const void *first,u64 n0,const void *second,u64 n1) {
    register const void *p0 asm("x9")=first;
    register u64 size0 asm("x10")=n0;
    register const void *p1 asm("x11")=second;
    register u64 size1 asm("x13")=n1;
    register context *owner asm("x19")=&cpu;
    register u64 pc asm("x20")=cpu.eip;
    register u64 flags asm("x6")=0xa0000000,aux asm("x12")=0x12ab;
    register u64 result asm("x16");
    asm volatile("adr x14,1f\n\tbr %[entry]\n1:"
        : "+r"(p0),"+r"(size0),"+r"(p1),"+r"(size1),"+r"(owner),"+r"(pc),
          "+r"(flags),"+r"(aux),"=r"(result)
        : [entry] "r"(leaf.entry) : "x8","x14","x23","cc","memory");
    cpu.check(owner==&cpu && pc==cpu.eip && flags==0xa0000000 && aux==0x12ab);
    return result;
}

int payload(void *arg) {
    auto &c=*static_cast<context *>(arg);
    const auto seed=code_hashing::seed;
    c.check(code_hashing::append(seed,"123456789",9)==0x1cf96d7c340bc6d9ull);
    // Same CRC32C, different IEEE lane: a single 32-bit CRC is not our identity.
    static constexpr u8 before[]{0xb8,0xed,0x4a,0x53,0xec,0xbb,0x77,0xb6,0x01,0x8d};
    static constexpr u8 after[]{0xb8,0x90,0xef,0xc5,0x1d,0xbb,0xf8,0xde,0x07,0x6d};
    const auto old_hash=reference(seed,before,sizeof before);
    const auto new_hash=reference(seed,after,sizeof after);
    c.check(u32(old_hash>>32)==u32(new_hash>>32) && old_hash!=new_hash);
    c.check(code_hashing::append(seed,before,sizeof before)==old_hash);
    c.check(code_hashing::append(seed,after,sizeof after)==new_hash);
    c.check(invoke(c.spans,c,before,sizeof before,nullptr,0)==old_hash);
    c.check(invoke(c.spans,c,after,sizeof after,nullptr,0)==new_hash);
    for(unsigned offset=0;offset<16;++offset)for(size_t n=0;n<=257;++n) {
        const u8 *p=c.guards+c.page+offset;
        const auto want=reference(seed,p,n);
        c.check(code_hashing::append(seed,p,n)==want);
        c.check(code_hashing::append<false>(seed,p,n)==want);
        for(size_t split=0;split<=n;++split) {
            c.check(code_hashing::append(code_hashing::append(seed,p,split),p+split,n-split)==want);
            c.check(code_hashing::append<false>(code_hashing::append<false>(seed,p,split),p+split,n-split)==want);
        }
    }
    // Every span ends at a protected page, including zero-length guard pointers.
    for(u64 first:{0u,1u,2u,3u,4u,5u,6u,7u,8u,9u,14u,16u,63u,64u,65u,255u,4096u})
      for(u64 second:{0u,1u,2u,3u,4u,5u,6u,7u,8u,9u,14u,16u,63u,64u,65u,4096u}) {
        const u8 *p0=c.guards+2*c.page-first,*p1=c.guards+4*c.page-second;
        const auto want=reference(reference(seed,p0,first),p1,second);
        c.check(invoke(c.spans,c,p0,first,p1,second)==want);
    }
    for(u32 root:{0u,0xffffeu})for(u64 first:{0u,1u,7u,8u,14u,4096u})
      for(u64 suffix:{0u,1u,7u,8u,4096u,4097u,8192u,8209u}) {
        const u8 *p0=c.window+(size_t(root)<<12)+4096-first;
        const u8 *p1=c.window+(size_t((root+1)&0xfffff)<<12);
        u64 want=reference(seed,p0,first);
        for(u64 n=0;n<suffix;++n)want=reference(want,c.window+u32((root+1)*4096ull+n),1);
        c.check(invoke(c.many,c,p0,first,p1,suffix)==want);
    }
    for(u32 root:{0u,0xffffeu})for(u32 count=0;count<=6;++count)for(u32 resident=0;resident<2;++resident) {
        c.eip=(root<<12)+64;
        const region_source_span spans[]{{0,0,3},{32,0,8},{4025,0,7},{4032,0,14},{16320,0,0},{12223,0,1}};
        u64 want=seed;
        for(u32 n=0;n<count;++n)for(u32 b=0;b<spans[n].length;++b)
            want=reference(want,c.window+u32(c.eip+spans[n].offset+b),1);
        c.check(invoke(c.region[resident],c,spans,count,nullptr,0)==want);
    }
    for(const auto *leaf:{&c.spans,&c.many,&c.region[0],&c.region[1]}) {
        const size_t count=(leaf==&c.spans || leaf==&c.many)?4:2;
        for(size_t n=0;n<count;++n) {
            c.check(leaf->load_pc[n]>=reinterpret_cast<uintptr_t>(leaf->entry) &&
                    leaf->load_pc[n]<reinterpret_cast<uintptr_t>(leaf->entry)+leaf->bytes);
            for(size_t k=0;k<n;++k)c.check(leaf->load_pc[n]!=leaf->load_pc[k]);
        }
    }
    return c.failures?1:0;
}

bool unexpected_fault(void *,uint64_t,uint64_t,el1::fault_context &) { return false; }
}

int main() {
    if(!el1::prepare_pc_memory())return 2;
    const el1::resident_memory_backend backend{nullptr,unexpected_fault};
    if(!el1::set_resident_memory_backend(&backend))return 2;
    int result=0;
    std::thread worker([&] {
        context c;c.page=getpagesize();
        c.guards=static_cast<u8 *>(mmap(nullptr,c.page*5,PROT_NONE,MAP_PRIVATE|MAP_ANON,-1,0));
        c.window=static_cast<u8 *>(mmap(nullptr,size_t{1}<<32,PROT_NONE,MAP_PRIVATE|MAP_ANON,-1,0));
        if(c.guards==MAP_FAILED || c.window==MAP_FAILED)std::abort();
        for(size_t page:{1u,3u}) {
            if(mprotect(c.guards+page*c.page,c.page,PROT_READ|PROT_WRITE))std::abort();
            if(!el1::identity_memory::add(c.guards+page*c.page,c.page))std::abort();
            for(size_t n=0;n<c.page;++n)c.guards[page*c.page+n]=u8(n*71+page*19);
        }
        for(u32 page:{0u,1u,2u,3u,0xffffeu,0xfffffu}) {
            auto *p=c.window+(size_t(page)<<12);
            if(mprotect(reinterpret_cast<void *>(reinterpret_cast<uintptr_t>(p)&~(c.page-1)),
                        c.page,PROT_READ|PROT_WRITE))std::abort();
            if(!el1::identity_memory::add(p,4096))std::abort();
            for(u32 n=0;n<4096;++n)p[n]=u8(n*47+page*13);
        }
        auto mc=MIR_init2(nullptr,el1::code_memory::allocator());
        c.spans=make_native_span_hash(mc);
        c.many=make_native_span_hash(mc,true,offsetof(context,window));
        for(u32 n=0;n<2;++n)c.region[n]=make_native_region_hash(mc,offsetof(context,window),offsetof(context,eip),n!=0);
        result=el1::enter(payload,&c);
        std::printf("EL1 code hash checks=%u failures=%u result=%d\n",c.checks,c.failures,result);
        if(!el1::shutdown())result=3;
        MIR_finish(mc);munmap(c.guards,c.page*5);munmap(c.window,size_t{1}<<32);
    });
    worker.join();return result;
}
