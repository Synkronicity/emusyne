// Validate the executable-memory/prefix primitive in the real WHP runtime.
// This deliberately does not claim production graph/aperture integration.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include "whp_runtime.h"
#include "whp_code_memory.h"
#include "mir-code-alloc.h"
#include "mir.h"
#include "mir-gen.h"
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstring>

namespace {
size_t largest_request;
void *tracked_map(size_t bytes, void *) {
    if (bytes > largest_request) largest_request = bytes;
    auto *a = whp::code_memory::allocator();
    return a->mem_map(bytes, a->user_data);
}

int execute_mir(void *code) { return reinterpret_cast<int (*)()>(code)(); }

bool check_mir_contexts() {
    // Idle CPU variants/workers must not each reserve 256 MB from a shared pool.
    auto allocator = *whp::code_memory::allocator();
    allocator.mem_map = tracked_map;
    std::array<MIR_context_t, 8> contexts{};
    for (auto &ctx : contexts) ctx = MIR_init2(nullptr, &allocator);
    bool pass = largest_request <= 65536;
    for (unsigned n = 0; n < contexts.size(); ++n) {
        auto ctx = contexts[n];
        auto module = MIR_new_module(ctx, "pool");
        MIR_type_t result = MIR_T_I64;
        auto function = MIR_new_func(ctx, "answer", 1, &result, 0);
        MIR_op_t answer = MIR_new_int_op(ctx, 100 + n);
        MIR_append_insn(ctx, function, MIR_new_insn_arr(ctx, MIR_RET, 1, &answer));
        MIR_finish_func(ctx); MIR_finish_module(ctx); MIR_load_module(ctx, module);
        MIR_gen_init(ctx);
        void *code = MIR_gen(ctx, function);
        pass = code && whp::enter(execute_mir, code) == static_cast<int>(100 + n) && pass;
        MIR_gen_finish(ctx);
    }
    for (auto ctx : contexts) MIR_finish(ctx);
    pass = pass && whp::code_memory::allocated_bytes() == 0;
    std::printf("WHP lazy MIR contexts: count=%zu largest-request=%zu %s\n",
                contexts.size(), largest_request, pass ? "PASS" : "FAIL");
    return pass;
}

unsigned prefix_protect_calls;
int tracked_prefix_protect(void *address, size_t bytes, MIR_mem_protect_t protection, void *) {
    ++prefix_protect_calls;
    auto *a=whp::code_memory::allocator();
    return a->mem_protect(address,bytes,protection,a->user_data);
}

bool check_mir_prefix_data() {
    auto allocator=*whp::code_memory::allocator();
    allocator.mem_protect=tracked_prefix_protect;
    auto ctx=MIR_init2(nullptr,&allocator);
    MIR_set_thunk_prefix(ctx,16,16);
    const unsigned char code[]{0xb8,42,0,0,0,0xc3};
    auto *entry=static_cast<unsigned char *>(_MIR_publish_thunk(ctx,code,sizeof(code)));
    bool pass=entry!=nullptr;
    prefix_protect_calls=0;
    for(unsigned n=0;entry && n<64;++n) {
        uint64_t data[]{0x123456789abcdef0ull+n,0xfedcba9876543210ull-n};
        MIR_update_thunk_prefix(ctx,entry,0,data,sizeof(data));
        pass &= !std::memcmp(entry-16,data,sizeof(data));
        data[1]^=0x5555555555555555ull;
        MIR_update_thunk_prefix(ctx,entry,8,data+1,8);
        pass &= !std::memcmp(entry-16,data,sizeof(data));
        pass &= whp::enter(execute_mir,entry)==42;
    }
    pass &= prefix_protect_calls==0;
    std::printf("WHP MIR data-prefix updates: protection-calls=%u (expected 0), %s\n",
                prefix_protect_calls,pass?"PASS":"FAIL");
    MIR_finish(ctx);
    return pass && whp::code_memory::allocated_bytes()==0;
}

struct owner { uint64_t identity; unsigned char *entry; unsigned seed; };
using body_fn = unsigned (*)();
[[clang::preserve_none]] __attribute__((noinline))
int fallback(void *opaque, void *entry) {
    const auto &o = *static_cast<owner *>(opaque);
    return o.entry == entry && o.identity == 0x123456789abcdef0ull ? 77 : -1;
}

using ci_fn = decltype(&fallback);
struct prefix { owner *source; ci_fn ci; };
static_assert(sizeof(prefix) == 16);
int execute(void *opaque) {
    auto &o = *static_cast<owner *>(opaque);
    const auto &p = *reinterpret_cast<const prefix *>(o.entry - 16);
    if (p.source != &o || p.ci != &fallback) return -1;
    // Clang's actual preserve_none callable, reached through the existing P-8
    // slot. It owns the ordinary CPU/cell arguments, not guest register pins.
    if (p.ci(&o, o.entry) != 77) return -2;
    return static_cast<int>(reinterpret_cast<body_fn>(o.entry)());
}

void publish(unsigned char *code, unsigned seed, owner *o) {
    const prefix p{o, &fallback};
    std::memcpy(code, &p, sizeof(p));
    // P: mov eax, seed; stc; jmp second body. The jump itself preserves flags.
    // Second body: adc eax, 1; ret. Distinguishes a lost carry across the link.
    unsigned char bytes[]{0xb8,0,0,0,0, 0xf9, 0xe9,0,0,0,0};
    std::memcpy(bytes + 1, &seed, sizeof(seed));
    const int32_t displacement = 64 - (16 + sizeof(bytes));
    std::memcpy(bytes + 7, &displacement, sizeof(displacement));
    std::memcpy(code + 16, bytes, sizeof(bytes));
    const unsigned char tail[]{0x83,0xd0,0x01,0xc3};
    std::memcpy(code + 64, tail, sizeof(tail));
    MemoryBarrier();
}
}

int resident_allocate_execute(void *opaque) {
    auto *o = static_cast<owner *>(opaque);
    auto *a = whp::code_memory::allocator();
    auto *code = static_cast<unsigned char *>(a->mem_map(4096, a->user_data));
    if (!code) return -3;
    o->entry = code + 16;
    publish(code, o->seed, o);
    if (a->mem_protect(code, 4096, PROT_READ_EXEC, a->user_data)) return -4;
    // Exercise the same data-only callback while resident, alternating exact
    // prefix owners and consuming the resulting CI callable immediately.
    // These 64 updates must not add to the one real-code publication service.
    owner alternate=*o;
    for(unsigned n=0;n<64;++n) {
        const prefix expected{n&1?o:&alternate,&fallback};
        if(!a->mem_write_data || a->mem_write_data(code,&expected,sizeof(expected),a->user_data)) return -6;
        const auto &actual=*reinterpret_cast<const prefix *>(code);
        if(actual.source!=expected.source || actual.ci!=expected.ci ||
           actual.ci(actual.source,o->entry)!=77) return -7;
    }
    const int result = execute(o);
    if (a->mem_unmap(code, 4096, a->user_data)) return -5;
    return result;
}

int main() {
    auto *o = static_cast<owner *>(VirtualAlloc(nullptr, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
    if (!o) return 1;
    o->identity = 0x123456789abcdef0ull;
    bool pass = whp::initialize() && whp::add_runtime_modules() &&
        whp::code_memory::initialize(65536) && whp::add_memory(o, 4096, true);
    auto *a = whp::code_memory::allocator();
    unsigned completed = 0;
    unsigned char *previous = nullptr;
    for (unsigned seed = 0; pass && seed < 256; ++seed) {
        auto *code = static_cast<unsigned char *>(a->mem_map(4096, a->user_data));
        if (!code || (previous && code != previous)) { pass = false; break; }
        previous = code;
        MEMORY_BASIC_INFORMATION info{};
        // Committed when it is mapped, host-executable (host threads run its code too).
        pass = VirtualQuery(code, &info, sizeof(info)) && info.State == MEM_COMMIT &&
            info.Protect == PAGE_EXECUTE_READWRITE;
        o->entry = code + 16;
        publish(code, seed, o);
        pass = pass && a->mem_protect(code, 4096, PROT_READ_EXEC, a->user_data) == 0;
        const int result = pass ? whp::enter(execute, o) : -1;
        if (result != static_cast<int>(seed + 2)) pass = false;
        else ++completed;
        pass = a->mem_unmap(code, 4096, a->user_data) == 0 && pass;
    }
    unsigned resident_completed = 0;
    for (unsigned seed = 0; pass && seed < 64; ++seed) {
        o->seed = seed;
        const int result = whp::enter(resident_allocate_execute, o);
        if (result != static_cast<int>(seed + 2) || whp::code_memory::allocated_bytes()) pass = false;
        else ++resident_completed;
    }
    // Whole-pool exhaustion, exact reuse, alignment rejection and double free.
    void *whole = pass ? a->mem_map(65536, a->user_data) : nullptr;
    pass = pass && whole && !a->mem_map(4096, a->user_data) &&
        !a->mem_map(1, a->user_data) && !a->mem_map(0, a->user_data);
    if (whole) {
        pass = a->mem_unmap(whole, 65536, a->user_data) == 0 && pass;
        pass = a->mem_unmap(whole, 65536, a->user_data) != 0 && pass;
    }
    if (pass) pass = check_mir_contexts();
    if (pass) pass = check_mir_prefix_data();
    const bool stopped = whp::shutdown();
    if (stopped) VirtualFree(o, 0, MEM_RELEASE);
    std::printf("WHP production code allocator/prefix/link/republication: host=%u resident=%u %s; host backing RWX\n",
        completed, resident_completed, pass && stopped ? "PASS" : "FAIL");
    return pass && stopped ? 0 : 1;
}
