// MIR must keep the canonical guest GPR bank across threaded entries, including
// constrained x64 instructions and ordinary helper calls under spill pressure.
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include "component/cpu/x86/native/para/x64_state.h"
#include "component/cpu/x86/native/para/x64_integer_emitter.h"
#include "mir.h"
#include "mir-gen.h"
using u64=uint64_t;
extern "C" __attribute__((noinline)) u64 pinned_test_helper(u64 a,u64 b,u64 c,u64 d,u64 e) {
    asm volatile("pxor %%xmm0,%%xmm0; pxor %%xmm1,%%xmm1; pxor %%xmm2,%%xmm2; "
                 "pxor %%xmm3,%%xmm3; pxor %%xmm4,%%xmm4; pxor %%xmm5,%%xmm5"
                 ::: "xmm0","xmm1","xmm2","xmm3","xmm4","xmm5");
    return (a^b)+(c^d)+e;
}

extern "C" __attribute__((noinline)) double pinned_test_fp_helper(double a,double b) {
    return a+b+10.0;
}

struct test_case {
    void *first{}, *finish{}, *second{}; std::array<u64,24> result{};
    std::array<u64,3> scalar{}, addresses{}; u64 scalar_result{};
};
int main() {
    unsigned checks=0,failed=0;
    // The real scheduler/admission emitters must leave all guest SSE lanes and
    // flags intact on both their hot and cold edges.
    for(unsigned guard=0;guard<2;++guard)for(unsigned taken=0;taken<2;++taken) {
        auto mc=MIR_init();X86::x64::pinned_integer_artifact code;
        auto edge=guard?code.mask_rejected_neutral(15,0,1):code.deadline_neutral();
        code.mov_imm(0,0);code.byte(0xc3);code.bind(edge);code.mov_imm(0,1);code.byte(0xc3);
        void *entry=_MIR_publish_code(mc,code.code.data(),code.code.size());
        u64 mask=taken;X86::x64::state s{};asm volatile("fxsave64 %0":"=m"(s.fp));
        // R13 is master - deadline: below zero, budget is left.
        s.cpu=&mask;s.remaining=taken?0:-4096;s.flags=0xcd7;s.gpr[1]=0x87654321;
        std::array<unsigned char,128> expected{};
        for(unsigned n=0;n<expected.size();++n)expected[n]=static_cast<unsigned char>(n*37+17);
        std::memcpy(s.fp+160,expected.data(),128);
        X86::x64::emusyne_x64_enter(&s,entry);
        checks+=4;
        failed+=std::memcmp(s.fp+160,expected.data(),128)!=0;
        failed+=s.gpr[0]!=taken;failed+=s.gpr[1]!=0x87654321;failed+=s.flags!=0xcd7;
        MIR_finish(mc);
    }
    const bool guest_xmm=std::getenv("PC_PIN_GUEST_XMM")!=nullptr;
    for(unsigned opt=0;opt<4;++opt) for(unsigned kind=0;kind<26;++kind) for(unsigned dest=0;dest<8;++dest) {
        if (const char *only=std::getenv("PC_PIN_KIND"); only && kind!=std::strtoul(only,nullptr,10)) continue;
        std::printf("pinned MIR opt=%u kind=%u dest=%u\n",opt,kind,dest);std::fflush(stdout);
        auto mc=MIR_init(); auto mod=MIR_new_module(mc,"pins");
        MIR_type_t rt=MIR_T_I64;
        auto proto=MIR_new_proto(mc,"helper",1,&rt,5,MIR_T_I64,"a",MIR_T_I64,"b",MIR_T_I64,"c",MIR_T_I64,"d",MIR_T_I64,"e");
        MIR_type_t fp_rt=MIR_T_D;
        auto fp_proto=MIR_new_proto(mc,"fp_helper",1,&fp_rt,2,MIR_T_D,"a",MIR_T_D,"b");
        std::array<MIR_item_t,2> funcs{};
        for(unsigned part=0;part<2;++part) {
            auto fi=MIR_new_func(mc,part?"second":"first",0,nullptr,0);funcs[part]=fi;
            auto fn=fi->u.func;
            const char *pins[]{"rax","rcx","rdx","rbx","r12","rbp","rsi","rdi"};
            std::array<MIR_reg_t,8> g{};
            for(unsigned n=0;n<8;++n) {char name[16];std::snprintf(name,sizeof(name),"g%u",n);g[n]=MIR_new_global_func_reg(mc,fn,MIR_T_I64,name,pins[n]);}
            auto cpu=MIR_new_global_func_reg(mc,fn,MIR_T_I64,"cpu","r15");
            auto entry=MIR_new_global_func_reg(mc,fn,MIR_T_I64,"entry","r14");
            auto budget=MIR_new_global_func_reg(mc,fn,MIR_T_I64,"budget","r13");
            auto r=[&](MIR_reg_t v){return MIR_new_reg_op(mc,v);};
            auto i=[&](u64 v){return MIR_new_uint_op(mc,v);};
            auto m=[&](size_t off){return MIR_new_mem_op(mc,MIR_T_I64,off,cpu,0,1);};
            auto ap=[&](MIR_insn_t insn){MIR_append_insn(mc,fi,insn);};
            auto temp=MIR_new_func_reg(mc,fn,MIR_T_I64,"temp");
            if(part==0) {
                std::array<MIR_reg_t,24> live{};
                for(unsigned n=0;n<live.size();++n) {char name[16];std::snprintf(name,sizeof(name),"live%u",n);live[n]=MIR_new_func_reg(mc,fn,MIR_T_I64,name);ap(MIR_new_insn(mc,MIR_ADD,r(live[n]),r(g[n%8]),i(n+1)));}
                if(kind==0)ap(MIR_new_insn(mc,MIR_ADD,r(g[dest]),r(g[dest]),i(13)));
                if(kind==1)ap(MIR_new_insn(mc,MIR_LSH,r(g[dest]),r(g[2]),r(g[1])));
                if(kind==2)ap(MIR_new_insn(mc,MIR_UDIV,r(g[dest]),r(g[0]),r(g[3])));
                if(kind==3) {
                    ap(MIR_new_insn(mc,MIR_MOV,r(temp),i(reinterpret_cast<u64>(&pinned_test_helper))));
                    ap(MIR_new_call_insn(mc,8,MIR_new_ref_op(mc,proto),r(temp),r(g[dest]),r(g[0]),r(g[1]),r(g[2]),r(g[3]),r(g[5])));
                }
                if(kind>=4 && kind<16) {
                    const MIR_insn_code_t comparisons[]{MIR_FEQ,MIR_FNE,MIR_FLT,MIR_FLE,MIR_FGT,MIR_FGE,
                                                       MIR_DEQ,MIR_DNE,MIR_DLT,MIR_DLE,MIR_DGT,MIR_DGE};
                    const bool single=kind<10;
                    const auto type=single?MIR_T_F:MIR_T_D;
                    auto lhs=MIR_new_func_reg(mc,fn,type,"lhs");
                    auto rhs=MIR_new_func_reg(mc,fn,type,"rhs");
                    ap(MIR_new_insn(mc,single?MIR_FMOV:MIR_DMOV,r(lhs),single?MIR_new_float_op(mc,0.25f):MIR_new_double_op(mc,0.25)));
                    ap(MIR_new_insn(mc,single?MIR_FMOV:MIR_DMOV,r(rhs),single?MIR_new_float_op(mc,0.5f):MIR_new_double_op(mc,0.5)));
                    ap(MIR_new_insn(mc,comparisons[kind-4],r(g[dest]),r(lhs),r(rhs)));
                }
                if(kind==16) {
                    auto lhs=MIR_new_func_reg(mc,fn,MIR_T_D,"lhs");
                    auto rhs=MIR_new_func_reg(mc,fn,MIR_T_D,"rhs");
                    auto value=MIR_new_func_reg(mc,fn,MIR_T_D,"value");
                    ap(MIR_new_insn(mc,MIR_DMOV,r(lhs),MIR_new_double_op(mc,0.25)));
                    ap(MIR_new_insn(mc,MIR_DMOV,r(rhs),MIR_new_double_op(mc,0.5)));
                    ap(MIR_new_insn(mc,MIR_MOV,r(temp),i(reinterpret_cast<u64>(&pinned_test_fp_helper))));
                    ap(MIR_new_call_insn(mc,5,MIR_new_ref_op(mc,fp_proto),r(temp),r(value),r(lhs),r(rhs)));
                    ap(MIR_new_insn(mc,MIR_D2I,r(g[dest]),r(value)));
                }
                if(kind==17) {
                    std::array<MIR_reg_t,24> fp_live{};
                    for(unsigned n=0;n<fp_live.size();++n) {
                        char name[16];std::snprintf(name,sizeof name,"fp_live%u",n);
                        fp_live[n]=MIR_new_func_reg(mc,fn,MIR_T_D,name);
                        ap(MIR_new_insn(mc,MIR_I2D,r(fp_live[n]),r(g[n%8])));
                        ap(MIR_new_insn(mc,MIR_DADD,r(fp_live[n]),r(fp_live[n]),MIR_new_double_op(mc,n+0.5)));
                    }
                    auto value=MIR_new_func_reg(mc,fn,MIR_T_D,"fp_result");
                    ap(MIR_new_insn(mc,MIR_MOV,r(temp),i(reinterpret_cast<u64>(&pinned_test_fp_helper))));
                    ap(MIR_new_call_insn(mc,5,MIR_new_ref_op(mc,fp_proto),r(temp),r(value),r(fp_live[0]),r(fp_live[1])));
                    ap(MIR_new_insn(mc,MIR_D2I,r(g[dest]),r(value)));
                    for(unsigned n=0;n<fp_live.size();++n)
                        ap(MIR_new_insn(mc,MIR_DMOV,MIR_new_mem_op(mc,MIR_T_D,offsetof(test_case,result)+n*8,cpu,0,1),r(fp_live[n])));
                } else for(unsigned n=0;n<live.size();++n)ap(MIR_new_insn(mc,MIR_MOV,m(offsetof(test_case,result)+n*8),r(live[n])));
                if(kind>=18) {
                    // Address-taking forces all three scalar SSE inputs into
                    // spill slots. The old rewrite tried ops[-1] as an address.
                    std::array<MIR_reg_t,3> args{};
                    for(unsigned n=0;n<3;++n) {
                        char name[16];std::snprintf(name,sizeof name,"scalar%u",n);
                        args[n]=MIR_new_func_reg(mc,fn,MIR_T_I64,name);
                        ap(MIR_new_insn(mc,MIR_MOV,r(args[n]),m(offsetof(test_case,scalar)+n*8)));
                        ap(MIR_new_insn(mc,MIR_ADDR,r(temp),r(args[n])));
                        ap(MIR_new_insn(mc,MIR_MOV,m(offsetof(test_case,addresses)+n*8),r(temp)));
                    }
                    auto scalar_output=MIR_new_func_reg(mc,fn,MIR_T_I64,"scalar_output");
                    ap(MIR_new_insn(mc,static_cast<MIR_insn_code_t>(MIR_F32ADD+kind-18),
                                   r(scalar_output),r(args[0]),r(args[1]),r(args[2])));
                    if(dest&1) {
                        auto out_address=MIR_new_func_reg(mc,fn,MIR_T_I64,"out_address");
                        ap(MIR_new_insn(mc,MIR_ADDR,r(out_address),r(scalar_output)));
                        ap(MIR_new_insn(mc,MIR_MOV,m(offsetof(test_case,addresses)),r(out_address)));
                    }
                    ap(MIR_new_insn(mc,MIR_MOV,m(offsetof(test_case,scalar_result)),r(scalar_output)));
                    ap(MIR_new_insn(mc,MIR_MOV,r(g[dest]),r(scalar_output)));
                }
                ap(MIR_new_insn(mc,MIR_SUB,r(budget),r(budget),i(1)));
                ap(MIR_new_insn(mc,MIR_MOV,r(entry),m(offsetof(test_case,second))));
            } else {
                for(unsigned n=0;n<8;++n)ap(MIR_new_insn(mc,MIR_ADDS,r(g[n]),r(g[n]),i(n+1)));
                ap(MIR_new_insn(mc,MIR_SUB,r(budget),r(budget),i(2)));
                ap(MIR_new_insn(mc,MIR_MOV,r(entry),m(offsetof(test_case,finish))));
            }
            ap(MIR_new_insn(mc,MIR_JRET,r(entry)));MIR_finish_func(mc);
        }
        MIR_finish_module(mc);MIR_load_module(mc,mod);MIR_gen_init(mc);MIR_gen_set_optimize_level(mc,opt);
        MIR_gen_set_x86_guest_xmm(mc,guest_xmm);
        FILE *debug=nullptr;
        if(std::getenv("PC_PIN_DEBUG") && opt==2 && kind==3 && dest==7) {debug=std::fopen("cmake-build-whp-benchmark/pinned-mir-debug.log","w");MIR_gen_set_debug_file(mc,debug);MIR_gen_set_debug_level(mc,2);}
        MIR_link(mc,MIR_set_gen_interface,nullptr);
        test_case c{};c.first=MIR_gen(mc,funcs[0]);c.second=MIR_gen(mc,funcs[1]);
        if(debug) {MIR_gen_set_debug_file(mc,nullptr);std::fclose(debug);
            auto f=std::fopen("cmake-build-whp-benchmark/pinned-mir-debug.bin","wb");std::fwrite(funcs[0]->u.func->machine_code,1,funcs[0]->u.func->machine_code_len,f);std::fclose(f);
        }
        // A direct shim enters the first MIR block; its JRET enters the second.
        // Only the second block returns to the outer ABI adapter.
        const uint8_t ret=0xc3;c.finish=_MIR_publish_code(mc,&ret,1);
        std::vector<uint8_t> shim{0x41,0xff,0x27}; // jmp [r15]
        void *direct=_MIR_publish_code(mc,shim.data(),shim.size());
        for(unsigned seed=0;seed<32;++seed) {
            X86::x64::state s{};asm volatile("fxsave64 %0":"=m"(s.fp));s.flags=2;s.cpu=&c;s.remaining=100;
            uint32_t initial_mxcsr{};std::memcpy(&initial_mxcsr,s.fp+24,4);
            std::array<unsigned char,128> xmm_expected{};
            for(unsigned n=0;n<xmm_expected.size();++n)xmm_expected[n]=static_cast<unsigned char>(n*37+seed*13);
            std::memcpy(s.fp+160,xmm_expected.data(),xmm_expected.size());
            for(unsigned n=0;n<8;++n)s.gpr[n]=0x12345u+seed*17+n*23;
            s.gpr[1]=(seed%15)+1;s.gpr[3]=seed+3;
            std::array<uint32_t,8> expected{};for(unsigned n=0;n<8;++n)expected[n]=s.gpr[n];
            std::array<u64,24> results{};for(unsigned n=0;n<24;++n)results[n]=u64(expected[n%8])+n+1;
            if(kind==17)for(unsigned n=0;n<24;++n) {
                double value=double(expected[n%8])+n+0.5;std::memcpy(&results[n],&value,sizeof value);
            }
            if(kind==0)expected[dest]+=13;
            if(kind==1)expected[dest]=u64(expected[2])<<expected[1];
            if(kind==2)expected[dest]=expected[0]/expected[3];
            if(kind==3)expected[dest]=pinned_test_helper(expected[0],expected[1],expected[2],expected[3],expected[5]);
            if(kind>=4 && kind<16) {const bool values[]{false,true,true,true,false,false};expected[dest]=values[(kind-4)%6];}
            if(kind==16)expected[dest]=10;
            if(kind==17)expected[dest]=expected[0]+expected[1]+12;
            u64 scalar_expected=0;
            if(kind>=18) {
                const unsigned op=kind-18,round=seed%4;
                c.scalar={op==4?0x40100000u:op==5?0x01000001u:0x3fc00000u,0x40000000u,round<<13};
                const uint32_t exact[]{0x40600000,0xbf000000,0x40400000,0x3f400000,0x3fc00000};
                scalar_expected=op<5?exact[op]:op==5?(round==2?0x4b800001u:0x4b800000u):
                    op==7?1u:(round==0 || round==2?2u:1u);
                if(op>=5)scalar_expected|=u64{0x20}<<32;
                expected[dest]=static_cast<uint32_t>(scalar_expected);
            }
            for(unsigned n=0;n<8;++n)expected[n]+=n+1;
            X86::x64::emusyne_x64_enter(&s,direct);
            if(kind>=18) {++checks;if(c.scalar_result!=scalar_expected) {
                ++failed;std::printf("FAIL scalar SSE actual=%llx expected=%llx\n",
                    static_cast<unsigned long long>(c.scalar_result),static_cast<unsigned long long>(scalar_expected));
            } ++checks;uint32_t after_mxcsr{};std::memcpy(&after_mxcsr,s.fp+24,4);failed+=after_mxcsr!=initial_mxcsr;}
            if(guest_xmm) {++checks;if(std::memcmp(s.fp+160,xmm_expected.data(),128)) {
                ++failed;std::printf("FAIL full guest XMM bank opt=%u kind=%u dest=%u seed=%u\n",opt,kind,dest,seed);
            }}
            for(unsigned n=0;n<8;++n) {++checks;if(s.gpr[n]!=expected[n]){++failed;std::printf("FAIL g%u actual=%x expected=%x\n",n,s.gpr[n],expected[n]);}}
            for(unsigned n=0;n<24;++n){++checks;if(c.result[n]!=results[n])++failed;}
            ++checks;if(s.remaining!=97)++failed;
        }
        MIR_gen_finish(mc);MIR_finish(mc);
    }
    std::printf("pinned MIR: %u checks, %u failures\n",checks,failed);return failed?1:0;
}
