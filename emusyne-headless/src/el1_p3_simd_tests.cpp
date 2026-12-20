// Pentium III instruction tests through the real PC scheduler, CI/JIT and EL1 aperture.
// Expected packed results are independent integer calculations in the test, never JIT helpers.
#include "el1_host.h"
#include "pc_el1.h"
#include "system/pc/pc_bus.h"
#include "component/cpu/x86/x86_sse_estimates.h"
#include "component/cpu/x86/host_mmu/host_mmu.h"
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <thread>
#include <vector>

namespace {
constexpr u32 pd=0x1000, pt=0x2000, gdt=0x4000, idt=0x5000;
// Keep generated input vectors, result records, and control words disjoint as
// the directed matrix grows. Fault-test pages at 0x40ff8/0x41000 stay separate.
constexpr u32 code_base=0x10000, input=0x20000, input_bytes=0x10000;
constexpr u32 output=0x60000, output_bytes=0x10000, stack=0x80000;
constexpr u32 done=0x71000, fault_word=done+4, alias_output=done+16;
void put32(PC::core &pc,u32 a,u32 v) { std::memcpy(pc.ram_at(a),&v,4); }
u64 get64(PC::core &pc,u32 a) { u64 v; std::memcpy(&v,pc.ram_at(a),8); return v; }
struct expectation { u32 address; u64 value; u8 opcode; bool memory; };
struct program {
    std::vector<u8> bytes;
    void emit(std::initializer_list<u8> b) { bytes.insert(bytes.end(),b); }
    void imm(u32 v) { for(u32 i=0;i<4;++i)bytes.push_back(v>>(i*8)); }
    void absolute(u8 op,u8 modrm,u32 address) { emit({0x0f,op,modrm});imm(address); }
};
u64 packed_result(u8 op,u64 a,u64 b) {
    const u32 bits=(op==0xe3 || op==0xe4 || op==0xea || op==0xee)?16:8;
    const u64 mask=(u64{1}<<bits)-1;
    u64 result=0;
    for(u32 i=0;i<64/bits;++i) {
        const u32 av=(a>>(i*bits))&mask,bv=(b>>(i*bits))&mask;
        u32 value=0;
        switch(op) {
            case 0xda:value=av<bv?av:bv;break;
            case 0xde:value=av>bv?av:bv;break;
            case 0xe0:case 0xe3:value=(av+bv+1)/2;break;
            case 0xe4:value=(av*bv)>>16;break;
            case 0xea:value=i16(av)<i16(bv)?av:bv;break;
            case 0xee:value=i16(av)>i16(bv)?av:bv;break;
            case 0xf6:result+=av<bv?bv-av:av-bv;continue;
            default:std::abort();
        }
        result|=u64(value&mask)<<(i*bits);
    }
    return result;
}

int payload(void *arg) {
    auto &pc=*static_cast<PC::core *>(arg);
    // Cached execution runs to the next real device event, and a CFG region keeps a
    // back-edge loop inside its entry until a deadline. Give the fixture a short periodic
    // deadline so the cold CI region yields at a checkpoint and the warmed loop, including
    // its faulting instruction, re-enters native.
    for(u32 slice=0;slice<20000;++slice) {
        pc.scheduler.only_add_abs_w_tag(pc.clock.master_cycles+pc.clock.master_duration_for_cpu(100),0,
            nullptr,[](void *,u64,u64,u32){},nullptr,9);
        pc.scheduler.run_til_tag<false,scheduler_execution::bus_cpu_split>(9);
    }
    return 0;
}

int run(bool ci,bool copied,bool special,bool estimates,std::string_view fault_case) {
    const bool fault_test=!fault_case.empty();
    system_config config{};
    config.pc_execution.native = !ci;
    config.pc_execution.asynchronous = false;
    config.pc_execution.hot_threshold = 0;
    if(copied) { // copied bodies at first entry, MIR never
        config.pc_execution.asynchronous = true;
        config.pc_execution.hot_threshold = UINT32_MAX;
        config.pc_execution.tiered_compilation = true;
        config.pc_execution.mir_upgrades = false;
        config.pc_execution.baseline_threshold = 1;
    }

    config.pc_cpu=static_cast<i32>(PC::cpu_kind::pentium3);
    config.pc_bios=1;config.pc_ram_mb=16;config.pc_cpu_mhz=200;
    auto *machine=new PC::core(config); auto &pc=*machine;
    pc.reset();pc.scheduler.run.func[1]=pc.scheduler.run.func[0];
    if(!pc.host_mmu_enabled || !el1::install_pc_memory()) return 4;
    put32(pc,pd,pt|7);
    for(u32 p=0;p<1024;++p)put32(pc,pt+p*4,(p<<12)|0x67);
    const u64 descriptor=0x00cffa000000ffffull;
    std::memcpy(pc.ram_at(gdt+3*8),&descriptor,8);
    for(u32 vector:{6u,7u,13u,14u,19u}) {
        const u32 handler=0x8000+vector*32;
        const u64 gate=(handler&0xffffu)|(u64{0x1b}<<16)|(u64{0xef}<<40)|(u64{handler>>16}<<48);
        std::memcpy(pc.ram_at(idt+vector*8),&gate,8);
        program h;h.emit({0xc7,0x05});h.imm(fault_word);h.imm(vector);h.emit({0x8b,0x44,0x24,u8(vector==13 || vector==14?4:0),0xa3});h.imm(done+8);h.emit({0xeb,0xfe});
        std::memcpy(pc.ram_at(handler),h.bytes.data(),h.bytes.size());
    }
    std::memset(pc.ram_at(output),0xa5,output_bytes);
    put32(pc,done,0);put32(pc,fault_word,0);
    const std::array<u64,8> seeds={0,~u64{0},0x817f0080ffff0001ull,0x0102030405060708ull,
        0x7fff80000000ffffull,0x123456789abcdef0ull,0x800180027ffe7fffull,0xff00ff0000ff00ffull};
    std::memcpy(pc.ram_at(input),seeds.data(),sizeof seeds);
    program p;p.emit({0xb9});p.imm(64);
    const u32 loop=p.bytes.size();
    // Force an ordinary x87->MMX conversion on EVERY native loop, not merely during cold CI.
    put32(pc,input+160,0x3f800000);
    p.emit({0x0f,0x77,0xd9,0x05});p.imm(input+160); // EMMS; FLD m32 (1.0)
    p.emit({0x0f,0x6f,0xff}); // MOVQ mm7,mm7
    p.absolute(0x7f,0x3d,alias_output);
    std::vector<expectation> expected;
    const size_t cases_begin=p.bytes.size();
    for(u8 op:{0xda,0xde,0xe0,0xe3,0xe4,0xea,0xee,0xf6})
    for(u32 seed=0;seed<seeds.size();++seed)
    for(bool memory:{false,true}) {
        const u32 rhs=(seed+3)%seeds.size();
        p.absolute(0x6f,0x05,input+seed*8); // MOVQ mm0,[lhs]
        if(memory)p.absolute(op,0x05,input+rhs*8);
        else {p.absolute(0x6f,0x0d,input+rhs*8);p.emit({0x0f,op,0xc1});}
        const u32 address=output+expected.size()*8;
        p.absolute(0x7f,0x05,address);
        expected.push_back({address,packed_result(op,seeds[seed],seeds[rhs]),op,memory});
    }
    const auto add_expected=[&](u8 op,u64 value,bool memory=false) {
        const u32 address=output+expected.size()*8;
        expected.push_back({address,value,op,memory});return address;
    };
    // EMMS resets TOP even without a preceding MMX instruction. Keep FLD, EMMS and
    // FNSTSW together so native execution also tests an unpublished inline x87 stack.
    const auto save_top=[&](u32 top) {
        p.emit({0xdf,0xe0,0x25});p.imm(0x3800); // FNSTSW AX; AND EAX,TOP mask
        p.emit({0xa3});p.imm(add_expected(0x77,0xa5a5a5a500000000ull|(top<<11)));
    };
    for(u32 depth=1;depth<8;++depth) {
        p.emit({0x0f,0x77});
        for(u32 n=0;n<depth;++n) {p.emit({0xd9,0x05});p.imm(input+160);}
        save_top(8-depth);
        p.emit({0x0f,0x77});save_top(0);
        p.emit({0xd9,0x05});p.imm(input+160);save_top(7);
        p.emit({0xd9,0x1d});p.imm(add_expected(0x77,0xa5a5a5a53f800000ull));
        save_top(0);
    }
    // EMMS must publish deferred values without changing their physical payloads.
    // Read them back through fixed MMX registers after discarding the x87 stack.
    p.emit({0x0f,0x77});
    for(u32 n=0;n<3;++n) {
        put32(pc,input+64+n*4,0x3fa00000+n*0x200000); // 1.25, 1.5, 1.75
        p.emit({0xd9,0x05});p.imm(input+64+n*4);
    }
    p.emit({0x0f,0x77});save_top(0);
    for(u32 n=0;n<3;++n) {
        p.emit({0x0f,0x6f,u8(0xc0|(7-n))}); // MOVQ mm0,mm[physical slot]
        p.absolute(0x7f,0x05,add_expected(0x77,0xa000000000000000ull+(u64(n)<<61)));
    }
    // Restore the all-MMX bank expected by the rest of the packed matrix.
    p.emit({0x0f,0x6f,0xff});
    for(u32 seed=0;seed<seeds.size();++seed) {
        for(u8 order:{0x00,0xff,0x55,0xaa,0xe4,0x1b,0x39,0x93})for(bool memory:{false,true}) {
            const u64 source=seeds[seed];u64 result=0;
            for(u32 n=0;n<4;++n)result|=((source>>(((order>>(2*n))&3)*16))&0xffff)<<(16*n);
            if(memory)p.absolute(0x70,0x05,input+seed*8);
            else {p.absolute(0x6f,0x0d,input+seed*8);p.emit({0x0f,0x70,0xc1});}
            p.emit({order});p.absolute(0x7f,0x05,add_expected(0x70,result,memory));
        }
        for(u32 lane=0;lane<4;++lane)for(bool memory:{false,true}) {
            p.absolute(0x6f,0x05,input+seed*8);
            const u32 source=u32(seeds[(seed+1)%seeds.size()]);
            if(memory)p.absolute(0xc4,0x05,input+((seed+1)%seeds.size())*8);
            else {p.emit({0xb8});p.imm(source);p.emit({0x0f,0xc4,0xc0});}
            p.emit({u8(lane|0xf0)});
            const u64 result=(seeds[seed]&~(u64{0xffff}<<(lane*16)))|(u64(source&0xffff)<<(lane*16));
            p.absolute(0x7f,0x05,add_expected(0xc4,result,memory));
        }
        p.absolute(0x6f,0x0d,input+seed*8);
        for(u32 lane=0;lane<4;++lane) {
            p.emit({0x0f,0xc5,0xc1,u8(lane|0xf0)});
            p.emit({0xa3});p.imm(add_expected(0xc5,0xa5a5a5a500000000ull|((seeds[seed]>>(16*lane))&0xffff)));
        }
        u32 maskbits=0;for(u32 n=0;n<8;++n)maskbits|=((seeds[seed]>>(8*n+7))&1)<<n;
        p.emit({0x0f,0xd7,0xc1,0xa3});p.imm(add_expected(0xd7,0xa5a5a5a500000000ull|maskbits));
        p.absolute(0xe7,0x0d,add_expected(0xe7,seeds[seed],true));
        for(u32 m=0;m<seeds.size();++m) {
            u64 result=0xa5a5a5a5a5a5a5a5ull;
            for(u32 n=0;n<8;++n)if((seeds[m]>>(n*8))&0x80)
                result=(result&~(u64{0xff}<<(n*8)))|(seeds[seed]&(u64{0xff}<<(n*8)));
            p.absolute(0x6f,0x15,input+m*8);p.emit({0xbf});p.imm(add_expected(0xf7,result,true));
            p.emit({0x0f,0xf7,0xca});
        }
    }
    using vector=std::array<u32,4>;
    const vector lhs={0x10203040,0x80706050,0xabcdef01,0x88776655};
    const vector rhs={0xff00ff00,0x00000000,0x80000000,0x7fffffff};
    std::memcpy(pc.ram_at(input+128),lhs.data(),16);std::memcpy(pc.ram_at(input+144),rhs.data(),16);
    const auto save_xmm=[&](u8 op,const vector &v) {
        const u32 address=add_expected(op,u64(v[0])|(u64(v[1])<<32));
        add_expected(op,u64(v[2])|(u64(v[3])<<32));p.absolute(0x11,0x05,address);
    };
    // 66 does nothing before an MMX instruction, as Dr. Muto adds colors: the MM registers, eight bytes at an
    // address SSE2 would refuse, and no XMM register.
    for(u32 seed=0;seed<seeds.size();++seed)for(bool memory:{false,true}) {
        const u32 other=(seed+1)%seeds.size()|1;
        u64 sum=0;
        for(u32 n=0;n<8;++n) {
            const u32 bytes=(n<4?u32(seeds[seed]>>(8*n))&0xff:0)+(u32(seeds[other]>>(8*n))&0xff);
            sum|=u64(bytes>255?255:bytes)<<(8*n);
        }
        p.absolute(0x10,0x05,input+128);
        p.emit({0x66});p.absolute(0x6e,0x05,input+seed*8); // MOVD mm0,m32
        if(memory){p.emit({0x66});p.absolute(0xdc,0x05,input+other*8);} // PADDUSB mm0,m64
        else {p.emit({0x66});p.absolute(0x6f,0x0d,input+other*8);p.emit({0x66,0x0f,0xdc,0xc1});}
        p.emit({0x66});p.absolute(0x7e,0x05,add_expected(0xdc,0xa5a5a5a500000000ull|u32(sum),memory));
        p.emit({0x66});p.absolute(0x7f,0x05,add_expected(0xdc,sum,memory));
        save_xmm(0xdc,lhs);
    }
    p.emit({0x66,0x0f,0x77});save_top(0); // EMMS
    p.emit({0x0f,0x6f,0xff});
    for(u8 op:{0x14,0x15,0x54,0x55,0x56,0x57})for(bool memory:{false,true}) {
        p.absolute(0x10,0x05,input+128);
        if(memory)p.absolute(op,0x05,input+144);
        else {p.absolute(0x10,0x0d,input+144);p.emit({0x0f,op,0xc1});}
        vector v{};
        if(op==0x14 || op==0x15){const u32 n=op==0x14?0:2;v={lhs[n],rhs[n],lhs[n+1],rhs[n+1]};}
        else for(u32 n=0;n<4;++n)v[n]=op==0x54?lhs[n]&rhs[n]:op==0x55?~lhs[n]&rhs[n]:op==0x56?lhs[n]|rhs[n]:lhs[n]^rhs[n];
        save_xmm(op,v);
    }
    for(u8 order:{0x00,0xff,0xe4,0x1b,0x39})for(bool memory:{false,true}) {
        p.absolute(0x10,0x05,input+128);
        if(memory)p.absolute(0xc6,0x05,input+144);
        else {p.absolute(0x10,0x0d,input+144);p.emit({0x0f,0xc6,0xc1});}
        p.emit({order});save_xmm(0xc6,{lhs[order&3],lhs[(order>>2)&3],rhs[(order>>4)&3],rhs[(order>>6)&3]});
    }
    for(bool memory:{false,true}) {
        p.absolute(0x28,0x05,input+128);
        if(memory){p.emit({0xf3});p.absolute(0x10,0x05,input+144);save_xmm(0x10,{rhs[0],0,0,0});}
        else {p.absolute(0x28,0x0d,input+144);p.emit({0xf3,0x0f,0x10,0xc1});save_xmm(0x10,{rhs[0],lhs[1],lhs[2],lhs[3]});}
    }
    for(u8 op:{0x12,0x16})for(bool memory:{false,true}) {
        p.absolute(0x10,0x05,input+128);
        if(memory)p.absolute(op,0x05,input+144);
        else {p.absolute(0x10,0x0d,input+144);p.emit({0x0f,op,0xc1});}
        vector result=lhs;const u32 to=op==0x12?0:2,from=op==0x12 && !memory?2:0;
        result[to]=rhs[from];result[to+1]=rhs[from+1];save_xmm(op,result);
    }
    for(u32 mask=0;mask<16;++mask) {
        vector v=lhs;for(u32 n=0;n<4;++n)v[n]=(v[n]&0x7fffffff)|(((mask>>n)&1)<<31);
        std::memcpy(pc.ram_at(input+176+mask*16),v.data(),16);
        p.absolute(0x10,0x0d,input+176+mask*16);p.emit({0x0f,0x50,0xc1,0xa3});
        p.imm(add_expected(0x50,0xa5a5a5a500000000ull|mask));
    }
    for(u8 op:{0x29,0x2b}) {
        p.absolute(0x10,0x05,input+128);
        if(expected.size()&1)add_expected(op,0xa5a5a5a5a5a5a5a5ull);
        const u32 address=add_expected(op,u64(lhs[0])|(u64(lhs[1])<<32));
        add_expected(op,u64(lhs[2])|(u64(lhs[3])<<32));p.absolute(op,0x05,address);
    }
    for(u8 op:{0x13,0x17}) {
        p.absolute(0x10,0x05,input+128);const u32 n=op==0x13?0:2;
        p.absolute(op,0x05,add_expected(op,u64(lhs[n])|(u64(lhs[n+1])<<32)));
    }
    p.absolute(0x10,0x05,input+128);p.absolute(0x10,0x0d,input+144);
    p.emit({0xf3,0x0f,0x11,0xc1,0x0f,0x28,0xc1});
    save_xmm(0x11,{lhs[0],rhs[1],rhs[2],rhs[3]});
    p.emit({0xf3});p.absolute(0x11,0x05,add_expected(0x11,0xa5a5a5a500000000ull|lhs[0]));
    for(u32 hint=0;hint<4;++hint)p.absolute(0x18,u8(5|(hint<<3)),0x60000000); // absent RAM: hints do not fault
    // Independent exact IEEE-754 bit patterns cover all RC modes, scalar upper-lane
    // preservation, register/memory operands, precision sticky bits and MMX conversion ownership.
    u32 fp_input=input+0x200;
    const auto data_vec=[&](const vector &v) {
        if(fp_input+16>input+input_bytes)std::abort();
        const u32 address=fp_input;fp_input+=16;
        std::memcpy(pc.ram_at(address),v.data(),16);return address;
    };
    const auto simd_case=[&](u8 op,bool scalar,bool memory,u32 rc,const vector &a,
                              const vector &b,vector result,u32 flags,u8 predicate=0,u32 mxcsr=0x1f80) {
        const u32 control=data_vec({mxcsr|(rc<<13),0,0,0});
        p.absolute(0xae,0x15,control); // LDMXCSR
        p.absolute(0x10,0x05,data_vec(a));
        const u32 source=data_vec(b);
        if(!memory)p.absolute(0x10,0x0d,source);
        if(scalar)p.emit({0xf3});
        if(memory)p.absolute(op,0x05,source);else p.emit({0x0f,op,0xc1});
        if(op==0xc2)p.emit({predicate});
        if(scalar)for(u32 n=1;n<4;++n)result[n]=a[n];
        save_xmm(op,result);
        p.absolute(0xae,0x1d,add_expected(0xae,0xa5a5a5a500000000ull|mxcsr|(rc<<13)|flags));
    };
    for(u32 rc=0;rc<4;++rc)for(bool scalar:{false,true})for(bool memory:{false,true}) {
        simd_case(0x58,scalar,memory,rc,{0x3f800000,0xbf800000,0x40b00000,0xc0b00000},
            {0x33800000,0xb3800000,0x40000000,0x40000000},
            {rc==2?0x3f800001u:0x3f800000u,rc==1?0xbf800001u:0xbf800000u,0x40f00000,0xc0600000},32);
        simd_case(0x5c,scalar,memory,rc,{0x3f800000,0xbf800000,0x40b00000,0xc0b00000},
            {0x33800000,0xb3800000,0x40000000,0x40000000},
            {0x3f7fffff,0xbf7fffff,0x40600000,0xc0f00000},0);
        simd_case(0x59,scalar,memory,rc,{0x3f800001,0xbf800001,0x40000000,0xc0000000},
            {0x3f800001,0x3f800001,0x40000000,0x40000000},
            {rc==2?0x3f800003u:0x3f800002u,rc==1?0xbf800003u:0xbf800002u,0x40800000,0xc0800000},32);
        simd_case(0x5e,scalar,memory,rc,{0x3f800000,0xbf800000,0x40000000,0xc0000000},
            {0x40400000,0x40400000,0x40400000,0x40400000},
            {rc==0||rc==2?0x3eaaaaabu:0x3eaaaaaau,rc==0||rc==1?0xbeaaaaabu:0xbeaaaaaau,
             rc==0||rc==2?0x3f2aaaabu:0x3f2aaaaau,rc==0||rc==1?0xbf2aaaabu:0xbf2aaaaau},32);
        simd_case(0x51,scalar,memory,rc,lhs,{0x40800000,0x41100000,0x41800000,0x41c80000},
            {0x40000000,0x40400000,0x40800000,0x40a00000},0);
        simd_case(0x52,scalar,memory,rc,lhs,{0x40800000,0x41800000,0x42800000,0x43800000},
            {0x3efff000,0x3e7ff000,0x3dfff000,0x3d7ff000},0);
        simd_case(0x53,scalar,memory,rc,lhs,{0x40000000,0x40800000,0x41000000,0x41800000},
            {0x3efff000,0x3e7ff000,0x3dfff000,0x3d7ff000},0);
    }
    for(u8 op:{0x5d,0x5f})for(bool scalar:{false,true})for(bool memory:{false,true})
        simd_case(op,scalar,memory,0,{0x80000000,0,0xc0000000,0x40000000},
            {0,0x80000000,0x3f800000,0x40400000},op==0x5d?
            vector{0,0x80000000,0xc0000000,0x40000000}:vector{0,0x80000000,0x3f800000,0x40400000},0);
    for(u32 predicate=0;predicate<8;++predicate)for(bool scalar:{false,true})for(bool memory:{false,true}) {
        vector mask{};
        for(u32 n=0;n<4;++n) {
            const bool eq=n<2,lt=n==2;
            const bool result=predicate==0?eq:predicate==1?lt:predicate==2?eq||lt:predicate==3?false:
                predicate==4?!eq:predicate==5?!lt:predicate==6?!(eq||lt):true;
            mask[n]=result?0xffffffff:0;
        }
        simd_case(0xc2,scalar,memory,0,{0x80000000,0,0xbf800000,0x40000000},
            {0,0x80000000,0x3f800000,0x3f800000},mask,0,u8(predicate));
    }
    for(u32 rc=0;rc<4;++rc)for(bool scalar:{false,true})for(bool memory:{false,true}) {
        const u32 control=data_vec({0x1f80|(rc<<13),0,0,0});
        p.absolute(0xae,0x15,control);p.absolute(0x10,0x05,data_vec(lhs));
        const u32 source=data_vec({16777217,u32(-16777217),0,0});
        if(!memory) {
            if(scalar){p.emit({0xb8});p.imm(16777217);}
            else p.absolute(0x6f,0x0d,source);
        }
        if(scalar)p.emit({0xf3});
        if(memory)p.absolute(0x2a,0x05,source);else p.emit({0x0f,0x2a,u8(scalar?0xc0:0xc1)});
        vector converted=lhs;converted[0]=rc==2?0x4b800001:0x4b800000;
        if(!scalar)converted[1]=rc==1?0xcb800001:0xcb800000;save_xmm(0x2a,converted);
        p.absolute(0xae,0x1d,add_expected(0xae,0xa5a5a5a500000000ull|0x1fa0|(rc<<13)));
        for(u8 op:{0x2c,0x2d}) {
            p.absolute(0xae,0x15,control);
            const u32 floats=data_vec({0x3fc00000,0xbfc00000,0,0});
            if(!memory)p.absolute(0x10,0x0d,floats);
            if(scalar)p.emit({0xf3});
            if(memory)p.absolute(op,0x05,floats);else p.emit({0x0f,op,0xc1});
            const u32 lo=op==0x2c?1:rc==0||rc==2?2:1;
            const u32 hi=op==0x2c?u32(-1):rc==0||rc==1?u32(-2):u32(-1);
            if(scalar){p.emit({0xa3});p.imm(add_expected(op,0xa5a5a5a500000000ull|lo));}
            else p.absolute(0x7f,0x05,add_expected(op,u64(lo)|(u64(hi)<<32)));
            p.absolute(0xae,0x1d,add_expected(0xae,0xa5a5a5a500000000ull|0x1fa0|(rc<<13)));
        }
    }
    for(u8 op:{0x2e,0x2f})for(bool memory:{false,true})for(u32 relation=0;relation<3;++relation) {
        const u32 control=data_vec({0x1f80,0,0,0});p.absolute(0xae,0x15,control);
        p.absolute(0x10,0x05,data_vec({relation==0?0xbf800000u:relation==1?0u:0x40000000u,0,0,0}));
        const u32 source=data_vec({0x80000000,0,0,0});
        if(memory)p.absolute(op,0x05,source);else {p.absolute(0x10,0x0d,source);p.emit({0x0f,op,0xc1});}
        p.emit({0x9f,0x0f,0xb6,0xc4,0xa3}); // LAHF; MOVZX EAX,AH; store flags image
        p.imm(add_expected(op,0xa5a5a5a500000000ull|(relation==0?3:relation==1?0x42:2)));
    }
    if(special)for(bool memory:{false,true}) {
        simd_case(0x58,true,memory,0,{0x7fc12345,0,0,0},{0x3f800000,0,0,0},{0x7fc12345,0,0,0},0);
        simd_case(0x58,true,memory,0,{0x7f812345,0,0,0},{0x7fc54321,0,0,0},{0x7fc12345,0,0,0},1);
        simd_case(0x58,true,memory,0,{0x7fc54321,0,0,0},{0x7f812345,0,0,0},{0x7fc54321,0,0,0},1);
        simd_case(0x5d,true,memory,0,{0x7fc12345,0,0,0},{0x3f800000,0,0,0},{0x3f800000,0,0,0},1);
        simd_case(0x5f,true,memory,0,{0x3f800000,0,0,0},{0x7f812345,0,0,0},{0x7f812345,0,0,0},1);
        simd_case(0x5e,true,memory,0,{0,0,0,0},{0,0,0,0},{0xffc00000,0,0,0},1);
        simd_case(0x51,true,memory,0,lhs,{0xbf800000,0,0,0},{0xffc00000,0,0,0},1);
        simd_case(0x5d,true,memory,0,{1,0,0,0},{0x3f800000,0,0,0},{1,0,0,0},2,0,0x9f80);
        simd_case(0x59,true,memory,0,{0x00800000,0,0,0},{0x3f000000,0,0,0},{0,0,0,0},0x30,0,0x9f80);
        simd_case(0x53,true,memory,0,{0,0,0,0},{0x80000001,0,0,0},{0xff800000,0,0,0},0);
        simd_case(0x52,true,memory,0,{0,0,0,0},{0xbf800000,0,0,0},{0xffc00000,0,0,0},0);
    }
    // The reciprocals' estimates, as a retail Xbox gives them: across the exponents, and at the special operands. They raise
    // nothing, leave the sticky flags, and flush a tiny result whatever MXCSR.FTZ.
    if(special) {
        static const struct { u8 op; vector source, result; } estimates[]={
            {0x53,{0x009c001c,0x00c00040,0x00e40064,0x00f80078},{0x7e520000,0x7e2aa000,0x7e0fb000,0x7e042000}},
            {0x53,{0x01180018,0x013c003c,0x01600060,0x01740074},{0x7dd78800,0x7dae4800,0x7d924000,0x7d864800}},
            {0x53,{0x01940014,0x01b80038,0x01dc005c,0x01f00070},{0x7d5d5800,0x7d321000,0x7d14f000,0x7d088000}},
            {0x53,{0x20000000,0x20240024,0x20480048,0x205c005c},{0x5efff000,0x5ec7c800,0x5ea3d000,0x5e94f000}},
            {0x53,{0x32100010,0x32340034,0x32580058,0x326c006c},{0x4ce38000,0x4cb60000,0x4c97b000,0x4c8ad800}},
            {0x53,{0x3f080008,0x3f2c002c,0x3f500050,0x3f640064},{0x3ff0e000,0x3fbe7800,0x3f9d8000,0x3f8fb000}},
            {0x53,{0x409c001c,0x40c00040,0x40e40064,0x40f80078},{0x3e520000,0x3e2aa000,0x3e0fb000,0x3e042000}},
            {0x53,{0x64000000,0x64240024,0x64480048,0x645c005c},{0x1afff000,0x1ac7c800,0x1aa3d000,0x1a94f000}},
            {0x53,{0x7d940014,0x7db80038,0x7ddc005c,0x7df00070},{0x015d5800,0x01321000,0x0114f000,0x01088000}},
            {0x53,{0x7e100010,0x7e340034,0x7e580058,0x7e6c006c},{0x00e38000,0x00b60000,0x0097b000,0x008ad800}},
            {0x52,{0x009c001c,0x00c00040,0x00e40064,0x00f80078},{0x5ee7d800,0x5ed10000,0x5ebfc800,0x5eb7e800}},
            {0x52,{0x01180018,0x013c003c,0x01600060,0x01740074},{0x5ea61800,0x5e955800,0x5e88d000,0x5e831800}},
            {0x52,{0x01940014,0x01b80038,0x01dc005c,0x01f00070},{0x5e6e0800,0x5e557800,0x5e434000,0x5e3af000}},
            {0x52,{0x20000000,0x20240024,0x20480048,0x205c005c},{0x4f34f800,0x4f1fe800,0x4f10c800,0x4f0a1000}},
            {0x52,{0x32100010,0x32340034,0x32580058,0x326c006c},{0x462aa000,0x4618a000,0x460b5800,0x46054800}},
            {0x52,{0x3f080008,0x3f2c002c,0x3f500050,0x3f640064},{0x3faf9000,0x3f9c2000,0x3f8df800,0x3f87a000}},
            {0x52,{0x409c001c,0x40c00040,0x40e40064,0x40f80078},{0x3ee7d800,0x3ed10000,0x3ebfc800,0x3eb7e800}},
            {0x52,{0x64000000,0x64240024,0x64480048,0x645c005c},{0x2d34f800,0x2d1fe800,0x2d10c800,0x2d0a1000}},
            {0x52,{0x7d940014,0x7db80038,0x7ddc005c,0x7df00070},{0x206e0800,0x20557800,0x20434000,0x203af000}},
            {0x52,{0x7e100010,0x7e340034,0x7e580058,0x7e6c006c},{0x202aa000,0x2018a000,0x200b5800,0x20054800}},
            {0x52,{0x7e8c000c,0x7eb00030,0x7ed40054,0x7ee80068},{0x1ff4b800,0x1fda4800,0x1fc6e000,0x1fbe2000}},
            {0x52,{0x7f080008,0x7f2c002c,0x7f500050,0x7f640064},{0x1faf9000,0x1f9c2000,0x1f8df800,0x1f87a000}},
        };
        for(const auto &test:estimates)for(bool scalar:{false,true})for(bool memory:{false,true})for(u32 rc=0;rc<4;++rc)
            simd_case(test.op,scalar,memory,rc,lhs,test.source,test.result,0,0,0x25);
    }
    if(special)for(bool memory:{false,true})for(u32 lane=0;lane<4;++lane) {
        const u32 cases[][3]={
            {0x00000000u,0x7f800000u,0x7f800000u},
            {0x80000000u,0xff800000u,0xff800000u},
            {0x00000001u,0x7f800000u,0x7f800000u},
            {0x80000001u,0xff800000u,0xff800000u},
            {0x7f800000u,0x00000000u,0x00000000u},
            {0xff800000u,0x80000000u,0xffc00000u},
            {0x7fc12345u,0x7fc12345u,0x7fc12345u},
            {0x7f812345u,0x7fc12345u,0x7fc12345u},
            {0xbf800000u,0xbf7ff000u,0xffc00000u},
            {0x7e7fffffu,0x00800800u,0x20000800u},
            {0x7e800000u,0x00000000u,0x1ffff000u},
            {0xff7fffffu,0x80000000u,0xffc00000u},
            {0x7f7fffffu,0x00000000u,0x1f800800u},
        };
        for(const auto &test:cases)for(u8 op:{0x52,0x53}) {
            vector source={0x40800000,0x41800000,0x42800000,0x43800000};
            vector result=op==0x52?vector{0x3efff000,0x3e7ff000,0x3dfff000,0x3d7ff000}:
                vector{0x3e7ff000,0x3d7ff000,0x3c7ff000,0x3b7ff000};
            source[lane]=test[0];result[lane]=test[op==0x52?2:1];
            // Every exception is unmasked; existing sticky bits must not change.
            simd_case(op,false,memory,3,lhs,source,result,0,0,0x25);
        }
    }
    // Reject a special operand/result in any packed lane before publishing any lane.
    if(special)for(bool memory:{false,true})for(u32 lane=0;lane<4;++lane) {
        for(u8 op:{0x58,0x59})for(u32 nan:{0x7fc12345u,0x7f812345u}) {
            vector a={0x3f800000,0x40000000,0x40800000,0x41000000},b=a;
            vector result=op==0x58?vector{0x40000000,0x40800000,0x41000000,0x41800000}:
                                      vector{0x3f800000,0x40800000,0x41800000,0x42800000};
            a[lane]=nan;result[lane]=0x7fc12345;
            simd_case(op,false,memory,0,a,b,result,nan==0x7f812345?1:0);
        }
        for(u8 op:{0x5c,0x5e,0x51})for(u32 nan:{0x7fc12345u,0x7f812345u}) {
            vector a={0x40800000,0x41800000,0x42800000,0x43800000};
            vector b={0x3f800000,0x40800000,0x41800000,0x42800000};
            vector result=op==0x5c?vector{0x40400000,0x41400000,0x42400000,0x43400000}:
                op==0x5e?vector{0x40800000,0x40800000,0x40800000,0x40800000}:
                vector{0x3f800000,0x40000000,0x40800000,0x41000000};
            b[lane]=nan;result[lane]=0x7fc12345;
            simd_case(op,false,memory,0,a,b,result,nan==0x7f812345?1:0);
        }
        {
            vector a={0x3f800000,0x40000000,0x40800000,0x41000000},b=a;
            vector result={0x3f800000,0x3f800000,0x3f800000,0x3f800000};
            b[lane]=0;result[lane]=0x7f800000;
            simd_case(0x5e,false,memory,0,a,b,result,4);
            b={0x3f800000,0x40800000,0x41800000,0x42800000};result=a;
            b[lane]=0xbf800000;result[lane]=0xffc00000;
            simd_case(0x51,false,memory,0,a,b,result,1);
            a.fill(0x40000000);b.fill(0x3f800000);result.fill(0x3f800000);
            a[lane]=0x00800001;b[lane]=0x00800000;result[lane]=0;
            simd_case(0x5c,false,memory,0,a,b,result,0x30,0,0x9f80);
            a.fill(0x40000000);b.fill(0x40000000);result.fill(0x3f800000);
            a[lane]=0x00800000;result[lane]=0;
            simd_case(0x5e,false,memory,0,a,b,result,0x30,0,0x9f80);
        }
        for(u32 rc=0;rc<4;++rc) {
            vector a={0x00800000,0x40000000,0x40800000,0x41000000};
            vector b={0x3f800000,0x3f800000,0x3f800000,0x3f800000},result=a;
            a[lane]=0x00800000;b[lane]=0x3f000000;result[lane]=0;
            simd_case(0x59,false,memory,rc,a,b,result,0x30,0,0x9f80);
        }
    }
    // In place of the cases above: every entry of both estimate tables, four a vector, over the exponents and RCP's signs.
    // The tables themselves are the console's (hardware probe, section sy_rcp); this holds a tier to them.
    if(estimates) {
        p.bytes.resize(cases_begin);expected.clear();fp_input=input+0x200;
        const u32 control=data_vec({0x1fa5u|(3u<<13),0,0,0});
        p.absolute(0xae,0x15,control); // LDMXCSR: chop, which the estimates ignore
        for(u8 op:{0x52,0x53})for(u32 entry=0;entry<2048;entry+=4) {
            vector source{},result{};
            for(u32 n=0;n<4;++n) {
                const u32 index=entry+n,even=2*(1+(entry/4*5+n*31)%125);
                if(op==0x52) { // the index's top bit is the exponent's lowest
                    source[n]=(even|(index>>10))<<23|(index&0x3ff)<<13|(index*37&0x1fff);
                    result[n]=x86_sse_estimates::rsqrt(source[n]);
                } else {
                    source[n]=(n&1)<<31|even<<23|index<<12|(index*37&0xfff);
                    result[n]=x86_sse_estimates::rcp(source[n]);
                }
            }
            const u32 address=data_vec(source);
            const bool memory=entry&4,scalar=(entry&56)==56;
            if(scalar) {
                p.absolute(0x10,0x05,input+128);
                for(u32 n=1;n<4;++n)result[n]=lhs[n];
            }
            if(!memory)p.absolute(0x10,0x0d,address);
            if(scalar)p.emit({0xf3});
            if(memory)p.absolute(op,0x05,address);else p.emit({0x0f,op,0xc1});
            save_xmm(op,result);
        }
        p.absolute(0xae,0x1d,add_expected(0xae,0xa5a5a5a500000000ull|0x1fa5u|(3u<<13)));
    }
    p.emit({0x0f,0xae,0xf8}); // SFENCE must survive MIR optimization.
    p.emit({0x49,0x0f,0x85});
    const i32 displacement=i32(loop)-i32(p.bytes.size()+4);p.imm(u32(displacement));
    // CPUID destroys ECX, so check its leaves after the repeated SIMD loop.
    for(u32 leaf:{0u,1u,2u,3u,4u,0x80000000u}) {
        p.emit({0xb8});p.imm(leaf);p.emit({0x0f,0xa2});
        // PSN off: leaf 0 names leaf 2 the highest, and leaves 3 and 4 read 0.
        const std::array<u32,4> v=leaf==0?std::array<u32,4>{2,0x756e6547,0x6c65746e,0x49656e69}:
            leaf==1?std::array<u32,4>{0x680,2,0,0x03819939}:
            leaf==2?std::array<u32,4>{0x03020101,0,0,0x0c040882}:std::array<u32,4>{};
        for(u32 n=0;n<4;++n) {
            const u8 regs[4]={0,3,1,2};
            p.emit({0x89,u8(0x05|(regs[n]<<3))});p.imm(add_expected(0xa2,0xa5a5a5a500000000ull|v[n]));
        }
    }
    p.emit({0xc7,0x05});p.imm(done);p.imm(1);p.emit({0xeb,0xfe});
    u32 fault_vector=0,fault_ip=0;
    vector fault_initial={0x3f800000,0x12345678,0x87654321,0xabcdef01};
    if(fault_test) {
        p.bytes.clear();expected.clear();
        const bool range=fault_case=="underflow" || fault_case=="overflow";
        const bool fp=fault_case=="xm" || fault_case=="xm-ud" || range;
        const bool store=fault_case=="store-fault";
        fault_vector=fp?(fault_case=="xm-ud"?6:19):fault_case=="unaligned"?13:14;
        if(range)fault_initial[0]=fault_case=="underflow"?0x00800000:0x7f000000;
        const u32 a=data_vec(fault_initial),b=data_vec({range?(fault_case=="underflow"?0x3f000000u:0x40000000u):0x40400000u,0,0,0});
        p.emit({0xb9});p.imm(64);p.emit({0xbf});p.imm(input);
        const u32 retry=p.bytes.size();
        p.absolute(0x10,0x05,a);
        if(fp)p.absolute(0x10,0x0d,b);
        fault_ip=code_base+p.bytes.size();
        if(fp)p.emit({0xf3,0x0f,u8(range?0x59:0x5e),0xc1});
        else p.emit({0x0f,u8(store?0x11:fault_case=="unaligned"?0x28:0x10),0x07});
        p.emit({0x49,0x0f,0x85});p.imm(u32(i32(retry)-i32(p.bytes.size()+4)));
        if(fp) {
            const u32 unmasked=data_vec({fault_case=="underflow"?0x9780u:fault_case=="overflow"?0x1b80u:0x0f80u,0,0,0});p.absolute(0xae,0x15,unmasked);
        } else {
            p.emit({0xbf});p.imm(fault_case=="unaligned"?input+1:0x40ff8);
            put32(pc,pt+0x41*4,0); // fault on the second page of a 16-byte load/store
            std::memset(pc.ram_at(0x40ff8),0xa5,8);
        }
        p.emit({0xb9});p.imm(1);p.emit({0xe9});p.imm(u32(i32(retry)-i32(p.bytes.size()+4)));
    }
    // The expanded matrix may use all space up to the separate input bank.
    if(p.bytes.size()>input-code_base || expected.size()*8>output_bytes)return 5;
    std::memcpy(pc.ram_at(code_base),p.bytes.data(),p.bytes.size());
    pc.cpu.visit([&](auto &cpu) {
        cpu.set_x87_mode(2);
        cpu.regs=X86::REGS{};cpu.regs.F.unpack(2);cpu.regs.EIP=code_base;
        cpu.regs.ESP=stack+4096;cpu.regs.CS=0x1b;
        cpu.regs.SS=cpu.regs.DS=cpu.regs.ES=cpu.regs.FS=cpu.regs.GS=0x23;
        cpu.regs.CR3=pd;cpu.regs.CR0=0x80000001;cpu.regs.CR4=(1u<<9)|(fault_case=="xm-ud"?0:(1u<<10));
        cpu.regs.GDTR.base=gdt;cpu.regs.GDTR.limit=0x3f;
        cpu.regs.IDTR.base=idt;cpu.regs.IDTR.limit=0x7ff;
        for(u32 seg=0;seg<6;++seg) {
            cpu.segd[seg].base=0;cpu.segd[seg].limit=0xffffffff;
            cpu.segd[seg].db=true;cpu.segd[seg].wr=true;cpu.segd[seg].pl=3;
            cpu.segd[seg].valid=true;cpu.segd[seg].flat=true;cpu.segd[seg].flat_write=true;
        }
        cpu.native_mask_refresh();
    });
    X86::host_mmu::flush();
    const int rc=el1::enter(payload,&pc);
    bool ok=rc==0 && (fault_test?u32(get64(pc,done))==0 && u32(get64(pc,fault_word))==fault_vector &&
        u32(get64(pc,done+8))==fault_ip:u32(get64(pc,done))==1 && u32(get64(pc,fault_word))==0);
    if(!fault_test && get64(pc,alias_output)!=0x8000000000000000ull) {
        std::printf("alias actual=%016llx\n",static_cast<unsigned long long>(get64(pc,alias_output)));ok=false;
    }
    for(const auto &e:expected)if(get64(pc,e.address)!=e.value) {
        std::printf("FAIL op=%02x mem=%u offset=%x actual=%016llx expected=%016llx\n",e.opcode,e.memory,
            e.address,static_cast<unsigned long long>(get64(pc,e.address)),static_cast<unsigned long long>(e.value));ok=false;
    }
    pc.cpu.visit([&](auto &cpu) {
        const auto c=cpu.native_debug();
        ok &= ci ? c.compiles==0 && c.entries_native==0 : copied ? c.compiles==0 && c.entries_native>0 : c.compiles>0 && c.entries_native>0 &&
            c.p6simd_cells>=(fault_test?1u:128u) && c.p6_helper_cells==0 && c.ccall_cells==0 &&
            // A native #UD/#GP/#XM resumes through the indexed CI cell; #PF goes straight to
            // the guest handler. Either way the faulting instruction must have run native.
            // Otherwise only a cell outside its fast path's contract resumes (its cold exit).
            (fault_test?fault_vector==14 || c.indexed_ci_resumes>0:
                        special?c.indexed_ci_resumes>0:c.indexed_ci_resumes==c.sse_cold_exits);
        if(!fault_test)ok &= cpu.fpu.top==0 && cpu.fpu.mmx_raw_mask==0xff && cpu.fpu.native_wide_mask==0;
        else {
            for(u32 n=0;n<4;++n)ok &= cpu.xmm[0].lane[n]==fault_initial[n];
            if(fault_case=="store-fault")ok &= get64(pc,0x40ff8)==0xa5a5a5a5a5a5a5a5ull;
            if(fault_case=="xm" || fault_case=="xm-ud")ok &= cpu.mxcsr==0x0fa0;
            if(fault_case=="underflow")ok &= cpu.mxcsr==0x9790;
            if(fault_case=="overflow")ok &= cpu.mxcsr==0x1b88;
            std::printf("fault-case=%.*s saved-ip=%x expected=%x mxcsr=%x xmm0=%x\n",
                int(fault_case.size()),fault_case.data(),u32(get64(pc,done+8)),fault_ip,cpu.mxcsr,cpu.xmm[0].lane[0]);
        }
        std::printf("P3 SIMD tier=%s cases=%zu compiled=%llu native-entries=%llu simd=%llu body-helpers=%llu/%llu resumes=%llu fault=%u %s\n",
            ci?"ci":copied?"copied":"native",expected.size(),static_cast<unsigned long long>(c.compiles),
            static_cast<unsigned long long>(c.entries_native),static_cast<unsigned long long>(c.p6simd_cells),
            static_cast<unsigned long long>(c.p6_helper_cells),static_cast<unsigned long long>(c.ccall_cells),
            static_cast<unsigned long long>(c.indexed_ci_resumes),u32(get64(pc,fault_word)),ok?"PASS":"FAIL");
    });
    if(!el1::shutdown())ok=false;
    el1::remove_pc_memory();delete machine;
    return ok?0:1;
}
}

int main(int argc,char **argv) {
    if(argc!=2)return 2;
    const std::string_view mode=argv[1];
    const bool ci=mode=="ci" || mode.starts_with("ci-"),special=mode.ends_with("-special");
    const bool copied=mode.starts_with("copied-"),estimates=mode.ends_with("-estimates");
    if(!ci && !copied && mode!="native" && !mode.starts_with("native-"))return 2;
    if(copied && !estimates && !special)return 2;
    const auto suffix=mode.find('-');
    const std::string_view fault_case=suffix==mode.npos || special || estimates?std::string_view{}:mode.substr(suffix+1);
    if(!fault_case.empty() && fault_case!="xm" && fault_case!="xm-ud" && fault_case!="unaligned" &&
       fault_case!="load-fault" && fault_case!="store-fault" && fault_case!="underflow" && fault_case!="overflow")return 2;
    if(!el1::prepare_pc_memory())return 3;
    int result=1;std::thread worker([&]{result=run(ci,copied,special,estimates,fault_case);});worker.join();return result;
}
