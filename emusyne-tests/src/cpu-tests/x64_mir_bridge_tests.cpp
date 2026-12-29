#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <array>
#include <cstdio>
#include <cstring>
#include <vector>
#include <cstdint>
#include "component/cpu/x86/native/para/x64_state.h"
#include "component/cpu/x86/native/para/x64_integer_emitter.h"
#include "mir.h"
#include "mir-gen.h"
#ifdef X64_BRIDGE_WHP
#include "whp_runtime.h"
#include "whp_code_memory.h"
#endif
extern "C" void emusyne_x64_call_mir();
using u64=uint64_t;
static void imm64(std::vector<uint8_t>&b,u64 v) {for(unsigned n=0;n<8;++n)b.push_back(v>>(8*n));}

struct alignas(16) fx_image { unsigned char bytes[512]; };

static void save_fx(fx_image &image) {
    asm volatile("fxsave64 %0" : "=m"(image) : : "memory");
}

static void restore_fx(const fx_image &image) {
    asm volatile("fxrstor64 %0" : : "m"(image) : "memory");
}

static void prepare_x87_image(unsigned char (&image)[512], uint16_t control,
                              const long double &st0, const long double &st1) {
    fx_image ambient{};
    save_fx(ambient);
    // FLD st1 followed by FLD st0 gives the requested logical stack order.
    asm volatile("fninit\n\tfldcw %0\n\tfldt %1\n\tfldt %2\n\tfxsave64 %3\n\tfninit"
                 : : "m"(control), "m"(st1), "m"(st0), "m"(image) : "memory");
    restore_fx(ambient);
}

static long double read_x87_st0(const unsigned char (&image)[512]) {
    fx_image ambient{};
    long double result{};
    save_fx(ambient);
    asm volatile("fxrstor64 %1\n\tfstpt %0\n\tfninit"
                 : "=m"(result) : "m"(image) : "memory");
    restore_fx(ambient);
    return result;
}

struct alignas(4096) bridge_case {
    X86::x64::state state;
    std::array<u64,2> anchors;
    std::array<u64,24> survived;
    void (*run)(X86::x64::state*,void*,u64*,u64);
    void *direct;
    u64 seed;
    unsigned faults;
    fx_image ambient_before, ambient_after;
    alignas(4096) unsigned char page[4096];
};

// Entered with the caller's own x87 and SSE state noted on both sides.
static int enter_noted(void *opaque) {
    auto &c=*static_cast<bridge_case*>(opaque);
    save_fx(c.ambient_before);
    X86::x64::emusyne_x64_enter(&c.state,c.direct);
    save_fx(c.ambient_after);
    return 0;
}
#ifdef X64_BRIDGE_WHP
static constexpr u64 fault_alias=0x900000000ull;
static bool fault(void *opaque,whp::fault_context &context) {
    auto &c=*static_cast<bridge_case*>(opaque);
    if(context.address!=fault_alias || (context.error&2))return false;
    ++c.faults;
    return whp::map_memory(fault_alias,c.page,4096,false);
}

static int execute(void *opaque) {
    auto &c=*static_cast<bridge_case*>(opaque);
    if(!whp::unmap_memory(fault_alias,4096))return 1;
    c.run(&c.state,c.direct,c.survived.data(),c.seed);
    return 0;
}
#endif
int main() {
    auto *test=static_cast<bridge_case*>(VirtualAlloc(nullptr,sizeof(bridge_case),MEM_RESERVE|MEM_COMMIT,PAGE_READWRITE));
    if(!test)return 1;
#ifdef X64_BRIDGE_WHP
    if(!whp::initialize() || !whp::add_runtime_modules() || !whp::code_memory::initialize() ||
       !whp::add_memory(test,sizeof(*test),true) || !whp::set_fault_handler(test,fault))return 2;
#endif
    unsigned checks=0, failures=0;
    for(unsigned level=0;level<4;++level) {
        #ifdef X64_BRIDGE_WHP
        auto mc=MIR_init2(nullptr,whp::code_memory::allocator());
#else
        auto mc=MIR_init();
#endif
        auto mod=MIR_new_module(mc,"bridge");
        auto cb=MIR_new_func(mc,"callback",0,nullptr,1,MIR_T_P,"s");
        auto s=MIR_reg(mc,"s",cb->u.func);
        auto t=MIR_new_func_reg(mc,cb->u.func,MIR_T_I64,"t");
        auto r=[&](MIR_reg_t v){return MIR_new_reg_op(mc,v);};
        auto mem=[&](MIR_type_t ty,int off,MIR_reg_t base){return MIR_new_mem_op(mc,ty,off,base,0,1);};
        auto append=[&](MIR_insn_t i){MIR_append_insn(mc,cb,i);};
        for(unsigned n=0;n<8;++n) {
            append(MIR_new_insn(mc,MIR_MOV,r(t),mem(MIR_T_U32,n*4,s)));
            append(MIR_new_insn(mc,MIR_ADDS,r(t),r(t),MIR_new_uint_op(mc,0x11111111u*(n+1))));
            append(MIR_new_insn(mc,MIR_MOV,mem(MIR_T_U32,n*4,s),r(t)));
        }
        append(MIR_new_insn(mc,MIR_MOV,r(t),mem(MIR_T_U32,32,s)));
        append(MIR_new_insn(mc,MIR_XOR,r(t),r(t),MIR_new_uint_op(mc,X86::x64::live_flags)));
        append(MIR_new_insn(mc,MIR_MOV,mem(MIR_T_U32,32,s),r(t)));
        append(MIR_new_insn(mc,MIR_MOV,r(t),mem(MIR_T_I64,40,s)));
        append(MIR_new_insn(mc,MIR_SUB,r(t),r(t),MIR_new_uint_op(mc,7)));
        append(MIR_new_insn(mc,MIR_MOV,mem(MIR_T_I64,40,s),r(t)));
        append(MIR_new_insn(mc,MIR_MOV,r(t),mem(MIR_T_U64,64+160,s)));
        append(MIR_new_insn(mc,MIR_XOR,r(t),r(t),MIR_new_uint_op(mc,0x123456789abcdef0ull)));
        append(MIR_new_insn(mc,MIR_MOV,mem(MIR_T_U64,64+160,s),r(t)));
        #ifdef X64_BRIDGE_WHP
        append(MIR_new_insn(mc,MIR_MOV,r(t),MIR_new_uint_op(mc,fault_alias)));
        append(MIR_new_insn(mc,MIR_MOV,r(t),mem(MIR_T_U32,0,t)));
        append(MIR_new_insn(mc,MIR_MOV,mem(MIR_T_U64,56,s),r(t)));
#endif
        append(MIR_new_ret_insn(mc,0)); MIR_finish_func(mc);
        auto proto=MIR_new_proto(mc,"enter_proto",0,nullptr,2,MIR_T_P,"s",MIR_T_P,"entry");
        auto outer=MIR_new_func(mc,"outer",0,nullptr,4,MIR_T_P,"s",MIR_T_P,"entry",MIR_T_P,"out",MIR_T_I64,"seed");
        auto fn=outer->u.func;
        auto os=MIR_reg(mc,"s",fn), entry=MIR_reg(mc,"entry",fn), out=MIR_reg(mc,"out",fn), seed=MIR_reg(mc,"seed",fn);
        std::array<MIR_reg_t,24> live{};
        for(unsigned n=0;n<live.size();++n) {
            char name[24]; std::snprintf(name,sizeof(name),"live%u",n);
            live[n]=MIR_new_func_reg(mc,fn,MIR_T_I64,name);
            MIR_append_insn(mc,outer,MIR_new_insn(mc,MIR_ADD,r(live[n]),r(seed),MIR_new_uint_op(mc,n+1)));
        }
        auto target=MIR_new_func_reg(mc,fn,MIR_T_I64,"target");
        MIR_append_insn(mc,outer,MIR_new_insn(mc,MIR_MOV,r(target),MIR_new_uint_op(mc,reinterpret_cast<uintptr_t>(&X86::x64::emusyne_x64_enter))));
        MIR_append_insn(mc,outer,MIR_new_call_insn(mc,4,MIR_new_ref_op(mc,proto),r(target),r(os),r(entry)));
        for(unsigned n=0;n<live.size();++n)
            MIR_append_insn(mc,outer,MIR_new_insn(mc,MIR_MOV,mem(MIR_T_U64,n*8,out),r(live[n])));
        MIR_append_insn(mc,outer,MIR_new_ret_insn(mc,0)); MIR_finish_func(mc);
        MIR_finish_module(mc); MIR_load_module(mc,mod); MIR_gen_init(mc); MIR_gen_set_optimize_level(mc,level);
        MIR_link(mc,MIR_set_gen_interface,nullptr);
        void *callback=MIR_gen(mc,cb);
        auto run=reinterpret_cast<void(*)(X86::x64::state*,void*,u64*,u64)>(MIR_gen(mc,outer));
        // Guest bank writes, a MIR callback, then more direct instructions. MOV
        // deliberately preserves the flags exported by the callback.
        std::vector<uint8_t> code{0xB8,0xEF,0xCD,0xAB,0x89,0x41,0xBC,0x44,0x33,0x22,0x11,0x49,0xBA};
        imm64(code,reinterpret_cast<uintptr_t>(callback));
        code.insert(code.end(),{0x49,0xBB}); imm64(code,reinterpret_cast<uintptr_t>(&emusyne_x64_call_mir));
        code.insert(code.end(),{0x41,0xFF,0xD3,0xBF,0xEF,0xBE,0xAD,0xDE,
            0x4D,0x89,0x37,0x4D,0x89,0x6F,0x08,0xC3});
        void *direct=_MIR_publish_code(mc,code.data(),code.size());
        for(unsigned sample=0;sample<128;++sample) {
            auto &state=test->state; state={};
            asm volatile("fxsave64 %0" : "=m"(state.fp));
            std::array<u64,32> fp{};
            for(unsigned n=0;n<32;++n) fp[n]=0x0123456789abcdefull^(u64(n+1)*0x102030405060708ull);
            std::memcpy(state.fp+160,fp.data(),256);
            const unsigned bits[]{0,2,4,6,7,10,11};
            state.flags=0x202;
            for(unsigned n=0;n<7;++n) if(sample&(1u<<n))state.flags|=1u<<bits[n];
            const auto expected_flags=state.flags^X86::x64::live_flags;
            std::array<uint32_t,8> expected{};
            for(unsigned n=0;n<8;++n)state.gpr[n]=0x89abcdefu^(sample*0x10101u+n);
            for(unsigned n=0;n<8;++n)expected[n]=(n==0?0x89abcdefu:n==4?0x11223344u:state.gpr[n])+0x11111111u*(n+1);
            expected[7]=0xdeadbeef;
            state.remaining=1000+sample;
            auto &anchors=test->anchors; anchors={}; state.cpu=anchors.data();
            auto &survived=test->survived; survived={};
            const u64 seed_value=0xabcdef0987654321ull+sample;
            #ifdef X64_BRIDGE_WHP
            test->run=run; test->direct=direct; test->seed=seed_value;
            const uint32_t marker=0xc0decafe;
            std::memcpy(test->page,&marker,4);
            const auto before_faults=test->faults;
            if(whp::enter(execute,test)!=0)return 3;
            checks+=2;
            if(test->faults!=before_faults+1 || state.reserved!=marker)++failures;
#else
            run(&state,direct,survived.data(),seed_value);
#endif
            for(unsigned n=0;n<8;++n){++checks;if(state.gpr[n]!=expected[n])++failures;}
            for(unsigned n=0;n<24;++n){++checks;if(survived[n]!=seed_value+n+1)++failures;}
            fp[0]^=0x123456789abcdef0ull;
            checks+=5;
            if(state.flags!=expected_flags || state.remaining!=993+sample || anchors[0]!=reinterpret_cast<uintptr_t>(direct) || anchors[1]!=993+sample || std::memcmp(state.fp+160,fp.data(),256)) {
                ++failures;
                if(sample<3)std::printf("FAIL bridge level=%u sample=%u flags=%x/%x remaining=%lld P=%llx/%llx\n",level,sample,state.flags,expected_flags,(long long)state.remaining,(unsigned long long)anchors[0],(unsigned long long)reinterpret_cast<uintptr_t>(direct));
            }
        }

        // The x86-host backend needs actual x87 width, not the binary64
        // approximation of PC64. Execute one add on each side of a MIR seam.
        // 2^-60 disappears at PC53 but remains representable at PC64.
        std::vector<uint8_t> x87_code{0x49,0xBA};
        imm64(x87_code,reinterpret_cast<uintptr_t>(callback));
        x87_code.insert(x87_code.end(),{0x49,0xBB});
        imm64(x87_code,reinterpret_cast<uintptr_t>(&emusyne_x64_call_mir));
        x87_code.insert(x87_code.end(),{0xD8,0xC1,0x41,0xFF,0xD3,0xD8,0xC1,0xC3});
        void *x87_direct=_MIR_publish_code(mc,x87_code.data(),x87_code.size());
        for(const uint16_t control:{uint16_t(0x007f),uint16_t(0x027f),uint16_t(0x037f)}) {
            auto &state=test->state;state={};state.cpu=test->anchors.data();state.flags=2;
            const long double one=1.0L,increment=0x1p-60L;
            prepare_x87_image(state.fp,control,one,increment);
            test->direct=x87_direct;
#ifdef X64_BRIDGE_WHP
            // Its callback reads fault_alias, which is memory in the VM alone.
            if(whp::enter(enter_noted,test)!=0)return 3;
#else
            enter_noted(test);
#endif
            const long double result=read_x87_st0(state.fp);
            const bool extended=(control&0x0300)==0x0300;
            checks+=3;
            if((extended ? result!=one+0x1p-59L : result!=one) ||
               std::memcmp(test->ambient_before.bytes,test->ambient_after.bytes,24)!=0 ||
               state.remaining!=-7) {
                ++failures;
                std::printf("FAIL x87 host width level=%u cw=%04x extended=%u remaining=%lld\n",
                            level,control,extended,(long long)state.remaining);
            }
        }
        // Execute the production scheduler encoder between local backedges.
        // Every defined guest arithmetic flag and DF must remain live, and
        // neither branch may disturb guest RCX while JRCXZ borrows that pin.
        X86::x64::pinned_integer_artifact loop;
        loop.add_mem_neutral(15,0,7);
        loop.add_mem_neutral(15,8,3,false);
        loop.mem(0x8d,13,13,7,true); // the clock runs up to the deadline, 0
        const auto due=loop.deadline_neutral();
        loop.byte(0xe9);
        loop.imm32(static_cast<uint32_t>(-static_cast<int64_t>(loop.code.size()+4)));
        loop.bind(due);loop.byte(0xc3);
        void *local_loop=_MIR_publish_code(mc,loop.code.data(),loop.code.size());
        for(unsigned flags=0;flags<128;++flags)
            for(int budget:{1,6,7,8,13,14,15,63,64,65,127,255}) {
                struct {u64 cycles;uint32_t count,padding;} counters{0,0xfffffffe,0xdeadbeef};
                X86::x64::state state{};
                prepare_x87_image(state.fp,0x037f,1.0L,0x1p-60L);
                std::array<unsigned char,160> expected_x87{};
                memcpy(expected_x87.data(),state.fp,expected_x87.size());
                std::array<uint32_t,8> expected{};
                for(unsigned n=0;n<8;++n)state.gpr[n]=expected[n]=0x81234567u+n*0x1020304u;
                state.flags=2;
                constexpr unsigned positions[]{0,2,4,6,7,10,11};
                for(unsigned n=0;n<7;++n)if(flags&(1u<<n))state.flags|=1u<<positions[n];
                const auto expected_flags=state.flags;
                state.remaining=-budget;state.cpu=&counters;
                X86::x64::emusyne_x64_enter(&state,local_loop);
                const u64 iterations=(budget+6)/7;
                ++checks;
                if((state.flags&X86::x64::live_flags)!=(expected_flags&X86::x64::live_flags) ||
                   memcmp(expected.data(),state.gpr,sizeof state.gpr) ||
                   memcmp(expected_x87.data(),state.fp,expected_x87.size()) ||
                   counters.cycles!=iterations*7 ||
                   counters.count!=uint32_t(0xfffffffeu+iterations*3) ||
                   counters.padding!=0xdeadbeef ||
                   state.remaining!=static_cast<int64_t>(iterations*7)-budget) {
                    ++failures;
                    printf("FAIL local backedge flags=%x budget=%d actual=%x cycles=%llu remaining=%lld\n",
                        expected_flags,budget,state.flags,(unsigned long long)counters.cycles,
                        (long long)state.remaining);
                }
            }
        // High-byte operands need REX-compatible scratch carriers. Test both
        // directions with all flag/DF combinations, including aliasing with
        // the temporarily borrowed legacy register.
        for(unsigned source=0;source<4;++source)
            for(unsigned destination=0;destination<4;++destination) {
                X86::x64::pinned_integer_artifact bytes;
                bytes.extract_high_byte(source);
                bytes.insert_high_byte(destination);
                bytes.byte(0xc3);
                void *copy=_MIR_publish_code(mc,bytes.code.data(),bytes.code.size());
                for(unsigned flags=0;flags<128;++flags) {
                    X86::x64::state state{};
                    prepare_x87_image(state.fp,0x037f,1.0L,0x1p-60L);
                    std::array<uint32_t,8> expected{};
                    for(unsigned n=0;n<8;++n)
                        state.gpr[n]=expected[n]=0x89ab1234u+n*0x1020304u+flags*0x10101u;
                    expected[destination]=(expected[destination]&~0xff00u)|(expected[source]&0xff00u);
                    state.flags=2;state.remaining=123;
                    constexpr unsigned positions[]{0,2,4,6,7,10,11};
                    for(unsigned n=0;n<7;++n)if(flags&(1u<<n))state.flags|=1u<<positions[n];
                    const auto expected_flags=state.flags;
                    X86::x64::emusyne_x64_enter(&state,copy);
                    ++checks;
                    if(state.flags!=expected_flags || state.remaining!=123 ||
                       memcmp(expected.data(),state.gpr,sizeof state.gpr)) {
                        ++failures;
                        printf("FAIL high-byte copy source=%u destination=%u flags=%x/%x\n",
                               source,destination,state.flags,expected_flags);
                    }
                }
            }
        for(const u64 mask:{u64(0),u64(1),u64(1)<<32,u64(1)<<63,0x8100000012345678ull}) {
            X86::x64::pinned_integer_artifact admission;
            const auto rejected=admission.mask_rejected_neutral(15,0,mask);
            admission.mov_imm(8,1);admission.mem(0x89,8,15,8,true);admission.byte(0xc3);
            admission.bind(rejected);
            admission.mov_imm(8,2);admission.mem(0x89,8,15,8,true);admission.byte(0xc3);
            void *entry=_MIR_publish_code(mc,admission.code.data(),admission.code.size());
            for(unsigned flags=0;flags<128;++flags)for(const u64 value:{u64(0),~mask,mask,~u64(0)}) {
                std::array<u64,2> admission_state{value,0};
                X86::x64::state state{};
                prepare_x87_image(state.fp,0x037f,1.0L,0x1p-60L);
                state.cpu=admission_state.data();state.remaining=123;state.flags=2;
                std::array<uint32_t,8> expected{};
                for(unsigned n=0;n<8;++n)state.gpr[n]=expected[n]=0x89abcdefu+n*0x10203u;
                constexpr unsigned positions[]{0,2,4,6,7,10,11};
                for(unsigned n=0;n<7;++n)if(flags&(1u<<n))state.flags|=1u<<positions[n];
                const auto expected_flags=state.flags;
                X86::x64::emusyne_x64_enter(&state,entry);
                ++checks;
                if(state.flags!=expected_flags || state.remaining!=123 ||
                   admission_state[0]!=value || admission_state[1]!=((value&mask)?2:1) ||
                   memcmp(expected.data(),state.gpr,sizeof state.gpr)) {
                    ++failures;printf("FAIL flag-neutral architectural admission\n");
                }
            }
        }
        MIR_gen_finish(mc); MIR_finish(mc);
    }
    std::printf("x64 MIR bridge: %u checks, %u failed\n",checks,failures);
    #ifdef X64_BRIDGE_WHP
    std::printf("WHP bridge exact faults: %u\n",test->faults);
    if(!whp::shutdown())return 4;
#endif
    VirtualFree(test,0,MEM_RELEASE);
    return failures?1:0;
}
